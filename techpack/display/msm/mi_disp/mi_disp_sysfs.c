// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#define pr_fmt(fmt) "mi_disp_sysfs:[%s:%d] " fmt, __func__, __LINE__

#include <linux/device.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "mi_disp_print.h"
#include "mi_disp_feature.h"
#include "mi_disp_sysfs.h"
#include "mi_dsi_display.h"

static struct disp_display *to_dsi_disp_display(struct device *device)
{
	struct disp_display *dd_ptr = dev_get_drvdata(device);

	if (!dd_ptr || dd_ptr->intf_type != MI_INTF_DSI || !dd_ptr->display)
		return NULL;

	return dd_ptr;
}

static ssize_t disp_param_store(struct device *device,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	struct disp_feature_ctl ctl;
	char *token, *input_copy, *input_dup;
	int tmp_data = 0;
	int ret;

	if (!dd_ptr)
		return -EINVAL;

	memset(&ctl, 0, sizeof(ctl));

	input_dup = kstrdup(buf, GFP_KERNEL);
	if (!input_dup)
		return -ENOMEM;

	/* "<feature id> <value>" */
	input_copy = strim(input_dup);
	token = strsep(&input_copy, " ");
	if (!token || kstrtoint(token, 10, &tmp_data) ||
	    !is_support_disp_feature_id(tmp_data)) {
		DISP_ERROR("unsupported disp feature id\n");
		ret = -EINVAL;
		goto exit_free;
	}
	ctl.feature_id = tmp_data;

	if (!input_copy) {
		DISP_ERROR("please check the number of parameters\n");
		ret = -EINVAL;
		goto exit_free;
	}
	input_copy = skip_spaces(input_copy);
	if (kstrtoint(input_copy, 10, &tmp_data)) {
		DISP_ERROR("input buffer conversion failed\n");
		ret = -EINVAL;
		goto exit_free;
	}
	ctl.feature_val = tmp_data;

	ret = mi_dsi_display_set_disp_param(dd_ptr->display, &ctl);

exit_free:
	kfree(input_dup);
	return ret ? ret : count;
}

static ssize_t disp_param_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);

	if (!dd_ptr)
		return -EINVAL;

	return mi_dsi_display_get_disp_param(dd_ptr->display, buf, PAGE_SIZE);
}

static ssize_t mipi_rw_store(struct device *device,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	int ret;

	if (!dd_ptr)
		return -EINVAL;

	ret = mi_dsi_display_write_mipi_reg(dd_ptr->display, buf);

	return ret ? ret : count;
}

static ssize_t mipi_rw_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);

	if (!dd_ptr)
		return -EINVAL;

	return mi_dsi_display_read_mipi_reg(dd_ptr->display, buf, PAGE_SIZE);
}

static ssize_t panel_info_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);

	if (!dd_ptr)
		return -EINVAL;

	return mi_dsi_display_read_panel_info(dd_ptr->display, buf, PAGE_SIZE);
}

static ssize_t wp_info_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);

	if (!dd_ptr)
		return -EINVAL;

	return mi_dsi_display_read_wp_info(dd_ptr->display, buf, PAGE_SIZE);
}

static ssize_t dynamic_fps_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	u32 fps = 0;

	if (!dd_ptr)
		return -EINVAL;

	/* "null" until the first mode set, as readers of this node expect */
	if (mi_dsi_display_get_fps(dd_ptr->display, &fps) || !fps)
		return sysfs_emit(buf, "null\n");

	return sysfs_emit(buf, "%u\n", fps);
}

static ssize_t doze_brightness_store(struct device *device,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	u32 doze_brightness;
	int ret;

	if (!dd_ptr)
		return -EINVAL;

	ret = kstrtou32(buf, 0, &doze_brightness);
	if (ret)
		return ret;

	ret = mi_dsi_display_set_doze_brightness(dd_ptr->display, doze_brightness);

	return ret ? ret : count;
}

