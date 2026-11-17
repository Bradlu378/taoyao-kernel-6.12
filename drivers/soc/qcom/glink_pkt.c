// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2014-2021, The Linux Foundation. All rights reserved.
 *
 * G-Link packet port: one character device per "qcom,glinkpkt" child node
 * (e.g. /dev/at_mdm0, /dev/smdcntl8, /dev/smd7), bound to the glink channel
 * of the same name on the rpmsg bus. Ported from msm-5.4 to Linux 6.12;
 * the userspace ABI (device names, class "glinkpkt", open_timeout and name
 * sysfs attributes, TIOCM* and GLINK_PKT_IOCTL_QUEUE_RX_INTENT ioctls) is
 * kept. The msm-5.4 rpmsg signals API is provided by the 6.12 glink driver
 * as qcom_glink_{get,set}_signals() and qcom_glink_register_signals_cb().
 */

#include <linux/cdev.h>
#include <linux/completion.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/ipc_logging.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/refcount.h>
#include <linux/rpmsg.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/termios.h>
#include <linux/uaccess.h>

#include "drivers/rpmsg/qcom_glink_native.h"

/* Define IPC Logging Macros */
#define GLINK_PKT_IPC_LOG_PAGE_CNT 2
static void *glink_pkt_ilctxt;

#define GLINK_PKT_INFO(x, ...)						     \
	ipc_log_string(glink_pkt_ilctxt, "[%s]: "x, __func__, ##__VA_ARGS__)

#define GLINK_PKT_ERR(x, ...)						     \
do {									     \
	pr_err_ratelimited("[%s]: " x, __func__, ##__VA_ARGS__);	     \
	ipc_log_string(glink_pkt_ilctxt, "[%s]: " x, __func__,		     \
			##__VA_ARGS__);					     \
} while (0)

#define GLINK_PKT_IOCTL_MAGIC (0xC3)

#define GLINK_PKT_IOCTL_QUEUE_RX_INTENT \
	_IOW(GLINK_PKT_IOCTL_MAGIC, 0, unsigned int)

#define MODULE_NAME "glink_pkt"
static dev_t glink_pkt_major;
static struct class *glink_pkt_class;
static int num_glink_pkt_devs;

static DEFINE_IDA(glink_pkt_minor_ida);

/**
 * struct glink_pkt_device - driver context, relates rpdev to cdev
 * @dev:	glink pkt device
 * @cdev:	cdev for the glink pkt device
 * @drv:	rpmsg driver for registering to rpmsg bus
 * @lock:	synchronization of @rpdev and @open_tout modifications
 * @drv_lock:	synchronization of the rpmsg driver registration
 * @ch_open:	wait object for opening the glink channel
 * @refcount:	count how many userspace clients have handles
 * @rpdev:	underlaying rpmsg device
 * @queue_lock:	synchronization of @queue operations
 * @queue:	incoming message queue
 * @readq:	wait object for incoming queue
 * @sig_change:	flag to indicate serial signal change
 * @enable_ch_close: register the rpmsg driver only while the device is open
 * @drv_registered: the rpmsg driver is registered
 * @dev_name:	/dev/@dev_name for glink_pkt device
 * @ch_name:	glink channel to match to
 * @edge:	glink edge to match to
 * @open_tout:	timeout for open syscall, configurable in sysfs
 * @list:	entry in glink_pkt_devices
 */
struct glink_pkt_device {
	struct device dev;
	struct cdev cdev;
	struct rpmsg_driver drv;
	struct rpmsg_device_id match[2];
	char drv_name[RPMSG_NAME_SIZE + 16];

	struct mutex lock;
	struct mutex drv_lock;
	struct completion ch_open;
	refcount_t refcount;
	struct rpmsg_device *rpdev;

	spinlock_t queue_lock;
	struct sk_buff_head queue;
	wait_queue_head_t readq;
	int sig_change;
	bool enable_ch_close;
	bool drv_registered;
	const char *dev_name;
	const char *ch_name;
	const char *edge;
	int open_tout;
	struct list_head list;
};

static LIST_HEAD(glink_pkt_devices);

#define dev_to_gpdev(_dev) container_of(_dev, struct glink_pkt_device, dev)
#define cdev_to_gpdev(_cdev) container_of(_cdev, struct glink_pkt_device, cdev)
#define drv_to_rpdrv(_drv) container_of(_drv, struct rpmsg_driver, drv)
#define rpdrv_to_gpdev(_rdrv) container_of(_rdrv, struct glink_pkt_device, drv)

static struct glink_pkt_device *rpdev_to_gpdev(struct rpmsg_device *rpdev)
{
	struct device_driver *drv = READ_ONCE(rpdev->dev.driver);

	if (!drv)
		return NULL;

	return rpdrv_to_gpdev(drv_to_rpdrv(drv));
}

static ssize_t open_timeout_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t n)
{
	struct glink_pkt_device *gpdev = dev_to_gpdev(dev);
	long tmp;

	if (kstrtol(buf, 0, &tmp)) {
		GLINK_PKT_ERR("unable to convert string to int for /dev/%s\n",
			      gpdev->dev_name);
		return -EINVAL;
	}

	mutex_lock(&gpdev->lock);
	gpdev->open_tout = tmp;
	mutex_unlock(&gpdev->lock);

	return n;
}

static ssize_t open_timeout_show(struct device *dev,
				 struct device_attribute *attr,
				 char *buf)
{
	struct glink_pkt_device *gpdev = dev_to_gpdev(dev);
	ssize_t ret;

	mutex_lock(&gpdev->lock);
	ret = sysfs_emit(buf, "%d\n", gpdev->open_tout);
	mutex_unlock(&gpdev->lock);

	return ret;
}

static DEVICE_ATTR_RW(open_timeout);

static ssize_t name_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	struct glink_pkt_device *gpdev = dev_to_gpdev(dev);

	return sysfs_emit(buf, "%s\n", gpdev->ch_name);
}
static DEVICE_ATTR_RO(name);

static struct attribute *glink_pkt_device_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_open_timeout.attr,
	NULL,
};
ATTRIBUTE_GROUPS(glink_pkt_device);

