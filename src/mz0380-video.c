// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 multi-node V4L2 capture interface: formats, inputs, controls and
 * simultaneous node registration (OBS + Discord + autosplitter without EBUSY).
 */

#include <linux/string.h>

#include <media/v4l2-event.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>

#include "mz0380.h"

#define MZ0380_READ_BUFFERS	2
#define MZ0380_CID_SUB_BITRATE	(MZ0380_CID_BASE + 9)
#define MZ0380_CID_SUB_GOP	(MZ0380_CID_BASE + 10)

static const struct mz0380_mode mz0380_modes[] = {
	{ 1920, 1200 },
	{ 1920, 1080 },
	{ 1680, 1050 },
	{ 1600,  900 },
	{ 1440,  900 },
	{ 1366,  768 },
	{ 1360,  768 },
	{ 1280, 1024 },
	{ 1280,  960 },
	{ 1280,  720 },
	{ 1024,  768 },
	{  800,  600 },
	{  720,  576 },
	{  720,  480 },
	{  640,  480 },
	{  720,  288 },
	{  720,  240 },
};

/*
 * Uncompressed formats offered per node: YU12 (native card I420), NV12, YUYV
 * (for apps/Discord/browsers that prefer packed 4:2:2), and YV12, plus H.264.
 */
static const u32 mz0380_raw_formats[] = {
	V4L2_PIX_FMT_YUV420,
	V4L2_PIX_FMT_NV12,
	V4L2_PIX_FMT_YUYV,
	V4L2_PIX_FMT_YVU420,
};

const struct mz0380_mode *mz0380_find_mode(u32 width, u32 height)
{
	const struct mz0380_mode *best = &mz0380_modes[0];
	u64 best_delta = U64_MAX;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(mz0380_modes); i++) {
		u64 delta = abs((int)mz0380_modes[i].width - (int)width) +
			    abs((int)mz0380_modes[i].height - (int)height);

		if (delta < best_delta) {
			best = &mz0380_modes[i];
			best_delta = delta;
		}
	}
	return best;
}

bool mz0380_is_raw_fourcc(u32 fourcc)
{
	return fourcc == V4L2_PIX_FMT_YUV420 ||
	       fourcc == V4L2_PIX_FMT_YVU420 ||
	       fourcc == V4L2_PIX_FMT_NV12 ||
	       fourcc == V4L2_PIX_FMT_YUYV;
}

static bool mz0380_is_supported_fourcc(u32 fourcc)
{
	return mz0380_is_raw_fourcc(fourcc) || fourcc == V4L2_PIX_FMT_H264;
}

static struct v4l2_fract mz0380_reported_interval(struct mz0380_dev *dev,
						  bool raw)
{
	struct v4l2_fract interval = {
		.denominator = READ_ONCE(dev->capture.source_fps) ?: 60,
	};

	if (raw) {
		interval.numerator = (mz0380_post_skip & 0xffu) + 1u;
		return interval;
	}

	{
		u32 divisor = mz0380_h264_frame_divisor;

		if (divisor == 1 || divisor > U8_MAX)
			divisor = 2;
		interval.numerator = divisor ?: 1;
	}
	return interval;
}

static u32 mz0380_pixelformat_for(bool raw, u32 raw_fourcc)
{
	if (!raw)
		return V4L2_PIX_FMT_H264;
	return raw_fourcc ?: V4L2_PIX_FMT_YUV420;
}

static u32 mz0380_sizeimage_for(bool raw, bool sub, u32 raw_fourcc,
				u32 width, u32 height)
{
	if (raw)
		return mz0380_raw_frame_bytes_for_fmt(
			raw_fourcc ?: V4L2_PIX_FMT_YUV420, width, height);
	if (sub)
		return MZ0380_SUB_SET_BUF_SIZE - 4096 +
		       MZ0380_H264_PARAMETER_SETS_MAX;
	return MZ0380_H264_SET_BUF_SIZE - 4096 + MZ0380_H264_PARAMETER_SETS_MAX;
}

u32 mz0380_node_pixelformat(const struct mz0380_node *node)
{
	return mz0380_pixelformat_for(node->deliver_raw, node->raw_fourcc);
}

u32 mz0380_node_sizeimage(const struct mz0380_node *node)
{
	return mz0380_sizeimage_for(node->deliver_raw, node->is_substream,
				    node->raw_fourcc, node->width,
				    node->height);
}

u32 mz0380_current_pixelformat(struct mz0380_dev *dev)
{
	if (dev->nr_nodes)
		return mz0380_node_pixelformat(&dev->nodes[0]);
	return mz0380_pixelformat_for(dev->deliver_raw, dev->raw_fourcc);
}

u32 mz0380_current_sizeimage(struct mz0380_dev *dev)
{
	if (dev->nr_nodes)
		return mz0380_node_sizeimage(&dev->nodes[0]);
	return mz0380_sizeimage_for(dev->deliver_raw, false, dev->raw_fourcc,
				    dev->capture.width, dev->capture.height);
}

static void mz0380_fill_pix_format_for(struct mz0380_dev *dev,
				       struct v4l2_pix_format *pix, bool raw,
				       bool sub, u32 raw_fourcc, u32 width,
				       u32 height)
{
	u32 fourcc = mz0380_pixelformat_for(raw, raw_fourcc);

	memset(pix, 0, sizeof(*pix));
	pix->pixelformat = fourcc;
	pix->width = width;
	pix->height = height;
	if (!raw)
		pix->bytesperline = 0;
	else if (fourcc == V4L2_PIX_FMT_YUYV)
		pix->bytesperline = width * 2;
	else
		pix->bytesperline = ALIGN(width, 16);
	pix->field = mz0380_current_field(dev);
	pix->sizeimage = mz0380_sizeimage_for(raw, sub, raw_fourcc,
					      width, height);
	{
		u8 mat_ov = READ_ONCE(dev->color_matrix_override);
		u8 rng_ov = READ_ONCE(dev->rgb_range_override);
		bool bt601 = (mat_ov == MZ0380_CMATRIX_BT601) ||
			     (mat_ov == MZ0380_CMATRIX_AUTO && height <= 576);
		bool full = (rng_ov == V4L2_DV_RGB_RANGE_FULL) ||
			    (rng_ov == V4L2_DV_RGB_RANGE_AUTO && raw &&
			     mz0380_raw_full_range);

		if (bt601) {
			pix->colorspace = V4L2_COLORSPACE_SMPTE170M;
			pix->ycbcr_enc = V4L2_YCBCR_ENC_601;
		} else {
			pix->colorspace = V4L2_COLORSPACE_REC709;
			pix->ycbcr_enc = V4L2_YCBCR_ENC_709;
		}
		pix->quantization = full ? V4L2_QUANTIZATION_FULL_RANGE :
					   V4L2_QUANTIZATION_LIM_RANGE;
	}
	pix->xfer_func = V4L2_XFER_FUNC_709;
}

static void mz0380_fill_node_pix_format(struct mz0380_node *node,
					struct v4l2_pix_format *pix)
{
	mz0380_fill_pix_format_for(node->dev, pix, node->deliver_raw,
				   node->is_substream, node->raw_fourcc,
				   node->width, node->height);
}

static int mz0380_querycap(struct file *file, void *priv,
			   struct v4l2_capability *cap)
{
	struct mz0380_node *node = video_drvdata(file);
	struct mz0380_dev *dev = node->dev;

