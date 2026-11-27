// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 *
 * Panel usage statistics of the stock msm-5.4 msm_drm.ko (taoyao HyperOS,
 * 5.4.289): /sys/class/mi_display/disp-DSI-<n>/disp_count and the
 * /sys/hwconf/hw_mon "display" items. Xiaomi's userspace reads disp_count,
 * keeps it, and writes it back after a reboot, so the counts survive.
 * Rebuilt from that module (mi_dsi_panel_count_init(), _state_count(),
 * _active/_backlight/_hbm/_fps_count(), _get/_set_disp_count() and
 * mi_sde_encoder_calc_fps()); the per display statics of 5.4 are kept per
 * panel here, and all of it is serialized by mi_count_lock.
 */

#define pr_fmt(fmt) "mi_dsi_panel_count:[%s:%d] " fmt, __func__, __LINE__

#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mutex.h>
#include <linux/string.h>
#include <linux/timekeeping.h>

#include "dsi_panel.h"

#include "mi_disp_print.h"
#include "mi_dsi_panel.h"
#include "mi_dsi_panel_count.h"
#include "mi_hwconf_manager.h"

/* the backlight level above which 5.4 counts "bl_level_high" */
#define MI_COUNT_BL_HIGH_LEVEL		1535
#define MI_COUNT_DAY_SECONDS		86400ULL
/* RTC jumps of more than 10 years restart the day count */
#define MI_COUNT_MAX_RTC_GAP		(3650ULL * MI_COUNT_DAY_SECONDS)
/* kickoffs per "panel_refresh" unit */
#define MI_COUNT_KICKOFF_UNIT		60

#define MI_COUNT_VALUE_LEN		64

/* written and parsed back as is (the stock sscanf() takes the same format) */
#define MI_DISP_COUNT_FMT			\
	"panel_active=%llu\n"			\
	"panel_kickoff_count=%llu\n"		\
	"kernel_boottime=%llu\n"		\
	"kernel_rtctime=%llu\n"			\
	"kernel_days=%llu\n"			\
	"bl_duration=%llu\n"			\
	"bl_level_integral=%llu\n"		\
	"bl_highlevel_duration=%llu\n"		\
	"bl_lowlevel_duration=%llu\n"		\
	"hbm_duration=%llu\n"			\
	"hbm_times=%llu\n"			\
	"fps60_times=%llu\n"			\
	"fps90_times=%llu\n"			\
	"fps120_times=%llu\n"			\
	"record_end=%llu\n"

#define MI_DISP_COUNT_FIELDS	15

static DEFINE_MUTEX(mi_count_lock);

static const char * const hwmon_key_fps[PANEL_COUNT_FPS_NUM] = {
	[PANEL_COUNT_FPS_60] = "60fps_times",
	[PANEL_COUNT_FPS_90] = "90fps_times",
	[PANEL_COUNT_FPS_120] = "120fps_times",
};

/* the hw_mon items, in the order 5.4 registers them */
static const char * const hwmon_keys[] = {
	"panel_active",
	"panel_refresh",
	"kernel_boottime",
	"kernel_days",
	"bl_level_avg",
	"bl_level_high",
	"bl_level_low",
	"hbm_duration",
	"hbm_times",
	"60fps_times",
	"90fps_times",
	"120fps_times",
};

static struct mi_dsi_panel_count *mi_count(struct dsi_panel *panel)
{
	return (panel && panel->mi_cfg) ? &panel->mi_cfg->count : NULL;
}

/* HWMON_CONPONENT_NAME of 5.4 */
static const char *mi_count_hwmon_name(struct dsi_panel *panel)
{
	return (panel->type && !strcmp(panel->type, "primary")) ?
		"display" : "display2";
}

/* update_count_info() of 5.4 */
static void mi_count_update_info(struct dsi_panel *panel, const char *key,
		u64 value)
{
	char ch[MI_COUNT_VALUE_LEN];

	snprintf(ch, sizeof(ch), "%llu", value);
	update_hw_monitor_info(mi_count_hwmon_name(panel), key, ch);
}

static u64 mi_count_boottime_seconds(void)
{
	return div_u64(ktime_get_boottime_ns(), NSEC_PER_SEC);
}

