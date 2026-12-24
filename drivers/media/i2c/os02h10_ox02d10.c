// SPDX-License-Identifier: GPL-2.0-only
/*
 * OmniVision OS02H10 and OX02D10 sensor driver; one die, the OX02D10 is the
 * automotive grade
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>
#include "hailo_omnivision_sensor.h"
#include "hailo_sensor.h"

/* 8-bit register addresses in pages selected by 0xfd */
#define OS02H10_REG_PAGE		0xfd
#define OS02H10_PAGE_SYS		0x00
#define OS02H10_PAGE_CIS		0x01
#define OS02H10_PAGE_HOME		OS02H10_PAGE_SYS

/* Page 0 */
#define OS02H10_REG_CHIP_ID		0x02
#define OS02H10_REG_SOFT_RESET		0x20	/* 0 resets, reads back 1 when done */
#define OS02H10_CHIP_ID			0x53024810
#define OS02H10_REG_OTP_CTRL		0x53
#define OS02H10_OTP_CLK_EN		BIT(6)
#define OS02H10_PAGE_OTP		0x05
#define OS02H10_REG_OTP_PACKAGE		0x0d
#define OS02H10_OTP_PACKAGE_CSP		0x11	/* OS02H10 */
#define OS02H10_OTP_PACKAGE_ACSP	0x0d	/* OX02D10 */
#define OS02H10_OTP_LOAD_TIMEOUT_US	50000
#define OS02H10_REG_MIPI_EN		0xb1
#define OS02H10_MIPI_ON			0x02
#define OS02H10_MIPI_OFF		0x00
#define OS02H10_REG_STAGGER		0x9b
#define OS02H10_REG_VC			0xb3

/* Page 1; exposure, gain and blanking apply on the next write of 1 */
#define OS02H10_REG_UPDATE		0x01
#define OS02H10_UPDATE			0x01

/* Exposure in rows, 16 bit */
#define OS02H10_REG_EXPOSURE		0x03
#define OS02H10_EXPOSURE_MIN		1
#define OS02H10_EXPOSURE_MARGIN		4
#define OS02H10_EXPOSURE_DEFAULT	1000

#define OS02H10_HDR_SHORT_EXP_MAX	60
#define OS02H10_REG_EXPOSURE_SHORT	0x4c
#define OS02H10_EXPOSURE_SHORT_MAX	(OS02H10_HDR_SHORT_EXP_MAX - 1)
#define OS02H10_EXPOSURE_SHORT_DEFAULT	32

/* Vertical blank in rows, 16 bit: VTS = OS02H10_VTS_FIXED + vblank */
#define OS02H10_REG_VBLANK		0x05
#define OS02H10_VTS_FIXED		1125
#define OS02H10_VTS_MAX			0xffff

#define OS02H10_REG_TEST_PATTERN	0x0d
#define OS02H10_TEST_PATTERN_ENABLE	BIT(0)
#define OS02H10_RPC_READ_END_EN		BIT(1)	/* reset value, keep set */

/* Analog gain, 4.4 fixed point: 0x10 is 1x, 0xf8 15.5x */
#define OS02H10_REG_AGAIN		0x24
#define OS02H10_AGAIN_MIN		0x10
#define OS02H10_AGAIN_MAX		0xf8
#define OS02H10_AGAIN_DEFAULT		0x10
#define OS02H10_REG_AGAIN_SHORT		0x45

/*
 * Conversion gain, scg_en_short [3] and scg_en_long [2], set = HCG; [1:0] are
 * again bit 8, kept 0. Bits [3:2] don't read back: write the whole register.
 */
#define OS02H10_REG_SCG			0x3e
#define OS02H10_SCG_HCG			0x3c
#define OS02H10_SCG_LCG			0x30
#define OS02H10_SCG_HDR_HCG		0x34

/* Row and frame length the sensor runs at, read only */
#define OS02H10_REG_FRAME_LENGTH	0x4e
#define OS02H10_REG_HTS			0xda

/*
 * Digital gain, 5.6 fixed point: 0xcf[6:4] high bits, 0xcd low byte; 0x40 is
 * 1x. Short frame: 0xcf[2:0], 0xce
 */
#define OS02H10_REG_DGAIN_H		0xcf
#define OS02H10_REG_DGAIN_L		0xcd
#define OS02H10_REG_DGAIN_SHORT_L	0xce
#define OS02H10_DGAIN_MIN		0x40
#define OS02H10_DGAIN_MAX		0x7ff
#define OS02H10_DGAIN_DEFAULT		0x40

/* EXTCLK, the module's crystal */
#define OS02H10_INCLK_RATE		24000000

#define OS02H10_WIDTH			1920
#define OS02H10_HEIGHT			1080

/* Per-lane bit rate, 2 lanes, RAW12 */
#define OS02H10_LINK_FREQ		1008000000
#define OS02H10_LANES			2

/* SCLK, the row clock: a row lasts HTS periods of it */
#define OS02H10_SCLK_RATE		84000000

struct os02h10_mode {
	u32 width;
	u32 height;
	u32 code;
	u32 hts;
	u32 vts;
	bool hdr;
	struct v4l2_fract frame_interval;
	struct hailo_sensor_reg_list reg_list;
	struct hailo_sensor_reg_list mode_reg_list;
};

struct os02h10 {
	struct device *dev;
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct gpio_desc *reset_gpio;
	struct clk *inclk;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *exposure_ctrl;
	struct v4l2_ctrl *again_ctrl;
	struct v4l2_ctrl *exposure_short_ctrl;
	struct v4l2_ctrl *vblank_ctrl;
	struct v4l2_ctrl *hblank_ctrl;
	struct v4l2_ctrl *wdr_ctrl;
	struct v4l2_ctrl *wdr_priming_ctrl;
	const struct os02h10_mode *cur_mode;
	/* The part fitted: "os02h10" or "ox02d10" */
	const char *name;
	/* Serializes controls, format and stream state */
	struct mutex mutex;
	bool streaming;
	enum fast_toggle_state ft_state;
	bool pm_ref_held;
	bool output_on;
	struct work_struct output_work;
};

