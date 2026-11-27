// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#define pr_fmt(fmt)	"mi-dsi-display:[%s] " fmt, __func__

#include <linux/backlight.h>
#include <linux/moduleparam.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/wait.h>

#include <drm/drm_device.h>

#include "sde_connector.h"
#include "sde_kms.h"
#include "dsi_display.h"
#include "dsi_mi_display.h"
#include "dsi_panel.h"
#include "mi_disp_feature.h"
#include "mi_disp_print.h"
#include "mi_dsi_display.h"
#include "mi_dsi_panel.h"
#include "mi_sde_encoder.h"

#define MI_CMDLINE_INFO_LEN	64

/* panel white point / cell id the bootloader passes on the command line */
static char oled_wp_info_str[MI_CMDLINE_INFO_LEN];
static char sec_oled_wp_info_str[MI_CMDLINE_INFO_LEN];
static char cell_id_info_str[MI_CMDLINE_INFO_LEN];

module_param_string(oled_wp, oled_wp_info_str, sizeof(oled_wp_info_str), 0600);
MODULE_PARM_DESC(oled_wp, "msm_drm.oled_wp=<wp info> while <wp info> is 'white point info'");
module_param_string(sec_oled_wp, sec_oled_wp_info_str, sizeof(sec_oled_wp_info_str), 0600);
MODULE_PARM_DESC(sec_oled_wp, "msm_drm.sec_oled_wp=<wp info> while <wp info> is 'white point info'");
module_param_string(cell_id, cell_id_info_str, sizeof(cell_id_info_str), 0600);
MODULE_PARM_DESC(cell_id, "msm_drm.cell_id=<cell id> while <cell id> is 'panel cell id'");

int mi_get_disp_id(struct dsi_display *display)
{
	if (display && display->display_type &&
	    !strncmp(display->display_type, "primary", 7))
		return MI_DISP_PRIMARY;

	return MI_DISP_SECONDARY;
}

static struct dsi_display *mi_get_dsi_display(int disp_id)
{
	struct disp_display *dd_ptr = mi_get_disp_display(disp_id);

	if (!dd_ptr || dd_ptr->intf_type != MI_INTF_DSI)
		return NULL;

	return dd_ptr->display;
}

struct dsi_display *mi_get_primary_dsi_display(void)
{
	return mi_get_dsi_display(MI_DISP_PRIMARY);
}

struct dsi_display *mi_get_secondary_dsi_display(void)
{
	return mi_get_dsi_display(MI_DISP_SECONDARY);
}

static struct dsi_panel *mi_display_panel(void *display)
{
	struct dsi_display *dsi_display = display;

	if (!dsi_display || !dsi_display->panel || !dsi_display->panel->mi_cfg)
		return NULL;

	return dsi_display->panel;
}

static bool mi_display_suspended(struct dsi_display *dsi_display)
{
	return dsi_display->drm_dev &&
		sde_kms_is_suspend_blocked(dsi_display->drm_dev);
}

int mi_dsi_display_set_disp_param(void *display, struct disp_feature_ctl *ctl)
{
	struct dsi_display *dsi_display = display;
	struct dsi_panel *panel = mi_display_panel(display);
	int ret;

	if (!panel || !ctl) {
		DISP_ERROR("Invalid display or ctl ptr\n");
		return -EINVAL;
	}

	if (mi_display_suspended(dsi_display) &&
	    mi_dsi_panel_is_need_tx_cmd(ctl->feature_id)) {
		DISP_ERROR("sde_kms is suspended, skip to set_disp_param\n");
		return -EBUSY;
	}

	mi_dsi_acquire_wakelock(panel);
	ret = mi_dsi_panel_set_disp_param(panel, ctl);
	mi_dsi_release_wakelock(panel);

	return ret;
}

ssize_t mi_dsi_display_get_disp_param(void *display, char *buf, size_t size)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel)
		return -EINVAL;

	return mi_dsi_panel_get_disp_param(panel, buf, size);
}

