// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 videobuf2 queue ownership and multi-node stream lifecycle.
 *
 * Up to MZ0380_MAX_NODES independent V4L2 nodes share the single hardware DMA
 * pipeline. The first active STREAMON starts or attaches to the persistent
 * pipeline; additional concurrent nodes (e.g. OBS + Discord + autosplitter)
 * attach instantly with zero extra encoder spawns and receive frames scaled
 * and format-converted on the fly.
 */

#include "mz0380.h"

static int mz0380_queue_setup(struct vb2_queue *vq,
			      unsigned int *nbuffers, unsigned int *nplanes,
			      unsigned int sizes[], struct device *alloc_devs[])
{
	struct mz0380_node *node = vb2_get_drv_priv(vq);
	unsigned int size = mz0380_node_sizeimage(node);

	if (*nplanes)
		return sizes[0] < size ? -EINVAL : 0;

	*nplanes = 1;
	sizes[0] = size;
	*nbuffers = max(*nbuffers, 3u);
	return 0;
}

static int mz0380_buf_prepare(struct vb2_buffer *vb)
{
	struct mz0380_node *node = vb2_get_drv_priv(vb->vb2_queue);
	struct mz0380_dev *dev = node->dev;
	unsigned int size = mz0380_node_sizeimage(node);

	if (vb2_plane_size(vb, 0) < size) {
		dev_err(&dev->pci->dev, "node %u buffer too small (%lu < %u)\n",
			node->index, vb2_plane_size(vb, 0), size);
		return -EINVAL;
	}
	vb2_set_plane_payload(vb, 0, 0);
	return 0;
}

static void mz0380_buf_queue(struct vb2_buffer *vb)
{
	struct mz0380_node *node = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct mz0380_vb_buffer *buf =
		container_of(vbuf, struct mz0380_vb_buffer, vb);
	unsigned long flags;

	spin_lock_irqsave(&node->buf_lock, flags);
	list_add_tail(&buf->list, &node->buf_list);
	spin_unlock_irqrestore(&node->buf_lock, flags);
}

static void mz0380_return_buffers(struct mz0380_node *node,
				  enum vb2_buffer_state state)
{
	struct mz0380_vb_buffer *buf, *tmp;
	unsigned long flags;

	spin_lock_irqsave(&node->buf_lock, flags);
	list_for_each_entry_safe(buf, tmp, &node->buf_list, list) {
		list_del(&buf->list);
		vb2_buffer_done(&buf->vb.vb2_buf, state);
	}
	spin_unlock_irqrestore(&node->buf_lock, flags);
}

static int mz0380_start_placeholder_only(struct mz0380_dev *dev,
					 struct mz0380_node *node,
					 int lock_ret)
{
	if (!mz0380_stream_without_signal || !mz0380_persistent_h264)
		return lock_ret ?: -ENOLCK;
	if (!node->deliver_raw &&
	    (node->width != 1920 || node->height != 1080)) {
		dev_err(&dev->pci->dev,
			"no HDMI signal, and the H.264 NO SIGNAL picture is 1920x1080 while node %u is set up for %ux%u\n",
			node->index, node->width, node->height);
		return -EPIPE;
	}

	mz0380_signal_clear(dev);
	WRITE_ONCE(dev->pipeline_reconfigure_pending, false);
	WRITE_ONCE(dev->pipeline_start_failed, false);
	WRITE_ONCE(dev->raw_last_live, 0);
	mz0380_no_signal_activate(dev, "capture started without a source");
	mz0380_signal_recovery_start(dev);
	dev_info(&dev->pci->dev,
		 "capture started on node %u with no HDMI signal; showing NO SIGNAL until a source appears\n",
		 node->index);
	return 0;
}

static int mz0380_attach_pipeline(struct mz0380_dev *dev,
				  struct mz0380_node *node)
{
	if (!node->deliver_raw &&
	    !mz0380_h264_size_valid(dev, node->width, node->height)) {
		dev_err(&dev->pci->dev,
			"cannot attach H.264 %ux%u capture to the running %ux%u encoder\n",
			node->width, node->height,
			dev->pipeline_width, dev->pipeline_height);
		return -EBUSY;
	}
	if (!node->deliver_raw) {
		u32 out_w = (node->width == dev->pipeline_width &&
			     node->height == dev->pipeline_height) ?
			    0u : node->width;
		u32 out_h = out_w ? node->height : 0u;
		unsigned long flags;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		if (node->is_substream) {
			dev->capture.sub_out_width = out_w;
			dev->capture.sub_out_height = out_h;
		} else {
			dev->capture.enc_out_width = out_w;
			dev->capture.enc_out_height = out_h;
		}
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		mz0380_stream_update_enc(dev, node->is_substream, 0x2800u);
	}

