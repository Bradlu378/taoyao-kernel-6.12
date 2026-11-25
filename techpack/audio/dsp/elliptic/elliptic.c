// SPDX-License-Identifier: GPL-2.0-only
/**
* Copyright Elliptic Labs
*
* Elliptic Labs ultrasound virtual proximity sensor, character devices
* /dev/elliptic0 and /dev/elliptic1 (class "chardev"), as built by the
* Xiaomi taoyao 5.4 kernel into q6_dlkm (CONFIG_ELUS_PROXIMITY).
*/
/* #define DEBUG */
#include <linux/module.h>
#include <linux/kernel.h>
/*  includes the file structure, that is, file open read close */
#include <linux/fs.h>

/* include the character device, makes cdev avilable */
#include <linux/cdev.h>
#include <linux/semaphore.h>

/* includes copy_user vice versa */
#include <linux/uaccess.h>
#include <linux/spinlock.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/err.h>
#include <linux/stat.h>
#include <linux/init.h>
#include <linux/types.h>
#include <linux/kdev_t.h>
#include <linux/device.h>

#include <linux/pm_wakeup.h>
#include <linux/kfifo.h>
#include <linux/poll.h>
#include <linux/kobject.h>
#include <linux/compat.h>

#include <elliptic/elliptic_sysfs.h>
#include <elliptic/elliptic_device.h>
#include <elliptic/elliptic_data_io.h>
#include <elliptic/elliptic_mixer_controls.h>
#include <dsp/apr_elliptic.h>
#include "../q6_init.h"

/* largest parameter block the DSP module takes (afe_ultrasound_set_params_t) */
#define ELLIPTIC_MAX_SET_PARAMS_BYTES (ELLIPTIC_SET_PARAMS_SIZE * 4)

static struct elliptic_device *elliptic_devices;

/* Global variable for the device class*/
struct class *elliptic_class;

/* Major number provided by the kernel*/
static dev_t elliptic_major;

static struct wakeup_source *wake_source;


void elliptic_data_cancel(struct elliptic_data *elliptic_data)
{
	atomic_set(&elliptic_data->abort_io, 1);
	wake_up_interruptible(&elliptic_data->fifo_isr_not_empty);
}

void elliptic_data_reset_debug_counters(struct elliptic_data *elliptic_data)
{
	elliptic_data->isr_fifo_discard = 0;
}

void elliptic_data_print_debug_counters(struct elliptic_data *elliptic_data)
{
	if (elliptic_data->isr_fifo_discard > 0) {
		EL_PRINT_E("isr fifo discarded %u frames",
			elliptic_data->isr_fifo_discard);
	}

	if (elliptic_data->userspace_read_total !=
		elliptic_data->isr_write_total) {
		EL_PRINT_I("user space reads / isr writes : %u / %u",
			elliptic_data->userspace_read_total,
			elliptic_data->isr_write_total);
	}

	EL_PRINT_I("total isr fifo discarded frame count : %u",
		elliptic_data->isr_fifo_discard_total);
}

void elliptic_data_update_debug_counters(struct elliptic_data
	*elliptic_data)
{
	elliptic_data->isr_fifo_discard_total +=
		elliptic_data->isr_fifo_discard;
}


/* spin lock for isr must be held prior to calling */
static void elliptic_data_flush_isr_fifo(struct elliptic_data
	*elliptic_data)
{
	kfifo_reset(&elliptic_data->fifo_isr);
}

/* spin lock for isr must be held prior to calling */
static void elliptic_data_isr_fifo_pop(struct elliptic_data
	*elliptic_data, size_t size)
{
	unsigned int fifo_result;
	static uint8_t temp_buffer[ELLIPTIC_MSG_BUF_SIZE];

	if (size > ELLIPTIC_MSG_BUF_SIZE) {
		EL_PRINT_E("pop size %zu too large", size);
		size = ELLIPTIC_MSG_BUF_SIZE;
	}

	fifo_result = kfifo_out(&elliptic_data->fifo_isr,
		temp_buffer, size);

	if (size != fifo_result)
		EL_PRINT_E("failed to pop element");
}


int elliptic_notify_gain_change_msg(int component_id, int gaindb)
{
	int32_t msg[3] = {ESCPT_COMPONENT_GAIN_CHANGE, component_id, gaindb};

	return elliptic_data_write(
		ELLIPTIC_ULTRASOUND_SET_PARAMS,
		(const char *)msg, sizeof(msg));
}

