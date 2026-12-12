// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 raw-frame slot helpers: completeness probes, multi-format conversion
 * (YU12 / NV12 / YV12 / YUYV), and fast in-copy nearest-neighbor scaling so
 * multiple V4L2 nodes can stream simultaneously at independent resolutions and
 * pixel formats from a single hardware DMA slot.
 */

#include "mz0380-dma-internal.h"

u8 mz0380_raw_poison_byte(u32 idx)
{
	return idx < MZ0380_STREAM_NR_BUFS ? MZ0380_RAW_BANK0_POISON :
					     MZ0380_RAW_BANK1_POISON;
}

static u32 mz0380_raw_poison_dword(u32 idx)
{
	return 0x01010101u * mz0380_raw_poison_byte(idx);
}

/*
 * M221: the card's I420 payload length is ALIGN16(W) * H * 3/2 (M213, read out
 * of tinyvenc7), where W/H are the native source geometry given to SET_VIC.
 */
size_t mz0380_raw_frame_bytes_for(u32 width, u32 height)
{
	if (!width || !height)
		return MZ0380_RAW_FRAME_SIZE_1080P;
	return (size_t)ALIGN(width, 16) * height * 3 / 2;
}

size_t mz0380_raw_frame_bytes_for_fmt(u32 fourcc, u32 width, u32 height)
{
	if (!width || !height) {
		width = 1920;
		height = 1080;
	}
	if (fourcc == V4L2_PIX_FMT_YUYV)
		return (size_t)width * height * 2;
	return mz0380_raw_frame_bytes_for(width, height);
}

static void mz0380_raw_src_dims(struct mz0380_dev *dev, u32 *w, u32 *h)
{
	u32 sw = dev->pipeline_width ?: dev->capture.source_width;
	u32 sh = dev->pipeline_height ?: dev->capture.source_height;

	if (!sw || !sh) {
		sw = dev->capture.width ?: 1920;
		sh = dev->capture.height ?: 1080;
	}
	*w = sw;
	*h = sh;
}

size_t mz0380_raw_frame_bytes(struct mz0380_dev *dev)
{
	u32 sw, sh;

	mz0380_raw_src_dims(dev, &sw, &sh);
	return mz0380_raw_frame_bytes_for(sw, sh);
}

/* The slot and frame a probe may look at, or NULL if there is none. */
static const u8 *mz0380_raw_slot(struct mz0380_dev *dev, u32 idx,
				 size_t *frame)
{
	const struct mz0380_raw_buf *b;

	if (idx >= MZ0380_RAW_NR_BUFS)
		return NULL;
	b = &dev->raw_bufs[idx];
	*frame = mz0380_raw_frame_bytes(dev);
	if (!b->va || *frame < 4096 || *frame > MZ0380_RAW_BUF_SIZE)
		return NULL;
	return b->va;
}

static void mz0380_raw_sentinel_offsets(size_t frame, size_t out[4])
{
	out[0] = round_down(frame - 4, 4);
	out[1] = round_down(frame - frame / 16, 4);
	out[2] = round_down(frame - frame / 4, 4);
	out[3] = round_down(frame / 2, 4);
}

bool mz0380_raw_frame_landed(struct mz0380_dev *dev, u32 idx)
{
	u32 poison = mz0380_raw_poison_dword(idx);
	size_t frame, off[4];
	const u8 *va = mz0380_raw_slot(dev, idx, &frame);
	unsigned int i;

	if (!va)
		return false;
	mz0380_raw_sentinel_offsets(frame, off);
	dma_rmb();
	for (i = 0; i < 4; i++)
		if (READ_ONCE(*(const u32 *)(va + off[i])) == poison)
			return false;
	return true;
}

bool mz0380_raw_sentinel_rewritten(struct mz0380_dev *dev, u32 idx)
{
	u32 poison = mz0380_raw_poison_dword(idx);
	size_t frame, off[4];
	const u8 *va = mz0380_raw_slot(dev, idx, &frame);
	unsigned int i;

	if (!va)
		return false;
	mz0380_raw_sentinel_offsets(frame, off);
	dma_rmb();
	for (i = 0; i < 4; i++)
		if (READ_ONCE(*(const u32 *)(va + off[i])) != poison)
			return true;
	return false;
}

