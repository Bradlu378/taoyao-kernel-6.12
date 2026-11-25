// SPDX-License-Identifier: GPL-2.0-only
/**
 * Copyright Elliptic Labs
 *
 * /dev/elliptic_us_io (class "chardev"): engine data written by userspace
 * is queued to the /dev/elliptic* readers. Built into q6_dlkm as on the
 * Xiaomi taoyao 5.4 kernel (CONFIG_ELUS_PROXIMITY).
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/semaphore.h>
#include <linux/uaccess.h>
#include <linux/types.h>
#include <linux/kdev_t.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/errno.h>

#include <elliptic/elliptic_data_io.h>
#include <elliptic/elliptic_device.h>


static dev_t elliptic_userspace_major;
#define USERSPACE_IO_DEVICE_NAME "elliptic_us_io"
struct elliptic_userspace_device {
	struct cdev cdev;
	struct semaphore sem;
};

static struct elliptic_userspace_device io_device;

static int device_open(struct inode *inode, struct file *filp)
{
	if (inode->i_cdev != &io_device.cdev) {
		pr_warn("elliptic : dev pointer mismatch\n");
		return -ENODEV; /* No such device */
	}

	if (down_interruptible(&io_device.sem) != 0)
		return -EEXIST;
	EL_PRINT_I("Opened device %s", USERSPACE_IO_DEVICE_NAME);
	return 0;
}

static ssize_t device_write(struct file *fp, const char __user *buff,
	size_t length, loff_t *ppos)
{
	int push_result;

	/* the user pointer is copied by elliptic_data_push() */
	push_result = elliptic_data_push(
		ELLIPTIC_ALL_DEVICES, (const char __force *)buff, length,
		ELLIPTIC_DATA_PUSH_FROM_USERSPACE);

	return push_result == 0 ? (ssize_t)length : (ssize_t)(-1);
}

static int device_close(struct inode *inode, struct file *filp)
{
	up(&io_device.sem);
	EL_PRINT_I("Closed device %s", USERSPACE_IO_DEVICE_NAME);
	return 0;
}

static const struct file_operations
elliptic_userspace_fops = {
	.owner		= THIS_MODULE,
	.open		= device_open,
	.write		= device_write,
	.release	= device_close,
};

int elliptic_userspace_io_driver_init(void)
{
	struct device *device;
	dev_t device_number;
	int err;

	err = alloc_chrdev_region(
		&device_number, 0, 1, USERSPACE_IO_DEVICE_NAME);

	if (err < 0) {
		pr_err("failed to allocate chrdev region\n");
		return err;
	}

	elliptic_userspace_major = MAJOR(device_number);

	device_number = MKDEV(elliptic_userspace_major, 0);

	sema_init(&io_device.sem, 1);
	cdev_init(&io_device.cdev, &elliptic_userspace_fops);
	io_device.cdev.owner = THIS_MODULE;
	err = cdev_add(&io_device.cdev, device_number, 1);
	if (err) {
		EL_PRINT_W("error %d while trying to add %s%d",
			err, ELLIPTIC_DEVICENAME, 0);
		unregister_chrdev_region(device_number, 1);
		return err;
	}

	device = device_create(
		elliptic_class, NULL, device_number,
		NULL, USERSPACE_IO_DEVICE_NAME);

	if (IS_ERR(device)) {
		cdev_del(&io_device.cdev);
		unregister_chrdev_region(device_number, 1);
		pr_err("Failed to create the device\n");
		return PTR_ERR(device);
	}

	return 0;
}

void elliptic_userspace_io_driver_exit(void)
{
	dev_t device_number = MKDEV(elliptic_userspace_major, 0);

	if (elliptic_class)
		device_destroy(elliptic_class, device_number);
	cdev_del(&io_device.cdev);
	unregister_chrdev_region(device_number, 1);
}