static int major;

/* inode refers to the actual file on disk */
static int device_open(struct inode *inode, struct file *filp)
{
	unsigned int dev_major;
	unsigned int minor;
	struct elliptic_device *dev;
	struct elliptic_data *elliptic_data;
	unsigned long flags;

	dev_major = imajor(inode);
	minor = iminor(inode);

	if (!elliptic_devices || dev_major != MAJOR(elliptic_major) ||
		minor >= ELLIPTIC_NUM_DEVICES) {
		EL_PRINT_W("no device found with minor=%u and major=%u",
			minor, dev_major);
		return -ENODEV; /* No such device */
	}

	dev = &elliptic_devices[minor];
	filp->private_data = dev;

	if (inode->i_cdev != &dev->cdev) {
		EL_PRINT_W("dev pointer mismatch");
		return -ENODEV; /* No such device */
	}

	if (down_interruptible(&dev->sem) != 0) {
		EL_PRINT_E("the device has been opened, unable to open lock");
		return -EINVAL;
	}

	elliptic_data = &dev->el_data;
	spin_lock_irqsave(&elliptic_data->fifo_isr_spinlock, flags);
	elliptic_data_flush_isr_fifo(elliptic_data);
	spin_unlock_irqrestore(&elliptic_data->fifo_isr_spinlock, flags);


	atomic_set(&elliptic_data->abort_io, 0);
	elliptic_data_reset_debug_counters(elliptic_data);

	EL_PRINT_I("Opened device elliptic%u", minor);
	dev->opened = 1;
	return 0;
}


int elliptic_data_initialize(struct elliptic_data
	*elliptic_data, size_t queue_size,
	unsigned int wakeup_timeout, int id)
{
	int is_power_of_two;

	is_power_of_two = (queue_size != 0) && !(queue_size & (queue_size - 1));

	if (is_power_of_two != 1) {
		EL_PRINT_E("non power of 2 fifo size");
		return -EINVAL;
	}

	if (kfifo_alloc(&elliptic_data->fifo_isr,
		queue_size, GFP_KERNEL) != 0) {
		EL_PRINT_E("failed to allocate fifo isr");
		return -EINVAL;
	}

	atomic_set(&elliptic_data->abort_io, 0);
	spin_lock_init(&elliptic_data->fifo_isr_spinlock);

	elliptic_data->wakeup_timeout = wakeup_timeout;

	mutex_init(&elliptic_data->user_buffer_lock);
	init_waitqueue_head(&elliptic_data->fifo_isr_not_empty);

	return 0;
}

int elliptic_data_cleanup(struct elliptic_data *elliptic_data)
{
	kfifo_free(&elliptic_data->fifo_isr);
	return 0;
}

size_t elliptic_data_pop(struct elliptic_data
	*elliptic_data, char __user *user_buffer, size_t buffer_size)
{
	int result;
	unsigned long num_copied;
	unsigned int fifo_result;
	unsigned long flags;

	if (buffer_size < ELLIPTIC_MSG_BUF_SIZE) {
		EL_PRINT_E("buffer_size : %zu smaller than %zu",
			buffer_size, (size_t)ELLIPTIC_MSG_BUF_SIZE);
		return 0;
	}

	result = wait_event_interruptible(elliptic_data->fifo_isr_not_empty,
		(kfifo_is_empty(&elliptic_data->fifo_isr) == 0)
		|| (atomic_read(&elliptic_data->abort_io) == 1));

	if (atomic_read(&elliptic_data->abort_io) == 1) {
		atomic_set(&elliptic_data->abort_io, 0);
		EL_PRINT_D("pop cancelled");
		return 0;
	}

	if (result == 0) {
		mutex_lock(&elliptic_data->user_buffer_lock);

		spin_lock_irqsave(&elliptic_data->fifo_isr_spinlock, flags);

		fifo_result = kfifo_out(&elliptic_data->fifo_isr,
			elliptic_data->isr_swap_buffer, ELLIPTIC_MSG_BUF_SIZE);

		spin_unlock_irqrestore(&elliptic_data->fifo_isr_spinlock,
			flags);

		if (fifo_result == 0) {
			mutex_unlock(&elliptic_data->user_buffer_lock);
			EL_PRINT_E("failed to copy: fifo isr -> swap buffer %u",
				fifo_result);
			return 0;
		}

		num_copied = copy_to_user(user_buffer,
						elliptic_data->isr_swap_buffer,
						ELLIPTIC_MSG_BUF_SIZE);

		mutex_unlock(&elliptic_data->user_buffer_lock);

		if (num_copied != 0) {
			EL_PRINT_E("failed copy to user");
			return 0;
		}
		++elliptic_data->userspace_read_total;
	} else {
		if (-ERESTARTSYS == result)
			EL_PRINT_I("wait interrupted");
		else
			EL_PRINT_E("wait error = %d", result);

		return 0;
	}

	return (size_t)ELLIPTIC_MSG_BUF_SIZE;
}