bool mz0380_raw_frame_filled(struct mz0380_dev *dev, u32 idx)
{
	const u32 clear = 0x01010101u * MZ0380_RAW_CLEAR_LUMA;
	size_t frame, luma, region, base, step;
	const u8 *va = mz0380_raw_slot(dev, idx, &frame);
	u32 sw, sh;
	unsigned int i;

	if (!va)
		return false;

	mz0380_raw_src_dims(dev, &sw, &sh);
	luma = frame / 3 * 2;
	region = (size_t)MZ0380_RAW_FILL_ROWS * ALIGN(sw, 16);
	if (!region || region > luma)
		region = luma;
	step = round_down(region / MZ0380_RAW_FILL_SAMPLES, 4);
	if (step < 4)
		return true;
	base = round_down(luma - region, 4);

	dma_rmb();
	for (i = 0; i < MZ0380_RAW_FILL_SAMPLES; i++)
		if (READ_ONCE(*(const u32 *)(va + base + i * step)) != clear)
			return true;
	return false;
}

static unsigned int mz0380_raw_count_clear(const u8 *va, size_t base,
					   size_t len, u32 clear)
{
	const unsigned int n = MZ0380_RAW_FILL_SAMPLES / 2;
	size_t step = round_down(len / n, 4);
	unsigned int i, matched = 0;

	if (step < 4)
		return 0;
	base = round_down(base, 4);
	for (i = 0; i < n; i++)
		if (READ_ONCE(*(const u32 *)(va + base + i * step)) == clear)
			matched++;
	return matched;
}

static u64 mz0380_raw_frame_period_ns(struct mz0380_dev *dev)
{
	return div_u64(NSEC_PER_SEC, dev->capture.source_fps ?: 60);
}

void mz0380_cadence_note(struct mz0380_dev *dev, u32 *hist, u64 *prev,
			 u64 now)
{
	u64 quarters;

	if (*prev && now > *prev) {
		quarters = div64_u64((now - *prev) * 4,
				     mz0380_raw_frame_period_ns(dev));
		hist[min_t(u64, (quarters + 1) / 2,
			   MZ0380_CADENCE_BUCKETS - 1)]++;
	}
	*prev = now;
}

bool mz0380_raw_chroma_filled(struct mz0380_dev *dev, u32 idx)
{
	const u32 clear = 0x01010101u * MZ0380_RAW_CLEAR_CHROMA;
	struct mz0380_raw_buf *b;
	size_t frame, luma, csize;
	const u8 *va = mz0380_raw_slot(dev, idx, &frame);
	unsigned int u_clear, v_clear;
	u64 now;

	if (!va)
		return false;
	b = &dev->raw_bufs[idx];

	luma = frame / 3 * 2;
	csize = (frame - luma) / 2;
	dma_rmb();
	u_clear = mz0380_raw_count_clear(va, luma, csize, clear);
	v_clear = mz0380_raw_count_clear(va, luma + csize, csize, clear);

	dev->raw_chroma_probes++;
	dev->raw_chroma_max_clear = max(dev->raw_chroma_max_clear,
					u_clear + v_clear);

	if (v_clear < MZ0380_RAW_FILL_SAMPLES / 2) {
		b->neutral_since_ns = 0;
		return true;
	}
	now = ktime_get_ns();
	if (!b->neutral_since_ns) {
		b->neutral_since_ns = now;
		return false;
	}
	return now - b->neutral_since_ns >= mz0380_raw_frame_period_ns(dev);
}

void mz0380_raw_sentinel_save(struct mz0380_dev *dev, u32 idx, u32 out[4])
{
	size_t frame, off[4];
	const u8 *va = mz0380_raw_slot(dev, idx, &frame);
	unsigned int i;

	memset(out, 0, 4 * sizeof(*out));
	if (!va)
		return;
	mz0380_raw_sentinel_offsets(frame, off);
	dma_rmb();
	for (i = 0; i < 4; i++)
		out[i] = READ_ONCE(*(const u32 *)(va + off[i]));
}

void mz0380_raw_sentinel_repoison(struct mz0380_dev *dev, u32 idx)
{
	u32 poison = mz0380_raw_poison_dword(idx);
	size_t frame, off[4];
	u8 *va = (u8 *)mz0380_raw_slot(dev, idx, &frame);
	unsigned int i;

	if (!va)
		return;
	mz0380_raw_sentinel_offsets(frame, off);
	for (i = 0; i < 4; i++)
		WRITE_ONCE(*(u32 *)(va + off[i]), poison);
	dma_wmb();
	dev->raw_bufs[idx].neutral_since_ns = 0;
}

