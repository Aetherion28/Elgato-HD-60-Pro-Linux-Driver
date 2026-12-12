// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 card-side hardware OSD, logo/splash burn-in, PIC_ENC r/w, and the
 * unified PCI sysfs extension hub.
 *
 * Wire protocols match e60MZ0380.X64.SYS:
 *   0x50 SET_OSD             (0x140289f94): 2x 32B commands, event_only=1, 5s
 *   0x51 SET_BAR             (0x140289e84): 4 params, event_only=1, 5s
 *   0x52 SET_VIDEO_INVISIBLE (0x140289f28): 1 param, fire-and-forget (t=0)
 *   0x60/0x61 LOGO DOWNLOAD  (0x14027851c..0x140279451): BAR0+0x60 staging, 60s
 *   0x62 SET_LOGO            (0x140289dfc): 2 params, event_only=1, 5s
 *   0x6e LOAD_FILES/PIC_ENC  (0x140247530 / 0x140247de0): 5 params, reply[2..5]
 */

#include <linux/ctype.h>
#include <linux/hex.h>
#include <linux/mm.h>
#include <linux/sysfs.h>

#include "mz0380.h"

#define MZ0380_OSD_CMD_TIMEOUT_MS	5000
#define MZ0380_OSD_DL_END_TIMEOUT_MS	60000
#define MZ0380_OSD_DL_SETTLE_MS		100

#define MZ0380_OSD_MAX_CH		7u
#define MZ0380_OSD_MAX_LINES		24u
#define MZ0380_OSD_MAX_COLOR		2u
#define MZ0380_OSD_DEFAULT_FONT_SIZE	10u
#define MZ0380_OSD_MAX_TEXT_LEN		64u
#define MZ0380_OSD_MAX_BAR_LINES	2u

#define MZ0380_OSD_LOGO_MAGIC		0x55aa55aau
#define MZ0380_OSD_LOGO_HDR_SIZE	12u
#define MZ0380_OSD_LOGO_MAX_W		320u
#define MZ0380_OSD_LOGO_MAX_H		240u
#define MZ0380_OSD_LOGO_SYSFS_MAX	0x40000u

#define MZ0380_OSD_SPLASH_W		320u
#define MZ0380_OSD_SPLASH_H		240u
#define MZ0380_OSD_SPLASH_SIZE		0x25800u
#define MZ0380_OSD_SPLASH_NO_SIGNAL	0x100u
#define MZ0380_OSD_SPLASH_HDCP		0x200u
#define MZ0380_OSD_SPLASH_STILL		0x300u

static void mz0380_osd_write_download_buf(struct mz0380_dev *dev,
					  const void *data, size_t size)
{
	void __iomem *dst = dev->lmmio[MZ0380_MAP_BAR_MMIO] +
			    MZ0380_MB_DOWNLOAD_OFFSET;
	const u8 *src = data;
	size_t off = 0;

	while (off + 4 <= size) {
		writel(get_unaligned_le32(src + off), dst + off);
		off += 4;
	}
	if (off < size) {
		u8 tail[4] = { 0 };

		memcpy(tail, src + off, size - off);
		writel(get_unaligned_le32(tail), dst + off);
	}
	wmb();
}