	strscpy(cap->driver, "mz0380", sizeof(cap->driver));
	if (node->is_substream)
		strscpy(cap->card, "HD60 Pro HDMI H.264 Substream",
			sizeof(cap->card));
	else if (node->index == 0)
		strscpy(cap->card, mz0380_boards[dev->board].name,
			sizeof(cap->card));
	else
		snprintf(cap->card, sizeof(cap->card), "%s (%u)",
			 mz0380_boards[dev->board].name, node->index + 1);
	snprintf(cap->bus_info, sizeof(cap->bus_info), "PCI:%s",
		 pci_name(dev->pci));
	return 0;
}

static int mz0380_enum_fmt_vid_cap(struct file *file, void *priv,
				   struct v4l2_fmtdesc *f)
{
	struct mz0380_node *node = video_drvdata(file);
	unsigned int raw_count = ARRAY_SIZE(mz0380_raw_formats);
	unsigned int h264_index = mz0380_raw_deliver ? raw_count : 0;
	unsigned int raw_index;

	if (node->is_substream) {
		if (f->index != 0)
			return -EINVAL;
		f->pixelformat = V4L2_PIX_FMT_H264;
		return 0;
	}

	if (f->index > raw_count)
		return -EINVAL;

	if (f->index == h264_index) {
		f->pixelformat = V4L2_PIX_FMT_H264;
		return 0;
	}
	raw_index = mz0380_raw_deliver ? f->index : f->index - 1;
	f->pixelformat = mz0380_raw_formats[raw_index];
	return 0;
}

static int mz0380_g_fmt_vid_cap(struct file *file, void *priv,
				struct v4l2_format *f)
{
	struct mz0380_node *node = video_drvdata(file);

	mz0380_fill_node_pix_format(node, &f->fmt.pix);
	return 0;
}

static void mz0380_h264_clamp_size(struct mz0380_dev *dev, u32 *width,
				   u32 *height)
{
	u32 sw = dev->capture.source_width;
	u32 sh = dev->capture.source_height;
	u32 w = *width;
	u32 h = *height;

	if (sw && sh && w == sw && h == sh)
		return;
	w = clamp_t(u32, w, MZ0380_H264_MIN_WIDTH, MZ0380_H264_MAX_WIDTH);
	w = clamp_t(u32, (w + 8u) & ~15u, MZ0380_H264_MIN_WIDTH,
		    MZ0380_H264_MAX_WIDTH);
	h = clamp_t(u32, h, MZ0380_H264_MIN_HEIGHT, MZ0380_H264_MAX_HEIGHT);
	h = clamp_t(u32, (h + 4u) & ~7u, MZ0380_H264_MIN_HEIGHT,
		    MZ0380_H264_MAX_HEIGHT);
	*width = w;
	*height = h;
}

static void mz0380_resolve_fmt(struct mz0380_node *node,
			       const struct v4l2_pix_format *pix,
			       bool *raw, u32 *raw_fourcc,
			       u32 *out_w, u32 *out_h)
{
	struct mz0380_dev *dev = node->dev;
	u32 width = pix->width, height = pix->height;

	*raw = node->deliver_raw;
	*raw_fourcc = node->raw_fourcc;
	if (node->is_substream) {
		*raw = false;
	} else if (mz0380_is_supported_fourcc(pix->pixelformat)) {
		*raw = mz0380_is_raw_fourcc(pix->pixelformat);
		if (*raw)
			*raw_fourcc = pix->pixelformat;
	}

	/*
	 * Raw nodes scale in-copy to any discrete mode; H.264 main & substream
	 * nodes drive the card's hardware scaler (SET_ENC 0x2d enc[6]) to any
	 * aligned 160..1920 x 120..1088 target (or native HDMI input geometry).
	 */
	if (*raw) {
		const struct mz0380_mode *mode;

		if (!width || !height) {
			width = dev->capture.source_width ?: node->width;
			height = dev->capture.source_height ?: node->height;
		}
		mode = mz0380_find_mode(width, height);
		*out_w = mode->width;
		*out_h = mode->height;
		return;
	}

	if (!width || !height) {
		if (dev->timings_set_by_user) {
			width = dev->set_timings.bt.width;
			height = dev->set_timings.bt.height;
		} else {
			width = dev->capture.source_width ?: node->width;
			height = dev->capture.source_height ?: node->height;
		}
	}
	mz0380_h264_clamp_size(dev, &width, &height);
	*out_w = width;
	*out_h = height;
}

static int mz0380_try_fmt_vid_cap(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	struct mz0380_node *node = video_drvdata(file);
	u32 raw_fourcc, width, height;
	bool raw;

	mz0380_resolve_fmt(node, &f->fmt.pix, &raw, &raw_fourcc,
			   &width, &height);
	mz0380_fill_pix_format_for(node->dev, &f->fmt.pix, raw,
				   node->is_substream, raw_fourcc,
				   width, height);
	return 0;
}

static int mz0380_s_fmt_vid_cap(struct file *file, void *priv,
				struct v4l2_format *f)
{
	struct mz0380_node *node = video_drvdata(file);
	struct mz0380_dev *dev = node->dev;
	u32 raw_fourcc, width, height;
	bool raw, changed;
	int ret = 0;

	mutex_lock(&dev->lock);
	mz0380_resolve_fmt(node, &f->fmt.pix, &raw, &raw_fourcc,
			   &width, &height);

	changed = raw != node->deliver_raw ||
		  (raw && raw_fourcc != node->raw_fourcc) ||
		  width != node->width ||
		  height != node->height;
	if (changed && vb2_is_busy(&node->vb_queue)) {
		mutex_unlock(&dev->lock);
		return -EBUSY;
	}

	if (!raw) {
		bool can_update_enc = node->is_substream ?
				      (READ_ONCE(node->streaming) ||
				       !mz0380_any_sub_streaming(dev)) :
				      (READ_ONCE(node->streaming) ||
				       !mz0380_any_h264_streaming(dev));

		if (can_update_enc) {
			u32 sw = dev->capture.source_width ?:
				 dev->set_timings.bt.width;
			u32 sh = dev->capture.source_height ?:
				 dev->set_timings.bt.height;
			u32 out_w = (sw && sh && width == sw && height == sh) ?
				    0u : width;
			u32 out_h = out_w ? height : 0u;
			struct v4l2_rect hw_crop = { 0 };
			struct v4l2_rect old_crop;
			u32 old_w, old_h;
			unsigned long flags;

			spin_lock_irqsave(&node->buf_lock, flags);
			if (node->crop_active)
				hw_crop = node->crop;
			spin_unlock_irqrestore(&node->buf_lock, flags);

			spin_lock_irqsave(&dev->enc_cfg_lock, flags);
			if (node->is_substream) {
				old_w = dev->capture.sub_out_width;
				old_h = dev->capture.sub_out_height;
				old_crop = dev->capture.sub_crop;
				dev->capture.sub_out_width = out_w;
				dev->capture.sub_out_height = out_h;
				dev->capture.sub_crop = hw_crop;
			} else {
				old_w = dev->capture.enc_out_width;
				old_h = dev->capture.enc_out_height;
				old_crop = dev->capture.enc_crop;
				dev->capture.enc_out_width = out_w;
				dev->capture.enc_out_height = out_h;
				dev->capture.enc_crop = hw_crop;
			}
			spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);

			if (READ_ONCE(dev->pipeline_running)) {
				ret = mz0380_stream_update_enc(
					dev, node->is_substream, 0x2800u);
				if (ret) {
					spin_lock_irqsave(&dev->enc_cfg_lock,
							  flags);
					if (node->is_substream) {
						dev->capture.sub_out_width = old_w;
						dev->capture.sub_out_height = old_h;
						dev->capture.sub_crop = old_crop;
					} else {
						dev->capture.enc_out_width = old_w;
						dev->capture.enc_out_height = old_h;
						dev->capture.enc_crop = old_crop;
					}
					spin_unlock_irqrestore(&dev->enc_cfg_lock,
							       flags);
					mutex_unlock(&dev->lock);
					return ret;
				}
			}
		}
	}

	WRITE_ONCE(node->deliver_raw, raw);
	if (raw)
		WRITE_ONCE(node->raw_fourcc, raw_fourcc);
	node->width = width;
	node->height = height;
	if (node->index == 0) {
		WRITE_ONCE(dev->deliver_raw, raw);
		if (raw)
			WRITE_ONCE(dev->raw_fourcc, raw_fourcc);
		dev->capture.width = width;
		dev->capture.height = height;
	}
	mz0380_fill_node_pix_format(node, &f->fmt.pix);
	mutex_unlock(&dev->lock);
	return 0;
}