static inline u64 mz0380_spread_bytes(u32 x)
{
	u64 v = x;

	v = (v | (v << 16)) & 0x0000ffff0000ffffULL;
	return (v | (v << 8)) & 0x00ff00ff00ff00ffULL;
}

static void mz0380_interleave_uv(u8 *out, const u8 *u, const u8 *v,
				 size_t n)
{
	size_t i = 0;

	for (; i + 8 <= n; i += 8, out += 16) {
		u64 uu = get_unaligned_le64(u + i);
		u64 vv = get_unaligned_le64(v + i);

		put_unaligned_le64(mz0380_spread_bytes(lower_32_bits(uu)) |
				   mz0380_spread_bytes(lower_32_bits(vv)) << 8,
				   out);
		put_unaligned_le64(mz0380_spread_bytes(upper_32_bits(uu)) |
				   mz0380_spread_bytes(upper_32_bits(vv)) << 8,
				   out + 8);
	}
	for (; i < n; i++) {
		*out++ = u[i];
		*out++ = v[i];
	}
}

static void mz0380_raw_restore_byte_1to1(void *dst, u32 fourcc, size_t frame,
					 size_t off, u8 val)
{
	size_t luma = frame / 3 * 2;
	size_t csize = (frame - luma) / 2;
	size_t idx;

	if (off < luma || fourcc == V4L2_PIX_FMT_YUV420) {
		((u8 *)dst)[off] = val;
		return;
	}

	if (off < luma + csize) {
		idx = off - luma;
		if (fourcc == V4L2_PIX_FMT_YVU420)
			((u8 *)dst)[luma + csize + idx] = val;
		else
			((u8 *)dst)[luma + 2 * idx] = val;
		return;
	}

	idx = off - luma - csize;
	if (fourcc == V4L2_PIX_FMT_YVU420)
		((u8 *)dst)[luma + idx] = val;
	else
		((u8 *)dst)[luma + 2 * idx + 1] = val;
}

/* Read one byte from @src, substituting the saved pixel if it hits a sentinel. */
static inline u8 mz0380_src_byte(const u8 *src, const size_t off[4],
				 const u32 sentinels[4], size_t pos)
{
	unsigned int i;

	for (i = 0; i < 4; i++) {
		if (pos >= off[i] && pos < off[i] + 4)
			return (sentinels[i] >> (8 * (pos - off[i]))) & 0xff;
	}
	return src[pos];
}

static inline bool mz0380_range_hits_sentinel(const size_t off[4],
					      size_t start, size_t len)
{
	unsigned int i;

	for (i = 0; i < 4; i++) {
		if (off[i] + 4 > start && off[i] < start + len)
			return true;
	}
	return false;
}

struct mz0380_xform {
	u32 sw, sh;		/* raw DMA source dimensions */
	u32 sx0, sy0, cw, ch;	/* source crop rectangle */
	u32 dw, dh;		/* destination frame dimensions */
	u32 dx0, dy0, rw, rh;	/* active content rect inside dst (letter/pillarbox) */
	bool bilinear;
	bool hflip;
	bool vflip;
	bool deint_blend;
};