/* push data to specific device or all devices */
int elliptic_data_push(int deviceid,
	const char *buffer,
	size_t buffer_size,
	elliptic_data_push_t data_source)
{
	size_t available_space;
	size_t space_required;
	size_t zeros_to_pad;
	int err;
	int i;
	int i_max;

	unsigned long flags;
	struct elliptic_device *device;
	struct elliptic_data *elliptic_data;
	unsigned int fifo_result;
	static const uint8_t zero_pad_buffer[ELLIPTIC_MSG_BUF_SIZE] = { 0 };
	const char *src = buffer;
	char *user_copy = NULL;

	err = 0;
	fifo_result = 0;
	if (buffer_size > ELLIPTIC_MSG_BUF_SIZE)
		return -EINVAL;

	if (!elliptic_devices)
		return -ENODEV;

	zeros_to_pad = ELLIPTIC_MSG_BUF_SIZE - buffer_size;

	i = 0;
	i_max = ELLIPTIC_NUM_DEVICES;

	if (deviceid != ELLIPTIC_ALL_DEVICES) {
		if (deviceid < 0 || deviceid >= ELLIPTIC_NUM_DEVICES)
			return -EINVAL;
		/* Copy to specific device */
		i = deviceid;
		i_max = i + 1;
	}

	if (data_source == ELLIPTIC_DATA_PUSH_FROM_USERSPACE) {
		user_copy = memdup_user((const void __user __force *)buffer,
			buffer_size);
		if (IS_ERR(user_copy))
			return PTR_ERR(user_copy);
		src = user_copy;
	}

	for (; i < i_max; ++i) {
		device = &elliptic_devices[i];
		elliptic_data = &device->el_data;

		if ((!device->opened))
			continue;

		space_required = ELLIPTIC_MSG_BUF_SIZE;

		spin_lock_irqsave(&elliptic_data->fifo_isr_spinlock, flags);

		available_space = kfifo_avail(&elliptic_data->fifo_isr);

		if (available_space < space_required) {

			++elliptic_data->isr_fifo_discard;
			elliptic_data_isr_fifo_pop(elliptic_data,
				ELLIPTIC_MSG_BUF_SIZE);
		}

		fifo_result = kfifo_in(&elliptic_data->fifo_isr,
			src, buffer_size);

		/* Drop empty kernel pushes */
		if (data_source == ELLIPTIC_DATA_PUSH_FROM_KERNEL &&
			fifo_result == 0) {
			spin_unlock_irqrestore(
				&elliptic_data->fifo_isr_spinlock,
				flags);
			continue;
		}

		if (zeros_to_pad > 0) {
			fifo_result = kfifo_in(
				&elliptic_data->fifo_isr, zero_pad_buffer,
				zeros_to_pad);

			if (fifo_result == 0) {
				elliptic_data_isr_fifo_pop(elliptic_data,
					buffer_size);

				spin_unlock_irqrestore(
					&elliptic_data->fifo_isr_spinlock,
					flags);

				++elliptic_data->isr_fifo_discard;
				continue;
			}
		}


		++elliptic_data->isr_write_total;
		spin_unlock_irqrestore(
			&elliptic_data->fifo_isr_spinlock, flags);
		wake_up_interruptible(&elliptic_data->fifo_isr_not_empty);
		__pm_wakeup_event(wake_source, elliptic_data->wakeup_timeout);
	}

	kfree(user_copy);
	return err;
}

int elliptic_open_port(int portid)
{
	return elliptic_io_open_port(portid);
}