static int mz0380_enum_framesizes(struct file *file, void *priv,
				  struct v4l2_frmsizeenum *fsize)
{
	struct mz0380_node *node = video_drvdata(file);

	if (node->is_substream) {
		if (fsize->pixel_format != V4L2_PIX_FMT_H264)
			return -EINVAL;
	} else if (!mz0380_is_supported_fourcc(fsize->pixel_format)) {
		return -EINVAL;
	}

	if (mz0380_is_raw_fourcc(fsize->pixel_format)) {
		if (fsize->index >= ARRAY_SIZE(mz0380_modes))
			return -EINVAL;
		fsize->type = V4L2_FRMSIZE_TYPE_DISCRETE;
		fsize->discrete.width = mz0380_modes[fsize->index].width;
		fsize->discrete.height = mz0380_modes[fsize->index].height;
		return 0;
	}

	if (fsize->index != 0)
		return -EINVAL;
	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = MZ0380_H264_MIN_WIDTH;
	fsize->stepwise.max_width = MZ0380_H264_MAX_WIDTH;
	fsize->stepwise.step_width = 16;
	fsize->stepwise.min_height = MZ0380_H264_MIN_HEIGHT;
	fsize->stepwise.max_height = MZ0380_H264_MAX_HEIGHT;
	fsize->stepwise.step_height = 8;
	return 0;
}

static int mz0380_enum_frameintervals(struct file *file, void *priv,
				      struct v4l2_frmivalenum *fival)
{
	struct mz0380_node *node = video_drvdata(file);

	if (node->is_substream) {
		if (fival->pixel_format != V4L2_PIX_FMT_H264 ||
		    fival->index != 0)
			return -EINVAL;
	} else if (!mz0380_is_supported_fourcc(fival->pixel_format) ||
		   fival->index != 0) {
		return -EINVAL;
	}
	if (fival->pixel_format == V4L2_PIX_FMT_H264) {
		if (!mz0380_h264_size_valid(node->dev, fival->width,
					    fival->height))
			return -EINVAL;
	} else {
		const struct mz0380_mode *mode =
			mz0380_find_mode(fival->width, fival->height);

		if (mode->width != fival->width ||
		    mode->height != fival->height)
			return -EINVAL;
	}
	fival->type = V4L2_FRMIVAL_TYPE_DISCRETE;
	fival->discrete = mz0380_reported_interval(
		node->dev, mz0380_is_raw_fourcc(fival->pixel_format));
	return 0;
}

bool mz0380_detached_source_lost(struct mz0380_dev *dev)
{
	unsigned long last = READ_ONCE(dev->last_h264_frame_stamp);

	return !mz0380_any_streaming(dev) && READ_ONCE(dev->pipeline_running) &&
	       (!last || time_after_eq(jiffies, last +
				msecs_to_jiffies(MZ0380_HOTPLUG_STALL_MS)));
}

static bool mz0380_source_present(struct mz0380_dev *dev)
{
	bool locked;

	if (mz0380_any_streaming(dev) || READ_ONCE(dev->pipeline_running))
		return READ_ONCE(dev->signal_locked) &&
		       !mz0380_detached_source_lost(dev);
	if (mz0380_signal_idle_lock(dev, &locked))
		return READ_ONCE(dev->signal_locked);
	return locked;
}

static int mz0380_enum_input(struct file *file, void *priv,
			     struct v4l2_input *inp)
{
	struct mz0380_node *node = video_drvdata(file);
	struct mz0380_dev *dev = node->dev;
	bool present;

	if (inp->index != 0)
		return -EINVAL;

	memset(inp, 0, sizeof(*inp));
	strscpy(inp->name, "HDMI", sizeof(inp->name));
	inp->type = V4L2_INPUT_TYPE_CAMERA;
	inp->capabilities = V4L2_IN_CAP_DV_TIMINGS;
	mutex_lock(&dev->lock);
	present = mz0380_source_present(dev);
	mutex_unlock(&dev->lock);
	if (!present)
		inp->status = V4L2_IN_ST_NO_SIGNAL;
	return 0;
}

static int mz0380_g_input(struct file *file, void *priv, unsigned int *i)
{
	*i = 0;
	return 0;
}

static int mz0380_s_input(struct file *file, void *priv, unsigned int i)
{
	return i ? -EINVAL : 0;
}

static int mz0380_g_selection(struct file *file, void *priv,
			      struct v4l2_selection *s)
{
	struct mz0380_node *node = video_drvdata(file);
	struct mz0380_dev *dev = node->dev;
	u32 sw = READ_ONCE(dev->capture.source_width) ?: node->width;
	u32 sh = READ_ONCE(dev->capture.source_height) ?: node->height;
	struct v4l2_rect crop;
	unsigned long flags;
	bool active;

	if (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	switch (s->target) {
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		s->r.left = 0;
		s->r.top = 0;
		s->r.width = sw;
		s->r.height = sh;
		return 0;
	case V4L2_SEL_TGT_CROP:
		spin_lock_irqsave(&node->buf_lock, flags);
		active = node->crop_active;
		crop = node->crop;
		spin_unlock_irqrestore(&node->buf_lock, flags);
		if (active &&
		    (u32)crop.left + crop.width <= sw &&
		    (u32)crop.top + crop.height <= sh) {
			s->r = crop;
		} else {
			s->r.left = 0;
			s->r.top = 0;
			s->r.width = sw;
			s->r.height = sh;
		}
		return 0;
	default:
		return -EINVAL;
	}
}

static int mz0380_s_selection(struct file *file, void *priv,
			      struct v4l2_selection *s)
{
	struct mz0380_node *node = video_drvdata(file);
	struct mz0380_dev *dev = node->dev;
	struct v4l2_rect r, old_node_crop;
	bool active, old_node_active;
	unsigned long flags;
	u32 sw, sh;
	int ret = 0;

	if (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE ||
	    s->target != V4L2_SEL_TGT_CROP)
		return -EINVAL;

	mutex_lock(&dev->lock);
	sw = dev->capture.source_width ?: node->width;
	sh = dev->capture.source_height ?: node->height;

	r = s->r;
	r.left = clamp_t(s32, r.left & ~1, 0, (s32)sw - 64);
	r.top = clamp_t(s32, r.top & ~1, 0, (s32)sh - 64);
	r.width = clamp_t(u32, r.width & ~1u, 64u, sw - (u32)r.left);
	r.height = clamp_t(u32, r.height & ~1u, 64u, sh - (u32)r.top);

