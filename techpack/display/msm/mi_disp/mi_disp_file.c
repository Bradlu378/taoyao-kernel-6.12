// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 *
 * /dev/mi_display/disp_feature: the ioctl and event interface the Xiaomi
 * displayfeature and fingerprint HALs use.
 */

#define pr_fmt(fmt) "mi_disp_file:[%s:%d] " fmt, __func__, __LINE__

#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/compat.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "mi_disp_print.h"
#include "mi_disp_feature.h"
#include "mi_disp_file.h"
#include "mi_dsi_display.h"

/* a doze brightness request waits this long for the panel to reach AOD */
#define MI_DISP_DOZE_WAIT_MS	2000

/* each client may have this much undelivered event data queued */
#define MI_DISP_EVENT_SPACE	4096

typedef int disp_ioctl_func_t(struct disp_feature_client *client, void *data);

struct disp_ioctl_desc {
	unsigned int cmd;
	disp_ioctl_func_t *func;
	const char *name;
};

#define DISP_IOCTL_DEF(ioctl, _func)	\
	[_IOC_NR(ioctl)] = {		\
		.cmd = ioctl,		\
		.func = _func,		\
		.name = #ioctl		\
	}

static struct disp_display *mi_disp_client_get_dsi(struct disp_feature_client *client,
		u32 disp_id)
{
	struct disp_display *dd_ptr;

	if (!is_support_disp_id(disp_id)) {
		DISP_INFO("Unsupported display id %u\n", disp_id);
		return NULL;
	}

	dd_ptr = &client->df->d_display[disp_id];
	if (dd_ptr->intf_type != MI_INTF_DSI || !dd_ptr->display) {
		DISP_INFO("Unsupported display(%s intf)\n",
			get_disp_intf_type_name(dd_ptr->intf_type));
		return NULL;
	}

	return dd_ptr;
}

static int mi_disp_open(struct inode *inode, struct file *file)
{
	struct disp_feature_client *client;
	struct disp_feature *df = mi_get_disp_feature();
	unsigned long flags;

	if (!df)
		return -ENODEV;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (!client)
		return -ENOMEM;

	client->df = df;
	INIT_LIST_HEAD(&client->link);
	INIT_LIST_HEAD(&client->event_list);
	init_waitqueue_head(&client->event_wait);
	mutex_init(&client->event_lock);
	mutex_init(&client->client_lock);
	client->event_space = MI_DISP_EVENT_SPACE;

	spin_lock_irqsave(&df->client_spinlock, flags);
	list_add_tail(&client->link, &df->client_list);
	spin_unlock_irqrestore(&df->client_spinlock, flags);

	file->private_data = client;

	return 0;
}

static int mi_disp_release(struct inode *inode, struct file *filp)
{
	struct disp_feature_client *client = filp->private_data;
	struct disp_feature *df = client->df;
	struct disp_pending_event *e, *et;
	unsigned long flags;

	spin_lock_irqsave(&df->client_spinlock, flags);
	list_del(&client->link);
	list_for_each_entry_safe(e, et, &client->event_list, link) {
		list_del(&e->link);
		kfree(e);
	}
	spin_unlock_irqrestore(&df->client_spinlock, flags);

	mutex_destroy(&client->event_lock);
	mutex_destroy(&client->client_lock);
	kfree(client);

	return 0;
}

static __poll_t mi_disp_poll(struct file *filp, struct poll_table_struct *wait)
{
	struct disp_feature_client *client = filp->private_data;
	__poll_t mask = 0;

	poll_wait(filp, &client->event_wait, wait);

	if (!list_empty(&client->event_list))
		mask |= EPOLLIN | EPOLLRDNORM;

	return mask;
}

