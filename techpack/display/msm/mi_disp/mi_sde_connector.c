// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 *
 * Connector side of mi_disp: the ESD error interrupt, the local HBM
 * (under-display fingerprint) sequencing and the per-frame feature fences.
 */

#define pr_fmt(fmt) "mi_sde_connector:[%s:%d] " fmt, __func__, __LINE__

#include <linux/gpio.h>
#include <linux/interrupt.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <drm/sde_drm.h>

#include "msm_drv.h"
#include "sde_connector.h"
#include "sde_dbg.h"
#include "sde_encoder.h"
#include "sde_trace.h"
#include "dsi_display.h"
#include "dsi_panel.h"

#include "mi_cooling_device.h"
#include "mi_disp_feature.h"
#include "mi_disp_print.h"
#include "mi_dsi_display.h"
#include "mi_dsi_panel.h"
#include "mi_sde_connector.h"

/* a latched edge fires as soon as the interrupt is re-enabled */
#define MI_ESD_IRQ_SETTLE_MS	50

static struct dsi_display *mi_conn_dsi_display(struct sde_connector *c_conn)
{
	struct dsi_display *display = _sde_connector_get_display(c_conn);

	if (!display || !display->panel || !display->panel->mi_cfg)
		return NULL;

	return display;
}

/* ------------------------------------------------------------------------ */
/* esd error interrupt                                                      */
/* ------------------------------------------------------------------------ */

static bool mi_esd_err_asserted(struct mi_dsi_panel_cfg *mi_cfg)
{
	bool active_high = mi_cfg->esd_err_irq_flags &
		(IRQF_TRIGGER_RISING | IRQF_TRIGGER_HIGH);

	return !!gpio_get_value_cansleep(mi_cfg->esd_err_irq_gpio) == active_high;
}

static irqreturn_t mi_esd_err_irq_handle(int irq, void *data)
{
	struct sde_connector *c_conn = data;
	struct dsi_display *display = mi_conn_dsi_display(c_conn);
	struct mi_dsi_panel_cfg *mi_cfg;
	struct drm_event event;
	int power_mode;

	if (!display) {
		DISP_ERROR("invalid display/panel\n");
		return IRQ_HANDLED;
	}

	mi_cfg = display->panel->mi_cfg;

	if (ktime_ms_delta(ktime_get(), mi_cfg->esd_err_enable_time) < MI_ESD_IRQ_SETTLE_MS &&
	    !mi_esd_err_asserted(mi_cfg)) {
		DISP_INFO("%s display stale esd irq ignored\n", display->display_type);
		return IRQ_HANDLED;
	}

	DISP_INFO("%s display esd irq trigging\n", display->display_type);

	dsi_panel_acquire_panel_lock(display->panel);
	mi_dsi_panel_esd_irq_ctrl_locked(display->panel, false);

	if (!dsi_panel_initialized(display->panel)) {
		DISP_ERROR("%s display panel not initialized!\n", display->display_type);
		dsi_panel_release_panel_lock(display->panel);
		return IRQ_HANDLED;
	}

	if (atomic_read(&display->panel->esd_recovery_pending)) {
		DISP_INFO("%s display ESD recovery already pending\n",
				display->display_type);
		dsi_panel_release_panel_lock(display->panel);
		return IRQ_HANDLED;
	}

	if (c_conn->panel_dead) {
		DISP_INFO("%s display already notify PANEL_DEAD\n", display->display_type);
		dsi_panel_release_panel_lock(display->panel);
		return IRQ_HANDLED;
	}

	atomic_set(&display->panel->esd_recovery_pending, 1);
	power_mode = display->panel->power_mode;
	dsi_panel_release_panel_lock(display->panel);

	DISP_INFO("%s display, power_mode (%d)\n", display->display_type, power_mode);

	if (power_mode == SDE_MODE_DPMS_ON || power_mode == SDE_MODE_DPMS_LP1) {
		sde_connector_report_panel_dead(c_conn, false);
	} else {
		c_conn->panel_dead = true;
		event.type = DRM_EVENT_PANEL_DEAD;
		event.length = sizeof(bool);
		msm_mode_object_event_notify(&c_conn->base.base, c_conn->base.dev,
				&event, (u8 *)&c_conn->panel_dead);
		SDE_EVT32(SDE_EVTLOG_ERROR);
		DISP_ERROR("%s display esd irq check failed report PANEL_DEAD conn_id: %d\n",
				display->display_type, c_conn->base.base.id);
	}

	return IRQ_HANDLED;
}