static void mz0380_compute_xform(const struct mz0380_dev *dev,
				 const struct mz0380_node *node,
				 u32 sw, u32 sh, struct mz0380_xform *xf)
{
	u32 dw = node->width;
	u32 dh = node->height;
	u8 aspect = READ_ONCE(dev->aspect_mode);
	u32 dar_num = 0, dar_den = 1;
	struct v4l2_rect c;
	bool crop_active;
	unsigned long flags;

	xf->sw = sw;
	xf->sh = sh;
	xf->dw = dw;
	xf->dh = dh;
	xf->bilinear = READ_ONCE(dev->scale_filter) == MZ0380_SCALE_BILINEAR;
	xf->hflip = READ_ONCE(dev->hflip);
	xf->vflip = READ_ONCE(dev->vflip);
	xf->deint_blend = READ_ONCE(dev->deinterlace_mode) == MZ0380_DEINT_HOST_BLEND &&
			  READ_ONCE(dev->capture.source_interlaced);

	spin_lock_irqsave((spinlock_t *)&node->buf_lock, flags);
	crop_active = node->crop_active;
	c = node->crop;
	spin_unlock_irqrestore((spinlock_t *)&node->buf_lock, flags);

	if (crop_active &&
	    c.left >= 0 && c.top >= 0 &&
	    c.width >= 64 && c.height >= 64 &&
	    (u64)c.left + c.width <= sw &&
	    (u64)c.top + c.height <= sh) {
		xf->sx0 = (u32)c.left & ~1u;
		xf->sy0 = (u32)c.top & ~1u;
		xf->cw = c.width & ~1u;
		xf->ch = c.height & ~1u;
	} else {
		xf->sx0 = 0;
		xf->sy0 = 0;
		xf->cw = sw;
		xf->ch = sh;
	}

	if (aspect == MZ0380_ASPECT_FORCE_4_3) {
		dar_num = 4;
		dar_den = 3;
	} else if (aspect == MZ0380_ASPECT_FORCE_16_9) {
		dar_num = 16;
		dar_den = 9;
	} else if (aspect == MZ0380_ASPECT_KEEP) {
		/* Standard SD 720x480 / 720x576 has 4:3 DAR unless cropped */
		if (xf->cw == sw && xf->ch == sh &&
		    sw == 720 && (sh == 480 || sh == 576 || sh == 240 || sh == 288)) {
			dar_num = 4;
			dar_den = 3;
		} else {
			dar_num = xf->cw;
			dar_den = xf->ch;
		}
	}

	if (dar_num && dar_den && dw && dh) {
		u64 lhs = (u64)dw * dar_den;
		u64 rhs = (u64)dh * dar_num;

		if (lhs > rhs) {
			/* Pillarbox (black bars left & right) */
			xf->rh = dh;
			xf->rw = clamp_t(u32, (u32)div_u64(rhs, dar_den) & ~1u, 2u, dw);
			xf->dy0 = 0;
			xf->dx0 = ((dw - xf->rw) / 2) & ~1u;
		} else if (lhs < rhs) {
			/* Letterbox (black bars top & bottom) */
			xf->rw = dw;
			xf->rh = clamp_t(u32, (u32)div_u64(lhs, dar_num) & ~1u, 2u, dh);
			xf->dx0 = 0;
			xf->dy0 = ((dh - xf->rh) / 2) & ~1u;
		} else {
			xf->dx0 = 0;
			xf->dy0 = 0;
			xf->rw = dw;
			xf->rh = dh;
		}
	} else {
		xf->dx0 = 0;
		xf->dy0 = 0;
		xf->rw = dw;
		xf->rh = dh;
	}
}

static inline u8 mz0380_sample_plane(const u8 *src, size_t plane_off,
				     u32 stride, u32 max_x, u32 max_y,
				     u32 fx16, u32 fy16, bool bilinear,
				     bool blend_lines, bool patch,
				     const size_t off[4],
				     const u32 sentinels[4])
{
	u32 x0 = fx16 >> 16;
	u32 y0 = fy16 >> 16;
	u32 p00, p10, p01, p11;

	if (x0 > max_x)
		x0 = max_x;
	if (y0 > max_y)
		y0 = max_y;

	if (!bilinear && !blend_lines) {
		size_t pos = plane_off + (size_t)y0 * stride + x0;

		return patch ? mz0380_src_byte(src, off, sentinels, pos) : src[pos];
	}

	if (blend_lines) {
		u32 y_alt = (y0 ^ 1u) <= max_y ? (y0 ^ 1u) : y0;
		size_t pos0 = plane_off + (size_t)y0 * stride + x0;
		size_t pos1 = plane_off + (size_t)y_alt * stride + x0;

		p00 = patch ? mz0380_src_byte(src, off, sentinels, pos0) : src[pos0];
		p01 = patch ? mz0380_src_byte(src, off, sentinels, pos1) : src[pos1];
		return (u8)((p00 + p01 + 1) >> 1);
	}

	{
		u32 x1 = x0 < max_x ? x0 + 1 : x0;
		u32 y1 = y0 < max_y ? y0 + 1 : y0;
		u32 wx = (fx16 >> 8) & 0xff;
		u32 wy = (fy16 >> 8) & 0xff;
		u32 iwx = 256 - wx;
		u32 iwy = 256 - wy;
		size_t row0 = plane_off + (size_t)y0 * stride;
		size_t row1 = plane_off + (size_t)y1 * stride;

		if (!patch) {
			p00 = src[row0 + x0];
			p10 = src[row0 + x1];
			p01 = src[row1 + x0];
			p11 = src[row1 + x1];
		} else {
			p00 = mz0380_src_byte(src, off, sentinels, row0 + x0);
			p10 = mz0380_src_byte(src, off, sentinels, row0 + x1);
			p01 = mz0380_src_byte(src, off, sentinels, row1 + x0);
			p11 = mz0380_src_byte(src, off, sentinels, row1 + x1);
		}
		return (u8)(((p00 * iwx + p10 * wx) * iwy +
			     (p01 * iwx + p11 * wx) * wy + 32768) >> 16);
	}
}

