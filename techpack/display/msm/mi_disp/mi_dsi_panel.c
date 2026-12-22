// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 *
 * Xiaomi panel features (local HBM for the under-display fingerprint, HBM,
 * doze brightness, dimming, DC, flat mode/GIR) on the 6.12 dsi_panel.
 */

#define pr_fmt(fmt)	"mi-dsi-panel:[%s:%d] " fmt, __func__, __LINE__

#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/math.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/soc/qcom/smem.h>
#include <linux/string.h>
#include <video/mipi_display.h>

#include <drm/mi_disp.h>
#include <drm/sde_drm.h>

#include "dsi_display.h"
#include "dsi_panel.h"
#include "mi_disp_feature.h"
#include "mi_disp_lhbm_alpha.h"
#include "mi_disp_parser.h"
#include "mi_disp_print.h"
#include "mi_dsi_display.h"
#include "mi_dsi_panel.h"
#include "mi_sde_connector.h"

#define MI_TO_DSI_DISPLAY(x)	container_of(x, struct dsi_display, host)

/* SMEM items the bootloader fills from the panel OTP */
#define SMEM_SW_DISPLAY_LHBM_TABLE	499
#define SMEM_SW_DISPLAY_VDC_TABLE	500

#define MAX_SLEEP_TIME			200

extern const char *cmd_set_prop_map[DSI_CMD_SET_MAX];
extern const char *custom_cmd_set_prop_map[DSI_CUSTOM_CMD_SET_COUNT];

/* -1: auto from xiaomi.displayfeature bootarg; 0: kernel doze; 1: displayfeature HAL doze */
static int mi_displayfeature = -1;
module_param(mi_displayfeature, int, 0644);
MODULE_PARM_DESC(mi_displayfeature,
	"doze driven by the Xiaomi displayfeature HAL: -1 auto (xiaomi.displayfeature on the command line), 0 no, 1 yes");

static const char *mi_cmd_set_name(int type)
{
	if (type >= 0 && type < DSI_CMD_SET_MAX)
		return cmd_set_prop_map[type];
	if (type >= DSI_CUSTOM_CMD_SET_START_IDX && type < DSI_CUSTOM_CMD_SET_MAX)
		return custom_cmd_set_prop_map[type - DSI_CUSTOM_CMD_SET_START_IDX];
	return "unknown";
}

bool mi_dsi_panel_displayfeature_enabled(void)
{
	static const char key[] = "xiaomi.displayfeature";
	const size_t key_len = sizeof(key) - 1;
	static int enabled = -1;
	struct device_node *np;
	const char *bootargs = NULL;

	if (mi_displayfeature >= 0)
		return mi_displayfeature;

	if (enabled < 0) {
		int found = 0;

		np = of_find_node_by_path("/chosen");
		if (np) {
			if (!of_property_read_string(np, "bootargs", &bootargs) &&
			    bootargs) {
				const char *p = bootargs;

				while (*p) {
					const char *tok;
					size_t tok_len;

					while (*p == ' ' || *p == '\t' ||
					       *p == '\n' || *p == '\r')
						p++;
					if (!*p)
						break;

					tok = p;
					while (*p && *p != ' ' && *p != '\t' &&
					       *p != '\n' && *p != '\r')
						p++;
					tok_len = p - tok;

					if (tok_len == key_len &&
					    !strncmp(tok, key, key_len)) {
						found = 1;
					} else if (tok_len > key_len &&
						   !strncmp(tok, key, key_len) &&
						   tok[key_len] == '=') {
						if (tok_len == key_len + 2 &&
						    (tok[key_len + 1] == '1' ||
						     tok[key_len + 1] == 'y' ||
						     tok[key_len + 1] == 'Y'))
							found = 1;
						else
							found = 0;
					}
				}
			}
			of_node_put(np);
		}
		enabled = found;
		DISP_INFO("xiaomi.displayfeature %s\n", found ? "set" : "not set");
	}

	return enabled;
}

/* doze is driven by the displayfeature HAL rather than by the kernel */
static bool mi_dsi_panel_hal_doze(struct dsi_panel *panel)
{
	return panel->mi_cfg && panel->mi_cfg->panel_id &&
		mi_dsi_panel_displayfeature_enabled();
}

static struct dsi_panel_cmd_set *mi_dsi_mode_cmd_set(struct dsi_display_mode *mode,
		int type)
{
	int idx = dsi_cmd_type_to_index(type);

	if (!mode || !mode->priv_info || idx < 0 || idx >= DSI_CMD_SET_TOTAL_SIZE)
		return NULL;

	return &mode->priv_info->cmd_sets[idx];
}

static struct dsi_panel_cmd_set *mi_dsi_cur_cmd_set(struct dsi_panel *panel, int type)
{
	return mi_dsi_mode_cmd_set(panel->cur_mode, type);
}

bool mi_dsi_panel_cmd_defined(struct dsi_panel *panel, int type)
{
	struct dsi_panel_cmd_set *set = mi_dsi_cur_cmd_set(panel, type);

	return set && set->count && set->cmds;
}

/* tx_buf of command @index of @set if it writes register @reg with @len bytes */
static u8 *mi_dsi_cmd_payload(struct dsi_panel_cmd_set *set, int index, u8 reg,
		size_t len)
{
	u8 *tx_buf;

	if (!set || !set->cmds || index < 0 || index >= set->count)
		return NULL;

	tx_buf = (u8 *)set->cmds[index].msg.tx_buf;
	if (!tx_buf || set->cmds[index].msg.tx_len < len || tx_buf[0] != reg)
		return NULL;

	return tx_buf;
}

static void mi_dsi_cmd_set_dma_sched(struct dsi_panel_cmd_set *set)
{
	u32 i;

	if (!set || !set->cmds)
		return;

	for (i = 0; i < set->count; i++)
		set->cmds[i].msg.flags |= MIPI_DSI_MSG_CMD_DMA_SCHED;
}

int mi_dsi_panel_tx(struct dsi_panel *panel, int type)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!panel->cur_mode)
		return -EINVAL;

	/* commands that must land between frames are scheduled on the TE */
	if (mi_cfg) {
		switch (type) {
		case DSI_CUSTOM_CMD_SET_MI_FLAT_MODE_ON:
		case DSI_CUSTOM_CMD_SET_MI_FLAT_MODE_OFF:
			mi_dsi_cmd_set_dma_sched(mi_dsi_cur_cmd_set(panel, type));
			break;
		case DSI_CUSTOM_CMD_SET_MI_DC_ON:
		case DSI_CUSTOM_CMD_SET_MI_DC_OFF:
			if (mi_cfg->dc_sync_te_flag)
				mi_dsi_cmd_set_dma_sched(mi_dsi_cur_cmd_set(panel, type));
			break;
		default:
			break;
		}
	}

	return dsi_panel_tx_cmd_set(panel, (enum dsi_cmd_set_type)type, false);
}

static int mi_dsi_panel_dcs_set_bl(struct dsi_panel *panel, u32 bl_lvl)
{
	struct mipi_dsi_device *dsi = &panel->mipi_device;
	unsigned long mode_flags = dsi->mode_flags;
	int rc;

	if (panel->bl_config.lp_mode)
		dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	if (panel->bl_config.bl_inverted_dbv)
		bl_lvl = (((bl_lvl & 0xff) << 8) | (bl_lvl >> 8));

	rc = mipi_dsi_dcs_set_display_brightness(dsi, (u16)bl_lvl);
	if (rc < 0)
		DISP_ERROR("[%s] failed to set backlight %u, rc=%d\n",
				panel->type, bl_lvl, rc);

	dsi->mode_flags = mode_flags;

	return rc < 0 ? rc : 0;
}

bool is_aod_and_panel_initialized(struct dsi_panel *panel)
{
	return (panel->power_mode == SDE_MODE_DPMS_LP1 ||
		panel->power_mode == SDE_MODE_DPMS_LP2) &&
		dsi_panel_initialized(panel);
}

bool is_hbm_fod_on(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int lhbm;

	if (!mi_cfg)
		return false;

	lhbm = mi_cfg->feature_val[DISP_FEATURE_LOCAL_HBM];

	return mi_cfg->feature_val[DISP_FEATURE_HBM_FOD] == FEATURE_ON ||
		lhbm == LOCAL_HBM_NORMAL_WHITE_1000NIT ||
		lhbm == LOCAL_HBM_NORMAL_WHITE_110NIT ||
		lhbm == LOCAL_HBM_HLPM_WHITE_1000NIT ||
		lhbm == LOCAL_HBM_HLPM_WHITE_110NIT;
}

int mi_dsi_acquire_wakelock(struct dsi_panel *panel)
{
	if (!panel || !panel->mi_cfg)
		return -EINVAL;

	if (panel->mi_cfg->doze_wakelock)
		__pm_stay_awake(panel->mi_cfg->doze_wakelock);

	return 0;
}

int mi_dsi_release_wakelock(struct dsi_panel *panel)
{
	if (!panel || !panel->mi_cfg)
		return -EINVAL;

	if (panel->mi_cfg->doze_wakelock)
		__pm_relax(panel->mi_cfg->doze_wakelock);

	return 0;
}

/* ------------------------------------------------------------------------ */
/* init                                                                     */
/* ------------------------------------------------------------------------ */

static void mi_dsi_panel_dimming_work_handler(struct kthread_work *work)
{
	struct mi_dsi_panel_cfg *mi_cfg = container_of(work,
			struct mi_dsi_panel_cfg, dimming_work.work);
	struct dsi_panel *panel = mi_cfg->dsi_panel;
	struct disp_feature_ctl ctl;

	memset(&ctl, 0, sizeof(ctl));
	ctl.feature_id = DISP_FEATURE_DIMMING;
	ctl.feature_val = FEATURE_ON;

	DISP_INFO("set backlight dimming on\n");
	mi_dsi_acquire_wakelock(panel);
	mi_dsi_panel_set_disp_param(panel, &ctl);
	mi_dsi_release_wakelock(panel);
}

/*
 * Physical size of the L9 panels: stock DTBOs encode 683 x 1517 in 0.1 mm
 * units because Xiaomi's proprietary display stack (xiaomi.displayfeature)
 * divides DRM width_mm/height_mm by 10 in userspace, whereas AOSP HWC uses
 * whole millimetres (68 x 152 mm -> ~402 DPI) directly. Normalise whichever
 * unit the active DT provides to match the active userspace stack.
 */
static void mi_dsi_panel_fixup_phy_size(struct dsi_panel *panel)
{
	struct dsi_panel_phy_props *props = &panel->phy_props;

	if (!mi_dsi_panel_is_l9(panel->mi_cfg))
		return;

	if (mi_dsi_panel_displayfeature_enabled()) {
		if (props->panel_width_mm && props->panel_width_mm <= 200 &&
		    props->panel_height_mm && props->panel_height_mm <= 200) {
			props->panel_width_mm *= 10;
			props->panel_height_mm *= 10;
		}
		return;
	}

	if (props->panel_width_mm > 200 && props->panel_height_mm > 200) {
		props->panel_width_mm = DIV_ROUND_CLOSEST(props->panel_width_mm, 10);
		props->panel_height_mm = DIV_ROUND_CLOSEST(props->panel_height_mm, 10);
	}
	DISP_INFO("%s physical size %ux%u mm\n", panel->name,
			props->panel_width_mm, props->panel_height_mm);
}

int mi_dsi_panel_init(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg;

	if (!panel)
		return -EINVAL;

	mi_cfg = kzalloc(sizeof(*mi_cfg), GFP_KERNEL);
	if (!mi_cfg)
		return -ENOMEM;

	mi_cfg->dsi_panel = panel;
	kthread_init_delayed_work(&mi_cfg->dimming_work,
			mi_dsi_panel_dimming_work_handler);
	panel->mi_cfg = mi_cfg;

	mi_dsi_panel_parse_config(panel);
	mi_dsi_panel_fixup_phy_size(panel);
	mi_dsi_panel_count_init(panel);

	mi_cfg->doze_wakelock = wakeup_source_register(NULL, "doze_wakelock");
	if (!mi_cfg->doze_wakelock)
		DISP_ERROR("doze_wakelock wake_source register failed\n");

	return 0;
}