static ssize_t doze_brightness_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	u32 doze_brightness = 0;

	if (!dd_ptr)
		return -EINVAL;

	if (mi_dsi_display_get_doze_brightness(dd_ptr->display, &doze_brightness))
		return sysfs_emit(buf, "null\n");

	return sysfs_emit(buf, "%u\n", doze_brightness);
}

static ssize_t brightness_clone_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	u32 brightness_clone = 0;

	if (!dd_ptr)
		return -EINVAL;

	mi_dsi_display_get_brightness_clone(dd_ptr->display, &brightness_clone);

	return sysfs_emit(buf, "%u\n", brightness_clone);
}

static ssize_t brightness_clone_store(struct device *device,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	u32 brightness;
	int ret;

	if (!dd_ptr)
		return -EINVAL;

	ret = kstrtou32(buf, 0, &brightness);
	if (ret)
		return ret;

	ret = mi_dsi_display_set_brightness_clone(dd_ptr->display, brightness);

	return ret ? ret : count;
}

static ssize_t max_brightness_clone_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	u32 max_brightness_clone = 0;

	if (!dd_ptr)
		return -EINVAL;

	if (mi_dsi_display_get_max_brightness_clone(dd_ptr->display,
			&max_brightness_clone))
		return -EINVAL;

	return sysfs_emit(buf, "%d\n", max_brightness_clone);
}

/* panel usage statistics, saved by userspace and written back after boot */
static ssize_t disp_count_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);

	if (!dd_ptr)
		return -EINVAL;

	return mi_dsi_display_get_disp_count(dd_ptr->display, buf, PAGE_SIZE);
}

static ssize_t disp_count_store(struct device *device,
		struct device_attribute *attr, const char *buf, size_t count)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);
	int ret;

	if (!dd_ptr)
		return -EINVAL;

	/* 5.4 returned 0 here; a store must consume the buffer */
	ret = mi_dsi_display_set_disp_count(dd_ptr->display, buf);

	return ret ? ret : count;
}

static ssize_t hw_vsync_info_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);

	if (!dd_ptr)
		return -EINVAL;

	return mi_dsi_display_get_hw_vsync_info(dd_ptr->display, buf, PAGE_SIZE);
}

static ssize_t cell_id_show(struct device *device,
		struct device_attribute *attr, char *buf)
{
	struct disp_display *dd_ptr = to_dsi_disp_display(device);

	if (!dd_ptr)
		return -EINVAL;

	return mi_dsi_display_cell_id_read(dd_ptr->display, buf, PAGE_SIZE);
}

static DEVICE_ATTR_RW(disp_param);
static DEVICE_ATTR_RW(mipi_rw);
static DEVICE_ATTR_RO(panel_info);
static DEVICE_ATTR_RO(wp_info);
static DEVICE_ATTR_RO(dynamic_fps);
static DEVICE_ATTR_RW(doze_brightness);
static DEVICE_ATTR_RW(brightness_clone);
static DEVICE_ATTR_RO(max_brightness_clone);
static DEVICE_ATTR_RW(disp_count);
static DEVICE_ATTR_RO(hw_vsync_info);
static DEVICE_ATTR_RO(cell_id);

static struct attribute *mi_disp_attrs[] = {
	&dev_attr_disp_param.attr,
	&dev_attr_mipi_rw.attr,
	&dev_attr_panel_info.attr,
	&dev_attr_wp_info.attr,
	&dev_attr_dynamic_fps.attr,
	&dev_attr_doze_brightness.attr,
	&dev_attr_brightness_clone.attr,
	&dev_attr_max_brightness_clone.attr,
	&dev_attr_disp_count.attr,
	&dev_attr_hw_vsync_info.attr,
	&dev_attr_cell_id.attr,
	NULL
};

static const struct attribute_group mi_disp_attr_group = {
	.attrs = mi_disp_attrs,
};

const struct attribute_group *mi_disp_attr_groups[] = {
	&mi_disp_attr_group,
	NULL
};
