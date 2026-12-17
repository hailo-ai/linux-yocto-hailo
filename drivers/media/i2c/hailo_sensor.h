/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Register access and control helpers of the Hailo sensor drivers.
 * v1.12 subset of develop's hailo_sensor.h: only what os02c10.c uses; the
 * fast-toggle types and the control snapshot stay in hailo_shared_sensor_data.h.
 */
#ifndef HAILO_SENSOR_H
#define HAILO_SENSOR_H

#include "hailo_shared_sensor_data.h"
#include "hailo_sensor_cids.h"

#include <linux/delay.h>
#include <linux/i2c.h>
#include <media/v4l2-ctrls.h>
#include <asm/unaligned.h>

/* Byte order of a multi-byte register value on the bus; addresses are big-endian */
enum hailo_sensor_val_order {
	HAILO_SENSOR_VAL_LE,	/* Sony: low byte at the lower address */
	HAILO_SENSOR_VAL_BE,	/* OmniVision: high byte at the lower address */
};

/**
 * hailo_sensor_read_reg() - Read a register over I2C
 * @client: the sensor's I2C client
 * @order: byte order of the value
 * @reg: 16-bit register address
 * @len: value length in bytes, 1 to 4
 * @val: the value read
 *
 * Return: 0, the adapter's error, or -EIO on a short transfer.
 */
static inline int hailo_sensor_read_reg(struct i2c_client *client,
					enum hailo_sensor_val_order order,
					u16 reg, u32 len, u32 *val)
{
	u8 addr_buf[2];
	u8 data_buf[4] = { 0 };
	struct i2c_msg msgs[2] = {
		{
			.addr = client->addr,
			.flags = 0,
			.len = ARRAY_SIZE(addr_buf),
			.buf = addr_buf,
		},
		{
			.addr = client->addr,
			.flags = I2C_M_RD,
			.len = len,
		},
	};
	int ret;

	if (WARN_ON(len > 4 || !len))
		return -EINVAL;

	put_unaligned_be16(reg, addr_buf);
	/* BE: right-align the bytes read so the 32-bit decode is the value */
	msgs[1].buf = order == HAILO_SENSOR_VAL_BE ? &data_buf[4 - len] : data_buf;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret != ARRAY_SIZE(msgs))
		return ret < 0 ? ret : -EIO;

	*val = order == HAILO_SENSOR_VAL_BE ? get_unaligned_be32(data_buf) :
					     get_unaligned_le32(data_buf);

	return 0;
}

/**
 * hailo_sensor_write_reg() - Write a register over I2C
 * @client: the sensor's I2C client
 * @order: byte order of the value
 * @reg: 16-bit register address
 * @len: value length in bytes, 1 to 4
 * @val: the value to write
 *
 * Return: 0, the adapter's error, or -EIO on a short transfer.
 */
static inline int hailo_sensor_write_reg(struct i2c_client *client,
					 enum hailo_sensor_val_order order,
					 u16 reg, u32 len, u32 val)
{
	u8 buf[6];
	int ret;

	if (WARN_ON(len > 4 || !len))
		return -EINVAL;

	put_unaligned_be16(reg, buf);
	if (order == HAILO_SENSOR_VAL_BE)
		put_unaligned_be32(val << (8 * (4 - len)), buf + 2);
	else
		put_unaligned_le32(val, buf + 2);

	ret = i2c_master_send(client, buf, len + 2);
	if (ret != len + 2)
		return ret < 0 ? ret : -EIO;

	return 0;
}

struct hailo_sensor_reg {
	u16 address;
	u8 val;
};

struct hailo_sensor_reg_list {
	u32 num_of_regs;
	const struct hailo_sensor_reg *regs;
};

/* Write a table of 8-bit registers; one byte is laid out the same in both orders */
static inline int hailo_sensor_write_regs(struct i2c_client *client,
					  const struct hailo_sensor_reg *regs,
					  u32 num)
{
	u32 i;
	int ret;

	for (i = 0; i < num; i++) {
		ret = hailo_sensor_write_reg(client, HAILO_SENSOR_VAL_LE,
					     regs[i].address, 1, regs[i].val);
		if (ret) {
			dev_err(&client->dev, "failed to write reg 0x%04x: %d\n",
				regs[i].address, ret);
			return ret;
		}
	}

	return 0;
}