void mi_dsi_panel_deinit(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg;

	if (!panel || !panel->mi_cfg)
		return;

	mi_cfg = panel->mi_cfg;
	mi_dsi_panel_cancel_works(panel);
	if (mi_cfg->doze_wakelock)
		wakeup_source_unregister(mi_cfg->doze_wakelock);

	panel->mi_cfg = NULL;
	kfree(mi_cfg);
}

void mi_dsi_panel_cancel_works(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg;

	if (!panel || !panel->mi_cfg)
		return;

	mi_cfg = panel->mi_cfg;
	if (mi_cfg->dimming_worker) {
		kthread_cancel_delayed_work_sync(&mi_cfg->dimming_work);
		mi_cfg->dimming_worker = NULL;
		/* the work stays bound to the old worker until re-initialized */
		kthread_init_delayed_work(&mi_cfg->dimming_work,
				mi_dsi_panel_dimming_work_handler);
	}
}

int mi_dsi_panel_drv_init(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int rc;

	if (!mi_cfg || !gpio_is_valid(mi_cfg->esd_err_irq_gpio))
		return 0;

	rc = gpio_request(mi_cfg->esd_err_irq_gpio, "esd_err_irq_gpio");
	if (rc) {
		DISP_ERROR("failed to request esd irq gpio %d, rc=%d\n",
				mi_cfg->esd_err_irq_gpio, rc);
		return 0;
	}
	mi_cfg->esd_err_gpio_requested = true;

	gpio_direction_input(mi_cfg->esd_err_irq_gpio);
	mi_cfg->esd_err_irq = gpio_to_irq(mi_cfg->esd_err_irq_gpio);
	if (mi_cfg->esd_err_irq < 0) {
		DISP_ERROR("no irq for esd gpio %d, rc=%d\n",
				mi_cfg->esd_err_irq_gpio, mi_cfg->esd_err_irq);
		mi_cfg->esd_err_irq = 0;
	}

	return 0;
}

void mi_dsi_panel_drv_deinit(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg || !mi_cfg->esd_err_gpio_requested)
		return;

	gpio_free(mi_cfg->esd_err_irq_gpio);
	mi_cfg->esd_err_gpio_requested = false;
	mi_cfg->esd_err_irq = 0;
}

/* ------------------------------------------------------------------------ */
/* esd error interrupt                                                      */
/* ------------------------------------------------------------------------ */

int mi_dsi_panel_esd_irq_ctrl_locked(struct dsi_panel *panel, bool enable)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg || !mi_cfg->esd_err_irq_requested)
		return 0;

	if (enable) {
		if (!panel->panel_initialized) {
			DISP_ERROR("Panel not ready!\n");
			return -EINVAL;
		}
		if (!mi_cfg->esd_err_enabled) {
			/* an edge latched while it was off is filtered by the handler */
			mi_cfg->esd_err_enable_time = ktime_get();
			enable_irq_wake(mi_cfg->esd_err_irq);
			enable_irq(mi_cfg->esd_err_irq);
			mi_cfg->esd_err_enabled = true;
			DISP_INFO("%s panel esd irq is enable\n", panel->type);
		}
	} else if (mi_cfg->esd_err_enabled) {
		disable_irq_wake(mi_cfg->esd_err_irq);
		disable_irq_nosync(mi_cfg->esd_err_irq);
		mi_cfg->esd_err_enabled = false;
		DISP_INFO("%s panel esd irq is disable\n", panel->type);
	}

	return 0;
}

int mi_dsi_panel_esd_irq_ctrl(struct dsi_panel *panel, bool enable)
{
	int ret;

	if (!panel)
		return -EINVAL;

	mutex_lock(&panel->panel_lock);
	ret = mi_dsi_panel_esd_irq_ctrl_locked(panel, enable);
	mutex_unlock(&panel->panel_lock);

	return ret;
}

/* ------------------------------------------------------------------------ */
/* command payload updates                                                  */
/* ------------------------------------------------------------------------ */

static int mi_dsi_update_51reg_index(struct mi_dsi_panel_cfg *mi_cfg, int type)
{
	switch (type) {
	case DSI_CUSTOM_CMD_SET_MI_HBM_ON:
		return mi_cfg->hbm_on_51_index;
	case DSI_CUSTOM_CMD_SET_MI_HBM_OFF:
		return mi_cfg->hbm_off_51_index;
	case DSI_CUSTOM_CMD_SET_MI_HBM_FOD_ON:
		return mi_cfg->hbm_fod_on_51_index;
	case DSI_CUSTOM_CMD_SET_MI_HBM_FOD_OFF:
		return mi_cfg->hbm_fod_off_51_index;
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_1000NIT:
		return mi_cfg->local_hbm_on_1000nit_51_index;
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_HBM:
		return mi_cfg->local_hbm_off_to_hbm_51_index;
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_NORMAL:
		return mi_cfg->local_hbm_off_to_normal_51_index;
	case DSI_CUSTOM_CMD_SET_DOZE_HBM:
		return mi_cfg->aod_hbm_51_index;
	case DSI_CUSTOM_CMD_SET_DOZE_LBM:
		return mi_cfg->aod_lbm_51_index;
	default:
		return -1;
	}
}

/* writes @bl_lvl into the 0x51 command of @type */
static int mi_dsi_update_hbm_cmd_51reg(struct dsi_panel *panel, int type, u32 bl_lvl)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int index = mi_dsi_update_51reg_index(mi_cfg, type);
	u8 *tx_buf;

	if (index < 0) {
		DISP_DEBUG("%s panel cmd[%s] 0x51 update not supported\n",
				panel->type, mi_cmd_set_name(type));
		return 0;
	}

	tx_buf = mi_dsi_cmd_payload(mi_dsi_cur_cmd_set(panel, type), index,
			MIPI_DCS_SET_DISPLAY_BRIGHTNESS, 3);
	if (!tx_buf) {
		DISP_ERROR("%s panel cmd[%s] 0x51 index(%d) error\n",
				panel->type, mi_cmd_set_name(type), index);
		return -EINVAL;
	}

	DISP_DEBUG("cmd[%s], bl_lvl=%u\n", mi_cmd_set_name(type), bl_lvl);
	tx_buf[1] = (bl_lvl >> 8) & 0x0f;
	tx_buf[2] = bl_lvl & 0xff;

	return 0;
}

/* local HBM AA alpha (0x87) for the L9 panels, from the DBV level */
static int mi_dsi_update_lhbm_cmd_87reg(struct dsi_panel *panel, int type, u32 bl_lvl)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	const u16 *alpha;
	u8 *tx_buf;
	int index;

	switch (type) {
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_1000NIT:
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_110NIT:
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_GREEN_500NIT:
		index = mi_cfg->local_hbm_normal_alpha_87_index;
		break;
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_HLPM_WHITE_110NIT:
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_HLPM_WHITE_1000NIT:
		index = mi_cfg->local_hbm_hlpm_alpha_87_index;
		break;
	default:
		DISP_ERROR("%s panel wrong cmd type!\n", panel->type);
		return -EINVAL;
	}

	if (mi_cfg->panel_id == MI_PANEL_ID_L9_42_02_0A)
		alpha = mi_lhbm_alpha_4c3942;
	else if (mi_cfg->panel_id == MI_PANEL_ID_L9_36_02_0B)
		alpha = mi_lhbm_alpha_4c3936;
	else
		alpha = NULL;

	if (index < 0 || !alpha) {
		DISP_DEBUG("%s panel cmd[%s] alpha update not supported\n",
				panel->type, mi_cmd_set_name(type));
		return 0;
	}

	tx_buf = mi_dsi_cmd_payload(mi_dsi_cur_cmd_set(panel, type), index, 0x87, 3);
	if (!tx_buf) {
		DISP_ERROR("%s panel aa cmd[%s] 0x87 index(%d) error\n",
				panel->type, mi_cmd_set_name(type), index);
		return -EINVAL;
	}

	if (bl_lvl >= MI_LHBM_ALPHA_LEVELS)
		bl_lvl = MI_LHBM_ALPHA_LEVELS - 1;

	tx_buf[1] = (alpha[bl_lvl] >> 8) & 0xff;
	tx_buf[2] = alpha[bl_lvl] & 0xff;
	DISP_DEBUG("cmd[%s], bl_lvl=%u, alpha 0x%02x 0x%02x\n",
			mi_cmd_set_name(type), bl_lvl, tx_buf[1], tx_buf[2]);

	return 0;
}

/* local HBM 110 nit RGB gains (0xD0), with or without GIR */
static int mi_dsi_update_lhbm_110nit_D0reg(struct dsi_panel *panel, int type)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	const u8 *rgb = mi_cfg->lhbm_cfg.lhbm_rgb_param;
	u8 *tx_buf;
	int index;

	switch (type) {
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_110NIT:
		index = mi_cfg->local_hbm_on_87_index - 3;
		break;
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_HLPM_WHITE_110NIT:
		index = mi_cfg->local_hbm_hlpm_on_87_index - 3;
		break;
	default:
		DISP_ERROR("%s panel wrong cmd type!\n", panel->type);
		return -EINVAL;
	}

	if (index < 0 || !mi_cfg->lhbm_cfg.update_done)
		return 0;

	/* When aod on, gir should be set to off */
	if (is_aod_and_panel_initialized(panel))
		mi_cfg->gir_enabled = false;

	tx_buf = mi_dsi_cmd_payload(mi_dsi_cur_cmd_set(panel, type), index, 0xD0, 7);
	if (!tx_buf) {
		DISP_ERROR("%s panel lhbm 110nit cmd[%s] 0xD0 index(%d) error\n",
				panel->type, mi_cmd_set_name(type), index);
		return -EINVAL;
	}

	if (mi_cfg->gir_enabled) {
		tx_buf[1] = rgb[8];
		tx_buf[2] = rgb[9];
		tx_buf[3] = rgb[12];
		tx_buf[4] = rgb[13];
		tx_buf[5] = rgb[16];
		tx_buf[6] = rgb[17];
	} else {
		tx_buf[1] = rgb[6];
		tx_buf[2] = rgb[7];
		tx_buf[3] = rgb[10];
		tx_buf[4] = rgb[11];
		tx_buf[5] = rgb[14];
		tx_buf[6] = rgb[15];
	}

	DISP_INFO("lhbm 110nit gir %d rgb 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x 0x%02x\n",
			mi_cfg->gir_enabled, tx_buf[1], tx_buf[2], tx_buf[3],
			tx_buf[4], tx_buf[5], tx_buf[6]);

	return 0;
}

/* register of the local HBM DC gain writes follows GIR on the 36-02-0b panel */
static int mi_dsi_update_lhbm_dc_gain(struct dsi_panel *panel, int type)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	struct dsi_panel_cmd_set *set;
	int index, i;
	u8 *tx_buf;

	if (mi_cfg->panel_id != MI_PANEL_ID_L9_36_02_0B)
		return 0;

	switch (type) {
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_1000NIT:
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_110NIT:
		index = mi_cfg->local_hbm_dc_gain_index;
		break;
	case DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_NORMAL:
		index = mi_cfg->local_hbm_normal_dc_gain_index;
		break;
	default:
		return -EINVAL;
	}

	set = mi_dsi_cur_cmd_set(panel, type);
	if (index < 0 || !set || !set->cmds || index + 4 >= set->count)
		return 0;

	for (i = 0; i <= 4; i += 2) {
		tx_buf = (u8 *)set->cmds[index + i].msg.tx_buf;
		if (tx_buf && set->cmds[index + i].msg.tx_len)
			tx_buf[0] = mi_cfg->gir_enabled ? 0xE1 : 0xD2;
	}

	DISP_INFO("lhbm dc gain register 0x%02x\n", mi_cfg->gir_enabled ? 0xE1 : 0xD2);

	return 0;
}

static void mi_dsi_update_hbm51reg_in_aod(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!is_aod_and_panel_initialized(panel))
		return;

	switch (mi_cfg->doze_brightness) {
	case DOZE_BRIGHTNESS_HBM:
		mi_dsi_update_hbm_cmd_51reg(panel,
				DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_1000NIT,
				mi_cfg->doze_hbm_dbv_level);
		break;
	case DOZE_BRIGHTNESS_LBM:
		mi_dsi_update_hbm_cmd_51reg(panel,
				DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_1000NIT,
				mi_cfg->doze_lbm_dbv_level);
		break;
	default:
		break;
	}
}