/*
 * Fast I420 -> YUYV conversion with crop, aspect pillar/letterbox, flip,
 * deinterlace blend, and Nearest or Bilinear scaling.
 */
static void mz0380_i420_to_yuyv(u8 *dst, const u8 *src,
				const struct mz0380_xform *xf,
				const size_t off[4], const u32 sentinels[4])
{
	u32 s_stride = ALIGN(xf->sw, 16);
	u32 sc_stride = s_stride / 2;
	size_t s_luma = (size_t)s_stride * xf->sh;
	size_t s_csize = s_luma / 4;
	u32 step_x = xf->rw ? (u32)(((u64)xf->cw << 16) / xf->rw) : 0;
	u32 step_y = xf->rh ? (u32)(((u64)xf->ch << 16) / xf->rh) : 0;
	u32 max_x, max_y, max_cx, max_cy;
	u32 y, x;

	if (xf->sw < 2 || xf->sh < 2)
		return;
	max_x = xf->sw - 1;
	max_y = xf->sh - 1;
	max_cx = xf->sw / 2 - 1;
	max_cy = xf->sh / 2 - 1;

	if (xf->dx0 || xf->dy0 || xf->rw != xf->dw || xf->rh != xf->dh) {
		u16 black = (u16)16 | ((u16)128 << 8);
		u16 *px = (u16 *)dst;
		size_t total = (size_t)xf->dw * xf->dh;
		size_t i;

		for (i = 0; i < total; i++)
			px[i] = black;
	}

	for (y = 0; y < xf->rh; y++) {
		u32 oy = xf->vflip ? (xf->rh - 1 - y) : y;
		u32 fy16 = (xf->sy0 << 16) + oy * step_y;
		u32 fcy16 = fy16 >> 1;
		u32 sy = min_t(u32, fy16 >> 16, max_y);
		u32 scy = sy >> 1;
		size_t y_chk_base = (xf->deint_blend && (sy & 1) && sy > 0) ?
				    (size_t)(sy - 1) * s_stride :
				    (size_t)sy * s_stride;
		size_t y_chk_len = (xf->deint_blend && (sy & 1) && sy > 0) ?
				   min_t(size_t, (size_t)s_stride * 3,
					 s_luma - y_chk_base) :
				   min_t(size_t, (size_t)s_stride * 2,
					 s_luma - y_chk_base);
		size_t u_base = s_luma + (size_t)scy * sc_stride;
		size_t v_base = s_luma + s_csize + (size_t)scy * sc_stride;
		bool patch = mz0380_range_hits_sentinel(off, y_chk_base, y_chk_len) ||
			     mz0380_range_hits_sentinel(off, u_base, sc_stride * 2) ||
			     mz0380_range_hits_sentinel(off, v_base, sc_stride * 2);
		u8 *out = dst + ((size_t)(xf->dy0 + y) * xf->dw + xf->dx0) * 2;

		for (x = 0; x + 1 < xf->rw; x += 2) {
			u32 ox0 = xf->hflip ? (xf->rw - 1 - x) : x;
			u32 ox1 = xf->hflip ? (xf->rw - 2 - x) : (x + 1);
			u32 fx0 = (xf->sx0 << 16) + ox0 * step_x;
			u32 fx1 = (xf->sx0 << 16) + ox1 * step_x;
			u32 fcx = fx0 >> 1;

			*out++ = mz0380_sample_plane(src, 0, s_stride, max_x, max_y,
						     fx0, fy16, xf->bilinear,
						     xf->deint_blend, patch, off, sentinels);
			*out++ = mz0380_sample_plane(src, s_luma, sc_stride, max_cx, max_cy,
						     fcx, fcy16, xf->bilinear,
						     false, patch, off, sentinels);
			*out++ = mz0380_sample_plane(src, 0, s_stride, max_x, max_y,
						     fx1, fy16, xf->bilinear,
						     xf->deint_blend, patch, off, sentinels);
			*out++ = mz0380_sample_plane(src, s_luma + s_csize, sc_stride, max_cx, max_cy,
						     fcx, fcy16, xf->bilinear,
						     false, patch, off, sentinels);
		}
	}
}

