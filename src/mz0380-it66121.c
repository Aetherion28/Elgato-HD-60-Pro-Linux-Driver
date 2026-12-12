// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * IT66121 HDMI TX passthrough driver for the Elgato HD60 Pro (YUAN MZ0380).
 *
 * The HD60 Pro routes the MST3367 digital video/I2S output directly into an
 * onboard ITE IT66121 HDMI transmitter (8-bit I2C address 0x98, 7-bit 0x4c)
 * reachable through the card's mailbox I2C proxy (op 0x1a / 0x1b).
 *
 * Includes:
 *   - Exact chip init, AFE high/low-freq setup, SyncEmb / ExtSync modes
 *   - Exact BT.601 / BT.709 YUV422->RGB444 CSC matrices & AVI InfoFrame
 *   - Dynamic HDMI audio N/CTS + IEC60958 Channel Status (32..192 kHz)
 *   - Downstream monitor EDID reading over IT66121 DDC master (HDMI/DVI detect)
 */

#include <linux/ctype.h>

#include "mz0380.h"

static DEFINE_MUTEX(it66121_lock);

struct it66121_vic_entry {
	u8 vic;
	u32 width;
	u32 height;
	u32 fps;
	bool interlaced;
	bool bt709;
	bool aspect_16_9;
	bool pixel_rep;
	bool has_emb;
	/* IT66121 SyncEmb regs: 0x90, 0x91, 0x95, 0x96, 0x97, 0xa0..0xa3 */
	u8 emb[9];
};

/*
 * Exact IT66121 embedded-sync timing table from e60MZ0380.X64.SYS @ 0x1402D3B90.
 */
static const struct it66121_vic_entry it66121_vic_table[] = {
	{ 16, 1920, 1080, 60, false, true,  true,  false, true,
	  { 0xf6, 0xff, 0x56, 0x82, 0x00, 0x04, 0x90, 0xff, 0xff } },
	{ 31, 1920, 1080, 50, false, true,  true,  false, true,
	  { 0xf6, 0xff, 0x0e, 0x3a, 0x22, 0x04, 0x90, 0xff, 0xff } },
	{ 34, 1920, 1080, 30, false, true,  true,  false, true,
	  { 0xf6, 0xff, 0x56, 0x82, 0x00, 0x04, 0x90, 0xff, 0xff } },
	{ 33, 1920, 1080, 25, false, true,  true,  false, true,
	  { 0xf6, 0xff, 0x0e, 0x3a, 0x22, 0x04, 0x90, 0xff, 0xff } },
	{ 32, 1920, 1080, 24, false, true,  true,  false, true,
	  { 0xf6, 0xff, 0x7c, 0xa8, 0x22, 0x04, 0x90, 0xff, 0xff } },
	{  5, 1920, 1080, 60, true,  true,  true,  false, true,
	  { 0x26, 0x4a, 0x56, 0x82, 0x00, 0x02, 0x70, 0x34, 0x92 } },
	{ 20, 1920, 1080, 50, true,  true,  true,  false, true,
	  { 0x66, 0x73, 0x0e, 0x3a, 0x22, 0x02, 0x70, 0x34, 0x92 } },
	{  4, 1280,  720, 60, false, true,  true,  false, true,
	  { 0x76, 0x33, 0x6c, 0x94, 0x00, 0x05, 0xa0, 0xff, 0xff } },
	{ 19, 1280,  720, 50, false, true,  true,  false, true,
	  { 0x46, 0x59, 0xb6, 0xde, 0x11, 0x05, 0xa0, 0xff, 0xff } },
	{  4, 1280,  720, 30, false, true,  true,  false, true,
	  { 0x76, 0x33, 0x6c, 0x94, 0x00, 0x05, 0xa0, 0xff, 0xff } },
	{  2,  720,  480, 60, false, false, false, false, true,
	  { 0xf0, 0x31, 0x0e, 0x4c, 0x00, 0x09, 0xf0, 0xff, 0xff } },
	{  6,  720,  480, 60, true,  false, false, true,  true,
	  { 0xe0, 0x1b, 0x11, 0x4f, 0x00, 0x04, 0x70, 0x0a, 0xd1 } },
	{ 17,  720,  576, 50, false, false, false, false, true,
	  { 0xa0, 0x1b, 0x0a, 0x4a, 0x00, 0x05, 0xa0, 0xff, 0xff } },
	{ 21,  720,  576, 50, true,  false, false, true,  true,
	  { 0xa0, 0x1b, 0x0a, 0x49, 0x00, 0x02, 0x50, 0x3a, 0xd1 } },
	{  1,  640,  480, 60, false, false, false, false, false,
	  { 0 } },
};

/*
 * Exact IT66121 YUV->RGB CSC tables from e60MZ0380.X64.SYS:
 *   0x140346b5c (3 bytes -> regs 0x73..0x75)
 *   0x140344938 (18 bytes -> regs 0x76..0x87, BT.601 SD)
 *   0x140344968 (18 bytes -> regs 0x76..0x87, BT.709 HD)
 */
