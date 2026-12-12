// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Host-side NO SIGNAL picture for every active V4L2 node (YU12 / NV12 / YV12 /
 * YUYV at any resolution, plus 1080p H.264 IDR).
 */

#include "mz0380.h"
#include "mz0380-no-signal-data.h"

#define MZ0380_GLYPH_W		5
#define MZ0380_GLYPH_H		7
#define MZ0380_TEXT_Y		200	/* luma of the lettering */
#define MZ0380_BLACK_Y		16
#define MZ0380_NEUTRAL_UV	128

/* "NO SIGNAL" in a 5x7 font, one byte per row, bit 4 = leftmost column. */
static const u8 mz0380_no_signal_text[][MZ0380_GLYPH_H] = {
	{ 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 },	/* N */
	{ 0x0e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0e },	/* O */
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },	/*   */
	{ 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e },	/* S */
	{ 0x0e, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0e },	/* I */
	{ 0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f },	/* G */
	{ 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 },	/* N */
	{ 0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 },	/* A */
	{ 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f },	/* L */
};

static unsigned long mz0380_no_signal_interval(void)
{
	return max_t(unsigned long, 1,
		     msecs_to_jiffies(1000 / MZ0380_NO_SIGNAL_FPS));
}

/* 75% SMPTE color bars (White, Yellow, Cyan, Green, Magenta, Red, Blue) in BT.601 YUV */
static const struct {
	u8 y, u, v;
} mz0380_smpte_bars[7] = {
	{ 180, 128, 128 },	/* 75% White   */
	{ 162,  44, 142 },	/* Yellow      */
	{ 131, 156,  44 },	/* Cyan        */
	{ 112,  72,  58 },	/* Green       */
	{  84, 184, 198 },	/* Magenta     */
	{  65, 100, 212 },	/* Red         */
	{  35, 212, 114 },	/* Blue        */
};

static void mz0380_no_signal_render_bars(void *dst, u32 fourcc,
					 u32 width, u32 height)
{
	u32 y, x;

	if (fourcc == V4L2_PIX_FMT_YUYV) {
		for (y = 0; y < height; y++) {
			u8 *row = (u8 *)dst + (size_t)y * width * 2;

			for (x = 0; x + 1 < width; x += 2) {
				unsigned int b0 = min(6u, (x * 7u) / width);
				unsigned int b1 = min(6u, ((x + 1u) * 7u) / width);

				row[2 * x]     = mz0380_smpte_bars[b0].y;
				row[2 * x + 1] = mz0380_smpte_bars[b0].u;
				row[2 * x + 2] = mz0380_smpte_bars[b1].y;
				row[2 * x + 3] = mz0380_smpte_bars[b0].v;
			}
		}
		return;
	}

	{
		size_t frame = mz0380_raw_frame_bytes_for(width, height);
		size_t luma = frame / 3 * 2;
		size_t csize = (frame - luma) / 2;
		u32 stride = luma / height;
		u32 cstride = stride / 2;
		u8 *py = dst;
		u8 *pc = py + luma;

		for (y = 0; y < height; y++) {
			u8 *row = py + (size_t)y * stride;

			for (x = 0; x < width; x++)
				row[x] = mz0380_smpte_bars[min(6u, (x * 7u) / width)].y;
			if (stride > width)
				memset(row + width, MZ0380_BLACK_Y, stride - width);
		}
		for (y = 0; y < height / 2; y++) {
			if (fourcc == V4L2_PIX_FMT_NV12) {
				u8 *uv = pc + (size_t)y * stride;

				for (x = 0; x < width / 2; x++) {
					unsigned int b = min(6u, (x * 14u) / width);

					uv[2 * x]     = mz0380_smpte_bars[b].u;
					uv[2 * x + 1] = mz0380_smpte_bars[b].v;
				}
				if (stride > width)
					memset(uv + width, MZ0380_NEUTRAL_UV, stride - width);
			} else {
				u8 *du = (fourcc == V4L2_PIX_FMT_YVU420) ?
					 (pc + csize + (size_t)y * cstride) :
					 (pc + (size_t)y * cstride);
				u8 *dv = (fourcc == V4L2_PIX_FMT_YVU420) ?
					 (pc + (size_t)y * cstride) :
					 (pc + csize + (size_t)y * cstride);

				for (x = 0; x < width / 2; x++) {
					unsigned int b = min(6u, (x * 14u) / width);

					du[x] = mz0380_smpte_bars[b].u;
					dv[x] = mz0380_smpte_bars[b].v;
				}
				if (cstride > width / 2) {
					memset(du + width / 2, MZ0380_NEUTRAL_UV,
					       cstride - width / 2);
					memset(dv + width / 2, MZ0380_NEUTRAL_UV,
					       cstride - width / 2);
				}
			}
		}
	}
}

