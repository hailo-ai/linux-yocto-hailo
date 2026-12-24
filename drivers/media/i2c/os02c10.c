// SPDX-License-Identifier: GPL-2.0-only
/*
 * OmniVision OS02C10 sensor driver
 */
#include <asm/unaligned.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-fwnode.h>
#include <media/v4l2-subdev.h>
#include "hailo_omnivision_sensor.h"
#include "hailo_sensor.h"

#define OS02C10_REG_STREAM		0x0100
#define OS02C10_MODE_STANDBY		0x00
#define OS02C10_MODE_STREAMING		0x01
#define OS02C10_REG_SW_RESET		0x0103

#define OS02C10_REG_CHIP_ID		0x300a
#define OS02C10_CHIP_ID			0x5302

/* Pad direction: bit 7 drives the VSYNC pin with the sensor's frame pulse */
#define OS02C10_REG_PAD_OEN		0x3002
#define OS02C10_VSYNC_OUTPUT		0x80

/* Frame pulse generation: the pulse appears only with the upper nibble at 0xf */
#define OS02C10_REG_VSYNC_GEN		0x3834
#define OS02C10_VSYNC_GEN_ON		0xf0

#define OS02C10_REG_MIPI_CTRL		0x3012
#define OS02C10_MIPI_4LANE		0x41
#define OS02C10_MIPI_2LANE		0x21

/* PLL1 MIPI PHY clock divider, value + 1 */
#define OS02C10_REG_PLL1_DIVM		0x0307

/* MIPI PCLK period, follows the lane rate */
#define OS02C10_REG_MIPI_PCLK_PERIOD	0x4837

/* MIPI lane level in standby */
#define OS02C10_REG_MIPI_SLEEP		0x484a
#define OS02C10_MIPI_SLEEP_LP00		0x3c

/* Long exposure in rows, 16 bit */
#define OS02C10_REG_EXPOSURE		0x3501
#define OS02C10_EXPOSURE_MIN		1
#define OS02C10_EXPOSURE_MARGIN		8
#define OS02C10_EXPOSURE_DEFAULT	1000

/* Short exposure in rows */
#define OS02C10_REG_EXPOSURE_SHORT	0x3541
#define OS02C10_STG_DELAY		4
#define OS02C10_EXPOSURE_SHORT_MAX	59
#define OS02C10_EXPOSURE_SHORT_DEFAULT	32
/* Long plus short exposure stay this many rows below VTS */
#define OS02C10_EXPOSURE_MARGIN_HDR	10

/* Analog gain, 4.4 fixed point: 0x3508[3:0] integer, 0x3509[7:4] fraction */
#define OS02C10_REG_AGAIN		0x3508
#define OS02C10_AGAIN_MIN		0x10
#define OS02C10_AGAIN_MAX		0xf8
#define OS02C10_AGAIN_DEFAULT		0x10
#define OS02C10_REG_AGAIN_SHORT		0x3548

/* Digital gain, 4.10 fixed point: 0x350a[3:0], 0x350b[7:0], 0x350c[7:6] */
#define OS02C10_REG_DGAIN		0x350a
#define OS02C10_DGAIN_MIN		0x400
#define OS02C10_DGAIN_MAX		0x3fff
#define OS02C10_DGAIN_DEFAULT		0x400
#define OS02C10_REG_DGAIN_SHORT		0x354a

/* Row length (HTS) in SCLK cycles, 16 bit; staggered rows add HTS_SHORT */
#define OS02C10_REG_HTS			0x380c
#define OS02C10_REG_HTS_SHORT		0x384c

/* Frame length (VTS) in rows, 16 bit */
#define OS02C10_REG_VTS			0x380e
#define OS02C10_VTS_MAX			0xffff

/* Test pattern generators of the L, LCG and VS channels */
#define OS02C10_REG_TEST_PATTERN_L	0x5080
#define OS02C10_REG_TEST_PATTERN_LCG	0x50c0
#define OS02C10_REG_TEST_PATTERN_VS	0x5100
#define OS02C10_TEST_PATTERN_ENABLE	BIT(7)

/* Conversion gain select pair, timing control block */
#define OS02C10_REG_CONV_GAIN		0x376c
#define OS02C10_CONV_GAIN_LCG		0x10
#define OS02C10_CONV_GAIN_HCG		0x00
#define OS02C10_CONV_GAIN_SHORT_LCG	0x20
#define OS02C10_REG_CONV_GAIN_AUX	0x3c55
#define OS02C10_CONV_GAIN_AUX_LCG	0x08
#define OS02C10_CONV_GAIN_AUX_HCG	0xcb

#define OS02C10_INCLK_RATE		12000000

#define OS02C10_WIDTH			1920
#define OS02C10_HEIGHT			1080

/* Per-lane bit rate in both modes: 4 lanes 540 Mbps, 2 lanes 1080 Mbps */
#define OS02C10_LINK_FREQ_540M		540000000
#define OS02C10_LINK_FREQ_1080M		1080000000

/* SCLK, the row clock: a row lasts HTS (horizontal total size) periods of it */
#define OS02C10_SCLK_RATE		54000000

struct os02c10_mode {
	u32 width;
	u32 height;
	u32 code;
	/* Row length in SCLK cycles, both exposures of a staggered row */
	u32 hts;
	u32 vts;
	bool hdr;
	struct v4l2_fract frame_interval;
	struct hailo_sensor_reg_list reg_list;
	struct hailo_sensor_reg_list hdr_reg_list;
};

/* Lane count dependent settings, written after the mode table */
struct os02c10_lane_cfg {
	u32 lanes;
	s64 link_freq;
	struct hailo_sensor_reg_list reg_list;
};

struct os02c10 {
	struct device *dev;
	struct i2c_client *client;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct gpio_desc *reset_gpio;
	struct clk *inclk;
	struct v4l2_ctrl_handler ctrl_handler;
	struct v4l2_ctrl *exposure_ctrl;
	struct v4l2_ctrl *exposure_short_ctrl;
	struct v4l2_ctrl *again_ctrl;
	struct v4l2_ctrl *vblank_ctrl;
	struct v4l2_ctrl *hblank_ctrl;
	struct v4l2_ctrl *wdr_ctrl;
	struct v4l2_ctrl *wdr_priming_ctrl;
	const struct os02c10_mode *cur_mode;
	const struct os02c10_lane_cfg *lane_cfg;
	/* Serializes controls, format, stream and fast toggle state */
	struct mutex mutex;
	bool streaming;
	enum fast_toggle_state ft_state;
	/* Runtime PM reference of the stream, kept across a fast toggle */
	bool pm_ref_held;
	/* Mode the registers hold while that reference is kept, else NULL */
	const struct os02c10_mode *streamed_mode;
	/* Long exposure and gain per regime (SDR, HDR) when a toggle left it */
	u32 exp_cache[2];
	u32 gain_cache[2];
};