static u64 mi_count_rtc_seconds(void)
{
	struct timespec64 ts;

	ktime_get_real_ts64(&ts);
	return ts.tv_sec > 0 ? (u64)ts.tv_sec : 0;
}

static void mi_dsi_panel_active_count(struct dsi_panel *panel, int enable)
{
	struct mi_dsi_panel_count *c = mi_count(panel);
	u64 now, rtc, diff;

	if (enable) {
		if (!c->panel_active_count_enable) {
			c->timestamp_panel_on = get_jiffies_64();
			c->panel_active_count_enable = true;
		}
		return;
	}

	if (!c->panel_active_count_enable)
		return;

	now = get_jiffies_64();
	if (time_after64(now, c->timestamp_panel_on))
		c->panel_active += now - c->timestamp_panel_on;

	mi_count_update_info(panel, "panel_active", div_u64(c->panel_active, HZ));
	mi_count_update_info(panel, "panel_refresh",
			div_u64(atomic64_read(&c->kickoff_count), MI_COUNT_KICKOFF_UNIT));
	mi_count_update_info(panel, "kernel_boottime",
			c->boottime + mi_count_boottime_seconds());

	/* whole days of RTC time since bootRTCtime go to bootdays */
	rtc = mi_count_rtc_seconds();
	if (!c->bootRTCtime || rtc <= c->bootRTCtime) {
		c->bootRTCtime = rtc;
	} else {
		diff = rtc - c->bootRTCtime;
		if (diff > MI_COUNT_MAX_RTC_GAP) {
			c->bootRTCtime = rtc;
		} else if (diff > MI_COUNT_DAY_SECONDS) {
			c->bootdays += div_u64(diff, MI_COUNT_DAY_SECONDS);
			c->bootRTCtime = rtc - (diff % MI_COUNT_DAY_SECONDS);
		}
	}
	mi_count_update_info(panel, "kernel_days", c->bootdays);

	c->panel_active_count_enable = false;
}

static void mi_dsi_panel_backlight_count(struct dsi_panel *panel, u32 bl_lvl)
{
	struct mi_dsi_panel_count *c = mi_count(panel);
	u64 now = get_jiffies_64();
	u64 duration;

	if (!c->last_bl_start) {
		c->last_bl_level = bl_lvl;
		c->last_bl_start = now;
		return;
	}

	if (c->last_bl_level) {
		duration = now - c->last_bl_start;
		c->bl_level_integral += duration * c->last_bl_level;
		c->bl_duration += duration;
		if (c->last_bl_level > MI_COUNT_BL_HIGH_LEVEL)
			c->bl_highlevel_duration += duration;
		else
			c->bl_lowlevel_duration += duration;
	}

	c->last_bl_level = bl_lvl;
	c->last_bl_start = now;

	if (bl_lvl)
		return;

	if (c->bl_duration)
		mi_count_update_info(panel, "bl_level_avg",
				div64_u64(c->bl_level_integral, c->bl_duration));
	mi_count_update_info(panel, "bl_level_high",
			div_u64(c->bl_highlevel_duration, HZ));
	mi_count_update_info(panel, "bl_level_low",
			div_u64(c->bl_lowlevel_duration, HZ));
}

/* HBM is a brightness clone above mi,panel-hbm-backlight-threshold */
static void mi_dsi_panel_hbm_count(struct dsi_panel *panel, u32 brightness_clone)
{
	struct mi_dsi_panel_count *c = mi_count(panel);
	u64 now;

	if (brightness_clone > panel->mi_cfg->hbm_backlight_threshold) {
		if (c->hbm_enter_flag) {
			c->hbm_enter_flag = false;
			c->time_hbm_on = get_jiffies_64();
			c->hbm_exit_flag = true;
		}
		return;
	}

	if (!c->hbm_exit_flag)
		return;

	now = get_jiffies_64();
	c->hbm_enter_flag = true;
	c->hbm_exit_flag = false;
	if (time_after64(now, c->time_hbm_on)) {
		c->hbm_duration += div_u64(now - c->time_hbm_on, HZ);
		c->hbm_times++;
	}

	mi_count_update_info(panel, "hbm_duration", c->hbm_duration);
	mi_count_update_info(panel, "hbm_times", c->hbm_times);
}