int mi_dsi_display_write_mipi_reg(void *display, const char *buf)
{
	struct dsi_display *dsi_display = display;
	struct dsi_panel *panel = mi_display_panel(display);
	int ret;

	if (!panel)
		return -EINVAL;

	if (mi_display_suspended(dsi_display)) {
		DISP_ERROR("sde_kms is suspended, skip to write mipi register\n");
		return -EBUSY;
	}

	mi_dsi_acquire_wakelock(panel);
	ret = mi_dsi_panel_write_mipi_reg(panel, buf);
	mi_dsi_release_wakelock(panel);

	return ret;
}

ssize_t mi_dsi_display_read_mipi_reg(void *display, char *buf, size_t size)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel)
		return -EINVAL;

	return mi_dsi_panel_read_mipi_reg(panel, buf, size);
}

/*
 * The panel name from msm_drm.dsi_display<n>=<node>:<config>, the way
 * msm-5.4 cut it: after the last ',' and up to the last ':' of the whole
 * parameter ("qcom,mdss_dsi_l9_42_02_0a_dsc_cmd:" gives
 * "mdss_dsi_l9_42_02_0a_dsc_cmd"). NULL without a usable parameter.
 */
static char *mi_dsi_display_get_cmdline_panel_info(struct dsi_display *display)
{
	char *buffer, *pname, *colon;
	char *panel_info = NULL;

	if (!display->boot_disp || !display->boot_disp->boot_param)
		return NULL;

	buffer = kstrdup(display->boot_disp->boot_param, GFP_KERNEL);
	if (!buffer)
		return NULL;

	pname = strrchr(buffer, ',');
	if (pname) {
		pname++;
		colon = strrchr(pname, ':');
		if (colon)
			*colon = '\0';
		panel_info = kstrdup(pname, GFP_KERNEL);
	}

	kfree(buffer);
	return panel_info;
}

ssize_t mi_dsi_display_read_panel_info(void *display, char *buf, size_t size)
{
	struct dsi_display *dsi_display = display;
	const char *pname;
	char *cmdline_name;
	ssize_t ret;

	if (!dsi_display)
		return -EINVAL;

	cmdline_name = mi_dsi_display_get_cmdline_panel_info(dsi_display);
	if (cmdline_name) {
		ret = scnprintf(buf, size, "panel_name=%s\n", cmdline_name);
		kfree(cmdline_name);
		return ret;
	}

	/* no panel on the command line: the node name of the panel in use */
	if (!dsi_display->name)
		return scnprintf(buf, size, "panel_name=%s\n", "null");

	pname = strrchr(dsi_display->name, ',');
	if (pname)
		return scnprintf(buf, size, "panel_name=%s\n", pname + 1);

	return scnprintf(buf, size, "panel_name=%s\n", dsi_display->name);
}

ssize_t mi_dsi_display_read_wp_info(void *display, char *buf, size_t size)
{
	struct dsi_display *dsi_display = display;

	if (!dsi_display)
		return -EINVAL;

	if (mi_get_disp_id(dsi_display) == MI_DISP_PRIMARY)
		return scnprintf(buf, size, "%s\n", oled_wp_info_str);

	return scnprintf(buf, size, "%s\n", sec_oled_wp_info_str);
}

int mi_dsi_display_get_fps(void *display, u32 *fps)
{
	struct dsi_display *dsi_display = display;
	int ret = 0;

	if (!dsi_display || !dsi_display->panel)
		return -EINVAL;

	mutex_lock(&dsi_display->display_lock);
	if (dsi_display->panel->cur_mode)
		*fps = dsi_display->panel->cur_mode->timing.refresh_rate;
	else
		ret = -EINVAL;
	mutex_unlock(&dsi_display->display_lock);

	return ret;
}