static int glink_pkt_rpdev_sigs(struct rpmsg_device *rpdev, void *priv,
				u32 old, u32 new)
{
	struct glink_pkt_device *gpdev = rpdev_to_gpdev(rpdev);
	unsigned long flags;

	if (!gpdev)
		return 0;

	spin_lock_irqsave(&gpdev->queue_lock, flags);
	gpdev->sig_change = true;
	spin_unlock_irqrestore(&gpdev->queue_lock, flags);

	/* wake up any blocking processes, waiting for new data */
	wake_up_interruptible(&gpdev->readq);

	return 0;
}

static int glink_pkt_rpdev_probe(struct rpmsg_device *rpdev)
{
	struct glink_pkt_device *gpdev = rpdev_to_gpdev(rpdev);

	if (!gpdev)
		return -ENODEV;

	mutex_lock(&gpdev->lock);
	gpdev->rpdev = rpdev;
	mutex_unlock(&gpdev->lock);

	dev_set_drvdata(&rpdev->dev, gpdev);
	if (rpdev->ept)
		qcom_glink_register_signals_cb(rpdev->ept,
					       glink_pkt_rpdev_sigs);
	complete_all(&gpdev->ch_open);

	GLINK_PKT_INFO("%s channel up\n", gpdev->ch_name);
	return 0;
}

static int glink_pkt_rpdev_cb(struct rpmsg_device *rpdev, void *buf, int len,
			      void *priv, u32 addr)
{
	struct glink_pkt_device *gpdev = rpdev_to_gpdev(rpdev);
	unsigned long flags;
	struct sk_buff *skb;

	if (!gpdev || len < 0)
		return -EINVAL;

	skb = alloc_skb(len, GFP_ATOMIC);
	if (!skb)
		return -ENOMEM;

	skb_put_data(skb, buf, len);

	spin_lock_irqsave(&gpdev->queue_lock, flags);
	skb_queue_tail(&gpdev->queue, skb);
	spin_unlock_irqrestore(&gpdev->queue_lock, flags);

	/* wake up any blocking processes, waiting for new data */
	wake_up_interruptible(&gpdev->readq);

	return 0;
}