static void mi_sde_connector_register_esd_irq(struct sde_connector *c_conn,
		struct dsi_display *display)
{
	struct mi_dsi_panel_cfg *mi_cfg = display->panel->mi_cfg;
	int rc;

	if (mi_cfg->esd_err_irq <= 0 || mi_cfg->esd_err_irq_requested)
		return;

	/* left disabled until the panel is on, see mi_dsi_panel_esd_irq_ctrl */
	rc = request_threaded_irq(mi_cfg->esd_err_irq, NULL, mi_esd_err_irq_handle,
			mi_cfg->esd_err_irq_flags | IRQF_ONESHOT | IRQF_NO_AUTOEN,
			"esd_err_irq", c_conn);
	if (rc) {
		DISP_ERROR("%s display register esd irq failed, rc=%d\n",
				display->display_type, rc);
		return;
	}

	mi_cfg->esd_err_irq_requested = true;
	mi_cfg->esd_err_enabled = false;
	DISP_INFO("%s display register esd irq success\n", display->display_type);
}

int mi_sde_connector_debugfs_esd_sw_trigger(void *display)
{
	struct dsi_display *dsi_display = display;
	struct sde_connector *c_conn;
	struct drm_event event;
	int power_mode;

	if (!dsi_display || !dsi_display->panel || !dsi_display->drm_conn) {
		DISP_ERROR("invalid display/panel/drm_conn ptr\n");
		return -EINVAL;
	}

	c_conn = to_sde_connector(dsi_display->drm_conn);

	if (!dsi_panel_initialized(dsi_display->panel)) {
		DISP_ERROR("Panel not initialized\n");
		return -EINVAL;
	}

	if (atomic_read(&dsi_display->panel->esd_recovery_pending)) {
		DISP_INFO("[esd-test]ESD recovery already pending\n");
		return 0;
	}

	if (c_conn->panel_dead) {
		DISP_INFO("panel_dead is true, return!\n");
		return 0;
	}

	atomic_set(&dsi_display->panel->esd_recovery_pending, 1);
	power_mode = dsi_display->panel->power_mode;
	DISP_INFO("[esd-test]%s display, power_mode (%d)\n",
			dsi_display->display_type, power_mode);

	if (power_mode == SDE_MODE_DPMS_ON || power_mode == SDE_MODE_DPMS_LP1) {
		sde_connector_report_panel_dead(c_conn, false);
	} else {
		c_conn->panel_dead = true;
		event.type = DRM_EVENT_PANEL_DEAD;
		event.length = sizeof(bool);
		msm_mode_object_event_notify(&c_conn->base.base, c_conn->base.dev,
				&event, (u8 *)&c_conn->panel_dead);
	}

	return 0;
}

/* ------------------------------------------------------------------------ */
/* local HBM                                                                */
/* ------------------------------------------------------------------------ */

static int mi_sde_get_fod_hbm_target_brightness(struct dsi_display *display)
{
	struct dsi_panel *panel = display->panel;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	int target = LOCAL_HBM_TARGET_BRIGHTNESS_WHITE_1000NIT;
	int lux = mi_cfg->feature_val[DISP_FEATURE_SENSOR_LUX];

	if (!mi_cfg->feature_val[DISP_FEATURE_LOW_BRIGHTNESS_FOD] ||
	    !mi_cfg->fod_low_brightness_allow)
		return target;

	if (is_aod_and_panel_initialized(panel) ||
	    panel->power_mode == SDE_MODE_DPMS_OFF) {
		if (lux < (int)mi_cfg->fod_low_brightness_lux_threshold)
			target = LOCAL_HBM_TARGET_BRIGHTNESS_WHITE_110NIT;
	} else if (mi_cfg->brightness_clone < mi_cfg->fod_low_brightness_clone_threshold &&
		   lux < (int)mi_cfg->fod_low_brightness_lux_threshold) {
		target = LOCAL_HBM_TARGET_BRIGHTNESS_WHITE_110NIT;
	}

	return target;
}

