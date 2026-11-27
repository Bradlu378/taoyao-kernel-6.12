/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_DISP_DEBUGFS_H_
#define _MI_DISP_DEBUGFS_H_

#include <linux/types.h>

struct disp_display;

#if IS_ENABLED(CONFIG_DEBUG_FS)
int mi_disp_debugfs_init(struct disp_display *dd_ptr, int disp_id);
void mi_disp_debugfs_deinit(struct disp_display *dd_ptr, int disp_id);
bool is_enable_debug_log(void);
#else
static inline int mi_disp_debugfs_init(struct disp_display *dd_ptr, int disp_id)
{
	return 0;
}

static inline void mi_disp_debugfs_deinit(struct disp_display *dd_ptr, int disp_id)
{
}

static inline bool is_enable_debug_log(void)
{
	return false;
}
#endif

#endif /* _MI_DISP_DEBUGFS_H_ */
