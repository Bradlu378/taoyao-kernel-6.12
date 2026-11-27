// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#define pr_fmt(fmt) "mi-disp-parse:[%s:%d] " fmt, __func__, __LINE__

#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/of.h>
#include <linux/of_gpio.h>

#include "dsi_panel.h"
#include "dsi_parser.h"

#include "mi_disp_print.h"
#include "mi_disp_parser.h"
#include "mi_dsi_panel.h"

#define DEFAULT_HBM_BL_MIN_LEVEL	1
#define DEFAULT_HBM_BL_MAX_LEVEL	2047
#define DEFAULT_MAX_BRIGHTNESS_CLONE	4095
#define DEFAULT_DC_THRESHOLD		440
#define DEFAULT_HBM_BACKLIGHT_THRESHOLD	8192

static void mi_parse_index(struct dsi_parser_utils *utils, const char *prop,
		int *index)
{
	u32 val;

	if (utils->read_u32(utils->data, prop, &val)) {
		*index = -1;
		DISP_DEBUG("%s not specified\n", prop);
	} else {
		*index = val;
		DISP_INFO("%s is %d\n", prop, *index);
	}
}

static void mi_parse_u32(struct dsi_parser_utils *utils, const char *prop,
		u32 *out, u32 def)
{
	if (utils->read_u32(utils->data, prop, out))
		*out = def;
	DISP_DEBUG("%s = %u\n", prop, *out);
}

static void mi_dsi_panel_parse_esd_gpio_config(struct dsi_panel *panel)
{
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	struct device_node *np = panel->panel_of_node;
	struct of_phandle_args args;

	mi_cfg->esd_err_irq_gpio = -EINVAL;
	mi_cfg->esd_err_irq_flags = IRQF_ONESHOT | IRQF_TRIGGER_FALLING;

	if (!np || !of_find_property(np, "mi,esd-err-irq-gpio", NULL))
		return;

	mi_cfg->esd_err_irq_gpio = of_get_named_gpio(np, "mi,esd-err-irq-gpio", 0);
	if (!gpio_is_valid(mi_cfg->esd_err_irq_gpio)) {
		DISP_ERROR("invalid mi,esd-err-irq-gpio, rc=%d\n",
				mi_cfg->esd_err_irq_gpio);
		return;
	}

	/* the second cell carries the IRQF_* trigger flags, not gpio flags */
	if (!of_parse_phandle_with_args(np, "mi,esd-err-irq-gpio", "#gpio-cells",
			0, &args)) {
		if (args.args_count >= 2 && args.args[1])
			mi_cfg->esd_err_irq_flags = args.args[1];
		of_node_put(args.np);
	}
	mi_cfg->esd_err_irq_flags |= IRQF_ONESHOT;

	DISP_INFO("esd err irq gpio %d, flags 0x%x\n", mi_cfg->esd_err_irq_gpio,
			mi_cfg->esd_err_irq_flags);
}

static void mi_dsi_panel_parse_hbm_51_ctl_config(struct dsi_panel *panel)
{
	struct dsi_parser_utils *utils = &panel->utils;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	mi_cfg->hbm_51_ctl_flag = utils->read_bool(utils->data, "mi,hbm-51-ctl-flag");
	mi_parse_index(utils, "mi,hbm-on-51-index", &mi_cfg->hbm_on_51_index);
	mi_parse_index(utils, "mi,hbm-off-51-index", &mi_cfg->hbm_off_51_index);
	mi_parse_index(utils, "mi,hbm-fod-on-51-index", &mi_cfg->hbm_fod_on_51_index);
	mi_parse_index(utils, "mi,hbm-fod-off-51-index", &mi_cfg->hbm_fod_off_51_index);
	mi_parse_u32(utils, "mi,hbm-fod-bl-level", &mi_cfg->hbm_fod_bl_lvl,
			DEFAULT_HBM_BL_MAX_LEVEL);
	mi_parse_u32(utils, "mi,hbm-bl-min-level", &mi_cfg->hbm_bl_min_lvl,
			DEFAULT_HBM_BL_MIN_LEVEL);
	mi_parse_u32(utils, "mi,hbm-bl-max-level", &mi_cfg->hbm_bl_max_lvl,
			DEFAULT_HBM_BL_MAX_LEVEL);
	mi_parse_u32(utils, "mi,mdss-dsi-panel-hbm-brightness",
			&mi_cfg->hbm_brightness_flag, 0);
}