/* 1920x1080 linear 12-bit, 30 fps, 2 lanes, 24 MHz EXTCLK; 8-bit addresses */
static const struct hailo_sensor_reg os02h10_linear_1920x1080_regs[] = {
	{ 0xfd, 0x00 },	/* page 0 */
	{ 0x53, 0xfe },
	{ 0x54, 0x7f },
	{ 0x61, 0xa8 },	/* mpll_divp_8lsb */
	{ 0x63, 0x05 },	/* mpll_prediv */
	{ 0x64, 0x00 },	/* mpll_divout */
	{ 0x65, 0x00 },	/* mpll_divsys */
	{ 0x66, 0x03 },	/* mpll_divbit */
	{ 0x67, 0x00 },	/* mpll_predivp */
	{ 0x8d, 0x00 },	/* mipi_rst.mipi_pd */
	{ 0x8e, 0x07 },	/* mipi_hsize_4msb */
	{ 0x8f, 0x80 },	/* mipi_hsize_8lsb */
	{ 0x90, 0x04 },	/* mipi_vsize_4msb */
	{ 0x91, 0x38 },	/* mipi_vsize_8lsb */
	{ 0x94, 0x77 },
	{ 0x95, 0x88 },
	{ 0x98, 0xa9 },
	{ 0x97, 0x2c },	/* data id for long frame raw12 */
	{ 0x99, 0x2c },	/* data id for emb, raw12 */
	{ 0x9a, 0x2c },	/* data id for short frame raw12 */
	{ 0xa1, 0x05 },
	{ 0xb6, 0x40 },	/* 2 lanes */
	{ 0x23, 0x00 },	/* pll_predivp */
	{ 0x24, 0x05 },	/* pll_prediv */
	{ 0x26, 0x4d },	/* pll_divp */
	{ 0x29, 0x00 },	/* pll_divdac */
	{ 0x2a, 0x03 },	/* pll_divpump */
	{ 0x31, 0x90 },	/* clk_mode */
	{ 0x32, 0x04 },	/* clk_mode2 */
	{ 0x33, 0x00 },	/* ao_mode_en */
	{ 0x38, 0x00 },	/* lvds_en */
	{ 0x55, 0x00 },	/* pclk_in_sel */
	{ 0xf5, 0x01 },	/* osc_cal_en */
	{ 0xfd, 0x01 },	/* page 1 */
	{ 0x03, 0x00 },	/* exp1 msb */
	{ 0x04, 0x04 },	/* exp1 lsb */
	{ 0x05, 0x04 },	/* 00 */
	{ 0x06, 0x65 },	/* 00 */
	{ 0x09, 0x00 },
	{ 0x0a, 0xd0 },
	{ 0x24, 0x10 },	/* again 1x */
	{ 0x3e, 0x30 },	/* scg_en=0 (LCG),col_gain */
	{ 0x3f, 0x01 },	/* mirror */
	{ 0x01, 0x01 },
	{ 0x11, 0x40 },	/* [6]db_shutter */
	{ 0x14, 0x65 },
	{ 0x15, 0x00 },
	{ 0x16, 0x95 },
	{ 0x18, 0xf3 },
	{ 0x19, 0x47 },
	{ 0x1a, 0x03 },
	{ 0x1b, 0x50 },
	{ 0x1c, 0xf0 },	/* icomp1/icomp2 */
	{ 0x1d, 0x3d },
	{ 0x1e, 0x00 },	/* col_comp1_cap_sel */
	{ 0x1f, 0x27 },	/* ipix */
	{ 0x21, 0x74 },	/* ramp bias sel */
	{ 0x22, 0x90 },	/* vrhv */
	{ 0x25, 0x00 },
	{ 0x26, 0x77 },	/* vrnv1/vrnv2 */
	{ 0x27, 0xf9 },	/* vcap */
	{ 0x2a, 0x4e },	/* ramp_cur_code(adc_range) */
	{ 0x2e, 0x28 },
	{ 0x34, 0xf6 },	/* vbl up/dn */
	{ 0x35, 0x22 },
	{ 0x36, 0xa2 },
	{ 0x50, 0x00 },
	{ 0x51, 0x08 },
	{ 0x52, 0x07 },
	{ 0x53, 0x00 },
	{ 0x55, 0x35 },
	{ 0x56, 0x01 },
	{ 0x57, 0x0a },
	{ 0x59, 0x01 },
	{ 0x5b, 0x13 },
	{ 0x5d, 0x08 },
	{ 0x5e, 0x00 },
	{ 0x5f, 0x1d },
	{ 0x60, 0x1e },
	{ 0x68, 0x05 },
	{ 0x69, 0x04 },
	{ 0x6a, 0x00 },
	{ 0x70, 0x64 },
	{ 0x71, 0x15 },
	{ 0x72, 0x42 },
	{ 0x7b, 0x40 },
	{ 0x80, 0x08 },
	{ 0x86, 0x2d },
	{ 0x8a, 0xf9 },
	{ 0x95, 0x25 },
	{ 0x97, 0x10 },
	{ 0x99, 0x30 },
	{ 0x9f, 0x10 },
	{ 0xa8, 0x10 },
	{ 0xad, 0x00 },
	{ 0xb0, 0x63 },	/* sc1_1 */
	{ 0xb1, 0x63 },	/* sc1_2 */
	{ 0xb2, 0x63 },	/* sc1_3 */
	{ 0xb3, 0x63 },	/* sc1_4 */
	{ 0xb4, 0x61 },	/* sc2_1 */
	{ 0xb5, 0x61 },	/* sc2_2 */
	{ 0xb6, 0x61 },	/* sc2_3 */
	{ 0xb7, 0x61 },	/* sc2_4 */
	{ 0xb8, 0x77 },	/* vbl_1/2_scg0 */
	{ 0xb9, 0x66 },	/* vbl_3/4_scg0 */
	{ 0xba, 0x07 },	/* vofs_1 */
	{ 0xbb, 0x07 },	/* vofs_2 */
	{ 0xbc, 0x07 },	/* vofs_3 */
	{ 0xbd, 0x07 },	/* vofs_4 */
	{ 0x29, 0x0a },	/* ramp_psrr_sw_gain */
	{ 0x2b, 0x03 },	/* ramp_psrr_bias_sel */
	{ 0x30, 0x04 },	/* ramp_psnc_cap2_ctrl */
	{ 0x92, 0x05 },
	{ 0xc4, 0x00 },
	{ 0xc5, 0x00 },
	{ 0xc6, 0x13 },
	{ 0xc7, 0x6d },
	{ 0xc9, 0x00 },
	{ 0xd0, 0x77 },	/* vbl_1/2_scg1 */
	{ 0xd1, 0x66 },	/* vbl_3/4_scg1 */
	{ 0xd5, 0x12 },	/* col_en1_num_8lsb */
	{ 0xd7, 0x40 },	/* col_en2_num_8lsb */
	{ 0xdc, 0x01 },	/* ulp pwd en */
	{ 0xdd, 0x01 },	/* ulp start */
	{ 0xde, 0x04 },	/* ulp end */
	{ 0xfd, 0x02 },	/* page 2 */
	{ 0x68, 0x02 },	/* [1]high/low 8 bit */
	{ 0x6d, 0x5d },	/* blc en */
	{ 0x6e, 0xdc },	/* auto trigger */
	{ 0x78, 0x70 },	/* blc k */
	{ 0x79, 0x70 },
	{ 0x7a, 0x70 },
	{ 0x7b, 0x70 },
	{ 0x80, 0x60 },
	{ 0x81, 0x60 },
	{ 0x82, 0x12 },
	{ 0x83, 0x60 },
	{ 0x84, 0x60 },
	{ 0x9f, 0x12 },
	{ 0xa1, 0x04 },	/* dig vstart */
	{ 0xa2, 0x04 },	/* dig vsize */
	{ 0xa3, 0x38 },
	{ 0xa5, 0x04 },	/* dig hstart */
	{ 0xa6, 0x07 },	/* dig hsize */
	{ 0xa7, 0x80 },
	{ 0x72, 0x40 },	/* offset */
	{ 0x73, 0x40 },
	{ 0x74, 0x40 },
	{ 0x75, 0x40 },
	{ 0xfd, 0x06 },	/* page 6 */
	{ 0x00, 0x04 },	/* temperature sensor trims */
	{ 0x01, 0x7c },
	{ 0x02, 0xbf },
	{ 0x03, 0x86 },
	{ 0x04, 0xbd },
	{ 0x05, 0x02 },
	{ 0xfd, 0x02 },	/* page 2 */
	{ 0x52, 0xff },
	{ 0xfd, 0x01 },	/* page 1 */
};