	active = (r.left != 0 || r.top != 0 || r.width != sw || r.height != sh);
	spin_lock_irqsave(&node->buf_lock, flags);
	old_node_crop = node->crop;
	old_node_active = node->crop_active;
	node->crop = r;
	node->crop_active = active;
	spin_unlock_irqrestore(&node->buf_lock, flags);

	if (!node->deliver_raw) {
		bool can_update_enc = node->is_substream ?
				      (READ_ONCE(node->streaming) ||
				       !mz0380_any_sub_streaming(dev)) :
				      (READ_ONCE(node->streaming) ||
				       !mz0380_any_h264_streaming(dev));

		if (can_update_enc) {
			struct v4l2_rect hw_crop =
				active ? r : (struct v4l2_rect){ 0 };
			struct v4l2_rect old_crop;

			spin_lock_irqsave(&dev->enc_cfg_lock, flags);
			if (node->is_substream) {
				old_crop = dev->capture.sub_crop;
				dev->capture.sub_crop = hw_crop;
			} else {
				old_crop = dev->capture.enc_crop;
				dev->capture.enc_crop = hw_crop;
			}
			spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);

			if (READ_ONCE(dev->pipeline_running)) {
				ret = mz0380_stream_update_enc(
					dev, node->is_substream, 0x2800u);
				if (ret) {
					spin_lock_irqsave(&dev->enc_cfg_lock,
							  flags);
					if (node->is_substream)
						dev->capture.sub_crop = old_crop;
					else
						dev->capture.enc_crop = old_crop;
					spin_unlock_irqrestore(&dev->enc_cfg_lock,
							       flags);

					spin_lock_irqsave(&node->buf_lock,
							  flags);
					node->crop = old_node_crop;
					node->crop_active = old_node_active;
					spin_unlock_irqrestore(&node->buf_lock,
							       flags);
					mutex_unlock(&dev->lock);
					return ret;
				}
			}
		}
	}
	mutex_unlock(&dev->lock);
	s->r = r;
	return 0;
}

static int mz0380_parm(struct file *file, void *priv,
		       struct v4l2_streamparm *a)
{
	struct mz0380_node *node = video_drvdata(file);

	if (a->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;

	memset(&a->parm, 0, sizeof(a->parm));
	a->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	a->parm.capture.timeperframe =
		mz0380_reported_interval(node->dev, node->deliver_raw);
	a->parm.capture.readbuffers = MZ0380_READ_BUFFERS;
	return 0;
}

static int mz0380_subscribe_event(struct v4l2_fh *fh,
				  const struct v4l2_event_subscription *sub)
{
	switch (sub->type) {
	case V4L2_EVENT_SOURCE_CHANGE:
		return v4l2_src_change_event_subscribe(fh, sub);
	case V4L2_EVENT_CTRL:
		return v4l2_ctrl_subscribe_event(fh, sub);
	default:
		return -EINVAL;
	}
}

static int mz0380_log_status(struct file *file, void *priv)
{
	struct mz0380_node *node = video_drvdata(file);
	struct mz0380_dev *dev = node->dev;
	u32 fourcc = mz0380_node_pixelformat(node);
	struct v4l2_device *v4l2 = &dev->v4l2_dev;

	v4l2_info(v4l2, "card handshake: %s, firmware %u.%u\n",
		  mz0380_fw_state_name(dev->fw_state), dev->fw_version_major,
		  dev->fw_version_minor);
	if (dev->signal_locked && !mz0380_detached_source_lost(dev))
		v4l2_print_dv_timings(dev->name, "HDMI source: ",
				      &dev->detected_timings, true);
	else
		v4l2_info(v4l2, "HDMI source: no signal\n");
	v4l2_info(v4l2, "node %u (/dev/%s): %p4cc %ux%u, %s (%d active total)\n",
		  node->index, video_device_node_name(&node->vdev), &fourcc,
		  node->width, node->height,
		  READ_ONCE(node->streaming) ? "streaming" : "idle",
		  atomic_read(&dev->active_streams));
	v4l2_info(v4l2, "passthrough: %s (VIC %u, muted=%u, mode_sets=%u)\n",
		  dev->it66121_present ? "IT66121" : "not detected",
		  dev->it66121_vic, dev->it66121_muted,
		  dev->it66121_mode_sets);
	v4l2_info(v4l2, "encoder: %s%s, %u attachment(s), %u spawn(s) since load\n",
		  READ_ONCE(dev->pipeline_running) ? "running" : "stopped",
		  READ_ONCE(dev->no_signal_active) ? ", NO SIGNAL shown" : "",
		  dev->pipeline_attach_count, dev->encoder_spawns);
	v4l2_info(v4l2, "frames: %llu raw, %llu H.264, %llu H.264 sub delivered; %llu raw / %llu H.264 / %llu sub dropped\n",
		  (unsigned long long)dev->raw_frames_delivered,
		  (unsigned long long)dev->h264_frames_delivered,
		  (unsigned long long)dev->h264_sub_frames_delivered,
		  (unsigned long long)dev->raw_frames_dropped,
		  (unsigned long long)dev->h264_frames_dropped,
		  (unsigned long long)dev->h264_sub_frames_dropped);
	v4l2_ctrl_handler_log_status(&dev->ctrl_handler, dev->name);
	return 0;
}

static int mz0380_g_volatile_ctrl(struct v4l2_ctrl *ctrl)
{
	struct mz0380_dev *dev =
		container_of(ctrl->handler, struct mz0380_dev, ctrl_handler);
	bool locked = false;

	if (ctrl->id != V4L2_CID_DV_RX_POWER_PRESENT)
		return -EINVAL;
	/*
	 * ctrl_lock is inner to dev->lock, so never take dev->lock or mutate
	 * dev->signal_locked here; probe the receiver lock bit directly when
	 * idle.
	 */
	if (mz0380_any_streaming(dev) || READ_ONCE(dev->pipeline_running)) {
		locked = READ_ONCE(dev->signal_locked) &&
			 !mz0380_detached_source_lost(dev);
	} else if (mz0380_mst3367_read_lock(dev, &locked, false)) {
		locked = READ_ONCE(dev->signal_locked);
	}
	ctrl->val = locked ? 1 : 0;
	return 0;
}

/* Quarter-wave sin table (0..90 deg), scaled by 256 (0..256). */
static const u16 mz0380_sin_q[91] = {
	  0,   4,   9,  13,  18,  22,  27,  31,  36,  40,
	 44,  49,  53,  58,  62,  66,  71,  75,  79,  83,
	 88,  92,  96, 100, 104, 108, 112, 116, 120, 124,
	128, 132, 136, 139, 143, 147, 150, 154, 158, 161,
	165, 168, 171, 175, 178, 181, 184, 187, 190, 193,
	196, 199, 202, 204, 207, 210, 212, 215, 217, 219,
	222, 224, 226, 228, 230, 232, 234, 236, 237, 239,
	240, 242, 243, 245, 246, 247, 248, 249, 250, 251,
	252, 253, 253, 254, 254, 255, 255, 255, 256, 256,
	256,
};

static s32 mz0380_sin_deg(int deg)
{
	int sgn = 1;

	while (deg < 0)
		deg += 360;
	deg %= 360;
	if (deg > 180) {
		deg = 360 - deg;
		sgn = -1;
	}
	if (deg > 90)
		deg = 180 - deg;
	return sgn * (s32)mz0380_sin_q[deg];
}

void mz0380_procamp_update(struct mz0380_dev *dev)
{
	s32 br = dev->brightness;
	s32 co = dev->contrast;
	s32 sa = dev->saturation;
	s32 hu = dev->hue;
	s32 cos_v = mz0380_sin_deg(hu + 90);
	s32 sin_v = mz0380_sin_deg(hu);
	unsigned int i;

	for (i = 0; i < 256; i++) {
		s32 y = (((s32)i - 128) * co) / 128 + 128 + br;

		dev->procamp_y_lut[i] = clamp_t(s32, y, 0, 255);
	}
	/* Fixed-point 8.8 chroma rotation+saturation (256 = 1.0). */
	dev->procamp_c_cos = (sa * cos_v) / 128;
	dev->procamp_c_sin = (sa * sin_v) / 128;
	smp_wmb();
	WRITE_ONCE(dev->procamp_active,
		   br != 0 || co != 128 || sa != 128 || hu != 0);
}

static int mz0380_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct mz0380_dev *dev =
		container_of(ctrl->handler, struct mz0380_dev, ctrl_handler);
	unsigned long flags;
	int ret;