static ssize_t mi_disp_read(struct file *filp, char __user *buffer,
		size_t count, loff_t *offset)
{
	struct disp_feature_client *client = filp->private_data;
	struct disp_feature *df = client->df;
	ssize_t ret = 0;
	int rc;

	rc = mutex_lock_interruptible(&client->event_lock);
	if (rc)
		return rc;

	for (;;) {
		struct disp_pending_event *e = NULL;

		spin_lock_irq(&df->client_spinlock);
		if (!list_empty(&client->event_list)) {
			e = list_first_entry(&client->event_list,
					struct disp_pending_event, link);
			client->event_space += e->event.base.length;
			list_del(&e->link);
		}
		spin_unlock_irq(&df->client_spinlock);

		if (!e) {
			if (ret)
				break;

			if (filp->f_flags & O_NONBLOCK) {
				ret = -EAGAIN;
				break;
			}

			mutex_unlock(&client->event_lock);
			rc = wait_event_interruptible(client->event_wait,
					!list_empty(&client->event_list));
			if (rc >= 0)
				rc = mutex_lock_interruptible(&client->event_lock);
			if (rc)
				return rc;
		} else {
			unsigned int length = e->event.base.length;

			if (length > count - ret) {
put_back_event:
				spin_lock_irq(&df->client_spinlock);
				client->event_space -= length;
				list_add(&e->link, &client->event_list);
				spin_unlock_irq(&df->client_spinlock);
				wake_up_interruptible(&client->event_wait);
				break;
			}

			if (copy_to_user(buffer + ret, &e->event, length)) {
				if (ret == 0)
					ret = -EFAULT;
				goto put_back_event;
			}

			ret += length;
			kfree(e);
		}
	}
	mutex_unlock(&client->event_lock);

	return ret;
}

static int mi_disp_ioctl_get_version(struct disp_feature_client *client, void *data)
{
	struct disp_version *version = data;

	version->version = client->df->version;

	return 0;
}

static void mi_disp_set_feature_work_handler(struct kthread_work *work)
{
	struct disp_work *cur_work = container_of(work, struct disp_work, work);
	struct disp_feature_ctl *ctl = cur_work->data;

	mi_dsi_display_set_disp_param(cur_work->dd_ptr->display, ctl);

	kfree(cur_work);
}

/*
 * A non-blocking request runs after the ioctl returns, so the work carries
 * its own copy of the tx payload (the 5.4 code freed it under the work).
 */
static int mi_disp_set_feature_queue_work(struct disp_display *dd_ptr,
		struct disp_feature_ctl *ctl)
{
	struct disp_work *cur_work;
	struct disp_feature_ctl *work_ctl;
	size_t size = sizeof(*cur_work) + sizeof(*work_ctl) + ctl->tx_len;

	if (!dd_ptr->worker)
		return -ENODEV;

	cur_work = kzalloc(size, GFP_KERNEL);
	if (!cur_work)
		return -ENOMEM;

	work_ctl = (struct disp_feature_ctl *)(cur_work + 1);
	work_ctl->feature_id = ctl->feature_id;
	work_ctl->feature_val = ctl->feature_val;
	if (ctl->tx_len && ctl->tx_ptr) {
		work_ctl->tx_len = ctl->tx_len;
		work_ctl->tx_ptr = (u8 *)(work_ctl + 1);
		memcpy(work_ctl->tx_ptr, ctl->tx_ptr, ctl->tx_len);
	}

	kthread_init_work(&cur_work->work, mi_disp_set_feature_work_handler);
	cur_work->dd_ptr = dd_ptr;
	cur_work->wq = &dd_ptr->pending_wq;
	cur_work->data = work_ctl;

	kthread_queue_work(dd_ptr->worker, &cur_work->work);

	return 0;
}