	WRITE_ONCE(dev->last_h264_frame_stamp, jiffies);
	WRITE_ONCE(dev->raw_last_live, jiffies);
	dev->pipeline_attach_count++;
	WRITE_ONCE(dev->signal_recovering, true);
	mz0380_no_signal_activate(dev, "validating HDMI at reattachment");
	dev_dbg(&dev->pci->dev,
		"node %u attached to the running encoder (attachment %u, spawns %u)\n",
		node->index, dev->pipeline_attach_count, dev->encoder_spawns);
	mz0380_signal_recovery_start(dev);
	return 0;
}

static bool mz0380_use_recent_lock(struct mz0380_dev *dev, int ret)
{
	struct v4l2_dv_timings *t = &dev->last_good_timings;

	if ((ret != -ENOLCK && ret != -EAGAIN) || !dev->have_last_good ||
	    !time_before(jiffies, dev->last_good_stamp +
			 msecs_to_jiffies(MZ0380_SIGNAL_CACHE_MS)))
		return false;

	dev->signal_locked = true;
	dev->detected_timings = *t;
	dev->capture.source_width = t->bt.width;
	dev->capture.source_height = t->bt.height;
	dev->capture.source_fps = mz0380_source_fps(t);
	dev->capture.source_interlaced = t->bt.interlaced;
	dev_info(&dev->pci->dev,
		 "no live HDMI lock (%d); starting with the %ux%u%c detected %ums ago\n",
		 ret, t->bt.width, t->bt.height, t->bt.interlaced ? 'i' : 'p',
		 jiffies_to_msecs(jiffies - dev->last_good_stamp));
	return true;
}

static int mz0380_check_geometry(struct mz0380_dev *dev,
				 struct mz0380_node *node)
{
	u32 sw = dev->capture.source_width, sh = dev->capture.source_height;

	/* Raw nodes scale on copy, so any negotiated size works. */
	if (node->deliver_raw)
		return 0;
	/*
	 * Hardware H.264 scaler (SET_ENC 0x2d enc[6]) handles any valid
	 * scaled target (160..1920 x 120..1088) in addition to native geometry.
	 */
	if (!dev->signal_locked || !sw || !sh ||
	    (sw == node->width && sh == node->height) ||
	    mz0380_h264_size_valid(dev, node->width, node->height))
		return 0;

	dev_err(&dev->pci->dev,
		"HDMI source is %ux%u but H.264 node %u is set up for %ux%u\n",
		sw, sh, node->index, node->width, node->height);
	mz0380_signal_event(dev);
	return -EPIPE;
}

static int mz0380_start_fresh(struct mz0380_dev *dev, struct mz0380_node *node)
{
	struct v4l2_dv_timings live;
	bool locked;
	int ret;

	if (mz0380_stream_without_signal && mz0380_persistent_h264) {
		ret = mz0380_mst3367_read_lock(dev, &locked, false);
		if (!ret && !locked)
			return mz0380_start_placeholder_only(dev, node, -ENOLCK);
	}

	ret = mz0380_query_signal(dev, &live);
	if (ret && !mz0380_use_recent_lock(dev, ret)) {
		if (mz0380_stream_without_signal)
			return mz0380_start_placeholder_only(dev, node, ret);
		dev_warn(&dev->pci->dev,
			 "no HDMI signal locked (%d) - check the source\n",
			 ret);
		return ret;
	}

	ret = mz0380_check_geometry(dev, node);
	if (ret)
		return ret;

	if (!node->deliver_raw) {
		u32 sw = dev->capture.source_width;
		u32 sh = dev->capture.source_height;
		u32 out_w = (sw && sh && node->width == sw &&
			     node->height == sh) ? 0u : node->width;
		u32 out_h = out_w ? node->height : 0u;
		unsigned long flags;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		if (node->is_substream) {
			dev->capture.sub_out_width = out_w;
			dev->capture.sub_out_height = out_h;
		} else {
			dev->capture.enc_out_width = out_w;
			dev->capture.enc_out_height = out_h;
		}
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
	}

	WRITE_ONCE(dev->last_h264_frame_stamp, jiffies);
	WRITE_ONCE(dev->raw_last_live, jiffies);
	ret = mz0380_dma_start(dev);
	if (ret) {
		dev_err(&dev->pci->dev, "encoder start failed (%d)\n", ret);
		return ret;
	}
	mz0380_signal_recovery_start(dev);
	return 0;
}