static void mi_dsi_panel_fps_count(struct dsi_panel *panel, u32 fps)
{
	struct mi_dsi_panel_count *c = mi_count(panel);
	u32 index, cur;
	u64 now;

	switch (fps) {
	case 60:
		index = PANEL_COUNT_FPS_60;
		break;
	case 90:
		index = PANEL_COUNT_FPS_90;
		break;
	case 120:
		index = PANEL_COUNT_FPS_120;
		break;
	default:
		index = PANEL_COUNT_FPS_OTHER;
		break;
	}

	if (c->fps_first_into_flag) {
		c->fps_first_into_flag = false;
		c->timestamp_fps = get_jiffies_64();
		c->fps_timing_index = index;
		return;
	}

	cur = c->fps_timing_index;
	if (index == cur)
		return;

	if (cur < PANEL_COUNT_FPS_NUM) {
		now = get_jiffies_64();
		if (time_after64(now, c->timestamp_fps))
			c->fps_times[cur] += div_u64(now - c->timestamp_fps, HZ);
		mi_count_update_info(panel, hwmon_key_fps[cur], c->fps_times[cur]);
	}

	c->timestamp_fps = get_jiffies_64();
	c->fps_timing_index = index;
}

void mi_dsi_panel_state_count(struct dsi_panel *panel, int type, int value)
{
	if (!mi_count(panel))
		return;

	mutex_lock(&mi_count_lock);
	switch (type) {
	case PANEL_COUNT_ACTIVE:
		mi_dsi_panel_active_count(panel, value);
		break;
	case PANEL_COUNT_BACKLIGHT:
		mi_dsi_panel_backlight_count(panel, value);
		break;
	case PANEL_COUNT_HBM:
		mi_dsi_panel_hbm_count(panel, value);
		break;
	case PANEL_COUNT_FPS:
		mi_dsi_panel_fps_count(panel, value);
		break;
	default:
		break;
	}
	mutex_unlock(&mi_count_lock);
}

/* a refresh rate switch of the mode set, counted while the panel is on */
void mi_dsi_panel_count_fps_switch(struct dsi_panel *panel, u32 fps)
{
	struct mi_dsi_panel_count *c = mi_count(panel);

	if (!c)
		return;

	mutex_lock(&mi_count_lock);
	if (c->panel_active_count_enable)
		mi_dsi_panel_fps_count(panel, fps);
	mutex_unlock(&mi_count_lock);
}

/* from mi_dsi_panel_init(): the panel is on from the bootloader */
void mi_dsi_panel_count_init(struct dsi_panel *panel)
{
	struct mi_dsi_panel_count *c = mi_count(panel);
	const char *name;
	int i;

	if (!c)
		return;

	name = mi_count_hwmon_name(panel);

	mutex_lock(&mi_count_lock);
	c->panel_active_count_enable = false;
	c->panel_active = 0;
	atomic64_set(&c->kickoff_count, 0);
	c->bl_duration = 0;
	c->bl_level_integral = 0;
	c->bl_highlevel_duration = 0;
	c->bl_lowlevel_duration = 0;
	c->hbm_duration = 0;
	c->hbm_times = 0;
	memset(c->fps_times, 0, sizeof(c->fps_times));
	/* the initial values of the 5.4 statics */
	c->hbm_enter_flag = true;
	c->fps_first_into_flag = true;

	register_hw_monitor_info(name);
	for (i = 0; i < ARRAY_SIZE(hwmon_keys); i++)
		add_hw_monitor_info(name, hwmon_keys[i], "0");

	mi_dsi_panel_active_count(panel, 1);
	mutex_unlock(&mi_count_lock);
}

/* every frame kickoff, from sde_encoder_kickoff() */
void mi_dsi_panel_count_kickoff(struct dsi_panel *panel)
{
	struct mi_dsi_panel_count *c = mi_count(panel);

	if (c)
		atomic64_inc(&c->kickoff_count);
}