/*
 * Transform/scale an I420 source plane into YU12, YV12, or NV12 with crop,
 * aspect pillar/letterbox, flip, deinterlace blend, and Nearest or Bilinear
 * fixed-point integer filtering.
 */
static void mz0380_scale_i420(u8 *dst, u32 fourcc, const u8 *src,
			      const struct mz0380_xform *xf,
			      const size_t off[4], const u32 sentinels[4])
{
	u32 s_stride = ALIGN(xf->sw, 16);
	u32 d_stride = ALIGN(xf->dw, 16);
	u32 sc_stride = s_stride / 2;
	u32 dc_stride = d_stride / 2;
	size_t s_luma = (size_t)s_stride * xf->sh;
	size_t s_csize = s_luma / 4;
	size_t d_luma = (size_t)d_stride * xf->dh;
	size_t d_csize = d_luma / 4;
	u32 step_x = xf->rw ? (u32)(((u64)xf->cw << 16) / xf->rw) : 0;
	u32 step_y = xf->rh ? (u32)(((u64)xf->ch << 16) / xf->rh) : 0;
	u32 max_x, max_y, max_cx, max_cy;
	u32 y, x;

	if (xf->sw < 2 || xf->sh < 2)
		return;
	max_x = xf->sw - 1;
	max_y = xf->sh - 1;
	max_cx = xf->sw / 2 - 1;
	max_cy = xf->sh / 2 - 1;

	if (xf->dx0 || xf->dy0 || xf->rw != xf->dw || xf->rh != xf->dh ||
	    d_stride > xf->dw) {
		memset(dst, 16, d_luma);
		memset(dst + d_luma, 128, d_csize * 2);
	}

	/* Luma plane */
	for (y = 0; y < xf->rh; y++) {
		u32 oy = xf->vflip ? (xf->rh - 1 - y) : y;
		u32 fy16 = (xf->sy0 << 16) + oy * step_y;
		u32 sy = min_t(u32, fy16 >> 16, max_y);
		size_t y_base = (size_t)sy * s_stride;
		size_t y_chk_base = (xf->deint_blend && (sy & 1) && sy > 0) ?
				    (size_t)(sy - 1) * s_stride : y_base;
		size_t y_chk_len = (xf->deint_blend && (sy & 1) && sy > 0) ?
				   min_t(size_t, (size_t)s_stride * 3,
					 s_luma - y_chk_base) :
				   min_t(size_t, (size_t)s_stride * 2,
					 s_luma - y_chk_base);
		bool patch = mz0380_range_hits_sentinel(off, y_chk_base,
							y_chk_len);
		u8 *out = dst + (size_t)(xf->dy0 + y) * d_stride + xf->dx0;

		if (!xf->bilinear && !xf->deint_blend && !patch) {
			const u8 *yp = src + y_base;
			u32 fx = (xf->sx0 << 16) + (xf->hflip ? (xf->rw - 1) * step_x : 0);

			if (!xf->hflip) {
				for (x = 0; x < xf->rw; x++, fx += step_x)
					out[x] = yp[fx >> 16];
			} else {
				for (x = 0; x < xf->rw; x++, fx -= step_x)
					out[x] = yp[fx >> 16];
			}
		} else {
			for (x = 0; x < xf->rw; x++) {
				u32 ox = xf->hflip ? (xf->rw - 1 - x) : x;
				u32 fx16 = (xf->sx0 << 16) + ox * step_x;

				out[x] = mz0380_sample_plane(src, 0, s_stride,
							     max_x, max_y,
							     fx16, fy16,
							     xf->bilinear,
							     xf->deint_blend,
							     patch, off, sentinels);
			}
		}
	}

	/* Chroma plane(s) */
	{
		u32 cdx0 = xf->dx0 / 2;
		u32 cdy0 = xf->dy0 / 2;
		u32 crw = xf->rw / 2;
		u32 crh = xf->rh / 2;
		u32 cstep_x = crw ? (u32)(((u64)(xf->cw / 2) << 16) / crw) : 0;
		u32 cstep_y = crh ? (u32)(((u64)(xf->ch / 2) << 16) / crh) : 0;
		u32 csx0 = xf->sx0 / 2;
		u32 csy0 = xf->sy0 / 2;

		for (y = 0; y < crh; y++) {
			u32 oy = xf->vflip ? (crh - 1 - y) : y;
			u32 fcy16 = (csy0 << 16) + oy * cstep_y;
			u32 scy = fcy16 >> 16;
			size_t u_base = s_luma + (size_t)scy * sc_stride;
			size_t v_base = s_luma + s_csize + (size_t)scy * sc_stride;
			bool patch = mz0380_range_hits_sentinel(off, u_base, sc_stride * 2) ||
				     mz0380_range_hits_sentinel(off, v_base, sc_stride * 2);

			if (fourcc == V4L2_PIX_FMT_NV12) {
				u8 *uv = dst + d_luma + (size_t)(cdy0 + y) * d_stride + cdx0 * 2;

				for (x = 0; x < crw; x++) {
					u32 ox = xf->hflip ? (crw - 1 - x) : x;
					u32 fcx16 = (csx0 << 16) + ox * cstep_x;

					uv[2 * x] = mz0380_sample_plane(
						src, s_luma, sc_stride, max_cx, max_cy,
						fcx16, fcy16, xf->bilinear, false,
						patch, off, sentinels);
					uv[2 * x + 1] = mz0380_sample_plane(
						src, s_luma + s_csize, sc_stride, max_cx, max_cy,
						fcx16, fcy16, xf->bilinear, false,
						patch, off, sentinels);
				}
			} else {
				u8 *du, *dv;

				if (fourcc == V4L2_PIX_FMT_YVU420) {
					dv = dst + d_luma + (size_t)(cdy0 + y) * dc_stride + cdx0;
					du = dst + d_luma + d_csize + (size_t)(cdy0 + y) * dc_stride + cdx0;
				} else {
					du = dst + d_luma + (size_t)(cdy0 + y) * dc_stride + cdx0;
					dv = dst + d_luma + d_csize + (size_t)(cdy0 + y) * dc_stride + cdx0;
				}

				for (x = 0; x < crw; x++) {
					u32 ox = xf->hflip ? (crw - 1 - x) : x;
					u32 fcx16 = (csx0 << 16) + ox * cstep_x;

					du[x] = mz0380_sample_plane(
						src, s_luma, sc_stride, max_cx, max_cy,
						fcx16, fcy16, xf->bilinear, false,
						patch, off, sentinels);
					dv[x] = mz0380_sample_plane(
						src, s_luma + s_csize, sc_stride, max_cx, max_cy,
						fcx16, fcy16, xf->bilinear, false,
						patch, off, sentinels);
				}
			}
		}
	}
}

