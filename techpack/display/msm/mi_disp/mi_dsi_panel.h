/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_DSI_PANEL_H_
#define _MI_DSI_PANEL_H_

#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/device.h>
#include <linux/types.h>

#include <drm/mi_disp.h>

#include "dsi_defs.h"
#include "mi_disp_feature.h"
#include "mi_dsi_panel_count.h"

struct dsi_panel;
struct dsi_panel_cmd_set;
struct mi_sde_cdev;

/* panel ids (mi,panel-id) of the taoyao L9 panels */
#define MI_PANEL_ID_L9_42_02_0A		0x4C3900420200ULL
#define MI_PANEL_ID_L9_36_02_0B		0x4C3900360200ULL

/* feature ids the stock module accepts in MI_DISP_IOCTL_GET_FEATURE */
#define MI_DISP_STOCK_FEATURE_ID_NUM	33

/* backlight changes logged after the backlight comes on */
#define BL_STATISTIC_CNT_MAX		10

enum bkl_dimming_state {
	STATE_NONE,
	STATE_DIM_BLOCK,
	STATE_DIM_RESTORE,
	STATE_ALL
};

/* Panel flag need update when panel power state changed*/
enum panel_flag_update {
	PANEL_OFF,
	PANEL_ON,
	PANEL_LP1,
	PANEL_LP2,
	PANEL_NOLP,
	PANEL_DOZE_HIGH,
	PANEL_DOZE_LOW,
	PANEL_MAX
};

enum panel_state {
	PANEL_STATE_OFF = 0,
	PANEL_STATE_ON,
	PANEL_STATE_DOZE_HIGH,
	PANEL_STATE_DOZE_LOW,
	PANEL_STATE_MAX,
};

enum brightness_mode {
	BRIGHTNESS_NORMAL_MODE,
	BRIGHTNESS_NORMAL_AOD_MODE,
	BRIGHTNESS_MODE_MAX
};

enum aod_brightness_level {
	AOD_LBM_LEVEL,
	AOD_HBM_LEVEL,
	AOD_LEVEL_MAX
};

enum local_hbm_target_brightness {
	LOCAL_HBM_TARGET_BRIGHTNESS_NONE,
	LOCAL_HBM_TARGET_BRIGHTNESS_WHITE_1000NIT,
	LOCAL_HBM_TARGET_BRIGHTNESS_WHITE_110NIT,
	LOCAL_HBM_TARGET_BRIGHTNESS_GREEN_500NIT,
	LOCAL_HBM_TARGET_BRIGHTNESS_MAX
};

/* fod sync info the vendor composer sets on the crtc (mi_fod_sync_info) */
enum mi_layer_type {
	MI_DIMLAYER_NULL = 0x0,
	MI_DIMLAYER_FOD_HBM_OVERLAY = 0x1,
	MI_DIMLAYER_FOD_ICON = 0x2,
	MI_DIMLAYER_AOD = 0x4,
	MI_DIMLAYER_FOD_ANIM = 0x8,
	MI_DIMLAYER_MAX,
};

/* local HBM D0 RGB parameters from the bootloader (SMEM item 499) */
struct lhbm_cfg {
	bool update_done;
	u8 lhbm_rgb_param[26];
};

/* VDC E9/B9 parameters from the bootloader (SMEM item 500) */
struct vdc_cfg {
	bool update_done;
	u8 vdc_param[8];
};

/* last mipi_rw request and its read back */
struct dsi_read_config {
	bool is_read;
	u32 cmds_rlen;
	u8 rbuf[256];
};

struct mi_dsi_panel_cfg {
	struct dsi_panel *dsi_panel;

	/* xiaomi panel id */
	u64 panel_id;

	/* xiaomi feature values */
	int feature_val[DISP_FEATURE_MAX];

	u32 last_bl_level;
	u32 last_no_zero_bl_level;
	int bl_statistic_cnt;

	/* esd error interrupt (mi,esd-err-irq-gpio) */
	int esd_err_irq_gpio;
	int esd_err_irq;
	u32 esd_err_irq_flags;
	bool esd_err_gpio_requested;
	bool esd_err_irq_requested;
	bool esd_err_enabled;
	ktime_t esd_err_enable_time;

	u32 doze_brightness;
	/*
	 * Some panel nolp command is different according to current doze
	 * brightness set, but sometimes doze brightness change to DOZE_TO_NORMAL
	 * before nolp. So doze_brightness_backup saves doze_brightness and only
	 * goes to DOZE_TO_NORMAL by nolp.
	 */
	u32 doze_brightness_backup;
	struct wakeup_source *doze_wakelock;
	bool doze_to_off_command_enabled;

	bool hbm_51_ctl_flag;
	int hbm_on_51_index;
	int hbm_off_51_index;
	int hbm_fod_on_51_index;
	int hbm_fod_off_51_index;
	u32 hbm_fod_bl_lvl;
	u32 hbm_bl_min_lvl;
	u32 hbm_bl_max_lvl;
	u32 hbm_brightness_flag;

