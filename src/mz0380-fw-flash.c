// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 safety-gated SPI flash firmware flasher (opcodes 0x0b/0x0c and
 * 0x0e/0x0f).
 *
 * Wire protocol matches e60MZ0380.X64.SYS:
 *   - MZ0380_DownloadFirmware     (0x1402781cc): 0x0b -> BAR0+0x60 -> 0x0c (60s)
 *   - MZ0380_DownloadBaseFirmware (0x140277e5c): 0x0e -> BAR0+0x60 -> 0x0f (180s)
 *     partition_id: 0 = LOADER, 1 = ZIMAGE, 2 = ROOTFS
 *
 * Non-dry-run flashing is blocked by default until the operator explicitly
 * enables mz0380.allow_fw_flash=1.
 */

#include <linux/ctype.h>
#include <linux/firmware.h>

#include "mz0380.h"

#define MZ0380_FW_BEGIN_TIMEOUT_MS	5000
#define MZ0380_FW_APP_END_TIMEOUT_MS	60000
#define MZ0380_FW_BASE_END_TIMEOUT_MS	180000
#define MZ0380_FW_POST_END_SETTLE_MS	100
#define MZ0380_FW_NAME_MAX		128
#define MZ0380_FW_PART_MAX		2u

static const char *mz0380_fw_part_name(u32 partition_id)
{
	switch (partition_id) {
	case 0:
		return "LOADER";
	case 1:
		return "ZIMAGE";
	case 2:
		return "ROOTFS";
	default:
		return "UNKNOWN";
	}
}

static bool mz0380_fw_filename_valid(const char *filename)
{
	size_t len, i;

	if (!filename || !filename[0])
		return false;

	len = strnlen(filename, MZ0380_FW_NAME_MAX + 1);
	if (!len || len > MZ0380_FW_NAME_MAX)
		return false;
	if (strstr(filename, ".."))
		return false;

	for (i = 0; i < len; i++) {
		unsigned char c = filename[i];

		if (c == '/' || c == '\\' || !isprint(c) || isspace(c))
			return false;
	}
	return true;
}

static u32 mz0380_fw_crc32_ieee(const u8 *data, size_t len)
{
	u32 crc = ~0u;
	size_t i;
	unsigned int bit;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (bit = 0; bit < 8; bit++) {
			if (crc & 1u)
				crc = (crc >> 1) ^ 0xedb88320u;
			else
				crc >>= 1;
		}
	}
	return ~crc;
}