static const u8 it66121_csc_off[3] = { 0x00, 0x80, 0x00 };
static const u8 it66121_csc_bt601[18] = {
	0x00, 0x08, 0x6a, 0x3a, 0x4f, 0x3d,
	0x00, 0x08, 0xf7, 0x0a, 0x00, 0x00,
	0x00, 0x08, 0x00, 0x00, 0xdb, 0x0d,
};
static const u8 it66121_csc_bt709[18] = {
	0x00, 0x08, 0x53, 0x3c, 0x89, 0x3e,
	0x00, 0x08, 0x51, 0x0c, 0x00, 0x00,
	0x00, 0x08, 0x00, 0x00, 0x87, 0x0e,
};

static int it_rd(struct mz0380_dev *dev, u8 reg, u8 *val)
{
	u32 v = 0;
	int ret = mz0380_periph_read(dev, IT66121_I2C_DEV, reg, &v);

	if (!ret)
		*val = v & 0xff;
	return ret;
}

static int it_wr(struct mz0380_dev *dev, u8 reg, u8 val)
{
	return mz0380_periph_write(dev, IT66121_I2C_DEV, reg, val);
}

static int it_rmw(struct mz0380_dev *dev, u8 reg, u8 mask, u8 val)
{
	u8 cur;
	int ret = it_rd(dev, reg, &cur);

	if (ret)
		return ret;
	return it_wr(dev, reg, (cur & ~mask) | (val & mask));
}

static int it_bank(struct mz0380_dev *dev, u8 bank)
{
	return it_rmw(dev, 0x0f, 0x01, bank ? 0x01 : 0x00);
}

/* ---- Downstream monitor EDID over IT66121 DDC master (0x140261360) ------ */

static int it66121_ddc_clear_fifo(struct mz0380_dev *dev)
{
	int ret;

	ret = it_wr(dev, 0x10, 0x01);	/* DDC master = host */
	if (!ret)
		ret = it_wr(dev, 0x15, 0x09);	/* FIFO clear */
	return ret;
}

static int it66121_ddc_abort(struct mz0380_dev *dev)
{
	int ret;

	ret = it_wr(dev, 0x10, 0x01);
	if (!ret)
		ret = it_wr(dev, 0x15, 0x0f);	/* Abort DDC */
	if (!ret)
		ret = it_wr(dev, 0x15, 0x09);	/* Clear FIFO */
	return ret;
}

static int it66121_ddc_read_block(struct mz0380_dev *dev, u8 block,
				  u8 out[128], u8 *ddc_st_out)
{
	u8 seg = block / 2;
	u8 off = (block & 1) ? 128 : 0;
	u8 st = 0;
	unsigned int done = 0;
	int ret;

	lockdep_assert_held(&it66121_lock);

	if (ddc_st_out)
		*ddc_st_out = 0;

	ret = it_wr(dev, 0x0f, 0x00);
	if (ret)
		return ret;
	if (it_rd(dev, 0x06, &st) == 0 && (st & 0x04))
		it66121_ddc_abort(dev);

	while (done < 128) {
		u8 chunk = min_t(unsigned int, 16, 128 - done);
		unsigned int wait, i;

		ret = it66121_ddc_clear_fifo(dev);
		if (!ret)
			ret = it_wr(dev, 0x65, 0x02);
		if (!ret)
			ret = it_wr(dev, 0x10, 0x01);
		if (!ret)
			ret = it_wr(dev, 0x11, 0xa0);	/* EDID addr */
		if (!ret)
			ret = it_wr(dev, 0x12, off + done);
		if (!ret)
			ret = it_wr(dev, 0x13, chunk);
		if (!ret)
			ret = it_wr(dev, 0x14, seg);
		if (!ret)
			ret = it_wr(dev, 0x15, 0x03);	/* EDID read */
		if (ret)
			goto err_ddc;

		for (wait = 0; wait < 40; wait++) {
			msleep(5);
			ret = it_rd(dev, 0x16, &st);
			if (ret)
				goto err_ddc;
			if (ddc_st_out)
				*ddc_st_out = st;
			if (st & 0x80)	/* DDC DONE */
				break;
			if (st & 0x38) {	/* NOACK / WAITBUS / ARB_LOSE */
				ret = -EIO;
				goto err_ddc;
			}
		}
		if (!(st & 0x80)) {
			ret = -ETIMEDOUT;
			goto err_ddc;
		}
		for (i = 0; i < chunk; i++) {
			ret = it_rd(dev, 0x17, &out[done + i]);
			if (ret)
				goto err_ddc;
		}
		done += chunk;
	}

	it_wr(dev, 0x65, 0x00);
	return 0;

err_ddc:
	it66121_ddc_abort(dev);
	it_wr(dev, 0x65, 0x00);
	return ret;
}

static u8 it66121_edid_checksum(const u8 blk[128])
{
	u8 sum = 0;
	unsigned int i;

	for (i = 0; i < 128; i++)
		sum += blk[i];
	return sum;
}

static bool it66121_edid_checksum_ok(const u8 blk[128])
{
	return it66121_edid_checksum(blk) == 0;
}