static void glink_pkt_rpdev_remove(struct rpmsg_device *rpdev)
{
	struct glink_pkt_device *gpdev = rpdev_to_gpdev(rpdev);

	if (!gpdev)
		return;

	mutex_lock(&gpdev->lock);
	gpdev->rpdev = NULL;
	/* wake up any blocked readers */
	reinit_completion(&gpdev->ch_open);
	mutex_unlock(&gpdev->lock);

	dev_set_drvdata(&rpdev->dev, NULL);
	wake_up_interruptible(&gpdev->readq);

	GLINK_PKT_INFO("%s channel down\n", gpdev->ch_name);
}

static int glink_pkt_register_rpmsg(struct glink_pkt_device *gpdev)
{
	int ret = 0;

	mutex_lock(&gpdev->drv_lock);
	if (!gpdev->drv_registered) {
		ret = register_rpmsg_driver(&gpdev->drv);
		if (ret)
			GLINK_PKT_ERR("register_rpmsg_driver failed for %s ret:%d\n",
				      gpdev->ch_name, ret);
		else
			gpdev->drv_registered = true;
	}
	mutex_unlock(&gpdev->drv_lock);

	return ret;
}

static void glink_pkt_unregister_rpmsg(struct glink_pkt_device *gpdev)
{
	mutex_lock(&gpdev->drv_lock);
	if (gpdev->drv_registered) {
		unregister_rpmsg_driver(&gpdev->drv);
		gpdev->drv_registered = false;
	}
	mutex_unlock(&gpdev->drv_lock);
}

/**
 * glink_pkt_open() - open() syscall for the glink_pkt device
 * @inode:	Pointer to the inode structure.
 * @file:	Pointer to the file structure.
 *
 * This function is used to open the glink pkt device when
 * userspace client do a open() system call. All input arguments are
 * validated by the virtual file system before calling this function.
 */
static int glink_pkt_open(struct inode *inode, struct file *file)
{
	struct glink_pkt_device *gpdev = cdev_to_gpdev(inode->i_cdev);
	struct device *dev = &gpdev->dev;
	long tout;
	long ret;

	get_device(dev);
	refcount_inc(&gpdev->refcount);

	mutex_lock(&gpdev->lock);
	tout = msecs_to_jiffies(gpdev->open_tout * 1000);
	mutex_unlock(&gpdev->lock);

	GLINK_PKT_INFO("begin for %s by %s:%d ref_cnt[%d]\n",
		       gpdev->ch_name, current->comm,
		       task_pid_nr(current), refcount_read(&gpdev->refcount));

	if (gpdev->enable_ch_close)
		glink_pkt_register_rpmsg(gpdev);

	ret = wait_for_completion_interruptible_timeout(&gpdev->ch_open, tout);
	if (ret <= 0) {
		if (refcount_dec_and_test(&gpdev->refcount))
			WARN_ON(1);
		if (gpdev->enable_ch_close &&
		    refcount_read(&gpdev->refcount) == 1)
			glink_pkt_unregister_rpmsg(gpdev);
		put_device(dev);
		GLINK_PKT_INFO("timeout for %s by %s:%d\n", gpdev->ch_name,
			       current->comm, task_pid_nr(current));
		return -ETIMEDOUT;
	}
	file->private_data = gpdev;

	GLINK_PKT_INFO("end for %s by %s:%d ref_cnt[%d]\n",
		       gpdev->ch_name, current->comm,
		       task_pid_nr(current), refcount_read(&gpdev->refcount));

	return 0;
}

/**
 * glink_pkt_release() - release operation on glink_pkt device
 * @inode:	Pointer to the inode structure.
 * @file:	Pointer to the file structure.
 *
 * This function is used to release the glink pkt device when
 * userspace client do a close() system call. All input arguments are
 * validated by the virtual file system before calling this function.
 */