int elliptic_close_port(int portid)
{
	return elliptic_io_close_port(portid);
}


int32_t elliptic_data_write(uint32_t message_id,
	const char *data, size_t data_size)
{
	int32_t err_dsp;
	/* int32_t err_us; */

	err_dsp = 0;
	err_dsp = elliptic_data_io_write(message_id, data, data_size);
	if (err_dsp)
		EL_PRINT_E("Failed write to DSP");
	return err_dsp;

	/*
	* err_us = 0;
	* err_us = elliptic_userspace_ctrl_write(message_id, data, data_size);
	* if(err_us){
	*	EL_PRINT_E("Failed write to user space");
	*}
	*
	*return (err_dsp | err_us);
	*/
}



/**
*
* @return Number of bytes read.
*/
static ssize_t device_read(struct file *fp, char __user *buff,
	size_t length, loff_t *ppos)
{
	ssize_t bytes_read = 0;
	struct elliptic_device *elliptic_device;
	struct elliptic_data *elliptic_data;

	elliptic_device = (struct elliptic_device *)fp->private_data;
	elliptic_data = (struct elliptic_data *)&elliptic_device->el_data;

	bytes_read = elliptic_data_pop(elliptic_data, buff, length);

	return bytes_read;
}

/**
*
* @return number of bytes actually written
*/
static ssize_t device_write(struct file *fp, const char __user *buff,
	size_t length, loff_t *ppos)
{
	ssize_t ret_val;
	char *kbuf;

	ret_val = 0;
	if ((buff != NULL) && (length != 0)) {
		if (length > ELLIPTIC_MAX_SET_PARAMS_BYTES)
			return -EINVAL;

		kbuf = memdup_user(buff, length);
		if (IS_ERR(kbuf))
			return PTR_ERR(kbuf);

		ret_val = elliptic_data_io_write(ELLIPTIC_ULTRASOUND_SET_PARAMS,
			kbuf, length);
		kfree(kbuf);
	}

	return ret_val < 0 ? ret_val : (ssize_t)length;
}


#ifdef CONFIG_COMPAT
/*
 * IOCTL_ELLIPTIC_DATA_IO_MIRROR carries the size of a pointer in its
 * number: a 32-bit caller (a 32-bit audio HAL) sends this one. The other
 * ioctls have the same number for both; compat_ptr_ioctl() converts the
 * argument.
 */
#define IOCTL_ELLIPTIC_DATA_IO_MIRROR_32 \
	_IOW(IOCTL_ELLIPTIC_APP, 117, compat_uptr_t)
#endif

static long device_ioctl(struct file *fp, unsigned int number,
	unsigned long param)
{
	struct elliptic_device *device;
	struct elliptic_data *elliptic_data;
	int err;
	unsigned int mirror_hdr[2];
	unsigned int mirror_tag, mirror_payload_size;
	unsigned char __user *data_ptr;
	char *payload;

	device = (struct elliptic_device *)(fp->private_data);
	elliptic_data = &device->el_data;

	switch (number) {
	case IOCTL_ELLIPTIC_DATA_IO_CANCEL:
		EL_PRINT_D("IOCTL_ELLIPTIC_CANCEL_READ %lu",
			param);
		elliptic_data_cancel(elliptic_data);
		break;

	case IOCTL_ELLIPTIC_DATA_IO_MIRROR:
#ifdef CONFIG_COMPAT
	case IOCTL_ELLIPTIC_DATA_IO_MIRROR_32:
#endif
		/* [u32 tag][u32 payload size][payload] */
		data_ptr = (unsigned char __user *)param;
		if (copy_from_user(mirror_hdr, data_ptr, sizeof(mirror_hdr)))
			return -EFAULT;
		mirror_tag = mirror_hdr[0];
		mirror_payload_size = mirror_hdr[1];

		if ((mirror_tag == MIRROR_TAG) &&
			(mirror_payload_size != 0) &&
			(mirror_payload_size <=
			ELLIPTIC_MAX_SET_PARAMS_BYTES)) {

			payload = memdup_user(data_ptr + sizeof(mirror_hdr),
				mirror_payload_size);
			if (IS_ERR(payload))
				return PTR_ERR(payload);

			err = elliptic_data_io_write(
				ELLIPTIC_ULTRASOUND_SET_PARAMS,
				payload, mirror_payload_size);
			kfree(payload);

			if (err != 0) {
				EL_PRINT_E("elliptic_data_io_write failed");
				return err;
			}

		} else {
			EL_PRINT_E("TAG or Length is not valid");
			return -EINVAL;
		}

		break;

	default:
		EL_PRINT_W("UNKNOWN IOCTL number=%u", number);
		return -ENOTTY;
	}

	return 0;
}


