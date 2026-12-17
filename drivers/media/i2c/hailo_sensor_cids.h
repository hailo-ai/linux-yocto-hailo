/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Custom V4L2 control IDs of the Hailo sensor drivers
 *
 * Copyright (C) 2024-2026 Hailo Technologies
 *
 * The numbers are an ABI with userspace (imaging-sub-system spells them out
 * itself) and are the same for every sensor; not every sensor registers every
 * control.
 */
#ifndef HAILO_SENSOR_CIDS_H
#define HAILO_SENSOR_CIDS_H

#include <linux/v4l2-controls.h>

#define HAILO_CID_BASE			(V4L2_CID_USER_BASE + 0x2000)
#define HAILO_CID_EXPOSURE_SHORT		(HAILO_CID_BASE + 1)
#define HAILO_CID_EXPOSURE_VERY_SHORT	(HAILO_CID_BASE + 2)
#define HAILO_CID_ANALOGUE_GAIN_SHORT	(HAILO_CID_BASE + 3)
#define HAILO_CID_ANALOGUE_GAIN_VERY_SHORT	(HAILO_CID_BASE + 4)
#define HAILO_CID_RHS1			(HAILO_CID_BASE + 5)
#define HAILO_CID_RHS2			(HAILO_CID_BASE + 6)
#define HAILO_CID_SHR0			(HAILO_CID_BASE + 7)
#define HAILO_CID_SHR1			(HAILO_CID_BASE + 8)
#define HAILO_CID_SHR2			(HAILO_CID_BASE + 9)
#define HAILO_CID_VMAX			(HAILO_CID_BASE + 10)
#define HAILO_CID_HMAX			(HAILO_CID_BASE + 11)
#define HAILO_CID_HCG			(HAILO_CID_BASE + 12)
#define HAILO_CID_CUSTOM_RHS1		(HAILO_CID_BASE + 13)
#define HAILO_CID_WDR_PRIMING		(HAILO_CID_BASE + 14)
#define HAILO_CID_CUSTOM_RHS1_PRIMING	(HAILO_CID_BASE + 15)
#define HAILO_CID_HCG_LEF		(HAILO_CID_BASE + 16)
#define HAILO_CID_HCG_SEF1		(HAILO_CID_BASE + 17)
#define HAILO_CID_HCG_SEF2		(HAILO_CID_BASE + 18)

#endif /* HAILO_SENSOR_CIDS_H */