/* 1920x1080 linear 12-bit, 30 fps, 4 lanes, 12 MHz input clock */
static const struct hailo_sensor_reg os02c10_linear_1920x1080_regs[] = {
	{ 0x0109, 0x01 },
	{ 0x0104, 0x02 },
	{ 0x0102, 0x00 },	/* finish the frame before standby */
	{ 0x0303, 0x02 },
	{ 0x0304, 0x01 },	/* PLL1 x360: 1080 MHz VCO, the rate HDR needs */
	{ 0x0305, 0x68 },
	{ 0x0306, 0x00 },
	{ 0x0307, 0x01 },
	{ 0x0308, 0x04 },
	{ 0x030a, 0x01 },
	{ 0x030c, 0x01 },
	{ 0x030e, 0x00 },
	{ 0x0309, 0x02 },
	{ 0x0317, 0x0a },
	{ 0x0323, 0x07 },
	{ 0x0324, 0x01 },
	{ 0x0325, 0xb0 },
	{ 0x0327, 0x07 },
	{ 0x032c, 0x02 },
	{ 0x032d, 0x02 },
	{ 0x032e, 0x05 },
	{ OS02C10_REG_PAD_OEN, OS02C10_VSYNC_OUTPUT },	/* for gyro frame sync */
	{ 0x300f, 0x11 },
	{ 0x3012, 0x41 },
	{ 0x3026, 0x10 },
	{ 0x3027, 0x08 },
	{ 0x302d, 0x24 },
	{ 0x3103, 0x29 },
	{ 0x3106, 0x10 },
	{ 0x3400, 0x00 },
	{ 0x3406, 0x08 },
	{ 0x3408, 0x05 },
	{ 0x3409, 0x22 },
	{ 0x340c, 0x05 },
	{ 0x3425, 0x51 },
	{ 0x3426, 0x10 },
	{ 0x3427, 0x14 },
	{ 0x3428, 0x10 },
	{ 0x3429, 0x10 },
	{ 0x342a, 0x10 },
	{ 0x342b, 0x04 },
	{ 0x3504, 0x08 },
	{ 0x3508, 0x01 },
	{ 0x3509, 0x00 },
	{ 0x350a, 0x01 },
	{ 0x350b, 0x00 },
	{ 0x350c, 0x00 },
	{ 0x3544, 0x00 },
	{ 0x3548, 0x01 },
	{ 0x3549, 0x00 },
	{ 0x3584, 0x08 },
	{ 0x3588, 0x01 },
	{ 0x3589, 0x00 },
	{ 0x3601, 0x70 },
	{ 0x3604, 0xe3 },
	{ 0x3605, 0x7f },
	{ 0x3606, 0x00 },
	{ 0x3608, 0xa8 },
	{ 0x360a, 0xd0 },
	{ 0x360b, 0x08 },
	{ 0x360e, 0xc8 },
	{ 0x360f, 0x66 },
	{ 0x3610, 0x81 },
	{ 0x3611, 0x89 },
	{ 0x3612, 0x4e },
	{ 0x3613, 0xbd },
	{ 0x362a, 0x0e },
	{ 0x362b, 0x0e },
	{ 0x362c, 0x0e },
	{ 0x362d, 0x0e },
	{ 0x362e, 0x0c },
	{ 0x362f, 0x1a },
	{ 0x3630, 0x32 },
	{ 0x3631, 0x64 },
	{ 0x3638, 0x00 },
	{ 0x3643, 0x00 },
	{ 0x3644, 0x00 },
	{ 0x3645, 0x00 },
	{ 0x3646, 0x00 },
	{ 0x3647, 0x00 },
	{ 0x3648, 0x00 },
	{ 0x3649, 0x00 },
	{ 0x364a, 0x04 },
	{ 0x364c, 0x0e },
	{ 0x364d, 0x0e },
	{ 0x364e, 0x0e },
	{ 0x364f, 0x0e },
	{ 0x3650, 0xff },
	{ 0x3651, 0xff },
	{ 0x3661, 0x07 },
	{ 0x3662, 0x00 },
	{ 0x3663, 0x20 },
	{ 0x3665, 0x12 },
	{ 0x3667, 0xd4 },
	{ 0x3668, 0x80 },
	{ 0x366f, 0xc4 },
	{ 0x3670, 0xc7 },
	{ 0x3671, 0x08 },
	{ 0x3673, 0x6a },
	{ 0x3681, 0x80 },
	{ 0x3700, 0x26 },
	{ 0x3701, 0x1e },
	{ 0x3702, 0x25 },
	{ 0x3703, 0x28 },
	{ 0x3706, 0x3e },
	{ 0x3707, 0x0a },
	{ 0x3708, 0x36 },
	{ 0x3709, 0x55 },
	{ 0x370a, 0x00 },
	{ 0x370b, 0xa3 },
	{ 0x3714, 0x01 },
	{ 0x371b, 0x16 },
	{ 0x371c, 0x00 },
	{ 0x371d, 0x08 },
	{ 0x3756, 0x9b },
	{ 0x3757, 0x9b },
	{ 0x3762, 0x1d },
	{ 0x376c, 0x10 },
	{ 0x3776, 0x05 },
	{ 0x3777, 0x22 },
	{ 0x3779, 0x60 },
	{ 0x377c, 0x48 },
	{ 0x3783, 0x02 },
	{ 0x3784, 0x06 },
	{ 0x3785, 0x0a },
	{ 0x3790, 0x10 },
	{ 0x3793, 0x04 },
	{ 0x3794, 0x07 },
	{ 0x3796, 0x00 },
	{ 0x3797, 0x02 },
	{ 0x379c, 0x4d },
	{ 0x37a1, 0x80 },
	{ 0x37bb, 0x88 },
	{ 0x37be, 0x01 },
	{ 0x37bf, 0x00 },
	{ 0x37c0, 0x01 },
	{ 0x37c7, 0x56 },
	{ 0x37ca, 0x21 },
	{ 0x37cc, 0x13 },
	{ 0x37cd, 0x90 },
	{ 0x37cf, 0x02 },
	{ 0x37d1, 0x3e },
	{ 0x37d2, 0x00 },
	{ 0x37d3, 0xa3 },
	{ 0x37d5, 0x3e },
	{ 0x37d6, 0x00 },
	{ 0x37d7, 0xa3 },
	{ 0x37d8, 0x01 },
	{ 0x37da, 0x00 },
	{ 0x37db, 0x00 },
	{ 0x37dc, 0x00 },
	{ 0x37dd, 0x00 },
	{ 0x3800, 0x00 },
	{ 0x3801, 0x00 },
	{ 0x3802, 0x00 },
	{ 0x3803, 0x04 },
	{ 0x3804, 0x07 },
	{ 0x3805, 0x8f },
	{ 0x3806, 0x04 },
	{ 0x3807, 0x43 },
	{ 0x3808, 0x07 },
	{ 0x3809, 0x80 },
	{ 0x380a, 0x04 },
	{ 0x380b, 0x38 },
	{ 0x380c, 0x05 },	/* HTS 1440 */
	{ 0x380d, 0xa0 },
	{ 0x3811, 0x08 },
	{ 0x3813, 0x04 },
	{ 0x3814, 0x01 },
	{ 0x3815, 0x01 },
	{ 0x3816, 0x01 },
	{ 0x3817, 0x01 },
	{ 0x381c, 0x00 },
	{ 0x3820, 0x02 },
	{ 0x3821, 0x00 },
	{ 0x3822, 0x14 },
	{ OS02C10_REG_VSYNC_GEN, OS02C10_VSYNC_GEN_ON },
	{ 0x384c, 0x02 },
	{ 0x384d, 0xd0 },
	{ 0x3858, 0x0d },
	{ 0x3865, 0x00 },
	{ 0x3866, 0xc0 },
	{ 0x3867, 0x00 },
	{ 0x3868, 0xc0 },
	{ 0x3900, 0x13 },
	{ 0x3940, 0x13 },
	{ 0x3980, 0x13 },
	{ 0x3c01, 0x11 },
	{ 0x3c05, 0x00 },
	{ 0x3c0f, 0x1c },
	{ 0x3c12, 0x0d },
	{ 0x3c14, 0x21 },
	{ 0x3c19, 0x01 },
	{ 0x3c21, 0x40 },
	{ 0x3c3b, 0x18 },
	{ 0x3c3d, 0xc9 },
	{ 0x3c55, 0x08 },
	{ 0x3c5d, 0xcf },
	{ 0x3c5e, 0xcf },
	{ 0x3ce0, 0x00 },
	{ 0x3ce1, 0x00 },
	{ 0x3ce2, 0x00 },
	{ 0x3ce3, 0x00 },
	{ 0x3d8c, 0x70 },
	{ 0x3d8d, 0x10 },
	{ 0x4001, 0x2f },
	{ 0x4033, 0x80 },
	{ 0x4008, 0x02 },
	{ 0x4009, 0x11 },
	{ 0x4004, 0x01 },
	{ 0x4005, 0x00 },
	{ 0x400a, 0x04 },
	{ 0x400b, 0xf0 },
	{ 0x400e, 0x40 },
	{ 0x4011, 0xbb },
	{ 0x410f, 0x01 },
	{ 0x402e, 0x01 },
	{ 0x402f, 0x00 },
	{ 0x4030, 0x01 },
	{ 0x4031, 0x00 },
	{ 0x4032, 0x9f },
	{ 0x4050, 0x00 },
	{ 0x4051, 0x07 },
	{ 0x4288, 0xcf },
	{ 0x4289, 0x03 },
	{ 0x428a, 0x46 },
	{ 0x430b, 0xff },
	{ 0x430c, 0xff },
	{ 0x430d, 0x00 },
	{ 0x430e, 0x00 },
	{ 0x4314, 0x04 },
	{ 0x4500, 0x18 },
	{ 0x4501, 0x18 },
	{ 0x4504, 0x00 },
	{ 0x4507, 0x02 },
	{ 0x4508, 0x1a },
	{ 0x4603, 0x00 },
	{ 0x4640, 0x62 },
	{ 0x4646, 0xaa },
	{ 0x4647, 0x55 },
	{ 0x4648, 0x99 },
	{ 0x4649, 0x66 },
	{ 0x464d, 0x00 },
	{ 0x4654, 0x11 },
	{ 0x4655, 0x22 },
	{ 0x4800, 0x04 },
	{ 0x4810, 0xff },
	{ 0x4811, 0xff },
	{ 0x480e, 0x00 },
	{ 0x4813, 0x00 },
	{ 0x484b, 0x27 },
	{ 0x4d00, 0x4e },
	{ 0x4d01, 0x0c },
	{ 0x4d09, 0x4f },
	{ 0x5000, 0x1f },
	{ 0x5080, 0x00 },
	{ 0x50c0, 0x00 },
	{ 0x5100, 0x00 },
	{ 0x5200, 0x00 },
	{ 0x5201, 0x70 },
	{ 0x5202, 0x03 },
	{ 0x5203, 0x7f },
	{ 0x5780, 0x53 },
	{ 0x5786, 0x01 },
	{ 0x4837, 0x10 },
	{ 0x3501, 0x00 },
	{ 0x3502, 0x7a },
};