int mi_sde_connector_panel_ctl(struct drm_connector *connector, u32 op_code)
{
	struct sde_connector *c_conn = to_sde_connector(connector);
	struct dsi_display *dsi_display = mi_conn_dsi_display(c_conn);
	struct mi_dsi_panel_cfg *mi_cfg;
	struct disp_feature_ctl ctl;
	struct dsi_panel *panel;
	bool hlpm;
	int ret;

	if (!dsi_display) {
		DISP_ERROR("invalid display/panel ptr\n");
		return -EINVAL;
	}

	if (mi_get_disp_id(dsi_display) != MI_DISP_PRIMARY)
		return -EINVAL;

	panel = dsi_display->panel;
	mi_cfg = panel->mi_cfg;
	memset(&ctl, 0, sizeof(ctl));

	mutex_lock(&panel->panel_lock);

	/* in AOD without the FOD animation the "HLPM" (AOD) variant is used */
	hlpm = is_aod_and_panel_initialized(panel) &&
		(!mi_cfg->fod_anim_layer_enabled ||
		 mi_cfg->panel_state == PANEL_STATE_DOZE_HIGH ||
		 mi_cfg->panel_state == PANEL_STATE_DOZE_LOW);

	switch (op_code) {
	case MI_FOD_HBM_ON:
		if (!mi_cfg->local_hbm_enabled) {
			ctl.feature_id = DISP_FEATURE_HBM_FOD;
			ctl.feature_val = FEATURE_ON;
			break;
		}

		ctl.feature_id = DISP_FEATURE_LOCAL_HBM;
		if (mi_cfg->feature_val[DISP_FEATURE_FP_STATUS] == HEART_RATE_START) {
			ctl.feature_val = LOCAL_HBM_NORMAL_GREEN_500NIT;
			mi_cfg->local_hbm_target = LOCAL_HBM_TARGET_BRIGHTNESS_GREEN_500NIT;
			break;
		}

		mi_cfg->local_hbm_target = mi_sde_get_fod_hbm_target_brightness(dsi_display);
		if (mi_cfg->feature_val[DISP_FEATURE_FP_STATUS] == ENROLL_START)
			mi_cfg->local_hbm_target = LOCAL_HBM_TARGET_BRIGHTNESS_WHITE_1000NIT;

		if (mi_cfg->local_hbm_target == LOCAL_HBM_TARGET_BRIGHTNESS_WHITE_110NIT)
			ctl.feature_val = hlpm ? LOCAL_HBM_HLPM_WHITE_110NIT :
				LOCAL_HBM_NORMAL_WHITE_110NIT;
		else
			ctl.feature_val = hlpm ? LOCAL_HBM_HLPM_WHITE_1000NIT :
				LOCAL_HBM_NORMAL_WHITE_1000NIT;
		break;
	case MI_FOD_HBM_OFF:
		if (!mi_cfg->local_hbm_enabled) {
			ctl.feature_id = DISP_FEATURE_HBM_FOD;
			ctl.feature_val = FEATURE_OFF;
			break;
		}

		ctl.feature_id = DISP_FEATURE_LOCAL_HBM;
		if (!is_aod_and_panel_initialized(panel))
			ctl.feature_val = LOCAL_HBM_OFF_TO_NORMAL;
		else if (mi_cfg->feature_val[DISP_FEATURE_FP_STATUS] == AUTH_STOP)
			ctl.feature_val = LOCAL_HBM_OFF_TO_NORMAL_BACKLIGHT_RESTORE;
		else if (mi_cfg->fod_anim_layer_enabled)
			ctl.feature_val = LOCAL_HBM_OFF_TO_NORMAL_BACKLIGHT;
		else if (mi_cfg->doze_brightness == DOZE_BRIGHTNESS_HBM)
			ctl.feature_val = LOCAL_HBM_OFF_TO_HLPM;
		else if (mi_cfg->doze_brightness == DOZE_BRIGHTNESS_LBM)
			ctl.feature_val = LOCAL_HBM_OFF_TO_LLPM;
		else
			ctl.feature_val = LOCAL_HBM_OFF_TO_NORMAL_BACKLIGHT_RESTORE;
		break;
	case MI_FOD_AOD_TO_NORMAL:
		ctl.feature_id = DISP_FEATURE_AOD_TO_NORMAL;
		ctl.feature_val = FEATURE_ON;
		break;
	case MI_FOD_NORMAL_TO_AOD:
		ctl.feature_id = DISP_FEATURE_AOD_TO_NORMAL;
		ctl.feature_val = FEATURE_OFF;
		break;
	default:
		mutex_unlock(&panel->panel_lock);
		return -EINVAL;
	}

	mutex_unlock(&panel->panel_lock);

	SDE_ATRACE_BEGIN("mi_sde_connector_panel_ctl");
	ret = mi_dsi_display_set_disp_param(dsi_display, &ctl);
	SDE_ATRACE_END("mi_sde_connector_panel_ctl");

	return ret;
}