static void it66121_parse_edid(struct mz0380_dev *dev)
{
	const u8 *b0 = dev->tx_edid;
	unsigned int d, i;

	strscpy(dev->tx_monitor_name, "Unknown", sizeof(dev->tx_monitor_name));
	dev->tx_sink_hdmi = true;	/* safe default */

	/* Monitor Name descriptor (tag 0xfc) in block 0 detailed blocks */
	for (d = 54; d <= 108; d += 18) {
		if (b0[d] == 0 && b0[d + 1] == 0 && b0[d + 2] == 0 &&
		    b0[d + 3] == 0xfc) {
			unsigned int out_i = 0;

			for (i = 0; i < 13 && out_i < sizeof(dev->tx_monitor_name) - 1; i++) {
				u8 ch = b0[d + 5 + i];

				if (ch == '\n' || ch == '\r' || ch == 0)
					break;
				if (isprint(ch))
					dev->tx_monitor_name[out_i++] = ch;
			}
			while (out_i > 0 && dev->tx_monitor_name[out_i - 1] == ' ')
				out_i--;
			if (out_i > 0)
				dev->tx_monitor_name[out_i] = '\0';
			break;
		}
	}

	/* Check CEA-861 extension block 1 for HDMI IEEE OUI 03 0c 00 */
	if (dev->tx_edid_len >= 256 && dev->tx_edid[128] == 0x02) {
		const u8 *cea = dev->tx_edid + 128;
		u8 dtd_off = cea[2];
		bool found_hdmi = false;

		if (dtd_off > 4 && dtd_off <= 127) {
			unsigned int pos = 4;

			while (pos < dtd_off) {
				u8 hdr = cea[pos];
				u8 tag = (hdr >> 5) & 0x07;
				u8 len = hdr & 0x1f;

				if (pos + 1 + len > dtd_off)
					break;
				if (tag == 3 && len >= 3 &&
				    cea[pos + 1] == 0x03 &&
				    cea[pos + 2] == 0x0c &&
				    cea[pos + 3] == 0x00) {
					found_hdmi = true;
					break;
				}
				pos += 1 + len;
			}
		}
		dev->tx_sink_hdmi = found_hdmi;
	} else {
		/* No CEA-861 block -> DVI monitor */
		dev->tx_sink_hdmi = false;
	}
}

static int it66121_read_edid_locked(struct mz0380_dev *dev)
{
	static const u8 hdr[8] = { 0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00 };
	u8 r0e = 0, r16 = 0;
	unsigned int attempt;
	int ret = -EIO;

	lockdep_assert_held(&it66121_lock);

	dev->tx_edid_valid = false;
	dev->tx_edid_len = 0;
	dev->tx_sink_hdmi = true;

	/*
	 * Ensure bank 0 and release REF/AREF resets (0x04 bits 5:4) so the
	 * DDC master and HPD status logic are active, then give HPD a brief
	 * chance to settle. Do not hard-abort DDC if HPD has not risen yet,
	 * as some sinks respond to DDC before HPD debounces.
	 */
	it_wr(dev, 0x0f, 0x00);
	it_rmw(dev, 0x04, 0x30, 0x00);
	for (attempt = 0; attempt < 5; attempt++) {
		if (it_rd(dev, 0x0e, &r0e) == 0 && (r0e & 0xc0))
			break;
		msleep(10);
	}

	for (attempt = 0; attempt < 2; attempt++) {
		ret = it66121_ddc_read_block(dev, 0, dev->tx_edid, &r16);
		if (!ret)
			break;
		msleep(15);
	}
	if (ret) {
		it_rd(dev, 0x0e, &r0e);
		dev_info(&dev->pci->dev,
			 "IT66121 EDID read failed (ret=%d, r0e=0x%02x, r16=0x%02x)\n",
			 ret, r0e, r16);
		strscpy(dev->tx_monitor_name,
			(r0e & 0xc0) ? "Unreadable" : "Disconnected",
			sizeof(dev->tx_monitor_name));
		return ret;
	}
	if (memcmp(dev->tx_edid, hdr, sizeof(hdr)) ||
	    !it66121_edid_checksum_ok(dev->tx_edid)) {
		u8 sum = it66121_edid_checksum(dev->tx_edid);

		dev_info(&dev->pci->dev,
			 "IT66121 EDID block 0 invalid (hdr=%02x%02x%02x%02x%02x%02x%02x%02x sum=0x%02x, r0e=0x%02x, r16=0x%02x)\n",
			 dev->tx_edid[0], dev->tx_edid[1],
			 dev->tx_edid[2], dev->tx_edid[3],
			 dev->tx_edid[4], dev->tx_edid[5],
			 dev->tx_edid[6], dev->tx_edid[7],
			 sum, r0e, r16);
		return -EINVAL;
	}

	dev->tx_edid_len = 128;
	if (dev->tx_edid[126] >= 1) {
		if (it66121_ddc_read_block(dev, 1, dev->tx_edid + 128,
					   &r16) == 0 &&
		    it66121_edid_checksum_ok(dev->tx_edid + 128))
			dev->tx_edid_len = 256;
	}

	dev->tx_edid_valid = true;
	it66121_parse_edid(dev);
	dev_info(&dev->pci->dev,
		 "IT66121 downstream monitor: '%s' (%s, %u-byte EDID)\n",
		 dev->tx_monitor_name, dev->tx_sink_hdmi ? "HDMI" : "DVI",
		 dev->tx_edid_len);
	return 0;
}