	bool local_hbm_enabled;
	int local_hbm_on_1000nit_51_index;
	int local_hbm_off_to_hbm_51_index;
	int local_hbm_off_to_normal_51_index;
	int local_hbm_on_87_index;
	int local_hbm_hlpm_on_87_index;
	int local_hbm_normal_alpha_87_index;
	int local_hbm_hlpm_alpha_87_index;
	int local_hbm_dc_gain_index;
	int local_hbm_normal_dc_gain_index;
	int local_hbm_target;
	u32 doze_hbm_dbv_level;
	u32 doze_lbm_dbv_level;
	u32 fod_low_brightness_clone_threshold;
	u32 fod_low_brightness_lux_threshold;
	bool fod_low_brightness_allow;

	bool lhbm_update_flag;
	struct lhbm_cfg lhbm_cfg;
	bool update_vdc_param_enabled;
	int dsi_on_e9_index;
	int dsi_on_b9_index;
	struct vdc_cfg vdc_cfg;
	bool flatmode_update_flag;
	int flatmode_update_index;

	bool in_fod_calibration;
	u32 panel_on_dimming_delay;
	bool aod_nolp_command_enabled;
	bool timming_switch_wait_for_te;

	/* local HBM / fingerprint state */
	bool fod_hbm_layer_enabled;
	bool fod_anim_layer_enabled;
	bool last_fod_icon;
	u32 fod_ui_ready;
	int pending_lhbm_state;
	bool fod_anim_on;
	bool local_hbm_to_normal;
	/* mi_fod_sync_info of the last commit, and whether one ever came */
	u32 mi_layer_type;
	bool mi_layer_seen;

	u32 dimming_state;
	int panel_state;
	/* backlight dimming on, mi,panel-on-dimming-delay after the first frame */
	struct kthread_delayed_work dimming_work;
	struct kthread_worker *dimming_worker;

	bool aod_bl_51ctl;
	bool bl_51ctl_32bit;
	u32 aod_bl_val[AOD_LEVEL_MAX];
	int aod_hbm_51_index;
	int aod_lbm_51_index;
	bool bl_need_update;

	u32 dc_type;
	u32 dc_threshold;
	bool dc_enabled;
	bool dc_sync_te_flag;
	u32 fod_type;

	u32 brightness_clone;
	u32 real_brightness_clone;
	u32 max_brightness_clone;
	u32 thermal_max_brightness_clone;
	bool thermal_dimming;
	bool is_step_hbm;
	/* brightness<n>-clone cooling device */
	struct mi_sde_cdev *mi_cdev;

	u32 aod_exit_delay_time;
	u64 aod_enter_time;

	bool gir_enabled;
	bool aod_brightness_work_flag;

	bool nolp_set_backlight_enable;
	u32 nolp_bl_index;

	struct dsi_read_config read_cfg;

	/* HBM for the disp_count statistics (mi,panel-hbm-backlight-threshold) */
	u32 hbm_backlight_threshold;
	/* disp_count: panel usage statistics (mi_dsi_panel_count.c) */
	struct mi_dsi_panel_count count;
};

static inline bool mi_dsi_panel_is_l9(struct mi_dsi_panel_cfg *mi_cfg)
{
	return mi_cfg->panel_id == MI_PANEL_ID_L9_42_02_0A ||
		mi_cfg->panel_id == MI_PANEL_ID_L9_36_02_0B;
}

/* mi_disp internal */
int mi_dsi_panel_parse_config(struct dsi_panel *panel);
int mi_dsi_panel_tx(struct dsi_panel *panel, int type);
bool mi_dsi_panel_cmd_defined(struct dsi_panel *panel, int type);
bool is_aod_and_panel_initialized(struct dsi_panel *panel);
bool is_hbm_fod_on(struct dsi_panel *panel);
bool mi_dsi_panel_displayfeature_enabled(void);
int mi_dsi_acquire_wakelock(struct dsi_panel *panel);
int mi_dsi_release_wakelock(struct dsi_panel *panel);
int mi_dsi_panel_esd_irq_ctrl_locked(struct dsi_panel *panel, bool enable);
int mi_dsi_panel_esd_irq_ctrl(struct dsi_panel *panel, bool enable);
int mi_dsi_panel_write_mipi_reg(struct dsi_panel *panel, const char *buf);
ssize_t mi_dsi_panel_read_mipi_reg(struct dsi_panel *panel, char *buf, size_t size);
bool mi_dsi_panel_is_need_tx_cmd(u32 feature_id);
int mi_dsi_panel_set_disp_param(struct dsi_panel *panel,
		struct disp_feature_ctl *ctl);
ssize_t mi_dsi_panel_get_disp_param(struct dsi_panel *panel, char *buf,
		size_t size);
int mi_dsi_panel_set_doze_brightness(struct dsi_panel *panel,
		u32 doze_brightness);
int mi_dsi_panel_get_doze_brightness(struct dsi_panel *panel,
		u32 *doze_brightness);