int mz0380_osd_set_text(struct mz0380_dev *dev, u8 ch, u8 line_idx, u8 color,
			u8 font_size, u16 x, u16 y, const char *text)
{
	u8 padded[MZ0380_OSD_MAX_TEXT_LEN] = { 0 };
	size_t len;
	unsigned int half, i;
	int ret;

	if (!dev || !text)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;
	if (ch > MZ0380_OSD_MAX_CH || line_idx >= MZ0380_OSD_MAX_LINES ||
	    color > MZ0380_OSD_MAX_COLOR)
		return -EINVAL;

	len = strnlen(text, MZ0380_OSD_MAX_TEXT_LEN + 1);
	if (len > MZ0380_OSD_MAX_TEXT_LEN)
		return -EINVAL;

	if (!font_size)
		font_size = MZ0380_OSD_DEFAULT_FONT_SIZE;

	memcpy(padded, text, len);

	for (half = 0; half < 2; half++) {
		u32 p[10] = { 0 };

		p[0] = (u32)(ch & 7u) |
		       ((u32)(color & 3u) << 3) |
		       (half ? 0x80u : 0u) |
		       ((u32)(len & 0xffu) << 8) |
		       ((u32)(line_idx & 0xffu) << 16) |
		       ((u32)(font_size & 0xffu) << 24);
		p[1] = (u32)x | ((u32)y << 16);
		for (i = 0; i < 8; i++)
			p[2 + i] = get_unaligned_le32(&padded[half * 32 + i * 4]);

		ret = mz0380_send_command_event(dev, MZ0380_CMD_SET_OSD,
						p, ARRAY_SIZE(p), NULL,
						MZ0380_OSD_CMD_TIMEOUT_MS);
		if (ret)
			return ret;
	}

	return 0;
}

int mz0380_osd_set_bar(struct mz0380_dev *dev, u8 ch, u8 line, bool show,
		       u16 x, u16 y, u16 w, u16 h,
		       u8 y_col, u8 u_col, u8 v_col)
{
	u32 p[4];

	if (!dev)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;
	if (ch > MZ0380_OSD_MAX_CH || line >= MZ0380_OSD_MAX_BAR_LINES)
		return -EINVAL;

	p[0] = (u32)ch | ((u32)line << 8) | ((show ? 1u : 0u) << 16);
	p[1] = (u32)x | ((u32)y << 16);
	p[2] = (u32)w | ((u32)h << 16);
	p[3] = 1u | ((u32)y_col << 8) | ((u32)u_col << 16) | ((u32)v_col << 24);

	return mz0380_send_command_event(dev, MZ0380_CMD_SET_BAR,
					 p, ARRAY_SIZE(p), NULL,
					 MZ0380_OSD_CMD_TIMEOUT_MS);
}

int mz0380_osd_set_video_invisible(struct mz0380_dev *dev, u8 ch,
				   bool invisible)
{
	u32 p[1];

	if (!dev)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;
	if (ch > MZ0380_OSD_MAX_CH)
		return -EINVAL;

	p[0] = (u32)ch | ((invisible ? 1u : 0u) << 8);

	return mz0380_send_command(dev, MZ0380_CMD_SET_VIDEO_INVISIBLE,
				   p, ARRAY_SIZE(p), NULL, 0);
}

int mz0380_osd_set_logo(struct mz0380_dev *dev, u8 ch, bool show, bool reload,
			u8 pic_order, u16 x, u16 y)
{
	u32 p[2];

	if (!dev)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;
	if (ch > MZ0380_OSD_MAX_CH)
		return -EINVAL;

	p[0] = (u32)ch |
	       ((show ? 1u : 0u) << 8) |
	       ((reload ? 1u : 0u) << 16) |
	       ((u32)pic_order << 24);
	p[1] = (u32)x | ((u32)y << 16);

	return mz0380_send_command_event(dev, MZ0380_CMD_SET_LOGO,
					 p, ARRAY_SIZE(p), NULL,
					 MZ0380_OSD_CMD_TIMEOUT_MS);
}