static const struct hailo_sensor_reg os02h10_linear_regs[] = {
	{ 0xfd, 0x00 },
	{ 0x9b, 0x00 },
	{ 0xb3, 0x00 },
	{ 0xfd, 0x01 },
	{ 0x31, 0x00 },
	/* Reset values of the registers only HDR writes (short frame) */
	{ 0xd8, 0x01 },
	{ 0xd9, 0x50 },
	{ 0x4c, 0x00 },
	{ 0x4d, 0x2e },
	{ 0x45, 0x20 },
	{ 0xce, 0x40 },
	{ 0x01, 0x01 },
};

static const struct hailo_sensor_reg os02h10_hdr_regs[] = {
	{ 0xfd, 0x00 },
	{ 0x9b, 0x00 },
	{ 0xb3, 0x04 },
	{ 0xfd, 0x01 },
	{ 0xd8, 0x00 },
	{ 0xd9, OS02H10_HDR_SHORT_EXP_MAX },
	{ 0x31, 0x60 },
	{ 0x01, 0x01 },
};

static const struct os02h10_mode supported_modes[] = {
	{
		.width = OS02H10_WIDTH,
		.height = OS02H10_HEIGHT,
		.code = MEDIA_BUS_FMT_SBGGR12_1X12,
		.hts = 1244,
		.vts = 2250,
		.frame_interval = {
			.numerator = 1,
			.denominator = 30,
		},
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(os02h10_linear_1920x1080_regs),
			.regs = os02h10_linear_1920x1080_regs,
		},
		.mode_reg_list = {
			.num_of_regs = ARRAY_SIZE(os02h10_linear_regs),
			.regs = os02h10_linear_regs,
		},
	},
	{
		.width = OS02H10_WIDTH,
		.height = OS02H10_HEIGHT,
		.code = MEDIA_BUS_FMT_SBGGR12_2X12,
		.hts = 2 * 1244,
		.vts = OS02H10_VTS_FIXED,
		.hdr = true,
		.frame_interval = {
			.numerator = 1,
			.denominator = 30,
		},
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(os02h10_linear_1920x1080_regs),
			.regs = os02h10_linear_1920x1080_regs,
		},
		.mode_reg_list = {
			.num_of_regs = ARRAY_SIZE(os02h10_hdr_regs),
			.regs = os02h10_hdr_regs,
		},
	},
};

static const s64 os02h10_link_freqs[] = {
	OS02H10_LINK_FREQ,
};

static const char * const os02h10_test_pattern_menu[] = {
	"Disabled",
	"Color Bars",
};

static inline struct os02h10 *to_os02h10(struct v4l2_subdev *sd)
{
	return container_of(sd, struct os02h10, sd);
}

static int os02h10_write_reg(struct os02h10 *sensor, u8 page, u8 reg, u32 len,
			     u32 val)
{
	return hailo_ov_paged_xfer(sensor->client, OS02H10_REG_PAGE,
				   OS02H10_PAGE_HOME, page, I2C_SMBUS_WRITE,
				   reg, len, &val);
}

static int os02h10_read_reg(struct os02h10 *sensor, u8 page, u8 reg, u32 len,
			    u32 *val)
{
	return hailo_ov_paged_xfer(sensor->client, OS02H10_REG_PAGE,
				   OS02H10_PAGE_HOME, page, I2C_SMBUS_READ,
				   reg, len, val);
}

static int os02h10_write_regs(struct os02h10 *sensor,
			      const struct hailo_sensor_reg_list *list)
{
	return hailo_ov_paged_write_regs(sensor->client, OS02H10_REG_PAGE,
					 OS02H10_PAGE_HOME, list);
}

/* Longest long exposure; in HDR the short one shares the frame with it */
static u32 os02h10_exposure_max(const struct os02h10_mode *mode, u32 vts)
{
	if (mode->hdr)
		return hailo_ov_hdr_exposure_max(vts, OS02H10_EXPOSURE_MARGIN,
						 OS02H10_EXPOSURE_SHORT_MAX);

	return hailo_ov_exposure_max(vts, OS02H10_EXPOSURE_MARGIN);
}

static int os02h10_set_exposure_range(struct os02h10 *sensor, u32 vts)
{
	s64 exposure_max = os02h10_exposure_max(sensor->cur_mode, vts);

	return __v4l2_ctrl_modify_range(sensor->exposure_ctrl,
					sensor->exposure_ctrl->minimum,
					exposure_max,
					sensor->exposure_ctrl->step,
					min_t(s64, OS02H10_EXPOSURE_DEFAULT,
					      exposure_max));
}

static s64 os02h10_hblank(const struct os02h10_mode *mode)
{
	return hailo_ov_hblank(mode->hts, OS02H10_SCLK_RATE, OS02H10_LINK_FREQ,
			       mode->width);
}

/* Control ranges of cur_mode, frame length @vblank */
static int os02h10_set_mode_ctrls(struct os02h10 *sensor, u32 vblank)
{
	const struct os02h10_mode *mode = sensor->cur_mode;
	s64 hblank = os02h10_hblank(mode);
	int ret;

	ret = __v4l2_ctrl_s_ctrl(sensor->vblank_ctrl, vblank);
	if (!ret)
		ret = os02h10_set_exposure_range(sensor, mode->height + vblank);
	if (!ret)
		ret = __v4l2_ctrl_modify_range(sensor->hblank_ctrl, hblank,
					       hblank, 1, hblank);

	return ret;
}