/* 2-exposure staggered 12-bit, 30 fps, written on top of the linear table */
static const struct hailo_sensor_reg os02c10_hdr_1920x1080_regs[] = {
	{ 0x0308, 0x03 },
	{ 0x030e, 0x01 },
	{ 0x0309, 0x00 },
	{ 0x3026, 0x00 },
	{ 0x3027, 0x00 },
	{ 0x3106, 0x90 },
	{ 0x3408, 0x01 },
	{ 0x340c, 0x10 },
	{ 0x3425, 0x00 },
	{ 0x3426, 0x00 },
	{ 0x3427, 0x00 },
	{ 0x3428, 0x00 },
	{ 0x3429, 0x00 },
	{ 0x342a, 0x00 },
	{ 0x342b, 0x00 },
	{ 0x3544, 0x08 },
	{ 0x3667, 0x54 },	/* no dummy lines, the receiver has no pipe for them */
	{ 0x3671, 0x09 },
	{ 0x376c, 0x20 },
	{ 0x380c, 0x02 },	/* HTS long 750 */
	{ 0x380d, 0xee },
	{ 0x381c, 0x08 },
	{ 0x3820, 0x03 },
	{ 0x384c, 0x02 },	/* HTS short 750 */
	{ 0x384d, 0xee },
	{ 0x3858, 0x01 },
	{ 0x3c55, 0xcb },
	{ 0x4001, 0xef },
	{ 0x4288, 0xce },
	{ 0x4507, 0x03 },
	{ 0x480e, 0x05 },
	{ 0x4813, 0xc4 },	/* long on virtual channel 0, short on 1 */
	{ 0x484b, 0x67 },
};

/* Fast toggle back to linear: the HDR registers at their linear values */
static const struct hailo_sensor_reg os02c10_hdr_to_linear_regs[] = {
	{ 0x0308, 0x04 },
	{ 0x030e, 0x00 },
	{ 0x0309, 0x02 },
	{ 0x3026, 0x10 },
	{ 0x3027, 0x08 },
	{ 0x3106, 0x10 },
	{ 0x3408, 0x05 },
	{ 0x340c, 0x05 },
	{ 0x3425, 0x51 },
	{ 0x3426, 0x10 },
	{ 0x3427, 0x14 },
	{ 0x3428, 0x10 },
	{ 0x3429, 0x10 },
	{ 0x342a, 0x10 },
	{ 0x342b, 0x04 },
	{ 0x3541, 0x00 },	/* short channel at its reset values */
	{ 0x3542, 0x40 },
	{ 0x3544, 0x00 },
	{ 0x3548, 0x01 },
	{ 0x3549, 0x00 },
	{ 0x354a, 0x01 },
	{ 0x354b, 0x00 },
	{ 0x354c, 0x00 },
	{ 0x3667, 0xd4 },
	{ 0x3671, 0x08 },
	{ 0x376c, 0x10 },
	{ 0x380c, 0x05 },
	{ 0x380d, 0xa0 },
	{ 0x381c, 0x00 },
	{ 0x3820, 0x02 },
	{ 0x384c, 0x02 },
	{ 0x384d, 0xd0 },
	{ 0x3858, 0x0d },
	{ 0x3c55, 0x08 },
	{ 0x4001, 0x2f },
	{ 0x4288, 0xcf },
	{ 0x4507, 0x02 },
	{ 0x480e, 0x00 },
	{ 0x4813, 0x00 },
	{ 0x484b, 0x27 },
};

static const struct hailo_sensor_reg_list os02c10_hdr_to_linear_delta = {
	.num_of_regs = ARRAY_SIZE(os02c10_hdr_to_linear_regs),
	.regs = os02c10_hdr_to_linear_regs,
};

/* Lane rate = 3 Mbps x PLL1 multiplier / MIPI divider */
static const struct hailo_sensor_reg os02c10_4lane_regs[] = {
	{ OS02C10_REG_MIPI_CTRL, OS02C10_MIPI_4LANE },
};