int mi_dsi_display_set_doze_brightness(void *display, u32 doze_brightness)
{
	struct dsi_display *dsi_display = display;
	struct dsi_panel *panel = mi_display_panel(display);
	int ret;

	if (!panel)
		return -EINVAL;

	if (mi_display_suspended(dsi_display)) {
		DISP_ERROR("sde_kms is suspended, skip to set doze brightness\n");
		return -EBUSY;
	}

	mutex_lock(&dsi_display->display_lock);
	mi_dsi_acquire_wakelock(panel);
	ret = mi_dsi_panel_set_doze_brightness(panel, doze_brightness);
	mi_dsi_release_wakelock(panel);
	mutex_unlock(&dsi_display->display_lock);

	mi_disp_feature_event_notify_u32(mi_get_disp_id(dsi_display),
			MI_DISP_EVENT_DOZE, doze_brightness);
	mi_disp_feature_sysfs_notify(mi_get_disp_id(dsi_display),
			MI_SYSFS_DOZE_BRIGHTNESS);

	return ret;
}

int mi_dsi_display_get_doze_brightness(void *display, u32 *doze_brightness)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel)
		return -EINVAL;

	return mi_dsi_panel_get_doze_brightness(panel, doze_brightness);
}

int mi_dsi_display_get_brightness(void *display, u32 *brightness)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel)
		return -EINVAL;

	return mi_dsi_panel_get_brightness(panel, brightness);
}

int mi_dsi_display_write_dsi_cmd(void *display, struct dsi_cmd_rw_ctl *ctl)
{
	struct dsi_display *dsi_display = display;
	struct dsi_panel *panel = mi_display_panel(display);
	int ret;

	if (!panel)
		return -EINVAL;

	if (mi_display_suspended(dsi_display)) {
		DISP_ERROR("sde_kms is suspended, skip to write dsi cmd\n");
		return -EBUSY;
	}

	mi_dsi_acquire_wakelock(panel);
	ret = mi_dsi_panel_write_dsi_cmd(panel, ctl);
	mi_dsi_release_wakelock(panel);

	return ret;
}

int mi_dsi_display_read_dsi_cmd(void *display, struct dsi_cmd_rw_ctl *ctl)
{
	struct dsi_display *dsi_display = display;
	struct dsi_panel *panel = mi_display_panel(display);
	int ret;

	if (!panel || !ctl || ctl->tx_len < 7 || !ctl->rx_len)
		return -EINVAL;

	if (mi_display_suspended(dsi_display)) {
		DISP_ERROR("sde_kms is suspended, skip to read dsi cmd\n");
		return -EBUSY;
	}

	mi_dsi_acquire_wakelock(panel);
	/* takes the display and panel locks itself */
	ret = dsi_display_cmd_receive(dsi_display, (const char *)ctl->tx_ptr,
			ctl->tx_len, ctl->rx_ptr, ctl->rx_len, NULL);
	mi_dsi_release_wakelock(panel);

	return ret;
}

int mi_dsi_display_write_dsi_cmd_set(void *display, int type)
{
	struct dsi_display *dsi_display = display;
	struct dsi_panel *panel = mi_display_panel(display);
	int ret;

	if (!panel)
		return -EINVAL;

	if (mi_display_suspended(dsi_display)) {
		DISP_ERROR("sde_kms is suspended, skip to write dsi cmd_set\n");
		return -EBUSY;
	}

	mi_dsi_acquire_wakelock(panel);
	ret = mi_dsi_panel_write_dsi_cmd_set(panel, type);
	mi_dsi_release_wakelock(panel);

	return ret;
}

ssize_t mi_dsi_display_show_dsi_cmd_set_type(void *display, char *buf, size_t size)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel)
		return -EINVAL;

	return mi_dsi_panel_show_dsi_cmd_set_type(panel, buf, size);
}