static int mz0380_osd_download_common(struct mz0380_dev *dev, u32 p0_slot,
				      u32 w, u32 h, const void *data,
				      size_t size)
{
	u32 begin_params[3];
	u32 end_param = 1;
	u32 card_res;
	int ret;

	if (!dev || !data)
		return -EINVAL;
	if (READ_ONCE(dev->fw_state) != MZ0380_FW_STATE_READY ||
	    !dev->lmmio[MZ0380_MAP_BAR_MMIO])
		return -ENODEV;
	if (size <= MZ0380_OSD_LOGO_HDR_SIZE || size > MZ0380_MB_DOWNLOAD_MAX)
		return -EINVAL;

	begin_params[0] = p0_slot;
	begin_params[1] = (u32)size;
	begin_params[2] = (w & 0xffffu) | ((h & 0xffffu) << 16);

	mutex_lock(&dev->fw_lock);
	if (dev->fw_state != MZ0380_FW_STATE_READY ||
	    !dev->lmmio[MZ0380_MAP_BAR_MMIO]) {
		ret = -ENODEV;
		goto out_unlock;
	}

	ret = mz0380_send_command_event(dev, MZ0380_CMD_LOGO_BEGIN,
					begin_params, ARRAY_SIZE(begin_params),
					NULL, MZ0380_OSD_CMD_TIMEOUT_MS);
	if (ret)
		goto out_unlock;

	mz0380_osd_write_download_buf(dev, data, size);

	card_res = 0;
	ret = mz0380_send_command_event_settle_param1(
		dev, MZ0380_CMD_LOGO_END, &end_param, 1,
		MZ0380_OSD_DL_END_TIMEOUT_MS, MZ0380_OSD_DL_SETTLE_MS,
		&card_res);
	if (ret)
		goto out_unlock;

	if (card_res != 0) {
		dev_err(&dev->pci->dev,
			"OSD/logo download failed: BAR0+0x08=0x%08x\n",
			card_res);
		ret = -EIO;
	}

out_unlock:
	mutex_unlock(&dev->fw_lock);
	return ret;
}

static int mz0380_osd_parse_logo_hdr(const void *data, size_t len,
				     u32 *w_out, u32 *h_out,
				     size_t *expected_out)
{
	const u8 *b = data;
	u32 magic, w, h;
	size_t pixels, expected;

	if (len < MZ0380_OSD_LOGO_HDR_SIZE)
		return -EINVAL;

	magic = get_unaligned_le32(b);
	w = get_unaligned_le32(b + 4);
	h = get_unaligned_le32(b + 8);

	if (magic != MZ0380_OSD_LOGO_MAGIC ||
	    !w || w > MZ0380_OSD_LOGO_MAX_W ||
	    !h || h > MZ0380_OSD_LOGO_MAX_H)
		return -EINVAL;

	pixels = (size_t)w * (size_t)h;
	expected = pixels * 2 + (pixels >> 1) + MZ0380_OSD_LOGO_HDR_SIZE;
	if (expected <= MZ0380_OSD_LOGO_HDR_SIZE ||
	    expected > MZ0380_MB_DOWNLOAD_MAX)
		return -EINVAL;

	if (w_out)
		*w_out = w;
	if (h_out)
		*h_out = h;
	if (expected_out)
		*expected_out = expected;
	return 0;
}

int mz0380_osd_download_logo(struct mz0380_dev *dev, u16 pic_index,
			     const void *data, size_t size)
{
	u32 w = 0, h = 0;
	size_t expected = 0;
	int ret;

	if (!dev || !data)
		return -EINVAL;
	if (size <= MZ0380_OSD_LOGO_HDR_SIZE || size > MZ0380_MB_DOWNLOAD_MAX)
		return -EINVAL;

	ret = mz0380_osd_parse_logo_hdr(data, size, &w, &h, &expected);
	if (ret || size != expected)
		return -EINVAL;

	return mz0380_osd_download_common(dev, (u32)pic_index << 16,
					  w, h, data, size);
}

int mz0380_osd_download_splash(struct mz0380_dev *dev, u32 slot_type,
			       const void *data, size_t size)
{
	if (!dev || !data)
		return -EINVAL;
	if (slot_type != MZ0380_OSD_SPLASH_NO_SIGNAL &&
	    slot_type != MZ0380_OSD_SPLASH_HDCP &&
	    slot_type != MZ0380_OSD_SPLASH_STILL)
		return -EINVAL;
	if (size != MZ0380_OSD_SPLASH_SIZE)
		return -EINVAL;

	return mz0380_osd_download_common(dev, slot_type,
					  MZ0380_OSD_SPLASH_W,
					  MZ0380_OSD_SPLASH_H,
					  data, size);
}