/* 2 lanes at double the lane rate: PLL1 MIPI divider 1 instead of 2 */
static const struct hailo_sensor_reg os02c10_2lane_regs[] = {
	{ OS02C10_REG_MIPI_CTRL, OS02C10_MIPI_2LANE },
	{ OS02C10_REG_PLL1_DIVM, 0x00 },
	{ OS02C10_REG_MIPI_PCLK_PERIOD, 0x0c },
};

static const struct os02c10_lane_cfg os02c10_lane_cfgs[] = {
	{
		.lanes = 4,
		.link_freq = OS02C10_LINK_FREQ_540M,
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(os02c10_4lane_regs),
			.regs = os02c10_4lane_regs,
		},
	},
	{
		.lanes = 2,
		.link_freq = OS02C10_LINK_FREQ_1080M,
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(os02c10_2lane_regs),
			.regs = os02c10_2lane_regs,
		},
	},
};

static const struct os02c10_mode supported_modes[] = {
	{
		.width = OS02C10_WIDTH,
		.height = OS02C10_HEIGHT,
		.code = MEDIA_BUS_FMT_SBGGR12_1X12,
		.hts = 1440,
		.vts = 1250,
		.frame_interval = {
			.numerator = 1,
			.denominator = 30,
		},
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(os02c10_linear_1920x1080_regs),
			.regs = os02c10_linear_1920x1080_regs,
		},
	},
	{
		.width = OS02C10_WIDTH,
		.height = OS02C10_HEIGHT,
		.code = MEDIA_BUS_FMT_SBGGR12_2X12,
		.hts = 1500,
		.vts = 1200,
		.hdr = true,
		.frame_interval = {
			.numerator = 1,
			.denominator = 30,
		},
		.reg_list = {
			.num_of_regs = ARRAY_SIZE(os02c10_linear_1920x1080_regs),
			.regs = os02c10_linear_1920x1080_regs,
		},
		.hdr_reg_list = {
			.num_of_regs = ARRAY_SIZE(os02c10_hdr_1920x1080_regs),
			.regs = os02c10_hdr_1920x1080_regs,
		},
	},
};

static const char * const os02c10_test_pattern_menu[] = {
	"Disabled",
	"Color Bars",
	"Color Squares",
	"Random",
};

/* 0x5080[1:0] pattern select for each menu entry after "Disabled" */
static const u8 os02c10_test_pattern_val[] = {
	0x00,
	0x01,
	0x02,
};

static inline struct os02c10 *to_os02c10(struct v4l2_subdev *sd)
{
	return container_of(sd, struct os02c10, sd);
}

/* 16-bit register address, big endian values of up to 4 bytes */
static int os02c10_write_reg(struct os02c10 *sensor, u16 reg, u32 len, u32 val)
{
	return hailo_sensor_write_reg(sensor->client, HAILO_SENSOR_VAL_BE, reg, len, val);
}

static int os02c10_read_reg(struct os02c10 *sensor, u16 reg, u32 len, u32 *val)
{
	return hailo_sensor_read_reg(sensor->client, HAILO_SENSOR_VAL_BE, reg, len, val);
}

static int os02c10_write_regs(struct os02c10 *sensor,
			      const struct hailo_sensor_reg_list *list)
{
	return hailo_sensor_write_regs(sensor->client, list->regs,
				       list->num_of_regs);
}

static int os02c10_set_test_pattern(struct os02c10 *sensor, u32 index)
{
	u8 val = 0;
	int ret;

	if (index)
		val = OS02C10_TEST_PATTERN_ENABLE |
		      os02c10_test_pattern_val[index - 1];

	ret = os02c10_write_reg(sensor, OS02C10_REG_TEST_PATTERN_L, 1, val);
	if (!ret)
		ret = os02c10_write_reg(sensor, OS02C10_REG_TEST_PATTERN_LCG, 1, val);
	if (!ret)
		ret = os02c10_write_reg(sensor, OS02C10_REG_TEST_PATTERN_VS, 1, val);

	return ret;
}

static int os02c10_set_hcg(struct os02c10 *sensor, bool hcg)
{
	u32 val = hcg ? OS02C10_CONV_GAIN_HCG : OS02C10_CONV_GAIN_LCG;
	int ret;

	/* Long exposure only; the short one stays at low conversion gain */
	if (sensor->cur_mode->hdr)
		return os02c10_write_reg(sensor, OS02C10_REG_CONV_GAIN, 1,
					 val | OS02C10_CONV_GAIN_SHORT_LCG);

	ret = os02c10_write_reg(sensor, OS02C10_REG_CONV_GAIN, 1, val);
	if (ret)
		return ret;

	return os02c10_write_reg(sensor, OS02C10_REG_CONV_GAIN_AUX, 1,
				 hcg ? OS02C10_CONV_GAIN_AUX_HCG :
				       OS02C10_CONV_GAIN_AUX_LCG);
}

/* Longest long exposure; in HDR the short one shares the frame with it */
static u32 os02c10_exposure_max(const struct os02c10_mode *mode, u32 vts)
{
	if (mode->hdr)
		return hailo_ov_hdr_exposure_max(vts,
						 OS02C10_EXPOSURE_MARGIN_HDR,
						 OS02C10_EXPOSURE_SHORT_MAX);

	return hailo_ov_exposure_max(vts, OS02C10_EXPOSURE_MARGIN);
}

static int os02c10_set_exposure_range(struct os02c10 *sensor, u32 vts)
{
	s64 exposure_max = os02c10_exposure_max(sensor->cur_mode, vts);

	return __v4l2_ctrl_modify_range(sensor->exposure_ctrl,
					sensor->exposure_ctrl->minimum,
					exposure_max,
					sensor->exposure_ctrl->step,
					min_t(s64, OS02C10_EXPOSURE_DEFAULT,
					      exposure_max));
}

static s64 os02c10_hblank(struct os02c10 *sensor,
			  const struct os02c10_mode *mode)
{
	return hailo_ov_hblank(mode->hts, OS02C10_SCLK_RATE,
			       sensor->lane_cfg->link_freq, mode->width);
}

/* Control ranges of cur_mode, frame length @vblank */
static int os02c10_set_mode_ctrls(struct os02c10 *sensor, u32 vblank)
{
	const struct os02c10_mode *mode = sensor->cur_mode;
	u32 vblank_min = mode->vts - mode->height;
	s64 hblank = os02c10_hblank(sensor, mode);
	int ret;

	ret = __v4l2_ctrl_modify_range(sensor->vblank_ctrl, vblank_min,
				       OS02C10_VTS_MAX - mode->height, 1,
				       vblank_min);
	if (!ret)
		ret = __v4l2_ctrl_s_ctrl(sensor->vblank_ctrl, vblank);
	if (!ret)
		ret = os02c10_set_exposure_range(sensor, mode->height + vblank);
	if (!ret)
		ret = __v4l2_ctrl_modify_range(sensor->hblank_ctrl, hblank,
					       hblank, 1, hblank);

	return ret;
}

/* Select the linear or the staggered mode; the control ranges follow it */
static int os02c10_set_hdr(struct os02c10 *sensor, bool hdr)
{
	const struct os02c10_mode *prev_mode = sensor->cur_mode;
	const struct os02c10_mode *mode = &supported_modes[hdr];
	u32 prev_vblank = sensor->vblank_ctrl->cur.val;
	u32 prev_exposure = sensor->exposure_ctrl->cur.val;
	int ret;

	if (mode == prev_mode)
		return 0;

	if (sensor->streaming)
		return -EBUSY;

	sensor->cur_mode = mode;
	ret = os02c10_set_mode_ctrls(sensor, mode->vts - mode->height);
	if (!ret)
		return 0;

	/* Undo what was applied if failed */
	sensor->cur_mode = prev_mode;
	if (os02c10_set_mode_ctrls(sensor, prev_vblank) ||
	    __v4l2_ctrl_s_ctrl(sensor->exposure_ctrl, prev_exposure))
		dev_err(sensor->dev, "failed to restore the controls\n");

	return ret;
}

