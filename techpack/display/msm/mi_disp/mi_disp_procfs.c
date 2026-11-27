// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#define pr_fmt(fmt) "mi-disp-procfs:[%s:%d] " fmt, __func__, __LINE__

#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <drm/mi_disp.h>

#include "mi_disp_print.h"
#include "mi_disp_core.h"
#include "mi_disp_feature.h"
#include "mi_disp_procfs.h"
#include "mi_dsi_display.h"

static const char * const mipi_rw_str[MI_DISP_MAX] = {
	[MI_DISP_PRIMARY] = "mipi_rw_prim",
	[MI_DISP_SECONDARY] = "mipi_rw_sec",
};

static const char * const tx_cmd_set_str[MI_DISP_MAX] = {
	[MI_DISP_PRIMARY] = "tx_cmd_set_prim",
	[MI_DISP_SECONDARY] = "tx_cmd_set_sec",
};

static char *mi_disp_procfs_get_input(const char __user *buf, size_t count)
{
	char *input;

	if (!count || count > PAGE_SIZE)
		return ERR_PTR(-EINVAL);

	input = memdup_user_nul(buf, count);
	if (IS_ERR(input))
		return input;

	return input;
}

static ssize_t mi_disp_procfs_tx_cmd_set_write(struct file *filp,
		const char __user *buf, size_t count, loff_t *ppos)
{
	struct disp_display *dd_ptr = pde_data(file_inode(filp));
	char *input;
	int type;
	int ret;

	if (!dd_ptr || !dd_ptr->display)
		return -EINVAL;

	input = mi_disp_procfs_get_input(buf, count);
	if (IS_ERR(input))
		return PTR_ERR(input);

	ret = kstrtoint(strim(input), 10, &type);
	if (ret) {
		DISP_ERROR("input buffer conversion failed\n");
		ret = -EINVAL;
		goto exit;
	}

	ret = mi_dsi_display_write_dsi_cmd_set(dd_ptr->display, type);

exit:
	kfree(input);
	return ret ? ret : count;
}

static int mi_disp_procfs_tx_cmd_set_show(struct seq_file *m, void *v)
{
	struct disp_display *dd_ptr = m->private;
	char *buf;
	ssize_t ret;

	if (!dd_ptr || !dd_ptr->display)
		return -EINVAL;

	buf = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = mi_dsi_display_show_dsi_cmd_set_type(dd_ptr->display, buf, PAGE_SIZE);
	if (ret > 0)
		seq_printf(m, "%s\n", buf);
	else
		seq_puts(m, "read failed!\n");

	kfree(buf);
	return 0;
}

static int mi_disp_procfs_tx_cmd_set_open(struct inode *inode, struct file *file)
{
	return single_open(file, mi_disp_procfs_tx_cmd_set_show, pde_data(inode));
}

static const struct proc_ops tx_cmd_set_proc_ops = {
	.proc_open	= mi_disp_procfs_tx_cmd_set_open,
	.proc_write	= mi_disp_procfs_tx_cmd_set_write,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static ssize_t mi_disp_procfs_mipi_rw_write(struct file *filp,
		const char __user *buf, size_t count, loff_t *ppos)
{
	struct disp_display *dd_ptr = pde_data(file_inode(filp));
	char *input;
	int ret;

	if (!dd_ptr || !dd_ptr->display)
		return -EINVAL;

	input = mi_disp_procfs_get_input(buf, count);
	if (IS_ERR(input))
		return PTR_ERR(input);

	ret = mi_dsi_display_write_mipi_reg(dd_ptr->display, input);

	kfree(input);
	return ret ? ret : count;
}

static int mi_disp_procfs_mipi_rw_show(struct seq_file *m, void *v)
{
	struct disp_display *dd_ptr = m->private;
	char rbuf[256] = {0};
	ssize_t ret;

	if (!dd_ptr || !dd_ptr->display)
		return -EINVAL;

	ret = mi_dsi_display_read_mipi_reg(dd_ptr->display, rbuf, sizeof(rbuf));
	if (ret > 0)
		seq_printf(m, "return value: %s\n", rbuf);
	else
		seq_puts(m, "read failed!\n");

	return 0;
}

static int mi_disp_procfs_mipi_rw_open(struct inode *inode, struct file *file)
{
	return single_open(file, mi_disp_procfs_mipi_rw_show, pde_data(inode));
}

static const struct proc_ops mipi_rw_proc_ops = {
	.proc_open	= mi_disp_procfs_mipi_rw_open,
	.proc_write	= mi_disp_procfs_mipi_rw_write,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

int mi_disp_procfs_init(struct disp_display *dd_ptr, int disp_id)
{
	struct disp_core *disp_core = mi_get_disp_core();

	if (!dd_ptr || !disp_core || !disp_core->procfs_dir)
		return -EINVAL;

	if (dd_ptr->intf_type != MI_INTF_DSI || !is_support_disp_id(disp_id))
		return -EINVAL;

	dd_ptr->mipi_rw_proc = proc_create_data(mipi_rw_str[disp_id],
			0644, disp_core->procfs_dir, &mipi_rw_proc_ops, dd_ptr);
	if (!dd_ptr->mipi_rw_proc)
		DISP_ERROR("create procfs entry failed for %s\n", mipi_rw_str[disp_id]);

	dd_ptr->tx_cmd_set_proc = proc_create_data(tx_cmd_set_str[disp_id],
			0644, disp_core->procfs_dir, &tx_cmd_set_proc_ops, dd_ptr);
	if (!dd_ptr->tx_cmd_set_proc)
		DISP_ERROR("create procfs entry failed for %s\n", tx_cmd_set_str[disp_id]);

	return (dd_ptr->mipi_rw_proc && dd_ptr->tx_cmd_set_proc) ? 0 : -ENODEV;
}

void mi_disp_procfs_deinit(struct disp_display *dd_ptr, int disp_id)
{
	if (!dd_ptr)
		return;

	proc_remove(dd_ptr->mipi_rw_proc);
	dd_ptr->mipi_rw_proc = NULL;
	proc_remove(dd_ptr->tx_cmd_set_proc);
	dd_ptr->tx_cmd_set_proc = NULL;
}