	switch (ctrl->id) {
	case V4L2_CID_MPEG_VIDEO_BITRATE: {
		u32 old;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.enc_bitrate;
		dev->capture.enc_bitrate = ctrl->val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running)) {
			ret = mz0380_stream_update_enc(dev, false, 0x40u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.enc_bitrate = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case V4L2_CID_MPEG_VIDEO_GOP_SIZE: {
		u32 old;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.enc_gop;
		dev->capture.enc_gop = ctrl->val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running)) {
			ret = mz0380_stream_update_enc(dev, false, 0x02u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.enc_gop = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME:
		if (READ_ONCE(dev->pipeline_running)) {
			ret = mz0380_stream_force_idr(dev, false);
			if (!ret && READ_ONCE(dev->pipeline_substream))
				ret = mz0380_stream_force_idr(dev, true);
			return ret;
		}
		return 0;
	case V4L2_CID_MPEG_VIDEO_H264_PROFILE: {
		u8 old, val;

		switch (ctrl->val) {
		case V4L2_MPEG_VIDEO_H264_PROFILE_BASELINE:
			val = 0;
			break;
		case V4L2_MPEG_VIDEO_H264_PROFILE_MAIN:
			val = 1;
			break;
		case V4L2_MPEG_VIDEO_H264_PROFILE_HIGH:
			val = 2;
			break;
		default:
			return -EINVAL;
		}
		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.enc_profile;
		dev->capture.enc_profile = val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running)) {
			ret = mz0380_stream_update_enc(dev, false, 0x08u);
			if (!ret && READ_ONCE(dev->pipeline_substream))
				ret = mz0380_stream_update_enc(dev, true, 0x08u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.enc_profile = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case V4L2_CID_MPEG_VIDEO_BITRATE_MODE: {
		u8 old, val = (ctrl->val == V4L2_MPEG_VIDEO_BITRATE_MODE_CBR) ?
			      1 : 0;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.enc_rc_mode;
		dev->capture.enc_rc_mode = val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running)) {
			ret = mz0380_stream_update_enc(dev, false, 0x10u);
			if (!ret && READ_ONCE(dev->pipeline_substream))
				ret = mz0380_stream_update_enc(dev, true, 0x10u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.enc_rc_mode = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case V4L2_CID_MPEG_VIDEO_H264_MIN_QP: {
		u8 old, val = (u8)ctrl->val;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.enc_qp_min;
		dev->capture.enc_qp_min = val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running)) {
			/* Windows SET_ENC_PARAMS uses mask bit 0x04 for QP. */
			ret = mz0380_stream_update_enc(dev, false, 0x04u);
			if (!ret && READ_ONCE(dev->pipeline_substream))
				ret = mz0380_stream_update_enc(dev, true, 0x04u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.enc_qp_min = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case V4L2_CID_MPEG_VIDEO_H264_MAX_QP: {
		u8 old, val = (u8)ctrl->val;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.enc_qp_max;
		dev->capture.enc_qp_max = val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running)) {
			/* Windows SET_ENC_PARAMS uses mask bit 0x04 for QP. */
			ret = mz0380_stream_update_enc(dev, false, 0x04u);
			if (!ret && READ_ONCE(dev->pipeline_substream))
				ret = mz0380_stream_update_enc(dev, true, 0x04u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.enc_qp_max = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE: {
		u8 old, val = (ctrl->val ==
			       V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC) ? 1 : 0;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.enc_entropy;
		dev->capture.enc_entropy = val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running)) {
			ret = mz0380_stream_update_enc(dev, false, 0x200u);
			if (!ret && READ_ONCE(dev->pipeline_substream))
				ret = mz0380_stream_update_enc(dev, true, 0x200u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.enc_entropy = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case MZ0380_CID_SUB_BITRATE: {
		u32 old;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.sub_bitrate;
		dev->capture.sub_bitrate = ctrl->val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running) &&
		    READ_ONCE(dev->pipeline_substream)) {
			ret = mz0380_stream_update_enc(dev, true, 0x40u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.sub_bitrate = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case MZ0380_CID_SUB_GOP: {
		u32 old;

		spin_lock_irqsave(&dev->enc_cfg_lock, flags);
		old = dev->capture.sub_gop;
		dev->capture.sub_gop = ctrl->val;
		spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
		if (READ_ONCE(dev->pipeline_running) &&
		    READ_ONCE(dev->pipeline_substream)) {
			ret = mz0380_stream_update_enc(dev, true, 0x02u);
			if (ret) {
				spin_lock_irqsave(&dev->enc_cfg_lock, flags);
				dev->capture.sub_gop = old;
				spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);
				return ret;
			}
		}
		return 0;
	}
	case V4L2_CID_BRIGHTNESS:
		dev->brightness = ctrl->val;
		mz0380_procamp_update(dev);
		return 0;
	case V4L2_CID_CONTRAST:
		dev->contrast = ctrl->val;
		mz0380_procamp_update(dev);
		return 0;
	case V4L2_CID_SATURATION:
		dev->saturation = ctrl->val;
		mz0380_procamp_update(dev);
		return 0;
	case V4L2_CID_HUE:
		dev->hue = ctrl->val;
		mz0380_procamp_update(dev);
		return 0;
	case V4L2_CID_HFLIP:
		WRITE_ONCE(dev->hflip, !!ctrl->val);
		return 0;
	case V4L2_CID_VFLIP:
		WRITE_ONCE(dev->vflip, !!ctrl->val);
		return 0;
	case V4L2_CID_DV_RX_RGB_RANGE:
		WRITE_ONCE(dev->rgb_range_override, (u8)ctrl->val);
		mz0380_mst3367_apply_csc_mode(dev);
		mz0380_it66121_apply_user_settings(dev);
		return 0;
	case MZ0380_CID_COLOR_MATRIX:
		WRITE_ONCE(dev->color_matrix_override, (u8)ctrl->val);
		mz0380_mst3367_apply_csc_mode(dev);
		mz0380_it66121_apply_user_settings(dev);
		return 0;
	case MZ0380_CID_INPUT_CSC:
		WRITE_ONCE(dev->input_csc_override, (u8)ctrl->val);
		mz0380_mst3367_apply_csc_mode(dev);
		return 0;
	case MZ0380_CID_SCALE_FILTER:
		WRITE_ONCE(dev->scale_filter, (u8)ctrl->val);
		return 0;
	case MZ0380_CID_ASPECT_MODE:
		WRITE_ONCE(dev->aspect_mode, (u8)ctrl->val);
		return 0;
	case MZ0380_CID_DEINTERLACE:
		WRITE_ONCE(dev->deinterlace_mode, (u8)ctrl->val);
		return 0;
	case MZ0380_CID_NO_SIGNAL_PATTERN:
		WRITE_ONCE(dev->no_signal_pattern, (u8)ctrl->val);
		return 0;
	case MZ0380_CID_TX_VIDEO_ENABLE:
		WRITE_ONCE(dev->tx_video_enable, !!ctrl->val);
		mz0380_it66121_apply_user_settings(dev);
		return 0;
	case MZ0380_CID_TX_AUDIO_ENABLE:
		WRITE_ONCE(dev->tx_audio_enable, !!ctrl->val);
		mz0380_it66121_apply_user_settings(dev);
		return 0;
	case MZ0380_CID_TX_COLOR_MODE:
		WRITE_ONCE(dev->tx_color_mode, (u8)ctrl->val);
		mz0380_it66121_apply_user_settings(dev);
		return 0;
	default:
		return -EINVAL;
	}
}

static const struct v4l2_ctrl_ops mz0380_ctrl_ops = {
	.g_volatile_ctrl = mz0380_g_volatile_ctrl,
	.s_ctrl = mz0380_s_ctrl,
};

/*
 * Live bitrate/GOP updates are supported via masked SET_ENC_PARAMS (0x2d)
 * while streaming, so encoder controls stay writable instead of grabbed.
 */
void mz0380_encoder_ctrls_grab(struct mz0380_dev *dev, bool grabbed)
{
	(void)dev;
	(void)grabbed;
}

bool mz0380_pipeline_config_stale(struct mz0380_dev *dev)
{
	bool need_raw = mz0380_any_raw_streaming(dev);
	bool need_h264 = mz0380_any_h264_streaming(dev);
	bool need_sub = mz0380_any_sub_streaming(dev);
	u32 enc_br, enc_gop, sub_br, sub_gop;
	unsigned long flags;

	if (need_raw && !READ_ONCE(dev->pipeline_raw))
		return true;
	if (need_sub && !READ_ONCE(dev->pipeline_substream))
		return true;

	spin_lock_irqsave(&dev->enc_cfg_lock, flags);
	enc_br = dev->capture.enc_bitrate;
	enc_gop = dev->capture.enc_gop;
	sub_br = dev->capture.sub_bitrate;
	sub_gop = dev->capture.sub_gop;
	spin_unlock_irqrestore(&dev->enc_cfg_lock, flags);

	if (need_sub &&
	    (sub_br != READ_ONCE(dev->pipeline_sub_bitrate) ||
	     sub_gop != READ_ONCE(dev->pipeline_sub_gop)))
		return true;
	if (!need_h264)
		return false;
	return enc_br != READ_ONCE(dev->pipeline_enc_bitrate) ||
	       enc_gop != READ_ONCE(dev->pipeline_enc_gop);
}

static int mz0380_release(struct file *file)
{
	struct mz0380_node *node = video_drvdata(file);
	struct mz0380_dev *dev = node->dev;

	if (node->index == 0 && v4l2_fh_is_singular_file(file)) {
		mutex_lock(&node->lock);
		mutex_lock(&dev->lock);
		if (dev->timings_set_by_user) {
			dev->timings_set_by_user = false;
			dev->set_timings = dev->signal_locked ?
					   dev->detected_timings :
					   mz0380_default_timings;
			if (!vb2_is_busy(&node->vb_queue)) {
				const struct mz0380_mode *mode =
					mz0380_find_mode(dev->set_timings.bt.width,
							 dev->set_timings.bt.height);

				dev->capture.width = mode->width;
				dev->capture.height = mode->height;
				node->width = mode->width;
				node->height = mode->height;
			}
		}
		mutex_unlock(&dev->lock);
		mutex_unlock(&node->lock);
	}
	return vb2_fop_release(file);
}

static const struct v4l2_ioctl_ops mz0380_video_ioctl_ops = {
	.vidioc_querycap = mz0380_querycap,
	.vidioc_enum_fmt_vid_cap = mz0380_enum_fmt_vid_cap,
	.vidioc_g_fmt_vid_cap = mz0380_g_fmt_vid_cap,
	.vidioc_try_fmt_vid_cap = mz0380_try_fmt_vid_cap,
	.vidioc_s_fmt_vid_cap = mz0380_s_fmt_vid_cap,
	.vidioc_enum_framesizes = mz0380_enum_framesizes,
	.vidioc_enum_frameintervals = mz0380_enum_frameintervals,
	.vidioc_enum_input = mz0380_enum_input,
	.vidioc_g_input = mz0380_g_input,
	.vidioc_s_input = mz0380_s_input,
	.vidioc_g_parm = mz0380_parm,
	.vidioc_s_parm = mz0380_parm,
	.vidioc_g_selection = mz0380_g_selection,
	.vidioc_s_selection = mz0380_s_selection,
	.vidioc_log_status = mz0380_log_status,
	.vidioc_subscribe_event = mz0380_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,

	.vidioc_reqbufs = vb2_ioctl_reqbufs,
	.vidioc_create_bufs = vb2_ioctl_create_bufs,
	.vidioc_prepare_buf = vb2_ioctl_prepare_buf,
	.vidioc_querybuf = vb2_ioctl_querybuf,
	.vidioc_qbuf = vb2_ioctl_qbuf,
	.vidioc_dqbuf = vb2_ioctl_dqbuf,
	.vidioc_expbuf = vb2_ioctl_expbuf,
	.vidioc_streamon = vb2_ioctl_streamon,
	.vidioc_streamoff = vb2_ioctl_streamoff,

	.vidioc_query_dv_timings = mz0380_query_dv_timings,
	.vidioc_g_dv_timings = mz0380_g_dv_timings,
	.vidioc_s_dv_timings = mz0380_s_dv_timings,
	.vidioc_enum_dv_timings = mz0380_enum_dv_timings,
	.vidioc_dv_timings_cap = mz0380_dv_timings_cap,
};

static const struct v4l2_file_operations mz0380_video_fops = {
	.owner = THIS_MODULE,
	.open = v4l2_fh_open,
	.release = mz0380_release,
	.unlocked_ioctl = video_ioctl2,
	.read = vb2_fop_read,
	.mmap = vb2_fop_mmap,
	.poll = vb2_fop_poll,
};

static const char * const mz0380_cmatrix_menu[] = {
	"Auto", "BT.601 (SD)", "BT.709 (HD)", NULL
};
static const char * const mz0380_icsc_menu[] = {
	"Auto", "Force RGB->YUV", "Force YUV Bypass", NULL
};
static const char * const mz0380_scale_menu[] = {
	"Nearest (Pixel-Sharp)", "Bilinear (Smooth)", NULL
};
static const char * const mz0380_aspect_menu[] = {
	"Stretch", "Keep Aspect", "Force 4:3", "Force 16:9", NULL
};
static const char * const mz0380_deint_menu[] = {
	"Card Hardware", "Raw Interlaced", "Host Linear Blend", NULL
};
static const char * const mz0380_nosig_menu[] = {
	"Classic Banner", "Solid Black", "SMPTE Color Bars", NULL
};
static const char * const mz0380_txcolor_menu[] = {
	"Auto", "RGB444", "YUV422", NULL
};

static const struct v4l2_ctrl_config mz0380_custom_ctrls[] = {
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_COLOR_MATRIX,
		.name = "Color Matrix",
		.type = V4L2_CTRL_TYPE_MENU,
		.min = 0, .max = 2, .def = 0,
		.qmenu = mz0380_cmatrix_menu,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_INPUT_CSC,
		.name = "Input Color Space",
		.type = V4L2_CTRL_TYPE_MENU,
		.min = 0, .max = 2, .def = 0,
		.qmenu = mz0380_icsc_menu,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_SCALE_FILTER,
		.name = "Scaling Filter",
		.type = V4L2_CTRL_TYPE_MENU,
		.min = 0, .max = 1, .def = 1,
		.qmenu = mz0380_scale_menu,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_ASPECT_MODE,
		.name = "Aspect Ratio Mode",
		.type = V4L2_CTRL_TYPE_MENU,
		.min = 0, .max = 3, .def = 0,
		.qmenu = mz0380_aspect_menu,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_DEINTERLACE,
		.name = "Deinterlace Mode",
		.type = V4L2_CTRL_TYPE_MENU,
		.min = 0, .max = 2, .def = 0,
		.qmenu = mz0380_deint_menu,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_NO_SIGNAL_PATTERN,
		.name = "No Signal Pattern",
		.type = V4L2_CTRL_TYPE_MENU,
		.min = 0, .max = 2, .def = 0,
		.qmenu = mz0380_nosig_menu,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_TX_VIDEO_ENABLE,
		.name = "Passthrough Video",
		.type = V4L2_CTRL_TYPE_BOOLEAN,
		.min = 0, .max = 1, .step = 1, .def = 1,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_TX_AUDIO_ENABLE,
		.name = "Passthrough Audio",
		.type = V4L2_CTRL_TYPE_BOOLEAN,
		.min = 0, .max = 1, .step = 1, .def = 1,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_TX_COLOR_MODE,
		.name = "Passthrough Color",
		.type = V4L2_CTRL_TYPE_MENU,
		.min = 0, .max = 2, .def = 0,
		.qmenu = mz0380_txcolor_menu,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_SUB_BITRATE,
		.name = "Substream Bitrate",
		.type = V4L2_CTRL_TYPE_INTEGER,
		.min = 500000, .max = MZ0380_MAX_BITRATE,
		.step = 100000, .def = 4000000,
	},
	{
		.ops = &mz0380_ctrl_ops,
		.id = MZ0380_CID_SUB_GOP,
		.name = "Substream GOP",
		.type = V4L2_CTRL_TYPE_INTEGER,
		.min = MZ0380_MIN_GOP, .max = MZ0380_ENC_MAX_GOP,
		.step = 1, .def = 30,
	},
};

static int mz0380_ctrls_init(struct mz0380_dev *dev)
{
	struct v4l2_ctrl *power;
	unsigned int i;

	v4l2_ctrl_handler_init(&dev->ctrl_handler,
			       16 + ARRAY_SIZE(mz0380_custom_ctrls));
	dev->ctrl_handler.lock = &dev->ctrl_lock;
	dev->ctrl_handler_initialized = true;

	dev->bitrate_ctrl =
		v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
				  V4L2_CID_MPEG_VIDEO_BITRATE,
				  500000, MZ0380_MAX_BITRATE,
				  100000, 4000000);
	dev->gop_ctrl =
		v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
				  V4L2_CID_MPEG_VIDEO_GOP_SIZE,
				  MZ0380_MIN_GOP, MZ0380_ENC_MAX_GOP, 1,
				  MZ0380_ENC_DEFAULT_GOP);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 0, 0, 0, 0);
	v4l2_ctrl_new_std_menu(&dev->ctrl_handler, &mz0380_ctrl_ops,
			       V4L2_CID_MPEG_VIDEO_H264_PROFILE,
			       V4L2_MPEG_VIDEO_H264_PROFILE_HIGH,
			       BIT(V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE) |
			       BIT(V4L2_MPEG_VIDEO_H264_PROFILE_EXTENDED),
			       V4L2_MPEG_VIDEO_H264_PROFILE_HIGH);
	v4l2_ctrl_new_std_menu(&dev->ctrl_handler, &mz0380_ctrl_ops,
			       V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
			       V4L2_MPEG_VIDEO_BITRATE_MODE_CBR, 0,
			       V4L2_MPEG_VIDEO_BITRATE_MODE_VBR);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_MPEG_VIDEO_H264_MIN_QP, 0, 51, 1, 0);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_MPEG_VIDEO_H264_MAX_QP, 0, 51, 1, 0);
	v4l2_ctrl_new_std_menu(&dev->ctrl_handler, &mz0380_ctrl_ops,
			       V4L2_CID_MPEG_VIDEO_H264_ENTROPY_MODE,
			       V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC, 0,
			       V4L2_MPEG_VIDEO_H264_ENTROPY_MODE_CABAC);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_BRIGHTNESS, -128, 127, 1, 0);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_CONTRAST, 0, 255, 1, 128);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_SATURATION, 0, 255, 1, 128);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_HUE, -180, 180, 1, 0);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_HFLIP, 0, 1, 1, 0);
	v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
			  V4L2_CID_VFLIP, 0, 1, 1, 0);
	v4l2_ctrl_new_std_menu(&dev->ctrl_handler, &mz0380_ctrl_ops,
			       V4L2_CID_DV_RX_RGB_RANGE,
			       V4L2_DV_RGB_RANGE_FULL, 0,
			       V4L2_DV_RGB_RANGE_AUTO);
	power = v4l2_ctrl_new_std(&dev->ctrl_handler, &mz0380_ctrl_ops,
				  V4L2_CID_DV_RX_POWER_PRESENT, 0, 1, 0, 0);
	if (power)
		power->flags |= V4L2_CTRL_FLAG_VOLATILE;

	for (i = 0; i < ARRAY_SIZE(mz0380_custom_ctrls); i++) {
		struct v4l2_ctrl *c =
			v4l2_ctrl_new_custom(&dev->ctrl_handler,
					     &mz0380_custom_ctrls[i], NULL);

		if (mz0380_custom_ctrls[i].id == MZ0380_CID_SUB_BITRATE)
			dev->sub_bitrate_ctrl = c;
		else if (mz0380_custom_ctrls[i].id == MZ0380_CID_SUB_GOP)
			dev->sub_gop_ctrl = c;
	}

	if (dev->ctrl_handler.error) {
		int err = dev->ctrl_handler.error;

		v4l2_ctrl_handler_free(&dev->ctrl_handler);
		dev->bitrate_ctrl = NULL;
		dev->gop_ctrl = NULL;
		dev->sub_bitrate_ctrl = NULL;
		dev->sub_gop_ctrl = NULL;
		dev->ctrl_handler_initialized = false;
		return err;
	}
	return 0;
}