/* Select the linear or the staggered mode; the control ranges follow it */
static int os02h10_set_hdr(struct os02h10 *sensor, bool hdr)
{
	const struct os02h10_mode *prev_mode = sensor->cur_mode;
	const struct os02h10_mode *mode = &supported_modes[hdr];
	u32 prev_vblank = sensor->vblank_ctrl->cur.val;
	int ret;

	if (mode == prev_mode)
		return 0;

	if (sensor->streaming)
		return -EBUSY;

	/*
	 * Exposure and gain restart from the defaults the ISS also starts from:
	 * carrying the other mode's values gives dark frames until it resyncs.
	 */
	sensor->cur_mode = mode;
	ret = os02h10_set_mode_ctrls(sensor, mode->vts - mode->height);
	if (!ret)
		ret = __v4l2_ctrl_s_ctrl(sensor->exposure_ctrl,
					 sensor->exposure_ctrl->default_value);
	if (!ret)
		ret = __v4l2_ctrl_s_ctrl(sensor->again_ctrl,
					 sensor->again_ctrl->default_value);
	if (!ret)
		return 0;

	/* Undo what was applied if failed */
	sensor->cur_mode = prev_mode;
	if (os02h10_set_mode_ctrls(sensor, prev_vblank))
		dev_err(sensor->dev, "failed to restore the controls\n");

	return ret;
}

/* Sleep for one frame of @vts rows */
static void os02h10_wait_frame(struct os02h10 *sensor, u32 vts)
{
	u32 frame_us = hailo_ov_frame_us(vts, sensor->cur_mode->hts,
					 OS02H10_SCLK_RATE);

	msleep(DIV_ROUND_UP(frame_us, 1000) + 1);
}

/*
 * HDR: the short frame read out across a frame length change comes with
 * fewer lines, and the receiver stays shifted by them. Keep that frame off
 * the link: output off for a frame, the change, output on a frame later.
 */
static int os02h10_set_vts_hdr(struct os02h10 *sensor, u32 vts, u32 prev_vts)
{
	int ret, err;

	ret = os02h10_write_reg(sensor, OS02H10_PAGE_SYS, OS02H10_REG_MIPI_EN, 1,
				OS02H10_MIPI_OFF);
	if (ret)
		return ret;

	os02h10_wait_frame(sensor, prev_vts);
	ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS, OS02H10_REG_VBLANK, 2,
				vts - OS02H10_VTS_FIXED);
	if (!ret)
		ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
					OS02H10_REG_UPDATE, 1, OS02H10_UPDATE);
	if (!ret)
		os02h10_wait_frame(sensor, vts);

	/* Not on yet during a start: left to os02h10_output_work() */
	if (!sensor->output_on)
		return ret;

	err = os02h10_write_reg(sensor, OS02H10_PAGE_SYS, OS02H10_REG_MIPI_EN, 1,
				OS02H10_MIPI_ON);

	return ret ?: err;
}

static int os02h10_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct os02h10 *sensor =
		container_of(ctrl->handler, struct os02h10, ctrl_handler);
	bool hdr;
	u32 vts;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		ret = os02h10_set_exposure_range(sensor,
						 sensor->cur_mode->height +
						 ctrl->val);
		if (ret)
			return ret;
	}

	if (ctrl->id == V4L2_CID_WIDE_DYNAMIC_RANGE) {
		/* A fast toggle takes the mode from wdr_priming; keep this in step */
		if (sensor->ft_state != FAST_TOGGLE_NONE) {
			ctrl->val = sensor->cur_mode->hdr;
			return 0;
		}

		ret = os02h10_set_hdr(sensor, ctrl->val);
		if (ret)
			return ret;
	}

	hdr = sensor->cur_mode->hdr;

	/* Registers are written at stream start while powered down */
	if (!pm_runtime_get_if_in_use(sensor->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
					OS02H10_REG_EXPOSURE, 2, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
					OS02H10_REG_AGAIN, 1, ctrl->val);
		break;
	case HAILO_CID_HCG:
		ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
					OS02H10_REG_SCG, 1,
					!ctrl->val ? OS02H10_SCG_LCG :
					hdr ? OS02H10_SCG_HDR_HCG :
					      OS02H10_SCG_HCG);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		/* HDR: the same gain on both frames */
		ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
					OS02H10_REG_DGAIN_H, 1,
					(ctrl->val >> 8) << 4 |
					(hdr ? ctrl->val >> 8 : 0));
		if (!ret)
			ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
						OS02H10_REG_DGAIN_L, 1,
						ctrl->val & 0xff);
		if (!ret && hdr)
			ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
						OS02H10_REG_DGAIN_SHORT_L, 1,
						ctrl->val & 0xff);
		break;
	case HAILO_CID_EXPOSURE_SHORT:
		if (hdr)
			ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
						OS02H10_REG_EXPOSURE_SHORT, 2,
						ctrl->val);
		break;
	case HAILO_CID_ANALOGUE_GAIN_SHORT:
		if (hdr)
			ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
						OS02H10_REG_AGAIN_SHORT, 1,
						ctrl->val);
		break;
	case V4L2_CID_VBLANK:
		vts = sensor->cur_mode->height + ctrl->val;
		if (hdr && sensor->streaming && ctrl->val != ctrl->cur.val)
			ret = os02h10_set_vts_hdr(sensor, vts,
						  sensor->cur_mode->height +
						  ctrl->cur.val);
		else
			ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
						OS02H10_REG_VBLANK, 2,
						vts - OS02H10_VTS_FIXED);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
					OS02H10_REG_TEST_PATTERN, 1,
					OS02H10_RPC_READ_END_EN |
					(ctrl->val ? OS02H10_TEST_PATTERN_ENABLE : 0));
		break;
	case V4L2_CID_WIDE_DYNAMIC_RANGE:
	case HAILO_CID_CUSTOM_RHS1:
	case HAILO_CID_WDR_PRIMING:
	case HAILO_CID_CUSTOM_RHS1_PRIMING:
		break;
	default:
		dev_err(sensor->dev, "invalid control %d\n", ctrl->id);
		ret = -EINVAL;
		break;
	}

	if (!ret)
		ret = os02h10_write_reg(sensor, OS02H10_PAGE_CIS,
					OS02H10_REG_UPDATE, 1, OS02H10_UPDATE);

	pm_runtime_put(sensor->dev);

	return ret;
}

/* Read @reg while the sensor is powered; otherwise keep the cached *@val */
static int os02h10_read_live(struct os02h10 *sensor, u8 reg, u32 *val)
{
	int ret = 0;

	if (pm_runtime_get_if_in_use(sensor->dev)) {
		ret = os02h10_read_reg(sensor, OS02H10_PAGE_CIS, reg, 2, val);
		pm_runtime_put(sensor->dev);
	}

	return ret;
}