static int mz0380_start_streaming(struct vb2_queue *vq, unsigned int count)
{
	struct mz0380_node *node = vb2_get_drv_priv(vq);
	struct mz0380_dev *dev = node->dev;
	u16 command;
	int prev;
	int ret;

	/* Wait for any post-S3 handshake work to complete before locking dev. */
	flush_work(&dev->resume_work);

	/* Lock order is always node->lock -> dev->lock. */
	mutex_lock(&dev->lock);

	ret = pci_read_config_word(dev->pci, PCI_COMMAND, &command);
	if (mz0380_fault_inject == MZ0380_INJECT_BUSMASTER_OFF)
		command &= ~PCI_COMMAND_MASTER;
	if (ret || command == 0xffff || !(command & PCI_COMMAND_MASTER)) {
		dev->busmaster_refusals++;
		dev_warn(&dev->pci->dev,
			 "capture refused: PCI bus mastering is disabled or inaccessible\n");
		ret = -EIO;
		goto err_unlock;
	}

	if (!dev->dma_armed) {
		dev_warn(&dev->pci->dev,
			 "cannot stream: DMA setup failed at load (see the earlier messages)\n");
		ret = -ENODEV;
		goto err_unlock;
	}
	if (dev->fw_state != MZ0380_FW_STATE_READY) {
		dev_warn(&dev->pci->dev,
			 "cannot stream: card handshake %s\n",
			 mz0380_fw_state_name(dev->fw_state));
		ret = -EIO;
		goto err_unlock;
	}

	if (node->is_substream && !dev->sub_capable) {
		dev_warn(&dev->pci->dev,
			 "cannot stream on substream node %u: H.264 substream DMA window unavailable\n",
			 node->index);
		ret = -ENODEV;
		goto err_unlock;
	}

	node->video_sequence = 0;
	WRITE_ONCE(node->h264_waiting_for_idr, true);

	prev = atomic_read(&dev->active_streams);
	if (prev > 0) {
		u32 fourcc = mz0380_node_pixelformat(node);

		/* Another node is already driving the single hardware pipeline! */
		if (node->is_substream && READ_ONCE(dev->pipeline_running) &&
		    !READ_ONCE(dev->pipeline_substream)) {
			dev_info(&dev->pci->dev,
				 "start substream node first or restart capture so encoder launches with bitstream_num=2\n");
			ret = -EBUSY;
			goto err_unlock;
		}
		if (node->deliver_raw && READ_ONCE(dev->pipeline_running) &&
		    !READ_ONCE(dev->pipeline_raw)) {
			dev_warn(&dev->pci->dev,
				 "node %u wants raw capture but running pipeline is H.264-only\n",
				 node->index);
			ret = -EBUSY;
			goto err_unlock;
		}
		if (!node->deliver_raw && READ_ONCE(dev->pipeline_running)) {
			u32 out_w, out_h;

			if (!mz0380_h264_size_valid(dev, node->width,
						    node->height)) {
				dev_warn(&dev->pci->dev,
					 "H.264 node %u (%ux%u) is not a valid hardware-scaled size\n",
					 node->index, node->width, node->height);
				ret = -EBUSY;
				goto err_unlock;
			}
			out_w = (node->width == dev->pipeline_width &&
				 node->height == dev->pipeline_height) ?
				0u : node->width;
			out_h = out_w ? node->height : 0u;
			{
				unsigned long flags;

				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				if (node->is_substream) {
					dev->capture.sub_out_width = out_w;
					dev->capture.sub_out_height = out_h;
				} else {
					dev->capture.enc_out_width = out_w;
					dev->capture.enc_out_height = out_h;
				}
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
			}
			mz0380_stream_update_enc(dev, node->is_substream,
						 0x2800u);
		}
		WRITE_ONCE(node->streaming, true);
		atomic_inc(&dev->active_streams);
		dev_info(&dev->pci->dev,
			 "node %u joined live pipeline (%ux%u %4.4s%s, %d active consumers, 0 extra spawns)\n",
			 node->index, node->width, node->height,
			 (char *)&fourcc,
			 node->is_substream ? " substream" : "",
			 atomic_read(&dev->active_streams));
		mutex_unlock(&dev->lock);
		return 0;
	}

	/* First active consumer: publish streaming state and start/attach hardware. */
	WRITE_ONCE(node->streaming, true);
	atomic_inc(&dev->active_streams);
	mz0380_encoder_ctrls_grab(dev, true);

	if (mz0380_persistent_h264 && READ_ONCE(dev->pipeline_running) &&
	    (READ_ONCE(dev->pipeline_reconfigure_pending) ||
	     mz0380_pipeline_config_stale(dev))) {
		dev_info(&dev->pci->dev,
			 "source or format changed; restarting the encoder for this capture (one encoder spawn)\n");
		mz0380_dma_stop(dev);
	}

	if (mz0380_persistent_h264 && READ_ONCE(dev->pipeline_running) &&
	    !READ_ONCE(dev->pipeline_frames_delivered) &&
	    READ_ONCE(dev->last_h264_frame_stamp) &&
	    time_after_eq(jiffies, READ_ONCE(dev->last_h264_frame_stamp) +
			  msecs_to_jiffies(5000)) &&
	    dev->silent_restarts < MZ0380_MAX_SILENT_RESTARTS) {
		dev->silent_restarts++;
		dev_warn(&dev->pci->dev,
			 "running pipeline delivered 0 frames; restarting encoder instead of re-attaching (%u/%u)\n",
			 dev->silent_restarts, MZ0380_MAX_SILENT_RESTARTS);
		mz0380_dma_stop(dev);
	}

	if (mz0380_persistent_h264 && READ_ONCE(dev->pipeline_running))
		ret = mz0380_attach_pipeline(dev, node);
	else
		ret = mz0380_start_fresh(dev, node);
	if (!ret) {
		mutex_unlock(&dev->lock);
		return 0;
	}

	WRITE_ONCE(node->streaming, false);
	atomic_dec(&dev->active_streams);
	mz0380_encoder_ctrls_grab(dev, false);
err_unlock:
	mutex_unlock(&dev->lock);
	mz0380_return_buffers(node, VB2_BUF_STATE_QUEUED);
	return ret;
}