ssize_t mi_dsi_panel_get_disp_count(struct dsi_panel *panel, char *buf,
		size_t size)
{
	struct mi_dsi_panel_count *c = mi_count(panel);
	ssize_t count;

	if (!c || !buf)
		return -EINVAL;

	mutex_lock(&mi_count_lock);
	count = scnprintf(buf, size, MI_DISP_COUNT_FMT,
			c->panel_active,
			(u64)atomic64_read(&c->kickoff_count),
			c->boottime + mi_count_boottime_seconds(),
			c->bootRTCtime,
			c->bootdays,
			c->bl_duration,
			c->bl_level_integral,
			c->bl_highlevel_duration,
			c->bl_lowlevel_duration,
			c->hbm_duration,
			c->hbm_times,
			c->fps_times[PANEL_COUNT_FPS_60],
			c->fps_times[PANEL_COUNT_FPS_90],
			c->fps_times[PANEL_COUNT_FPS_120],
			0ULL);
	mutex_unlock(&mi_count_lock);

	return count;
}

/* the saved counts of the previous boots, in the disp_count format */
int mi_dsi_panel_set_disp_count(struct dsi_panel *panel, const char *buf)
{
	struct mi_dsi_panel_count *c = mi_count(panel);
	char ch[MI_COUNT_VALUE_LEN];
	const char *name;
	u64 v[MI_DISP_COUNT_FIELDS] = { 0 };
	u64 rtc, diff, days = 0;
	int i;

	if (!c || !buf)
		return -EINVAL;

	if (sscanf(buf, MI_DISP_COUNT_FMT, &v[0], &v[1], &v[2], &v[3], &v[4],
			&v[5], &v[6], &v[7], &v[8], &v[9], &v[10], &v[11],
			&v[12], &v[13], &v[14]) != MI_DISP_COUNT_FIELDS)
		return -EINVAL;

	name = mi_count_hwmon_name(panel);

	mutex_lock(&mi_count_lock);

	/* v[3]: the saved kernel_rtctime, v[4]: the saved kernel_days */
	rtc = mi_count_rtc_seconds();
	if (rtc <= v[3]) {
		c->bootRTCtime = v[3];
	} else {
		diff = rtc - v[3];
		if (diff > MI_COUNT_MAX_RTC_GAP) {
			c->bootRTCtime = rtc;
		} else if (diff > MI_COUNT_DAY_SECONDS) {
			days = div_u64(diff, MI_COUNT_DAY_SECONDS);
			c->bootRTCtime = rtc - (diff % MI_COUNT_DAY_SECONDS);
		} else {
			c->bootRTCtime = v[3];
		}
	}

	c->panel_active = v[0];
	mi_count_update_info(panel, "panel_active", div_u64(c->panel_active, HZ));
	atomic64_set(&c->kickoff_count, v[1]);
	mi_count_update_info(panel, "panel_refresh",
			div_u64(v[1], MI_COUNT_KICKOFF_UNIT));
	c->boottime = v[2];
	mi_count_update_info(panel, "kernel_boottime", c->boottime);
	c->bootdays = v[4] + days;
	mi_count_update_info(panel, "kernel_days", c->bootdays);

	c->bl_duration = v[5];
	c->bl_level_integral = v[6];
	if (c->bl_duration)
		mi_count_update_info(panel, "bl_level_avg",
				div64_u64(c->bl_level_integral, c->bl_duration));
	/* 5.4 reports the restored durations in jiffies here */
	c->bl_highlevel_duration = v[7];
	mi_count_update_info(panel, "bl_level_high", c->bl_highlevel_duration);
	c->bl_lowlevel_duration = v[8];
	mi_count_update_info(panel, "bl_level_low", c->bl_lowlevel_duration);
	c->hbm_duration = v[9];
	mi_count_update_info(panel, "hbm_duration", c->hbm_duration);
	c->hbm_times = v[10];
	mi_count_update_info(panel, "hbm_times", c->hbm_times);

	/*
	 * 5.4 adds (not updates) the fps items here, which leaves the
	 * registered ones as they are.
	 */
	for (i = 0; i < PANEL_COUNT_FPS_NUM; i++) {
		c->fps_times[i] = v[11 + i];
		snprintf(ch, sizeof(ch), "%llu", c->fps_times[i]);
		add_hw_monitor_info(name, hwmon_key_fps[i], ch);
	}

	mutex_unlock(&mi_count_lock);

	return 0;
}