static int os02c10_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct os02c10 *sensor =
		container_of(ctrl->handler, struct os02c10, ctrl_handler);
	bool hdr;
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		ret = os02c10_set_exposure_range(sensor,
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

		ret = os02c10_set_hdr(sensor, ctrl->val);
		if (ret)
			return ret;
	}

	hdr = sensor->cur_mode->hdr;

	/* Registers are written at stream start while powered down */
	if (!pm_runtime_get_if_in_use(sensor->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		ret = os02c10_write_reg(sensor, OS02C10_REG_EXPOSURE, 2,
					ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = os02c10_write_reg(sensor, OS02C10_REG_AGAIN, 2,
					ctrl->val << 4);
		break;
	case V4L2_CID_DIGITAL_GAIN:
		ret = os02c10_write_reg(sensor, OS02C10_REG_DGAIN, 3,
					ctrl->val << 6);
		if (!ret && hdr)
			ret = os02c10_write_reg(sensor, OS02C10_REG_DGAIN_SHORT,
						3, ctrl->val << 6);
		break;
	case HAILO_CID_EXPOSURE_SHORT:
		if (hdr)
			ret = os02c10_write_reg(sensor,
						OS02C10_REG_EXPOSURE_SHORT, 2,
						ctrl->val);
		break;
	case HAILO_CID_ANALOGUE_GAIN_SHORT:
		if (hdr)
			ret = os02c10_write_reg(sensor, OS02C10_REG_AGAIN_SHORT,
						2, ctrl->val << 4);
		break;
	case V4L2_CID_VBLANK:
		ret = os02c10_write_reg(sensor, OS02C10_REG_VTS, 2,
					sensor->cur_mode->height + ctrl->val);
		break;
	case V4L2_CID_TEST_PATTERN:
		ret = os02c10_set_test_pattern(sensor, ctrl->val);
		break;
	case HAILO_CID_HCG:
		ret = os02c10_set_hcg(sensor, ctrl->val);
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

	pm_runtime_put(sensor->dev);

	return ret;
}

/* Read @reg while the sensor is powered; otherwise keep the cached *@val */
static int os02c10_read_live(struct os02c10 *sensor, u32 reg, u32 *val)
{
	int ret = 0;

	if (pm_runtime_get_if_in_use(sensor->dev)) {
		ret = os02c10_read_reg(sensor, reg, 2, val);
		pm_runtime_put(sensor->dev);
	}

	return ret;
}

/*
 * Frame timing for EIS, in the Sony VMAX/HMAX/SHR0 meaning. Read from the
 * sensor while it runs: the ISS writes exposure and VTS over I2C directly.
 * Powered off, the control values are what the next stream start writes.
 */
static int os02c10_get_ctrl(struct v4l2_ctrl *ctrl)
{
	struct os02c10 *sensor =
		container_of(ctrl->handler, struct os02c10, ctrl_handler);
	const struct os02c10_mode *mode = sensor->cur_mode;
	u32 vts = mode->height + sensor->vblank_ctrl->val;
	u32 hts = mode->hts;
	u32 hts_short = 0;
	u32 exposure = sensor->exposure_ctrl->val;
	u32 exposure_short = sensor->exposure_short_ctrl->val;
	int ret = 0;

	switch (ctrl->id) {
	case HAILO_CID_VMAX:
		ret = os02c10_read_live(sensor, OS02C10_REG_VTS, &vts);
		ctrl->val = vts;
		break;
	case HAILO_CID_HMAX:
		ret = os02c10_read_live(sensor, OS02C10_REG_HTS, &hts);
		if (!ret && mode->hdr)
			ret = os02c10_read_live(sensor, OS02C10_REG_HTS_SHORT,
						&hts_short);
		/* Powered off, hts is the whole row of the mode */
		ctrl->val = hts_short ? hts + hts_short : hts;
		break;
	case HAILO_CID_RHS1:
		if (mode->hdr)
			ret = os02c10_read_live(sensor,
						OS02C10_REG_EXPOSURE_SHORT,
						&exposure_short);
		ctrl->val = mode->hdr ? exposure_short + OS02C10_STG_DELAY : 0;
		break;
	case HAILO_CID_SHR1:
		ctrl->val = mode->hdr ? OS02C10_STG_DELAY : 0;
		break;
	case HAILO_CID_SHR0:
		ret = os02c10_read_live(sensor, OS02C10_REG_VTS, &vts);
		if (!ret)
			ret = os02c10_read_live(sensor, OS02C10_REG_EXPOSURE,
						&exposure);
		ctrl->val = hailo_ov_shutter_row(vts, exposure);
		break;
	default:
		return -EINVAL;
	}

	return ret;
}

static const struct v4l2_ctrl_ops os02c10_ctrl_ops = {
	.g_volatile_ctrl = os02c10_get_ctrl,
	.s_ctrl = os02c10_set_ctrl,
};

/* Full mode load: software reset, mode tables, lane setup */
static int os02c10_write_mode(struct os02c10 *sensor)
{
	int ret;

	ret = os02c10_write_reg(sensor, OS02C10_REG_SW_RESET, 1, 0x01);
	if (ret)
		return ret;
	usleep_range(5000, 6000);

	ret = os02c10_write_regs(sensor, &sensor->cur_mode->reg_list);
	if (ret)
		return ret;

	if (sensor->cur_mode->hdr) {
		ret = os02c10_write_regs(sensor, &sensor->cur_mode->hdr_reg_list);
		if (ret)
			return ret;
	}

	return os02c10_write_regs(sensor, &sensor->lane_cfg->reg_list);
}

/* The registers that turn the streamed mode into @to, NULL for a full load */
static const struct hailo_sensor_reg_list *
os02c10_mode_delta(const struct os02c10_mode *from, const struct os02c10_mode *to)
{
	if (!from || from == to)
		return NULL;

	return to->hdr ? &to->hdr_reg_list : &os02c10_hdr_to_linear_delta;
}

static int os02c10_start_streaming(struct os02c10 *sensor)
{
	const struct os02c10_mode *mode = sensor->cur_mode;
	const struct hailo_sensor_reg_list *delta;
	int ret;

	ret = os02c10_write_reg(sensor, OS02C10_REG_STREAM, 1,
				OS02C10_MODE_STANDBY);
	if (ret)
		return ret;

	/* Powered since a fast toggle stop: the registers hold streamed_mode */
	delta = os02c10_mode_delta(sensor->streamed_mode, mode);
	if (delta) {
		ret = os02c10_write_regs(sensor, delta);
		if (!ret)
			ret = hailo_ft_restore_exposure(sensor->dev,
							sensor->exp_cache,
							sensor->gain_cache,
							mode->hdr,
							sensor->exposure_ctrl,
							sensor->again_ctrl);
	} else if (sensor->streamed_mode != mode) {
		ret = os02c10_write_mode(sensor);
	}
	if (ret)
		return ret;

	ret = hailo_ft_push_controls(sensor->dev, &sensor->ctrl_handler);
	if (ret)
		return ret;

	return os02c10_write_reg(sensor, OS02C10_REG_STREAM, 1,
				 OS02C10_MODE_STREAMING);
}

/* The ISS writes exposure and gain over I2C: keep what the mode ran at */
static void os02c10_ft_cache_exposure(struct os02c10 *sensor)
{
	int regime = sensor->cur_mode->hdr;
	u32 exposure, gain;

	if (os02c10_read_reg(sensor, OS02C10_REG_EXPOSURE, 2, &exposure) ||
	    os02c10_read_reg(sensor, OS02C10_REG_AGAIN, 2, &gain)) {
		dev_warn(sensor->dev, "fast toggle: exposure not cached\n");
		return;
	}

	sensor->exp_cache[regime] = exposure;
	sensor->gain_cache[regime] = gain >> 4;
}

static int os02c10_stop_streaming(struct os02c10 *sensor)
{
	const struct os02c10_mode *mode = sensor->cur_mode;
	u32 vts = mode->height + sensor->vblank_ctrl->val;
	u32 frame_us;
	int ret;

	if (sensor->ft_state != FAST_TOGGLE_NONE)
		os02c10_ft_cache_exposure(sensor);

	ret = os02c10_write_reg(sensor, OS02C10_REG_STREAM, 1,
				OS02C10_MODE_STANDBY);

	/* Let the frame on the MIPI link end before the sensor is powered off */
	frame_us = hailo_ov_frame_us(vts, mode->hts, OS02C10_SCLK_RATE);
	msleep(DIV_ROUND_UP(frame_us, 1000) + 1);

	return ret;
}

/* Drop the stream's runtime PM reference; the registers go with the power */
static void os02c10_pm_put(struct os02c10 *sensor)
{
	if (!sensor->pm_ref_held)
		return;

	pm_runtime_put(sensor->dev);
	sensor->pm_ref_held = false;
	sensor->streamed_mode = NULL;
}

static int os02c10_set_stream(struct v4l2_subdev *sd, int enable)
{
	struct os02c10 *sensor = to_os02c10(sd);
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

		ret = os02c10_start_streaming(sensor);
		if (ret) {
			dev_err(sensor->dev, "failed to start streaming: %d\n", ret);
			os02c10_pm_put(sensor);
			goto unlock;
		}
		dev_info(sensor->dev, "os02c10: stream started (%s %ufps)\n",
			 sensor->cur_mode->hdr ? "HDR #0, 2DOL" : "SDR #0",
			 sensor->cur_mode->frame_interval.denominator /
			 sensor->cur_mode->frame_interval.numerator);
		sensor->streamed_mode = sensor->cur_mode;
	} else {
		ret = os02c10_stop_streaming(sensor);
		if (ret)
			dev_err(sensor->dev, "failed to stop streaming: %d\n", ret);
		else
			dev_info(sensor->dev, "os02c10: stream stopped\n");
		/* A fast toggle keeps the power, so the restart loads only the delta */
		if (ret || sensor->ft_state == FAST_TOGGLE_NONE)
			os02c10_pm_put(sensor);
	}

	sensor->streaming = enable;
unlock:
	mutex_unlock(&sensor->mutex);

	return ret;
}

static void os02c10_get_interval(struct os02c10 *sensor, struct v4l2_fract *fi)
{
	const struct os02c10_mode *mode = sensor->cur_mode;

	hailo_ov_interval_from_vts(fi, mode->height + sensor->vblank_ctrl->val,
				   mode->vts, &mode->frame_interval);
}

static int os02c10_g_frame_interval(struct v4l2_subdev *sd,
				    struct v4l2_subdev_frame_interval *fi)
{
	struct os02c10 *sensor = to_os02c10(sd);

	mutex_lock(&sensor->mutex);
	os02c10_get_interval(sensor, &fi->interval);
	mutex_unlock(&sensor->mutex);

	return 0;
}

/* Stretch the frame length (VTS) of the mode to the requested interval */
static int os02c10_s_frame_interval(struct v4l2_subdev *sd,
				    struct v4l2_subdev_frame_interval *fi)
{
	struct os02c10 *sensor = to_os02c10(sd);
	const struct os02c10_mode *mode;
	u32 vts;
	int ret = 0;

	if (!fi->interval.numerator || !fi->interval.denominator)
		return -EINVAL;

	/* cur_mode follows wide_dynamic_range */
	mutex_lock(&sensor->mutex);
	mode = sensor->cur_mode;
	vts = hailo_ov_vts_for_interval(mode->vts, &mode->frame_interval,
					&fi->interval, mode->vts,
					OS02C10_VTS_MAX);

	/* While streaming, only the current frame length is accepted */
	if (sensor->streaming)
		ret = vts == mode->height + sensor->vblank_ctrl->val ? 0 : -EBUSY;
	else
		ret = __v4l2_ctrl_s_ctrl(sensor->vblank_ctrl,
					 vts - mode->height);
	os02c10_get_interval(sensor, &fi->interval);
	mutex_unlock(&sensor->mutex);

	return ret;
}

static const struct v4l2_subdev_video_ops os02c10_video_ops = {
	.s_stream = os02c10_set_stream,
	.g_frame_interval = os02c10_g_frame_interval,
	.s_frame_interval = os02c10_s_frame_interval,
};

static void os02c10_fill_fmt(const struct os02c10_mode *mode,
			     struct v4l2_mbus_framefmt *fmt)
{
	fmt->width = mode->width;
	fmt->height = mode->height;
	fmt->code = mode->code;
	fmt->field = V4L2_FIELD_NONE;
	fmt->colorspace = V4L2_COLORSPACE_RAW;
	fmt->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	fmt->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	fmt->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int os02c10_enum_mbus_code(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  struct v4l2_subdev_mbus_code_enum *code)
{
	struct os02c10 *sensor = to_os02c10(sd);

	if (code->index > 0)
		return -EINVAL;

	mutex_lock(&sensor->mutex);
	code->code = sensor->cur_mode->code;
	mutex_unlock(&sensor->mutex);

	return 0;
}

static int os02c10_enum_frame_size(struct v4l2_subdev *sd,
				   struct v4l2_subdev_state *state,
				   struct v4l2_subdev_frame_size_enum *fse)
{
	unsigned int i;

	if (fse->index > 0)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(supported_modes); i++)
		if (fse->code == supported_modes[i].code)
			break;
	if (i == ARRAY_SIZE(supported_modes))
		return -EINVAL;

	fse->min_width = supported_modes[i].width;
	fse->max_width = fse->min_width;
	fse->min_height = supported_modes[i].height;
	fse->max_height = fse->min_height;

	return 0;
}

static int os02c10_get_fmt(struct v4l2_subdev *sd,
			   struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *fmt)
{
	struct os02c10 *sensor = to_os02c10(sd);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		if (!state)
			return -EINVAL;
		fmt->format = *v4l2_subdev_get_try_format(sd, state, fmt->pad);
		return 0;
	}

	mutex_lock(&sensor->mutex);
	os02c10_fill_fmt(sensor->cur_mode, &fmt->format);
	mutex_unlock(&sensor->mutex);

	return 0;
}