static void mz0380_stop_streaming(struct vb2_queue *vq)
{
	struct mz0380_node *node = vb2_get_drv_priv(vq);
	struct mz0380_dev *dev = node->dev;
	int remaining;

	mutex_lock(&dev->lock);
	if (!READ_ONCE(node->streaming)) {
		mutex_unlock(&dev->lock);
		mz0380_return_buffers(node, VB2_BUF_STATE_ERROR);
		return;
	}
	WRITE_ONCE(node->streaming, false);
	remaining = atomic_dec_return(&dev->active_streams);

	if (remaining > 0) {
		/*
		 * Wait out any delivery already copying into this node while
		 * letting every other active node keep streaming uninterrupted.
		 */
		smp_mb();
		mutex_lock(&dev->delivery_lock);
		mutex_unlock(&dev->delivery_lock);
		dev_dbg(&dev->pci->dev,
			"node %u stopped (%d consumer(s) still active)\n",
			node->index, remaining);
	} else {
		mz0380_encoder_ctrls_grab(dev, false);
		mz0380_signal_recovery_stop(dev);
		if (mz0380_persistent_h264 && READ_ONCE(dev->pipeline_running)) {
			smp_mb();
			flush_work(&dev->drain_work);
			dev_dbg(&dev->pci->dev,
				"all nodes detached; encoder keeps running for next capture\n");
		} else {
			mz0380_dma_stop(dev);
		}
	}
	mutex_unlock(&dev->lock);
	mz0380_return_buffers(node, VB2_BUF_STATE_ERROR);
}

const struct vb2_ops mz0380_qops = {
	.queue_setup     = mz0380_queue_setup,
	.buf_prepare     = mz0380_buf_prepare,
	.buf_queue       = mz0380_buf_queue,
	.start_streaming = mz0380_start_streaming,
	.stop_streaming  = mz0380_stop_streaming,
#ifdef MZ0380_HAVE_VB2_WAIT_OPS
	.wait_prepare    = vb2_ops_wait_prepare,
	.wait_finish     = vb2_ops_wait_finish,
#endif
};