static int os02h10_get_ctrl(struct v4l2_ctrl *ctrl)
{
	struct os02h10 *sensor =
		container_of(ctrl->handler, struct os02h10, ctrl_handler);
	const struct os02h10_mode *mode = sensor->cur_mode;
	u32 vts = mode->height + sensor->vblank_ctrl->val;
	u32 hts = mode->hts;
	u32 exposure = sensor->exposure_ctrl->val;
	u32 exposure_short = sensor->exposure_short_ctrl->val;
	int ret = 0;

	switch (ctrl->id) {
	case HAILO_CID_VMAX:
		ret = os02h10_read_live(sensor, OS02H10_REG_FRAME_LENGTH, &vts);
		ctrl->val = vts;
		break;
	case HAILO_CID_RHS1:
		/* The short frame trails the long one by short_exp_max */
		ctrl->val = mode->hdr ? OS02H10_HDR_SHORT_EXP_MAX : 0;
		break;
	case HAILO_CID_SHR1:
		/* Readout minus the short exposure, in the Sony meaning */
		if (mode->hdr)
			ret = os02h10_read_live(sensor,
						OS02H10_REG_EXPOSURE_SHORT,
						&exposure_short);
		ctrl->val = mode->hdr ?
			    OS02H10_HDR_SHORT_EXP_MAX - exposure_short : 0;
		break;
	case HAILO_CID_HMAX:
		ret = os02h10_read_live(sensor, OS02H10_REG_HTS, &hts);
		/* Read back as the linear row; a staggered row is two of them */
		ctrl->val = mode->hdr && hts != mode->hts ? 2 * hts : hts;
		break;
	case HAILO_CID_SHR0:
		ret = os02h10_read_live(sensor, OS02H10_REG_FRAME_LENGTH, &vts);
		if (!ret)
			ret = os02h10_read_live(sensor, OS02H10_REG_EXPOSURE,
						&exposure);
		ctrl->val = hailo_ov_shutter_row(vts, exposure);
		break;
	default:
		return -EINVAL;
	}

	return ret;
}

static const struct v4l2_ctrl_ops os02h10_ctrl_ops = {
	.g_volatile_ctrl = os02h10_get_ctrl,
	.s_ctrl = os02h10_set_ctrl,
};

static int os02h10_start_streaming(struct os02h10 *sensor)
{
	int ret;

	ret = os02h10_write_regs(sensor, &sensor->cur_mode->reg_list);
	if (ret)
		return ret;

	ret = os02h10_write_regs(sensor, &sensor->cur_mode->mode_reg_list);
	if (ret)
		return ret;

	return hailo_ft_push_controls(sensor->dev, &sensor->ctrl_handler);
}

/*
 * The sensor always runs, and an HDR stream stays misaligned if the receiver
 * starts between the long and the short exposure's frame start. So the output
 * goes on after the receiver, which holds its lock from before s_stream(1)
 * until it has started.
 */
static void os02h10_output_work(struct work_struct *work)
{
	struct os02h10 *sensor = container_of(work, struct os02h10, output_work);
	struct mutex *receiver_lock = sensor->sd.notifier->sd->ctrl_handler->lock;
	int ret;

	mutex_lock(receiver_lock);
	mutex_lock(&sensor->mutex);
	if (sensor->streaming) {
		sensor->output_on = true;
		ret = os02h10_write_reg(sensor, OS02H10_PAGE_SYS,
					OS02H10_REG_MIPI_EN, 1, OS02H10_MIPI_ON);
		if (ret)
			dev_err(sensor->dev, "failed to turn the output on: %d\n",
				ret);
	}
	mutex_unlock(&sensor->mutex);
	mutex_unlock(receiver_lock);
}

static int os02h10_stop_streaming(struct os02h10 *sensor)
{
	int ret;

	sensor->output_on = false;
	ret = os02h10_write_reg(sensor, OS02H10_PAGE_SYS, OS02H10_REG_MIPI_EN, 1,
				OS02H10_MIPI_OFF);

	/* Let the frame on the MIPI link end before the sensor is powered off */
	os02h10_wait_frame(sensor, sensor->cur_mode->height +
			   sensor->vblank_ctrl->val);

	return ret;
}

static void os02h10_pm_put(struct os02h10 *sensor)
{
	if (!sensor->pm_ref_held)
		return;

	pm_runtime_put(sensor->dev);
	sensor->pm_ref_held = false;
}

static int os02h10_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct os02h10 *sensor = to_os02h10(sd);
	int ret = 0;

	mutex_lock(&sensor->mutex);
	if (sensor->streaming == enable)
		goto unlock;

	if (enable) {
		if (!sensor->pm_ref_held) {
			ret = pm_runtime_resume_and_get(sensor->dev);
			if (ret < 0)
				goto unlock;
			sensor->pm_ref_held = true;
		}

		ret = os02h10_start_streaming(sensor);
		if (ret) {
			dev_err(sensor->dev, "failed to start streaming: %d\n", ret);
			os02h10_pm_put(sensor);
			goto unlock;
		}
		schedule_work(&sensor->output_work);
		dev_info(sensor->dev, "%s: stream started (%s %ufps)\n", sensor->name,
			 sensor->cur_mode->hdr ? "HDR #0, 2DOL" : "SDR #0",
			 sensor->cur_mode->frame_interval.denominator /
			 sensor->cur_mode->frame_interval.numerator);
	} else {
		ret = os02h10_stop_streaming(sensor);
		if (ret)
			dev_err(sensor->dev, "failed to stop streaming: %d\n", ret);
		else
			dev_info(sensor->dev, "%s: stream stopped\n", sensor->name);
		/* A fast toggle keeps the power for its restart */
		if (ret || sensor->ft_state == FAST_TOGGLE_NONE)
			os02h10_pm_put(sensor);
	}

	sensor->streaming = enable;
unlock:
	mutex_unlock(&sensor->mutex);

	return ret;
}

static void os02h10_get_interval(struct os02h10 *sensor, struct v4l2_fract *fi)
{
	const struct os02h10_mode *mode = sensor->cur_mode;

	hailo_ov_interval_from_vts(fi, mode->height + sensor->vblank_ctrl->val,
				   mode->vts, &mode->frame_interval);
}

static int os02h10_g_frame_interval(struct v4l2_subdev *sd,
				    struct v4l2_subdev_frame_interval *fi)
{
	struct os02h10 *sensor = to_os02h10(sd);

	mutex_lock(&sensor->mutex);
	os02h10_get_interval(sensor, &fi->interval);
	mutex_unlock(&sensor->mutex);

	return 0;
}

/* Stretch the frame length (VTS) of the mode to the requested interval */
static int os02h10_s_frame_interval(struct v4l2_subdev *sd,
				    struct v4l2_subdev_frame_interval *fi)
{
	struct os02h10 *sensor = to_os02h10(sd);
	const struct os02h10_mode *mode;
	u32 vts;
	int ret;