static int glink_pkt_release(struct inode *inode, struct file *file)
{
	struct glink_pkt_device *gpdev = cdev_to_gpdev(inode->i_cdev);
	struct device *dev = &gpdev->dev;
	unsigned long flags;

	GLINK_PKT_INFO("for %s by %s:%d ref_cnt[%d]\n",
		       gpdev->ch_name, current->comm,
		       task_pid_nr(current), refcount_read(&gpdev->refcount));

	if (refcount_dec_and_test(&gpdev->refcount))
		WARN_ON(1);
	if (refcount_read(&gpdev->refcount) == 1) {
		spin_lock_irqsave(&gpdev->queue_lock, flags);
		/* Discard all SKBs */
		skb_queue_purge(&gpdev->queue);
		gpdev->sig_change = false;
		spin_unlock_irqrestore(&gpdev->queue_lock, flags);
		wake_up_interruptible(&gpdev->readq);

		if (gpdev->enable_ch_close)
			glink_pkt_unregister_rpmsg(gpdev);
	}
	put_device(dev);

	return 0;
}

/**
 * glink_pkt_read() - read() syscall for the glink_pkt device
 * @file:	Pointer to the file structure.
 * @buf:	Pointer to the userspace buffer.
 * @count:	Number bytes to read from the file.
 * @ppos:	Pointer to the position into the file.
 *
 * This function is used to Read the data from glink pkt device when
 * userspace client do a read() system call. All input arguments are
 * validated by the virtual file system before calling this function.
 */
static ssize_t glink_pkt_read(struct file *file,
			char __user *buf, size_t count, loff_t *ppos)
{
	struct glink_pkt_device *gpdev = file->private_data;
	unsigned long flags;
	struct sk_buff *skb;
	ssize_t use;

	if (!gpdev || refcount_read(&gpdev->refcount) == 1) {
		GLINK_PKT_ERR("invalid device handle\n");
		return -EINVAL;
	}

	if (!completion_done(&gpdev->ch_open)) {
		GLINK_PKT_ERR("%s channel in reset\n", gpdev->ch_name);
		return -ENETRESET;
	}

	GLINK_PKT_INFO("begin for %s by %s:%d ref_cnt[%d]\n",
		       gpdev->ch_name, current->comm,
		       task_pid_nr(current), refcount_read(&gpdev->refcount));

	spin_lock_irqsave(&gpdev->queue_lock, flags);
	/* Wait for data in the queue */
	while (skb_queue_empty(&gpdev->queue)) {
		spin_unlock_irqrestore(&gpdev->queue_lock, flags);

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		/* Wait until we get data or the endpoint goes away */
		if (wait_event_interruptible(gpdev->readq,
					     !skb_queue_empty(&gpdev->queue) ||
					     !completion_done(&gpdev->ch_open)))
			return -ERESTARTSYS;

		/* We lost the endpoint while waiting */
		if (!completion_done(&gpdev->ch_open))
			return -ENETRESET;

		spin_lock_irqsave(&gpdev->queue_lock, flags);
	}

	skb = __skb_dequeue(&gpdev->queue);
	spin_unlock_irqrestore(&gpdev->queue_lock, flags);
	if (!skb)
		return -EFAULT;

	use = min_t(size_t, count, skb->len);
	if (copy_to_user(buf, skb->data, use))
		use = -EFAULT;

	kfree_skb(skb);

	GLINK_PKT_INFO("end for %s by %s:%d ret[%zd]\n", gpdev->ch_name,
		       current->comm, task_pid_nr(current), use);

	return use;
}

/**
 * glink_pkt_write() - write() syscall for the glink_pkt device
 * @file:	Pointer to the file structure.
 * @buf:	Pointer to the userspace buffer.
 * @count:	Number bytes to read from the file.
 * @ppos:	Pointer to the position into the file.
 *
 * This function is used to write the data to glink pkt device when
 * userspace client do a write() system call. All input arguments are
 * validated by the virtual file system before calling this function.
 */