int mz0380_it66121_read_edid(struct mz0380_dev *dev)
{
	int ret;

	if (!mz0380_passthrough || !dev->it66121_present ||
	    dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	mutex_lock(&it66121_lock);
	ret = it66121_read_edid_locked(dev);
	mutex_unlock(&it66121_lock);
	return ret;
}

/* ---- Mode lookup & Init -------------------------------------------------- */

static void it66121_lookup_vic(const struct v4l2_dv_timings *timings,
			       struct it66121_vic_entry *out)
{
	u32 w = timings->bt.width;
	u32 h = timings->bt.height;
	u32 fps = mz0380_source_fps(timings);
	bool il = timings->bt.interlaced;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(it66121_vic_table); i++) {
		const struct it66121_vic_entry *e = &it66121_vic_table[i];

		if (e->width == w && e->height == h && e->interlaced == il &&
		    abs((int)e->fps - (int)fps) <= 2) {
			*out = *e;
			return;
		}
	}
	for (i = 0; i < ARRAY_SIZE(it66121_vic_table); i++) {
		const struct it66121_vic_entry *e = &it66121_vic_table[i];

		if (e->width == w && e->height == h && e->interlaced == il) {
			*out = *e;
			return;
		}
	}

	/* Fallback dynamic entry for non-CEA VESA / custom modes (ExtSync) */
	memset(out, 0, sizeof(*out));
	out->vic = 0;
	out->width = w;
	out->height = h;
	out->fps = fps;
	out->interlaced = il;
	out->bt709 = (h > 576);
	out->aspect_16_9 = ((u64)w * 9 >= (u64)h * 15);
	out->pixel_rep = false;
	out->has_emb = false;
}

static int it66121_init_locked(struct mz0380_dev *dev)
{
	u8 id[3] = { 0 };
	u8 r;
	int ret;

	lockdep_assert_held(&it66121_lock);

	ret = it_wr(dev, 0x0f, 0x00);
	if (ret)
		return ret;
	ret = it_rd(dev, 0x01, &id[0]);
	if (!ret)
		ret = it_rd(dev, 0x02, &id[1]);
	if (!ret)
		ret = it_rd(dev, 0x03, &id[2]);
	if (ret)
		return ret;

	memcpy(dev->it66121_chip_id, id, sizeof(id));

	if (!((id[0] == 0x49 && id[1] == 0x12 && id[2] == 0x16) ||
	      (id[0] == 0xca && id[1] == 0x11 && id[2] == 0x16))) {
		dev->it66121_present = false;
		dev->it66121_ready = false;
		dev_info(&dev->pci->dev,
			 "IT66121 HDMI TX not detected at 0x%02x (id %02x %02x %02x)\n",
			 IT66121_I2C_DEV, id[0], id[1], id[2]);
		return -ENODEV;
	}

	dev->it66121_present = true;

	ret = it_wr(dev, 0x05, 0x00);
	if (!ret)
		ret = it_wr(dev, 0x04, 0x3d);
	if (ret)
		return ret;
	msleep(5);
	ret = it_wr(dev, 0x04, 0x1d);
	if (!ret)
		ret = it_wr(dev, 0x61, 0x30);
	if (!ret)
		ret = it_wr(dev, 0x09, 0xb2);
	if (!ret)
		ret = it_wr(dev, 0x0a, 0xf8);
	if (!ret)
		ret = it_wr(dev, 0x0b, 0x37);
	for (r = 0xc9; !ret && r <= 0xd0; r++)
		ret = it_wr(dev, r, 0x00);
	if (ret)
		return ret;

	dev->it66121_ready = true;
	dev->it66121_muted = true;
	dev->it66121_vic = 0;
	dev->tx_sink_hdmi = true;
	memset(&dev->it66121_last_mode, 0, sizeof(dev->it66121_last_mode));
	dev->it66121_last_audio_hz = 0;
	dev_info(&dev->pci->dev,
		 "IT66121 HDMI TX initialized (id %02x %02x %02x)\n",
		 id[0], id[1], id[2]);

	/* Release REF/AREF reset and let HPD/DDC settle before reading EDID. */
	it_rmw(dev, 0x04, 0x30, 0x00);
	msleep(20);
	it66121_read_edid_locked(dev);
	return 0;
}

int mz0380_it66121_init(struct mz0380_dev *dev)
{
	int ret;

	if (!mz0380_passthrough || dev->fw_state != MZ0380_FW_STATE_READY)
		return 0;

	mutex_lock(&it66121_lock);
	ret = it66121_init_locked(dev);
	mutex_unlock(&it66121_lock);
	return ret;
}