	if (!fi->interval.numerator || !fi->interval.denominator)
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	mode = sensor->cur_mode;
	vts = hailo_ov_vts_for_interval(mode->vts, &mode->frame_interval,
					&fi->interval, OS02H10_VTS_FIXED,
					OS02H10_VTS_MAX);

	/* While streaming, only the current frame length is accepted */
	if (sensor->streaming)
		ret = vts == mode->height + sensor->vblank_ctrl->val ? 0 : -EBUSY;
	else
		ret = __v4l2_ctrl_s_ctrl(sensor->vblank_ctrl,
					 vts - mode->height);
	os02h10_get_interval(sensor, &fi->interval);
	mutex_unlock(&sensor->mutex);

	return ret;
}

static const struct v4l2_subdev_video_ops os02h10_video_ops = {
	.s_stream = os02h10_set_stream,
	.g_frame_interval = os02h10_g_frame_interval,
	.s_frame_interval = os02h10_s_frame_interval,
};

static void os02h10_fill_fmt(struct os02h10 *sensor,
			     struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = sensor->cur_mode->width;
	fmt->height = sensor->cur_mode->height;
	fmt->code = sensor->cur_mode->code;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int os02h10_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	struct os02h10 *sensor = to_os02h10(sd);

	if (code->index > 0)
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	code->code = sensor->cur_mode->code;
	mutex_unlock(&sensor->mutex);

	return 0;
}

static int os02h10_enum_frame_size(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	if (fse->index > 0)
		return -EINVAL;

	if (fse->code != supported_modes[0].code &&
	    fse->code != supported_modes[1].code)
		return -EINVAL;

	fse->min_width = supported_modes[0].width;
	fse->max_width = fse->min_width;
	fse->min_height = supported_modes[0].height;
	fse->max_height = fse->min_height;

	return 0;
}

static int os02h10_get_fmt(struct v4l2_subdev *sd,
			   struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *fmt)
{
	struct os02h10 *sensor = to_os02h10(sd);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		if (!state)
			return -EINVAL;
		fmt->format = *v4l2_subdev_get_try_format(sd, state, fmt->pad);
		return 0;
	}

	mutex_lock(&sensor->mutex);
	os02h10_fill_fmt(sensor, &fmt->format);
	mutex_unlock(&sensor->mutex);

	return 0;
}

static int os02h10_set_fmt(struct v4l2_subdev *sd,
			   struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *fmt)
{
	struct os02h10 *sensor = to_os02h10(sd);

	mutex_lock(&sensor->mutex);
	os02h10_fill_fmt(sensor, &fmt->format);
	mutex_unlock(&sensor->mutex);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		if (!state)
			return -EINVAL;
		*v4l2_subdev_get_try_format(sd, state, fmt->pad) = fmt->format;
	}

	return 0;
}

static int os02h10_init_cfg(struct v4l2_subdev *sd,
			    struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
	};

	return os02h10_set_fmt(sd, state, &fmt);
}

static const struct v4l2_subdev_pad_ops os02h10_pad_ops = {
	.init_cfg = os02h10_init_cfg,
	.enum_mbus_code = os02h10_enum_mbus_code,
	.enum_frame_size = os02h10_enum_frame_size,
	.get_fmt = os02h10_get_fmt,
	.set_fmt = os02h10_set_fmt,
};

/* Fast toggle, sensor stopped: select the mode wdr_priming asks for */
static int os02h10_ft_apply_priming(void *data)
{
	struct os02h10 *sensor = data;
	bool hdr = sensor->wdr_priming_ctrl->cur.val;
	int ret;

	ret = os02h10_set_hdr(sensor, hdr);
	if (ret) {
		dev_err(sensor->dev, "fast toggle: failed to select %s: %d\n",
			hdr ? "HDR" : "SDR", ret);
		return ret;
	}

	/* wide_dynamic_range follows, so a later full start keeps the mode */
	return __v4l2_ctrl_s_ctrl(sensor->wdr_ctrl, hdr);
}

static long os02h10_ioctl(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	struct os02h10 *sensor = to_os02h10(sd);
	int ret;

	switch (cmd) {
	case HAILO15_INTERNAL_SENSOR_FAST_TOGGLE_SET_STATUS:
		if (!arg)
			return -EINVAL;
		mutex_lock(&sensor->mutex);
		ret = hailo_ft_set_state(sensor->dev, arg, &sensor->ft_state,
					 os02h10_ft_apply_priming, sensor);
		/* A toggle that ended with the sensor stopped powers it off */
		if (sensor->ft_state == FAST_TOGGLE_NONE && !sensor->streaming)
			os02h10_pm_put(sensor);
		mutex_unlock(&sensor->mutex);
		return ret;
	default:
		return -ENOTTY;
	}
}

static const struct v4l2_subdev_core_ops os02h10_core_ops = {
	.ioctl = os02h10_ioctl,
};

static const struct v4l2_subdev_ops os02h10_subdev_ops = {
	.core = &os02h10_core_ops,
	.video = &os02h10_video_ops,
	.pad = &os02h10_pad_ops,
};

/*
 * XSHUTDOWN is not implemented on the current modules, so the sensor keeps its
 * registers across power-off: soft reset it once at probe. Not on every power
 * on: the reset floats the MIPI lanes while the receiver lanes are enabled,
 * which the receiver reports as a truncated header.
 */
static void os02h10_soft_reset(struct os02h10 *sensor)
{
	struct i2c_adapter *adap = sensor->client->adapter;
	u8 page = OS02H10_PAGE_SYS, rst = 0;
	int ret;

	i2c_lock_bus(adap, I2C_LOCK_SEGMENT);
	ret = hailo_ov_xfer(sensor->client, I2C_SMBUS_WRITE, OS02H10_REG_PAGE,
			    &page);
	if (!ret)
		ret = hailo_ov_xfer(sensor->client, I2C_SMBUS_WRITE,
				    OS02H10_REG_SOFT_RESET, &rst);
	if (ret)
		dev_dbg(sensor->dev, "soft reset not acknowledged: %d\n", ret);
	usleep_range(18000, 18500);
	i2c_unlock_bus(adap, I2C_LOCK_SEGMENT);
}

static int os02h10_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct os02h10 *sensor = to_os02h10(sd);

	/* 5 ms to system ready; also covers 65535 EXTCLK cycles at 24 MHz */
	return hailo_ov_power_on(sensor->client, sensor->reset_gpio,
				 sensor->inclk, 5000);
}

static int os02h10_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct os02h10 *sensor = to_os02h10(sd);

	hailo_ov_power_off(sensor->client, sensor->reset_gpio, sensor->inclk,
			   OS02H10_INCLK_RATE);

	return 0;
}

