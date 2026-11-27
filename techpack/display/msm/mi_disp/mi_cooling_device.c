// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#define pr_fmt(fmt) "mi_cooling_device:[%s:%d] " fmt, __func__, __LINE__

#include <linux/err.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>

#include "sde_connector.h"
#include "dsi_display.h"
#include "dsi_panel.h"

#include "mi_cooling_device.h"
#include "mi_disp_print.h"
#include "mi_dsi_display.h"
#include "mi_dsi_panel.h"

#define BL_NODE_NAME_SIZE 32

static struct mi_dsi_panel_cfg *mi_cdev_cfg(struct thermal_cooling_device *cdev)
{
	struct mi_sde_cdev *mi_cdev = cdev->devdata;

	return mi_cdev->display->panel->mi_cfg;
}

static int mi_sde_cdev_get_max_brightness(struct thermal_cooling_device *cdev,
		unsigned long *state)
{
	*state = mi_cdev_cfg(cdev)->max_brightness_clone;

	return 0;
}

static int mi_sde_cdev_get_cur_brightness(struct thermal_cooling_device *cdev,
		unsigned long *state)
{
	struct mi_sde_cdev *mi_cdev = cdev->devdata;
	unsigned long max = mi_cdev_cfg(cdev)->max_brightness_clone;

	*state = max > mi_cdev->thermal_state ? max - mi_cdev->thermal_state : 0;

	return 0;
}

static int mi_sde_cdev_set_cur_brightness(struct thermal_cooling_device *cdev,
		unsigned long state)
{
	struct mi_sde_cdev *mi_cdev = cdev->devdata;
	struct mi_dsi_panel_cfg *mi_cfg = mi_cdev_cfg(cdev);
	unsigned long brightness_lvl;

	if (state > mi_cfg->max_brightness_clone)
		return -EINVAL;

	brightness_lvl = mi_cfg->max_brightness_clone - state;
	if (brightness_lvl == mi_cdev->thermal_state)
		return 0;
	mi_cdev->thermal_state = brightness_lvl;

	if (mi_cfg->thermal_dimming) {
		/* the displayfeature HAL dims to the new cap itself */
		sysfs_notify(&cdev->device.kobj, NULL, "cur_state");
		DISP_INFO("thermal dimming: set thermal_brightness_limit to %lu\n",
				brightness_lvl);
	} else {
		DISP_INFO("brightness clone: thermal max brightness cap:%lu\n",
				brightness_lvl);
		mi_cfg->thermal_max_brightness_clone = brightness_lvl;
		mi_dsi_display_set_brightness_clone(mi_cdev->display,
				mi_cfg->real_brightness_clone);
	}

	return 0;
}

static const struct thermal_cooling_device_ops mi_sde_cdev_ops = {
	.get_max_state = mi_sde_cdev_get_max_brightness,
	.get_cur_state = mi_sde_cdev_get_cur_brightness,
	.set_cur_state = mi_sde_cdev_set_cur_brightness,
};

int mi_sde_backlight_setup(struct sde_connector *c_conn)
{
	struct dsi_display *display = _sde_connector_get_display(c_conn);
	struct mi_dsi_panel_cfg *mi_cfg;
	struct mi_sde_cdev *mi_cdev;
	char bl_node_name[BL_NODE_NAME_SIZE];
	struct thermal_cooling_device *cdev;

	if (!display || !display->panel || !display->panel->mi_cfg)
		return -EINVAL;

	mi_cfg = display->panel->mi_cfg;
	if (mi_cfg->mi_cdev || !mi_cfg->max_brightness_clone)
		return 0;

	mi_cfg->thermal_max_brightness_clone = mi_cfg->max_brightness_clone;

	mi_cdev = kzalloc(sizeof(*mi_cdev), GFP_KERNEL);
	if (!mi_cdev)
		return -ENOMEM;

	mi_cdev->display = display;
	/* thermal_state is the brightness cap: none until the engine sets one */
	mi_cdev->thermal_state = mi_cfg->max_brightness_clone;

	snprintf(bl_node_name, sizeof(bl_node_name), "brightness%d-clone",
			mi_get_disp_id(display));

	/* not bound to a thermal zone: the thermal engine drives it from sysfs */
	cdev = thermal_cooling_device_register(bl_node_name, mi_cdev, &mi_sde_cdev_ops);
	if (IS_ERR_OR_NULL(cdev)) {
		DISP_ERROR("register %s cooling device failed, rc=%ld\n", bl_node_name,
				PTR_ERR(cdev));
		kfree(mi_cdev);
		return -ENODEV;
	}

	mi_cdev->cdev = cdev;
	mi_cfg->mi_cdev = mi_cdev;
	DISP_INFO("register %s cooling device success\n", bl_node_name);

	return 0;
}

void mi_sde_backlight_cleanup(struct sde_connector *c_conn)
{
	struct dsi_display *display = _sde_connector_get_display(c_conn);
	struct mi_dsi_panel_cfg *mi_cfg;

	if (!display || !display->panel || !display->panel->mi_cfg)
		return;

	mi_cfg = display->panel->mi_cfg;
	if (!mi_cfg->mi_cdev)
		return;

	thermal_cooling_device_unregister(mi_cfg->mi_cdev->cdev);
	kfree(mi_cfg->mi_cdev);
	mi_cfg->mi_cdev = NULL;
}
