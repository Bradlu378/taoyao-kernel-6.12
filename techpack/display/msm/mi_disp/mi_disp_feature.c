// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#define pr_fmt(fmt) "mi_disp_feature:[%s:%d] " fmt, __func__, __LINE__

#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#include <drm/mi_disp.h>

#include "mi_disp_print.h"
#include "mi_disp_core.h"
#include "mi_disp_feature.h"
#include "mi_disp_file.h"
#include "mi_disp_sysfs.h"
#include "mi_disp_procfs.h"
#include "mi_disp_debugfs.h"
#include "mi_hwconf_manager.h"

static struct disp_feature *g_disp_feature;

struct disp_feature *mi_get_disp_feature(void)
{
	return g_disp_feature;
}

struct disp_display *mi_get_disp_display(int disp_id)
{
	if (!g_disp_feature || !is_support_disp_id(disp_id))
		return NULL;

	return &g_disp_feature->d_display[disp_id];
}

static struct kthread_worker *mi_disp_create_worker(const char *name,
		int disp_id, bool fod_prio)
{
	struct sched_param param = { .sched_priority = 16 };
	struct kthread_worker *worker;

	worker = kthread_create_worker(0, "%s:%d", name, disp_id);
	if (IS_ERR(worker)) {
		DISP_ERROR("failed to create %s:%d worker, rc=%ld\n", name,
				disp_id, PTR_ERR(worker));
		return NULL;
	}

	/*
	 * Keep disp_feature at FIFO-low (prio 1) below crtc_commit (prio 16),
	 * and align disp_fod with crtc_commit at SCHED_FIFO prio 16.
	 */
	if (fod_prio)
		sched_setscheduler_nocheck(worker->task, SCHED_FIFO, &param);
	else
		sched_set_fifo_low(worker->task);

	return worker;
}

static void mi_disp_feature_thread_destroy(struct disp_display *dd_ptr)
{
	if (dd_ptr->worker) {
		kthread_destroy_worker(dd_ptr->worker);
		dd_ptr->worker = NULL;
	}

	if (dd_ptr->fod_worker) {
		kthread_destroy_worker(dd_ptr->fod_worker);
		dd_ptr->fod_worker = NULL;
	}
}

int mi_disp_feature_attach_display(void *display, int disp_id, int intf_type,
		struct device *parent)
{
	struct disp_feature *df = g_disp_feature;
	const struct class *class = mi_disp_get_class();
	struct disp_display *dd_ptr;
	struct device *dev;
	int ret;

	if (!df || !class)
		return -ENODEV;

	if (!is_support_disp_id(disp_id) || !is_support_disp_intf_type(intf_type)) {
		DISP_ERROR("Unknown display %d or interface %d, failed to bind\n",
				disp_id, intf_type);
		return -EINVAL;
	}

	dd_ptr = &df->d_display[disp_id];
	if (dd_ptr->dev) {
		DISP_ERROR("%s display already attached\n", get_disp_id_name(disp_id));
		return -EBUSY;
	}

	dd_ptr->disp_id = disp_id;
	atomic_set(&dd_ptr->pending_doze_cnt, 0);

	dd_ptr->worker = mi_disp_create_worker("disp_feature", disp_id, false);
	dd_ptr->fod_worker = mi_disp_create_worker("disp_fod", disp_id, true);
	if (!dd_ptr->worker || !dd_ptr->fod_worker) {
		ret = -ENOMEM;
		goto err_thread;
	}

	dd_ptr->display = display;
	dd_ptr->intf_type = intf_type;

	dev = device_create_with_groups(class, parent ? parent : df->pdev, 0,
			dd_ptr, mi_disp_attr_groups, "disp-%s-%d",
			get_disp_intf_type_name(intf_type), disp_id);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		DISP_ERROR("create device failed for disp-%s-%d, rc=%d\n",
				get_disp_intf_type_name(intf_type), disp_id, ret);
		goto err_display;
	}
	dd_ptr->dev = dev;

	ret = mi_disp_procfs_init(dd_ptr, disp_id);
	if (ret)
		DISP_WARN("failed to create procfs entries, rc=%d\n", ret);

	ret = mi_disp_debugfs_init(dd_ptr, disp_id);
	if (ret)
		DISP_WARN("failed to create debugfs entries, rc=%d\n", ret);

	DISP_INFO("attach %s display(%s intf) success\n", get_disp_id_name(disp_id),
			get_disp_intf_type_name(intf_type));

	return 0;

err_display:
	dd_ptr->display = NULL;
	dd_ptr->intf_type = MI_INTF_MAX;
err_thread:
	mi_disp_feature_thread_destroy(dd_ptr);
	return ret;
}

int mi_disp_feature_detach_display(void *display, int disp_id, int intf_type)
{
	struct disp_feature *df = g_disp_feature;
	struct disp_display *dd_ptr;

	if (!df)
		return -ENODEV;

	if (!is_support_disp_id(disp_id) || !is_support_disp_intf_type(intf_type)) {
		DISP_ERROR("Unknown display %d or interface %d, failed to unbind\n",
				disp_id, intf_type);
		return -EINVAL;
	}

	dd_ptr = &df->d_display[disp_id];
	if (dd_ptr->display != display)
		return -EINVAL;

	mi_disp_debugfs_deinit(dd_ptr, disp_id);
	mi_disp_procfs_deinit(dd_ptr, disp_id);

	if (dd_ptr->dev) {
		device_unregister(dd_ptr->dev);
		dd_ptr->dev = NULL;
	}

	/* release anything waiting for a doze state that will not come */
	wake_up_all(&dd_ptr->pending_wq);
	mi_disp_feature_thread_destroy(dd_ptr);

	dd_ptr->display = NULL;
	dd_ptr->intf_type = MI_INTF_MAX;
	DISP_INFO("detach %s display(%s intf) success\n", get_disp_id_name(disp_id),
			get_disp_intf_type_name(intf_type));

	return 0;
}