static int mi_disp_ioctl_set_feature(struct disp_feature_client *client, void *data)
{
	struct disp_feature_req *req = data;
	struct disp_display *dd_ptr;
	struct disp_feature_ctl ctl;
	int ret;

	ret = mutex_lock_interruptible(&client->client_lock);
	if (ret)
		return ret;

	memset(&ctl, 0, sizeof(ctl));

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (!dd_ptr) {
		ret = -EINVAL;
		goto exit;
	}

	if (req->tx_len > PAGE_SIZE || req->rx_len > PAGE_SIZE) {
		ret = -EINVAL;
		goto exit;
	}

	ctl.feature_id = req->feature_id;
	ctl.feature_val = req->feature_val;
	if (req->tx_len) {
		ctl.tx_len = req->tx_len;
		ctl.tx_ptr = memdup_user(u64_to_user_ptr(req->tx_ptr), ctl.tx_len);
		if (IS_ERR(ctl.tx_ptr)) {
			ret = PTR_ERR(ctl.tx_ptr);
			ctl.tx_ptr = NULL;
			goto exit;
		}
	}

	if (req->base.flag == MI_DISP_FLAG_NONBLOCK) {
		ret = mi_disp_set_feature_queue_work(dd_ptr, &ctl);
		goto free_tx;
	}

	if (req->rx_len) {
		ctl.rx_len = req->rx_len;
		ctl.rx_ptr = kzalloc(ctl.rx_len, GFP_KERNEL);
		if (!ctl.rx_ptr) {
			ret = -ENOMEM;
			goto free_tx;
		}
	}

	ret = mi_dsi_display_set_disp_param(dd_ptr->display, &ctl);

	if (!ret && ctl.rx_len &&
	    copy_to_user(u64_to_user_ptr(req->rx_ptr), ctl.rx_ptr, ctl.rx_len))
		ret = -EFAULT;

	kfree(ctl.rx_ptr);
free_tx:
	kfree(ctl.tx_ptr);
exit:
	mutex_unlock(&client->client_lock);
	return ret;
}

static void mi_disp_set_doze_brightness_work_handler(struct kthread_work *work)
{
	struct disp_work *cur_work = container_of(work, struct disp_work, work);
	struct disp_display *dd_ptr = cur_work->dd_ptr;
	u32 doze_brightness = *((u32 *)cur_work->data);
	long ret;

	if (!is_support_doze_brightness(doze_brightness) &&
	    !mi_dsi_display_is_doze_full_brightness_supported(dd_ptr->display))
		goto exit;

	atomic_inc(&dd_ptr->pending_doze_cnt);
	DISP_INFO("display %d pending_doze_cnt = %d\n", dd_ptr->disp_id,
			atomic_read(&dd_ptr->pending_doze_cnt));

	/* DOZE_TO_NORMAL waits for the panel, the AOD levels wait for AOD */
	ret = wait_event_timeout(*cur_work->wq,
			mi_dsi_display_doze_ready(dd_ptr->display, doze_brightness),
			msecs_to_jiffies(MI_DISP_DOZE_WAIT_MS));
	atomic_add_unless(&dd_ptr->pending_doze_cnt, -1, 0);
	if (!ret) {
		DISP_INFO("display %d not ready for doze brightness %u, drop it\n",
				dd_ptr->disp_id, doze_brightness);
		goto exit;
	}

	mi_dsi_display_set_doze_brightness(dd_ptr->display, doze_brightness);

exit:
	kfree(cur_work);
}

static int mi_disp_set_doze_brightness_queue_work(struct disp_display *dd_ptr,
		u32 doze_brightness)
{
	struct disp_work *cur_work;
	u32 *data;

	if (!dd_ptr->worker)
		return -ENODEV;

	cur_work = kzalloc(sizeof(*cur_work) + sizeof(*data), GFP_KERNEL);
	if (!cur_work)
		return -ENOMEM;

	data = (u32 *)(cur_work + 1);
	*data = doze_brightness;

	kthread_init_work(&cur_work->work, mi_disp_set_doze_brightness_work_handler);
	cur_work->dd_ptr = dd_ptr;
	cur_work->wq = &dd_ptr->pending_wq;
	cur_work->data = data;

	kthread_queue_work(dd_ptr->worker, &cur_work->work);

	return 0;
}