static void mi_dsi_panel_parse_local_hbm_config(struct dsi_panel *panel)
{
	struct dsi_parser_utils *utils = &panel->utils;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	mi_cfg->local_hbm_enabled = utils->read_bool(utils->data,
			"mi,local-hbm-enabled");

	mi_parse_index(utils, "mi,local-hbm-on-1000nit-51-index",
			&mi_cfg->local_hbm_on_1000nit_51_index);
	mi_parse_index(utils, "mi,local-hbm-off-to-hbm-51-index",
			&mi_cfg->local_hbm_off_to_hbm_51_index);
	mi_parse_index(utils, "mi,local-hbm-off-to-normal-51-index",
			&mi_cfg->local_hbm_off_to_normal_51_index);
	mi_parse_index(utils, "mi,local-hbm-normal-alpha-87-index",
			&mi_cfg->local_hbm_normal_alpha_87_index);
	mi_parse_index(utils, "mi,local-hbm-hlpm-alpha-87-index",
			&mi_cfg->local_hbm_hlpm_alpha_87_index);
	mi_parse_index(utils, "mi,local-hbm-on-87-index",
			&mi_cfg->local_hbm_on_87_index);
	mi_parse_index(utils, "mi,local-hbm-hlpm-on-87-index",
			&mi_cfg->local_hbm_hlpm_on_87_index);
	mi_parse_index(utils, "mi,local_hbm_dc_gain_index",
			&mi_cfg->local_hbm_dc_gain_index);
	mi_parse_index(utils, "mi,local_hbm_normal_dc_gain_index",
			&mi_cfg->local_hbm_normal_dc_gain_index);
	mi_parse_u32(utils, "mi,doze-hbm-dbv-level", &mi_cfg->doze_hbm_dbv_level, 0);
	mi_parse_u32(utils, "mi,doze-lbm-dbv-level", &mi_cfg->doze_lbm_dbv_level, 0);

	if (mi_cfg->local_hbm_enabled)
		DISP_INFO("local_hbm_enabled\n");
}

static void mi_dsi_panel_parse_dc_config(struct dsi_panel *panel)
{
	struct dsi_parser_utils *utils = &panel->utils;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	mi_parse_u32(utils, "mi,mdss-dsi-panel-dc-type", &mi_cfg->dc_type, 1);
	mi_parse_u32(utils, "mi,mdss-dsi-panel-dc-threshold", &mi_cfg->dc_threshold,
			DEFAULT_DC_THRESHOLD);
	mi_cfg->dc_sync_te_flag = utils->read_bool(utils->data, "mi,dc-sync-te-flag");
	DISP_INFO("dc type %u, threshold %u, sync te %d\n", mi_cfg->dc_type,
			mi_cfg->dc_threshold, mi_cfg->dc_sync_te_flag);
}

static void mi_dsi_panel_parse_vdc_config(struct dsi_panel *panel)
{
	struct dsi_parser_utils *utils = &panel->utils;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	mi_cfg->update_vdc_param_enabled = utils->read_bool(utils->data,
			"mi,update-vdc-param-enabled");
	mi_parse_index(utils, "mi,dsi-on-e9-index", &mi_cfg->dsi_on_e9_index);
	mi_parse_index(utils, "mi,dsi-on-b9-index", &mi_cfg->dsi_on_b9_index);
}

static void mi_dsi_panel_parse_flatmode_config(struct dsi_panel *panel)
{
	struct dsi_parser_utils *utils = &panel->utils;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;

	mi_cfg->flatmode_update_flag = utils->read_bool(utils->data,
			"mi,flatmode-update-flag");
	mi_parse_index(utils, "mi,flatmode-on-b9-index",
			&mi_cfg->flatmode_update_index);
}