void mi_disp_feature_event_notify(struct disp_event *event, u8 *payload)
{
	struct disp_feature *df = g_disp_feature;
	struct disp_feature_client *client;
	struct disp_pending_event *notify;
	unsigned long flags;
	u32 len;

	if (!df || !event || !event->length || !payload)
		return;

	if (!is_support_disp_id(event->disp_id) ||
	    !is_support_disp_event_type(event->type)) {
		DISP_ERROR("invalid display id(%d) or event type(%u)!\n",
				event->disp_id, event->type);
		return;
	}

	spin_lock_irqsave(&df->client_spinlock, flags);

	list_for_each_entry(client, &df->client_list, link) {
		if (!test_bit(event->type, client->evbit[event->disp_id]))
			continue;

		len = sizeof(struct disp_event_resp) + event->length;
		if (client->event_space < len) {
			DISP_WARN("Insufficient space %u for event %u len %u\n",
					client->event_space, event->type, len);
			continue;
		}

		notify = kzalloc(sizeof(*notify) + event->length, GFP_ATOMIC);
		if (!notify)
			continue;

		notify->event.base.disp_id = event->disp_id;
		notify->event.base.type = event->type;
		notify->event.base.length = len;
		memcpy(notify->event.data, payload, event->length);
		client->event_space -= len;
		list_add_tail(&notify->link, &client->event_list);

		wake_up_interruptible(&client->event_wait);
	}

	spin_unlock_irqrestore(&df->client_spinlock, flags);
}

void mi_disp_feature_event_notify_u32(int disp_id, u32 type, u32 value)
{
	struct disp_event event;

	event.disp_id = disp_id;
	event.type = type;
	event.length = sizeof(value);
	mi_disp_feature_event_notify(&event, (u8 *)&value);
}

void mi_disp_feature_sysfs_notify(int disp_id, int sysfs_node)
{
	struct disp_display *dd_ptr = mi_get_disp_display(disp_id);
	const char *name = get_disp_sysfs_node_name(sysfs_node);

	if (!dd_ptr || !dd_ptr->dev || !name)
		return;

	sysfs_notify(&dd_ptr->dev->kobj, NULL, name);
}

int mi_disp_feature_init(void)
{
	struct disp_feature *df;
	const struct class *class;
	int ret;
	int i;

	if (g_disp_feature)
		return 0;

	ret = mi_disp_core_init();
	if (ret)
		return ret;

	class = mi_disp_get_class();

	df = kzalloc(sizeof(*df), GFP_KERNEL);
	if (!df) {
		ret = -ENOMEM;
		goto err_core;
	}

	ret = alloc_chrdev_region(&df->dev_id, 0, 1, DISP_FEATURE_DEVICE_NAME);
	if (ret) {
		DISP_ERROR("allocate chrdev region failed, ret=%d\n", ret);
		goto err_free;
	}

	cdev_init(&df->cdev, &mi_disp_feature_fops);
	df->cdev.owner = THIS_MODULE;
	ret = cdev_add(&df->cdev, df->dev_id, 1);
	if (ret) {
		DISP_ERROR("cdev add failed, ret=%d\n", ret);
		goto err_region;
	}

	df->version = MI_DISP_FEATURE_VERSION;
	for (i = MI_DISP_PRIMARY; i < MI_DISP_MAX; i++) {
		df->d_display[i].disp_id = i;
		df->d_display[i].intf_type = MI_INTF_MAX;
		init_waitqueue_head(&df->d_display[i].pending_wq);
		atomic_set(&df->d_display[i].pending_doze_cnt, 0);
	}
	INIT_LIST_HEAD(&df->client_list);
	spin_lock_init(&df->client_spinlock);

	/* the HALs may open the node as soon as it appears */
	g_disp_feature = df;

	df->pdev = device_create(class, NULL, df->dev_id, df,
			DISP_FEATURE_DEVICE_NAME);
	if (IS_ERR(df->pdev)) {
		ret = PTR_ERR(df->pdev);
		DISP_ERROR("create device failed for %s, ret=%d\n",
				DISP_FEATURE_DEVICE_NAME, ret);
		g_disp_feature = NULL;
		goto err_cdev;
	}

	DISP_INFO("mi disp_feature driver initialized, dev (%d:%d)\n",
			MAJOR(df->dev_id), MINOR(df->dev_id));

	/* /sys/hwconf, before the panels register their disp_count items */
	hwconf_init();

	return 0;

err_cdev:
	cdev_del(&df->cdev);
err_region:
	unregister_chrdev_region(df->dev_id, 1);
err_free:
	kfree(df);
err_core:
	mi_disp_core_deinit();
	return ret;
}

void mi_disp_feature_deinit(void)
{
	struct disp_feature *df = g_disp_feature;
	const struct class *class = mi_disp_get_class();

	hwconf_exit();

	if (!df)
		return;

	if (class)
		device_destroy(class, df->dev_id);
	g_disp_feature = NULL;
	cdev_del(&df->cdev);
	unregister_chrdev_region(df->dev_id, 1);
	kfree(df);
	mi_disp_core_deinit();
}