static int mi_disp_ioctl_set_doze_brightness(struct disp_feature_client *client,
		void *data)
{
	struct disp_doze_brightness_req *req = data;
	struct disp_display *dd_ptr;
	int ret;

	ret = mutex_lock_interruptible(&client->client_lock);
	if (ret)
		return ret;

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (!dd_ptr) {
		ret = -EINVAL;
		goto exit;
	}

	DISP_INFO("%s display doze_brightness = %u\n",
			get_disp_id_name(req->base.disp_id), req->doze_brightness);

	if (req->base.flag == MI_DISP_FLAG_NONBLOCK)
		ret = mi_disp_set_doze_brightness_queue_work(dd_ptr,
				req->doze_brightness);
	else
		ret = mi_dsi_display_set_doze_brightness(dd_ptr->display,
				req->doze_brightness);
exit:
	mutex_unlock(&client->client_lock);
	return ret;
}

static int mi_disp_ioctl_get_doze_brightness(struct disp_feature_client *client,
		void *data)
{
	struct disp_doze_brightness_req *req = data;
	struct disp_display *dd_ptr;
	int ret;

	ret = mutex_lock_interruptible(&client->client_lock);
	if (ret)
		return ret;

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (dd_ptr)
		ret = mi_dsi_display_get_doze_brightness(dd_ptr->display,
				&req->doze_brightness);
	else
		ret = -EINVAL;

	mutex_unlock(&client->client_lock);
	return ret;
}

static int mi_disp_copy_info(char __user *ubuf, u32 *ulen, const char *info,
		ssize_t len)
{
	if (len < 0)
		return len;

	if (len > *ulen)
		len = *ulen;
	*ulen = strlen(info);

	if (len && ubuf && copy_to_user(ubuf, info, len))
		return -EFAULT;

	return 0;
}

static int mi_disp_ioctl_get_panel_info(struct disp_feature_client *client, void *data)
{
	struct disp_panel_info *req = data;
	struct disp_display *dd_ptr;
	char panel_name[128] = {0};
	ssize_t len;

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (!dd_ptr)
		return -EINVAL;

	len = mi_dsi_display_read_panel_info(dd_ptr->display, panel_name,
			sizeof(panel_name));

	return mi_disp_copy_info(req->info, &req->info_len, panel_name, len);
}

static int mi_disp_ioctl_get_wp_info(struct disp_feature_client *client, void *data)
{
	struct disp_wp_info *req = data;
	struct disp_display *dd_ptr;
	char wp_info[64] = {0};
	ssize_t len;

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (!dd_ptr)
		return -EINVAL;

	len = mi_dsi_display_read_wp_info(dd_ptr->display, wp_info, sizeof(wp_info));

	return mi_disp_copy_info(req->info, &req->info_len, wp_info, len);
}

static int mi_disp_ioctl_get_fps(struct disp_feature_client *client, void *data)
{
	struct disp_fps_info *req = data;
	struct disp_display *dd_ptr;

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (!dd_ptr)
		return -EINVAL;

	return mi_dsi_display_get_fps(dd_ptr->display, &req->fps);
}

static int mi_disp_ioctl_register_event(struct disp_feature_client *client,
		void *data)
{
	struct disp_event_req *req = data;
	u32 disp_id = req->base.disp_id;
	u32 type = req->type;
	int ret;

	if (!is_support_disp_id(disp_id) || !is_support_disp_event_type(type)) {
		DISP_INFO("invalid display id %u or event type %u\n", disp_id, type);
		return -EINVAL;
	}

	ret = mutex_lock_interruptible(&client->event_lock);
	if (ret)
		return ret;

	if (!test_and_set_bit(type, client->evbit[disp_id]))
		DISP_INFO("%s display %s event register\n",
			get_disp_id_name(disp_id), get_disp_event_type_name(type));

	mutex_unlock(&client->event_lock);
	return 0;
}

static int mi_disp_ioctl_deregister_event(struct disp_feature_client *client,
		void *data)
{
	struct disp_event_req *req = data;
	u32 disp_id = req->base.disp_id;
	u32 type = req->type;
	int ret;

	if (!is_support_disp_id(disp_id) || !is_support_disp_event_type(type)) {
		DISP_INFO("invalid display id %u or event type %u\n", disp_id, type);
		return -EINVAL;
	}

	ret = mutex_lock_interruptible(&client->event_lock);
	if (ret)
		return ret;

	if (test_and_clear_bit(type, client->evbit[disp_id]))
		DISP_INFO("%s display %s event deregister\n",
			get_disp_id_name(disp_id), get_disp_event_type_name(type));

	mutex_unlock(&client->event_lock);
	return 0;
}