int mz0380_pic_enc_rw(struct mz0380_dev *dev, bool is_write, u16 offset,
		      u8 buf[16])
{
	u32 p[5] = { 0 };
	u32 reply[6] = { 0 };
	unsigned int i;
	int ret;

	if (!dev || !buf)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	p[0] = (is_write ? 1u : 0u) | ((u32)offset << 16);
	if (is_write) {
		for (i = 0; i < 4; i++)
			p[1 + i] = get_unaligned_le32(&buf[i * 4]);
	}

	ret = mz0380_send_command_event_reply(dev, MZ0380_CMD_LOAD_FILES,
					      p, ARRAY_SIZE(p), NULL,
					      MZ0380_OSD_CMD_TIMEOUT_MS,
					      reply, ARRAY_SIZE(reply));
	if (ret)
		return ret;

	if (!is_write) {
		for (i = 0; i < 4; i++)
			put_unaligned_le32(reply[2 + i], &buf[i * 4]);
	}

	return 0;
}

/* ---- Unified PCI device sysfs attribute hub ---------------------------- */

static u16 gv7601_spi_selected_reg;

static void mz0380_osd_logo_stage_reset_locked(struct mz0380_dev *dev)
{
	lockdep_assert_held(&dev->osd_logo_lock);
	kvfree(dev->osd_logo_buf);
	dev->osd_logo_buf = NULL;
	dev->osd_logo_expected = 0;
	dev->osd_logo_received = 0;
}

static struct mz0380_dev *mz0380_sysfs_dev(struct device *d)
{
	return pci_get_drvdata(to_pci_dev(d));
}

