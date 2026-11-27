// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#define pr_fmt(fmt) "mi_disp_core:[%s:%d] " fmt, __func__, __LINE__

#include <linux/device.h>
#include <linux/err.h>
#include <linux/slab.h>
#include <linux/proc_fs.h>
#include <linux/debugfs.h>

#include "mi_disp_print.h"
#include "mi_disp_core.h"

static struct disp_core g_disp_core;
static bool g_disp_core_ready;

static char *mi_disp_devnode(const struct device *dev, umode_t *mode)
{
	/* /dev/mi_display/disp_feature */
	return kasprintf(GFP_KERNEL, "%s/%s", MI_DISPLAY_CLASS, dev_name(dev));
}

static const struct class mi_display_class = {
	.name = MI_DISPLAY_CLASS,
	.devnode = mi_disp_devnode,
};

const struct class *mi_disp_get_class(void)
{
	return g_disp_core_ready ? &mi_display_class : NULL;
}

struct disp_core *mi_get_disp_core(void)
{
	return g_disp_core_ready ? &g_disp_core : NULL;
}

int mi_disp_core_init(void)
{
	struct dentry *dir;
	int ret;

	if (g_disp_core_ready)
		return 0;

	ret = class_register(&mi_display_class);
	if (ret) {
		DISP_ERROR("class_register failed for %s, ret=%d\n",
				MI_DISPLAY_CLASS, ret);
		return ret;
	}

	g_disp_core.procfs_dir = proc_mkdir(MI_DISPLAY_PROCFS_DIR, NULL);
	if (!g_disp_core.procfs_dir)
		DISP_WARN("proc_mkdir failed for %s\n", MI_DISPLAY_PROCFS_DIR);

	dir = debugfs_create_dir(MI_DISPLAY_DEBUGFS_DIR, NULL);
	g_disp_core.debugfs_dir = IS_ERR(dir) ? NULL : dir;

	g_disp_core_ready = true;
	DISP_INFO("mi disp_core driver initialized!\n");

	return 0;
}

void mi_disp_core_deinit(void)
{
	if (!g_disp_core_ready)
		return;

	g_disp_core_ready = false;
	debugfs_remove_recursive(g_disp_core.debugfs_dir);
	g_disp_core.debugfs_dir = NULL;
	if (g_disp_core.procfs_dir)
		proc_remove(g_disp_core.procfs_dir);
	g_disp_core.procfs_dir = NULL;
	class_unregister(&mi_display_class);
}