/* the AOD level lives in the 3rd/4th parameter of a 4 byte 0x51 on these panels */
static int mi_dsi_panel_set_aod_brightness(struct dsi_panel *panel,
		u16 brightness, int mode)
{
	struct mipi_dsi_device *dsi = &panel->mipi_device;
	unsigned long mode_flags = dsi->mode_flags;
	u8 payload[4] = {0, 0, 0, 0};
	u16 normal_bl;
	size_t param_num;
	ssize_t ret;

	if (mode == BRIGHTNESS_NORMAL_MODE) {
		if (panel->power_mode != SDE_MODE_DPMS_LP1)
			return 0;
		payload[0] = brightness >> 8;
		payload[1] = brightness & 0xff;
		param_num = 2;
	} else {
		normal_bl = (u16)panel->mi_cfg->last_bl_level;
		payload[0] = normal_bl >> 8;
		payload[1] = normal_bl & 0xff;
		payload[2] = brightness >> 8;
		payload[3] = brightness & 0xff;
		param_num = 4;
	}

	if (panel->power_mode == SDE_MODE_DPMS_OFF) {
		DISP_ERROR("skip set aod backlight due to panel is off\n");
		return 0;
	}

	if (panel->bl_config.lp_mode)
		dsi->mode_flags |= MIPI_DSI_MODE_LPM;

	ret = mipi_dsi_dcs_write(dsi, MIPI_DCS_SET_DISPLAY_BRIGHTNESS, payload,
			param_num);

	dsi->mode_flags = mode_flags;

	if (ret < 0) {
		DISP_ERROR("%s panel failed to update aod backlight:%u, rc=%zd\n",
				panel->type, brightness, ret);
		return ret;
	}

	return 0;
}

static void mi_dsi_update_backlight_in_aod(struct dsi_panel *panel,
		bool restore_backlight)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	u32 bl_lvl;

	if (restore_backlight) {
		bl_lvl = mi_cfg->last_bl_level;
		DISP_INFO("%s restore normal bl_lvl=%u\n", __func__, bl_lvl);
		mi_dsi_panel_dcs_set_bl(panel, bl_lvl);
		return;
	}

	switch (mi_cfg->doze_brightness_backup) {
	case DOZE_BRIGHTNESS_HBM:
		bl_lvl = mi_cfg->doze_hbm_dbv_level;
		break;
	case DOZE_BRIGHTNESS_LBM:
		bl_lvl = mi_cfg->doze_lbm_dbv_level;
		break;
	default:
		return;
	}

	DISP_INFO("%s aod bl_lvl=%u\n", __func__, bl_lvl);
	if (mi_cfg->aod_bl_51ctl && mi_cfg->bl_51ctl_32bit)
		mi_dsi_panel_set_aod_brightness(panel, bl_lvl,
				BRIGHTNESS_NORMAL_AOD_MODE);
	else
		mi_dsi_panel_dcs_set_bl(panel, bl_lvl);
}

static void mi_dsi_panel_restore_doze_brightness(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int type;

	if (mi_cfg->doze_brightness == DOZE_BRIGHTNESS_HBM)
		type = DSI_CUSTOM_CMD_SET_DOZE_HBM;
	else if (mi_cfg->doze_brightness == DOZE_BRIGHTNESS_LBM)
		type = DSI_CUSTOM_CMD_SET_DOZE_LBM;
	else
		return;

	mi_dsi_update_hbm_cmd_51reg(panel, type, mi_cfg->last_no_zero_bl_level);
	if (mi_dsi_panel_tx(panel, type))
		DISP_ERROR("[%s] failed to send %s\n", panel->name, mi_cmd_set_name(type));
	mi_cfg->dimming_state = STATE_DIM_BLOCK;

	DISP_UTC_INFO("%s panel restore doze brightness to %s\n",
			panel->type, get_doze_brightness_name(mi_cfg->doze_brightness));
}

static int mi_dsi_panel_nolp(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int type;
	int rc;

	switch (mi_cfg->doze_brightness_backup) {
	case DOZE_BRIGHTNESS_HBM:
		type = DSI_CUSTOM_CMD_SET_DOZE_HBM_NOLP;
		break;
	case DOZE_BRIGHTNESS_LBM:
		type = DSI_CUSTOM_CMD_SET_DOZE_LBM_NOLP;
		break;
	default:
		DISP_INFO("skip nolp, doze_brightness_backup=%u\n",
				mi_cfg->doze_brightness_backup);
		return 0;
	}

	rc = mi_dsi_panel_tx(panel, type);
	if (rc)
		DISP_ERROR("[%s] failed to send %s, rc=%d\n", panel->name,
				mi_cmd_set_name(type), rc);
	mi_cfg->doze_brightness_backup = DOZE_TO_NORMAL;

	return rc;
}

static void mi_dsi_panel_nolp_set_backlight(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	struct dsi_panel_cmd_set *set = mi_dsi_cur_cmd_set(panel, DSI_CMD_SET_NOLP);
	u8 *tx_buf;

	if (!set || !set->cmds || mi_cfg->nolp_bl_index >= set->count)
		return;

	tx_buf = (u8 *)set->cmds[mi_cfg->nolp_bl_index].msg.tx_buf;
	if (!tx_buf || set->cmds[mi_cfg->nolp_bl_index].msg.tx_len < 3)
		return;

	tx_buf[1] = (mi_cfg->last_bl_level >> 8) & 0x0f;
	tx_buf[2] = mi_cfg->last_bl_level & 0xff;
}

static void mi_dsi_dc_mode_enable(struct dsi_panel *panel, bool enable)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (mi_cfg->dc_sync_te_flag) {
		DISP_INFO("DC need sync te, skip set dc to panel directly\n");
		return;
	}

	if (mi_cfg->dc_type == 0)
		mi_dsi_panel_tx(panel, enable ? DSI_CUSTOM_CMD_SET_MI_DC_ON :
				DSI_CUSTOM_CMD_SET_MI_DC_OFF);
}

/* ------------------------------------------------------------------------ */
/* backlight                                                                */
/* ------------------------------------------------------------------------ */

static void mi_dsi_panel_queue_dimming(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	struct dsi_display *display;
	struct disp_display *dd_ptr;

	if (!panel->host ||
	    !mi_dsi_panel_cmd_defined(panel, DSI_CUSTOM_CMD_SET_MI_DIMMINGON))
		return;

	display = MI_TO_DSI_DISPLAY(panel->host);
	dd_ptr = mi_get_disp_display(mi_get_disp_id(display));
	if (!dd_ptr || !dd_ptr->worker)
		return;

	mi_cfg->dimming_worker = dd_ptr->worker;
	kthread_mod_delayed_work(dd_ptr->worker, &mi_cfg->dimming_work,
			msecs_to_jiffies(mi_cfg->panel_on_dimming_delay));
}

static void mi_dsi_panel_update_last_bl_level(struct dsi_panel *panel, u32 brightness)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if ((mi_cfg->last_bl_level == 0 || mi_cfg->dimming_state == STATE_DIM_RESTORE) &&
	    brightness > 0 && !is_hbm_fod_on(panel)) {
		mi_dsi_panel_queue_dimming(panel);

		if (mi_cfg->dimming_state == STATE_DIM_RESTORE)
			mi_cfg->dimming_state = STATE_NONE;
	}

	mi_cfg->last_bl_level = brightness;
	if (brightness)
		mi_cfg->last_no_zero_bl_level = brightness;
}

static void mi_dsi_panel_update_dc_status(struct dsi_panel *panel, u32 brightness)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (mi_cfg->fod_type == 0)
		return;

	if (brightness > 0 && mi_cfg->last_bl_level == 0 && mi_cfg->dc_type) {
		DISP_INFO("%s panel CRC off\n", panel->type);
		mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_CRC_OFF);
	}

	if (brightness == 0 && mi_cfg->dc_type) {
		DISP_INFO("%s panel DC off\n", panel->type);
		mi_cfg->feature_val[DISP_FEATURE_DC] = FEATURE_OFF;
	}
}

bool mi_dsi_panel_backlight_set_skip(struct dsi_panel *panel, u32 bl_lvl)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg)
		return false;

	/* Record all requested backlight transitions */
	mi_dsi_panel_state_count(panel, PANEL_COUNT_BACKLIGHT, bl_lvl);

	if (mi_cfg->in_fod_calibration ||
	    mi_cfg->feature_val[DISP_FEATURE_HBM_FOD] == FEATURE_ON) {
		DISP_DEBUG("%s panel skip set backlight %u due to fod hbm or fod calibration\n",
				panel->type, bl_lvl);
		goto skip;
	}

	if (mi_cfg->feature_val[DISP_FEATURE_DC] == FEATURE_ON && mi_cfg->dc_type &&
	    bl_lvl && bl_lvl < mi_cfg->dc_threshold &&
	    !(mi_cfg->hbm_brightness_flag &&
	      mi_cfg->brightness_clone > mi_cfg->max_brightness_clone / 2)) {
		DISP_DEBUG("%s panel skip set backlight %u due to DC on\n",
				panel->type, bl_lvl);
		goto skip;
	}

	/* in AOD the 4 byte 0x51 of the doze commands owns the brightness */
	if (mi_cfg->aod_bl_51ctl && panel->power_mode == SDE_MODE_DPMS_LP1) {
		DISP_DEBUG("%s panel skip set backlight %u due to display is lp1 state\n",
				panel->type, bl_lvl);
		mi_cfg->bl_need_update = true;
		return true;
	}

	return false;

skip:
	mi_dsi_panel_update_last_bl_level(panel, bl_lvl);
	return true;
}

/*
 * As msm-5.4's mi_dsi_backlight_logging(): log every change to 0 and the
 * first BL_STATISTIC_CNT_MAX changes after the backlight comes on.
 */
static void mi_dsi_backlight_logging(struct dsi_panel *panel, u32 bl_lvl)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg->last_bl_level && bl_lvl)
		mi_cfg->bl_statistic_cnt = BL_STATISTIC_CNT_MAX;

	if ((mi_cfg->bl_statistic_cnt <= 0 && bl_lvl) ||
	    (mi_cfg->bl_statistic_cnt > 0 && mi_cfg->last_bl_level == bl_lvl))
		return;

	if (mi_cfg->bl_statistic_cnt > 0)
		mi_cfg->bl_statistic_cnt--;

	DISP_DEBUG("%s set backlight from %u to %u\n", panel->type,
			mi_cfg->last_bl_level, bl_lvl);
}

void mi_dsi_panel_backlight_updated(struct dsi_panel *panel, u32 bl_lvl)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg)
		return;

	mi_dsi_backlight_logging(panel, bl_lvl);
	mi_cfg->bl_need_update = false;
	mi_dsi_panel_update_dc_status(panel, bl_lvl);
	mi_dsi_panel_update_last_bl_level(panel, bl_lvl);
}

/* ------------------------------------------------------------------------ */
/* power state                                                              */
/* ------------------------------------------------------------------------ */

void mi_dsi_update_micfg_flags(struct dsi_panel *panel, int power_mode)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg)
		return;

	switch (power_mode) {
	case PANEL_OFF:
		mi_cfg->in_fod_calibration = false;
		mi_cfg->fod_hbm_layer_enabled = false;
		mi_cfg->fod_anim_layer_enabled = false;
		mi_cfg->last_fod_icon = false;
		mi_cfg->fod_ui_ready = 0;
		mi_cfg->dimming_state = STATE_NONE;
		mi_cfg->panel_state = PANEL_STATE_OFF;
		mi_cfg->local_hbm_to_normal = false;
		mi_cfg->feature_val[DISP_FEATURE_COLOR_INVERT] = FEATURE_OFF;
		mi_cfg->fod_anim_on = false;
		mi_cfg->feature_val[DISP_FEATURE_HBM] = FEATURE_OFF;
		mi_cfg->feature_val[DISP_FEATURE_LOCAL_HBM] = LOCAL_HBM_OFF_TO_NORMAL;
		break;
	case PANEL_ON:
		mi_cfg->in_fod_calibration = false;
		mi_cfg->fod_hbm_layer_enabled = false;
		mi_cfg->fod_anim_layer_enabled = false;
		mi_cfg->dimming_state = STATE_NONE;
		mi_cfg->panel_state = PANEL_STATE_ON;
		mi_cfg->local_hbm_to_normal = false;
		mi_cfg->fod_anim_on = false;
		break;
	case PANEL_NOLP:
		mi_cfg->dimming_state = STATE_DIM_RESTORE;
		mi_cfg->panel_state = PANEL_STATE_ON;
		break;
	case PANEL_DOZE_HIGH:
		mi_cfg->dimming_state = STATE_DIM_BLOCK;
		mi_cfg->panel_state = PANEL_STATE_DOZE_HIGH;
		break;
	case PANEL_DOZE_LOW:
		mi_cfg->dimming_state = STATE_DIM_BLOCK;
		mi_cfg->panel_state = PANEL_STATE_DOZE_LOW;
		break;
	default:
		break;
	}
}