/*
 * Fast in-place V4L2 ProcAmp pass (Brightness / Contrast / Saturation / Hue).
 * Skipped completely when all four controls are at their defaults.
 */
static void mz0380_procamp_apply(struct mz0380_dev *dev, u8 *dst, u32 fourcc,
				 u32 width, u32 height)
{
	const u8 *ylut = dev->procamp_y_lut;
	s32 c_cos, c_sin;
	size_t i;

	smp_rmb();
	c_cos = READ_ONCE(dev->procamp_c_cos);
	c_sin = READ_ONCE(dev->procamp_c_sin);

	if (fourcc == V4L2_PIX_FMT_YUYV) {
		size_t n = (size_t)width * height * 2;

		for (i = 0; i + 3 < n; i += 4) {
			s32 u = (s32)dst[i + 1] - 128;
			s32 v = (s32)dst[i + 3] - 128;
			s32 nu = (u * c_cos - v * c_sin) / 256 + 128;
			s32 nv = (u * c_sin + v * c_cos) / 256 + 128;

			dst[i]     = ylut[dst[i]];
			dst[i + 1] = clamp_t(s32, nu, 0, 255);
			dst[i + 2] = ylut[dst[i + 2]];
			dst[i + 3] = clamp_t(s32, nv, 0, 255);
		}
		return;
	}

	{
		size_t frame = mz0380_raw_frame_bytes_for(width, height);
		size_t luma = frame / 3 * 2;
		size_t csize = (frame - luma) / 2;

		for (i = 0; i < luma; i++)
			dst[i] = ylut[dst[i]];

		if (fourcc == V4L2_PIX_FMT_NV12) {
			u8 *uv = dst + luma;

			for (i = 0; i < csize * 2; i += 2) {
				s32 u = (s32)uv[i] - 128;
				s32 v = (s32)uv[i + 1] - 128;
				s32 nu = (u * c_cos - v * c_sin) / 256 + 128;
				s32 nv = (u * c_sin + v * c_cos) / 256 + 128;

				uv[i]     = clamp_t(s32, nu, 0, 255);
				uv[i + 1] = clamp_t(s32, nv, 0, 255);
			}
		} else {
			u8 *pu = (fourcc == V4L2_PIX_FMT_YVU420) ?
				 (dst + luma + csize) : (dst + luma);
			u8 *pv = (fourcc == V4L2_PIX_FMT_YVU420) ?
				 (dst + luma) : (dst + luma + csize);

			for (i = 0; i < csize; i++) {
				s32 u = (s32)pu[i] - 128;
				s32 v = (s32)pv[i] - 128;
				s32 nu = (u * c_cos - v * c_sin) / 256 + 128;
				s32 nv = (u * c_sin + v * c_cos) / 256 + 128;

				pu[i] = clamp_t(s32, nu, 0, 255);
				pv[i] = clamp_t(s32, nv, 0, 255);
			}
		}
	}
}

