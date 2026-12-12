// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 completion drain: multi-node H.264 and raw fan-out into vb2 buffers.
 */

#include "mz0380-dma-internal.h"

static bool mz0380_frame_event_pop(struct mz0380_dev *dev,
				   struct mz0380_frame_event *snapshot)
{
	unsigned long flags;
	bool have_event = false;

	spin_lock_irqsave(&dev->frame_event_lock, flags);
	if (dev->frame_event_tail != dev->frame_event_head) {
		*snapshot = dev->frame_events[dev->frame_event_tail];
		dev->frame_event_tail = (dev->frame_event_tail + 1) %
					MZ0380_FRAME_EVENT_FIFO_SIZE;
		have_event = true;
	}
	spin_unlock_irqrestore(&dev->frame_event_lock, flags);

	return have_event;
}

static struct mz0380_vb_buffer *mz0380_take_node_vbuf(struct mz0380_node *node)
{
	struct mz0380_vb_buffer *vbuf;
	unsigned long flags;

	spin_lock_irqsave(&node->buf_lock, flags);
	vbuf = list_first_entry_or_null(&node->buf_list,
					struct mz0380_vb_buffer, list);
	if (vbuf)
		list_del(&vbuf->list);
	spin_unlock_irqrestore(&node->buf_lock, flags);
	return vbuf;
}

static void mz0380_return_node_vbuf(struct mz0380_node *node,
				    struct mz0380_vb_buffer *vbuf)
{
	unsigned long flags;

	spin_lock_irqsave(&node->buf_lock, flags);
	list_add(&vbuf->list, &node->buf_list);
	spin_unlock_irqrestore(&node->buf_lock, flags);
}

