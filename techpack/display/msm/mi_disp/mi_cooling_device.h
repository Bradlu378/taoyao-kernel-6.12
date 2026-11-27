/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef __MI_SDE_THERMAL_CORE_H__
#define __MI_SDE_THERMAL_CORE_H__

#include <linux/thermal.h>

struct sde_connector;
struct dsi_display;

/*
 * brightness<n>-clone: a cooling device in brightness clone units
 * (0..mi,max-brightness-clone) that the Xiaomi thermal engine drives.
 */
struct mi_sde_cdev {
	struct thermal_cooling_device *cdev;
	struct dsi_display *display;
	unsigned long thermal_state;
};

int mi_sde_backlight_setup(struct sde_connector *c_conn);
void mi_sde_backlight_cleanup(struct sde_connector *c_conn);

#endif /* __MI_SDE_THERMAL_CORE_H__ */
