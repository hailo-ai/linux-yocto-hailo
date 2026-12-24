/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Register access, power and timing helpers shared by the OmniVision sensor
 * drivers. Per-part constants stay in the drivers and are passed in.
 */
#ifndef HAILO_OMNIVISION_SENSOR_H
#define HAILO_OMNIVISION_SENSOR_H

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gcd.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/time64.h>
#include <linux/types.h>
#include <linux/videodev2.h>

#include "hailo_sensor.h"

/**
 * hailo_ov_exposure_max() - Longest exposure in a frame
 * @vts: frame length in rows (VTS)
 * @margin: rows the exposure must stay below @vts
 *
 * Return: @vts - @margin. Not clamped: wraps when @margin > @vts.
 */
static inline u32 hailo_ov_exposure_max(u32 vts, u32 margin)
{
	return vts - margin;
}

/**
 * hailo_ov_hdr_exposure_max() - Longest long exposure in a staggered HDR frame
 * @vts: frame length in rows (VTS)
 * @margin: rows the two exposures together must stay below @vts
 * @short_max: rows kept for the short exposure
 *
 * Return: @vts - @margin - @short_max. Not clamped.
 */
static inline u32 hailo_ov_hdr_exposure_max(u32 vts, u32 margin, u32 short_max)
{
	return hailo_ov_exposure_max(vts, margin + short_max);
}

/**
 * hailo_ov_shutter_row() - Row the exposure starts on, counted from frame start
 * @vts: frame length in rows (VTS)
 * @exposure: exposure in rows
 *
 * The Sony SHR0 meaning ("shutter_timing_long") EIS reads from every sensor.
 *
 * Return: @vts - @exposure, clamped at 0.
 */
static inline u32 hailo_ov_shutter_row(u32 vts, u32 exposure)
{
	return vts > exposure ? vts - exposure : 0;
}

/**
 * hailo_ov_hblank() - Horizontal blanking in pixels at the reported pixel rate
 * @hts: row length in SCLK cycles (HTS)
 * @sclk_rate: SCLK in Hz
 * @pixel_rate: the rate V4L2_CID_PIXEL_RATE reports
 * @width: active width in pixels
 *
 * A row lasts @hts / @sclk_rate, which (@width + hblank) / @pixel_rate must
 * equal; this holds whatever unit @pixel_rate is counted in.
 *
 * Return: @hts * @pixel_rate / @sclk_rate - @width.
 */
static inline s64 hailo_ov_hblank(u32 hts, u32 sclk_rate, u64 pixel_rate,
				  u32 width)
{
	return (s64)div_u64((u64)hts * pixel_rate, sclk_rate) - width;
}

/* One 8-bit-address register access; the caller holds the bus */
static inline int hailo_ov_xfer(struct i2c_client *client, char rw, u8 reg,
				u8 *val)
{
	union i2c_smbus_data data = { .byte = *val };
	int ret;

	ret = __i2c_smbus_xfer(client->adapter, client->addr, client->flags,
			       rw, reg, I2C_SMBUS_BYTE_DATA, &data);
	*val = data.byte;
	return ret;
}

static inline int hailo_ov_paged_xfer(struct i2c_client *client, u8 page_reg,
				      u8 home, u8 page, char rw, u8 reg,
				      u32 len, u32 *val)
{
	u32 i, out = 0;
	int ret, err;
	u8 b;

	if (len > sizeof(*val))
		return -EINVAL;

	i2c_lock_bus(client->adapter, I2C_LOCK_SEGMENT);
	ret = hailo_ov_xfer(client, I2C_SMBUS_WRITE, page_reg, &page);
	for (i = 0; i < len && !ret; i++) {
		b = rw == I2C_SMBUS_WRITE ? *val >> (8 * (len - 1 - i)) : 0;
		ret = hailo_ov_xfer(client, rw, reg + i, &b);
		out = out << 8 | b;
	}
	err = hailo_ov_xfer(client, I2C_SMBUS_WRITE, page_reg, &home);
	i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);

	if (!ret && rw == I2C_SMBUS_READ)
		*val = out;
	return ret ?: err;
}

static inline int
hailo_ov_paged_write_regs(struct i2c_client *client, u8 page_reg, u8 home,
			  const struct hailo_sensor_reg_list *list)
{
	u32 i;
	int ret = 0, err;
	u8 v;

	i2c_lock_bus(client->adapter, I2C_LOCK_SEGMENT);
	for (i = 0; i < list->num_of_regs && !ret; i++) {
		v = list->regs[i].val;
		ret = hailo_ov_xfer(client, I2C_SMBUS_WRITE,
				    list->regs[i].address, &v);
	}
	err = hailo_ov_xfer(client, I2C_SMBUS_WRITE, page_reg, &home);
	i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);

	if (ret)
		dev_err(&client->dev, "failed to write reg 0x%02x: %d\n",
			list->regs[i - 1].address, ret);
	return ret ?: err;
}

/* XSHUTDOWN low, clock on, release, wait @ready_us; userspace i2c held off */
static inline int hailo_ov_power_on(struct i2c_client *client,
				    struct gpio_desc *reset_gpio,
				    struct clk *inclk, unsigned long ready_us)
{
	int ret;

	i2c_lock_bus(client->adapter, I2C_LOCK_SEGMENT);

	gpiod_set_value_cansleep(reset_gpio, 0);
	usleep_range(2000, 2500);

	ret = clk_prepare_enable(inclk);
	if (ret) {
		dev_err(&client->dev, "failed to enable inclk: %d\n", ret);
		i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);
		return ret;
	}

	gpiod_set_value_cansleep(reset_gpio, 1);
	usleep_range(ready_us, ready_us + 500);

	i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);

	return 0;
}

/* 512 input clock cycles, then XSHUTDOWN and clock off */
static inline void hailo_ov_power_off(struct i2c_client *client,
				      struct gpio_desc *reset_gpio,
				      struct clk *inclk, u32 inclk_rate)
{
	i2c_lock_bus(client->adapter, I2C_LOCK_SEGMENT);
	fsleep(DIV_ROUND_UP(512 * USEC_PER_SEC, inclk_rate));
	gpiod_set_value_cansleep(reset_gpio, 0);
	clk_disable_unprepare(inclk);
	i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);
}

static inline void hailo_ov_interval_from_vts(struct v4l2_fract *fi, u32 vts,
					      u32 mode_vts,
					      const struct v4l2_fract *mode_fi)
{
	u32 num = vts * mode_fi->numerator;
	u32 den = mode_vts * mode_fi->denominator;
	u32 div = gcd(num, den);

	fi->numerator = num / div;
	fi->denominator = den / div;
}

/* @mode_vts stretched to @fi, rounded to nearest and clamped */
static inline u32 hailo_ov_vts_for_interval(u32 mode_vts,
					    const struct v4l2_fract *mode_fi,
					    const struct v4l2_fract *fi,
					    u32 vts_min, u32 vts_max)
{
	u64 vts = div_u64((u64)mode_vts * mode_fi->denominator * fi->numerator +
			  mode_fi->numerator * fi->denominator / 2,
			  (u64)mode_fi->numerator * fi->denominator);

	return clamp_t(u64, vts, vts_min, vts_max);
}

static inline u32 hailo_ov_frame_us(u32 vts, u32 hts, u32 sclk_rate)
{
	return div_u64((u64)vts * hts * USEC_PER_SEC, sclk_rate);
}

#endif /* HAILO_OMNIVISION_SENSOR_H */