static int os02h10_detect(struct os02h10 *sensor)
{
	u32 id;
	int ret;

	ret = os02h10_read_reg(sensor, OS02H10_PAGE_SYS, OS02H10_REG_CHIP_ID, 4,
			       &id);
	if (ret) {
		dev_err(sensor->dev, "failed to read chip id: %d\n", ret);
		return ret;
	}

	if (id != OS02H10_CHIP_ID) {
		dev_info(sensor->dev, "chip id: expected 0x%x, found 0x%x\n",
			 OS02H10_CHIP_ID, id);
		return -ENXIO;
	}

	return 0;
}

/*
 * The OTP window (page 5) reads only in the reset state with the OTP clock on,
 * so this runs at probe, before the first init table. Returns the package
 * byte or a negative error.
 */
static int os02h10_read_otp_package(struct os02h10 *sensor)
{
	u32 ctrl, package = 0;
	int ret, err;

	ret = os02h10_read_reg(sensor, OS02H10_PAGE_SYS, OS02H10_REG_OTP_CTRL,
			       1, &ctrl);
	if (ret)
		return ret;

	ret = os02h10_write_reg(sensor, OS02H10_PAGE_SYS, OS02H10_REG_OTP_CTRL,
				1, ctrl | OS02H10_OTP_CLK_EN);
	if (ret)
		return ret;

	/* The window fills in one go, about 40 ms after the soft reset */
	ret = read_poll_timeout(os02h10_read_reg, err, err || package, 1000,
				OS02H10_OTP_LOAD_TIMEOUT_US, false, sensor,
				OS02H10_PAGE_OTP, OS02H10_REG_OTP_PACKAGE, 1,
				&package);
	ret = ret ?: err;

	/* OTP clock off again, as the reset state had it */
	err = os02h10_write_reg(sensor, OS02H10_PAGE_SYS, OS02H10_REG_OTP_CTRL,
				1, ctrl);

	return ret ?: err ?: package;
}

/*
 * Which of the two parts is fitted: both report the same chip ID. They are one
 * die in two packages (OS02H10 CSP, OX02D10 aCSP), which OmniVision records in
 * OTP byte 0x0d. Any other outcome fails the probe rather than guess the part,
 * since the name selects the tuning in userspace.
 */
static const char *os02h10_detect_sensor(struct os02h10 *sensor)
{
	int package = os02h10_read_otp_package(sensor);

	if (package == OS02H10_OTP_PACKAGE_CSP)
		return "os02h10";
	if (package == OS02H10_OTP_PACKAGE_ACSP)
		return "ox02d10";

	if (package < 0) {
		dev_err(sensor->dev, "OTP package read failed: %d\n", package);
		return ERR_PTR(package);
	}
	dev_err(sensor->dev, "unknown OTP package 0x%02x\n", package);
	return ERR_PTR(-ENODEV);
}

static int os02h10_parse_hw_config(struct os02h10 *sensor)
{
	struct fwnode_handle *fwnode = dev_fwnode(sensor->dev);
	struct v4l2_fwnode_endpoint ep_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct fwnode_handle *ep;
	unsigned int i;
	int ret;

	if (!fwnode)
		return -ENXIO;

	sensor->reset_gpio = devm_gpiod_get(sensor->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(sensor->reset_gpio))
		return dev_err_probe(sensor->dev, PTR_ERR(sensor->reset_gpio),
				     "failed to get reset gpio\n");

	sensor->inclk = devm_clk_get(sensor->dev, NULL);
	if (IS_ERR(sensor->inclk))
		return dev_err_probe(sensor->dev, PTR_ERR(sensor->inclk),
				     "failed to get inclk\n");

	ep = fwnode_graph_get_next_endpoint(fwnode, NULL);
	if (!ep)
		return -ENXIO;

	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &ep_cfg);
	fwnode_handle_put(ep);
	if (ret)
		return ret;

	if (ep_cfg.bus.mipi_csi2.num_data_lanes != OS02H10_LANES) {
		dev_err(sensor->dev, "unsupported lane count %u (expected %u)\n",
			ep_cfg.bus.mipi_csi2.num_data_lanes, OS02H10_LANES);
		ret = -EINVAL;
		goto out;
	}

	ret = -EINVAL;
	for (i = 0; i < ep_cfg.nr_of_link_frequencies; i++)
		if (ep_cfg.link_frequencies[i] == OS02H10_LINK_FREQ)
			ret = 0;
	if (ret)
		dev_err(sensor->dev, "link freq %d missing in DT\n",
			OS02H10_LINK_FREQ);
out:
	v4l2_fwnode_endpoint_free(&ep_cfg);
	return ret;
}

static const struct v4l2_ctrl_config os02h10_shr0_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_SHR0,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "shutter_timing_long",
	.min = 0,
	.max = OS02H10_VTS_MAX,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02h10_vmax_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_VMAX,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "vertical_span",
	.min = 0,
	.max = OS02H10_VTS_MAX,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02h10_hmax_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_HMAX,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "horizontal_span",
	.min = 0,
	.max = 0xffff,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02h10_exposure_short_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_EXPOSURE_SHORT,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.name = "exposure_short",
	.min = OS02H10_EXPOSURE_MIN,
	.max = OS02H10_EXPOSURE_SHORT_MAX,
	.step = 1,
	.def = OS02H10_EXPOSURE_SHORT_DEFAULT,
};

static const struct v4l2_ctrl_config os02h10_again_short_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_ANALOGUE_GAIN_SHORT,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.name = "analogue_gain_short",
	.min = OS02H10_AGAIN_MIN,
	.max = OS02H10_AGAIN_MAX,
	.step = 1,
	.def = OS02H10_AGAIN_DEFAULT,
};

static const struct v4l2_ctrl_config os02h10_rhs1_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_RHS1,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "readout_timing_short",
	.min = 0,
	.max = OS02H10_VTS_MAX,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02h10_shr1_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_SHR1,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "shutter_timing_short",
	.min = 0,
	.max = OS02H10_VTS_MAX,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02h10_custom_rhs1_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_CUSTOM_RHS1,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_UPDATE,
	.name = "custom_rhs1",
	.min = 0,
	.max = 65535,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02h10_hcg_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_HCG,
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.name = "hcg",
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02h10_wdr_priming_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_WDR_PRIMING,
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.flags = V4L2_CTRL_FLAG_UPDATE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
	.name = "wdr_priming",
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02h10_custom_rhs1_priming_cfg = {
	.ops = &os02h10_ctrl_ops,
	.id = HAILO_CID_CUSTOM_RHS1_PRIMING,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_UPDATE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
	.name = "custom_rhs1_priming",
	.min = -1,
	.max = 65535,
	.step = 1,
	.def = -1,
};