static ssize_t glink_pkt_write(struct file *file,
			const char __user *buf, size_t count, loff_t *ppos)
{
	struct glink_pkt_device *gpdev = file->private_data;
	void *kbuf;
	int ret;

	if (!gpdev || refcount_read(&gpdev->refcount) == 1) {
		GLINK_PKT_ERR("invalid device handle\n");
		return -EINVAL;
	}

	if (!count || count > INT_MAX)
		return -EINVAL;

	GLINK_PKT_INFO("begin to %s buffer_size %zu\n", gpdev->ch_name, count);
	kbuf = memdup_user(buf, count);
	if (IS_ERR(kbuf))
		return PTR_ERR(kbuf);

	if (mutex_lock_interruptible(&gpdev->lock)) {
		ret = -ERESTARTSYS;
		goto free_kbuf;
	}
	if (!completion_done(&gpdev->ch_open) || !gpdev->rpdev ||
	    !gpdev->rpdev->ept) {
		GLINK_PKT_ERR("%s channel in reset\n", gpdev->ch_name);
		ret = -ENETRESET;
		goto unlock_ch;
	}

	if (file->f_flags & O_NONBLOCK)
		ret = rpmsg_trysend(gpdev->rpdev->ept, kbuf, count);
	else
		ret = rpmsg_send(gpdev->rpdev->ept, kbuf, count);

unlock_ch:
	mutex_unlock(&gpdev->lock);

free_kbuf:
	kfree(kbuf);
	GLINK_PKT_INFO("finish to %s ret %d\n", gpdev->ch_name, ret);
	return ret < 0 ? ret : count;
}

/**
 * glink_pkt_poll() - poll() syscall for the glink_pkt device
 * @file:	Pointer to the file structure.
 * @wait:	pointer to Poll table.
 *
 * This function is used to poll on the glink pkt device when
 * userspace client do a poll() system call. All input arguments are
 * validated by the virtual file system before calling this function.
 */
static __poll_t glink_pkt_poll(struct file *file, poll_table *wait)
{
	struct glink_pkt_device *gpdev = file->private_data;
	__poll_t mask = 0;
	unsigned long flags;

	if (!gpdev || refcount_read(&gpdev->refcount) == 1) {
		GLINK_PKT_ERR("invalid device handle\n");
		return EPOLLERR;
	}
	if (!completion_done(&gpdev->ch_open)) {
		GLINK_PKT_ERR("%s channel in reset\n", gpdev->ch_name);
		return EPOLLHUP;
	}

	poll_wait(file, &gpdev->readq, wait);

	mutex_lock(&gpdev->lock);

	if (!completion_done(&gpdev->ch_open) || !gpdev->rpdev ||
	    !gpdev->rpdev->ept) {
		GLINK_PKT_ERR("%s channel reset after wait\n", gpdev->ch_name);
		mutex_unlock(&gpdev->lock);
		return EPOLLHUP;
	}

	spin_lock_irqsave(&gpdev->queue_lock, flags);
	if (!skb_queue_empty(&gpdev->queue))
		mask |= EPOLLIN | EPOLLRDNORM;

	if (gpdev->sig_change)
		mask |= EPOLLPRI;
	spin_unlock_irqrestore(&gpdev->queue_lock, flags);

	mask |= rpmsg_poll(gpdev->rpdev->ept, file, wait);

	mutex_unlock(&gpdev->lock);

	return mask;
}

/**
 * glink_pkt_tiocmset() - set the signals for glink_pkt device
 * @gpdev:	Pointer to the glink_pkt device structure.
 * @cmd:	IOCTL command.
 * @arg:	Arguments to the ioctl call.
 *
 * This function is used to set the signals on the glink pkt device
 * when userspace client do a ioctl() system call with TIOCMBIS,
 * TIOCMBIC and TICOMSET. Called with gpdev->lock held.
 */
static int glink_pkt_tiocmset(struct glink_pkt_device *gpdev, unsigned int cmd,
			      int __user *arg)
{
	u32 set, clear, val;
	int ret;

	ret = get_user(val, arg);
	if (ret)
		return ret;
	set = clear = 0;
	switch (cmd) {
	case TIOCMBIS:
		set = val;
		break;
	case TIOCMBIC:
		clear = val;
		break;
	case TIOCMSET:
		set = val;
		clear = ~val;
		break;
	}

	set &= TIOCM_DTR | TIOCM_RTS | TIOCM_CD | TIOCM_RI;
	clear &= TIOCM_DTR | TIOCM_RTS | TIOCM_CD | TIOCM_RI;
	GLINK_PKT_INFO("set[0x%x] clear[0x%x]\n", set, clear);

	return qcom_glink_set_signals(gpdev->rpdev->ept, set, clear);
}