static bool it66121_effective_bt709(struct mz0380_dev *dev,
				    const struct it66121_vic_entry *e)
{
	switch (READ_ONCE(dev->color_matrix_override)) {
	case MZ0380_CMATRIX_BT601:
		return false;
	case MZ0380_CMATRIX_BT709:
		return true;
	case MZ0380_CMATRIX_AUTO:
	default:
		return e->bt709;
	}
}

static int it66121_set_csc(struct mz0380_dev *dev,
			   const struct it66121_vic_entry *e, bool out_rgb)
{
	unsigned int i;
	int ret;

	if (out_rgb) {
		bool bt709 = it66121_effective_bt709(dev, e);
		const u8 *mat = bt709 ? it66121_csc_bt709 : it66121_csc_bt601;

		for (i = 0; i < ARRAY_SIZE(it66121_csc_off); i++) {
			ret = it_wr(dev, 0x73 + i, it66121_csc_off[i]);
			if (ret)
				return ret;
		}
		for (i = 0; i < 18; i++) {
			ret = it_wr(dev, 0x76 + i, mat[i]);
			if (ret)
				return ret;
		}
		ret = it_rmw(dev, 0x72, 0xe3, 0x03);
		if (!ret)
			ret = it_rmw(dev, 0x0f, 0x10, 0x00);
		return ret;
	}

	ret = it_rmw(dev, 0x72, 0xe3, 0x00);
	if (!ret)
		ret = it_rmw(dev, 0x0f, 0x10, 0x10);
	return ret;
}

static int it66121_write_avi_infoframe(struct mz0380_dev *dev,
				       const struct it66121_vic_entry *e,
				       bool out_rgb)
{
	bool bt709 = it66121_effective_bt709(dev, e);
	u8 pb[13] = { 0 };
	u8 sum = 0;
	unsigned int i;
	int ret;

	pb[0] = (out_rgb ? 0x00 : 0x20) | 0x10;
	pb[1] = (bt709 ? 0x80 : 0x40) | (e->aspect_16_9 ? 0x20 : 0x10) | 0x08;
	switch (READ_ONCE(dev->rgb_range_override)) {
	case V4L2_DV_RGB_RANGE_LIMITED:
		pb[2] = 0x04;
		break;
	case V4L2_DV_RGB_RANGE_FULL:
		pb[2] = 0x08;
		break;
	case V4L2_DV_RGB_RANGE_AUTO:
	default:
		pb[2] = 0x00;
		break;
	}
	pb[3] = e->vic;
	pb[4] = e->pixel_rep ? 0x01 : 0x00;

	for (i = 0; i < sizeof(pb); i++)
		sum += pb[i];

	ret = it_wr(dev, 0x0f, 0x01);
	if (ret)
		return ret;
	for (i = 0; i < 5 && !ret; i++)
		ret = it_wr(dev, 0x58 + i, pb[i]);
	if (!ret)
		ret = it_wr(dev, 0x5d, (u8)(0x6f - sum));
	for (i = 5; i < sizeof(pb) && !ret; i++)
		ret = it_wr(dev, 0x5e + (i - 5), pb[i]);
	if (ret) {
		it_wr(dev, 0x0f, 0x00);
		return ret;
	}
	ret = it_wr(dev, 0x0f, 0x00);
	if (!ret)
		ret = it_wr(dev, 0xcd, 0x03);
	return ret;
}