void mz0380_capture_state_init(struct mz0380_dev *dev)
{
	dev->set_timings = mz0380_default_timings;
	dev->detected_timings = mz0380_no_signal;
	dev->capture.width = 1920;
	dev->capture.height = 1080;
	dev->capture.source_width = 1920;
	dev->capture.source_height = 1080;
	dev->capture.source_fps = 60;
	dev->capture.source_interlaced = false;
	dev->capture.enc_bitrate = 4000000;
	dev->capture.enc_gop = MZ0380_ENC_DEFAULT_GOP;
	dev->capture.sub_bitrate = 4000000;
	dev->capture.sub_gop = 30;
	dev->capture.enc_profile = 2;		/* High */
	dev->capture.enc_rc_mode = 0;		/* VBR */
	dev->capture.enc_qp_min = 0;		/* firmware default */
	dev->capture.enc_qp_max = 0;		/* firmware default */
	dev->capture.enc_entropy = 1;		/* CABAC */
	dev->capture.enc_sar_x = 0;
	dev->capture.enc_sar_y = 0;
	dev->capture.enc_out_width = 0;
	dev->capture.enc_out_height = 0;
	memset(&dev->capture.enc_crop, 0, sizeof(dev->capture.enc_crop));
	dev->capture.sub_out_width = 0;
	dev->capture.sub_out_height = 0;
	memset(&dev->capture.sub_crop, 0, sizeof(dev->capture.sub_crop));
	dev->deliver_raw = mz0380_raw_deliver;
	dev->raw_fourcc = V4L2_PIX_FMT_YUV420;
	dev->brightness = 0;
	dev->contrast = 128;
	dev->saturation = 128;
	dev->hue = 0;
	dev->rgb_range_override = V4L2_DV_RGB_RANGE_AUTO;
	dev->color_matrix_override = MZ0380_CMATRIX_AUTO;
	dev->input_csc_override = MZ0380_ICSC_AUTO;
	dev->scale_filter = MZ0380_SCALE_BILINEAR;
	dev->aspect_mode = MZ0380_ASPECT_STRETCH;
	dev->deinterlace_mode = MZ0380_DEINT_CARD_HW;
	dev->no_signal_pattern = MZ0380_NOSIG_BANNER;
	dev->hflip = false;
	dev->vflip = false;
	dev->tx_video_enable = true;
	dev->tx_audio_enable = true;
	dev->tx_color_mode = MZ0380_TX_COLOR_AUTO;
	dev->audio_mute = false;
	dev->audio_volume = 100;
	mz0380_procamp_update(dev);
}