static void mi_sde_connector_fod_ui_ready(struct dsi_display *display, int type,
		int value)
{
	struct mi_dsi_panel_cfg *mi_cfg = display->panel->mi_cfg;

	if (mi_get_disp_id(display) != MI_DISP_PRIMARY)
		return;

	if (type == 1) { /* HBM */
		if (value == 0)
			mi_cfg->fod_ui_ready &= ~0x01;
		else if (value == 1)
			mi_cfg->fod_ui_ready |= 0x01;
	}

	if (type == 2) { /* ICON */
		if (value == 0) {
			if (mi_cfg->local_hbm_enabled)
				mi_cfg->fod_ui_ready &= ~0x07;
			else
				mi_cfg->fod_ui_ready &= ~0x02;
		} else if (value == 1) {
			if (!mi_cfg->local_hbm_enabled)
				mi_cfg->fod_ui_ready |= 0x02;
			else if (mi_cfg->local_hbm_target == LOCAL_HBM_TARGET_BRIGHTNESS_WHITE_110NIT)
				mi_cfg->fod_ui_ready |= 0x07;
			else
				/* Local HBM only monitor ICON layer */
				mi_cfg->fod_ui_ready |= 0x03;
		}
	}

	DISP_INFO("%s display fod_ui_ready notify=%u\n", display->display_type,
			mi_cfg->fod_ui_ready);

	mi_disp_feature_event_notify_u32(mi_get_disp_id(display), MI_DISP_EVENT_FOD,
			mi_cfg->fod_ui_ready);
}

static void mi_sde_connector_fod_lhbm_notify(struct dsi_display *display, int fod_btn)
{
	struct mi_dsi_panel_cfg *mi_cfg = display->panel->mi_cfg;
	bool icon = fod_btn == 1;

	if (mi_get_disp_id(display) != MI_DISP_PRIMARY)
		return;

	if (mi_cfg->last_fod_icon != icon) {
		if (icon) {
			/*
			 * With local hbm, it will enable after first frame tx
			 * complete, so skip fod notify before local fod hbm enabled.
			 */
			if (mi_cfg->local_hbm_enabled &&
			    !mi_cfg->fod_hbm_layer_enabled)
				return;

			SDE_ATRACE_BEGIN("mi_sde_connector_fod_ui_ready");
			mi_sde_connector_fod_ui_ready(display, 2, 1);
			SDE_ATRACE_END("mi_sde_connector_fod_ui_ready");
		} else {
			mi_sde_connector_fod_ui_ready(display, 2, 0);
		}
	}
	mi_cfg->last_fod_icon = icon;
}

static int mi_sde_connector_fod_lhbm(struct dsi_display *display, bool from_touch,
		int fod_btn)
{
	struct drm_connector *connector = display->drm_conn;
	struct mi_dsi_panel_cfg *mi_cfg = display->panel->mi_cfg;
	struct sde_connector *c_conn;
	int rc = 0;

	if (!connector)
		return -EINVAL;

	c_conn = to_sde_connector(connector);

	DISP_INFO("mi_sde_connector_fod_lhbm=%d\n", fod_btn == 1);

	if (fod_btn == 1) {
		if (mi_cfg->fod_hbm_layer_enabled)
			return 0;

		if (!c_conn->allow_bl_update) {
			/* Wait first frame tx done */
			DISP_INFO("LHBM on !allow_bl_update\n");
			mi_cfg->pending_lhbm_state = 1;
			return -ENODEV;
		}

		if (!mi_cfg->pending_lhbm_state && !from_touch) {
			DISP_INFO("LHBM on from display skip\n");
			return -EINVAL;
		}

		rc = mi_sde_connector_panel_ctl(connector, MI_FOD_HBM_ON);
		if (!rc) {
			mi_cfg->fod_hbm_layer_enabled = true;
			mi_cfg->pending_lhbm_state = 0;
		} else if (rc == -ENODEV) {
			DISP_INFO("LHBM on !panel_initialized rc=%d\n", rc);
			mi_cfg->pending_lhbm_state = 1;
		} else {
			DISP_INFO("LHBM on failed rc=%d\n", rc);
		}
	} else {
		mi_cfg->pending_lhbm_state = 0;
		if (mi_cfg->fod_hbm_layer_enabled) {
			rc = mi_sde_connector_panel_ctl(connector, MI_FOD_HBM_OFF);
			mi_cfg->fod_hbm_layer_enabled = false;
		}
	}

	return rc;
}