static void mz0380_fail_vbuf(struct mz0380_vb_buffer *vbuf)
{
	vb2_set_plane_payload(&vbuf->vb.vb2_buf, 0, 0);
	vb2_buffer_done(&vbuf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
}

/* The placeholder may end once a live frame arrives on a validated source. */
static bool mz0380_live_source_confirmed(struct mz0380_dev *dev)
{
	return READ_ONCE(dev->no_signal_active) &&
	       READ_ONCE(dev->signal_locked) &&
	       !READ_ONCE(dev->signal_recovering) &&
	       !READ_ONCE(dev->pipeline_reconfigure_pending);
}

/* --- H.264 --------------------------------------------------------------- */

/*
 * Acknowledge consumed H.264 substream (stream 1) bitstreams by clearing
 * BAR0 + 0x58 (byte write, Windows 0x14027e7c1).
 */
void mz0380_enc_sub_stat_ack(struct mz0380_dev *dev)
{
	writeb(MZ0380_MB_ENC_STAT_FREE,
	       dev->bmmio[MZ0380_MAP_BAR_MMIO] + MZ0380_MB_ENC_STATUS +
	       MZ0380_MB_ENC_STAT_IDX(MZ0380_STREAM_VIDEO_CHANNEL, 1));
	wmb();
}

struct mz0380_h264_au_class {
	bool has_vcl;
	bool has_idr;
	bool has_parameter_set;
};

static size_t mz0380_h264_find_start_code(const u8 *payload, size_t len,
					  size_t from, size_t *prefix_len)
{
	size_t i;

	for (i = from; i + 3 <= len; i++) {
		if (payload[i] || payload[i + 1])
			continue;
		if (payload[i + 2] == 1) {
			*prefix_len = 3;
			return i;
		}
		if (i + 4 <= len && !payload[i + 2] && payload[i + 3] == 1) {
			*prefix_len = 4;
			return i;
		}
	}
	return len;
}

static void mz0380_h264_cache_ps(u8 *ps_buf, u32 *ps_len,
				 const u8 *nal, size_t bytes,
				 u8 type, bool *refreshed)
{
	if (type == 7) {
		*ps_len = 0;
		*refreshed = true;
	}
	if ((*refreshed || !*ps_len) &&
	    bytes <= MZ0380_H264_PARAMETER_SETS_MAX - *ps_len) {
		memcpy(ps_buf + *ps_len, nal, bytes);
		*ps_len += bytes;
	}
}

static struct mz0380_h264_au_class
mz0380_h264_scan_au_ps(u8 *ps_buf, u32 *ps_len, const u8 *payload, size_t len)
{
	struct mz0380_h264_au_class c = { 0 };
	bool refreshed = false;
	size_t prefix_len;
	size_t start = mz0380_h264_find_start_code(payload, len, 0,
						   &prefix_len);

	while (start < len) {
		size_t nal = start + prefix_len;
		size_t next_prefix_len = 0;
		size_t next;
		u8 type;

		if (nal >= len)
			break;
		type = payload[nal] & 0x1f;
		if (type >= 1 && type <= 5) {
			c.has_vcl = true;
			c.has_idr = type == 5;
			break;
		}
		next = mz0380_h264_find_start_code(payload, len, nal + 1,
						   &next_prefix_len);
		if (type == 7 || type == 8) {
			c.has_parameter_set = true;
			if (ps_buf)
				mz0380_h264_cache_ps(ps_buf, ps_len,
						     payload + start,
						     next - start,
						     type, &refreshed);
		}
		start = next;
		prefix_len = next_prefix_len;
	}
	return c;
}

static int mz0380_h264_buf_slot_length(struct mz0380_dev *dev,
				       const struct mz0380_dma_buf *bufs,
				       u32 set_buf_size, const char *tag,
				       u32 idx, const u8 **payload)
{
	const u32 *header = bufs[idx].va;
	const u32 poison = 0x01010101u * MZ0380_H264_POISON_BYTE;
	const u8 *p = (const u8 *)header + 4096;
	u32 len, len_copy, slot;

	dma_rmb();
	len = READ_ONCE(header[0]);
	slot = READ_ONCE(header[3]);
	len_copy = READ_ONCE(header[4]);
	*payload = p;

	if (len == poison && len_copy == len && slot == len &&
	    get_unaligned((const u32 *)p) == poison)
		return 0;

	if (!len || len != len_copy || slot != idx + 1 ||
	    len > set_buf_size - 4096 ||
	    !((p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 1) ||
	      (p[0] == 0 && p[1] == 0 && p[2] == 1))) {
		pr_info_ratelimited("%s: %s slot %u not complete: len=%u copy=%u identity=%u prefix=%02x %02x %02x %02x\n",
				    dev->name, tag, idx, len, len_copy, slot,
				    p[0], p[1], p[2], p[3]);
		return -EINVAL;
	}
	return len;
}

static void mz0380_h264_deliver_nodes(struct mz0380_dev *dev,
				      const struct mz0380_frame_event *snapshot,
				      u32 idx, const u8 *payload, size_t len,
				      const struct mz0380_h264_au_class *c)
{
	unsigned long now = jiffies;
	unsigned long last = READ_ONCE(dev->last_main_h264_stamp);
	unsigned int i;
	bool delivered_any = false;

	if (READ_ONCE(dev->no_signal_active)) {
		if (!READ_ONCE(dev->signal_locked) ||
		    READ_ONCE(dev->signal_recovering) || !c->has_idr ||
		    READ_ONCE(dev->pipeline_reconfigure_pending) ||
		    READ_ONCE(dev->pipeline_start_failed)) {
			if (c->has_vcl) {
				WRITE_ONCE(dev->last_h264_frame_stamp, now);
				WRITE_ONCE(dev->last_main_h264_stamp, now);
			}
			dev->h264_frames_suppressed++;
			return;
		}
	}

	if (c->has_vcl) {
		if (last && time_after_eq(now, last +
					  msecs_to_jiffies(MZ0380_HOTPLUG_STALL_MS))) {
			for (i = 0; i < dev->nr_nodes; i++)
				if (!dev->nodes[i].is_substream)
					WRITE_ONCE(dev->nodes[i].h264_waiting_for_idr,
						   true);
		}
		WRITE_ONCE(dev->last_h264_frame_stamp, now);
		WRITE_ONCE(dev->last_main_h264_stamp, now);
	}

	for (i = 0; i < dev->nr_nodes; i++) {
		struct mz0380_node *node = &dev->nodes[i];
		struct mz0380_vb_buffer *vbuf;
		size_t prefix_bytes = 0, plane;
		void *dst;

		if (!READ_ONCE(node->streaming) ||
		    READ_ONCE(node->deliver_raw) || node->is_substream)
			continue;

		if (c->has_vcl && READ_ONCE(node->h264_waiting_for_idr)) {
			if (!c->has_idr) {
				dev->h264_frames_dropped++;
				continue;
			}
			if (!c->has_parameter_set && dev->h264_parameter_sets_len)
				prefix_bytes = dev->h264_parameter_sets_len;
		}

		vbuf = mz0380_take_node_vbuf(node);
		if (!vbuf) {
			dev->h264_frames_dropped++;
			continue;
		}

		dst = vb2_plane_vaddr(&vbuf->vb.vb2_buf, 0);
		plane = vb2_plane_size(&vbuf->vb.vb2_buf, 0);
		if (!dst || len + prefix_bytes > plane) {
			dev->h264_frames_dropped++;
			pr_warn_ratelimited("%s: H.264 access unit %zu + %zu does not fit vb2 plane %zu\n",
					    dev->name, len, prefix_bytes, plane);
			mz0380_fail_vbuf(vbuf);
			continue;
		}

		dma_rmb();
		if (prefix_bytes)
			memcpy(dst, dev->h264_parameter_sets, prefix_bytes);
		memcpy((u8 *)dst + prefix_bytes, payload, len);
		vb2_set_plane_payload(&vbuf->vb.vb2_buf, 0, len + prefix_bytes);
		vbuf->vb.vb2_buf.timestamp = snapshot->timestamp_ns;
		vbuf->vb.field = mz0380_current_field(dev);
		vbuf->vb.sequence = node->video_sequence++;
		vbuf->vb.flags &= ~(V4L2_BUF_FLAG_KEYFRAME |
				    V4L2_BUF_FLAG_PFRAME |
				    V4L2_BUF_FLAG_BFRAME);
		vbuf->vb.flags |= c->has_idr ? V4L2_BUF_FLAG_KEYFRAME :
					       V4L2_BUF_FLAG_PFRAME;
		if (c->has_idr && READ_ONCE(node->h264_waiting_for_idr))
			WRITE_ONCE(node->h264_waiting_for_idr, false);
		vb2_buffer_done(&vbuf->vb.vb2_buf, VB2_BUF_STATE_DONE);
		delivered_any = true;
	}

	if (delivered_any) {
		if (c->has_idr && mz0380_live_source_confirmed(dev))
			mz0380_no_signal_deactivate(dev);
		dev->h264_bufs[idx].delivered++;
		dev->h264_frames_delivered++;
		WRITE_ONCE(dev->pipeline_frames_delivered,
			   dev->pipeline_frames_delivered + 1);
	}
}

static void
mz0380_drain_h264_snapshot(struct mz0380_dev *dev,
			   const struct mz0380_frame_event *snapshot)
{
	struct mz0380_h264_au_class c;
	const u8 *payload;
	u32 idx = snapshot->payload0 & 0xf;
	int len;

	if (idx >= MZ0380_STREAM_NR_BUFS || !dev->h264_bufs[idx].va)
		return;
	if (dev->h264_last_token_valid && dev->h264_last_token == idx)
		return;

	len = mz0380_h264_buf_slot_length(dev, dev->h264_bufs,
					  MZ0380_H264_SET_BUF_SIZE,
					  "H.264", idx, &payload);
	if (len <= 0)
		return;

	dev->h264_last_token = idx;
	dev->h264_last_token_valid = true;
	c = mz0380_h264_scan_au_ps(dev->h264_parameter_sets,
				   &dev->h264_parameter_sets_len,
				   payload, len);

	mutex_lock(&dev->delivery_lock);
	if (mz0380_any_h264_streaming(dev)) {
		mz0380_h264_deliver_nodes(dev, snapshot, idx, payload, len, &c);
	} else {
		if (c.has_vcl) {
			unsigned long now = jiffies;

			WRITE_ONCE(dev->last_h264_frame_stamp, now);
			WRITE_ONCE(dev->last_main_h264_stamp, now);
		}
		dev->h264_frames_discarded++;
	}
	mutex_unlock(&dev->delivery_lock);
}

static void
mz0380_h264_sub_deliver_nodes(struct mz0380_dev *dev,
			      const struct mz0380_frame_event *snapshot,
			      u32 idx, const u8 *payload, size_t len,
			      const struct mz0380_h264_au_class *c)
{
	unsigned long now = jiffies;
	unsigned long last = READ_ONCE(dev->last_sub_h264_stamp);
	unsigned int i;
	bool delivered_any = false;

	if (READ_ONCE(dev->no_signal_active)) {
		if (!READ_ONCE(dev->signal_locked) ||
		    READ_ONCE(dev->signal_recovering) || !c->has_idr ||
		    READ_ONCE(dev->pipeline_reconfigure_pending) ||
		    READ_ONCE(dev->pipeline_start_failed)) {
			if (c->has_vcl) {
				WRITE_ONCE(dev->last_h264_frame_stamp, now);
				WRITE_ONCE(dev->last_sub_h264_stamp, now);
			}
			return;
		}
	}

	if (c->has_vcl) {
		if (last && time_after_eq(now, last +
					  msecs_to_jiffies(MZ0380_HOTPLUG_STALL_MS))) {
			for (i = 0; i < dev->nr_nodes; i++)
				if (dev->nodes[i].is_substream)
					WRITE_ONCE(dev->nodes[i].h264_waiting_for_idr,
						   true);
		}
		WRITE_ONCE(dev->last_h264_frame_stamp, now);
		WRITE_ONCE(dev->last_sub_h264_stamp, now);
	}

	for (i = 0; i < dev->nr_nodes; i++) {
		struct mz0380_node *node = &dev->nodes[i];
		struct mz0380_vb_buffer *vbuf;
		size_t prefix_bytes = 0, plane;
		void *dst;

		if (!READ_ONCE(node->streaming) || !node->is_substream)
			continue;

		if (c->has_vcl && READ_ONCE(node->h264_waiting_for_idr)) {
			if (!c->has_idr) {
				dev->h264_sub_frames_dropped++;
				continue;
			}
			if (!c->has_parameter_set &&
			    dev->h264_sub_parameter_sets_len)
				prefix_bytes = dev->h264_sub_parameter_sets_len;
		}

		vbuf = mz0380_take_node_vbuf(node);
		if (!vbuf) {
			dev->h264_sub_frames_dropped++;
			continue;
		}

		dst = vb2_plane_vaddr(&vbuf->vb.vb2_buf, 0);
		plane = vb2_plane_size(&vbuf->vb.vb2_buf, 0);
		if (!dst || len + prefix_bytes > plane) {
			dev->h264_sub_frames_dropped++;
			pr_warn_ratelimited("%s: H.264 substream AU %zu + %zu does not fit vb2 plane %zu\n",
					    dev->name, len, prefix_bytes, plane);
			mz0380_fail_vbuf(vbuf);
			continue;
		}

		dma_rmb();
		if (prefix_bytes)
			memcpy(dst, dev->h264_sub_parameter_sets, prefix_bytes);
		memcpy((u8 *)dst + prefix_bytes, payload, len);
		vb2_set_plane_payload(&vbuf->vb.vb2_buf, 0, len + prefix_bytes);
		vbuf->vb.vb2_buf.timestamp = snapshot->timestamp_ns;
		vbuf->vb.field = mz0380_current_field(dev);
		vbuf->vb.sequence = node->video_sequence++;
		vbuf->vb.flags &= ~(V4L2_BUF_FLAG_KEYFRAME |
				    V4L2_BUF_FLAG_PFRAME |
				    V4L2_BUF_FLAG_BFRAME);
		vbuf->vb.flags |= c->has_idr ? V4L2_BUF_FLAG_KEYFRAME :
					       V4L2_BUF_FLAG_PFRAME;
		if (c->has_idr && READ_ONCE(node->h264_waiting_for_idr))
			WRITE_ONCE(node->h264_waiting_for_idr, false);
		vb2_buffer_done(&vbuf->vb.vb2_buf, VB2_BUF_STATE_DONE);
		delivered_any = true;
	}

	if (delivered_any) {
		if (c->has_idr && mz0380_live_source_confirmed(dev))
			mz0380_no_signal_deactivate(dev);
		dev->h264_sub_bufs[idx].delivered++;
		dev->h264_sub_frames_delivered++;
		WRITE_ONCE(dev->pipeline_frames_delivered,
			   dev->pipeline_frames_delivered + 1);
	}
}

static void
mz0380_drain_h264_sub_snapshot(struct mz0380_dev *dev,
			       const struct mz0380_frame_event *snapshot)
{
	struct mz0380_h264_au_class c;
	const u8 *payload;
	u32 idx = snapshot->payload1 & 0xf;
	int len;

	if (idx >= MZ0380_STREAM_NR_BUFS || !dev->h264_sub_bufs[idx].va)
		return;
	if (dev->h264_sub_last_token_valid && dev->h264_sub_last_token == idx)
		return;

	len = mz0380_h264_buf_slot_length(dev, dev->h264_sub_bufs,
					  MZ0380_SUB_SET_BUF_SIZE,
					  "H.264 substream", idx, &payload);
	if (len <= 0)
		return;

	dev->h264_sub_last_token = idx;
	dev->h264_sub_last_token_valid = true;
	c = mz0380_h264_scan_au_ps(dev->h264_sub_parameter_sets,
				   &dev->h264_sub_parameter_sets_len,
				   payload, len);

	mutex_lock(&dev->delivery_lock);
	if (mz0380_any_sub_streaming(dev))
		mz0380_h264_sub_deliver_nodes(dev, snapshot, idx, payload,
					      len, &c);
	else if (c.has_vcl) {
		unsigned long now = jiffies;

		WRITE_ONCE(dev->last_h264_frame_stamp, now);
		WRITE_ONCE(dev->last_sub_h264_stamp, now);
	}
	mutex_unlock(&dev->delivery_lock);
}

/* --- raw ------------------------------------------------------------------ */

static bool mz0380_node_has_unread_frame(struct mz0380_node *node)
{
	unsigned long flags;
	bool unread;

	spin_lock_irqsave(&node->vb_queue.done_lock, flags);
	unread = !list_empty(&node->vb_queue.done_list);
	spin_unlock_irqrestore(&node->vb_queue.done_lock, flags);
	return unread;
}

static bool mz0380_raw_deliver_slot(struct mz0380_dev *dev, u32 idx)
{
	struct mz0380_raw_buf *raw = &dev->raw_bufs[idx];
	bool neutral = raw->neutral_since_ns != 0;
	struct mz0380_vb_buffer *vbufs[MZ0380_MAX_NODES] = { 0 };
	size_t payloads[MZ0380_MAX_NODES] = { 0 };
	unsigned int i, taken = 0;
	u32 sentinels[4];
	u64 timestamp;

	if (raw->last_head_valid &&
	    !memcmp(raw->last_head, raw->va, sizeof(raw->last_head)))
		dev->raw_dup_content++;

	if (!mz0380_any_raw_streaming(dev)) {
		mz0380_raw_sentinel_repoison(dev, idx);
		return false;
	}

	for (i = 0; i < dev->nr_nodes; i++) {
		struct mz0380_node *node = &dev->nodes[i];
		struct mz0380_vb_buffer *vbuf;
		size_t need;
		void *dst;

		if (!READ_ONCE(node->streaming) || !READ_ONCE(node->deliver_raw))
			continue;

		if (READ_ONCE(mz0380_raw_no_backlog) &&
		    mz0380_node_has_unread_frame(node)) {
			WRITE_ONCE(dev->raw_backlog_skips,
				   dev->raw_backlog_skips + 1);
			continue;
		}

		vbuf = mz0380_take_node_vbuf(node);
		if (!vbuf) {
			dev->raw_frames_dropped++;
			continue;
		}
		need = mz0380_raw_frame_bytes_for_fmt(node->raw_fourcc,
						      node->width,
						      node->height);
		dst = vb2_plane_vaddr(&vbuf->vb.vb2_buf, 0);
		if (!dst || vb2_plane_size(&vbuf->vb.vb2_buf, 0) < need) {
			dev->raw_frames_dropped++;
			pr_warn_ratelimited("%s: raw frame %zu bytes does not fit node %u vb2 plane\n",
					    dev->name, need, i);
			mz0380_fail_vbuf(vbuf);
			continue;
		}
		vbufs[i] = vbuf;
		taken++;
	}

	if (!taken) {
		mz0380_raw_sentinel_repoison(dev, idx);
		dev->raw_next_slot = (idx + 1) % MZ0380_STREAM_NR_BUFS;
		return false;
	}

	/*
	 * M224: stamp before the copies, save real sentinel pixels, re-poison
	 * the source slot, then copy/convert/scale to every active raw node.
	 */
	timestamp = ktime_get_ns();
	mz0380_raw_sentinel_save(dev, idx, sentinels);
	mz0380_raw_sentinel_repoison(dev, idx);
	dma_rmb();

	for (i = 0; i < dev->nr_nodes; i++) {
		if (!vbufs[i])
			continue;
		payloads[i] = mz0380_raw_copy_to_node(dev, &dev->nodes[i],
						      vb2_plane_vaddr(&vbufs[i]->vb.vb2_buf, 0),
						      raw->va, sentinels);
	}

	if (mz0380_raw_sentinel_rewritten(dev, idx)) {
		dev->raw_frames_torn++;
		for (i = 0; i < dev->nr_nodes; i++)
			if (vbufs[i])
				mz0380_return_node_vbuf(&dev->nodes[i], vbufs[i]);
		return false;
	}

	memcpy(raw->last_head, raw->va, sizeof(raw->last_head));
	raw->last_head_valid = true;

	for (i = 0; i < dev->nr_nodes; i++) {
		struct mz0380_node *node = &dev->nodes[i];
		struct mz0380_vb_buffer *vbuf = vbufs[i];

		if (!vbuf)
			continue;
		vb2_set_plane_payload(&vbuf->vb.vb2_buf, 0, payloads[i]);
		vbuf->vb.vb2_buf.timestamp = timestamp;
		vbuf->vb.field = mz0380_current_field(dev);
		vbuf->vb.sequence = node->video_sequence++;
		vbuf->vb.flags &= ~(V4L2_BUF_FLAG_PFRAME | V4L2_BUF_FLAG_BFRAME);
		vbuf->vb.flags |= V4L2_BUF_FLAG_KEYFRAME;
		vb2_buffer_done(&vbuf->vb.vb2_buf, VB2_BUF_STATE_DONE);
	}

	if (mz0380_live_source_confirmed(dev))
		mz0380_no_signal_deactivate(dev);

	raw->delivered++;
	dev->raw_frames_delivered++;
	WRITE_ONCE(dev->pipeline_frames_delivered,
		   dev->pipeline_frames_delivered + 1);
	if (neutral)
		dev->raw_chroma_neutral++;
	mz0380_cadence_note(dev, dev->cadence_take,
			    &dev->cadence_take_prev_ns, timestamp);
	return true;
}

static bool mz0380_raw_slot_ready(struct mz0380_dev *dev, u32 idx)
{
	if (!mz0380_raw_frame_landed(dev, idx)) {
		dev->raw_bufs[idx].neutral_since_ns = 0;
		return false;
	}
	if (!mz0380_raw_frame_filled(dev, idx)) {
		dev->raw_bufs[idx].neutral_since_ns = 0;
		dev->raw_incomplete_tail++;
		return false;
	}
	if (!mz0380_raw_chroma_filled(dev, idx)) {
		dev->raw_incomplete_chroma++;
		return false;
	}
	return true;
}

static void mz0380_drain_raw_deliver(struct mz0380_dev *dev,
				     bool from_early_poll)
{
	unsigned int i, slot, newest = 0;
	bool found = false;
	u8 ready = 0;

	if (READ_ONCE(dev->pipeline_reconfigure_pending))
		return;

	for (i = 0; i < MZ0380_STREAM_NR_BUFS; i++)
		if (mz0380_raw_slot_ready(dev, i))
			ready |= BIT(i);
	if (ready || !from_early_poll)
		dev->cadence_ready[hweight8(ready)]++;

	if (!ready) {
		if (!from_early_poll)
			dev->raw_stub_completions++;
		return;
	}
	WRITE_ONCE(dev->raw_last_live, jiffies);
	if (hweight8(ready) > 1)
		dev->raw_multi_landed++;

	mutex_lock(&dev->delivery_lock);
	/*
	 * Newest-slot delivery: walk forward from raw_next_slot so the last
	 * matching slot is the newest completed frame in circular order.
	 * Re-poison any skipped older ready slots immediately so they never
	 * stay stuck ready.
	 */
	for (i = 0; i < MZ0380_STREAM_NR_BUFS; i++) {
		slot = (dev->raw_next_slot + i) % MZ0380_STREAM_NR_BUFS;
		if (ready & BIT(slot)) {
			newest = slot;
			found = true;
		}
	}
	if (found) {
		if (hweight8(ready) > 1) {
			for (i = 0; i < MZ0380_STREAM_NR_BUFS; i++) {
				slot = (dev->raw_next_slot + i) % MZ0380_STREAM_NR_BUFS;
				if (slot != newest && (ready & BIT(slot)))
					mz0380_raw_sentinel_repoison(dev, slot);
			}
		}
		if (mz0380_raw_deliver_slot(dev, newest)) {
			dev->raw_next_slot = (newest + 1) % MZ0380_STREAM_NR_BUFS;
			if (from_early_poll) {
				WRITE_ONCE(dev->raw_early_deliveries,
					   dev->raw_early_deliveries + 1);
				dev->raw_last_early_ns = ktime_get_ns();
			} else {
				WRITE_ONCE(dev->raw_irq_deliveries,
					   dev->raw_irq_deliveries + 1);
			}
		}
	}
	mutex_unlock(&dev->delivery_lock);
}

static void
mz0380_drain_frame_snapshot(struct mz0380_dev *dev,
			    const struct mz0380_frame_event *snapshot)
{
	bool want_raw = READ_ONCE(dev->pipeline_raw) &&
			mz0380_any_raw_streaming(dev);
	bool want_h264 = mz0380_any_h264_streaming(dev) || !want_raw;

	if (want_raw) {
		u64 last_early = dev->raw_last_early_ns;

		if (last_early && snapshot->timestamp_ns > last_early) {
			u64 delta = snapshot->timestamp_ns - last_early;

			if (delta < 25000000ULL) {
				WRITE_ONCE(dev->raw_early_lead_ns_sum,
					   dev->raw_early_lead_ns_sum + delta);
				WRITE_ONCE(dev->raw_early_lead_samples,
					   dev->raw_early_lead_samples + 1);
			}
			dev->raw_last_early_ns = 0;
		}
		WRITE_ONCE(dev->last_h264_frame_stamp, jiffies);
		mz0380_drain_raw_deliver(dev, false);
	}
	if (want_h264)
		mz0380_drain_h264_snapshot(dev, snapshot);
	if (READ_ONCE(dev->pipeline_substream) && dev->sub_capable)
		mz0380_drain_h264_sub_snapshot(dev, snapshot);
}

static void mz0380_dma_drain_video(struct mz0380_dev *dev)
{
	struct mz0380_frame_event snapshot;
	unsigned long event_flags, flags;
	unsigned int batch = 0;
	bool handled = false;

	for (;;) {
		while (mz0380_frame_event_pop(dev, &snapshot)) {
			handled = true;
			batch++;
			mz0380_drain_frame_snapshot(dev, &snapshot);
		}

		spin_lock_irqsave(&dev->frame_event_lock, flags);
		handled |= dev->frame_event_ack_deferred;
		dev->frame_event_ack_deferred = false;
		spin_unlock_irqrestore(&dev->frame_event_lock, flags);

		spin_lock_irqsave(&dev->event_lock, event_flags);
		spin_lock(&dev->frame_event_lock);
		if (dev->frame_event_tail != dev->frame_event_head ||
		    dev->frame_event_ack_deferred) {
			spin_unlock(&dev->frame_event_lock);
			spin_unlock_irqrestore(&dev->event_lock, event_flags);
			continue;
		}
		dev->frame_event_drain_scheduled = false;
		if (handled) {
			mz0380_enc_stat_ack(dev);
			if (READ_ONCE(dev->pipeline_substream))
				mz0380_enc_sub_stat_ack(dev);
		}
		if (batch)
			dev->cadence_batch[min(batch, 3u) - 1]++;
		spin_unlock(&dev->frame_event_lock);
		spin_unlock_irqrestore(&dev->event_lock, event_flags);
		return;
	}
}

void mz0380_drain_work_fn(struct work_struct *w)
{
	struct mz0380_dev *dev = container_of(w, struct mz0380_dev, drain_work);

	mz0380_dma_drain_video(dev);
}

void mz0380_raw_poll_work_fn(struct work_struct *w)
{
	struct mz0380_dev *dev = container_of(w, struct mz0380_dev,
					      raw_poll_work);

	if (!READ_ONCE(dev->frame_events_accepting) ||
	    !READ_ONCE(dev->pipeline_raw) ||
	    !mz0380_any_raw_streaming(dev))
		return;

	mz0380_drain_raw_deliver(dev, true);
}