void mi_disp_handle_lp_event(struct dsi_panel *panel, int power_mode)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	u64 jiffies_time, diff_time = 0;

	if (!mi_cfg || !mi_cfg->aod_exit_delay_time)
		return;

	switch (power_mode) {
	case SDE_MODE_DPMS_LP1:
		if (panel->power_mode != SDE_MODE_DPMS_LP1 &&
		    panel->power_mode != SDE_MODE_DPMS_LP2)
			mi_cfg->aod_enter_time = get_jiffies_64();
		break;
	case SDE_MODE_DPMS_ON:
		jiffies_time = get_jiffies_64();
		if (time_after64(jiffies_time, mi_cfg->aod_enter_time))
			diff_time = jiffies_to_msecs(jiffies_time - mi_cfg->aod_enter_time);
		if (diff_time < mi_cfg->aod_exit_delay_time &&
		    mi_cfg->aod_exit_delay_time < MAX_SLEEP_TIME)
			msleep(mi_cfg->aod_exit_delay_time);
		break;
	case SDE_MODE_DPMS_OFF:
		mi_cfg->aod_enter_time = 0;
		break;
	default:
		break;
	}
}

bool mi_dsi_panel_set_lp(struct dsi_panel *panel, int lp_mode, int *rc)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_dsi_panel_hal_doze(panel))
		return false;

	if (lp_mode == SDE_MODE_DPMS_LP1) {
		if (mi_cfg->aod_bl_51ctl && panel->power_mode == SDE_MODE_DPMS_LP2) {
			mi_disp_handle_lp_event(panel, SDE_MODE_DPMS_LP1);
			DISP_UTC_INFO("LP2 status, doesn't switch aod status\n");
			*rc = 0;
		} else {
			*rc = mi_dsi_panel_tx(panel, DSI_CMD_SET_LP1);
			if (*rc)
				DSI_ERR("[%s] failed to send DSI_CMD_SET_LP1 cmd, rc=%d\n",
						panel->name, *rc);
			else
				mi_disp_handle_lp_event(panel, SDE_MODE_DPMS_LP1);
		}
		DISP_UTC_INFO("%s panel: DSI_CMD_SET_LP1\n", panel->type);
	} else {
		*rc = mi_dsi_panel_tx(panel, DSI_CMD_SET_LP2);
		if (*rc)
			DSI_ERR("[%s] failed to send DSI_CMD_SET_LP2 cmd, rc=%d\n",
					panel->name, *rc);
		DISP_UTC_INFO("%s panel: DSI_CMD_SET_LP2\n", panel->type);
	}

	return true;
}

void mi_dsi_panel_sync_doze(struct dsi_panel *panel, bool high)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	u32 doze = high ? DOZE_BRIGHTNESS_HBM : DOZE_BRIGHTNESS_LBM;

	if (!mi_cfg)
		return;

	/* the kernel picked the doze level: keep local HBM in step with it */
	mi_cfg->doze_brightness = doze;
	mi_cfg->doze_brightness_backup = doze;
	mi_dsi_update_micfg_flags(panel, high ? PANEL_DOZE_HIGH : PANEL_DOZE_LOW);
}

bool mi_dsi_panel_skip_nolp(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg)
		return false;

	/* the local HBM commands already took the panel out of AOD */
	if (is_hbm_fod_on(panel)) {
		DISP_INFO("%s panel: fod hbm on, skip nolp\n", panel->type);
		return true;
	}

	if (mi_dsi_panel_hal_doze(panel) && mi_cfg->panel_state == PANEL_STATE_ON &&
	    !mi_cfg->aod_bl_51ctl) {
		DISP_INFO("panel already PANEL_STATE_ON, skip nolp\n");
		return true;
	}

	return false;
}

bool mi_dsi_panel_set_nolp(struct dsi_panel *panel, int *rc)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_dsi_panel_hal_doze(panel))
		return false;

	if (mi_cfg->nolp_set_backlight_enable)
		mi_dsi_panel_nolp_set_backlight(panel);

	if (mi_cfg->aod_nolp_command_enabled) {
		*rc = mi_dsi_panel_nolp(panel);
	} else {
		mi_disp_handle_lp_event(panel, SDE_MODE_DPMS_ON);
		*rc = mi_dsi_panel_tx(panel, DSI_CMD_SET_NOLP);
		if (*rc)
			DSI_ERR("[%s] failed to send DSI_CMD_SET_NOLP cmd, rc=%d\n",
					panel->name, *rc);
	}

	return true;
}

static u32 mi_dsi_panel_cur_fps(struct dsi_panel *panel)
{
	return panel->cur_mode ? panel->cur_mode->timing.refresh_rate : 0;
}

/* panel on (NOLP, enable) or off (LP1/LP2, disable), for disp_count */
static void mi_dsi_panel_count_power(struct dsi_panel *panel, bool on)
{
	mi_dsi_panel_state_count(panel, PANEL_COUNT_ACTIVE, on);
	mi_dsi_panel_state_count(panel, PANEL_COUNT_FPS,
			on ? mi_dsi_panel_cur_fps(panel) : 0);
}

void mi_dsi_panel_lp_done(struct dsi_panel *panel)
{
	if (panel->mi_cfg)
		mi_dsi_panel_count_power(panel, false);
}

void mi_dsi_panel_nolp_done(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg)
		return;

	mi_dsi_update_micfg_flags(panel, PANEL_NOLP);
	mi_dsi_panel_count_power(panel, true);
	mi_cfg->doze_brightness_backup = DOZE_TO_NORMAL;
	/* without the HAL nobody else sets DOZE_TO_NORMAL */
	if (!mi_dsi_panel_hal_doze(panel))
		mi_cfg->doze_brightness = DOZE_TO_NORMAL;
	DISP_UTC_INFO("%s panel: DSI_CMD_SET_NOLP\n", panel->type);
}

int mi_dsi_panel_timing_switch_type(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int type = DSI_CMD_SET_TIMING_SWITCH;

	if (!mi_cfg)
		return type;

	/* the GIR variant re-applies GIR, which an fps change resets */
	if (mi_cfg->gir_enabled &&
	    mi_dsi_panel_cmd_defined(panel, DSI_CUSTOM_CMD_SET_MI_TIMING_SWITCH_GIR))
		type = DSI_CUSTOM_CMD_SET_MI_TIMING_SWITCH_GIR;

	if (mi_cfg->timming_switch_wait_for_te)
		mi_dsi_cmd_set_dma_sched(mi_dsi_cur_cmd_set(panel, type));

	return type;
}

void mi_dsi_panel_enabled(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg)
		return;

	if (mi_cfg->dc_type == 0 && mi_cfg->feature_val[DISP_FEATURE_DC] == FEATURE_ON)
		mi_dsi_dc_mode_enable(panel, true);

	mi_dsi_update_micfg_flags(panel, PANEL_ON);
	mi_dsi_panel_count_power(panel, true);
}

bool mi_dsi_panel_need_pre_doze_to_off(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	return mi_cfg && mi_cfg->doze_to_off_command_enabled &&
		(panel->power_mode == SDE_MODE_DPMS_LP1 ||
		 panel->power_mode == SDE_MODE_DPMS_LP2);
}

void mi_dsi_panel_disabled(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	if (!mi_cfg)
		return;

	mi_dsi_update_micfg_flags(panel, PANEL_OFF);
	mi_dsi_panel_count_power(panel, false);
	mi_disp_handle_lp_event(panel, SDE_MODE_DPMS_OFF);
	mi_cfg->aod_brightness_work_flag = false;
	if (!mi_dsi_panel_hal_doze(panel))
		mi_cfg->doze_brightness = DOZE_TO_NORMAL;
	mi_cfg->doze_brightness_backup = DOZE_TO_NORMAL;
}

void mi_dsi_panel_pre_power_off(struct dsi_panel *panel)
{
	/* the L9 panels need a moment before reset drops or MIPI powers off badly */
	if (panel->mi_cfg && mi_dsi_panel_is_l9(panel->mi_cfg))
		usleep_range(1000, 1100);
}

/* ------------------------------------------------------------------------ */
/* parameters from the bootloader                                           */
/* ------------------------------------------------------------------------ */

static bool mi_dsi_panel_smem_copy(unsigned int item, u8 *dst, size_t dst_len)
{
	size_t item_size = 0;
	void *ptr;

	ptr = qcom_smem_get(QCOM_SMEM_HOST_ANY, item, &item_size);
	if (IS_ERR_OR_NULL(ptr) || !item_size) {
		DISP_ERROR("smem item %u not available, rc=%ld\n", item,
				IS_ERR(ptr) ? PTR_ERR(ptr) : 0L);
		return false;
	}

	memcpy(dst, ptr, min(item_size, dst_len));
	DISP_INFO("smem item %u, size %zu\n", item, item_size);

	return true;
}

static void mi_dsi_panel_update_vdc_param(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	struct vdc_cfg *vdc_cfg = &mi_cfg->vdc_cfg;
	struct dsi_display *display;
	struct dsi_panel_cmd_set *set;
	u8 *tx_buf;
	u32 i;

	if (!panel->host)
		return;

	mutex_lock(&panel->panel_lock);

	if (vdc_cfg->update_done || !mi_cfg->update_vdc_param_enabled)
		goto exit;

	if (!mi_dsi_panel_smem_copy(SMEM_SW_DISPLAY_VDC_TABLE, vdc_cfg->vdc_param,
			sizeof(vdc_cfg->vdc_param)))
		goto exit;

	display = MI_TO_DSI_DISPLAY(panel->host);
	if (!display->modes)
		goto exit;

	for (i = 0; i < panel->num_display_modes; i++) {
		set = mi_dsi_mode_cmd_set(&display->modes[i], DSI_CMD_SET_ON);

		tx_buf = mi_dsi_cmd_payload(set, mi_cfg->dsi_on_e9_index, 0xE9, 5);
		if (tx_buf) {
			memcpy(&tx_buf[1], &vdc_cfg->vdc_param[0], 4);
		} else {
			DISP_ERROR("%s panel on cmd 0xE9 index(%d) error\n",
					panel->type, mi_cfg->dsi_on_e9_index);
			goto exit;
		}

		tx_buf = mi_dsi_cmd_payload(set, mi_cfg->dsi_on_b9_index, 0xB9, 5);
		if (tx_buf) {
			memcpy(&tx_buf[1], &vdc_cfg->vdc_param[4], 4);
		} else {
			DISP_ERROR("%s panel on cmd 0xB9 index(%d) error\n",
					panel->type, mi_cfg->dsi_on_b9_index);
			goto exit;
		}
	}

	vdc_cfg->update_done = true;
	DISP_INFO("panel vdc param update done\n");
exit:
	mutex_unlock(&panel->panel_lock);
}

static void mi_dsi_update_lhbm_rgb(struct dsi_panel *panel,
		struct dsi_display_mode *mode, int type, int index, int rgb_offset)
{
	const u8 *rgb = panel->mi_cfg->lhbm_cfg.lhbm_rgb_param;
	u8 *tx_buf;

	tx_buf = mi_dsi_cmd_payload(mi_dsi_mode_cmd_set(mode, type), index, 0xD0, 7);
	if (!tx_buf) {
		DISP_ERROR("%s panel lhbm rgb cmd[%s] 0xD0 index(%d) error\n",
				panel->type, mi_cmd_set_name(type), index);
		return;
	}

	if (rgb_offset < 0) {
		/* green 500nit: only the green gain, at the panel's own offset */
		int green = panel->mi_cfg->panel_id == MI_PANEL_ID_L9_42_02_0A ? 18 :
			panel->mi_cfg->panel_id == MI_PANEL_ID_L9_36_02_0B ? 20 : 12;

		tx_buf[1] = 0;
		tx_buf[2] = 0;
		tx_buf[3] = rgb[green];
		tx_buf[4] = rgb[green + 1];
		tx_buf[5] = 0;
		tx_buf[6] = 0;
	} else {
		memcpy(&tx_buf[1], &rgb[rgb_offset], 6);
	}
}