/* Read an ID register and compare; a mismatch is -ENXIO (absent or another part) */
static inline int hailo_sensor_check_id(struct i2c_client *client,
					enum hailo_sensor_val_order order,
					u16 reg, u32 len, u32 expected)
{
	u32 val;
	int ret;

	ret = hailo_sensor_read_reg(client, order, reg, len, &val);
	if (ret) {
		dev_err(&client->dev, "failed to read id reg 0x%04x: %d\n", reg, ret);
		return ret;
	}

	if (val != expected) {
		dev_info(&client->dev, "id reg 0x%04x: expected 0x%x, found 0x%x\n",
			 reg, expected, val);
		return -ENXIO;
	}

	return 0;
}

/*
 * Record the incoming fast-toggle state; APPLY_PRIMING hands off to the sensor.
 * v1.12: the ISP passes the state alone, not develop's struct fast_toggle_data.
 */
static inline int hailo_ft_set_state(struct device *dev, const int *arg,
				     enum fast_toggle_state *state,
				     int (*apply_priming)(void *sensor),
				     void *sensor)
{
	if (*arg < 0 || *arg >= FAST_TOGGLE_STATE_MAX) {
		dev_err(dev, "Invalid fast toggle state %d\n", *arg);
		return -EINVAL;
	}

	*state = *arg;

	if (*arg == FAST_TOGGLE_APPLY_PRIMING && apply_priming)
		return apply_priming(sensor);

	return 0;
}

/*
 * Set the LEF exposure/gain controls for the incoming mode: the exposure and gain it
 * last streamed at (SDR and HDR are cached separately), or the controls' defaults
 * when it has not streamed yet. Both fit the incoming frame, so the handler_setup
 * that follows never replays an HDR exposure into an SDR frame (or the reverse).
 */
static inline int hailo_ft_restore_exposure(struct device *dev,
					    const u32 *exp_cache,
					    const u32 *gain_cache, bool hdr,
					    struct v4l2_ctrl *exp_ctrl,
					    struct v4l2_ctrl *again_ctrl)
{
	int regime = hdr ? 1 : 0;
	bool cached = exp_cache[regime] != 0;
	s32 exp, gain;
	int ret;

	if (!exp_ctrl || !again_ctrl)
		return 0;

	exp = cached ? exp_cache[regime] : exp_ctrl->default_value;
	gain = cached ? gain_cache[regime] : again_ctrl->default_value;

	dev_info(dev, "fast-toggle: restore %s exp=%d gain=%d%s",
		 regime ? "HDR" : "SDR", exp, gain, cached ? "" : " (default)");

	ret = __v4l2_ctrl_s_ctrl(exp_ctrl, exp);
	if (ret) {
		dev_err(dev, "fail to restore exposure (%d)", ret);
		return ret;
	}

	ret = __v4l2_ctrl_s_ctrl(again_ctrl, gain);
	if (ret)
		dev_err(dev, "fail to restore gain (%d)", ret);

	return ret;
}

/*
 * Push every control to hardware, bracketed by the snapshot so values corrupted as a
 * side effect of handler_setup (VBLANK's s_ctrl calling __v4l2_ctrl_modify_range on
 * exposure, for one) are put back.
 */
static inline int hailo_ft_push_controls(struct device *dev,
					 struct v4l2_ctrl_handler *hdl)
{
	struct hailo_ctrl_snapshot snap;
	int ret;

	hailo_ctrl_snapshot_save(hdl, &snap);

	ret = __v4l2_ctrl_handler_setup(hdl);
	if (ret) {
		dev_err(dev, "fail to setup handler (%d)", ret);
		return ret;
	}

	hailo_ctrl_snapshot_restore(&snap);

	return 0;
}

#endif /* HAILO_SENSOR_H */