static ssize_t osd_text_store(struct device *d, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	char tmp[256];
	size_t copy_len;
	unsigned int line, color, font, x, y;
	int consumed = 0;
	const char *text;
	int ret;

	if (!dev)
		return -ENODEV;

	copy_len = min(count, sizeof(tmp) - 1);
	memcpy(tmp, buf, copy_len);
	tmp[copy_len] = '\0';
	while (copy_len > 0 &&
	       (tmp[copy_len - 1] == '\n' || tmp[copy_len - 1] == '\r'))
		tmp[--copy_len] = '\0';

	if (sscanf(tmp, "%u %u %u %u %u%n",
		   &line, &color, &font, &x, &y, &consumed) < 5)
		return -EINVAL;
	if (line >= MZ0380_OSD_MAX_LINES || color > MZ0380_OSD_MAX_COLOR ||
	    font > U8_MAX || x > U16_MAX || y > U16_MAX)
		return -EINVAL;

	text = tmp + consumed;
	if (*text == ' ' || *text == '\t')
		text++;

	ret = mz0380_osd_set_text(dev, 0, (u8)line, (u8)color, (u8)font,
				  (u16)x, (u16)y, text);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_WO(osd_text);

static ssize_t osd_bar_store(struct device *d, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	unsigned int line, show, x, y, w, h, y_col, u_col, v_col;
	int ret;

	if (!dev)
		return -ENODEV;

	if (sscanf(buf, "%u %u %u %u %u %u %u %u %u",
		   &line, &show, &x, &y, &w, &h, &y_col, &u_col, &v_col) != 9)
		return -EINVAL;
	if (line >= MZ0380_OSD_MAX_BAR_LINES ||
	    x > U16_MAX || y > U16_MAX || w > U16_MAX || h > U16_MAX ||
	    y_col > U8_MAX || u_col > U8_MAX || v_col > U8_MAX)
		return -EINVAL;

	ret = mz0380_osd_set_bar(dev, 0, (u8)line, !!show,
				 (u16)x, (u16)y, (u16)w, (u16)h,
				 (u8)y_col, (u8)u_col, (u8)v_col);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_WO(osd_bar);

static ssize_t osd_logo_pos_store(struct device *d,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	unsigned int show, reload, pic_order, x, y;
	int ret;

	if (!dev)
		return -ENODEV;

	if (sscanf(buf, "%u %u %u %u %u",
		   &show, &reload, &pic_order, &x, &y) != 5)
		return -EINVAL;
	if (pic_order > U8_MAX || x > U16_MAX || y > U16_MAX)
		return -EINVAL;

	ret = mz0380_osd_set_logo(dev, 0, !!show, !!reload, (u8)pic_order,
				  (u16)x, (u16)y);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_WO(osd_logo_pos);

static ssize_t video_invisible_store(struct device *d,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	bool invisible;
	int ret;

	if (!dev)
		return -ENODEV;

	ret = kstrtobool(buf, &invisible);
	if (ret)
		return ret;

	ret = mz0380_osd_set_video_invisible(dev, 0, invisible);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_WO(video_invisible);

static ssize_t pic_enc_show(struct device *d, struct device_attribute *attr,
			    char *buf)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	u8 data[MZ0380_LOAD_FILES_CHUNK] = { 0 };
	int ret;

	if (!dev)
		return -ENODEV;

	ret = mz0380_pic_enc_rw(dev, false, 0, data);
	if (ret)
		return ret;

	return sysfs_emit(buf, "%16phN\n", data);
}

static ssize_t pic_enc_store(struct device *d, struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	unsigned int offset = 0;
	char hex_str[34] = { 0 };
	u8 data[MZ0380_LOAD_FILES_CHUNK];
	int ret;

	if (!dev)
		return -ENODEV;

	if (sscanf(buf, "%x %33s", &offset, hex_str) != 2)
		return -EINVAL;
	if (offset > U16_MAX || strlen(hex_str) != 32)
		return -EINVAL;
	if (hex2bin(data, hex_str, sizeof(data)))
		return -EINVAL;

	ret = mz0380_pic_enc_rw(dev, true, (u16)offset, data);
	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR(pic_enc, 0600, pic_enc_show, pic_enc_store);

static ssize_t fw_flash_store(struct device *d, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	char cmd[16] = { 0 };
	char fname[130] = { 0 };
	unsigned int part_id = 0;
	int ret;

	if (!dev)
		return -ENODEV;

	if (sscanf(buf, "%15s", cmd) != 1)
		return -EINVAL;

	if (!strcmp(cmd, "dryrun")) {
		if (sscanf(buf, "%*15s %129s", fname) != 1 ||
		    strlen(fname) > 128)
			return -EINVAL;
		ret = mz0380_fw_flash_app(dev, fname, true);
	} else if (!strcmp(cmd, "app")) {
		if (sscanf(buf, "%*15s %129s", fname) != 1 ||
		    strlen(fname) > 128)
			return -EINVAL;
		ret = mz0380_fw_flash_app(dev, fname, false);
	} else if (!strcmp(cmd, "base")) {
		if (sscanf(buf, "%*15s %u %129s", &part_id, fname) != 2 ||
		    strlen(fname) > 128)
			return -EINVAL;
		ret = mz0380_fw_flash_base(dev, part_id, fname, false);
	} else {
		return -EINVAL;
	}

	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR_WO(fw_flash);

static ssize_t gpio_show(struct device *d, struct device_attribute *attr,
			 char *buf)
{
	static const u8 pins[] = { 0, 1, 2, 3, 6, 8, 9, 10, 11 };
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	unsigned int i;
	ssize_t len = 0;

	if (!dev)
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(pins); i++) {
		bool lvl = false;
		int ret;

		ret = mz0380_hw_gpio_read(dev, pins[i], &lvl);
		if (ret)
			return ret;
		len += sysfs_emit_at(buf, len, "%spin%u=%u",
				     i ? " " : "", pins[i], lvl ? 1u : 0u);
	}
	len += sysfs_emit_at(buf, len, "\n");
	return len;
}

static ssize_t gpio_store(struct device *d, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	char cmd[16] = { 0 };
	char arg[16] = { 0 };
	unsigned int pin = 0, val = 0;
	int ret;

	if (!dev)
		return -ENODEV;

	if (sscanf(buf, "%15s", cmd) != 1)
		return -EINVAL;

	if (!strcmp(cmd, "init")) {
		ret = mz0380_hw_init_gpio_dirs(dev);
	} else if (!strcmp(cmd, "set")) {
		if (sscanf(buf, "%*15s %u %u", &pin, &val) != 2 || pin > 31)
			return -EINVAL;
		ret = mz0380_hw_gpio_set(dev, (u8)pin, !!val);
	} else if (!strcmp(cmd, "dir")) {
		bool is_input;

		if (sscanf(buf, "%*15s %u %15s", &pin, arg) != 2 || pin > 31)
			return -EINVAL;
		if (!strcmp(arg, "in") || !strcmp(arg, "1"))
			is_input = true;
		else if (!strcmp(arg, "out") || !strcmp(arg, "0"))
			is_input = false;
		else
			return -EINVAL;
		ret = mz0380_hw_gpio_dir(dev, (u8)pin, is_input);
	} else {
		return -EINVAL;
	}

	return ret ? ret : (ssize_t)count;
}
static DEVICE_ATTR(gpio, 0600, gpio_show, gpio_store);

static ssize_t gv7601_spi_show(struct device *d, struct device_attribute *attr,
			       char *buf)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	u16 reg = READ_ONCE(gv7601_spi_selected_reg);
	u16 val = 0;
	int ret;

	if (!dev)
		return -ENODEV;

	ret = mz0380_hw_spi_read(dev, reg, &val);
	if (ret)
		return ret;

	return sysfs_emit(buf, "0x%04x=0x%04x\n", reg, val);
}

static ssize_t gv7601_spi_store(struct device *d, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	unsigned int reg = 0, val = 0;
	char op = 0;
	int n, ret;

	if (!dev)
		return -ENODEV;

	n = sscanf(buf, " %c %x %x", &op, &reg, &val);
	if (n == 2 && (op == 'r' || op == 'R')) {
		u16 rd = 0;

		if (reg > U16_MAX)
			return -EINVAL;
		ret = mz0380_hw_spi_read(dev, (u16)reg, &rd);
		if (ret)
			return ret;
		WRITE_ONCE(gv7601_spi_selected_reg, (u16)reg);
		return (ssize_t)count;
	}
	if (n == 3 && (op == 'w' || op == 'W')) {
		if (reg > U16_MAX || val > U16_MAX)
			return -EINVAL;
		ret = mz0380_hw_spi_write(dev, (u16)reg, (u16)val);
		return ret ? ret : (ssize_t)count;
	}

	n = sscanf(buf, "%x %x", &reg, &val);
	if (n == 1) {
		u16 rd = 0;

		if (reg > U16_MAX)
			return -EINVAL;
		ret = mz0380_hw_spi_read(dev, (u16)reg, &rd);
		if (ret)
			return ret;
		WRITE_ONCE(gv7601_spi_selected_reg, (u16)reg);
		return (ssize_t)count;
	}
	if (n == 2) {
		if (reg > U16_MAX || val > U16_MAX)
			return -EINVAL;
		ret = mz0380_hw_spi_write(dev, (u16)reg, (u16)val);
		return ret ? ret : (ssize_t)count;
	}

	return -EINVAL;
}
static DEVICE_ATTR(gv7601_spi, 0600, gv7601_spi_show, gv7601_spi_store);

static ssize_t i2c_combo_store(struct device *d, struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	unsigned int dev8 = 0, len = 0;
	char hex_str[66] = { 0 };
	u8 data[32] = { 0 };
	char op = 0;
	int ret;

	if (!dev)
		return -ENODEV;

	if (sscanf(buf, " %c %x", &op, &dev8) != 2 || dev8 > U8_MAX)
		return -EINVAL;

	if (op == 'r' || op == 'R') {
		if (sscanf(buf, " %*c %*x %u", &len) != 1 ||
		    !len || len > sizeof(data))
			return -EINVAL;
		ret = mz0380_hw_i2c_combo(dev, (u8)dev8, true, data, len);
		if (ret)
			return ret;
		dev_info(&dev->pci->dev, "i2c_combo read dev=0x%02x len=%u: %*ph\n",
			 dev8, len, (int)len, data);
		return (ssize_t)count;
	}

	if (op == 'w' || op == 'W') {
		size_t hex_len;

		if (sscanf(buf, " %*c %*x %65s", hex_str) != 1)
			return -EINVAL;
		hex_len = strlen(hex_str);
		if (!hex_len || (hex_len & 1u) || hex_len > sizeof(data) * 2)
			return -EINVAL;
		len = (unsigned int)(hex_len / 2);
		if (hex2bin(data, hex_str, len))
			return -EINVAL;
		ret = mz0380_hw_i2c_combo(dev, (u8)dev8, false, data, len);
		return ret ? ret : (ssize_t)count;
	}

	return -EINVAL;
}
static DEVICE_ATTR_WO(i2c_combo);

static ssize_t osd_logo_write(struct file *filp, struct kobject *kobj,
			      const struct bin_attribute *attr, char *buf,
			      loff_t off, size_t count)
{
	struct device *d = kobj_to_dev(kobj);
	struct mz0380_dev *dev = mz0380_sysfs_dev(d);
	size_t expected = 0;
	int ret;

	if (!dev)
		return -ENODEV;
	if (!count)
		return 0;
	if (off < 0 || (u64)off + count > MZ0380_OSD_LOGO_SYSFS_MAX)
		return -EFBIG;

	mutex_lock(&dev->osd_logo_lock);

	if (off == 0) {
		mz0380_osd_logo_stage_reset_locked(dev);

		if (count < MZ0380_OSD_LOGO_HDR_SIZE) {
			dev->osd_logo_buf = kvmalloc(MZ0380_OSD_LOGO_HDR_SIZE,
						     GFP_KERNEL);
			if (!dev->osd_logo_buf) {
				mutex_unlock(&dev->osd_logo_lock);
				return -ENOMEM;
			}
			memcpy(dev->osd_logo_buf, buf, count);
			dev->osd_logo_expected = 0;
			dev->osd_logo_received = count;
			mutex_unlock(&dev->osd_logo_lock);
			return (ssize_t)count;
		}

		ret = mz0380_osd_parse_logo_hdr(buf, count, NULL, NULL,
						&expected);
		if (ret || expected > MZ0380_OSD_LOGO_SYSFS_MAX ||
		    count > expected) {
			mutex_unlock(&dev->osd_logo_lock);
			return -EINVAL;
		}

		if (count == expected) {
			mutex_unlock(&dev->osd_logo_lock);
			ret = mz0380_osd_download_logo(dev, 0, buf, count);
			return ret ? ret : (ssize_t)count;
		}

		dev->osd_logo_buf = kvmalloc(expected, GFP_KERNEL);
		if (!dev->osd_logo_buf) {
			mutex_unlock(&dev->osd_logo_lock);
			return -ENOMEM;
		}
		memcpy(dev->osd_logo_buf, buf, count);
		dev->osd_logo_expected = expected;
		dev->osd_logo_received = count;
		mutex_unlock(&dev->osd_logo_lock);
		return (ssize_t)count;
	}

	if (!dev->osd_logo_buf || (size_t)off != dev->osd_logo_received) {
		mz0380_osd_logo_stage_reset_locked(dev);
		mutex_unlock(&dev->osd_logo_lock);
		return -EINVAL;
	}

	if (!dev->osd_logo_expected) {
		if ((size_t)off + count < MZ0380_OSD_LOGO_HDR_SIZE) {
			memcpy(dev->osd_logo_buf + off, buf, count);
			dev->osd_logo_received += count;
			mutex_unlock(&dev->osd_logo_lock);
			return (ssize_t)count;
		}

		{
			u8 hdr[MZ0380_OSD_LOGO_HDR_SIZE];
			u8 *full;

			memcpy(hdr, dev->osd_logo_buf, (size_t)off);
			memcpy(hdr + off, buf,
			       MZ0380_OSD_LOGO_HDR_SIZE - (size_t)off);
			ret = mz0380_osd_parse_logo_hdr(hdr, sizeof(hdr), NULL,
							NULL, &expected);
			if (ret || expected > MZ0380_OSD_LOGO_SYSFS_MAX ||
			    (size_t)off + count > expected) {
				mz0380_osd_logo_stage_reset_locked(dev);
				mutex_unlock(&dev->osd_logo_lock);
				return -EINVAL;
			}
			full = kvmalloc(expected, GFP_KERNEL);
			if (!full) {
				mz0380_osd_logo_stage_reset_locked(dev);
				mutex_unlock(&dev->osd_logo_lock);
				return -ENOMEM;
			}
			memcpy(full, dev->osd_logo_buf, (size_t)off);
			memcpy(full + off, buf, count);
			kvfree(dev->osd_logo_buf);
			dev->osd_logo_buf = full;
			dev->osd_logo_expected = expected;
			dev->osd_logo_received = (size_t)off + count;
		}
	} else {
		if ((size_t)off + count > dev->osd_logo_expected) {
			mz0380_osd_logo_stage_reset_locked(dev);
			mutex_unlock(&dev->osd_logo_lock);
			return -EINVAL;
		}

		memcpy(dev->osd_logo_buf + off, buf, count);
		dev->osd_logo_received += count;
	}

	if (dev->osd_logo_received == dev->osd_logo_expected) {
		u8 *upload = dev->osd_logo_buf;
		size_t total = dev->osd_logo_expected;

		dev->osd_logo_buf = NULL;
		dev->osd_logo_expected = 0;
		dev->osd_logo_received = 0;
		mutex_unlock(&dev->osd_logo_lock);

		ret = mz0380_osd_download_logo(dev, 0, upload, total);
		kvfree(upload);
		return ret ? ret : (ssize_t)count;
	}

	mutex_unlock(&dev->osd_logo_lock);
	return (ssize_t)count;
}
static const BIN_ATTR_WO(osd_logo, MZ0380_OSD_LOGO_SYSFS_MAX);

static struct attribute *mz0380_ext_attrs[] = {
	&dev_attr_osd_text.attr,
	&dev_attr_osd_bar.attr,
	&dev_attr_osd_logo_pos.attr,
	&dev_attr_video_invisible.attr,
	&dev_attr_pic_enc.attr,
	&dev_attr_fw_flash.attr,
	&dev_attr_gpio.attr,
	&dev_attr_gv7601_spi.attr,
	&dev_attr_i2c_combo.attr,
	NULL,
};

static const struct attribute_group mz0380_ext_attr_group = {
	.attrs = mz0380_ext_attrs,
};

int mz0380_ext_sysfs_register(struct mz0380_dev *dev)
{
	int ret;

	if (!dev || !dev->pci)
		return -EINVAL;
	if (dev->ext_sysfs_created)
		return 0;

	ret = sysfs_create_group(&dev->pci->dev.kobj, &mz0380_ext_attr_group);
	if (ret)
		return ret;

	ret = sysfs_create_bin_file(&dev->pci->dev.kobj, &bin_attr_osd_logo);
	if (ret) {
		sysfs_remove_group(&dev->pci->dev.kobj, &mz0380_ext_attr_group);
		return ret;
	}

	dev->ext_sysfs_created = true;
	return 0;
}

void mz0380_ext_sysfs_unregister(struct mz0380_dev *dev)
{
	if (!dev || !dev->pci || !dev->ext_sysfs_created)
		return;

	sysfs_remove_bin_file(&dev->pci->dev.kobj, &bin_attr_osd_logo);
	sysfs_remove_group(&dev->pci->dev.kobj, &mz0380_ext_attr_group);
	dev->ext_sysfs_created = false;

	mutex_lock(&dev->osd_logo_lock);
	mz0380_osd_logo_stage_reset_locked(dev);
	mutex_unlock(&dev->osd_logo_lock);
}