/**
 * glink_pkt_ioctl() - ioctl() syscall for the glink_pkt device
 * @file:	Pointer to the file structure.
 * @cmd:	IOCTL command.
 * @arg:	Arguments to the ioctl call.
 *
 * This function is used to ioctl on the glink pkt device when
 * userspace client do a ioctl() system call. All input arguments are
 * validated by the virtual file system before calling this function.
 */
static long glink_pkt_ioctl(struct file *file, unsigned int cmd,
			    unsigned long arg)
{
	struct glink_pkt_device *gpdev;
	unsigned long flags;
	int ret;

	gpdev = file->private_data;
	if (!gpdev || refcount_read(&gpdev->refcount) == 1) {
		GLINK_PKT_ERR("invalid device handle\n");
		return -EINVAL;
	}
	if (mutex_lock_interruptible(&gpdev->lock))
		return -ERESTARTSYS;

	if (!completion_done(&gpdev->ch_open) || !gpdev->rpdev ||
	    !gpdev->rpdev->ept) {
		GLINK_PKT_ERR("%s channel in reset\n", gpdev->ch_name);
		mutex_unlock(&gpdev->lock);
		return -ENETRESET;
	}

	switch (cmd) {
	case TIOCMGET:
		spin_lock_irqsave(&gpdev->queue_lock, flags);
		gpdev->sig_change = false;
		spin_unlock_irqrestore(&gpdev->queue_lock, flags);

		ret = qcom_glink_get_signals(gpdev->rpdev->ept);
		if (ret >= 0)
			ret = put_user(ret, (int __user *)arg);
		break;
	case TIOCMSET:
	case TIOCMBIS:
	case TIOCMBIC:
		ret = glink_pkt_tiocmset(gpdev, cmd, (int __user *)arg);
		break;
	case GLINK_PKT_IOCTL_QUEUE_RX_INTENT:
		/* Return success to not break userspace client logic */
		ret = 0;
		break;
	default:
		GLINK_PKT_ERR("unrecognized ioctl command 0x%x\n", cmd);
		ret = -ENOIOCTLCMD;
	}

	mutex_unlock(&gpdev->lock);

	return ret;
}

static const struct file_operations glink_pkt_fops = {
	.owner = THIS_MODULE,
	.open = glink_pkt_open,
	.release = glink_pkt_release,
	.read = glink_pkt_read,
	.write = glink_pkt_write,
	.poll = glink_pkt_poll,
	.unlocked_ioctl = glink_pkt_ioctl,
	.compat_ioctl = glink_pkt_ioctl,
	.llseek = noop_llseek,
};

/**
 * glink_pkt_parse_devicetree() - parse device tree binding for a subnode
 *
 * @np:		pointer to a device tree node
 * @gpdev:	pointer to GLINK PACKET device
 *
 * Return:	0 on success, standard Linux error codes on error.
 */
static int glink_pkt_parse_devicetree(struct device_node *np,
				      struct glink_pkt_device *gpdev)
{
	char *key;
	int ret;

	key = "qcom,glinkpkt-edge";
	ret = of_property_read_string(np, key, &gpdev->edge);
	if (ret < 0)
		goto error;

	key = "qcom,glinkpkt-ch-name";
	ret = of_property_read_string(np, key, &gpdev->ch_name);
	if (ret < 0)
		goto error;

	key = "qcom,glinkpkt-dev-name";
	ret = of_property_read_string(np, key, &gpdev->dev_name);
	if (ret < 0)
		goto error;

	key = "qcom,glinkpkt-enable-ch-close";
	gpdev->enable_ch_close = of_property_read_bool(np, key);