static int os02c10_set_fmt(struct v4l2_subdev *sd,
			   struct v4l2_subdev_state *state,
			   struct v4l2_subdev_format *fmt)
{
	struct os02c10 *sensor = to_os02c10(sd);

	/* The mode follows the wide_dynamic_range control */
	mutex_lock(&sensor->mutex);
	os02c10_fill_fmt(sensor->cur_mode, &fmt->format);
	mutex_unlock(&sensor->mutex);

	if (fmt->which == V4L2_SUBDEV_FORMAT_TRY) {
		if (!state)
			return -EINVAL;
		*v4l2_subdev_get_try_format(sd, state, fmt->pad) = fmt->format;
	}

	return 0;
}

static int os02c10_init_cfg(struct v4l2_subdev *sd,
			    struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format fmt = {
		.which = V4L2_SUBDEV_FORMAT_TRY,
		.pad = 0,
	};

	return os02c10_set_fmt(sd, state, &fmt);
}

static const struct v4l2_subdev_pad_ops os02c10_pad_ops = {
	.init_cfg = os02c10_init_cfg,
	.enum_mbus_code = os02c10_enum_mbus_code,
	.enum_frame_size = os02c10_enum_frame_size,
	.get_fmt = os02c10_get_fmt,
	.set_fmt = os02c10_set_fmt,
};