static int mi_disp_ioctl_write_dsi_cmd(struct disp_feature_client *client, void *data)
{
	struct disp_dsi_cmd_req *req = data;
	struct disp_display *dd_ptr;
	struct dsi_cmd_rw_ctl ctl;
	int ret;

	ret = mutex_lock_interruptible(&client->client_lock);
	if (ret)
		return ret;

	memset(&ctl, 0, sizeof(ctl));

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (!dd_ptr || !req->tx_len || req->tx_len > PAGE_SIZE) {
		ret = -EINVAL;
		goto exit;
	}

	ctl.tx_state = req->tx_state;
	ctl.tx_len = req->tx_len;
	ctl.tx_ptr = memdup_user(u64_to_user_ptr(req->tx_ptr), ctl.tx_len);
	if (IS_ERR(ctl.tx_ptr)) {
		ret = PTR_ERR(ctl.tx_ptr);
		goto exit;
	}

	ret = mi_dsi_display_write_dsi_cmd(dd_ptr->display, &ctl);
	kfree(ctl.tx_ptr);
exit:
	mutex_unlock(&client->client_lock);
	return ret;
}

static int mi_disp_ioctl_read_dsi_cmd(struct disp_feature_client *client, void *data)
{
	struct disp_dsi_cmd_req *req = data;
	struct disp_display *dd_ptr;
	struct dsi_cmd_rw_ctl ctl;
	int recv_len;
	int ret;

	ret = mutex_lock_interruptible(&client->client_lock);
	if (ret)
		return ret;

	memset(&ctl, 0, sizeof(ctl));

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (!dd_ptr || !req->tx_len || !req->rx_len ||
	    req->tx_len > PAGE_SIZE || req->rx_len > PAGE_SIZE) {
		ret = -EINVAL;
		goto exit;
	}

	ctl.tx_state = req->tx_state;
	ctl.tx_len = req->tx_len;
	ctl.tx_ptr = memdup_user(u64_to_user_ptr(req->tx_ptr), ctl.tx_len);
	if (IS_ERR(ctl.tx_ptr)) {
		ret = PTR_ERR(ctl.tx_ptr);
		goto exit;
	}

	ctl.rx_len = req->rx_len;
	/* the controller reads in 4 byte words */
	ctl.rx_ptr = kzalloc(ALIGN(ctl.rx_len, 4), GFP_KERNEL);
	if (!ctl.rx_ptr) {
		ret = -ENOMEM;
		goto free_tx;
	}

	recv_len = mi_dsi_display_read_dsi_cmd(dd_ptr->display, &ctl);
	if (recv_len <= 0 || recv_len != ctl.rx_len) {
		DISP_ERROR("read dsi cmd transfer failed, rc = %d\n", recv_len);
		ret = -EAGAIN;
	} else if (copy_to_user(u64_to_user_ptr(req->rx_ptr), ctl.rx_ptr,
			ctl.rx_len)) {
		ret = -EFAULT;
	}

	kfree(ctl.rx_ptr);
free_tx:
	kfree(ctl.tx_ptr);
exit:
	mutex_unlock(&client->client_lock);
	return ret;
}

static int mi_disp_ioctl_get_brightness(struct disp_feature_client *client,
		void *data)
{
	struct disp_brightness_req *req = data;
	struct disp_display *dd_ptr;
	int ret;

	ret = mutex_lock_interruptible(&client->client_lock);
	if (ret)
		return ret;

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (dd_ptr) {
		ret = mi_dsi_display_get_brightness(dd_ptr->display,
				&req->brightness);
		if (!ret)
			ret = mi_dsi_display_get_brightness_clone(dd_ptr->display,
					&req->brightness_clone);
	} else {
		ret = -EINVAL;
	}

	mutex_unlock(&client->client_lock);
	return ret;
}