static __poll_t device_poll(struct file *file,
	struct poll_table_struct *poll_table)
{
	__poll_t mask;

	struct elliptic_device *device;
	struct elliptic_data *elliptic_data;

	mask = 0;
	device = (struct elliptic_device *)file->private_data;
	elliptic_data = (struct elliptic_data *)&device->el_data;

	poll_wait(file, &elliptic_data->fifo_isr_not_empty, poll_table);

	if (!kfifo_is_empty(&elliptic_data->fifo_isr))
		mask = EPOLLIN | EPOLLRDNORM;

	return mask;
}


static int device_close(struct inode *inode, struct file *filp)
{
	struct elliptic_device *device;
	struct elliptic_data *elliptic_data;
	unsigned int minor;

	device = filp->private_data;
	minor = iminor(inode);
	if (device == NULL) {
		EL_PRINT_E("device not found");
		return -ENODEV;
	}
	elliptic_data = &device->el_data;

	device->opened = 0;
	elliptic_data_update_debug_counters(elliptic_data);
	elliptic_data_print_debug_counters(elliptic_data);
	elliptic_data_cancel(elliptic_data);
	up(&device->sem);

	EL_PRINT_I("Closed device elliptic%u", minor);
	return 0;
}

/* defines the file operations provided by the driver */
static const struct file_operations elliptic_fops = {
	.owner = THIS_MODULE, /* prevents unloading when operations are in use*/
	.open = device_open,  /*to open the device*/
	.write = device_write, /*to write to the device*/
	.read = device_read, /*to read the device*/
	.poll = device_poll,
	.unlocked_ioctl = device_ioctl, /* IOCTL calls */
	.compat_ioctl = compat_ptr_ioctl,
	.release = device_close, /*to close the device*/
};


static int elliptic_device_initialize(struct elliptic_device
	*elliptic_device, int minor, struct class *class)
{
	int err;
	dev_t device_number;
	struct device *device;

	if (elliptic_device == NULL || class == NULL)
		return -EINVAL;

	err = 0;
	device = NULL;
	device_number = MKDEV(MAJOR(elliptic_major), minor);
	/* Memory is to be allocated when the device is opened the first time */
	sema_init(&elliptic_device->sem, 1);
	cdev_init(&elliptic_device->cdev, &elliptic_fops);
	elliptic_device->cdev.owner = THIS_MODULE;

	err = cdev_add(&elliptic_device->cdev, device_number, 1);

	if (err) {
		EL_PRINT_E("error %d while trying to add %s%d",
			err, ELLIPTIC_DEVICENAME, minor);
		return err;
	}

	device = device_create(class, NULL, device_number,
		NULL, ELLIPTIC_DEVICENAME "%d", minor);

	if (IS_ERR(device)) {
		err = PTR_ERR(device);
		EL_PRINT_E("error %d while trying to create %s%d",
			err, ELLIPTIC_DEVICENAME, minor);
		cdev_del(&elliptic_device->cdev);
		return err;
	}

	elliptic_device->device = device;

	return 0;
}

static void elliptic_device_cleanup(struct elliptic_device *dev, int minor,
	struct class *class)

{
	if (dev == NULL || class == NULL)
		return;
	device_destroy(class, MKDEV(MAJOR(elliptic_major), minor));
	cdev_del(&dev->cdev);
	dev->device = NULL;
}

/*
 * Tears down what elliptic_driver_init() set up: devices_to_destroy device
 * nodes (cdev + /dev entry) and data_to_cleanup fifos.
 */
static void elliptic_driver_cleanup(int devices_to_destroy,
	int data_to_cleanup)
{
	int i;

	if (elliptic_devices) {
		for (i = 0; i < devices_to_destroy; ++i)
			elliptic_device_cleanup(
				&elliptic_devices[i], i, elliptic_class);

		for (i = 0; i < data_to_cleanup; ++i)
			elliptic_data_cleanup(&elliptic_devices[i].el_data);

		kfree(elliptic_devices);
		elliptic_devices = NULL;
	}

	if (!IS_ERR_OR_NULL(elliptic_class))
		class_destroy(elliptic_class);
	elliptic_class = NULL;

	unregister_chrdev_region(
		MKDEV(MAJOR(elliptic_major), 0), ELLIPTIC_NUM_DEVICES);
}


