// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * MZ0380 hardware extension primitives:
 *   - GPIO read/set/dir (mailbox opcodes 0x14 / 0x15 / 0x17)
 *   - Yuan GV7601 SDI SPI register access (0x18 / 0x19, safety-gated)
 *   - Generic I2C combo transactions up to 32 bytes (0x20)
 *
 * Wire formats match e60MZ0380.X64.SYS:
 *   0x14 GPIO_READ  (0x140279e90): nparams=2, p={1<<pin, 0}, reply in PARAM2
 *   0x15 GPIO_SET   (0x140289d40): nparams=2, p={1<<pin, level<<pin}
 *   0x17 GPIO_DIR   (0x140289cc0): nparams=2, p={1<<pin, is_input<<pin}
 *   0x18 SPI_READ   (0x140279f8c): nparams=2, p={reg, 0}, reply in PARAM2
 *   0x19 SPI_WRITE  (0x14028a0ac): nparams=2, p={reg, val}
 *   0x20 I2C_COMBO  (0x140277ce8): p[0]=dev8|(is_read<<8)|(len<<16),
 *                                  read nparams=1 -> reply[2..9],
 *                                  write nparams=9 -> p[1..8]
 */

#include "mz0380.h"

#define MZ0380_HW_EXT_TIMEOUT_MS	5000
#define MZ0380_HW_GPIO_MAX_PIN		31
#define MZ0380_HW_I2C_COMBO_MAX		32

int mz0380_hw_gpio_read(struct mz0380_dev *dev, u8 pin, bool *level)
{
	u32 params[2];
	u32 reply[3] = { 0 };
	int ret;

	if (!dev || !level || pin > MZ0380_HW_GPIO_MAX_PIN)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	params[0] = BIT(pin);
	params[1] = 0;

	ret = mz0380_send_command_reply(dev, MZ0380_CMD_GPIO_READ,
					params, ARRAY_SIZE(params),
					NULL, MZ0380_HW_EXT_TIMEOUT_MS,
					reply, ARRAY_SIZE(reply));
	if (ret)
		return ret;

	*level = (reply[2] >> pin) & 1u;
	return 0;
}

int mz0380_hw_gpio_set(struct mz0380_dev *dev, u8 pin, bool level)
{
	u32 params[2];

	if (!dev || pin > MZ0380_HW_GPIO_MAX_PIN)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	params[0] = BIT(pin);
	params[1] = level ? BIT(pin) : 0u;

	return mz0380_send_command(dev, MZ0380_CMD_GPIO_SET,
				   params, ARRAY_SIZE(params),
				   NULL, MZ0380_HW_EXT_TIMEOUT_MS);
}

int mz0380_hw_gpio_dir(struct mz0380_dev *dev, u8 pin, bool is_input)
{
	u32 params[2];

	if (!dev || pin > MZ0380_HW_GPIO_MAX_PIN)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	params[0] = BIT(pin);
	params[1] = is_input ? BIT(pin) : 0u;

	return mz0380_send_command(dev, MZ0380_CMD_GPIO_DIR,
				   params, ARRAY_SIZE(params),
				   NULL, MZ0380_HW_EXT_TIMEOUT_MS);
}

/*
 * Exact Windows StartDevice GPIO direction setup (0x14027ba19..0x14027ba7a):
 * pins 0, 6 = input (1); pins 1, 2, 8, 9, 10, 11 = output (0).
 */
int mz0380_hw_init_gpio_dirs(struct mz0380_dev *dev)
{
	static const struct {
		u8 pin;
		bool is_input;
	} gpio_init_tbl[] = {
		{  0, true  },
		{  6, true  },
		{  1, false },
		{  2, false },
		{  8, false },
		{  9, false },
		{ 10, false },
		{ 11, false },
	};
	unsigned int i;
	int ret;

	if (!dev)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	for (i = 0; i < ARRAY_SIZE(gpio_init_tbl); i++) {
		ret = mz0380_hw_gpio_dir(dev, gpio_init_tbl[i].pin,
					 gpio_init_tbl[i].is_input);
		if (ret) {
			dev_warn(&dev->pci->dev,
				 "GPIO_DIR init failed on pin %u (%s): %d\n",
				 gpio_init_tbl[i].pin,
				 gpio_init_tbl[i].is_input ? "in" : "out",
				 ret);
			return ret;
		}
	}

	return 0;
}

int mz0380_hw_spi_read(struct mz0380_dev *dev, u16 reg, u16 *val)
{
	u32 params[2];
	u32 reply[3] = { 0 };
	int ret;

	if (!READ_ONCE(mz0380_allow_gv7601_spi))
		return -EPERM;
	if (!dev || !val)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	params[0] = reg;
	params[1] = 0;

	ret = mz0380_send_command_reply(dev, MZ0380_CMD_SPI_READ,
					params, ARRAY_SIZE(params),
					NULL, MZ0380_HW_EXT_TIMEOUT_MS,
					reply, ARRAY_SIZE(reply));
	if (ret)
		return ret;

	*val = (u16)(reply[2] & 0xffffu);
	return 0;
}

int mz0380_hw_spi_write(struct mz0380_dev *dev, u16 reg, u16 val)
{
	u32 params[2];

	if (!READ_ONCE(mz0380_allow_gv7601_spi))
		return -EPERM;
	if (!dev)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	params[0] = reg;
	params[1] = val;

	return mz0380_send_command(dev, MZ0380_CMD_SPI_WRITE,
				   params, ARRAY_SIZE(params),
				   NULL, MZ0380_HW_EXT_TIMEOUT_MS);
}

int mz0380_hw_i2c_combo(struct mz0380_dev *dev, u8 dev8, bool is_read,
			u8 *buf, size_t len)
{
	u8 tmp[MZ0380_HW_I2C_COMBO_MAX] = { 0 };
	unsigned int i;
	int ret;

	if (!dev || !buf || !len || len > MZ0380_HW_I2C_COMBO_MAX)
		return -EINVAL;
	if (dev->fw_state != MZ0380_FW_STATE_READY)
		return -ENODEV;

	if (is_read) {
		u32 p0 = (u32)dev8 | (1u << 8) | ((u32)len << 16);
		u32 reply[10] = { 0 };

		ret = mz0380_send_command_reply(dev, MZ0380_CMD_I2C_COMBO,
						&p0, 1, NULL,
						MZ0380_HW_EXT_TIMEOUT_MS,
						reply, ARRAY_SIZE(reply));
		if (ret)
			return ret;

		for (i = 0; i < 8; i++)
			put_unaligned_le32(reply[2 + i], &tmp[i * 4]);
		memcpy(buf, tmp, len);
		return 0;
	}

	{
		u32 params[9] = { 0 };

		params[0] = (u32)dev8 | ((u32)len << 16);
		memcpy(tmp, buf, len);
		for (i = 0; i < 8; i++)
			params[1 + i] = get_unaligned_le32(&tmp[i * 4]);

		return mz0380_send_command(dev, MZ0380_CMD_I2C_COMBO,
					   params, ARRAY_SIZE(params),
					   NULL, MZ0380_HW_EXT_TIMEOUT_MS);
	}
}