enum {
	FOD_WORK_INIT = 0,
	FOD_WORK_DOING = 1,
	FOD_WORK_DONE = 2,
};

struct fod_work_data {
	struct dsi_display *display;
	bool from_touch;
	int fod_btn;
};

static atomic_t fod_work_status = ATOMIC_INIT(FOD_WORK_INIT);
static atomic_t touch_current_status = ATOMIC_INIT(-1);
static atomic_t touch_last_status = ATOMIC_INIT(-1);
static int last_queued_fod_btn = -1;
static bool ignore_fod_btn;
/*
 * Makes "store the press for the running/queued worker" (touch path) and
 * "nothing new arrived, mark the work done" (worker) atomic with respect to
 * each other: FOD_WORK_DOING is set under fod_status_lock at queue time and
 * deduplication checks last_queued_fod_btn rather than touch_current_status,
 * so a fast finger-up arriving before the finger-down worker runs is coalesced
 * instead of skipped.
 */
static DEFINE_SPINLOCK(fod_status_lock);

static void mi_disp_set_fod_work_handler(struct kthread_work *work)
{
	struct disp_work *cur_work = container_of(work, struct disp_work, work);
	struct fod_work_data *fod_data = cur_work->data;
	struct dsi_display *display = fod_data->display;
	unsigned long flags;
	bool done;
	int cur;
	int rc;

	if (!fod_data->from_touch) {
		DISP_DEBUG("not from touch, fod_btn(%d)\n", fod_data->fod_btn);
		if (fod_data->fod_btn == 0) {
			spin_lock_irqsave(&fod_status_lock, flags);
			atomic_set(&touch_current_status, 0);
			atomic_set(&touch_last_status, 0);
			last_queued_fod_btn = 0;
			ignore_fod_btn = false;
			spin_unlock_irqrestore(&fod_status_lock, flags);
			mi_sde_connector_fod_lhbm_notify(display, 0);
		}

		rc = mi_sde_connector_fod_lhbm(display, false, fod_data->fod_btn);

		if (fod_data->fod_btn == 1) {
			if (rc == -ENODEV)
				DISP_INFO("LHBM on deferred until panel init\n");
			else if (rc)
				DISP_ERROR("LHBM on failed rc=%d, not notify\n", rc);
			else
				mi_sde_connector_fod_lhbm_notify(display, 1);
		}
		goto exit;
	}

	/* coalesce the presses touch reported while a request was queued/running */
	do {
		cur = atomic_read(&touch_last_status);
		atomic_set(&touch_current_status, cur);

		if (cur == 0)
			mi_sde_connector_fod_lhbm_notify(display, 0);

		rc = mi_sde_connector_fod_lhbm(display, true, cur);

		if (cur == 1) {
			if (rc == -ENODEV)
				DISP_INFO("LHBM on deferred until panel init\n");
			else if (rc)
				DISP_ERROR("LHBM on failed rc=%d, not notify\n", rc);
			else
				mi_sde_connector_fod_lhbm_notify(display, 1);
		}

		spin_lock_irqsave(&fod_status_lock, flags);
		done = atomic_read(&touch_last_status) == cur;
		if (done)
			atomic_set(&fod_work_status, FOD_WORK_DONE);
		spin_unlock_irqrestore(&fod_status_lock, flags);
	} while (!done);

exit:
	kfree(cur_work);
	DISP_DEBUG("fod work handler done\n");
}