static void mi_dsi_panel_update_lhbm_param(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	struct lhbm_cfg *lhbm_cfg = &mi_cfg->lhbm_cfg;
	struct dsi_display *display;
	struct dsi_display_mode *mode;
	int on_index = mi_cfg->local_hbm_on_87_index - 3;
	int hlpm_index = mi_cfg->local_hbm_hlpm_on_87_index - 3;
	u32 i;

	if (!panel->host)
		return;

	mutex_lock(&panel->panel_lock);

	if (lhbm_cfg->update_done || !mi_cfg->lhbm_update_flag)
		goto exit;

	if (!mi_dsi_panel_smem_copy(SMEM_SW_DISPLAY_LHBM_TABLE, lhbm_cfg->lhbm_rgb_param,
			sizeof(lhbm_cfg->lhbm_rgb_param)))
		goto exit;

	display = MI_TO_DSI_DISPLAY(panel->host);
	if (!display->modes)
		goto exit;

	for (i = 0; i < panel->num_display_modes; i++) {
		mode = &display->modes[i];
		mi_dsi_update_lhbm_rgb(panel, mode,
				DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_1000NIT,
				on_index, 0);
		mi_dsi_update_lhbm_rgb(panel, mode,
				DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_110NIT,
				on_index, 6);
		mi_dsi_update_lhbm_rgb(panel, mode,
				DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_HLPM_WHITE_1000NIT,
				hlpm_index, 0);
		mi_dsi_update_lhbm_rgb(panel, mode,
				DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_HLPM_WHITE_110NIT,
				hlpm_index, 6);
		mi_dsi_update_lhbm_rgb(panel, mode,
				DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_GREEN_500NIT,
				on_index, -1);
	}

	lhbm_cfg->update_done = true;
	DISP_INFO("panel lhbm param update done\n");
exit:
	mutex_unlock(&panel->panel_lock);
}

void mi_dsi_panel_post_enable_update(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg;

	if (!panel || !panel->mi_cfg)
		return;

	mi_cfg = panel->mi_cfg;

	/* the 42-02-0a panel takes its VDC setting from the bootloader */
	if (mi_cfg->flatmode_update_flag && mi_cfg->panel_id == MI_PANEL_ID_L9_42_02_0A)
		mi_dsi_panel_update_vdc_param(panel);

	if (mi_cfg->lhbm_update_flag && !strcmp(panel->type, "primary"))
		mi_dsi_panel_update_lhbm_param(panel);
}

/* ------------------------------------------------------------------------ */
/* doze brightness, brightness clone                                        */
/* ------------------------------------------------------------------------ */

int mi_dsi_panel_set_doze_brightness(struct dsi_panel *panel, u32 doze_brightness)
{
	struct mi_dsi_panel_cfg *mi_cfg;
	u32 doze_bl;
	int type;
	int rc = 0;

	if (!panel || !panel->mi_cfg)
		return -EINVAL;

	mutex_lock(&panel->panel_lock);

	mi_cfg = panel->mi_cfg;
	if (doze_brightness != DOZE_TO_NORMAL && !is_aod_and_panel_initialized(panel)) {
		DISP_ERROR("Skip! %s panel set doze brightness %u, power mode(%d) initialized(%d)\n",
				panel->type, doze_brightness, panel->power_mode,
				panel->panel_initialized);
		mi_cfg->doze_brightness = DOZE_TO_NORMAL;
		goto exit;
	}

	if (is_hbm_fod_on(panel) || mi_cfg->local_hbm_to_normal || mi_cfg->fod_anim_on) {
		DISP_INFO("Skip! %s panel set doze brightness %u due to [hbm=%d, to_normal=%d, anim_on=%d]\n",
				panel->type, doze_brightness, is_hbm_fod_on(panel),
				mi_cfg->local_hbm_to_normal, mi_cfg->fod_anim_on);
		mi_cfg->doze_brightness = doze_brightness;
		if (doze_brightness != DOZE_TO_NORMAL)
			mi_cfg->doze_brightness_backup = doze_brightness;
		goto exit;
	}

	if (mi_cfg->doze_brightness == doze_brightness) {
		DISP_INFO("%s panel %s has been set, skip\n", panel->type,
				get_doze_brightness_name(doze_brightness));
		goto exit;
	}

	if (mi_cfg->aod_bl_51ctl) {
		if (mi_cfg->bl_51ctl_32bit) {
			if (doze_brightness == DOZE_BRIGHTNESS_HBM) {
				doze_bl = mi_cfg->aod_bl_val[AOD_HBM_LEVEL];
				mi_dsi_update_micfg_flags(panel, PANEL_DOZE_HIGH);
			} else if (doze_brightness == DOZE_BRIGHTNESS_LBM) {
				doze_bl = mi_cfg->aod_bl_val[AOD_LBM_LEVEL];
				mi_dsi_update_micfg_flags(panel, PANEL_DOZE_LOW);
			} else {
				doze_bl = doze_brightness;
			}
			rc = mi_dsi_panel_set_aod_brightness(panel, (u16)doze_bl,
					BRIGHTNESS_NORMAL_AOD_MODE);
			mi_cfg->doze_brightness_backup = doze_brightness;
		} else {
			rc = mi_dsi_panel_set_aod_brightness(panel, (u16)doze_brightness,
					BRIGHTNESS_NORMAL_MODE);
		}
	} else if (doze_brightness == DOZE_BRIGHTNESS_HBM ||
		   doze_brightness == DOZE_BRIGHTNESS_LBM) {
		bool high = doze_brightness == DOZE_BRIGHTNESS_HBM;

		type = high ? DSI_CUSTOM_CMD_SET_DOZE_HBM : DSI_CUSTOM_CMD_SET_DOZE_LBM;
		mi_cfg->aod_brightness_work_flag = true;
		mi_dsi_update_hbm_cmd_51reg(panel, type, mi_cfg->last_no_zero_bl_level);
		rc = mi_dsi_panel_tx(panel, type);
		if (rc)
			DISP_ERROR("[%s] failed to send %s cmd, rc=%d\n", panel->name,
					mi_cmd_set_name(type), rc);
		mi_dsi_update_micfg_flags(panel, high ? PANEL_DOZE_HIGH : PANEL_DOZE_LOW);
		mi_cfg->doze_brightness_backup = doze_brightness;
		/* keep the kernel doze bookkeeping in step for the exit commands */
		panel->doze_set = type;
	} else if (doze_brightness == DOZE_TO_NORMAL) {
		mi_cfg->aod_brightness_work_flag = false;
	}

	mi_cfg->doze_brightness = doze_brightness;
	DISP_UTC_INFO("%s panel set doze brightness to %s\n", panel->type,
			get_doze_brightness_name(doze_brightness));

exit:
	mutex_unlock(&panel->panel_lock);
	return rc;
}

int mi_dsi_panel_get_doze_brightness(struct dsi_panel *panel, u32 *doze_brightness)
{
	if (!panel || !panel->mi_cfg)
		return -EINVAL;

	mutex_lock(&panel->panel_lock);
	*doze_brightness = panel->mi_cfg->doze_brightness;
	mutex_unlock(&panel->panel_lock);

	return 0;
}

int mi_dsi_panel_get_brightness(struct dsi_panel *panel, u32 *brightness)
{
	if (!panel || !panel->mi_cfg)
		return -EINVAL;

	mutex_lock(&panel->panel_lock);
	*brightness = panel->mi_cfg->last_bl_level;
	mutex_unlock(&panel->panel_lock);

	return 0;
}

int mi_dsi_panel_set_brightness_clone(struct dsi_panel *panel, u32 brightness_clone)
{
	if (!panel || !panel->mi_cfg)
		return -EINVAL;

	mutex_lock(&panel->panel_lock);
	/* as the stock module: capped at mi,max-brightness-clone, counted as HBM */
	if (brightness_clone > panel->mi_cfg->max_brightness_clone)
		brightness_clone = panel->mi_cfg->max_brightness_clone;
	panel->mi_cfg->brightness_clone = brightness_clone;
	mi_dsi_panel_state_count(panel, PANEL_COUNT_HBM, brightness_clone);
	mutex_unlock(&panel->panel_lock);

	DISP_UTC_DEBUG("%s panel set brightness clone to %u\n", panel->type,
			brightness_clone);

	return 0;
}

int mi_dsi_panel_get_max_brightness_clone(struct dsi_panel *panel,
		u32 *max_brightness_clone)
{
	if (!panel || !panel->mi_cfg || !max_brightness_clone)
		return -EINVAL;

	mutex_lock(&panel->panel_lock);
	*max_brightness_clone = panel->mi_cfg->max_brightness_clone;
	mutex_unlock(&panel->panel_lock);

	return 0;
}

int mi_dsi_panel_get_brightness_clone(struct dsi_panel *panel, u32 *brightness_clone)
{
	if (!panel || !panel->mi_cfg)
		return -EINVAL;

	mutex_lock(&panel->panel_lock);
	*brightness_clone = panel->mi_cfg->brightness_clone;
	mutex_unlock(&panel->panel_lock);

	return 0;
}

/* ------------------------------------------------------------------------ */
/* raw dsi commands (mipi_rw, ioctl, procfs)                                */
/* ------------------------------------------------------------------------ */

/* sends a raw "type last vc flags wait len_hi len_lo payload" buffer */
static int mi_dsi_panel_tx_raw(struct dsi_panel *panel, const u8 *buf, u32 len,
		bool lp)
{
	struct dsi_panel_cmd_set set;
	struct dsi_cmd_desc *cmd;
	u32 count = 0;
	u32 i;
	int rc;

	if (panel->disp_op != MSM_DISP_OP_HWIO)
		return -EOPNOTSUPP;

	memset(&set, 0, sizeof(set));

	rc = dsi_panel_get_cmd_pkt_count((const char *)buf, len, &count);
	if (rc || !count) {
		DISP_ERROR("%s panel invalid dsi command buffer\n", panel->type);
		return rc ? rc : -EINVAL;
	}

	rc = dsi_panel_alloc_cmd_packets(&set, count);
	if (rc)
		return rc;

	rc = dsi_panel_create_cmd_packets((const char *)buf, len, count, set.cmds);
	if (rc)
		goto dealloc;

	for (i = 0; i < count; i++) {
		cmd = &set.cmds[i];
		cmd->ctrl_flags = 0;
		if (lp)
			cmd->msg.flags |= MIPI_DSI_MSG_USE_LPM;

		rc = dsi_host_transfer_sub(panel->host, cmd, false);
		if (rc < 0) {
			DISP_ERROR("%s panel failed to send cmd %u, rc=%d\n",
					panel->type, i, rc);
			break;
		}
		rc = 0;
		if (cmd->post_wait_ms)
			usleep_range(cmd->post_wait_ms * 1000,
					(cmd->post_wait_ms * 1000) + 10);
	}

	dsi_panel_destroy_cmd_packets(&set);
dealloc:
	dsi_panel_dealloc_cmd_packets(&set);
	return rc;
}