int mi_dsi_display_set_brightness_clone(void *display, u32 brightness_clone)
{
	struct dsi_display *dsi_display = display;
	struct dsi_panel *panel = mi_display_panel(display);
	struct mi_dsi_panel_cfg *mi_cfg;
	struct disp_feature_ctl ctl;
	int ret;

	if (!panel)
		return -EINVAL;

	mi_cfg = panel->mi_cfg;
	mi_cfg->real_brightness_clone = brightness_clone;

	/* without thermal dimming in the HAL, the thermal cap applies here */
	if (!mi_cfg->thermal_dimming) {
		if (mi_cfg->is_step_hbm) {
			if (mi_cfg->thermal_max_brightness_clone < 2046) {
				if (brightness_clone > mi_cfg->thermal_max_brightness_clone)
					brightness_clone = mi_cfg->thermal_max_brightness_clone;
			} else if (mi_cfg->thermal_max_brightness_clone == 2046) {
				memset(&ctl, 0, sizeof(ctl));
				ctl.feature_id = DISP_FEATURE_HBM;
				ctl.feature_val = FEATURE_OFF;
				mi_dsi_display_set_disp_param(dsi_display, &ctl);
			}
		} else if (brightness_clone > mi_cfg->thermal_max_brightness_clone) {
			brightness_clone = mi_cfg->thermal_max_brightness_clone;
		}
	}

	ret = mi_dsi_panel_set_brightness_clone(panel, brightness_clone);

	mi_disp_feature_event_notify_u32(mi_get_disp_id(dsi_display),
			MI_DISP_EVENT_BRIGHTNESS_CLONE, brightness_clone);
	mi_disp_feature_sysfs_notify(mi_get_disp_id(dsi_display),
			MI_SYSFS_BRIGHTNESS_CLONE);

	return ret;
}

int mi_dsi_display_get_brightness_clone(void *display, u32 *brightness_clone)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel)
		return -EINVAL;

	return mi_dsi_panel_get_brightness_clone(panel, brightness_clone);
}

int mi_dsi_display_get_max_brightness_clone(void *display,
		u32 *max_brightness_clone)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel) {
		DISP_ERROR("Invalid display ptr\n");
		return -EINVAL;
	}

	return mi_dsi_panel_get_max_brightness_clone(panel, max_brightness_clone);
}

int mi_dsi_display_get_feature_val(void *display, struct disp_feature_ctl *ctl)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel) {
		DISP_ERROR("Invalid display ptr\n");
		return -EINVAL;
	}

	return mi_dsi_panel_get_feature_val(panel, ctl);
}

ssize_t mi_dsi_display_get_disp_count(void *display, char *buf, size_t size)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel)
		return -EINVAL;

	return mi_dsi_panel_get_disp_count(panel, buf, size);
}

int mi_dsi_display_set_disp_count(void *display, const char *buf)
{
	struct dsi_panel *panel = mi_display_panel(display);

	if (!panel)
		return -EINVAL;

	return mi_dsi_panel_set_disp_count(panel, buf);
}

ssize_t mi_dsi_display_get_hw_vsync_info(void *display, char *buf, size_t size)
{
	if (!display)
		return -EINVAL;

	return mi_sde_encoder_calc_hw_vsync_info(display, buf, size);
}

ssize_t mi_dsi_display_cell_id_read(void *display, char *buf, size_t size)
{
	if (!display)
		return -EINVAL;

	return scnprintf(buf, size, "%s\n", cell_id_info_str);
}

bool mi_dsi_display_is_doze_full_brightness_supported(void *display)
{
	struct dsi_panel *panel = mi_display_panel(display);

	return panel && panel->mi_cfg->aod_bl_51ctl;
}

bool mi_dsi_display_doze_ready(void *display, u32 doze_brightness)
{
	struct dsi_display *dsi_display = display;

	if (!dsi_display || !dsi_display->panel)
		return true;

	if (doze_brightness == DOZE_TO_NORMAL)
		return dsi_panel_initialized(dsi_display->panel);

	return is_aod_and_panel_initialized(dsi_display->panel);
}