int mi_disp_set_fod_queue_work(u32 fod_btn, bool from_touch)
{
	struct dsi_display *display = mi_get_primary_dsi_display();
	struct disp_display *dd_ptr = mi_get_disp_display(MI_DISP_PRIMARY);
	struct mi_dsi_panel_cfg *mi_cfg;
	struct fod_work_data *fod_data;
	struct disp_work *cur_work;
	unsigned long flags;
	int fp_state;

	if (!display || !display->panel || !display->panel->mi_cfg ||
	    !dd_ptr || !dd_ptr->fod_worker) {
		DISP_ERROR("invalid params\n");
		return -EINVAL;
	}

	mi_cfg = display->panel->mi_cfg;
	fp_state = mi_cfg->feature_val[DISP_FEATURE_FP_STATUS];

	if (from_touch) {
		spin_lock_irqsave(&fod_status_lock, flags);
		if (ignore_fod_btn) {
			if (fod_btn == 0) {
				ignore_fod_btn = false;
				spin_unlock_irqrestore(&fod_status_lock, flags);
				DISP_INFO("clear ignore fod btn state\n");
				return 0;
			}
			spin_unlock_irqrestore(&fod_status_lock, flags);
			return 0;
		}

		/*
		 * With the screen on, the composer shows the FOD animation layer
		 * before the sensor may light; a press without it is not a
		 * fingerprint request. Only once the composer reports layers.
		 */
		if (READ_ONCE(display->panel->power_mode) == SDE_MODE_DPMS_ON &&
		    last_queued_fod_btn <= 0 && fod_btn == 1 &&
		    mi_cfg->mi_layer_seen && !mi_cfg->fod_anim_layer_enabled) {
			ignore_fod_btn = true;
			spin_unlock_irqrestore(&fod_status_lock, flags);
			DISP_INFO("ignore fod_btn due to fod anim is disable!\n");
			return 0;
		}

		if ((fp_state == ENROLL_STOP || fp_state == AUTH_STOP ||
		     fp_state == HEART_RATE_STOP) && fod_btn == 1) {
			spin_unlock_irqrestore(&fod_status_lock, flags);
			DISP_INFO("fp_state=%d, skip\n", fp_state);
			return 0;
		}

		/* the queued/running worker picks this up before it marks itself done */
		if (atomic_read(&fod_work_status) == FOD_WORK_DOING) {
			atomic_set(&touch_last_status, fod_btn);
			last_queued_fod_btn = fod_btn;
			spin_unlock_irqrestore(&fod_status_lock, flags);
			DISP_DEBUG("work doing: new fod_btn(%u), coalesce\n", fod_btn);
			return 0;
		}

		if (last_queued_fod_btn == (int)fod_btn) {
			spin_unlock_irqrestore(&fod_status_lock, flags);
			DISP_DEBUG("from touch fod_btn(%u), skip\n", fod_btn);
			return 0;
		}

		cur_work = kzalloc(sizeof(*cur_work) + sizeof(*fod_data), GFP_ATOMIC);
		if (!cur_work) {
			spin_unlock_irqrestore(&fod_status_lock, flags);
			return -ENOMEM;
		}

		atomic_set(&touch_last_status, fod_btn);
		last_queued_fod_btn = fod_btn;
		atomic_set(&fod_work_status, FOD_WORK_DOING);
		spin_unlock_irqrestore(&fod_status_lock, flags);
		DISP_DEBUG("from touch fod_btn=%u\n", fod_btn);
	} else {
		if ((fp_state == ENROLL_STOP || fp_state == AUTH_STOP ||
		     fp_state == HEART_RATE_STOP) && fod_btn == 1) {
			DISP_INFO("fp_state=%d, skip\n", fp_state);
			return 0;
		}

		cur_work = kzalloc(sizeof(*cur_work) + sizeof(*fod_data), GFP_ATOMIC);
		if (!cur_work)
			return -ENOMEM;
	}

	fod_data = (struct fod_work_data *)(cur_work + 1);
	fod_data->display = display;
	fod_data->from_touch = from_touch;
	fod_data->fod_btn = fod_btn;

	kthread_init_work(&cur_work->work, mi_disp_set_fod_work_handler);
	cur_work->dd_ptr = dd_ptr;
	cur_work->wq = &dd_ptr->pending_wq;
	cur_work->data = fod_data;

	DISP_INFO("fod_queue_work: fod_btn(%u), from_touch(%d)\n", fod_btn, from_touch);
	kthread_queue_work(dd_ptr->fod_worker, &cur_work->work);

	return 0;
}
EXPORT_SYMBOL_GPL(mi_disp_set_fod_queue_work);

/* ------------------------------------------------------------------------ */
/* per frame fences                                                         */
/* ------------------------------------------------------------------------ */