/* "<is_read> <read len> <hex bytes of one dsi command packet...>" */
int mi_dsi_panel_write_mipi_reg(struct dsi_panel *panel, const char *buf)
{
	struct mi_dsi_panel_cfg *mi_cfg;
	struct dsi_read_config *read_cfg;
	char *token, *input, *input_dup;
	u8 *buffer = NULL;
	u32 buf_size = 0;
	u32 tmp_data;
	bool is_read;
	u32 rlen = 0;
	int rc;

	if (!panel || !panel->mi_cfg || !panel->host)
		return -EINVAL;

	mi_cfg = panel->mi_cfg;
	read_cfg = &mi_cfg->read_cfg;

	input_dup = kstrdup(buf, GFP_KERNEL);
	if (!input_dup)
		return -ENOMEM;

	input = strim(input_dup);
	token = strsep(&input, " ");
	if (!token || kstrtou32(token, 10, &tmp_data)) {
		rc = -EINVAL;
		goto exit_free;
	}
	is_read = !!tmp_data;

	if (!input) {
		rc = -EINVAL;
		goto exit_free;
	}
	input = skip_spaces(input);
	token = strsep(&input, " ");
	if (!token || kstrtou32(token, 10, &rlen) || rlen > sizeof(read_cfg->rbuf)) {
		DISP_ERROR("invalid read size, max %zu\n", sizeof(read_cfg->rbuf));
		rc = -EINVAL;
		goto exit_free;
	}

	if (!input) {
		rc = -EINVAL;
		goto exit_free;
	}

	buffer = kzalloc(strlen(input) + 1, GFP_KERNEL);
	if (!buffer) {
		rc = -ENOMEM;
		goto exit_free;
	}

	while (input && *input) {
		input = skip_spaces(input);
		token = strsep(&input, " ");
		if (!token || !*token)
			continue;
		if (kstrtou32(token, 16, &tmp_data)) {
			DISP_ERROR("input buffer conversion failed\n");
			rc = -EINVAL;
			goto exit_free;
		}
		buffer[buf_size++] = tmp_data & 0xff;
	}

	/* at least one 7 byte packet header */
	if (buf_size < 7) {
		DISP_ERROR("dsi command too short (%u bytes)\n", buf_size);
		rc = -EINVAL;
		goto exit_free;
	}

	if (is_read) {
		/* takes the display and panel locks itself */
		memset(read_cfg->rbuf, 0, sizeof(read_cfg->rbuf));
		rc = dsi_display_cmd_receive(MI_TO_DSI_DISPLAY(panel->host),
				(const char *)buffer, buf_size, read_cfg->rbuf,
				rlen, NULL);
		mutex_lock(&panel->panel_lock);
		read_cfg->is_read = rc > 0;
		read_cfg->cmds_rlen = rc > 0 ? min_t(u32, rc, rlen) : 0;
		mutex_unlock(&panel->panel_lock);
		if (rc <= 0) {
			DISP_ERROR("[%s] failed to read cmds, rc=%d\n", panel->name, rc);
			rc = rc ? rc : -EIO;
			goto exit_free;
		}
		rc = 0;
	} else {
		mutex_lock(&panel->panel_lock);
		if (!panel->panel_initialized) {
			DISP_ERROR("Panel not initialized!\n");
			rc = -EAGAIN;
		} else {
			read_cfg->is_read = false;
			rc = mi_dsi_panel_tx_raw(panel, buffer, buf_size, true);
		}
		mutex_unlock(&panel->panel_lock);
	}

exit_free:
	kfree(buffer);
	kfree(input_dup);
	return rc;
}

ssize_t mi_dsi_panel_read_mipi_reg(struct dsi_panel *panel, char *buf, size_t size)
{
	struct dsi_read_config *read_cfg;
	ssize_t count = 0;
	u32 i;

	if (!panel || !panel->mi_cfg)
		return -EINVAL;

	read_cfg = &panel->mi_cfg->read_cfg;

	mutex_lock(&panel->panel_lock);
	if (read_cfg->is_read) {
		for (i = 0; i < read_cfg->cmds_rlen; i++)
			count += scnprintf(buf + count, size - count, "0x%02X%s",
					read_cfg->rbuf[i],
					i == read_cfg->cmds_rlen - 1 ? "\n" : ",");
	}
	mutex_unlock(&panel->panel_lock);

	return count;
}

int mi_dsi_panel_write_dsi_cmd(struct dsi_panel *panel, struct dsi_cmd_rw_ctl *ctl)
{
	int rc;

	if (!panel || !ctl || !ctl->tx_len || !ctl->tx_ptr)
		return -EINVAL;

	if (ctl->tx_state != MI_DSI_CMD_LP_STATE && ctl->tx_state != MI_DSI_CMD_HS_STATE) {
		DISP_ERROR("%s panel command state unrecognized-%u\n", panel->type,
				ctl->tx_state);
		return -EINVAL;
	}

	mutex_lock(&panel->panel_lock);
	if (!panel->panel_initialized) {
		DISP_ERROR("Panel not initialized!\n");
		rc = -EAGAIN;
	} else {
		rc = mi_dsi_panel_tx_raw(panel, ctl->tx_ptr, ctl->tx_len,
				ctl->tx_state == MI_DSI_CMD_LP_STATE);
	}
	mutex_unlock(&panel->panel_lock);

	return rc;
}

static bool mi_dsi_cmd_set_type_valid(int type)
{
	return (type >= 0 && type < DSI_CMD_SET_MAX) ||
		(type >= DSI_CUSTOM_CMD_SET_START_IDX && type < DSI_CUSTOM_CMD_SET_MAX);
}

int mi_dsi_panel_write_dsi_cmd_set(struct dsi_panel *panel, int type)
{
	int rc;

	if (!panel || !mi_dsi_cmd_set_type_valid(type))
		return -EINVAL;

	mutex_lock(&panel->panel_lock);
	if (!panel->panel_initialized || !panel->cur_mode) {
		rc = -EAGAIN;
	} else if (!mi_dsi_panel_cmd_defined(panel, type)) {
		DISP_ERROR("[%s] No commands to be sent\n", mi_cmd_set_name(type));
		rc = -EAGAIN;
	} else {
		DISP_DEBUG("set cmds [%s]\n", mi_cmd_set_name(type));
		rc = mi_dsi_panel_tx(panel, type);
	}
	mutex_unlock(&panel->panel_lock);

	return rc;
}

ssize_t mi_dsi_panel_show_dsi_cmd_set_type(struct dsi_panel *panel, char *buf,
		size_t size)
{
	ssize_t count;
	int type;

	if (!panel || !buf)
		return -EINVAL;

	count = scnprintf(buf, size, "%s: dsi cmd_set name\n", "id");

	for (type = DSI_CMD_SET_PRE_ON; type < DSI_CMD_SET_MAX; type++)
		count += scnprintf(buf + count, size - count, "%02d: %s\n",
				type, cmd_set_prop_map[type]);

	for (type = DSI_CUSTOM_CMD_SET_START_IDX; type < DSI_CUSTOM_CMD_SET_MAX; type++)
		count += scnprintf(buf + count, size - count, "%03d: %s\n",
				type, mi_cmd_set_name(type));

	return count;
}

/* ------------------------------------------------------------------------ */
/* disp_param                                                               */
/* ------------------------------------------------------------------------ */

bool mi_dsi_panel_is_need_tx_cmd(u32 feature_id)
{
	switch (feature_id) {
	case DISP_FEATURE_SENSOR_LUX:
	case DISP_FEATURE_LOW_BRIGHTNESS_FOD:
	case DISP_FEATURE_FP_STATUS:
	case DISP_FEATURE_FOLD_STATUS:
		return false;
	default:
		return true;
	}
}

/* local HBM alpha for the current doze level, or the panel brightness */
static void mi_dsi_update_lhbm_alpha_for_state(struct dsi_panel *panel, int type)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	u32 bl = mi_cfg->last_no_zero_bl_level;

	if (is_aod_and_panel_initialized(panel)) {
		switch (mi_cfg->doze_brightness) {
		case DOZE_BRIGHTNESS_HBM:
			if (bl >= mi_cfg->doze_hbm_dbv_level)
				bl = mi_cfg->doze_hbm_dbv_level;
			break;
		case DOZE_BRIGHTNESS_LBM:
			if (bl >= mi_cfg->doze_lbm_dbv_level)
				bl = mi_cfg->doze_lbm_dbv_level;
			break;
		default:
			return;
		}
	}

	mi_dsi_update_lhbm_cmd_87reg(panel, type, bl);
}

static void mi_dsi_panel_set_local_hbm(struct dsi_panel *panel, int value)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	bool l9 = mi_dsi_panel_is_l9(mi_cfg);
	int type;

	switch (value) {
	case LOCAL_HBM_OFF_TO_NORMAL:
		if (mi_cfg->feature_val[DISP_FEATURE_HBM] == FEATURE_ON) {
			DISP_INFO("LOCAL_HBM_OFF_TO_HBM\n");
			type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_HBM;
			mi_dsi_update_hbm_cmd_51reg(panel, type, mi_cfg->last_bl_level);
			mi_dsi_panel_tx(panel, type);
			mi_dsi_update_micfg_flags(panel, PANEL_NOLP);
			mi_cfg->dimming_state = STATE_DIM_BLOCK;
		} else {
			DISP_INFO("LOCAL_HBM_OFF_TO_NORMAL\n");
			type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_NORMAL;
			mi_dsi_update_hbm_cmd_51reg(panel, type, mi_cfg->last_bl_level);
			mi_dsi_update_lhbm_dc_gain(panel, type);
			mi_dsi_panel_tx(panel, type);
			mi_dsi_update_micfg_flags(panel, PANEL_NOLP);
		}
		mi_cfg->doze_brightness_backup = DOZE_TO_NORMAL;
		mi_cfg->local_hbm_to_normal = true;
		break;
	case LOCAL_HBM_OFF_TO_NORMAL_BACKLIGHT:
		DISP_INFO("LOCAL_HBM_OFF_TO_NORMAL_BACKLIGHT\n");
		type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_NORMAL;
		mi_dsi_update_backlight_in_aod(panel, false);
		if (is_aod_and_panel_initialized(panel)) {
			switch (mi_cfg->doze_brightness) {
			case DOZE_BRIGHTNESS_HBM:
				if (mi_cfg->last_no_zero_bl_level < mi_cfg->doze_hbm_dbv_level &&
				    mi_cfg->feature_val[DISP_FEATURE_FP_STATUS] == AUTH_STOP)
					mi_dsi_update_hbm_cmd_51reg(panel, type,
							mi_cfg->last_no_zero_bl_level);
				else
					mi_dsi_update_hbm_cmd_51reg(panel, type,
							mi_cfg->doze_hbm_dbv_level);
				break;
			case DOZE_BRIGHTNESS_LBM:
				if (mi_cfg->last_no_zero_bl_level < mi_cfg->doze_lbm_dbv_level)
					mi_dsi_update_hbm_cmd_51reg(panel, type,
							mi_cfg->last_no_zero_bl_level);
				else
					mi_dsi_update_hbm_cmd_51reg(panel, type,
							mi_cfg->doze_lbm_dbv_level);
				break;
			default:
				break;
			}
		}
		mi_dsi_update_lhbm_dc_gain(panel, type);
		mi_dsi_panel_tx(panel, type);
		mi_dsi_update_micfg_flags(panel, PANEL_NOLP);
		mi_cfg->fod_anim_on = true;
		break;
	case LOCAL_HBM_OFF_TO_NORMAL_BACKLIGHT_RESTORE:
		DISP_INFO("LOCAL_HBM_OFF_TO_NORMAL_BACKLIGHT_RESTORE\n");
		type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_NORMAL;
		if (l9)
			mi_dsi_update_hbm_cmd_51reg(panel, type, 0);
		else
			mi_dsi_update_backlight_in_aod(panel, true);
		mi_dsi_update_lhbm_dc_gain(panel, type);
		mi_dsi_panel_tx(panel, type);
		mi_dsi_update_micfg_flags(panel, PANEL_NOLP);
		mi_cfg->doze_brightness_backup = DOZE_TO_NORMAL;
		mi_cfg->local_hbm_to_normal = true;
		break;
	case LOCAL_HBM_NORMAL_WHITE_1000NIT:
		type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_1000NIT;
		if (mi_cfg->feature_val[DISP_FEATURE_HBM] == FEATURE_ON) {
			DISP_INFO("LOCAL_HBM_NORMAL_WHITE_1000NIT in HBM\n");
			mi_dsi_update_hbm_cmd_51reg(panel, type, panel->bl_config.bl_max_level);
		} else if (mi_cfg->feature_val[DISP_FEATURE_DC] == FEATURE_ON &&
			   mi_cfg->last_bl_level < mi_cfg->dc_threshold && mi_cfg->dc_type) {
			DISP_INFO("LOCAL_HBM_NORMAL_WHITE_1000NIT in DC range\n");
			mi_dsi_update_hbm_cmd_51reg(panel, type, mi_cfg->dc_threshold);
			mi_dsi_update_hbm51reg_in_aod(panel);
		} else {
			DISP_INFO("LOCAL_HBM_NORMAL_WHITE_1000NIT [%u]\n", mi_cfg->last_bl_level);
			mi_dsi_update_hbm_cmd_51reg(panel, type, mi_cfg->last_bl_level);
			mi_dsi_update_hbm51reg_in_aod(panel);
		}
		mi_dsi_update_lhbm_alpha_for_state(panel, type);
		mi_dsi_update_lhbm_dc_gain(panel, type);
		mi_dsi_panel_tx(panel, type);
		mi_cfg->dimming_state = STATE_DIM_BLOCK;
		break;
	case LOCAL_HBM_NORMAL_WHITE_750NIT:
	case LOCAL_HBM_NORMAL_WHITE_500NIT:
		DISP_INFO("LOCAL_HBM_NORMAL_WHITE_%sNIT\n",
				value == LOCAL_HBM_NORMAL_WHITE_750NIT ? "750" : "500");
		type = value == LOCAL_HBM_NORMAL_WHITE_750NIT ?
			DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_750NIT :
			DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_500NIT;
		mi_dsi_panel_tx(panel, type);
		mi_cfg->dimming_state = STATE_DIM_BLOCK;
		break;
	case LOCAL_HBM_NORMAL_WHITE_110NIT:
		DISP_INFO("LOCAL_HBM_NORMAL_WHITE_110NIT\n");
		type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_WHITE_110NIT;
		mi_dsi_update_lhbm_alpha_for_state(panel, type);
		if (l9)
			mi_dsi_update_lhbm_110nit_D0reg(panel, type);
		mi_dsi_update_lhbm_dc_gain(panel, type);
		mi_dsi_panel_tx(panel, type);
		mi_cfg->dimming_state = STATE_DIM_BLOCK;
		break;
	case LOCAL_HBM_NORMAL_GREEN_500NIT:
		DISP_INFO("LOCAL_HBM_NORMAL_GREEN_500NIT\n");
		type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_NORMAL_GREEN_500NIT;
		mi_dsi_update_lhbm_cmd_87reg(panel, type, mi_cfg->last_no_zero_bl_level);
		mi_dsi_panel_tx(panel, type);
		mi_cfg->dimming_state = STATE_DIM_BLOCK;
		break;
	case LOCAL_HBM_HLPM_WHITE_1000NIT:
		DISP_INFO("LOCAL_HBM_HLPM_WHITE_1000NIT\n");
		type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_HLPM_WHITE_1000NIT;
		mi_dsi_update_lhbm_alpha_for_state(panel, type);
		mi_dsi_panel_tx(panel, type);
		mi_dsi_update_backlight_in_aod(panel, false);
		break;
	case LOCAL_HBM_HLPM_WHITE_110NIT:
		DISP_INFO("LOCAL_HBM_HLPM_WHITE_110NIT\n");
		type = DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_HLPM_WHITE_110NIT;
		mi_dsi_update_lhbm_alpha_for_state(panel, type);
		if (l9)
			mi_dsi_update_lhbm_110nit_D0reg(panel, type);
		mi_dsi_panel_tx(panel, type);
		mi_dsi_update_backlight_in_aod(panel, false);
		break;
	case LOCAL_HBM_OFF_TO_HLPM:
		DISP_INFO("LOCAL_HBM_OFF_TO_HLPM\n");
		mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_HLPM);
		if (mi_cfg->aod_bl_51ctl && mi_cfg->bl_51ctl_32bit)
			mi_dsi_panel_set_aod_brightness(panel,
					mi_cfg->doze_hbm_dbv_level,
					BRIGHTNESS_NORMAL_AOD_MODE);
		else
			mi_dsi_panel_dcs_set_bl(panel, mi_cfg->doze_hbm_dbv_level);
		mi_dsi_update_micfg_flags(panel, PANEL_DOZE_HIGH);
		break;
	case LOCAL_HBM_OFF_TO_LLPM:
		DISP_INFO("LOCAL_HBM_OFF_TO_LLPM\n");
		mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_LOCAL_HBM_OFF_TO_LLPM);
		if (mi_cfg->aod_bl_51ctl && mi_cfg->bl_51ctl_32bit)
			mi_dsi_panel_set_aod_brightness(panel,
					mi_cfg->doze_lbm_dbv_level,
					BRIGHTNESS_NORMAL_AOD_MODE);
		else
			mi_dsi_panel_dcs_set_bl(panel, mi_cfg->doze_lbm_dbv_level);
		mi_dsi_update_micfg_flags(panel, PANEL_DOZE_LOW);
		break;
	default:
		DISP_ERROR("invalid local hbm value %d\n", value);
		return;
	}

	mi_cfg->feature_val[DISP_FEATURE_LOCAL_HBM] = value;
}