/* the value last set with MI_DISP_IOCTL_SET_FEATURE, as the stock module */
static int mi_disp_ioctl_get_feature(struct disp_feature_client *client, void *data)
{
	struct disp_feature_req *req = data;
	struct disp_display *dd_ptr;
	struct disp_feature_ctl ctl;
	int ret;

	ret = mutex_lock_interruptible(&client->client_lock);
	if (ret)
		return ret;

	memset(&ctl, 0, sizeof(ctl));

	dd_ptr = mi_disp_client_get_dsi(client, req->base.disp_id);
	if (!dd_ptr) {
		ret = -EINVAL;
		goto exit;
	}

	ctl.feature_id = req->feature_id;
	DISP_DEBUG("%s display get feature: %s\n",
			get_disp_id_name(req->base.disp_id),
			get_disp_feature_id_name(ctl.feature_id));

	if (req->tx_len > PAGE_SIZE || req->rx_len > PAGE_SIZE) {
		ret = -EINVAL;
		goto exit;
	}

	if (req->tx_len) {
		ctl.tx_len = req->tx_len;
		ctl.tx_ptr = memdup_user(u64_to_user_ptr(req->tx_ptr), ctl.tx_len);
		if (IS_ERR(ctl.tx_ptr)) {
			ret = PTR_ERR(ctl.tx_ptr);
			ctl.tx_ptr = NULL;
			goto exit;
		}
	}

	if (req->rx_len) {
		ctl.rx_len = req->rx_len;
		ctl.rx_ptr = kzalloc(ctl.rx_len, GFP_KERNEL);
		if (!ctl.rx_ptr) {
			ret = -ENOMEM;
			goto free_tx;
		}
	}

	ret = mi_dsi_display_get_feature_val(dd_ptr->display, &ctl);
	if (!ret) {
		req->feature_val = ctl.feature_val;
		if (ctl.rx_len &&
		    copy_to_user(u64_to_user_ptr(req->rx_ptr), ctl.rx_ptr, ctl.rx_len))
			ret = -EFAULT;
	}

	kfree(ctl.rx_ptr);
free_tx:
	kfree(ctl.tx_ptr);
exit:
	mutex_unlock(&client->client_lock);
	return ret;
}

static const struct disp_ioctl_desc disp_ioctls[] = {
	DISP_IOCTL_DEF(MI_DISP_IOCTL_VERSION, mi_disp_ioctl_get_version),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_SET_FEATURE, mi_disp_ioctl_set_feature),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_SET_DOZE_BRIGHTNESS, mi_disp_ioctl_set_doze_brightness),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_GET_DOZE_BRIGHTNESS, mi_disp_ioctl_get_doze_brightness),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_GET_PANEL_INFO, mi_disp_ioctl_get_panel_info),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_GET_WP_INFO, mi_disp_ioctl_get_wp_info),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_GET_FPS, mi_disp_ioctl_get_fps),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_REGISTER_EVENT, mi_disp_ioctl_register_event),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_DEREGISTER_EVENT, mi_disp_ioctl_deregister_event),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_WRITE_DSI_CMD, mi_disp_ioctl_write_dsi_cmd),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_READ_DSI_CMD, mi_disp_ioctl_read_dsi_cmd),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_GET_BRIGHTNESS, mi_disp_ioctl_get_brightness),
	DISP_IOCTL_DEF(MI_DISP_IOCTL_GET_FEATURE, mi_disp_ioctl_get_feature),
};