static void mi_sde_connector_gir_fence(struct sde_connector *c_conn,
		struct dsi_display *dsi_display)
{
	struct dsi_panel *panel = dsi_display->panel;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	bool gir_on = READ_ONCE(mi_cfg->gir_enabled);
	int feat = READ_ONCE(mi_cfg->feature_val[DISP_FEATURE_GIR]);
	int type = -1;

	if (likely((gir_on && feat != FEATURE_OFF) ||
		   (!gir_on && feat != FEATURE_ON)))
		return;

	mutex_lock(&panel->panel_lock);
	if (!mi_cfg->gir_enabled && mi_cfg->feature_val[DISP_FEATURE_GIR] == FEATURE_ON) {
		if (is_aod_and_panel_initialized(panel)) {
			DISP_INFO("In aod or panel not initialized, skip set GIR on\n");
		} else {
			type = DSI_CUSTOM_CMD_SET_MI_FLAT_MODE_ON;
			mi_cfg->gir_enabled = true;
		}
	} else if (mi_cfg->gir_enabled &&
		   mi_cfg->feature_val[DISP_FEATURE_GIR] == FEATURE_OFF) {
		type = DSI_CUSTOM_CMD_SET_MI_FLAT_MODE_OFF;
		mi_cfg->gir_enabled = false;
	}

	if (type >= 0) {
		SDE_ATRACE_BEGIN("DISP_FEATURE_GIR");
		mi_dsi_panel_tx(panel, type);
	}
	mutex_unlock(&panel->panel_lock);

	if (type >= 0) {
		sde_encoder_wait_for_event(c_conn->encoder, MSM_ENC_VBLANK);
		SDE_ATRACE_END("DISP_FEATURE_GIR");
	}
}

static void mi_sde_connector_dc_fence(struct sde_connector *c_conn,
		struct dsi_display *dsi_display)
{
	struct dsi_panel *panel = dsi_display->panel;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	bool dc_on;
	int feat;
	int type = -1;

	/* only the DC panels that sync their DC commands to the TE */
	if (!mi_cfg->dc_sync_te_flag)
		return;

	dc_on = READ_ONCE(mi_cfg->dc_enabled);
	feat = READ_ONCE(mi_cfg->feature_val[DISP_FEATURE_DC]);
	if (likely((dc_on && feat != FEATURE_OFF) ||
		   (!dc_on && feat != FEATURE_ON)))
		return;

	mutex_lock(&panel->panel_lock);
	if (!mi_cfg->dc_enabled && mi_cfg->feature_val[DISP_FEATURE_DC] == FEATURE_ON) {
		if (is_aod_and_panel_initialized(panel)) {
			DISP_INFO("In aod or panel not initialized, skip set DC on\n");
		} else {
			type = DSI_CUSTOM_CMD_SET_MI_DC_ON;
			mi_cfg->dc_enabled = true;
		}
	} else if (mi_cfg->dc_enabled &&
		   mi_cfg->feature_val[DISP_FEATURE_DC] == FEATURE_OFF) {
		type = DSI_CUSTOM_CMD_SET_MI_DC_OFF;
		mi_cfg->dc_enabled = false;
	}

	if (type >= 0) {
		SDE_ATRACE_BEGIN("DISP_FEATURE_DC");
		mi_dsi_panel_tx(panel, type);
	}
	mutex_unlock(&panel->panel_lock);

	if (type >= 0) {
		sde_encoder_wait_for_event(c_conn->encoder, MSM_ENC_VBLANK);
		SDE_ATRACE_END("DISP_FEATURE_DC");
	}
}

static void mi_sde_connector_fod_hbm_fence(struct sde_connector *c_conn,
		struct dsi_display *dsi_display)
{
	struct dsi_panel *panel = dsi_display->panel;
	struct mi_dsi_panel_cfg *mi_cfg = panel->mi_cfg;
	u32 layer_type = READ_ONCE(mi_cfg->mi_layer_type);

	if (layer_type & MI_DIMLAYER_FOD_ANIM) {
		if (!mi_cfg->fod_anim_layer_enabled && !mi_cfg->fod_hbm_layer_enabled &&
		    c_conn->allow_bl_update) {
			mi_cfg->fod_anim_layer_enabled = true;
			if (is_aod_and_panel_initialized(panel))
				mi_sde_connector_panel_ctl(&c_conn->base, MI_FOD_AOD_TO_NORMAL);
		}
	} else if (mi_cfg->fod_anim_layer_enabled) {
		mi_cfg->fod_anim_layer_enabled = false;
		if (is_aod_and_panel_initialized(panel) && (layer_type & MI_DIMLAYER_AOD))
			mi_sde_connector_panel_ctl(&c_conn->base, MI_FOD_NORMAL_TO_AOD);
	}
}