static int mi_dsi_panel_aod_to_normal(struct dsi_panel *panel, int value)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int fp_status = mi_cfg->feature_val[DISP_FEATURE_FP_STATUS];
	int type;
	int rc = 0;

	if (is_hbm_fod_on(panel)) {
		DISP_INFO("fod hbm on, skip MI_FOD_AOD_TO_NORMAL %d\n", value);
		return 0;
	}

	if (mi_cfg->local_hbm_to_normal) {
		DISP_INFO("local_hbm_to_normal, skip MI_FOD_AOD_TO_NORMAL %d\n", value);
		return 0;
	}

	if (fp_status == ENROLL_STOP || fp_status == AUTH_STOP ||
	    fp_status == HEART_RATE_STOP) {
		DISP_INFO("AUTH_STOP, skip MI_FOD_AOD_TO_NORMAL %d\n", value);
		return 0;
	}

	if (value == FEATURE_ON) {
		switch (mi_cfg->doze_brightness_backup) {
		case DOZE_BRIGHTNESS_HBM:
			DISP_INFO("enter DOZE HBM NOLP\n");
			mi_dsi_update_backlight_in_aod(panel, false);
			type = DSI_CUSTOM_CMD_SET_DOZE_HBM_NOLP;
			break;
		case DOZE_BRIGHTNESS_LBM:
			DISP_INFO("enter DOZE LBM NOLP\n");
			mi_dsi_update_backlight_in_aod(panel, false);
			type = DSI_CUSTOM_CMD_SET_DOZE_LBM_NOLP;
			break;
		default:
			DISP_INFO("enter DOZE NONE NOLP\n");
			type = DSI_CUSTOM_CMD_SET_MI_DOZE_NONE_NOLP;
			break;
		}
		rc = mi_dsi_panel_tx(panel, type);
		if (rc)
			DISP_ERROR("[%s] failed to send %s cmd, rc=%d\n", panel->name,
					mi_cmd_set_name(type), rc);
		mi_dsi_update_micfg_flags(panel, PANEL_NOLP);
		mi_cfg->fod_anim_on = true;
	} else if (value == FEATURE_OFF) {
		bool high;

		switch (mi_cfg->doze_brightness_backup) {
		case DOZE_BRIGHTNESS_HBM:
		case DOZE_BRIGHTNESS_LBM:
			high = mi_cfg->doze_brightness_backup == DOZE_BRIGHTNESS_HBM;
			DISP_INFO("enter DOZE %s\n", high ? "HBM" : "LBM");
			type = high ? DSI_CUSTOM_CMD_SET_DOZE_HBM : DSI_CUSTOM_CMD_SET_DOZE_LBM;
			mi_dsi_update_hbm_cmd_51reg(panel, type, high ?
					mi_cfg->doze_hbm_dbv_level : mi_cfg->doze_lbm_dbv_level);
			rc = mi_dsi_panel_tx(panel, type);
			if (rc)
				DISP_ERROR("[%s] failed to send %s cmd, rc=%d\n", panel->name,
						mi_cmd_set_name(type), rc);
			if (mi_cfg->panel_id == MI_PANEL_ID_L9_36_02_0B &&
			    mi_cfg->doze_brightness == 0) {
				rc = mi_dsi_panel_set_aod_brightness(panel,
						mi_cfg->doze_brightness,
						BRIGHTNESS_NORMAL_AOD_MODE);
				DISP_INFO("Set aod brightness to 0, rc=%d\n", rc);
			}
			mi_dsi_update_micfg_flags(panel, high ? PANEL_DOZE_HIGH :
					PANEL_DOZE_LOW);
			mi_cfg->fod_anim_on = false;
			break;
		default:
			DISP_INFO("DISP_FEATURE_AOD_TO_NORMAL OFF doze_brightness_backup=%u\n",
					mi_cfg->doze_brightness_backup);
			break;
		}
	}

	return rc;
}