	GLINK_PKT_INFO("Parsed %s:%s /dev/%s enable channel close:%d\n",
		       gpdev->edge, gpdev->ch_name, gpdev->dev_name,
		       gpdev->enable_ch_close);
	return 0;

error:
	GLINK_PKT_ERR("missing key: %s\n", key);
	return ret;
}

static void glink_pkt_release_device(struct device *dev)
{
	struct glink_pkt_device *gpdev = dev_to_gpdev(dev);

	ida_free(&glink_pkt_minor_ida, MINOR(gpdev->dev.devt));
	skb_queue_purge(&gpdev->queue);
	kfree(gpdev);
}

static void glink_pkt_init_rpmsg(struct glink_pkt_device *gpdev)
{
	struct rpmsg_driver *rpdrv = &gpdev->drv;

	strscpy(gpdev->match[0].name, gpdev->ch_name, RPMSG_NAME_SIZE);
	snprintf(gpdev->drv_name, sizeof(gpdev->drv_name), "%s_%s",
		 "glink_pkt", gpdev->dev_name);

	rpdrv->probe = glink_pkt_rpdev_probe;
	rpdrv->remove = glink_pkt_rpdev_remove;
	rpdrv->callback = glink_pkt_rpdev_cb;
	rpdrv->id_table = gpdev->match;
	rpdrv->drv.name = gpdev->drv_name;
}

/**
 * glink_pkt_create_device() - Create glink packet device and add cdev
 * @parent:	pointer to the parent device of this glink packet device
 * @np:		pointer to device node this glink packet device represents
 *
 * return:	0 for success, Standard Linux errors
 */
static int glink_pkt_create_device(struct device *parent,
				   struct device_node *np)
{
	struct glink_pkt_device *gpdev;
	struct device *dev;
	int ret, minor;

	gpdev = kzalloc(sizeof(*gpdev), GFP_KERNEL);
	if (!gpdev)
		return -ENOMEM;

	ret = glink_pkt_parse_devicetree(np, gpdev);
	if (ret < 0) {
		GLINK_PKT_ERR("failed to parse dt ret:%d\n", ret);
		kfree(gpdev);
		return ret;
	}

	minor = ida_alloc_max(&glink_pkt_minor_ida, num_glink_pkt_devs - 1,
			      GFP_KERNEL);
	if (minor < 0) {
		kfree(gpdev);
		return minor;
	}

	dev = &gpdev->dev;

	mutex_init(&gpdev->lock);
	mutex_init(&gpdev->drv_lock);
	refcount_set(&gpdev->refcount, 1);
	init_completion(&gpdev->ch_open);
	INIT_LIST_HEAD(&gpdev->list);

	/* Default open timeout for open is 120 sec */
	gpdev->open_tout = 120;
	gpdev->sig_change = false;

	spin_lock_init(&gpdev->queue_lock);
	skb_queue_head_init(&gpdev->queue);
	init_waitqueue_head(&gpdev->readq);

	device_initialize(dev);
	dev->class = glink_pkt_class;
	dev->parent = parent;
	dev->groups = glink_pkt_device_groups;
	dev->devt = MKDEV(MAJOR(glink_pkt_major), minor);
	dev->release = glink_pkt_release_device;
	dev_set_drvdata(dev, gpdev);

	ret = dev_set_name(dev, "%s", gpdev->dev_name);
	if (ret)
		goto free_dev;

	cdev_init(&gpdev->cdev, &glink_pkt_fops);
	gpdev->cdev.owner = THIS_MODULE;

	ret = cdev_device_add(&gpdev->cdev, dev);
	if (ret) {
		GLINK_PKT_ERR("cdev_device_add failed for %s ret:%d\n",
			      gpdev->dev_name, ret);
		goto free_dev;
	}

	glink_pkt_init_rpmsg(gpdev);
	if (!gpdev->enable_ch_close) {
		ret = glink_pkt_register_rpmsg(gpdev);
		if (ret)
			goto del_dev;
	}

	list_add_tail(&gpdev->list, &glink_pkt_devices);

	return 0;

del_dev:
	cdev_device_del(&gpdev->cdev, dev);
free_dev:
	put_device(dev);

	return ret;
}