static void mz0380_no_signal_render_raw(void *dst, u32 fourcc,
					u32 width, u32 height, u8 pattern)
{
	const unsigned int chars = ARRAY_SIZE(mz0380_no_signal_text);
	const unsigned int cols = chars * (MZ0380_GLYPH_W + 1) - 1;
	unsigned int scale = max(1u, width / 3 / cols);
	unsigned int x0 = (width - min(width, cols * scale)) / 2;
	unsigned int y0 = (height - min(height, MZ0380_GLYPH_H * scale)) / 2;
	unsigned int c, row, bit, line;

	if (pattern == MZ0380_NOSIG_COLORBARS) {
		mz0380_no_signal_render_bars(dst, fourcc, width, height);
		return;
	}

	if (fourcc == V4L2_PIX_FMT_YUYV) {
		u16 black = (u16)MZ0380_BLACK_Y | ((u16)MZ0380_NEUTRAL_UV << 8);
		u16 *px = dst;
		size_t total = (size_t)width * height;
		size_t i;

		for (i = 0; i < total; i++)
			px[i] = black;
		if (pattern == MZ0380_NOSIG_BLACK)
			return;

		for (c = 0; c < chars; c++) {
			for (row = 0; row < MZ0380_GLYPH_H; row++) {
				for (bit = 0; bit < MZ0380_GLYPH_W; bit++) {
					unsigned int x = x0 + (c * (MZ0380_GLYPH_W + 1) +
							       bit) * scale;
					unsigned int dx;

					if (!(mz0380_no_signal_text[c][row] &
					      BIT(MZ0380_GLYPH_W - 1 - bit)))
						continue;
					if (x + scale > width)
						continue;
					for (line = 0; line < scale; line++) {
						u32 py = y0 + row * scale + line;

						if (py >= height)
							continue;
						for (dx = 0; dx < scale; dx++)
							((u8 *)dst)[((size_t)py * width + x + dx) * 2] =
								MZ0380_TEXT_Y;
					}
				}
			}
		}
		return;
	}

	{
		size_t frame = mz0380_raw_frame_bytes_for(width, height);
		size_t luma = frame / 3 * 2;
		u32 stride = luma / height;
		u8 *y = dst;

		memset(y, MZ0380_BLACK_Y, luma);
		memset(y + luma, MZ0380_NEUTRAL_UV, frame - luma);
		if (pattern == MZ0380_NOSIG_BLACK)
			return;

		for (c = 0; c < chars; c++) {
			for (row = 0; row < MZ0380_GLYPH_H; row++) {
				for (bit = 0; bit < MZ0380_GLYPH_W; bit++) {
					unsigned int x = x0 + (c * (MZ0380_GLYPH_W + 1) +
							       bit) * scale;

					if (!(mz0380_no_signal_text[c][row] &
					      BIT(MZ0380_GLYPH_W - 1 - bit)))
						continue;
					if (x + scale > width)
						continue;
					for (line = 0; line < scale; line++) {
						u32 py = y0 + row * scale + line;

						if (py < height)
							memset(y + (size_t)py * stride + x,
							       MZ0380_TEXT_Y, scale);
					}
				}
			}
		}
	}
}

static bool mz0380_raw_source_live(struct mz0380_dev *dev)
{
	unsigned long last = READ_ONCE(dev->raw_last_live);

	return last && time_before(jiffies,
				   last + msecs_to_jiffies(MZ0380_RAW_LIVE_MS));
}

static size_t mz0380_no_signal_node_len(const struct mz0380_node *node)
{
	if (READ_ONCE(node->deliver_raw))
		return mz0380_raw_frame_bytes_for_fmt(node->raw_fourcc,
						      node->width,
						      node->height);
	if (node->width != 1920 || node->height != 1080)
		return 0;
	return mz0380_no_signal_h264_len;
}