static void mz0380_fw_write_download_buf(struct mz0380_dev *dev,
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

static int mz0380_fw_flash_common(struct mz0380_dev *dev, bool is_base,
				  u32 partition_id, const char *filename,
				  bool dry_run)
{
	char fw_path[sizeof("mz0380/") + MZ0380_FW_NAME_MAX];
	const struct firmware *fw = NULL;
	u32 begin_params[2];
	u32 end_param = 1;
	u32 card_res;
	int ret;

	if (!dev)
		return -EINVAL;
	if (is_base && partition_id > MZ0380_FW_PART_MAX) {
		dev_err(&dev->pci->dev,
			"invalid base firmware partition_id %u (expected 0=LOADER, 1=ZIMAGE, 2=ROOTFS)\n",
			partition_id);
		return -EINVAL;
	}
	if (!dry_run && !READ_ONCE(mz0380_allow_fw_flash)) {
		dev_err(&dev->pci->dev,
			"firmware flashing blocked: set mz0380.allow_fw_flash=1 to unlock\n");
		return -EPERM;
	}
	if (!mz0380_fw_filename_valid(filename)) {
		dev_err(&dev->pci->dev,
			"invalid firmware filename (must be a plain file inside /lib/firmware/mz0380/)\n");
		return -EINVAL;
	}

	snprintf(fw_path, sizeof(fw_path), "mz0380/%s", filename);
	ret = request_firmware(&fw, fw_path, &dev->pci->dev);
	if (ret) {
		dev_err(&dev->pci->dev,
			"request_firmware(%s) failed: %d\n", fw_path, ret);
		return ret;
	}

	if (!fw->size || fw->size > MZ0380_MB_DOWNLOAD_MAX) {
		dev_err(&dev->pci->dev,
			"firmware %s size %zu out of range (1..%u bytes)\n",
			fw_path, fw->size, MZ0380_MB_DOWNLOAD_MAX);
		ret = -EINVAL;
		goto out_release;
	}

	if (dry_run) {
		u8 head[4] = { 0 };
		size_t head_len = min_t(size_t, fw->size, sizeof(head));
		u32 crc = mz0380_fw_crc32_ieee(fw->data, fw->size);

		memcpy(head, fw->data, head_len);
		dev_info(&dev->pci->dev,
			 "firmware dry-run OK: %s (%zu bytes, max %u, head=%4phN, crc32=0x%08x) — no mailbox commands sent\n",
			 fw_path, fw->size, MZ0380_MB_DOWNLOAD_MAX, head, crc);
		ret = 0;
		goto out_release;
	}

	if (READ_ONCE(dev->fw_state) != MZ0380_FW_STATE_READY ||
	    !dev->lmmio[MZ0380_MAP_BAR_MMIO]) {
		dev_err(&dev->pci->dev,
			"firmware flash aborted: card mailbox not ready\n");
		ret = -ENODEV;
		goto out_release;
	}

	mutex_lock(&dev->lock);
	if (mz0380_any_streaming(dev)) {
		dev_err(&dev->pci->dev,
			"firmware flash refused: stop all video captures before flashing firmware\n");
		mutex_unlock(&dev->lock);
		ret = -EBUSY;
		goto out_release;
	}
	mz0380_dma_quiesce(dev);

	mutex_lock(&dev->fw_lock);
	if (dev->fw_state != MZ0380_FW_STATE_READY ||
	    !dev->lmmio[MZ0380_MAP_BAR_MMIO]) {
		dev_err(&dev->pci->dev,
			"firmware flash aborted: card mailbox not ready\n");
		ret = -ENODEV;
		goto out_unlock;
	}

	dev_info(&dev->pci->dev,
		 "starting %s firmware flash%s%s from %s (%zu bytes)\n",
		 is_base ? "base" : "app",
		 is_base ? " partition " : "",
		 is_base ? mz0380_fw_part_name(partition_id) : "",
		 fw_path, fw->size);

	if (is_base) {
		begin_params[0] = partition_id;
		begin_params[1] = (u32)fw->size;
		ret = mz0380_send_command_event(dev, MZ0380_CMD_BASE_FW_BEGIN,
						begin_params, 2, NULL,
						MZ0380_FW_BEGIN_TIMEOUT_MS);
	} else {
		begin_params[0] = (u32)fw->size;
		ret = mz0380_send_command_event(dev, MZ0380_CMD_FW_BEGIN,
						begin_params, 1, NULL,
						MZ0380_FW_BEGIN_TIMEOUT_MS);
	}
	if (ret) {
		dev_err(&dev->pci->dev,
			"firmware flash BEGIN (op 0x%02x) failed: %d\n",
			is_base ? MZ0380_CMD_BASE_FW_BEGIN : MZ0380_CMD_FW_BEGIN,
			ret);
		goto out_unlock;
	}

	mz0380_fw_write_download_buf(dev, fw->data, fw->size);

	{
		u32 end_op = is_base ? MZ0380_CMD_BASE_FW_END
				     : MZ0380_CMD_FW_END;
		unsigned int end_timeout_ms =
			is_base ? MZ0380_FW_BASE_END_TIMEOUT_MS
				: MZ0380_FW_APP_END_TIMEOUT_MS;

		card_res = 0;
		ret = mz0380_send_command_event_settle_param1(
			dev, end_op, &end_param, 1, end_timeout_ms,
			MZ0380_FW_POST_END_SETTLE_MS, &card_res);
		if (ret) {
			dev_err(&dev->pci->dev,
				"firmware flash END (op 0x%02x) failed: %d\n",
				end_op, ret);
			goto out_unlock;
		}
	}

	if (card_res != 0) {
		dev_err(&dev->pci->dev,
			"firmware flash reported card error BAR0+0x08=0x%08x\n",
			card_res);
		ret = -EIO;
		goto out_unlock;
	}

out_unlock:
	mutex_unlock(&dev->fw_lock);
	mutex_unlock(&dev->lock);

	if (!ret)
		dev_info(&dev->pci->dev,
			 "firmware flash succeeded (%zu bytes) — perform a full power-off cold boot to run the new image\n",
			 fw->size);

out_release:
	release_firmware(fw);
	return ret;
}

int mz0380_fw_flash_app(struct mz0380_dev *dev, const char *filename,
			bool dry_run)
{
	return mz0380_fw_flash_common(dev, false, 0, filename, dry_run);
}

int mz0380_fw_flash_base(struct mz0380_dev *dev, u32 partition_id,
			 const char *filename, bool dry_run)
{
	return mz0380_fw_flash_common(dev, true, partition_id, filename,
				      dry_run);
}