int mi_dsi_panel_get_brightness(struct dsi_panel *panel, u32 *brightness);
int mi_dsi_panel_write_dsi_cmd(struct dsi_panel *panel,
		struct dsi_cmd_rw_ctl *ctl);
int mi_dsi_panel_write_dsi_cmd_set(struct dsi_panel *panel, int type);
ssize_t mi_dsi_panel_show_dsi_cmd_set_type(struct dsi_panel *panel,
		char *buf, size_t size);
int mi_dsi_panel_set_brightness_clone(struct dsi_panel *panel,
		u32 brightness_clone);
int mi_dsi_panel_get_max_brightness_clone(struct dsi_panel *panel,
		u32 *max_brightness_clone);
int mi_dsi_panel_get_feature_val(struct dsi_panel *panel,
		struct disp_feature_ctl *ctl);
int mi_dsi_panel_get_brightness_clone(struct dsi_panel *panel,
		u32 *brightness_clone);
void mi_dsi_update_micfg_flags(struct dsi_panel *panel, int power_mode);
void mi_disp_handle_lp_event(struct dsi_panel *panel, int power_mode);

#if IS_ENABLED(CONFIG_MI_DISP)
/* hooks called from dsi_panel.c, with panel_lock held unless noted */
int mi_dsi_panel_init(struct dsi_panel *panel);	/* no lock: dsi_panel_get */
void mi_dsi_panel_deinit(struct dsi_panel *panel);	/* no lock: dsi_panel_put */
int mi_dsi_panel_drv_init(struct dsi_panel *panel);
void mi_dsi_panel_drv_deinit(struct dsi_panel *panel);
bool mi_dsi_panel_backlight_set_skip(struct dsi_panel *panel, u32 bl_lvl);
void mi_dsi_panel_backlight_updated(struct dsi_panel *panel, u32 bl_lvl);
bool mi_dsi_panel_set_lp(struct dsi_panel *panel, int lp_mode, int *rc);
bool mi_dsi_panel_skip_nolp(struct dsi_panel *panel);
bool mi_dsi_panel_set_nolp(struct dsi_panel *panel, int *rc);
void mi_dsi_panel_nolp_done(struct dsi_panel *panel);
void mi_dsi_panel_sync_doze(struct dsi_panel *panel, bool high);
int mi_dsi_panel_timing_switch_type(struct dsi_panel *panel);
void mi_dsi_panel_enabled(struct dsi_panel *panel);
bool mi_dsi_panel_need_pre_doze_to_off(struct dsi_panel *panel);
void mi_dsi_panel_disabled(struct dsi_panel *panel);
void mi_dsi_panel_pre_power_off(struct dsi_panel *panel);
/* after the LP1/LP2 commands, for the disp_count statistics */
void mi_dsi_panel_lp_done(struct dsi_panel *panel);
/* take panel_lock themselves */
void mi_dsi_panel_post_enable_update(struct dsi_panel *panel);
void mi_dsi_panel_cancel_works(struct dsi_panel *panel);
#else
static inline int mi_dsi_panel_init(struct dsi_panel *panel)
{
	return 0;
}

static inline void mi_dsi_panel_deinit(struct dsi_panel *panel)
{
}

static inline int mi_dsi_panel_drv_init(struct dsi_panel *panel)
{
	return 0;
}

static inline void mi_dsi_panel_drv_deinit(struct dsi_panel *panel)
{
}

static inline bool mi_dsi_panel_backlight_set_skip(struct dsi_panel *panel,
		u32 bl_lvl)
{
	return false;
}

static inline void mi_dsi_panel_backlight_updated(struct dsi_panel *panel,
		u32 bl_lvl)
{
}

static inline bool mi_dsi_panel_set_lp(struct dsi_panel *panel, int lp_mode,
		int *rc)
{
	return false;
}

static inline bool mi_dsi_panel_skip_nolp(struct dsi_panel *panel)
{
	return false;
}

static inline bool mi_dsi_panel_set_nolp(struct dsi_panel *panel, int *rc)
{
	return false;
}

static inline void mi_dsi_panel_nolp_done(struct dsi_panel *panel)
{
}

static inline void mi_dsi_panel_sync_doze(struct dsi_panel *panel, bool high)
{
}

static inline int mi_dsi_panel_timing_switch_type(struct dsi_panel *panel)
{
	return DSI_CMD_SET_TIMING_SWITCH;
}

static inline void mi_dsi_panel_enabled(struct dsi_panel *panel)
{
}

static inline bool mi_dsi_panel_need_pre_doze_to_off(struct dsi_panel *panel)
{
	return false;
}

static inline void mi_dsi_panel_disabled(struct dsi_panel *panel)
{
}

static inline void mi_dsi_panel_pre_power_off(struct dsi_panel *panel)
{
}

static inline void mi_dsi_panel_lp_done(struct dsi_panel *panel)
{
}

static inline void mi_dsi_panel_post_enable_update(struct dsi_panel *panel)
{
}

static inline void mi_dsi_panel_cancel_works(struct dsi_panel *panel)
{
}
#endif

#endif /* _MI_DSI_PANEL_H_ */