static int mz0380_node_vb2_init(struct mz0380_node *node)
{
	struct vb2_queue *q = &node->vb_queue;

	q->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	q->io_modes = VB2_MMAP | VB2_READ | VB2_DMABUF | VB2_USERPTR;
	q->drv_priv = node;
	q->buf_struct_size = sizeof(struct mz0380_vb_buffer);
	q->ops = &mz0380_qops;
	q->mem_ops = &vb2_vmalloc_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_MONOTONIC;
	q->lock = &node->lock;
	q->gfp_flags = GFP_KERNEL;
	q->min_queued_buffers = 1;
	q->dev = &node->dev->pci->dev;

	return vb2_queue_init(q);
}

static void mz0380_v4l2_release(struct v4l2_device *v4l2_dev)
{
	struct mz0380_dev *dev =
		container_of(v4l2_dev, struct mz0380_dev, v4l2_dev);

	if (dev->ctrl_handler_initialized)
		v4l2_ctrl_handler_free(&dev->ctrl_handler);
	kfree(dev);
}

void mz0380_dev_put(struct mz0380_dev *dev)
{
	if (dev->v4l2_dev.release)
		v4l2_device_put(&dev->v4l2_dev);
	else
		kfree(dev);
}

static void mz0380_ctrls_free(struct mz0380_dev *dev)
{
	if (!dev->ctrl_handler_initialized)
		return;
	v4l2_ctrl_handler_free(&dev->ctrl_handler);
	dev->bitrate_ctrl = NULL;
	dev->gop_ctrl = NULL;
	dev->sub_bitrate_ctrl = NULL;
	dev->sub_gop_ctrl = NULL;
	dev->ctrl_handler_initialized = false;
}