static int os02h10_init_controls(struct os02h10 *sensor)
{
	struct v4l2_ctrl_handler *hdl = &sensor->ctrl_handler;
	const struct os02h10_mode *mode = sensor->cur_mode;
	struct v4l2_ctrl *ctrl;
	s64 hblank;
	int ret;

	ret = v4l2_ctrl_handler_init(hdl, 18);
	if (ret)
		return ret;

	hdl->lock = &sensor->mutex;

	sensor->exposure_ctrl = v4l2_ctrl_new_std(hdl, &os02h10_ctrl_ops,
						  V4L2_CID_EXPOSURE,
						  OS02H10_EXPOSURE_MIN,
						  os02h10_exposure_max(mode,
								       mode->vts),
						  1, OS02H10_EXPOSURE_DEFAULT);

	sensor->again_ctrl = v4l2_ctrl_new_std(hdl, &os02h10_ctrl_ops,
					       V4L2_CID_ANALOGUE_GAIN,
					       OS02H10_AGAIN_MIN,
					       OS02H10_AGAIN_MAX, 1,
					       OS02H10_AGAIN_DEFAULT);
	v4l2_ctrl_new_custom(hdl, &os02h10_hcg_cfg, NULL);

	v4l2_ctrl_new_std(hdl, &os02h10_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  OS02H10_DGAIN_MIN, OS02H10_DGAIN_MAX, 1,
			  OS02H10_DGAIN_DEFAULT);

	sensor->vblank_ctrl = v4l2_ctrl_new_std(hdl, &os02h10_ctrl_ops,
						V4L2_CID_VBLANK,
						OS02H10_VTS_FIXED - mode->height,
						OS02H10_VTS_MAX - mode->height,
						1, mode->vts - mode->height);

	/*
	 * Row length in units of PIXEL_RATE below, the per-lane bit rate, so that
	 * (width + HBLANK) / PIXEL_RATE is the row time, HTS / SCLK
	 */
	hblank = os02h10_hblank(mode);
	sensor->hblank_ctrl = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_HBLANK,
						hblank, hblank, 1, hblank);
	if (sensor->hblank_ctrl)
		sensor->hblank_ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	/* Lane rate; csi2rx bands the D-PHY from it */
	ctrl = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_PIXEL_RATE,
				 OS02H10_LINK_FREQ, OS02H10_LINK_FREQ, 1,
				 OS02H10_LINK_FREQ);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	ctrl = v4l2_ctrl_new_int_menu(hdl, NULL, V4L2_CID_LINK_FREQ, 0, 0,
				      os02h10_link_freqs);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std_menu_items(hdl, &os02h10_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(os02h10_test_pattern_menu) - 1,
				     0, 0, os02h10_test_pattern_menu);

	sensor->wdr_ctrl = v4l2_ctrl_new_std(hdl, &os02h10_ctrl_ops,
					     V4L2_CID_WIDE_DYNAMIC_RANGE,
					     0, 1, 1, 0);
	sensor->wdr_priming_ctrl =
		v4l2_ctrl_new_custom(hdl, &os02h10_wdr_priming_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02h10_custom_rhs1_priming_cfg, NULL);

	sensor->exposure_short_ctrl =
		v4l2_ctrl_new_custom(hdl, &os02h10_exposure_short_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02h10_again_short_cfg, NULL);

	v4l2_ctrl_new_custom(hdl, &os02h10_shr0_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02h10_rhs1_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02h10_shr1_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02h10_vmax_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02h10_hmax_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02h10_custom_rhs1_cfg, NULL);

	if (hdl->error) {
		ret = hdl->error;
		dev_err(sensor->dev, "control init failed: %d\n", ret);
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	sensor->sd.ctrl_handler = hdl;

	return 0;
}

static int os02h10_probe(struct i2c_client *client)
{
	struct os02h10 *sensor;
	const char *name;
	int ret;

	sensor = devm_kzalloc(&client->dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = &client->dev;
	sensor->client = client;

	v4l2_i2c_subdev_init(&sensor->sd, client, &os02h10_subdev_ops);

	ret = os02h10_parse_hw_config(sensor);
	if (ret)
		return ret;

	mutex_init(&sensor->mutex);
	INIT_WORK(&sensor->output_work, os02h10_output_work);

	os02h10_soft_reset(sensor);
	ret = os02h10_power_on(sensor->dev);
	if (ret)
		goto error_mutex;

	ret = os02h10_detect(sensor);
	if (ret)
		goto error_power;

	name = os02h10_detect_sensor(sensor);
	if (IS_ERR(name)) {
		ret = PTR_ERR(name);
		goto error_power;
	}
	sensor->name = name;
	/* Userspace keys on the part, not the driver name */
	v4l2_i2c_subdev_set_name(&sensor->sd, client, name, NULL);

	sensor->cur_mode = &supported_modes[0];

	ret = os02h10_init_controls(sensor);
	if (ret)
		goto error_power;

	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto error_ctrl;

	pm_runtime_set_active(sensor->dev);
	pm_runtime_enable(sensor->dev);

	ret = v4l2_async_register_subdev_sensor(&sensor->sd);
	if (ret)
		goto error_pm;

	pm_runtime_idle(sensor->dev);

	dev_info(sensor->dev, "%s %u lanes, %d bps per lane\n", name,
		 OS02H10_LANES, OS02H10_LINK_FREQ);

	return 0;

error_pm:
	pm_runtime_disable(sensor->dev);
	pm_runtime_set_suspended(sensor->dev);
	media_entity_cleanup(&sensor->sd.entity);
error_ctrl:
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);
error_power:
	os02h10_power_off(sensor->dev);
error_mutex:
	mutex_destroy(&sensor->mutex);

	return ret;
}

static int os02h10_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct os02h10 *sensor = to_os02h10(sd);

	v4l2_async_unregister_subdev(sd);
	cancel_work_sync(&sensor->output_work);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		os02h10_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);

	mutex_destroy(&sensor->mutex);

	return 0;
}

static const struct dev_pm_ops os02h10_pm_ops = {
	SET_RUNTIME_PM_OPS(os02h10_power_off, os02h10_power_on, NULL)
};

static const struct of_device_id os02h10_of_match[] = {
	{ .compatible = "ovti,os02h10" },
	{ }
};
MODULE_DEVICE_TABLE(of, os02h10_of_match);

static struct i2c_driver os02h10_driver = {
	.probe_new = os02h10_probe,
	.remove = os02h10_remove,
	.driver = {
		.name = "os02h10_ox02d10",
		.pm = &os02h10_pm_ops,
		.of_match_table = os02h10_of_match,
	},
};

module_i2c_driver(os02h10_driver);

MODULE_DESCRIPTION("OmniVision OS02H10/OX02D10 sensor driver");
MODULE_LICENSE("GPL");
