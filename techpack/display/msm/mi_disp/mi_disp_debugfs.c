// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#define pr_fmt(fmt) "mi-disp-debugfs:[%s:%d] " fmt, __func__, __LINE__

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#include <drm/mi_disp.h>

#include "mi_disp_print.h"
#include "mi_disp_core.h"
#include "mi_disp_debugfs.h"
#include "mi_disp_feature.h"
#include "mi_dsi_panel.h"
#include "mi_sde_connector.h"

#define DEBUG_LOG_DEBUGFS_NAME	"debug_log"
#define FOD_TEST_DEBUGFS_NAME	"fod_test"

static const char * const esd_sw_str[MI_DISP_MAX] = {
	[MI_DISP_PRIMARY] = "esd_sw_prim",
	[MI_DISP_SECONDARY] = "esd_sw_sec",
};

struct disp_debugfs_t {
	bool debug_log_created;
	bool enable_debug_log;
	struct dentry *fod_test;
	int users;
};

static struct disp_debugfs_t disp_debugfs;

bool is_enable_debug_log(void)
{
	return disp_debugfs.enable_debug_log;
}

static ssize_t mi_disp_debugfs_esd_sw_write(struct file *file,
		const char __user *p, size_t count, loff_t *ppos)
{
	struct disp_display *dd_ptr = file->private_data;
	char *input;
	int ret = 0;

	if (!dd_ptr || dd_ptr->intf_type != MI_INTF_DSI || !dd_ptr->display)
		return -EINVAL;

	if (!count || count > 64)
		return -EINVAL;

	input = memdup_user_nul(p, count);
	if (IS_ERR(input))
		return PTR_ERR(input);

	DISP_INFO("[esd-test]input: %s\n", input);

	if (!strncmp(input, "1", 1) || !strncmp(input, "on", 2) ||
	    !strncmp(input, "true", 4)) {
		DISP_INFO("[esd-test]panel esd irq trigging\n");
		ret = mi_sde_connector_debugfs_esd_sw_trigger(dd_ptr->display);
	}

	kfree(input);
	return ret ? ret : count;
}

static const struct file_operations esd_sw_debugfs_fops = {
	.open	= simple_open,
	.write	= mi_disp_debugfs_esd_sw_write,
};

static ssize_t mi_disp_debugfs_fod_test_write(struct file *file,
		const char __user *p, size_t count, loff_t *ppos)
{
	char *input, *input_dup, *token;
	int down_sleep_ms = 0, up_sleep_ms = 0, retry_count = 0;
	int ret = 0, i;

	if (!count || count > 64)
		return -EINVAL;

	input_dup = memdup_user_nul(p, count);
	if (IS_ERR(input_dup))
		return PTR_ERR(input_dup);

	DISP_INFO("[fod-test]input: %s\n", input_dup);

	/* "<down sleep ms> <up sleep ms> <count>" */
	input = strim(input_dup);
	token = strsep(&input, " ");
	if (!token || kstrtoint(token, 10, &down_sleep_ms))
		goto parse_err;

	if (!input)
		goto parse_err;
	input = skip_spaces(input);
	token = strsep(&input, " ");
	if (!token || kstrtoint(token, 10, &up_sleep_ms))
		goto parse_err;

	if (!input)
		goto parse_err;
	input = skip_spaces(input);
	if (kstrtoint(input, 10, &retry_count))
		goto parse_err;

	down_sleep_ms = clamp(down_sleep_ms, 0, 5000);
	up_sleep_ms = clamp(up_sleep_ms, 0, 5000);
	retry_count = clamp(retry_count, 0, 1000);

	for (i = 0; i < retry_count; i++) {
		mi_disp_set_fod_queue_work(1, true);
		msleep(down_sleep_ms);
		mi_disp_set_fod_queue_work(0, true);
		msleep(up_sleep_ms);
	}
	goto exit;

parse_err:
	DISP_ERROR("input buffer conversion failed\n");
	ret = -EINVAL;
exit:
	kfree(input_dup);
	return ret ? ret : count;
}

static const struct file_operations fod_test_debugfs_fops = {
	.open	= simple_open,
	.write	= mi_disp_debugfs_fod_test_write,
};

int mi_disp_debugfs_init(struct disp_display *dd_ptr, int disp_id)
{
	struct disp_core *disp_core = mi_get_disp_core();
	struct dentry *dentry;

	if (!dd_ptr || !disp_core || !disp_core->debugfs_dir)
		return -EINVAL;

	if (dd_ptr->intf_type != MI_INTF_DSI || !is_support_disp_id(disp_id))
		return -EINVAL;

	if (!disp_debugfs.debug_log_created) {
		debugfs_create_bool(DEBUG_LOG_DEBUGFS_NAME, 0644,
				disp_core->debugfs_dir,
				&disp_debugfs.enable_debug_log);
		disp_debugfs.debug_log_created = true;
	}

	dentry = debugfs_create_file(esd_sw_str[disp_id], 0200,
			disp_core->debugfs_dir, dd_ptr, &esd_sw_debugfs_fops);
	dd_ptr->esd_sw_dentry = IS_ERR(dentry) ? NULL : dentry;

	if (!disp_debugfs.fod_test && disp_id == MI_DISP_PRIMARY) {
		dentry = debugfs_create_file(FOD_TEST_DEBUGFS_NAME, 0200,
				disp_core->debugfs_dir, dd_ptr, &fod_test_debugfs_fops);
		disp_debugfs.fod_test = IS_ERR(dentry) ? NULL : dentry;
	}

	disp_debugfs.users++;

	return 0;
}

void mi_disp_debugfs_deinit(struct disp_display *dd_ptr, int disp_id)
{
	if (!dd_ptr || !dd_ptr->esd_sw_dentry)
		return;

	debugfs_remove(dd_ptr->esd_sw_dentry);
	dd_ptr->esd_sw_dentry = NULL;

	if (disp_id == MI_DISP_PRIMARY) {
		debugfs_remove(disp_debugfs.fod_test);
		disp_debugfs.fod_test = NULL;
	}

	/* the debug_log node goes with the directory in mi_disp_core_deinit */
	if (disp_debugfs.users > 0)
		disp_debugfs.users--;
}
