/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_DSI_PANEL_COUNT_H_
#define _MI_DSI_PANEL_COUNT_H_

#include <linux/atomic.h>
#include <linux/types.h>

struct dsi_panel;

/* what mi_dsi_panel_state_count() records, as in the stock 5.4 module */
enum mi_panel_count_type {
	PANEL_COUNT_ACTIVE = 0,		/* value: panel on (1) or off (0) */
	PANEL_COUNT_BACKLIGHT,		/* value: backlight level */
	PANEL_COUNT_HBM,		/* value: brightness clone */
	PANEL_COUNT_FPS,		/* value: refresh rate, 0 when off */
	PANEL_COUNT_MAX,
};

enum mi_panel_count_fps {
	PANEL_COUNT_FPS_60 = 0,
	PANEL_COUNT_FPS_90,
	PANEL_COUNT_FPS_120,
	PANEL_COUNT_FPS_OTHER,		/* off, AOD, other rates: not counted */
};

#define PANEL_COUNT_FPS_NUM		PANEL_COUNT_FPS_OTHER

/*
 * Panel usage statistics, /sys/class/mi_display/disp-DSI-<n>/disp_count.
 * Times are in jiffies unless noted, as the stock module reports them;
 * userspace saves them and writes them back after a reboot.
 */
struct mi_dsi_panel_count {
	bool panel_active_count_enable;	/* panel on, being counted */
	u64 boottime;		/* seconds of the earlier boots */
	u64 bootRTCtime;	/* RTC seconds kernel_days counts from */
	u64 bootdays;
	u64 panel_active;
	atomic64_t kickoff_count;
	u64 bl_duration;
	u64 bl_level_integral;	/* sum of level * jiffies */
	u64 bl_highlevel_duration;
	u64 bl_lowlevel_duration;
	u64 hbm_duration;	/* seconds */
	u64 hbm_times;
	u64 fps_times[PANEL_COUNT_FPS_NUM];	/* seconds */

	/* the state 5.4 kept in function statics, per display */
	u64 timestamp_panel_on;
	u32 last_bl_level;
	u64 last_bl_start;
	bool hbm_enter_flag;
	bool hbm_exit_flag;
	u64 time_hbm_on;
	bool fps_first_into_flag;
	u32 fps_timing_index;
	u64 timestamp_fps;
};

#if IS_ENABLED(CONFIG_MI_DISP)
void mi_dsi_panel_count_init(struct dsi_panel *panel);
void mi_dsi_panel_state_count(struct dsi_panel *panel, int type, int value);
void mi_dsi_panel_count_kickoff(struct dsi_panel *panel);
void mi_dsi_panel_count_fps_switch(struct dsi_panel *panel, u32 fps);
ssize_t mi_dsi_panel_get_disp_count(struct dsi_panel *panel, char *buf,
		size_t size);
int mi_dsi_panel_set_disp_count(struct dsi_panel *panel, const char *buf);
#endif

#endif /* _MI_DSI_PANEL_COUNT_H_ */