/*
 * Copy/convert/scale one raw DMA frame into @node's vb2 buffer and return the
 * exact payload size written.
 */
size_t mz0380_raw_copy_to_node(struct mz0380_dev *dev,
			       const struct mz0380_node *node, void *dst,
			       const void *src, const u32 sentinels[4])
{
	struct mz0380_xform xf;
	u32 sw, sh;
	u32 dw = node->width;
	u32 dh = node->height;
	u32 fourcc = node->raw_fourcc ?: V4L2_PIX_FMT_YUV420;
	size_t src_frame, dst_frame, off[4];
	bool fast_1to1;
	unsigned int i, b;

	mz0380_raw_src_dims(dev, &sw, &sh);
	src_frame = mz0380_raw_frame_bytes_for(sw, sh);
	dst_frame = mz0380_raw_frame_bytes_for_fmt(fourcc, dw, dh);
	mz0380_raw_sentinel_offsets(src_frame, off);
	mz0380_compute_xform(dev, node, sw, sh, &xf);

	if (fourcc == V4L2_PIX_FMT_YUYV) {
		mz0380_i420_to_yuyv(dst, src, &xf, off, sentinels);
		if (READ_ONCE(dev->procamp_active))
			mz0380_procamp_apply(dev, dst, fourcc, dw, dh);
		return dst_frame;
	}

	fast_1to1 = (dw == sw && dh == sh &&
		     xf.sx0 == 0 && xf.sy0 == 0 && xf.cw == sw && xf.ch == sh &&
		     xf.dx0 == 0 && xf.dy0 == 0 && xf.rw == dw && xf.rh == dh &&
		     !xf.hflip && !xf.vflip && !xf.deint_blend);

	if (fast_1to1) {
		size_t luma = src_frame / 3 * 2;
		size_t csize = (src_frame - luma) / 2;
		const u8 *u = (const u8 *)src + luma;
		const u8 *v = u + csize;

		switch (fourcc) {
		case V4L2_PIX_FMT_YVU420:
			memcpy(dst, src, luma);
			memcpy((u8 *)dst + luma, v, csize);
			memcpy((u8 *)dst + luma + csize, u, csize);
			break;
		case V4L2_PIX_FMT_NV12:
			memcpy(dst, src, luma);
			mz0380_interleave_uv((u8 *)dst + luma, u, v, csize);
			break;
		default:
			memcpy(dst, src, src_frame);
			break;
		}
		for (i = 0; i < 4; i++)
			for (b = 0; b < 4; b++)
				mz0380_raw_restore_byte_1to1(dst, fourcc,
							     src_frame,
							     off[i] + b,
							     (sentinels[i] >> (8 * b)) & 0xff);
		if (READ_ONCE(dev->procamp_active))
			mz0380_procamp_apply(dev, dst, fourcc, dw, dh);
		return dst_frame;
	}

	mz0380_scale_i420(dst, fourcc, src, &xf, off, sentinels);
	if (READ_ONCE(dev->procamp_active))
		mz0380_procamp_apply(dev, dst, fourcc, dw, dh);
	return dst_frame;
}
