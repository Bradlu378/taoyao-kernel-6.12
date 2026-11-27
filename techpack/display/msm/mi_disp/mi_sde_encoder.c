// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 *
 * hw_vsync_info: the refresh rate the panel really runs at, measured from
 * the TE / vsync interrupts.
 */

#define pr_fmt(fmt)	"[mi_sde_encoder:%s:%d] " fmt, __func__, __LINE__

#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/spinlock.h>
#include <linux/time.h>

#include "sde_encoder.h"
#include "sde_encoder_phys.h"
#include "sde_connector.h"
#include "dsi_display.h"

#include "mi_disp_feature.h"
#include "mi_disp_print.h"
#include "mi_dsi_display.h"
#include "mi_dsi_panel.h"
#include "mi_sde_encoder.h"

static struct calc_hw_vsync g_calc_hw_vsync[MI_DISP_MAX];
static DEFINE_SPINLOCK(g_calc_hw_vsync_lock);

void mi_sde_encoder_save_vsync_info(struct sde_encoder_phys *phys_enc)
{
	struct sde_encoder_virt *sde_enc;
	struct calc_hw_vsync *calc_vsync;
	struct hw_vsync_info *info;
	unsigned long flags;
	ktime_t current_ktime;
	u32 config_vsync_period_us;
	u32 frame_rate;
	s64 diff_us;

	if (!phys_enc || !phys_enc->parent)
		return;

	sde_enc = to_sde_encoder_virt(phys_enc->parent);
	if (sde_enc->disp_info.intf_type != DRM_MODE_CONNECTOR_DSI)
		return;

	if (sde_enc->disp_info.display_type == SDE_CONNECTOR_PRIMARY)
		calc_vsync = &g_calc_hw_vsync[MI_DISP_PRIMARY];
	else if (sde_enc->disp_info.display_type == SDE_CONNECTOR_SECONDARY)
		calc_vsync = &g_calc_hw_vsync[MI_DISP_SECONDARY];
	else
		return;

	frame_rate = sde_enc->mode_info.frame_rate;
	if (!frame_rate)
		return;

	config_vsync_period_us = USEC_PER_SEC / frame_rate;
	current_ktime = ktime_get();

	spin_lock_irqsave(&g_calc_hw_vsync_lock, flags);

	/* only periods within 10% of the configured one are kept */
	diff_us = ktime_us_delta(current_ktime, calc_vsync->last_timestamp);
	if (diff_us * 10 <= (s64)config_vsync_period_us * 9 ||
	    diff_us * 10 >= (s64)config_vsync_period_us * 11) {
		calc_vsync->last_timestamp = current_ktime;
		goto unlock;
	}

	info = &calc_vsync->vsyc_info[calc_vsync->vsync_count];
	info->config_fps = frame_rate;
	info->timestamp = current_ktime;
	info->real_vsync_period_ns = ktime_to_ns(ktime_sub(current_ktime,
			calc_vsync->last_timestamp));

	calc_vsync->last_timestamp = current_ktime;
	calc_vsync->vsync_count = (calc_vsync->vsync_count + 1) % MAX_VSYNC_COUNT;

unlock:
	spin_unlock_irqrestore(&g_calc_hw_vsync_lock, flags);
}

ssize_t mi_sde_encoder_calc_hw_vsync_info(struct dsi_display *display,
		char *buf, size_t size)
{
	struct calc_hw_vsync *calc_vsync;
	u64 total_vsync_period_ns = 0, valid_total_vsync_period_ns = 0;
	u32 count = 0, valid_count = 0;
	unsigned long flags;
	ktime_t current_time;
	int i, index;
	u32 fps;
	u64 period_ns, fps_x1000;

	if (!display || !display->panel)
		return -EINVAL;

	calc_vsync = &g_calc_hw_vsync[mi_get_disp_id(display)];

	spin_lock_irqsave(&g_calc_hw_vsync_lock, flags);

	index = calc_vsync->vsync_count ? calc_vsync->vsync_count - 1 :
		MAX_VSYNC_COUNT - 1;
	fps = calc_vsync->vsyc_info[index].config_fps;
	current_time = ktime_get();

	for (i = 0; i < MAX_VSYNC_COUNT; i++) {
		struct hw_vsync_info *info = &calc_vsync->vsyc_info[index];

		if (fps && info->config_fps == fps) {
			if (ktime_us_delta(current_time, info->timestamp) <= USEC_PER_SEC) {
				valid_total_vsync_period_ns += info->real_vsync_period_ns;
				valid_count++;
			}
			total_vsync_period_ns += info->real_vsync_period_ns;
			count++;
		}
		index = index ? index - 1 : MAX_VSYNC_COUNT - 1;
	}

	if (valid_count && valid_count > fps / 4)
		period_ns = div64_u64(valid_total_vsync_period_ns, valid_count);
	else if (count)
		period_ns = div64_u64(total_vsync_period_ns, count);
	else
		period_ns = 0;

	/* Multiplying with 1000 to get fps in floating point */
	fps_x1000 = period_ns ? div64_u64((u64)NSEC_PER_SEC * 1000, period_ns) : 0;
	calc_vsync->measured_vsync_period_ns = period_ns;
	calc_vsync->measured_fps_x1000 = fps_x1000;

	spin_unlock_irqrestore(&g_calc_hw_vsync_lock, flags);

	return scnprintf(buf, size,
			"fps: %llu.%03llu vsync_period_ns:%llu panel_mode:%s panel_type:%s\n",
			fps_x1000 / 1000, fps_x1000 % 1000, period_ns,
			display->panel->panel_mode == DSI_OP_VIDEO_MODE ?
			"dsi_video" : "dsi_cmd", display->panel->type);
}

/* every kickoff: panel_kickoff_count of disp_count (mi_dsi_panel_count.c) */
void mi_sde_encoder_calc_fps(struct drm_encoder *encoder)
{
	struct sde_encoder_virt *sde_enc;
	struct dsi_display *display;

	if (!encoder)
		return;

	sde_enc = to_sde_encoder_virt(encoder);
	if (sde_enc->disp_info.intf_type != DRM_MODE_CONNECTOR_DSI)
		return;

	if (sde_enc->disp_info.display_type == SDE_CONNECTOR_PRIMARY)
		display = mi_get_primary_dsi_display();
	else if (sde_enc->disp_info.display_type == SDE_CONNECTOR_SECONDARY)
		display = mi_get_secondary_dsi_display();
	else
		return;

	if (display && display->panel)
		mi_dsi_panel_count_kickoff(display->panel);
}
