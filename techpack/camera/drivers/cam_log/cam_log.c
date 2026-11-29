// SPDX-License-Identifier: GPL-2.0-only
/*
 * /dev/camlog, the Xiaomi camera log mailbox (cameralog.ko of the taoyao
 * 5.4 vendor modules; the vendor init does "chmod 0666 /dev/camlog").
 *
 * It holds one message: write() stores it, read() returns it with a
 * trailing newline and empties the box (0 bytes when nothing is pending),
 * poll() reports POLLIN while a message is pending, the ioctl does nothing.
 * Same interface and names (char device, class and node "camlog") as
 * Xiaomi's GPL cam_log.c of its later camera-kernel trees, minus the
 * unbounded copies there: a message is cut at CAMLOG_MSG_MAX - 1 bytes and
 * a read never returns more than the reader asked for.
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#define CAMLOG_NAME	"camlog"
#define CAMLOG_MSG_MAX	1024

static DEFINE_MUTEX(camlog_lock);
static DECLARE_WAIT_QUEUE_HEAD(camlog_wait);
/* one byte more than a message can use, for the newline a read adds */
static char camlog_msg[CAMLOG_MSG_MAX];
static size_t camlog_len;

static int camlog_major;
static struct class *camlog_class;

static ssize_t camlog_read(struct file *file, char __user *buf, size_t count,
			   loff_t *ppos)
{
	ssize_t ret;
	size_t len;

	mutex_lock(&camlog_lock);
	len = camlog_len;
	if (!len) {
		mutex_unlock(&camlog_lock);
		return 0;
	}

	camlog_msg[len++] = '\n';
	len = min(len, count);
	if (copy_to_user(buf, camlog_msg, len))
		ret = -EFAULT;
	else
		ret = len;
	camlog_len = 0;
	mutex_unlock(&camlog_lock);

	return ret;
}

static ssize_t camlog_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	size_t len = min_t(size_t, count, CAMLOG_MSG_MAX - 1);

	mutex_lock(&camlog_lock);
	if (copy_from_user(camlog_msg, buf, len)) {
		camlog_len = 0;
		mutex_unlock(&camlog_lock);
		return -EFAULT;
	}
	/* as with the stock driver's strlen(), a message ends at a NUL */
	camlog_len = strnlen(camlog_msg, len);
	mutex_unlock(&camlog_lock);

	wake_up_interruptible(&camlog_wait);

	return count;
}

static __poll_t camlog_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &camlog_wait, wait);

	return READ_ONCE(camlog_len) ? EPOLLIN | EPOLLRDNORM : 0;
}

static long camlog_ioctl(struct file *file, unsigned int cmd,
			 unsigned long arg)
{
	return 0;
}

static int camlog_release(struct inode *inode, struct file *file)
{
	wake_up_interruptible(&camlog_wait);

	return 0;
}

static const struct file_operations camlog_fops = {
	.owner = THIS_MODULE,
	.read = camlog_read,
	.write = camlog_write,
	.poll = camlog_poll,
	.unlocked_ioctl = camlog_ioctl,
	.compat_ioctl = camlog_ioctl,
	.release = camlog_release,
	.llseek = noop_llseek,
};

static int __init camlog_init(void)
{
	struct device *dev;
	int ret;

	camlog_major = register_chrdev(0, CAMLOG_NAME, &camlog_fops);
	if (camlog_major < 0)
		return camlog_major;

	camlog_class = class_create(CAMLOG_NAME);
	if (IS_ERR(camlog_class)) {
		ret = PTR_ERR(camlog_class);
		goto unregister;
	}

	dev = device_create(camlog_class, NULL, MKDEV(camlog_major, 0), NULL,
			    CAMLOG_NAME);
	if (IS_ERR(dev)) {
		ret = PTR_ERR(dev);
		goto destroy_class;
	}

	return 0;

destroy_class:
	class_destroy(camlog_class);
unregister:
	unregister_chrdev(camlog_major, CAMLOG_NAME);
	return ret;
}
module_init(camlog_init);

static void __exit camlog_exit(void)
{
	device_destroy(camlog_class, MKDEV(camlog_major, 0));
	class_destroy(camlog_class);
	unregister_chrdev(camlog_major, CAMLOG_NAME);
}
module_exit(camlog_exit);

MODULE_DESCRIPTION("Xiaomi camera log device (/dev/camlog)");
MODULE_LICENSE("GPL");