static long mi_disp_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct disp_feature_client *client = filp->private_data;
	const struct disp_ioctl_desc *ioctl;
	unsigned int nr = _IOC_NR(cmd);
	unsigned int in_size, out_size, drv_size, ksize;
	char stack_kdata[128];
	char *kdata = stack_kdata;
	long ret;

	if (_IOC_TYPE(cmd) != 'D' || nr >= ARRAY_SIZE(disp_ioctls))
		return -ENOTTY;

	ioctl = &disp_ioctls[nr];
	if (!ioctl->func)
		return -ENOTTY;

	drv_size = _IOC_SIZE(ioctl->cmd);
	out_size = in_size = _IOC_SIZE(cmd);
	if ((cmd & ioctl->cmd & IOC_IN) == 0)
		in_size = 0;
	if ((cmd & ioctl->cmd & IOC_OUT) == 0)
		out_size = 0;
	ksize = max(max(in_size, out_size), drv_size);

	DISP_UTC_DEBUG("pid=%d, %s\n", task_pid_nr(current), ioctl->name);

	if (ksize > sizeof(stack_kdata)) {
		kdata = kmalloc(ksize, GFP_KERNEL);
		if (!kdata)
			return -ENOMEM;
	}

	if (copy_from_user(kdata, (void __user *)arg, in_size)) {
		ret = -EFAULT;
		goto exit;
	}

	if (ksize > in_size)
		memset(kdata + in_size, 0, ksize - in_size);

	ret = ioctl->func(client, kdata);
	if (copy_to_user((void __user *)arg, kdata, out_size))
		ret = -EFAULT;

exit:
	if (kdata != stack_kdata)
		kfree(kdata);
	if (ret)
		DISP_DEBUG("pid=%d, %s ret = %ld\n", task_pid_nr(current),
				ioctl->name, ret);
	return ret;
}

#ifdef CONFIG_COMPAT
struct compat_disp_panel_info {
	struct disp_base base;
	__u32 info_len;
	compat_uptr_t info;
};

struct compat_disp_wp_info {
	struct disp_base base;
	__u32 info_len;
	compat_uptr_t info;
};

#define COMPAT_MI_DISP_IOCTL_GET_PANEL_INFO \
	_IOWR('D', 4, struct compat_disp_panel_info)
#define COMPAT_MI_DISP_IOCTL_GET_WP_INFO \
	_IOWR('D', 5, struct compat_disp_wp_info)

static long mi_disp_compat_ioctl(struct file *filp, unsigned int cmd,
				 unsigned long arg)
{
	struct disp_feature_client *client = filp->private_data;
	void __user *uarg = compat_ptr(arg);
	long ret;

	switch (cmd) {
	case COMPAT_MI_DISP_IOCTL_GET_PANEL_INFO: {
		struct compat_disp_panel_info req32;
		struct disp_panel_info req = {};

		if (copy_from_user(&req32, uarg, sizeof(req32)))
			return -EFAULT;
		req.base = req32.base;
		req.info_len = req32.info_len;
		req.info = compat_ptr(req32.info);
		ret = mi_disp_ioctl_get_panel_info(client, &req);
		req32.base = req.base;
		req32.info_len = req.info_len;
		if (copy_to_user(uarg, &req32, sizeof(req32)))
			ret = -EFAULT;
		return ret;
	}
	case COMPAT_MI_DISP_IOCTL_GET_WP_INFO: {
		struct compat_disp_wp_info req32;
		struct disp_wp_info req = {};

		if (copy_from_user(&req32, uarg, sizeof(req32)))
			return -EFAULT;
		req.base = req32.base;
		req.info_len = req32.info_len;
		req.info = compat_ptr(req32.info);
		ret = mi_disp_ioctl_get_wp_info(client, &req);
		req32.base = req.base;
		req32.info_len = req.info_len;
		if (copy_to_user(uarg, &req32, sizeof(req32)))
			ret = -EFAULT;
		return ret;
	}
	default:
		return mi_disp_ioctl(filp, cmd, (unsigned long)uarg);
	}
}
#endif

const struct file_operations mi_disp_feature_fops = {
	.owner		= THIS_MODULE,
	.open		= mi_disp_open,
	.release	= mi_disp_release,
	.unlocked_ioctl	= mi_disp_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= mi_disp_compat_ioctl,
#endif
	.poll		= mi_disp_poll,
	.read		= mi_disp_read,
};