void mi_sde_connector_pre_kickoff(struct drm_connector *connector)
{
	struct sde_connector *c_conn;
	struct dsi_display *dsi_display;

	if (!connector)
		return;

	c_conn = to_sde_connector(connector);
	if (c_conn->connector_type != DRM_MODE_CONNECTOR_DSI)
		return;

	dsi_display = mi_conn_dsi_display(c_conn);
	if (!dsi_display || mi_get_disp_id(dsi_display) != MI_DISP_PRIMARY)
		return;

	mi_sde_connector_gir_fence(c_conn, dsi_display);
	mi_sde_connector_dc_fence(c_conn, dsi_display);
	mi_sde_connector_fod_hbm_fence(c_conn, dsi_display);
}

void mi_sde_connector_update_layer_state(struct drm_connector *connector,
		u32 mi_layer_type)
{
	struct sde_connector *c_conn;
	struct dsi_display *dsi_display;
	struct mi_dsi_panel_cfg *mi_cfg;

	if (!connector)
		return;

	c_conn = to_sde_connector(connector);
	if (c_conn->connector_type != DRM_MODE_CONNECTOR_DSI)
		return;

	dsi_display = mi_conn_dsi_display(c_conn);
	if (!dsi_display)
		return;

	mi_cfg = dsi_display->panel->mi_cfg;
	WRITE_ONCE(mi_cfg->mi_layer_type, mi_layer_type);
	if (mi_layer_type)
		mi_cfg->mi_layer_seen = true;
}

/* ------------------------------------------------------------------------ */
/* sde_connector hooks                                                      */
/* ------------------------------------------------------------------------ */

void mi_sde_connector_bridge_enabled(struct drm_connector *connector)
{
	struct sde_connector *c_conn;
	struct dsi_display *display;

	if (!connector)
		return;

	c_conn = to_sde_connector(connector);
	display = mi_conn_dsi_display(c_conn);
	if (!display)
		return;

	/* wake up pending work to set doze brightness */
	mi_dsi_display_wakeup_pending_doze_work(display);

	/* a finger that came down before the first frame */
	if (display->panel->mi_cfg->pending_lhbm_state)
		mi_disp_set_fod_queue_work(1, false);
}

void mi_sde_connector_backlight_event(struct sde_connector *c_conn, u32 brightness)
{
	struct dsi_display *display = mi_conn_dsi_display(c_conn);

	if (!display)
		return;

	mi_disp_feature_event_notify_u32(mi_get_disp_id(display),
			MI_DISP_EVENT_BACKLIGHT, brightness);
}

int mi_sde_connector_get_brightness(struct sde_connector *c_conn)
{
	struct dsi_display *display = mi_conn_dsi_display(c_conn);

	return display ? display->panel->mi_cfg->last_bl_level : 0;
}

void mi_sde_connector_init(struct sde_connector *c_conn)
{
	struct dsi_display *display;

	if (!c_conn || c_conn->connector_type != DRM_MODE_CONNECTOR_DSI ||
	    c_conn->shared)
		return;

	display = mi_conn_dsi_display(c_conn);
	if (!display)
		return;

	mi_sde_connector_register_esd_irq(c_conn, display);

	if (c_conn->bl_device)
		mi_sde_backlight_setup(c_conn);
}

void mi_sde_connector_deinit(struct sde_connector *c_conn)
{
	struct dsi_display *display;
	struct mi_dsi_panel_cfg *mi_cfg;

	if (!c_conn || c_conn->connector_type != DRM_MODE_CONNECTOR_DSI ||
	    c_conn->shared)
		return;

	display = mi_conn_dsi_display(c_conn);
	if (!display)
		return;

	mi_sde_backlight_cleanup(c_conn);

	mi_cfg = display->panel->mi_cfg;
	if (mi_cfg->esd_err_irq_requested) {
		/* drop the wake and enable references before freeing it */
		mi_dsi_panel_esd_irq_ctrl(display->panel, false);
		free_irq(mi_cfg->esd_err_irq, c_conn);
		mi_cfg->esd_err_irq_requested = false;
		mi_cfg->esd_err_enabled = false;
	}
}