int mz0380_video_register(struct mz0380_dev *dev)
{
	unsigned int nr = clamp(mz0380_video_nodes, 1u,
				(unsigned int)MZ0380_MAX_NODES);
	unsigned int i;
	int err;

	err = v4l2_device_register(&dev->pci->dev, &dev->v4l2_dev);
	if (err)
		return err;
	dev->v4l2_registered = true;

	err = mz0380_ctrls_init(dev);
	if (err)
		goto fail_v4l2;
	dev->v4l2_dev.ctrl_handler = &dev->ctrl_handler;

	dev->nr_nodes = nr;
	for (i = 0; i < nr; i++) {
		struct mz0380_node *node = &dev->nodes[i];
		struct video_device *vdev = &node->vdev;

		node->dev = dev;
		node->index = i;
		mutex_init(&node->lock);
		spin_lock_init(&node->buf_lock);
		INIT_LIST_HEAD(&node->buf_list);
		node->width = dev->capture.width;
		node->height = dev->capture.height;
		node->is_substream = mz0380_enable_substream &&
				     nr >= 2 && i == nr - 1;
		node->deliver_raw = node->is_substream ? false :
				    mz0380_raw_deliver;
		node->raw_fourcc = V4L2_PIX_FMT_YUV420;
		node->streaming = false;
		node->h264_waiting_for_idr = true;

		err = mz0380_node_vb2_init(node);
		if (err)
			goto fail_nodes;

		if (node->is_substream)
			strscpy(vdev->name, "HD60 Pro HDMI H.264 Substream",
				sizeof(vdev->name));
		else if (i == 0)
			strscpy(vdev->name, "HD60 Pro HDMI capture",
				sizeof(vdev->name));
		else
			snprintf(vdev->name, sizeof(vdev->name),
				 "HD60 Pro HDMI capture (%u)", i + 1);

		vdev->fops = &mz0380_video_fops;
		vdev->ioctl_ops = &mz0380_video_ioctl_ops;
		vdev->lock = &node->lock;
		vdev->queue = &node->vb_queue;
		vdev->release = video_device_release_empty;
		vdev->v4l2_dev = &dev->v4l2_dev;
		vdev->ctrl_handler = &dev->ctrl_handler;
		vdev->vfl_dir = VFL_DIR_RX;
		vdev->device_caps = V4L2_CAP_VIDEO_CAPTURE |
				    V4L2_CAP_STREAMING |
				    V4L2_CAP_READWRITE;
		vdev->dev_parent = &dev->pci->dev;
		video_set_drvdata(vdev, node);

		err = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
		if (err)
			goto fail_nodes;

		node->registered = true;
		dev_info(&dev->pci->dev, "registered /dev/%s (%s)\n",
			 video_device_node_name(vdev), vdev->name);
	}

	dev->video_registered = true;
	dev->v4l2_dev.release = mz0380_v4l2_release;
	return 0;

fail_nodes:
	for (i = 0; i < nr; i++) {
		if (dev->nodes[i].registered) {
			vb2_video_unregister_device(&dev->nodes[i].vdev);
			dev->nodes[i].registered = false;
		}
	}
	dev->nr_nodes = 0;
	mz0380_ctrls_free(dev);
fail_v4l2:
	v4l2_device_unregister(&dev->v4l2_dev);
	dev->v4l2_registered = false;
	return err;
}

void mz0380_video_unregister(struct mz0380_dev *dev)
{
	unsigned int i;

	for (i = 0; i < dev->nr_nodes; i++) {
		if (dev->nodes[i].registered) {
			vb2_video_unregister_device(&dev->nodes[i].vdev);
			dev->nodes[i].registered = false;
		}
	}
	dev->video_registered = false;

	if (dev->v4l2_registered) {
		v4l2_device_unregister(&dev->v4l2_dev);
		dev->v4l2_registered = false;
	}

	if (!dev->v4l2_dev.release)
		mz0380_ctrls_free(dev);
}