static void glink_pkt_destroy_device(struct glink_pkt_device *gpdev)
{
	list_del(&gpdev->list);
	glink_pkt_unregister_rpmsg(gpdev);
	cdev_device_del(&gpdev->cdev, &gpdev->dev);
	put_device(&gpdev->dev);
}

/**
 * glink_pkt_probe() - Probe a GLINK packet device
 *
 * @pdev:	Pointer to platform device.
 *
 * return:	0 on success, standard Linux error codes on error.
 *
 * This function is called when the underlying device tree driver registers
 * a platform device, mapped to a G-Link packet device.
 */
static int glink_pkt_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *cn;
	int ret;

	if (glink_pkt_class) {
		dev_err(dev, "only one qcom,glinkpkt node is supported\n");
		return -EBUSY;
	}

	num_glink_pkt_devs = of_get_child_count(dev->of_node);
	if (!num_glink_pkt_devs)
		return -ENODEV;

	ret = alloc_chrdev_region(&glink_pkt_major, 0, num_glink_pkt_devs,
				  "glinkpkt");
	if (ret < 0) {
		GLINK_PKT_ERR("alloc_chrdev_region failed ret:%d\n", ret);
		return ret;
	}
	glink_pkt_class = class_create("glinkpkt");
	if (IS_ERR(glink_pkt_class)) {
		ret = PTR_ERR(glink_pkt_class);
		glink_pkt_class = NULL;
		GLINK_PKT_ERR("class_create failed ret:%d\n", ret);
		unregister_chrdev_region(glink_pkt_major, num_glink_pkt_devs);
		return ret;
	}

	for_each_child_of_node(dev->of_node, cn) {
		ret = glink_pkt_create_device(dev, cn);
		if (ret)
			dev_err(dev, "failed to create %pOFn: %d\n", cn, ret);
	}

	GLINK_PKT_INFO("G-Link Packet Port Driver Initialized\n");
	return 0;
}

static void glink_pkt_remove(struct platform_device *pdev)
{
	struct glink_pkt_device *gpdev, *tmp;

	list_for_each_entry_safe(gpdev, tmp, &glink_pkt_devices, list)
		glink_pkt_destroy_device(gpdev);

	class_destroy(glink_pkt_class);
	glink_pkt_class = NULL;
	unregister_chrdev_region(glink_pkt_major, num_glink_pkt_devs);
}

static const struct of_device_id glink_pkt_match_table[] = {
	{ .compatible = "qcom,glinkpkt" },
	{},
};
MODULE_DEVICE_TABLE(of, glink_pkt_match_table);

static struct platform_driver glink_pkt_driver = {
	.probe = glink_pkt_probe,
	.remove = glink_pkt_remove,
	.driver = {
		.name = MODULE_NAME,
		.of_match_table = glink_pkt_match_table,
	 },
};

/**
 * glink_pkt_init() - Initialization function for this module
 *
 * returns:	0 on success, standard Linux error code otherwise.
 */
static int __init glink_pkt_init(void)
{
	int ret;

	glink_pkt_ilctxt = ipc_log_context_create(GLINK_PKT_IPC_LOG_PAGE_CNT,
						  "glink_pkt", 0);

	ret = platform_driver_register(&glink_pkt_driver);
	if (ret) {
		GLINK_PKT_ERR("glink_pkt register failed %d\n", ret);
		if (glink_pkt_ilctxt)
			ipc_log_context_destroy(glink_pkt_ilctxt);
		glink_pkt_ilctxt = NULL;
		return ret;
	}

	return 0;
}

/**
 * glink_pkt_exit() - Exit function for this module
 *
 * This function is used to cleanup the module during the exit.
 */
static void __exit glink_pkt_exit(void)
{
	platform_driver_unregister(&glink_pkt_driver);
	if (glink_pkt_ilctxt)
		ipc_log_context_destroy(glink_pkt_ilctxt);
	glink_pkt_ilctxt = NULL;
}

module_init(glink_pkt_init);
module_exit(glink_pkt_exit);

MODULE_DESCRIPTION("MSM G-Link Packet Port");
MODULE_LICENSE("GPL v2");
