/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_DISP_FEATURE_H_
#define _MI_DISP_FEATURE_H_

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>

#include <drm/mi_disp.h>

#define DISP_FEATURE_DEVICE_NAME "disp_feature"

enum disp_intf_type {
	MI_INTF_DSI = 0,
	MI_INTF_DP = 1,
	MI_INTF_HDMI = 2,
	MI_INTF_MAX,
};

struct disp_display;

struct disp_work {
	struct kthread_work work;
	struct kthread_delayed_work delayed_work;
	struct disp_display *dd_ptr;
	wait_queue_head_t *wq;
	void *data;
};

/**
 * struct disp_display - per display (primary/secondary) mi_disp state
 * @dev:              /sys/class/mi_display/disp-<intf>-<id>
 * @display:          the struct dsi_display
 * @worker:           runs non-blocking feature and doze requests
 * @fod_worker:       runs local HBM on/off requests from touch
 * @pending_wq:       doze brightness requests wait here for AOD
 * @pending_doze_cnt: number of doze brightness requests waiting
 */
struct disp_display {
	struct device *dev;
	void *display;
	int intf_type;
	int disp_id;
	struct kthread_worker *worker;
	struct kthread_worker *fod_worker;
	wait_queue_head_t pending_wq;
	atomic_t pending_doze_cnt;
	struct proc_dir_entry *mipi_rw_proc;
	struct proc_dir_entry *tx_cmd_set_proc;
	struct dentry *esd_sw_dentry;
};

struct disp_feature {
	u32 version;
	dev_t dev_id;
	struct cdev cdev;
	struct device *pdev;
	struct disp_display d_display[MI_DISP_MAX];
	struct list_head client_list;
	spinlock_t client_spinlock;
};

struct disp_pending_event {
	struct list_head link;
	/* must stay last: ends in the flexible data[] payload */
	struct disp_event_resp event;
};

struct disp_feature_ctl {
	u32 feature_id;
	int feature_val;
	u32 tx_len;
	u8 *tx_ptr;
	u32 rx_len;
	u8 *rx_ptr;
};

struct dsi_cmd_rw_ctl {
	u8 tx_state;
	u32 tx_len;
	u8 *tx_ptr;
	u8 rx_state;
	u32 rx_len;
	u8 *rx_ptr;
};

enum disp_sysfs_node {
	MI_SYSFS_DISP_PARAM = 0,
	MI_SYSFS_DYNAMIC_FPS = 1,
	MI_SYSFS_DOZE_BRIGHTNESS = 2,
	MI_SYSFS_BRIGHTNESS_CLONE = 3,
	MI_SYSFS_MAX,
};

static inline bool is_support_disp_intf_type(int intf_type)
{
	return intf_type >= MI_INTF_DSI && intf_type < MI_INTF_MAX;
}

static inline const char *get_disp_intf_type_name(int intf_type)
{
	switch (intf_type) {
	case MI_INTF_DSI:
		return "DSI";
	case MI_INTF_DP:
		return "DP";
	case MI_INTF_HDMI:
		return "HDMI";
	default:
		return "Unknown";
	}
}

static inline const char *get_disp_sysfs_node_name(int sysfs_node)
{
	switch (sysfs_node) {
	case MI_SYSFS_DISP_PARAM:
		return "disp_param";
	case MI_SYSFS_DYNAMIC_FPS:
		return "dynamic_fps";
	case MI_SYSFS_DOZE_BRIGHTNESS:
		return "doze_brightness";
	case MI_SYSFS_BRIGHTNESS_CLONE:
		return "brightness_clone";
	default:
		return NULL;
	}
}

struct disp_feature *mi_get_disp_feature(void);
struct disp_display *mi_get_disp_display(int disp_id);

int mi_disp_feature_attach_display(void *display, int disp_id, int intf_type,
		struct device *parent);
int mi_disp_feature_detach_display(void *display, int disp_id, int intf_type);

void mi_disp_feature_event_notify(struct disp_event *event, u8 *payload);
void mi_disp_feature_event_notify_u32(int disp_id, u32 type, u32 value);
void mi_disp_feature_sysfs_notify(int disp_id, int sysfs_node);

int mi_disp_feature_init(void);
void mi_disp_feature_deinit(void);

#endif /* _MI_DISP_FEATURE_H_ */
