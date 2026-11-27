/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_DISP_PROCFS_H_
#define _MI_DISP_PROCFS_H_

struct disp_display;

/* /proc/mi_display/{mipi_rw,tx_cmd_set}_{prim,sec} */
int mi_disp_procfs_init(struct disp_display *dd_ptr, int disp_id);
void mi_disp_procfs_deinit(struct disp_display *dd_ptr, int disp_id);

#endif /* _MI_DISP_PROCFS_H_ */