/* Fast toggle, sensor stopped: select the mode wdr_priming asks for */
static int os02c10_ft_apply_priming(void *data)
{
	struct os02c10 *sensor = data;
	bool hdr = sensor->wdr_priming_ctrl->cur.val;
	int ret;

	ret = os02c10_set_hdr(sensor, hdr);
	if (ret) {
		dev_err(sensor->dev, "fast toggle: failed to select %s: %d\n",
			hdr ? "HDR" : "SDR", ret);
		return ret;
	}

	/* wide_dynamic_range follows, so a later full start keeps the mode */
	return __v4l2_ctrl_s_ctrl(sensor->wdr_ctrl, hdr);
}

static long os02c10_ioctl(struct v4l2_subdev *sd, unsigned int cmd, void *arg)
{
	struct os02c10 *sensor = to_os02c10(sd);
	int ret;

	switch (cmd) {
	case HAILO15_INTERNAL_SENSOR_FAST_TOGGLE_SET_STATUS:
		if (!arg)
			return -EINVAL;
		mutex_lock(&sensor->mutex);
		ret = hailo_ft_set_state(sensor->dev, arg, &sensor->ft_state,
					 os02c10_ft_apply_priming, sensor);
		/* A toggle that ended with the sensor stopped powers it off */
		if (sensor->ft_state == FAST_TOGGLE_NONE && !sensor->streaming)
			os02c10_pm_put(sensor);
		mutex_unlock(&sensor->mutex);
		return ret;
	default:
		return -ENOTTY;
	}
}

static const struct v4l2_subdev_core_ops os02c10_core_ops = {
	.ioctl = os02c10_ioctl,
};

static const struct v4l2_subdev_ops os02c10_subdev_ops = {
	.core = &os02c10_core_ops,
	.video = &os02c10_video_ops,
	.pad = &os02c10_pad_ops,
};

static int os02c10_power_on(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct os02c10 *sensor = to_os02c10(sd);

	/* 5 ms to system ready, then 8192 input clock cycles before SCCB */
	return hailo_ov_power_on(sensor->client, sensor->reset_gpio,
				 sensor->inclk, 5500);
}

static int os02c10_power_off(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct os02c10 *sensor = to_os02c10(sd);

	/* Lanes low before the power is cut */
	os02c10_write_reg(sensor, OS02C10_REG_MIPI_SLEEP, 1,
			  OS02C10_MIPI_SLEEP_LP00);

	hailo_ov_power_off(sensor->client, sensor->reset_gpio, sensor->inclk,
			   OS02C10_INCLK_RATE);

	return 0;
}

static int os02c10_detect(struct os02c10 *sensor)
{
	return hailo_sensor_check_id(sensor->client, HAILO_SENSOR_VAL_BE,
				     OS02C10_REG_CHIP_ID, 2, OS02C10_CHIP_ID);
}

/*
 * Pick the lane config (rate and 0x3012 lane registers) for the lane count;
 * the endpoint must list its rate.
 */
static int os02c10_select_lane_cfg(struct os02c10 *sensor, u32 lanes,
				   const u64 *link_freqs,
				   unsigned int nr_link_freqs)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(os02c10_lane_cfgs); i++)
		if (os02c10_lane_cfgs[i].lanes == lanes)
			break;
	if (i == ARRAY_SIZE(os02c10_lane_cfgs)) {
		dev_err(sensor->dev, "unsupported lane count %u (expected 2 or 4)\n",
			lanes);
		return -EINVAL;
	}
	sensor->lane_cfg = &os02c10_lane_cfgs[i];

	for (i = 0; i < nr_link_freqs; i++)
		if (link_freqs[i] == sensor->lane_cfg->link_freq)
			return 0;

	dev_err(sensor->dev, "required link freq %lld for %u lanes missing in DT\n",
		sensor->lane_cfg->link_freq, lanes);

	return -EINVAL;
}

static int os02c10_parse_hw_config(struct os02c10 *sensor)
{
	struct fwnode_handle *fwnode = dev_fwnode(sensor->dev);
	struct v4l2_fwnode_endpoint ep_cfg = {
		.bus_type = V4L2_MBUS_CSI2_DPHY,
	};
	struct fwnode_handle *ep;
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

	ret = os02c10_select_lane_cfg(sensor, ep_cfg.bus.mipi_csi2.num_data_lanes,
				      ep_cfg.link_frequencies,
				      ep_cfg.nr_of_link_frequencies);

	v4l2_fwnode_endpoint_free(&ep_cfg);
	return ret;
}

static const struct v4l2_ctrl_config os02c10_custom_rhs1_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_CUSTOM_RHS1,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_UPDATE,
	.name = "custom_rhs1",
	.min = 0,
	.max = 65535,
	.step = 1,
	.def = 0,
};

/* Fast toggle: the mode and the custom_rhs1 the next toggle switches to */
static const struct v4l2_ctrl_config os02c10_wdr_priming_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_WDR_PRIMING,
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.flags = V4L2_CTRL_FLAG_UPDATE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
	.name = "wdr_priming",
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
};

/* Stored only, like custom_rhs1; -1 means not set */
static const struct v4l2_ctrl_config os02c10_custom_rhs1_priming_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_CUSTOM_RHS1_PRIMING,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_UPDATE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE,
	.name = "custom_rhs1_priming",
	.min = -1,
	.max = 65535,
	.step = 1,
	.def = -1,
};

static const struct v4l2_ctrl_config os02c10_exposure_short_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_EXPOSURE_SHORT,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.name = "exposure_short",
	.min = OS02C10_EXPOSURE_MIN,
	.max = OS02C10_EXPOSURE_SHORT_MAX,
	.step = 1,
	.def = OS02C10_EXPOSURE_SHORT_DEFAULT,
};

static const struct v4l2_ctrl_config os02c10_again_short_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_ANALOGUE_GAIN_SHORT,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.name = "analogue_gain_short",
	.min = OS02C10_AGAIN_MIN,
	.max = OS02C10_AGAIN_MAX,
	.step = 1,
	.def = OS02C10_AGAIN_DEFAULT,
};