int mi_dsi_panel_set_disp_param(struct dsi_panel *panel, struct disp_feature_ctl *ctl)
{
	struct mi_dsi_panel_cfg *mi_cfg;
	int rc = 0;

	if (!panel || !ctl || !panel->mi_cfg)
		return -EINVAL;

	if (!is_support_disp_feature_id(ctl->feature_id))
		return -EINVAL;

	mutex_lock(&panel->panel_lock);

	mi_cfg = panel->mi_cfg;

	DISP_DEBUG("%s panel feature: %s, value: %d\n", panel->type,
		get_disp_feature_id_name(ctl->feature_id), ctl->feature_val);

	if (!panel->panel_initialized && mi_dsi_panel_is_need_tx_cmd(ctl->feature_id)) {
		DISP_WARN("Panel not initialized!\n");
		rc = -ENODEV;
		goto exit;
	}

	switch (ctl->feature_id) {
	case DISP_FEATURE_DIMMING:
		if (mi_cfg->dimming_state != STATE_DIM_BLOCK) {
			mi_dsi_panel_tx(panel, ctl->feature_val == FEATURE_ON ?
					DSI_CUSTOM_CMD_SET_MI_DIMMINGON :
					DSI_CUSTOM_CMD_SET_MI_DIMMINGOFF);
			mi_cfg->feature_val[DISP_FEATURE_DIMMING] = ctl->feature_val;
		} else {
			DISP_INFO("skip dimming %s\n", ctl->feature_val ? "on" : "off");
		}
		break;
	case DISP_FEATURE_HBM:
		if (!mi_cfg->thermal_dimming && mi_cfg->is_step_hbm &&
		    mi_cfg->thermal_max_brightness_clone != 2047)
			break;
		/* Do not turn on and off hbm in AOD mode */
		if (mi_dsi_panel_is_l9(mi_cfg) &&
		    (mi_cfg->doze_brightness == DOZE_BRIGHTNESS_HBM ||
		     mi_cfg->doze_brightness == DOZE_BRIGHTNESS_LBM))
			break;

		if (ctl->feature_val == FEATURE_ON) {
			if (mi_cfg->feature_val[DISP_FEATURE_HBM_FOD] != FEATURE_ON) {
				mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_HBM_ON);
				mi_cfg->dimming_state = STATE_DIM_BLOCK;
			}
		} else if (mi_cfg->feature_val[DISP_FEATURE_HBM_FOD] != FEATURE_ON) {
			if (mi_cfg->hbm_51_ctl_flag && mi_cfg->hbm_off_51_index >= 0)
				mi_dsi_update_hbm_cmd_51reg(panel,
						DSI_CUSTOM_CMD_SET_MI_HBM_OFF,
						mi_cfg->last_bl_level);
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_HBM_OFF);
			mi_cfg->dimming_state = STATE_DIM_RESTORE;
		}
		mi_cfg->feature_val[DISP_FEATURE_HBM] = ctl->feature_val;
		break;
	case DISP_FEATURE_HBM_FOD:
		if (ctl->feature_val == FEATURE_ON) {
			if (mi_cfg->hbm_51_ctl_flag && mi_cfg->hbm_fod_on_51_index >= 0)
				mi_dsi_update_hbm_cmd_51reg(panel,
						DSI_CUSTOM_CMD_SET_MI_HBM_FOD_ON,
						mi_cfg->hbm_fod_bl_lvl);
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_HBM_FOD_ON);
			if (mi_cfg->dc_type &&
			    mi_cfg->feature_val[DISP_FEATURE_DC] == FEATURE_ON)
				mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_CRC_OFF);
			mi_cfg->dimming_state = STATE_DIM_BLOCK;
		} else if (mi_cfg->feature_val[DISP_FEATURE_HBM] != FEATURE_ON) {
			if (mi_cfg->hbm_51_ctl_flag && mi_cfg->hbm_fod_off_51_index >= 0)
				mi_dsi_update_hbm_cmd_51reg(panel,
						DSI_CUSTOM_CMD_SET_MI_HBM_FOD_OFF,
						mi_cfg->last_bl_level);
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_HBM_FOD_OFF);
			if (mi_cfg->doze_brightness)
				mi_dsi_panel_restore_doze_brightness(panel);
			else
				mi_cfg->dimming_state = STATE_DIM_RESTORE;
		} else {
			/* restore outdoor hbm after fod hbm off */
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_HBM_ON);
		}
		mi_cfg->feature_val[DISP_FEATURE_HBM_FOD] = ctl->feature_val;
		break;
	case DISP_FEATURE_DOZE_BRIGHTNESS:
		if (is_aod_and_panel_initialized(panel) &&
		    is_aod_brightness(ctl->feature_val)) {
			bool high = ctl->feature_val == DOZE_BRIGHTNESS_HBM;
			int type = high ? DSI_CUSTOM_CMD_SET_DOZE_HBM :
				DSI_CUSTOM_CMD_SET_DOZE_LBM;

			mi_cfg->doze_brightness = ctl->feature_val;
			mi_cfg->doze_brightness_backup = ctl->feature_val;
			mi_dsi_update_hbm_cmd_51reg(panel, type, high ?
					mi_cfg->doze_hbm_dbv_level :
					mi_cfg->doze_lbm_dbv_level);
			mi_dsi_panel_tx(panel, type);
			panel->doze_set = type;
			mi_cfg->dimming_state = STATE_DIM_BLOCK;
		} else {
			if (mi_cfg->aod_nolp_command_enabled)
				mi_dsi_panel_nolp(panel);
			else
				mi_dsi_panel_tx(panel, DSI_CMD_SET_NOLP);
			mi_cfg->doze_brightness = DOZE_TO_NORMAL;
			mi_cfg->doze_brightness_backup = DOZE_TO_NORMAL;
			mi_cfg->dimming_state = STATE_DIM_RESTORE;
		}
		mi_cfg->feature_val[DISP_FEATURE_DOZE_BRIGHTNESS] = ctl->feature_val;
		break;
	case DISP_FEATURE_FOD_CALIBRATION_BRIGHTNESS:
		if (ctl->feature_val == -1) {
			DISP_INFO("FOD calibration brightness restore last_bl_level=%u\n",
					mi_cfg->last_bl_level);
			mi_dsi_panel_dcs_set_bl(panel, mi_cfg->last_bl_level);
			mi_cfg->in_fod_calibration = false;
		} else if (ctl->feature_val >= 0 &&
			   ctl->feature_val <= panel->bl_config.bl_max_level) {
			mi_cfg->in_fod_calibration = true;
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_DIMMINGOFF);
			mi_dsi_panel_dcs_set_bl(panel, ctl->feature_val);
			mi_cfg->dimming_state = STATE_NONE;
		} else {
			mi_cfg->in_fod_calibration = false;
			DISP_ERROR("FOD calibration invalid brightness level:%d\n",
					ctl->feature_val);
		}
		mi_cfg->feature_val[DISP_FEATURE_FOD_CALIBRATION_BRIGHTNESS] = ctl->feature_val;
		break;
	case DISP_FEATURE_FOD_CALIBRATION_HBM:
		if (ctl->feature_val == -1) {
			DISP_INFO("FOD calibration HBM restore last_bl_level=%u\n",
					mi_cfg->last_bl_level);
			if (mi_cfg->hbm_51_ctl_flag && mi_cfg->hbm_fod_off_51_index >= 0)
				mi_dsi_update_hbm_cmd_51reg(panel,
						DSI_CUSTOM_CMD_SET_MI_HBM_FOD_OFF,
						mi_cfg->last_bl_level);
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_HBM_FOD_OFF);
			mi_cfg->dimming_state = STATE_DIM_RESTORE;
			mi_cfg->in_fod_calibration = false;
		} else {
			mi_cfg->in_fod_calibration = true;
			if (mi_cfg->hbm_51_ctl_flag && mi_cfg->hbm_fod_on_51_index >= 0) {
				if (ctl->feature_val >= mi_cfg->hbm_bl_min_lvl &&
				    ctl->feature_val <= mi_cfg->hbm_bl_max_lvl) {
					mi_dsi_update_hbm_cmd_51reg(panel,
							DSI_CUSTOM_CMD_SET_MI_HBM_FOD_ON,
							ctl->feature_val);
				} else {
					mi_cfg->in_fod_calibration = false;
					DISP_ERROR("FOD calibration HBM invalid brightness level:%d\n",
							ctl->feature_val);
				}
			}
			if (mi_cfg->in_fod_calibration) {
				mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_HBM_FOD_ON);
				mi_cfg->dimming_state = STATE_DIM_BLOCK;
			}
		}
		mi_cfg->feature_val[DISP_FEATURE_FOD_CALIBRATION_HBM] = ctl->feature_val;
		break;
	case DISP_FEATURE_FLAT_MODE:
		mi_dsi_panel_tx(panel, ctl->feature_val == FEATURE_ON ?
				DSI_CUSTOM_CMD_SET_MI_FLAT_MODE_ON :
				DSI_CUSTOM_CMD_SET_MI_FLAT_MODE_OFF);
		mi_cfg->feature_val[DISP_FEATURE_FLAT_MODE] = ctl->feature_val;
		break;
	case DISP_FEATURE_NATURE_FLAT_MODE:
		mi_dsi_panel_tx(panel, ctl->feature_val == FEATURE_ON ?
				DSI_CUSTOM_CMD_SET_MI_NATURE_FLAT_MODE_ON :
				DSI_CUSTOM_CMD_SET_MI_NATURE_FLAT_MODE_OFF);
		mi_cfg->feature_val[DISP_FEATURE_NATURE_FLAT_MODE] = ctl->feature_val;
		break;
	case DISP_FEATURE_DC:
		DISP_INFO("DC mode state:%d\n", ctl->feature_val);
		mi_cfg->feature_val[DISP_FEATURE_DC] = ctl->feature_val;
		mi_dsi_dc_mode_enable(panel, ctl->feature_val == FEATURE_ON);
		break;
	case DISP_FEATURE_CRC:
		if (ctl->feature_val == FEATURE_OFF)
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_CRC_OFF);
		break;
	case DISP_FEATURE_LOCAL_HBM:
		mi_dsi_panel_set_local_hbm(panel, ctl->feature_val);
		break;
	case DISP_FEATURE_SENSOR_LUX:
		DISP_DEBUG("DISP_FEATURE_SENSOR_LUX=%d\n", ctl->feature_val);
		mi_cfg->feature_val[DISP_FEATURE_SENSOR_LUX] = ctl->feature_val;
		break;
	case DISP_FEATURE_LOW_BRIGHTNESS_FOD:
		DISP_INFO("DISP_FEATURE_LOW_BRIGHTNESS_FOD=%d\n", ctl->feature_val);
		mi_cfg->feature_val[DISP_FEATURE_LOW_BRIGHTNESS_FOD] = ctl->feature_val;
		break;
	case DISP_FEATURE_FP_STATUS:
		if (ctl->tx_len == 1 && ctl->tx_ptr)
			mi_cfg->fod_low_brightness_allow = ctl->tx_ptr[0];
		DISP_INFO("DISP_FEATURE_FP_STATUS=%d, fod_low_brightness_allow=%d\n",
				ctl->feature_val, mi_cfg->fod_low_brightness_allow);
		mi_cfg->feature_val[DISP_FEATURE_FP_STATUS] = ctl->feature_val;
		if (ctl->feature_val == ENROLL_STOP || ctl->feature_val == AUTH_STOP ||
		    ctl->feature_val == HEART_RATE_STOP) {
			if (is_aod_and_panel_initialized(panel))
				mi_dsi_update_backlight_in_aod(panel, true);
			mi_disp_set_fod_queue_work(0, false);
		}
		break;
	case DISP_FEATURE_FOLD_STATUS:
		DISP_INFO("DISP_FEATURE_FOLD_STATUS=%d\n", ctl->feature_val);
		mi_cfg->feature_val[DISP_FEATURE_FOLD_STATUS] = ctl->feature_val;
		break;
	case DISP_FEATURE_SPR_RENDER:
		DISP_INFO("DISP_FEATURE_SPR_RENDER=%d\n", ctl->feature_val);
		if (ctl->feature_val == SPR_1D_RENDERING)
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_SPR_1D_RENDERING);
		else if (ctl->feature_val == SPR_2D_RENDERING)
			mi_dsi_panel_tx(panel, DSI_CUSTOM_CMD_SET_MI_SPR_2D_RENDERING);
		else
			DISP_ERROR("invalid spr render value\n");
		mi_cfg->feature_val[DISP_FEATURE_SPR_RENDER] = ctl->feature_val;
		break;
	case DISP_FEATURE_AOD_TO_NORMAL:
		rc = mi_dsi_panel_aod_to_normal(panel, ctl->feature_val);
		break;
	case DISP_FEATURE_COLOR_INVERT:
		DISP_INFO("DISP_FEATURE_COLOR_INVERT=%d\n", ctl->feature_val);
		mi_dsi_panel_tx(panel, ctl->feature_val == FEATURE_ON ?
				DSI_CUSTOM_CMD_SET_MI_COLOR_INVERT_ON :
				DSI_CUSTOM_CMD_SET_MI_COLOR_INVERT_OFF);
		mi_cfg->feature_val[DISP_FEATURE_COLOR_INVERT] = ctl->feature_val;
		break;
	case DISP_FEATURE_DC_BACKLIGHT:
		DISP_DEBUG("DC backlight:%d\n", ctl->feature_val);
		mi_dsi_panel_dcs_set_bl(panel, ctl->feature_val);
		break;
	case DISP_FEATURE_GIR:
		if (!mi_cfg->aod_brightness_work_flag) {
			DISP_INFO("DISP_FEATURE_GIR ON:%d\n", ctl->feature_val);
			mi_cfg->feature_val[DISP_FEATURE_GIR] = ctl->feature_val;
			if (ctl->feature_val == FEATURE_ON && mi_cfg->gir_enabled) {
				DISP_INFO("force re-enable gir mode\n");
				mi_cfg->gir_enabled = false;
			}
		} else {
			DISP_INFO("DISP_FEATURE_GIR skip set on for aod flag %d\n",
					mi_cfg->aod_brightness_work_flag);
		}
		break;
	case DISP_FEATURE_DBI:
		DISP_INFO("DISP_FEATURE_DBI: %d\n", ctl->feature_val);
		mi_cfg->feature_val[DISP_FEATURE_DBI] = ctl->feature_val;
		break;
	default:
		DISP_ERROR("invalid feature id\n");
		break;
	}

exit:
	mutex_unlock(&panel->panel_lock);
	return rc;
}

/*
 * MI_DISP_IOCTL_GET_FEATURE: the value last set for a feature. The stock
 * module knows 33 feature ids but sets only the first DISP_FEATURE_MAX,
 * so the others read back as 0 there; they do here as well.
 */
int mi_dsi_panel_get_feature_val(struct dsi_panel *panel,
		struct disp_feature_ctl *ctl)
{
	if (!panel || !panel->mi_cfg || !ctl) {
		DISP_ERROR("invalid params\n");
		return -EINVAL;
	}

	if (ctl->feature_id >= MI_DISP_STOCK_FEATURE_ID_NUM) {
		DISP_ERROR("unsupported disp feature id\n");
		return -EINVAL;
	}

	mutex_lock(&panel->panel_lock);
	ctl->feature_val = is_support_disp_feature_id(ctl->feature_id) ?
		panel->mi_cfg->feature_val[ctl->feature_id] : 0;
	mutex_unlock(&panel->panel_lock);

	DISP_DEBUG("%s: %d\n", get_disp_feature_id_name(ctl->feature_id),
			ctl->feature_val);

	return 0;
}

ssize_t mi_dsi_panel_get_disp_param(struct dsi_panel *panel, char *buf, size_t size)
{
	struct mi_dsi_panel_cfg *mi_cfg;
	ssize_t count;
	int i;

	if (!panel || !panel->mi_cfg)
		return -EAGAIN;

	mi_cfg = panel->mi_cfg;

	count = scnprintf(buf, size, "%40s: feature value\n", "feature name[feature id]");

	mutex_lock(&panel->panel_lock);
	for (i = DISP_FEATURE_DIMMING; i < DISP_FEATURE_MAX; i++)
		count += scnprintf(buf + count, size - count, "%36s[%02d]: %d\n",
				get_disp_feature_id_name(i), i, mi_cfg->feature_val[i]);
	mutex_unlock(&panel->panel_lock);

	return count;
}