int mi_dsi_display_esd_irq_ctrl(struct dsi_display *display, bool enable)
{
	int ret;

	if (!display || !display->panel)
		return -EINVAL;

	ret = mi_dsi_panel_esd_irq_ctrl(display->panel, enable);
	if (ret)
		DISP_ERROR("[%s] failed to set esd irq, rc=%d\n", display->name, ret);

	return ret;
}

void mi_dsi_display_wakeup_pending_doze_work(struct dsi_display *display)
{
	struct disp_display *dd_ptr;

	if (!display)
		return;

	dd_ptr = mi_get_disp_display(mi_get_disp_id(display));
	if (!dd_ptr || dd_ptr->display != display)
		return;

	if (atomic_read(&dd_ptr->pending_doze_cnt)) {
		DISP_INFO("%s display wake up pending doze brightness work\n",
				display->display_type);
		wake_up_all(&dd_ptr->pending_wq);
	}
}

void mi_dsi_display_update_backlight(struct dsi_display *display)
{
	struct sde_connector *c_conn;

	if (!display || !display->drm_conn)
		return;

	c_conn = to_sde_connector(display->drm_conn);
	if (c_conn->bl_device)
		backlight_update_status(c_conn->bl_device);
}

/* ------------------------------------------------------------------------ */
/* dsi_display hooks (dsi_mi_display.h)                                     */
/* ------------------------------------------------------------------------ */

int dsi_mi_display_register(void)
{
	return mi_disp_feature_init();
}

void dsi_mi_display_unregister(void)
{
	mi_disp_feature_deinit();
}

void dsi_mi_display_init(struct dsi_display *display)
{
	int ret;

	/*
	 * Parent is the disp_feature device, as on msm-5.4: the HALs, the
	 * device's init scripts and its SELinux labels use
	 * /sys/devices/virtual/mi_display/disp_feature/disp-DSI-<n>.
	 */
	ret = mi_disp_feature_attach_display(display, mi_get_disp_id(display),
			MI_INTF_DSI, NULL);
	if (ret)
		DISP_ERROR("failed to attach %s display(%s intf), rc=%d\n",
				get_disp_id_name(mi_get_disp_id(display)),
				get_disp_intf_type_name(MI_INTF_DSI), ret);
}

void dsi_mi_display_deinit(struct dsi_display *display)
{
	if (display->panel)
		mi_dsi_panel_cancel_works(display->panel);

	mi_disp_feature_detach_display(display, mi_get_disp_id(display),
			MI_INTF_DSI);
}

void dsi_mi_display_fps_changed(struct dsi_display *display)
{
	int disp_id = mi_get_disp_id(display);
	u32 fps;

	if (!display->panel || !display->panel->cur_mode)
		return;

	fps = display->panel->cur_mode->timing.refresh_rate;
	mi_disp_feature_event_notify_u32(disp_id, MI_DISP_EVENT_FPS, fps);
	mi_disp_feature_sysfs_notify(disp_id, MI_SYSFS_DYNAMIC_FPS);
	mi_dsi_panel_count_fps_switch(display->panel, fps);
}

void dsi_mi_display_power_event(struct dsi_display *display, int power_mode)
{
	struct dsi_panel *panel = display->panel;

	if (!panel || !panel->mi_cfg)
		return;

	/* backlight writes were held back while dozing with the 51ctl panels */
	if (power_mode == SDE_MODE_DPMS_ON && panel->mi_cfg->bl_need_update)
		mi_dsi_display_update_backlight(display);

	mi_disp_feature_event_notify_u32(mi_get_disp_id(display),
			MI_DISP_EVENT_POWER, (u32)power_mode);

	mi_dsi_display_wakeup_pending_doze_work(display);
}
