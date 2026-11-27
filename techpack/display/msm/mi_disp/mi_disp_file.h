/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_DISP_FILE_H_
#define _MI_DISP_FILE_H_

#include <linux/fs.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/wait.h>

#include <drm/mi_disp.h>

struct disp_feature;

struct disp_feature_client {
	struct disp_feature *df;
	struct list_head link;
	wait_queue_head_t event_wait;
	unsigned long evbit[MI_DISP_MAX][BITS_TO_LONGS(MI_DISP_EVENT_MAX)];
	struct list_head event_list;
	struct mutex event_lock;
	struct mutex client_lock;
	u32 event_space;
};

extern const struct file_operations mi_disp_feature_fops;

#endif /* _MI_DISP_FILE_H_ */