static int it66121_configure_audio(struct mz0380_dev *dev, u32 freq_hz)
{
	u32 n_val;
	u8 iec_fs;
	int ret;

	switch (freq_hz) {
	case 32000:
		n_val = 4096;
		iec_fs = 0x03;
		break;
	case 44100:
		n_val = 6272;
		iec_fs = 0x00;
		break;
	case 88200:
		n_val = 12544;
		iec_fs = 0x08;
		break;
	case 96000:
		n_val = 12288;
		iec_fs = 0x0a;
		break;
	case 176400:
		n_val = 25088;
		iec_fs = 0x0c;
		break;
	case 192000:
		n_val = 24576;
		iec_fs = 0x0e;
		break;
	case 48000:
	default:
		n_val = 6144;
		iec_fs = 0x02;
		break;
	}

	/* SetNCTS (Bank 1 0x33..0x35, Bank 0 0xc5 = 0x00 auto-CTS) */
	ret = it_wr(dev, 0x0f, 0x01);
	if (ret)
		return ret;
	ret = it_wr(dev, 0x33, n_val & 0xff);
	if (!ret)
		ret = it_wr(dev, 0x34, (n_val >> 8) & 0xff);
	if (!ret)
		ret = it_wr(dev, 0x35, (n_val >> 16) & 0x0f);
	if (ret) {
		it_wr(dev, 0x0f, 0x00);
		return ret;
	}
	ret = it_wr(dev, 0x0f, 0x00);
	if (!ret)
		ret = it_wr(dev, 0xc5, 0x00);
	if (ret)
		return ret;

	/* SetAudioMode (0x140262194): 2ch, 16-bit, standard I2S 256Fs */
	ret = it_rmw(dev, 0x04, 0x04, 0x04);
	if (!ret)
		ret = it_wr(dev, 0xe2, 0xe4);
	if (!ret)
		ret = it_wr(dev, 0xe3, 0x00);
	if (!ret)
		ret = it_wr(dev, 0xe4, 0x08);
	if (!ret)
		ret = it_wr(dev, 0xe0, 0x01);
	if (!ret)
		ret = it_wr(dev, 0xe1, 0x01);
	if (ret)
		return ret;

	ret = it_wr(dev, 0x0f, 0x01);
	if (ret)
		return ret;
	ret = it_wr(dev, 0x91, 0x00);
	if (!ret)
		ret = it_wr(dev, 0x92, 0x00);
	if (!ret)
		ret = it_wr(dev, 0x93, 0x01);
	if (!ret)
		ret = it_wr(dev, 0x94, 0x21);
	if (!ret)
		ret = it_wr(dev, 0x95, 0x43);
	if (!ret)
		ret = it_wr(dev, 0x96, 0x65);
	if (!ret)
		ret = it_wr(dev, 0x97, 0x87);
	if (!ret)
		ret = it_wr(dev, 0x98, iec_fs);
	if (!ret)
		ret = it_wr(dev, 0x99, ((u8)(~iec_fs) << 4) | 0x02);
	/* WriteAudioInfoFrame (0x14024a938 / 0x1402624f0): 2ch LPCM */
	if (!ret)
		ret = it_wr(dev, 0x68, 0x01);
	if (!ret)
		ret = it_wr(dev, 0x6b, 0x00);
	if (!ret)
		ret = it_wr(dev, 0x6c, 0x00);
	if (!ret)
		ret = it_wr(dev, 0x6d, 0x70);
	if (ret) {
		it_wr(dev, 0x0f, 0x00);
		return ret;
	}
	ret = it_wr(dev, 0x0f, 0x00);
	if (!ret)
		ret = it_wr(dev, 0xce, 0x03);
	if (!ret)
		ret = it_rmw(dev, 0x04, 0x04, 0x00);
	return ret;
}

static void it66121_mute_locked(struct mz0380_dev *dev)
{
	lockdep_assert_held(&it66121_lock);

	if (!dev->it66121_present)
		return;
	if (!dev->it66121_muted) {
		it_wr(dev, 0x0f, 0x00);
		it_wr(dev, 0xc1, 0x01);
		it_wr(dev, 0xc6, 0x03);
		it_wr(dev, 0x61, 0x30);
		dev->it66121_muted = true;
		dev->it66121_vic = 0;
		memset(&dev->it66121_last_mode, 0,
		       sizeof(dev->it66121_last_mode));
		dev->it66121_last_audio_hz = 0;
	}
}

