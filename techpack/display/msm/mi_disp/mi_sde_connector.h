/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_SDE_CONNECTOR_H_
#define _MI_SDE_CONNECTOR_H_

#include <linux/types.h>

struct drm_connector;
struct sde_connector;

enum mi_panel_op_code {
	MI_FOD_HBM_ON = 0,
	MI_FOD_HBM_OFF,
	MI_FOD_AOD_TO_NORMAL,
	MI_FOD_NORMAL_TO_AOD,
};

/*
 * Finger down (1) / up (0) on the under-display fingerprint area. Exported
 * for the touch driver, which calls it from its FOD press path to light
 * the sensor with the local HBM commands; from_touch is true there.
 */
int mi_disp_set_fod_queue_work(u32 fod_btn, bool from_touch);

int mi_sde_connector_debugfs_esd_sw_trigger(void *display);
int mi_sde_connector_panel_ctl(struct drm_connector *connector, u32 op_code);

#if IS_ENABLED(CONFIG_MI_DISP)
/* hooks called from sde_connector.c / sde_crtc.c */
void mi_sde_connector_init(struct sde_connector *c_conn);
void mi_sde_connector_deinit(struct sde_connector *c_conn);
void mi_sde_connector_pre_kickoff(struct drm_connector *connector);
void mi_sde_connector_bridge_enabled(struct drm_connector *connector);
void mi_sde_connector_backlight_event(struct sde_connector *c_conn, u32 brightness);
int mi_sde_connector_get_brightness(struct sde_connector *c_conn);
void mi_sde_connector_update_layer_state(struct drm_connector *connector,
		u32 mi_layer_type);
#else
static inline void mi_sde_connector_init(struct sde_connector *c_conn)
{
}

static inline void mi_sde_connector_deinit(struct sde_connector *c_conn)
{
}

static inline void mi_sde_connector_pre_kickoff(struct drm_connector *connector)
{
}

static inline void mi_sde_connector_bridge_enabled(struct drm_connector *connector)
{
}

static inline void mi_sde_connector_backlight_event(struct sde_connector *c_conn,
		u32 brightness)
{
}

static inline int mi_sde_connector_get_brightness(struct sde_connector *c_conn)
{
	return 0;
}

static inline void mi_sde_connector_update_layer_state(struct drm_connector *connector,
		u32 mi_layer_type)
{
}
#endif

#endif /* _MI_SDE_CONNECTOR_H_ */