static void mz0380_no_signal_deliver_node(struct mz0380_dev *dev,
					  struct mz0380_node *node,
					  u64 timestamp)
{
	size_t len = mz0380_no_signal_node_len(node);
	struct mz0380_vb_buffer *vbuf;
	unsigned long flags;
	void *dst;

	if (!len)
		return;

	spin_lock_irqsave(&node->buf_lock, flags);
	vbuf = list_first_entry_or_null(&node->buf_list,
					struct mz0380_vb_buffer, list);
	if (vbuf)
		list_del(&vbuf->list);
	spin_unlock_irqrestore(&node->buf_lock, flags);
	if (!vbuf) {
		dev->no_signal_frames_missed++;
		return;
	}

	dst = vb2_plane_vaddr(&vbuf->vb.vb2_buf, 0);
	if (!dst || vb2_plane_size(&vbuf->vb.vb2_buf, 0) < len) {
		dev->no_signal_frames_missed++;
		vb2_set_plane_payload(&vbuf->vb.vb2_buf, 0, 0);
		vb2_buffer_done(&vbuf->vb.vb2_buf, VB2_BUF_STATE_ERROR);
		return;
	}

	if (READ_ONCE(node->deliver_raw)) {
		mz0380_no_signal_render_raw(dst, node->raw_fourcc,
					    node->width, node->height,
					    READ_ONCE(dev->no_signal_pattern));
		dev->no_signal_raw_frames++;
	} else {
		memcpy(dst, mz0380_no_signal_h264, len);
		dev->no_signal_frames_delivered++;
	}
	vb2_set_plane_payload(&vbuf->vb.vb2_buf, 0, len);
	vbuf->vb.vb2_buf.timestamp = timestamp;
	vbuf->vb.field = mz0380_current_field(dev);
	vbuf->vb.sequence = node->video_sequence++;
	vbuf->vb.flags &= ~(V4L2_BUF_FLAG_PFRAME | V4L2_BUF_FLAG_BFRAME);
	vbuf->vb.flags |= V4L2_BUF_FLAG_KEYFRAME;
	vb2_buffer_done(&vbuf->vb.vb2_buf, VB2_BUF_STATE_DONE);
}

static void mz0380_no_signal_work_fn(struct work_struct *work)
{
	struct mz0380_dev *dev = container_of(to_delayed_work(work),
					      struct mz0380_dev, no_signal_work);
	bool raw_live = mz0380_raw_source_live(dev);
	u64 ts = ktime_get_ns();
	unsigned int i;

	mutex_lock(&dev->delivery_lock);
	if (mz0380_any_streaming(dev) && READ_ONCE(dev->no_signal_active)) {
		for (i = 0; i < dev->nr_nodes; i++) {
			struct mz0380_node *n = &dev->nodes[i];

			if (!READ_ONCE(n->streaming))
				continue;
			if (READ_ONCE(n->deliver_raw) && raw_live)
				continue;
			mz0380_no_signal_deliver_node(dev, n, ts);
		}
	}
	mutex_unlock(&dev->delivery_lock);

	if (mz0380_any_streaming(dev) && READ_ONCE(dev->no_signal_active))
		mod_delayed_work(MZ0380_SYSTEM_WQ, &dev->no_signal_work,
				 mz0380_no_signal_interval());
}

void mz0380_no_signal_init(struct mz0380_dev *dev)
{
	INIT_DELAYED_WORK(&dev->no_signal_work, mz0380_no_signal_work_fn);
}

void mz0380_no_signal_activate(struct mz0380_dev *dev, const char *reason)
{
	bool was_active = READ_ONCE(dev->no_signal_active);
	unsigned int i;

	WRITE_ONCE(dev->no_signal_active, true);
	WRITE_ONCE(dev->h264_waiting_for_idr, true);
	for (i = 0; i < dev->nr_nodes; i++)
		WRITE_ONCE(dev->nodes[i].h264_waiting_for_idr, true);
	if (was_active)
		return;
	dev_dbg(&dev->pci->dev, "NO SIGNAL picture armed (%s)\n", reason);
	if (mz0380_any_streaming(dev))
		mod_delayed_work(MZ0380_SYSTEM_WQ, &dev->no_signal_work, 0);
}

void mz0380_no_signal_deactivate(struct mz0380_dev *dev)
{
	if (!READ_ONCE(dev->no_signal_active))
		return;
	WRITE_ONCE(dev->no_signal_active, false);
	cancel_delayed_work(&dev->no_signal_work);
	dev_dbg(&dev->pci->dev, "NO SIGNAL picture ended at a live frame\n");
}

void mz0380_no_signal_stop(struct mz0380_dev *dev)
{
	WRITE_ONCE(dev->no_signal_active, false);
	cancel_delayed_work_sync(&dev->no_signal_work);
}