static int it66121_apply_mode_locked(struct mz0380_dev *dev,
				     const struct v4l2_dv_timings *timings,
				     bool force)
{
	struct it66121_vic_entry e;
	bool highfreq, use_emb, hdmi_mode, out_rgb, tx_audio, same_mode;
	u32 audio_hz, fps;
	u8 marker = 0, st = 0, r;
	unsigned int wait_ms;
	int ret;

	lockdep_assert_held(&it66121_lock);

	if (!dev->it66121_ready) {
		ret = it66121_init_locked(dev);
		if (ret)
			return ret;
	} else {
		ret = it_wr(dev, 0x0f, 0x00);
		if (!ret)
			ret = it_rd(dev, 0x09, &marker);
		if (ret)
			return ret;
		if (marker != 0xb2) {
			ret = it66121_init_locked(dev);
			if (ret)
				return ret;
		}
	}

	if (!dev->it66121_present)
		return 0;

	if (!READ_ONCE(dev->tx_video_enable)) {
		it66121_mute_locked(dev);
		return 0;
	}

	it66121_lookup_vic(timings, &e);
	fps = mz0380_source_fps(timings);
	audio_hz = dev->mst_audio_freq ?: 48000;
	same_mode = dev->it66121_vic == e.vic &&
		    dev->it66121_last_mode.bt.width == timings->bt.width &&
		    dev->it66121_last_mode.bt.height == timings->bt.height &&
		    dev->it66121_last_mode.bt.interlaced == timings->bt.interlaced &&
		    mz0380_source_fps(&dev->it66121_last_mode) == fps &&
		    dev->it66121_last_audio_hz == audio_hz;

	if (!force && !dev->it66121_muted && same_mode)
		return 0;

	if (!dev->tx_edid_valid)
		it66121_read_edid_locked(dev);

	highfreq = timings->bt.pixelclock > 80000000ULL;
	use_emb = mz0380_tx_sync_emb && e.has_emb;
	hdmi_mode = !dev->tx_edid_valid || dev->tx_sink_hdmi;
	tx_audio = READ_ONCE(dev->tx_audio_enable);

	switch (READ_ONCE(dev->tx_color_mode)) {
	case MZ0380_TX_COLOR_RGB:
		out_rgb = true;
		break;
	case MZ0380_TX_COLOR_YUV422:
		out_rgb = false;
		break;
	case MZ0380_TX_COLOR_AUTO:
	default:
		out_rgb = !hdmi_mode || mz0380_tx_out_rgb;
		break;
	}

	ret = it_wr(dev, 0x0f, 0x00);
	if (!ret)
		ret = it_wr(dev, 0x04, 0x1d);
	if (!ret && hdmi_mode) {
		ret = it_wr(dev, 0xc1, 0x01);
		if (!ret)
			ret = it_wr(dev, 0xc6, 0x03);
	}
	if (ret)
		return ret;

	ret = it_rmw(dev, 0x70, 0xdc, 0x40 | (use_emb ? 0x08 : 0x00));
	if (ret)
		return ret;

	if (use_emb) {
		ret = it_wr(dev, 0x90, e.emb[0]);
		if (!ret)
			ret = it_wr(dev, 0x91, e.emb[1]);
		if (!ret)
			ret = it_wr(dev, 0x95, e.emb[2]);
		if (!ret)
			ret = it_wr(dev, 0x96, e.emb[3]);
		if (!ret)
			ret = it_wr(dev, 0x97, e.emb[4]);
		if (!ret)
			ret = it_wr(dev, 0xa0, e.emb[5]);
		if (!ret)
			ret = it_wr(dev, 0xa1, e.emb[6]);
		if (!ret)
			ret = it_wr(dev, 0xa2, e.emb[7]);
		if (!ret)
			ret = it_wr(dev, 0xa3, e.emb[8]);
		if (!ret)
			ret = it_wr(dev, 0xa6, e.vic == 6 ? 0x00 : 0x30);
		if (!ret)
			ret = it_wr(dev, 0xb1, 0x0c);
		if (!ret)
			ret = it_wr(dev, 0xb2, 0xea);
	} else {
		ret = it_wr(dev, 0x90, 0x00);
		for (r = 0x91; !ret && r <= 0xa3; r++)
			ret = it_wr(dev, r, 0xff);
	}
	if (ret)
		return ret;

	ret = it66121_set_csc(dev, &e, out_rgb);
	if (ret)
		return ret;

	/* HDMI or DVI mode (0x14024d3fe..0x14024d4bd) */
	ret = it_wr(dev, 0xc0, hdmi_mode ? 0x01 : 0x00);
	if (ret)
		return ret;
	ret = it_bank(dev, 1);
	if (ret)
		return ret;
	ret = it_wr(dev, 0x58, hdmi_mode ? 0x10 : 0x00);
	if (ret) {
		it_bank(dev, 0);
		return ret;
	}
	ret = it_bank(dev, 0);
	if (!ret)
		ret = it_rmw(dev, 0xc1, 0x03, hdmi_mode ? 0x03 : 0x00);
	if (!ret)
		ret = it_rmw(dev, 0xc6, 0x03, hdmi_mode ? 0x03 : 0x00);
	if (!ret)
		ret = it_rmw(dev, 0x71, 0xfc, 0x1c);
	if (ret)
		return ret;

	/* SetupAFE (0x14026a254): high-frequency cutoff at 80 MHz */
	ret = it_wr(dev, 0x61, 0x10);
	if (!ret)
		ret = it_rmw(dev, 0x62, 0x90, highfreq ? 0x80 : 0x10);
	if (!ret)
		ret = it_rmw(dev, 0x64, 0x89, highfreq ? 0x80 : 0x09);
	if (!ret)
		ret = it_rmw(dev, 0x68, 0x10, highfreq ? 0x00 : 0x10);
	if (!ret)
		ret = it_rmw(dev, 0x04, 0x3a, 0x00);
	if (!ret)
		ret = it_rmw(dev, 0x59, 0x08, 0x08);
	if (ret)
		return ret;

	if (hdmi_mode) {
		ret = it66121_write_avi_infoframe(dev, &e, out_rgb);
		if (ret)
			return ret;
	}

	ret = it_rmw(dev, 0x04, 0x08, 0x00);
	if (ret)
		return ret;
	for (wait_ms = 0; wait_ms < 250; wait_ms += 10) {
		if (it_rd(dev, 0x0e, &st) == 0 && (st & 0x10))
			break;
		msleep(10);
	}

	if (hdmi_mode) {
		if (tx_audio) {
			ret = it66121_configure_audio(dev, audio_hz);
		} else {
			ret = it_wr(dev, 0x0f, 0x00);
			if (!ret)
				ret = it_wr(dev, 0xce, 0x00);
			if (!ret)
				ret = it_wr(dev, 0xe0, 0x00);
			if (!ret)
				ret = it_rmw(dev, 0x04, 0x04, 0x04);
		}
		if (ret)
			return ret;
	}

	/* FireAFE + Clear AVMUTE */
	ret = it_wr(dev, 0x0f, 0x00);
	if (!ret)
		ret = it_wr(dev, 0x61, 0x00);
	if (!ret && hdmi_mode) {
		ret = it_wr(dev, 0xc1, 0x00);
		if (!ret)
			ret = it_wr(dev, 0xc6, 0x03);
	}
	if (ret)
		return ret;

	dev->it66121_vic = e.vic;
	dev->it66121_muted = false;
	dev->it66121_mode_sets++;
	dev->it66121_last_mode = *timings;
	dev->it66121_last_audio_hz = audio_hz;
	dev_info(&dev->pci->dev,
		 "IT66121 HDMI TX active: %ux%u%c@%u (VIC %u, %s, %s, %s, %s, audio=%uHz%s, st=0x%02x)\n",
		 timings->bt.width, timings->bt.height,
		 timings->bt.interlaced ? 'i' : 'p',
		 fps, e.vic,
		 hdmi_mode ? "HDMI" : "DVI",
		 highfreq ? "high-freq" : "low-freq",
		 use_emb ? "SyncEmb" : "ExtSync",
		 out_rgb ? "RGB" : "YUV422", audio_hz,
		 (hdmi_mode && tx_audio) ? "" : "(off)", st);
	return 0;
}