int __init elliptic_driver_init(void)
{
	int err;
	int i;
	int devices_to_destroy;
	int data_to_cleanup;
	dev_t device_number = MKDEV(major, 0);

	if (major) {
		err = register_chrdev_region(device_number, ELLIPTIC_NUM_DEVICES,
			ELLIPTIC_DEVICENAME);
	} else {
		err = alloc_chrdev_region(&device_number, 0, ELLIPTIC_NUM_DEVICES,
			ELLIPTIC_DEVICENAME);
		major = MAJOR(device_number);
	}

	devices_to_destroy = 0;
	data_to_cleanup = 0;

	if (err < 0) {
		EL_PRINT_E("Failed to allocate cdev region");
		return err;
	}

	elliptic_major = device_number;
	/* /sys/class/chardev/elliptic{0,1} */
	elliptic_class = class_create("chardev");

	if (IS_ERR(elliptic_class)) {
		err = PTR_ERR(elliptic_class);
		elliptic_class = NULL;
		EL_PRINT_E("Class creation failed");
		goto fail;
	}

	elliptic_devices = kcalloc(ELLIPTIC_NUM_DEVICES,
		sizeof(struct elliptic_device), GFP_KERNEL);

	if (elliptic_devices == NULL) {
		err = -ENOMEM;
		EL_PRINT_E("elliptic_devices creation failed");
		goto fail;
	}


	for (i = 0; i < ELLIPTIC_NUM_DEVICES; ++i) {
		err = elliptic_data_initialize(&elliptic_devices[i].el_data,
			ELLIPTIC_DATA_FIFO_SIZE, ELLIPTIC_WAKEUP_TIMEOUT, i);
		if (err) {
			EL_PRINT_E("elliptic data initialize failed failed %d", i);
			goto fail;
		}
		data_to_cleanup = i + 1;

		err = elliptic_device_initialize(&elliptic_devices[i], i,
			elliptic_class);
		if (err) {
			EL_PRINT_E("elliptic device initialize failed %d", i);
			goto fail;
		}
		devices_to_destroy = i + 1;
	}

	err = elliptic_initialize_sysfs();
	if (err)
		goto fail;

	err = elliptic_data_io_initialize();
	if (err)
		goto fail_sysfs;

	err = elliptic_userspace_io_driver_init();
	if (err)
		goto fail_io;

	err = elliptic_userspace_ctrl_driver_init();
	if (err)
		goto fail_us_io;

	wake_source = wakeup_source_register(NULL, "elliptic_wake_source");
	if (wake_source == NULL) {
		EL_PRINT_E("wake_source register failed");
		err = -ENOMEM;
		goto fail_us_ctrl;
	}

	EL_PRINT_I("elliptic_class creation name %s", elliptic_class->name);

	return 0;

fail_us_ctrl:
	elliptic_userspace_ctrl_driver_exit();
fail_us_io:
	elliptic_userspace_io_driver_exit();
fail_io:
	elliptic_data_io_cleanup();
fail_sysfs:
	elliptic_cleanup_sysfs();
fail:
	elliptic_driver_cleanup(devices_to_destroy, data_to_cleanup);
	return err;
}


void elliptic_driver_exit(void)
{
	/* nothing was set up, or elliptic_driver_init() failed and cleaned up */
	if (!elliptic_devices)
		return;

	wakeup_source_unregister(wake_source);
	wake_source = NULL;

	/* the userspace io nodes live in elliptic_class: remove them first */
	elliptic_userspace_ctrl_driver_exit();
	elliptic_userspace_io_driver_exit();
	elliptic_cleanup_sysfs();
	elliptic_data_io_cleanup();
	elliptic_driver_cleanup(ELLIPTIC_NUM_DEVICES, ELLIPTIC_NUM_DEVICES);
}

MODULE_AUTHOR("Elliptic Labs");
MODULE_DESCRIPTION("Providing Interface to UPS data");
MODULE_LICENSE("GPL");