static const struct v4l2_ctrl_config os02c10_rhs1_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_RHS1,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "readout_timing_short",
	.min = 0,
	.max = OS02C10_VTS_MAX,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02c10_shr1_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_SHR1,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "shutter_timing_short",
	.min = 0,
	.max = OS02C10_VTS_MAX,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02c10_hcg_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_HCG,
	.type = V4L2_CTRL_TYPE_BOOLEAN,
	.name = "hcg",
	.min = 0,
	.max = 1,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02c10_shr0_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_SHR0,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "shutter_timing_long",
	.min = 0,
	.max = OS02C10_VTS_MAX,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02c10_vmax_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_VMAX,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "vertical_span",
	.min = 0,
	.max = OS02C10_VTS_MAX,
	.step = 1,
	.def = 0,
};

static const struct v4l2_ctrl_config os02c10_hmax_cfg = {
	.ops = &os02c10_ctrl_ops,
	.id = HAILO_CID_HMAX,
	.type = V4L2_CTRL_TYPE_INTEGER,
	.flags = V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE,
	.name = "horizontal_span",
	.min = 0,
	.max = 0xffff,
	.step = 1,
	.def = 0,
};

static int os02c10_init_controls(struct os02c10 *sensor)
{
	struct v4l2_ctrl_handler *hdl = &sensor->ctrl_handler;
	const struct os02c10_mode *mode = sensor->cur_mode;
	struct v4l2_ctrl *ctrl;
	s64 hblank;
	int ret;

	ret = v4l2_ctrl_handler_init(hdl, 18);
	if (ret)
		return ret;

	hdl->lock = &sensor->mutex;

	sensor->exposure_ctrl = v4l2_ctrl_new_std(hdl, &os02c10_ctrl_ops,
						  V4L2_CID_EXPOSURE,
						  OS02C10_EXPOSURE_MIN,
						  os02c10_exposure_max(mode, mode->vts),
						  1, OS02C10_EXPOSURE_DEFAULT);

	sensor->again_ctrl = v4l2_ctrl_new_std(hdl, &os02c10_ctrl_ops,
					       V4L2_CID_ANALOGUE_GAIN,
					       OS02C10_AGAIN_MIN,
					       OS02C10_AGAIN_MAX, 1,
					       OS02C10_AGAIN_DEFAULT);

	v4l2_ctrl_new_std(hdl, &os02c10_ctrl_ops, V4L2_CID_DIGITAL_GAIN,
			  OS02C10_DGAIN_MIN, OS02C10_DGAIN_MAX, 1,
			  OS02C10_DGAIN_DEFAULT);

	sensor->vblank_ctrl = v4l2_ctrl_new_std(hdl, &os02c10_ctrl_ops,
						V4L2_CID_VBLANK,
						mode->vts - mode->height,
						OS02C10_VTS_MAX - mode->height,
						1, mode->vts - mode->height);

	/*
	 * Row length in units of PIXEL_RATE below, the per-lane bit rate, so that
	 * (width + HBLANK) / PIXEL_RATE is the row time, HTS / SCLK
	 */
	hblank = os02c10_hblank(sensor, mode);
	sensor->hblank_ctrl = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_HBLANK,
						hblank, hblank, 1, hblank);
	if (sensor->hblank_ctrl)
		sensor->hblank_ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	/* Lane rate; csi2rx bands the D-PHY from it */
	ctrl = v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_PIXEL_RATE,
				 sensor->lane_cfg->link_freq,
				 sensor->lane_cfg->link_freq, 1,
				 sensor->lane_cfg->link_freq);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	ctrl = v4l2_ctrl_new_int_menu(hdl, NULL, V4L2_CID_LINK_FREQ, 0, 0,
				      &sensor->lane_cfg->link_freq);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std_menu_items(hdl, &os02c10_ctrl_ops,
				     V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(os02c10_test_pattern_menu) - 1,
				     0, 0, os02c10_test_pattern_menu);

	sensor->wdr_ctrl = v4l2_ctrl_new_std(hdl, &os02c10_ctrl_ops,
					     V4L2_CID_WIDE_DYNAMIC_RANGE,
					     0, 1, 1, 0);
	sensor->wdr_priming_ctrl =
		v4l2_ctrl_new_custom(hdl, &os02c10_wdr_priming_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02c10_custom_rhs1_priming_cfg, NULL);

	sensor->exposure_short_ctrl =
		v4l2_ctrl_new_custom(hdl, &os02c10_exposure_short_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02c10_again_short_cfg, NULL);

	v4l2_ctrl_new_custom(hdl, &os02c10_custom_rhs1_cfg, NULL);

	v4l2_ctrl_new_custom(hdl, &os02c10_hcg_cfg, NULL);

	v4l2_ctrl_new_custom(hdl, &os02c10_shr0_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02c10_rhs1_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02c10_shr1_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02c10_vmax_cfg, NULL);
	v4l2_ctrl_new_custom(hdl, &os02c10_hmax_cfg, NULL);

	if (hdl->error) {
		ret = hdl->error;
		dev_err(sensor->dev, "control init failed: %d\n", ret);
		v4l2_ctrl_handler_free(hdl);
		return ret;
	}

	sensor->sd.ctrl_handler = hdl;

	return 0;
}

static int os02c10_probe(struct i2c_client *client)
{
	struct os02c10 *sensor;
	int ret;

	sensor = devm_kzalloc(&client->dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = &client->dev;
	sensor->client = client;

	v4l2_i2c_subdev_init(&sensor->sd, client, &os02c10_subdev_ops);

	ret = os02c10_parse_hw_config(sensor);
	if (ret)
		return ret;

	mutex_init(&sensor->mutex);

	ret = os02c10_power_on(sensor->dev);
	if (ret)
		goto error_mutex;

	ret = os02c10_detect(sensor);
	if (ret)
		goto error_power;

	sensor->cur_mode = &supported_modes[0];

	ret = os02c10_init_controls(sensor);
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

	dev_info(sensor->dev, "os02c10 %u lanes, %lld bps per lane\n",
		 sensor->lane_cfg->lanes, sensor->lane_cfg->link_freq);

	return 0;

error_pm:
	pm_runtime_disable(sensor->dev);
	pm_runtime_set_suspended(sensor->dev);
	media_entity_cleanup(&sensor->sd.entity);
error_ctrl:
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);
error_power:
	os02c10_power_off(sensor->dev);
error_mutex:
	mutex_destroy(&sensor->mutex);

	return ret;
}

static int os02c10_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct os02c10 *sensor = to_os02c10(sd);

	v4l2_async_unregister_subdev(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&sensor->ctrl_handler);

	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		os02c10_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);

	mutex_destroy(&sensor->mutex);

	return 0;
}

static const struct dev_pm_ops os02c10_pm_ops = {
	SET_RUNTIME_PM_OPS(os02c10_power_off, os02c10_power_on, NULL)
};

static const struct of_device_id os02c10_of_match[] = {
	{ .compatible = "ovti,os02c10" },
	{ }
};
MODULE_DEVICE_TABLE(of, os02c10_of_match);

static struct i2c_driver os02c10_driver = {
	.probe_new = os02c10_probe,
	.remove = os02c10_remove,
	.driver = {
		.name = "os02c10",
		.pm = &os02c10_pm_ops,
		.of_match_table = os02c10_of_match,
	},
};

module_i2c_driver(os02c10_driver);

MODULE_AUTHOR("Daniel Varennikov <danielv@hailo.ai>");
MODULE_DESCRIPTION("OmniVision OS02C10 sensor driver");
MODULE_LICENSE("GPL");