int mz0380_it66121_set_mode(struct mz0380_dev *dev,
			    const struct v4l2_dv_timings *timings)
{
	int ret;

	if (!mz0380_passthrough || dev->fw_state != MZ0380_FW_STATE_READY)
		return 0;

	mutex_lock(&it66121_lock);
	ret = it66121_apply_mode_locked(dev, timings, false);
	mutex_unlock(&it66121_lock);
	if (ret && ret != -ENODEV)
		dev_warn_ratelimited(&dev->pci->dev,
				     "IT66121 HDMI TX mode setup failed (%d)\n",
				     ret);
	return ret;
}

int mz0380_it66121_apply_user_settings(struct mz0380_dev *dev)
{
	struct v4l2_dv_timings timings;
	int ret = 0;

	if (!mz0380_passthrough || dev->fw_state != MZ0380_FW_STATE_READY)
		return 0;

	mutex_lock(&it66121_lock);
	if (!dev->it66121_present)
		goto out_unlock;

	if (!READ_ONCE(dev->tx_video_enable)) {
		it66121_mute_locked(dev);
		goto out_unlock;
	}

	if (READ_ONCE(dev->signal_locked)) {
		timings = dev->detected_timings;
		if (timings.bt.width && timings.bt.height)
			ret = it66121_apply_mode_locked(dev, &timings, true);
	}
out_unlock:
	mutex_unlock(&it66121_lock);
	if (ret && ret != -ENODEV)
		dev_warn_ratelimited(&dev->pci->dev,
				     "IT66121 apply user settings failed (%d)\n",
				     ret);
	return ret;
}

void mz0380_it66121_mute(struct mz0380_dev *dev)
{
	if (!mz0380_passthrough || !dev->it66121_present ||
	    dev->fw_state != MZ0380_FW_STATE_READY)
		return;

	mutex_lock(&it66121_lock);
	it66121_mute_locked(dev);
	mutex_unlock(&it66121_lock);
}

int mz0380_it66121_diag(struct mz0380_dev *dev, const char *args)
{
	u8 st = 0, r04 = 0, r61 = 0, r70 = 0, rc0 = 0, rc1 = 0;
	int ret = 0;

	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	if (!strcmp(args, "emb"))
		mz0380_tx_sync_emb = true;
	else if (!strcmp(args, "ext"))
		mz0380_tx_sync_emb = false;
	else if (!strcmp(args, "rgb"))
		mz0380_tx_out_rgb = true;
	else if (!strcmp(args, "yuv"))
		mz0380_tx_out_rgb = false;
	else if (!strcmp(args, "edid"))
		return mz0380_it66121_read_edid(dev);
	else if (!strcmp(args, "mute")) {
		mz0380_it66121_mute(dev);
		return 0;
	}

	mutex_lock(&it66121_lock);
	if (!strcmp(args, "reinit") || !dev->it66121_ready)
		ret = it66121_init_locked(dev);
	if (!ret && dev->it66121_present && READ_ONCE(dev->signal_locked)) {
		struct v4l2_dv_timings timings = dev->detected_timings;

		if (timings.bt.width && timings.bt.height)
			ret = it66121_apply_mode_locked(dev, &timings, true);
	}
	if (dev->it66121_present) {
		it_wr(dev, 0x0f, 0x00);
		it_rd(dev, 0x04, &r04);
		it_rd(dev, 0x0e, &st);
		it_rd(dev, 0x61, &r61);
		it_rd(dev, 0x70, &r70);
		it_rd(dev, 0xc0, &rc0);
		it_rd(dev, 0xc1, &rc1);
		dev_info(&dev->pci->dev,
			 "IT66121 status: id=%02x%02x%02x sink='%s'(%s) vic=%u muted=%u r04=%02x r0e=%02x r61=%02x r70=%02x rc0=%02x rc1=%02x\n",
			 dev->it66121_chip_id[0], dev->it66121_chip_id[1],
			 dev->it66121_chip_id[2], dev->tx_monitor_name,
			 dev->tx_sink_hdmi ? "HDMI" : "DVI",
			 dev->it66121_vic, dev->it66121_muted,
			 r04, st, r61, r70, rc0, rc1);
	}
	mutex_unlock(&it66121_lock);
	return ret;
}