int mi_dsi_panel_parse_config(struct dsi_panel *panel)
{
	struct dsi_parser_utils *utils = &panel->utils;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int rc;

	mi_cfg->dsi_panel = panel;

	rc = utils->read_u64(utils->data, "mi,panel-id", &mi_cfg->panel_id);
	if (rc) {
		mi_cfg->panel_id = 0;
		DISP_INFO("mi,panel-id not specified\n");
	} else {
		DISP_INFO("mi,panel-id is 0x%llx\n", mi_cfg->panel_id);
	}

	mi_dsi_panel_parse_esd_gpio_config(panel);
	mi_dsi_panel_parse_hbm_51_ctl_config(panel);
	mi_dsi_panel_parse_dc_config(panel);
	mi_dsi_panel_parse_local_hbm_config(panel);
	mi_dsi_panel_parse_vdc_config(panel);
	mi_dsi_panel_parse_flatmode_config(panel);

	mi_parse_u32(utils, "mi,panel-on-dimming-delay",
			&mi_cfg->panel_on_dimming_delay, 0);

	mi_cfg->aod_nolp_command_enabled = utils->read_bool(utils->data,
			"mi,aod-nolp-command-enabled");
	mi_cfg->timming_switch_wait_for_te = utils->read_bool(utils->data,
			"mi,timming-switch-wait-for-te-flag");

	mi_cfg->aod_bl_51ctl = utils->read_bool(utils->data, "mi,aod-bl-51ctl-flag");
	mi_parse_index(utils, "mi,aod-hbm-51-index", &mi_cfg->aod_hbm_51_index);
	mi_parse_index(utils, "mi,aod-lbm-51-index", &mi_cfg->aod_lbm_51_index);

	mi_cfg->thermal_dimming = utils->read_bool(utils->data,
			"mi,thermal-dimming-flag");
	mi_cfg->is_step_hbm = utils->read_bool(utils->data, "mi,step-hbm-flag");

	mi_parse_u32(utils, "mi,fod-low-brightness-clone-threshold",
			&mi_cfg->fod_low_brightness_clone_threshold, 0);
	mi_parse_u32(utils, "mi,fod-low-brightness-lux-threshold",
			&mi_cfg->fod_low_brightness_lux_threshold, 0);

	/* sensor lux starts at 50000 so a missing sensor update is harmless */
	mi_cfg->feature_val[DISP_FEATURE_SENSOR_LUX] = 50000;
	mi_cfg->fod_low_brightness_allow = false;

	mi_parse_u32(utils, "mi,fod-full-screen-hbm", &mi_cfg->fod_type, 0);

	mi_cfg->nolp_set_backlight_enable = utils->read_bool(utils->data,
			"mi,mdss-dsi-panel-bl-nolp-enable");
	mi_parse_u32(utils, "mi,mdss-dsi-panel-bl-nolp-index",
			&mi_cfg->nolp_bl_index, 0);

	mi_parse_u32(utils, "mi,max-brightness-clone", &mi_cfg->max_brightness_clone,
			DEFAULT_MAX_BRIGHTNESS_CLONE);
	mi_cfg->thermal_max_brightness_clone = mi_cfg->max_brightness_clone;

	/* a brightness clone above this counts as HBM in disp_count */
	mi_parse_u32(utils, "mi,panel-hbm-backlight-threshold",
			&mi_cfg->hbm_backlight_threshold,
			DEFAULT_HBM_BACKLIGHT_THRESHOLD);

	mi_parse_u32(utils, "mi,aod-exit-delay-time", &mi_cfg->aod_exit_delay_time, 0);

	mi_cfg->bl_51ctl_32bit = utils->read_bool(utils->data,
			"mi,bl-51ctl-32bit-flag");
	if (utils->read_u32_array(utils->data, "mi,aod-brightness",
			mi_cfg->aod_bl_val, AOD_LEVEL_MAX))
		memset(mi_cfg->aod_bl_val, 0, sizeof(mi_cfg->aod_bl_val));

	mi_cfg->lhbm_update_flag = utils->read_bool(utils->data,
			"mi,lhbm-update-flag");
	mi_cfg->doze_to_off_command_enabled = utils->read_bool(utils->data,
			"mi,panel-aod-to-off-command-need-enabled");

	mi_cfg->doze_brightness = DOZE_TO_NORMAL;
	mi_cfg->doze_brightness_backup = DOZE_TO_NORMAL;
	mi_cfg->feature_val[DISP_FEATURE_LOCAL_HBM] = LOCAL_HBM_OFF_TO_NORMAL;

	DISP_INFO("[%s] lhbm %d, aod 51ctl %d (32bit %d, lbm 0x%x hbm 0x%x), max clone %u\n",
			panel->name, mi_cfg->local_hbm_enabled, mi_cfg->aod_bl_51ctl,
			mi_cfg->bl_51ctl_32bit, mi_cfg->aod_bl_val[AOD_LBM_LEVEL],
			mi_cfg->aod_bl_val[AOD_HBM_LEVEL], mi_cfg->max_brightness_clone);

	return 0;
}
