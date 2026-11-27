// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi touch feature core (/dev/xiaomi-touch, /sys/class/touch/touch_dev,
 * and /proc/last_touch_events).
 */

#define pr_fmt(fmt) "xiaomi_touch: " fmt

#include <linux/errno.h>
#include <linux/gfp.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/mi_disp_fod.h>

#include "xiaomi_touch.h"

static struct xiaomi_touch_pdata *touch_pdata;

/* raw frame shared with the THP HAL through mmap(/dev/xiaomi-touch) */
#define RAW_SIZE (PAGE_SIZE * 12)

#define TOUCH_ID_NUM 2

static struct xiaomi_touch xiaomi_touch_dev;

static struct xiaomi_touch *xiaomi_touch_dev_get(int minor)
{
	if (xiaomi_touch_dev.misc_dev.minor == minor)
		return &xiaomi_touch_dev;

	return NULL;
}

static int xiaomi_touch_dev_open(struct inode *inode, struct file *file)
{
	struct xiaomi_touch *dev;
	struct xiaomi_touch_pdata *pdata;

	dev = xiaomi_touch_dev_get(iminor(inode));
	if (!dev || !dev->dev) {
		pr_err("%s: can't get dev\n", __func__);
		return -ENOMEM;
	}

	pdata = dev_get_drvdata(dev->dev);
	if (!pdata)
		return -ENODEV;

	file->private_data = pdata;

	return 0;
}

static ssize_t xiaomi_touch_dev_read(struct file *file, char __user *buf,
				     size_t count, loff_t *pos)
{
	return 0;
}

static ssize_t xiaomi_touch_dev_write(struct file *file,
				      const char __user *buf, size_t count,
				      loff_t *pos)
{
	return count;
}

static __poll_t xiaomi_touch_dev_poll(struct file *file, poll_table *wait)
{
	return 0;
}

static long xiaomi_touch_dev_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	struct xiaomi_touch_pdata *pdata = file->private_data;
	struct xiaomi_touch_interface *touch_data;
	void __user *argp = (void __user *)arg;
	int user_cmd = _IOC_NR(cmd);
	struct xiaomi_touch *dev;
	int *buf;
	long ret = 0;

	if (_IOC_TYPE(cmd) != 'T' && _IOC_TYPE(cmd) != 0)
		return -ENOTTY;

	if (!pdata || !pdata->device)
		return -ENOMEM;

	dev = pdata->device;

	/* int[MAX_BUF_SIZE]: too large for the stack next to the callbacks */
	buf = kzalloc(sizeof(int) * MAX_BUF_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	mutex_lock(&dev->mutex);

	if (copy_from_user(buf, argp, sizeof(int) * MAX_BUF_SIZE)) {
		ret = -EFAULT;
		goto out;
	}

	if (buf[0] < 0 || buf[0] >= TOUCH_ID_NUM) {
		pr_err("%s: invalid param\n", __func__);
		ret = -EINVAL;
		goto out;
	}

	touch_data = pdata->touch_data[buf[0]];
	if (!touch_data) {
		pr_err("%s: invalid memory\n", __func__);
		ret = -ENOMEM;
		goto out;
	}

	pr_debug("%s: cmd:%d, touchId:%d, mode:%d\n", __func__,
		 user_cmd, buf[0], buf[1]);

	{
		int touch_id = buf[0];

		switch (user_cmd) {
		case SET_CUR_VALUE:
			if (touch_data->setModeValue)
				buf[0] = touch_data->setModeValue(buf[1], buf[2]);
			break;
		case GET_CUR_VALUE:
		case GET_DEF_VALUE:
		case GET_MIN_VALUE:
		case GET_MAX_VALUE:
			if (touch_data->getModeValue)
				buf[0] = touch_data->getModeValue(buf[1], user_cmd);
			break;
		case RESET_MODE:
			if (touch_data->resetMode)
				buf[0] = touch_data->resetMode(buf[1]);
			break;
		case GET_MODE_VALUE:
			if (touch_data->getModeAll)
				ret = touch_data->getModeAll(buf[1], buf);
			break;
		case SET_LONG_VALUE:
			/* buf[3 .. 3 + buf[2]) is copied after the 4 word header below */
			if (buf[2] < 0 || buf[2] > MAX_BUF_SIZE - 4) {
				ret = -EINVAL;
				break;
			}
			if (touch_data->setModeLongValue)
				ret = touch_data->setModeLongValue(buf[1], buf[2],
								   &buf[3]);
			break;
		default:
			pr_err("%s: don't support mode\n", __func__);
			ret = -EINVAL;
			break;
		}

		if (ret < 0) {
			pr_err("%s: can't get data from touch driver\n", __func__);
			goto out;
		}

		/* forward every change to the THP HAL, which polls touch_thp_cmd */
		if (user_cmd == SET_CUR_VALUE) {
			touch_data->thp_cmd_buf[0] = user_cmd;
			touch_data->thp_cmd_buf[1] = touch_id;
			touch_data->thp_cmd_buf[2] = buf[1];
			touch_data->thp_cmd_buf[3] = buf[2];
			touch_data->thp_cmd_size = 4;
			sysfs_notify(&dev->dev->kobj, NULL, "touch_thp_cmd");
		} else if (user_cmd == SET_LONG_VALUE) {
			touch_data->thp_cmd_buf[0] = user_cmd;
			touch_data->thp_cmd_buf[1] = touch_id;
			touch_data->thp_cmd_buf[2] = buf[1];
			touch_data->thp_cmd_buf[3] = buf[2];
			memcpy(&touch_data->thp_cmd_buf[4], &buf[3],
			       sizeof(int) * buf[2]);
			touch_data->thp_cmd_size = 4 + buf[2];
			sysfs_notify(&dev->dev->kobj, NULL, "touch_thp_cmd");
		} else if (user_cmd == RESET_MODE) {
			touch_data->thp_cmd_buf[0] = user_cmd;
			touch_data->thp_cmd_buf[1] = touch_id;
			touch_data->thp_cmd_buf[2] = buf[1];
			touch_data->thp_cmd_size = 3;
			sysfs_notify(&dev->dev->kobj, NULL, "touch_thp_cmd");
		}
	}

	if (copy_to_user(argp, buf, sizeof(int) * MAX_BUF_SIZE))
		ret = -EFAULT;
	else
		ret = 0;

out:
	mutex_unlock(&dev->mutex);
	kfree(buf);

	return ret;
}

static int xiaomi_touch_dev_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct xiaomi_touch_pdata *pdata = file->private_data;
	unsigned long size = vma->vm_end - vma->vm_start;
	unsigned long offset = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long pfn;

	if (!pdata || !pdata->raw_data) {
		pr_err("%s: invalid memory\n", __func__);
		return -ENOMEM;
	}

	/* only the raw frame buffer may be mapped */
	if (offset >= PAGE_ALIGN(RAW_SIZE) ||
	    size > PAGE_ALIGN(RAW_SIZE) - offset)
		return -EINVAL;

	pfn = (pdata->phy_base + offset) >> PAGE_SHIFT;

	if (remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot))
		return -EAGAIN;

	pr_info("%s: remap_pfn_range %lu, size:%lu, success\n", __func__, pfn,
		size);

	return 0;
}

static int xiaomi_touch_dev_release(struct inode *inode, struct file *file)
{
	return 0;
}

static const struct file_operations xiaomitouch_dev_fops = {
	.owner = THIS_MODULE,
	.open = xiaomi_touch_dev_open,
	.read = xiaomi_touch_dev_read,
	.write = xiaomi_touch_dev_write,
	.poll = xiaomi_touch_dev_poll,
	.mmap = xiaomi_touch_dev_mmap,
	.unlocked_ioctl = xiaomi_touch_dev_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
	.release = xiaomi_touch_dev_release,
};

static struct xiaomi_touch xiaomi_touch_dev = {
	.misc_dev = {
		.minor = MISC_DYNAMIC_MINOR,
		.name = "xiaomi-touch",
		.fops = &xiaomitouch_dev_fops,
		.parent = NULL,
	},
	.mutex = __MUTEX_INITIALIZER(xiaomi_touch_dev.mutex),
	.palm_mutex = __MUTEX_INITIALIZER(xiaomi_touch_dev.palm_mutex),
	.prox_mutex = __MUTEX_INITIALIZER(xiaomi_touch_dev.prox_mutex),
	.fod_press_status_mutex =
		__MUTEX_INITIALIZER(xiaomi_touch_dev.fod_press_status_mutex),
	.gesture_mutex = __MUTEX_INITIALIZER(xiaomi_touch_dev.gesture_mutex),
	.wait_queue = __WAIT_QUEUE_HEAD_INITIALIZER(xiaomi_touch_dev.wait_queue),
};

struct class *get_xiaomi_touch_class(void)
{
	return xiaomi_touch_dev.class;
}
EXPORT_SYMBOL_GPL(get_xiaomi_touch_class);

struct device *get_xiaomi_touch_dev(void)
{
	return xiaomi_touch_dev.dev;
}
EXPORT_SYMBOL_GPL(get_xiaomi_touch_dev);

int xiaomitouch_register_modedata(int touchId,
				  struct xiaomi_touch_interface *data)
{
	struct xiaomi_touch_interface *touch_data;

	if (!touch_pdata)
		return -ENODEV;

	if (touchId < 0 || touchId >= TOUCH_ID_NUM || !data)
		return -EINVAL;

	pr_info("%s: touch %d\n", __func__, touchId);

	mutex_lock(&xiaomi_touch_dev.mutex);

	touch_data = touch_pdata->touch_data[touchId];

	if (data->setModeValue)
		touch_data->setModeValue = data->setModeValue;
	if (data->getModeValue)
		touch_data->getModeValue = data->getModeValue;
	if (data->resetMode)
		touch_data->resetMode = data->resetMode;
	if (data->getModeAll)
		touch_data->getModeAll = data->getModeAll;
	if (data->palm_sensor_read)
		touch_data->palm_sensor_read = data->palm_sensor_read;
	if (data->palm_sensor_write)
		touch_data->palm_sensor_write = data->palm_sensor_write;
	if (data->prox_sensor_read)
		touch_data->prox_sensor_read = data->prox_sensor_read;
	if (data->prox_sensor_write)
		touch_data->prox_sensor_write = data->prox_sensor_write;
	if (data->panel_vendor_read)
		touch_data->panel_vendor_read = data->panel_vendor_read;
	if (data->panel_color_read)
		touch_data->panel_color_read = data->panel_color_read;
	if (data->panel_display_read)
		touch_data->panel_display_read = data->panel_display_read;
	if (data->touch_vendor_read)
		touch_data->touch_vendor_read = data->touch_vendor_read;
	if (data->setModeLongValue)
		touch_data->setModeLongValue = data->setModeLongValue;
	if (data->get_touch_rx_num)
		touch_data->get_touch_rx_num = data->get_touch_rx_num;
	if (data->get_touch_tx_num)
		touch_data->get_touch_tx_num = data->get_touch_tx_num;
	if (data->get_touch_x_resolution)
		touch_data->get_touch_x_resolution =
			data->get_touch_x_resolution;
	if (data->get_touch_y_resolution)
		touch_data->get_touch_y_resolution =
			data->get_touch_y_resolution;
	if (data->enable_touch_raw)
		touch_data->enable_touch_raw = data->enable_touch_raw;
	if (data->enable_touch_delta)
		touch_data->enable_touch_delta = data->enable_touch_delta;
	if (data->enable_clicktouch_raw)
		touch_data->enable_clicktouch_raw = data->enable_clicktouch_raw;
	if (data->bump_sample_rate)
		touch_data->bump_sample_rate = data->bump_sample_rate;
	if (data->get_touch_super_resolution_factor)
		touch_data->get_touch_super_resolution_factor =
			data->get_touch_super_resolution_factor;

	mutex_unlock(&xiaomi_touch_dev.mutex);

	return 0;
}
EXPORT_SYMBOL_GPL(xiaomitouch_register_modedata);

int update_palm_sensor_value(int value)
{
	mutex_lock(&xiaomi_touch_dev.palm_mutex);

	if (!touch_pdata) {
		mutex_unlock(&xiaomi_touch_dev.palm_mutex);
		return -ENODEV;
	}

	if (value != touch_pdata->palm_value) {
		pr_info("%s: value:%d\n", __func__, value);
		touch_pdata->palm_value = value;
		touch_pdata->palm_changed = true;
		sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, "palm_sensor");
	}

	mutex_unlock(&xiaomi_touch_dev.palm_mutex);

	return 0;
}
EXPORT_SYMBOL_GPL(update_palm_sensor_value);

int update_prox_sensor_value(int value)
{
	mutex_lock(&xiaomi_touch_dev.prox_mutex);

	if (!touch_pdata) {
		mutex_unlock(&xiaomi_touch_dev.prox_mutex);
		return -ENODEV;
	}

	if (value != touch_pdata->prox_value) {
		pr_info("%s: value:%d\n", __func__, value);
		touch_pdata->prox_value = value;
		touch_pdata->prox_changed = true;
		sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, "prox_sensor");
	}

	mutex_unlock(&xiaomi_touch_dev.prox_mutex);

	return 0;
}
EXPORT_SYMBOL_GPL(update_prox_sensor_value);

int update_p_sensor_value(int value)
{
	return update_prox_sensor_value(value);
}
EXPORT_SYMBOL_GPL(update_p_sensor_value);

int update_fod_press_status(int value)
{
	mutex_lock(&xiaomi_touch_dev.fod_press_status_mutex);

	if (!touch_pdata) {
		mutex_unlock(&xiaomi_touch_dev.fod_press_status_mutex);
		return -ENODEV;
	}

	if (value != touch_pdata->fod_press_status_value) {
		pr_info("%s: value:%d\n", __func__, value);
		touch_pdata->fod_press_status_value = value;
		sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL,
			     "fod_press_status");
	}

	mutex_unlock(&xiaomi_touch_dev.fod_press_status_mutex);

	return 0;
}
EXPORT_SYMBOL_GPL(update_fod_press_status);

int xiaomi_touch_fod_press(int pressed)
{
	int ret;

	pressed = !!pressed;

	/* local HBM first, as the stock drivers do; absent display is fine */
	ret = mi_disp_fod_notify(pressed);
	if (ret && ret != -ENODEV)
		pr_debug("%s: mi_disp fod %d: %d\n", __func__, pressed, ret);

	return update_fod_press_status(pressed);
}
EXPORT_SYMBOL_GPL(xiaomi_touch_fod_press);

static int notify_gesture_tap(int *state, const char *attr)
{
	mutex_lock(&xiaomi_touch_dev.gesture_mutex);

	if (!touch_pdata) {
		mutex_unlock(&xiaomi_touch_dev.gesture_mutex);
		return -ENODEV;
	}

	*state = 1;
	sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, attr);

	mutex_unlock(&xiaomi_touch_dev.gesture_mutex);

	return 0;
}

int notify_gesture_single_tap(void)
{
	if (!touch_pdata)
		return -ENODEV;

	return notify_gesture_tap(&touch_pdata->gesture_single_tap_value,
				  "gesture_single_tap_state");
}
EXPORT_SYMBOL_GPL(notify_gesture_single_tap);

int notify_gesture_double_tap(void)
{
	if (!touch_pdata)
		return -ENODEV;

	return notify_gesture_tap(&touch_pdata->gesture_double_tap_value,
				  "gesture_double_tap_state");
}
EXPORT_SYMBOL_GPL(notify_gesture_double_tap);

int copy_touch_rawdata(char *raw_base, int len)
{
	if (!touch_pdata)
		return -ENODEV;

	if (!raw_base || len <= 0)
		return -EINVAL;

	if (touch_pdata->raw_data)
		memcpy(touch_pdata->raw_data, raw_base,
		       min_t(size_t, len, RAW_SIZE));

	return 0;
}
EXPORT_SYMBOL_GPL(copy_touch_rawdata);

int update_touch_rawdata(void)
{
	if (!touch_pdata)
		return -ENODEV;

	sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, "update_rawdata");

	return 0;
}
EXPORT_SYMBOL_GPL(update_touch_rawdata);

int update_clicktouch_raw(void)
{
	if (!touch_pdata)
		return -ENODEV;

	sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, "clicktouch_raw");

	return 0;
}
EXPORT_SYMBOL_GPL(update_clicktouch_raw);

int xiaomi_touch_set_suspend_state(int state)
{
	if (!touch_pdata)
		return -ENODEV;

	touch_pdata->suspend_state = state;

	sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, "suspend_state");

	return 0;
}
EXPORT_SYMBOL_GPL(xiaomi_touch_set_suspend_state);

void thp_send_cmd_to_hal(int cmd, int value)
{
	struct xiaomi_touch_interface *touch_data;

	if (!touch_pdata)
		return;

	mutex_lock(&xiaomi_touch_dev.mutex);

	touch_data = touch_pdata->touch_data[0];
	touch_data->thp_cmd_buf[0] = cmd;
	touch_data->thp_cmd_buf[1] = value;
	touch_data->thp_cmd_size = 2;
	sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, "touch_thp_cmd");

	mutex_unlock(&xiaomi_touch_dev.mutex);
}
EXPORT_SYMBOL_GPL(thp_send_cmd_to_hal);

void last_touch_events_collect(int slot, int state)
{
	struct last_touch_event *event;
	struct touch_event *event_info;
	unsigned long flags;

	if (!touch_pdata || !touch_pdata->last_touch_events ||
	    slot < 0 || slot >= MAX_TOUCH_ID)
		return;

	if (likely(READ_ONCE(touch_pdata->event_state[slot]) == state))
		return;

	spin_lock_irqsave(&touch_pdata->events_lock, flags);

	if (touch_pdata->event_state[slot] == state)
		goto unlock;

	WRITE_ONCE(touch_pdata->event_state[slot], state);
	event = touch_pdata->last_touch_events;

	event_info = &event->touch_event_buf[event->head];
	event_info->state = state ? EVENT_DOWN : EVENT_UP;
	event_info->slot = slot;
	ktime_get_real_ts64(&event_info->touch_time);
	event->head++;
	event->head &= LAST_TOUCH_EVENTS_MAX - 1;

unlock:
	spin_unlock_irqrestore(&touch_pdata->events_lock, flags);
}
EXPORT_SYMBOL_GPL(last_touch_events_collect);

/* sysfs: /sys/class/touch/touch_dev/ */

static struct xiaomi_touch_interface *primary_touch_data(void)
{
	if (!touch_pdata)
		return NULL;

	return touch_pdata->touch_data[0];
}

static int xt_parse_int(const char *buf, int *value)
{
	return sscanf(buf, "%d", value) == 1 ? 0 : -EINVAL;
}

static ssize_t palm_sensor_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	pdata->palm_changed = false;

	return sysfs_emit(buf, "%d\n", pdata->palm_value);
}

static ssize_t palm_sensor_store(struct device *dev,
				 struct device_attribute *attr, const char *buf,
				 size_t count)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);
	int input;

	if (xt_parse_int(buf, &input))
		return -EINVAL;

	if (pdata->touch_data[0]->palm_sensor_write)
		pdata->touch_data[0]->palm_sensor_write(!!input);
	else
		pr_err("%s: has not implement\n", __func__);

	pr_info("%s: value:%d\n", __func__, !!input);

	return count;
}

static ssize_t prox_sensor_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	pdata->prox_changed = false;

	return sysfs_emit(buf, "%d\n", pdata->prox_value);
}

static ssize_t prox_sensor_store(struct device *dev,
				 struct device_attribute *attr, const char *buf,
				 size_t count)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);
	int input;

	if (xt_parse_int(buf, &input))
		return -EINVAL;

	if (pdata->touch_data[0]->prox_sensor_write)
		pdata->touch_data[0]->prox_sensor_write(!!input);
	else
		pr_err("%s: has not implement\n", __func__);

	pr_info("%s: value:%d\n", __func__, !!input);

	return count;
}

static ssize_t panel_vendor_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	if (pdata->touch_data[0]->panel_vendor_read)
		return sysfs_emit(buf, "%c",
				  pdata->touch_data[0]->panel_vendor_read());

	return 0;
}

static ssize_t panel_color_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	if (pdata->touch_data[0]->panel_color_read)
		return sysfs_emit(buf, "%c",
				  pdata->touch_data[0]->panel_color_read());

	return 0;
}

static ssize_t panel_display_show(struct device *dev,
				  struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	if (pdata->touch_data[0]->panel_display_read)
		return sysfs_emit(buf, "%c",
				  pdata->touch_data[0]->panel_display_read());

	return 0;
}

static ssize_t touch_vendor_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	if (pdata->touch_data[0]->touch_vendor_read)
		return sysfs_emit(buf, "%c",
				  pdata->touch_data[0]->touch_vendor_read());

	return 0;
}

static ssize_t xiaomi_touch_tx_num_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	if (pdata->touch_data[0]->get_touch_tx_num)
		return sysfs_emit(buf, "%d\n",
				  pdata->touch_data[0]->get_touch_tx_num());

	return 0;
}

static ssize_t xiaomi_touch_rx_num_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	if (pdata->touch_data[0]->get_touch_rx_num)
		return sysfs_emit(buf, "%d\n",
				  pdata->touch_data[0]->get_touch_rx_num());

	return 0;
}

static ssize_t xiaomi_touch_x_resolution_show(struct device *dev,
					      struct device_attribute *attr,
					      char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	if (pdata->touch_data[0]->get_touch_x_resolution)
		return sysfs_emit(buf, "%d\n",
				  pdata->touch_data[0]->get_touch_x_resolution());

	return 0;
}

static ssize_t xiaomi_touch_y_resolution_show(struct device *dev,
					      struct device_attribute *attr,
					      char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	if (pdata->touch_data[0]->get_touch_y_resolution)
		return sysfs_emit(buf, "%d\n",
				  pdata->touch_data[0]->get_touch_y_resolution());

	return 0;
}

static ssize_t enable_touchraw_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_interface *touch_data = primary_touch_data();

	if (!touch_data)
		return -ENOMEM;

	return sysfs_emit(buf, "%d\n", touch_data->is_enable_touchraw);
}

static ssize_t enable_touchraw_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf, size_t count)
{
	struct xiaomi_touch_interface *touch_data = primary_touch_data();
	int input;

	if (!touch_data)
		return -ENOMEM;

	if (xt_parse_int(buf, &input))
		return -EINVAL;

	pr_info("%s: %d\n", __func__, input);
	if (touch_data->enable_touch_raw)
		touch_data->enable_touch_raw(!!input);

	touch_data->is_enable_touchraw = !!input;
	touch_pdata->raw_tail = 0;
	touch_pdata->raw_head = 0;

	return count;
}

static ssize_t enable_touchdelta_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_interface *touch_data = primary_touch_data();

	if (!touch_data)
		return -ENOMEM;

	return sysfs_emit(buf, "%d\n", touch_data->is_enable_touchdelta);
}

static ssize_t enable_touchdelta_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct xiaomi_touch_interface *touch_data = primary_touch_data();
	int input;

	if (!touch_data)
		return -ENOMEM;

	if (xt_parse_int(buf, &input))
		return -EINVAL;

	pr_info("%s: %d\n", __func__, input);
	if (touch_data->enable_touch_delta)
		touch_data->enable_touch_delta(!!input);

	touch_data->is_enable_touchdelta = !!input;

	return count;
}

/* binary: thp_cmd_size ints, as stock */
static ssize_t thp_cmd_status_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_interface *touch_data;
	ssize_t len;

	mutex_lock(&xiaomi_touch_dev.mutex);

	touch_data = primary_touch_data();
	if (!touch_data) {
		mutex_unlock(&xiaomi_touch_dev.mutex);
		return -ENOMEM;
	}

	len = clamp_t(int, touch_data->thp_cmd_size, 0, MAX_BUF_SIZE) *
	      sizeof(int);
	memcpy(buf, touch_data->thp_cmd_buf, len);

	mutex_unlock(&xiaomi_touch_dev.mutex);

	return len;
}

/* "a b c ..." decimal words separated by single or repeated spaces */
static ssize_t thp_cmd_status_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct xiaomi_touch_interface *touch_data;
	unsigned int *input;
	bool new_data = false;
	int para_cnt = 0;
	const char *p;
	int i = 0;

	input = kcalloc(MAX_BUF_SIZE, sizeof(*input), GFP_KERNEL);
	if (!input)
		return -ENOMEM;

	for (p = buf; *p != '\0' && p < buf + count; p++) {
		if (*p >= '0' && *p <= '9') {
			if (!new_data) {
				if (para_cnt >= MAX_BUF_SIZE)
					break;
				new_data = true;
				para_cnt++;
			}
			input[i] = input[i] * 10 + (*p - '0');
		} else if (*p == ' ') {
			if (new_data) {
				i++;
				new_data = false;
			}
		} else {
			break;
		}
	}

	pr_info("%s: size:%d, cmd:%u, %u, %u, %u\n", __func__, para_cnt,
		input[0], input[1], input[2], input[3]);

	mutex_lock(&xiaomi_touch_dev.mutex);

	touch_data = primary_touch_data();
	if (!touch_data) {
		mutex_unlock(&xiaomi_touch_dev.mutex);
		kfree(input);
		return -ENOMEM;
	}

	memcpy(touch_data->thp_cmd_buf, input, sizeof(int) * para_cnt);
	touch_data->thp_cmd_size = para_cnt;
	sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, "touch_thp_cmd");

	mutex_unlock(&xiaomi_touch_dev.mutex);
	kfree(input);

	return count;
}

/* the THP tuning values: stored and announced to the THP HAL */
#define THP_PARAM_ATTR(_name, _field, _notify)				\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	struct xiaomi_touch_interface *touch_data = primary_touch_data(); \
									\
	if (!touch_data)						\
		return -ENOMEM;						\
									\
	return sysfs_emit(buf, "%d\n", touch_data->_field);		\
}									\
									\
static ssize_t _name##_store(struct device *dev,			\
			     struct device_attribute *attr,		\
			     const char *buf, size_t count)		\
{									\
	struct xiaomi_touch_interface *touch_data = primary_touch_data(); \
	int input;							\
									\
	if (!touch_data)						\
		return -ENOMEM;						\
									\
	if (xt_parse_int(buf, &input))					\
		return -EINVAL;						\
									\
	pr_info("%s: %d\n", __func__, input);				\
	touch_data->_field = input;					\
	sysfs_notify(&xiaomi_touch_dev.dev->kobj, NULL, _notify);	\
									\
	return count;							\
}

THP_PARAM_ATTR(thp_downthreshold, thp_downthreshold, "touch_thp_downthd")
THP_PARAM_ATTR(thp_upthreshold, thp_upthreshold, "touch_thp_upthd")
THP_PARAM_ATTR(thp_movethreshold, thp_movethreshold, "touch_thp_movethd")
THP_PARAM_ATTR(thp_islandthreshold, thp_islandthreshold, "touch_thp_islandthd")
THP_PARAM_ATTR(thp_noisefilter, thp_noisefilter, "touch_thp_noisefilter")
THP_PARAM_ATTR(thp_smooth, thp_smooth, "touch_thp_smooth")
THP_PARAM_ATTR(thp_dump_frame, thp_dump_raw, "touch_thp_dump")

static ssize_t update_rawdata_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", "1");
}

static ssize_t enable_clicktouch_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%s\n", "1");
}

static ssize_t enable_clicktouch_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	struct xiaomi_touch_interface *touch_data = primary_touch_data();
	int input;

	if (!touch_data)
		return -ENOMEM;

	if (xt_parse_int(buf, &input))
		return -EINVAL;

	pr_info("%s: %d\n", __func__, input);
	if (touch_data->enable_clicktouch_raw)
		touch_data->enable_clicktouch_raw(input);

	return count;
}

static ssize_t xiaomi_touch_suspend_state_show(struct device *dev,
					       struct device_attribute *attr,
					       char *buf)
{
	if (!touch_pdata)
		return -ENODEV;

	return sysfs_emit(buf, "%d\n", touch_pdata->suspend_state);
}

static ssize_t fod_press_status_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", pdata->fod_press_status_value);
}

static ssize_t bump_sample_rate_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_interface *touch_data = primary_touch_data();

	if (!touch_data)
		return -ENOMEM;

	return sysfs_emit(buf, "%d\n", touch_data->bump_sample_rate_status);
}

static ssize_t bump_sample_rate_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct xiaomi_touch_interface *touch_data;
	int input, ret;

	if (xt_parse_int(buf, &input))
		return -EINVAL;

	input = !!input;

	mutex_lock(&xiaomi_touch_dev.mutex);

	touch_data = primary_touch_data();
	if (!touch_data)
		ret = -ENOMEM;
	else if (touch_data->bump_sample_rate)
		ret = touch_data->bump_sample_rate(input);
	else if (touch_data->setModeValue)
		ret = touch_data->setModeValue(Touch_Game_Mode, input);
	else
		ret = -ENODEV;

	if (ret >= 0)
		touch_data->bump_sample_rate_status = input;

	mutex_unlock(&xiaomi_touch_dev.mutex);

	pr_info("%s: %d, ret %d\n", __func__, input, ret);

	return ret < 0 ? ret : count;
}

static ssize_t gesture_single_tap_state_show(struct device *dev,
					     struct device_attribute *attr,
					     char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", pdata->gesture_single_tap_value);
}

static ssize_t gesture_single_tap_state_store(struct device *dev,
					      struct device_attribute *attr,
					      const char *buf, size_t count)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);
	int input;

	if (xt_parse_int(buf, &input))
		return -EINVAL;

	mutex_lock(&xiaomi_touch_dev.gesture_mutex);
	pdata->gesture_single_tap_value = !!input;
	mutex_unlock(&xiaomi_touch_dev.gesture_mutex);

	return count;
}

static ssize_t gesture_double_tap_state_show(struct device *dev,
					     struct device_attribute *attr,
					     char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", pdata->gesture_double_tap_value);
}

static ssize_t gesture_double_tap_state_store(struct device *dev,
					      struct device_attribute *attr,
					      const char *buf, size_t count)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);
	int input;

	if (xt_parse_int(buf, &input))
		return -EINVAL;

	mutex_lock(&xiaomi_touch_dev.gesture_mutex);
	pdata->gesture_double_tap_value = !!input;
	mutex_unlock(&xiaomi_touch_dev.gesture_mutex);

	return count;
}

/* Sysfs enable attributes polled by AOSP/Xiaomi gesture & UDFPS HALs. */
#define XT_ENABLE_ATTR(_name, _mode)					\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);	\
									\
	return sysfs_emit(buf, "%d\n", pdata->_name);			\
}									\
									\
static ssize_t _name##_store(struct device *dev,			\
			     struct device_attribute *attr,		\
			     const char *buf, size_t count)		\
{									\
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);	\
	bool enabled;							\
	int input;							\
									\
	if (sysfs_streq(buf, "enable"))					\
		enabled = true;						\
	else if (sysfs_streq(buf, "disable"))				\
		enabled = false;					\
	else if (!kstrtobool(buf, &enabled))				\
		;							\
	else if (!kstrtoint(buf, 0, &input))				\
		enabled = !!input;					\
	else								\
		return -EINVAL;						\
									\
	mutex_lock(&xiaomi_touch_dev.gesture_mutex);			\
	pdata->_name = enabled;						\
	mutex_unlock(&xiaomi_touch_dev.gesture_mutex);			\
									\
	if (pdata->touch_data[0] && pdata->touch_data[0]->setModeValue)	\
		pdata->touch_data[0]->setModeValue(_mode, enabled ? 1 : 0); \
									\
	return count;							\
}

XT_ENABLE_ATTR(gesture_single_tap_enabled, Touch_Aod_Enable)
XT_ENABLE_ATTR(gesture_double_tap_enabled, Touch_Doubletap_Mode)
XT_ENABLE_ATTR(fod_longpress_gesture_enabled, Touch_Fod_Enable)

static ssize_t resolution_factor_show(struct device *dev,
				      struct device_attribute *attr, char *buf)
{
	struct xiaomi_touch_pdata *pdata = dev_get_drvdata(dev);
	int factor = 1;

	if (pdata->touch_data[0]->get_touch_super_resolution_factor)
		factor = pdata->touch_data[0]->get_touch_super_resolution_factor();

	return sysfs_emit(buf, "%d\n", factor);
}

/* stock names and modes (0664 = S_IRUGO | S_IWUSR | S_IWGRP) */
static DEVICE_ATTR(touch_thp_cmd, 0664, thp_cmd_status_show,
		   thp_cmd_status_store);
static DEVICE_ATTR(touch_thp_islandthd, 0664, thp_islandthreshold_show,
		   thp_islandthreshold_store);
static DEVICE_ATTR(touch_thp_downthd, 0664, thp_downthreshold_show,
		   thp_downthreshold_store);
static DEVICE_ATTR(touch_thp_upthd, 0664, thp_upthreshold_show,
		   thp_upthreshold_store);
static DEVICE_ATTR(touch_thp_movethd, 0664, thp_movethreshold_show,
		   thp_movethreshold_store);
static DEVICE_ATTR(touch_thp_smooth, 0664, thp_smooth_show, thp_smooth_store);
static DEVICE_ATTR(touch_thp_dump, 0664, thp_dump_frame_show,
		   thp_dump_frame_store);
static DEVICE_ATTR(touch_thp_noisefilter, 0664, thp_noisefilter_show,
		   thp_noisefilter_store);
static DEVICE_ATTR(enable_touch_raw, 0664, enable_touchraw_show,
		   enable_touchraw_store);
static DEVICE_ATTR(enable_touch_delta, 0664, enable_touchdelta_show,
		   enable_touchdelta_store);
static DEVICE_ATTR(palm_sensor, 0664, palm_sensor_show, palm_sensor_store);
static DEVICE_ATTR(prox_sensor, 0664, prox_sensor_show, prox_sensor_store);
static DEVICE_ATTR(clicktouch_raw, 0664, enable_clicktouch_show,
		   enable_clicktouch_store);
static DEVICE_ATTR(panel_vendor, 0444, panel_vendor_show, NULL);
static DEVICE_ATTR(panel_color, 0444, panel_color_show, NULL);
static DEVICE_ATTR(panel_display, 0444, panel_display_show, NULL);
static DEVICE_ATTR(touch_vendor, 0444, touch_vendor_show, NULL);
static DEVICE_ATTR(touch_thp_tx_num, 0444, xiaomi_touch_tx_num_show, NULL);
static DEVICE_ATTR(touch_thp_rx_num, 0444, xiaomi_touch_rx_num_show, NULL);
static DEVICE_ATTR(touch_thp_x_resolution, 0444,
		   xiaomi_touch_x_resolution_show, NULL);
static DEVICE_ATTR(touch_thp_y_resolution, 0444,
		   xiaomi_touch_y_resolution_show, NULL);
static DEVICE_ATTR(suspend_state, 0644, xiaomi_touch_suspend_state_show, NULL);
static DEVICE_ATTR(update_rawdata, 0664, update_rawdata_show, NULL);
/* UDFPS press state */
static DEVICE_ATTR(fod_press_status, 0664, fod_press_status_show, NULL);
/* High touch sampling rate toggle */
static DEVICE_ATTR(bump_sample_rate, 0664, bump_sample_rate_show,
		   bump_sample_rate_store);
/* newer Xiaomi touch cores: tap gestures and coordinate scale */
static DEVICE_ATTR(gesture_single_tap_state, 0664,
		   gesture_single_tap_state_show,
		   gesture_single_tap_state_store);
static DEVICE_ATTR(gesture_double_tap_state, 0664,
		   gesture_double_tap_state_show,
		   gesture_double_tap_state_store);
static DEVICE_ATTR(resolution_factor, 0444, resolution_factor_show, NULL);
/* Gesture and FOD sensor enable states */
static DEVICE_ATTR(gesture_single_tap_enabled, 0664,
		   gesture_single_tap_enabled_show,
		   gesture_single_tap_enabled_store);
static DEVICE_ATTR(gesture_double_tap_enabled, 0664,
		   gesture_double_tap_enabled_show,
		   gesture_double_tap_enabled_store);
static DEVICE_ATTR(fod_longpress_gesture_enabled, 0664,
		   fod_longpress_gesture_enabled_show,
		   fod_longpress_gesture_enabled_store);

static struct attribute *touch_attrs[] = {
	&dev_attr_enable_touch_raw.attr,
	&dev_attr_enable_touch_delta.attr,
	&dev_attr_touch_thp_cmd.attr,
	&dev_attr_clicktouch_raw.attr,
	&dev_attr_touch_thp_tx_num.attr,
	&dev_attr_touch_thp_rx_num.attr,
	&dev_attr_touch_thp_x_resolution.attr,
	&dev_attr_touch_thp_y_resolution.attr,
	&dev_attr_touch_thp_downthd.attr,
	&dev_attr_touch_thp_upthd.attr,
	&dev_attr_touch_thp_movethd.attr,
	&dev_attr_touch_thp_islandthd.attr,
	&dev_attr_touch_thp_smooth.attr,
	&dev_attr_touch_thp_dump.attr,
	&dev_attr_touch_thp_noisefilter.attr,
	&dev_attr_palm_sensor.attr,
	&dev_attr_prox_sensor.attr,
	&dev_attr_panel_vendor.attr,
	&dev_attr_panel_color.attr,
	&dev_attr_panel_display.attr,
	&dev_attr_touch_vendor.attr,
	&dev_attr_update_rawdata.attr,
	&dev_attr_suspend_state.attr,
	&dev_attr_fod_press_status.attr,
	&dev_attr_bump_sample_rate.attr,
	&dev_attr_gesture_single_tap_state.attr,
	&dev_attr_gesture_double_tap_state.attr,
	&dev_attr_gesture_single_tap_enabled.attr,
	&dev_attr_gesture_double_tap_enabled.attr,
	&dev_attr_fod_longpress_gesture_enabled.attr,
	&dev_attr_resolution_factor.attr,
	NULL,
};

static const struct attribute_group touch_attr_group = {
	.attrs = touch_attrs,
};

static const struct attribute_group *touch_attr_groups[] = {
	&touch_attr_group,
	NULL,
};

/* /proc/last_touch_events */

static void *event_start(struct seq_file *m, loff_t *p)
{
	struct last_touch_event *event;
	int pos;

	if (!touch_pdata || !touch_pdata->last_touch_events)
		return NULL;

	event = touch_pdata->last_touch_events;
	if (*p >= LAST_TOUCH_EVENTS_MAX)
		return NULL;

	pos = (event->head + *p) & (LAST_TOUCH_EVENTS_MAX - 1);

	return event->touch_event_buf + pos;
}

static void *event_next(struct seq_file *m, void *v, loff_t *p)
{
	struct last_touch_event *event;
	int pos;

	if (!touch_pdata || !touch_pdata->last_touch_events)
		return NULL;

	event = touch_pdata->last_touch_events;
	if (++*p >= LAST_TOUCH_EVENTS_MAX)
		return NULL;

	pos = (event->head + *p) & (LAST_TOUCH_EVENTS_MAX - 1);

	return event->touch_event_buf + pos;
}

static int event_show(struct seq_file *m, void *v)
{
	struct touch_event *event_info = v;
	struct rtc_time tm;

	if (event_info->state == EVENT_INIT)
		return 0;

	rtc_time64_to_tm(event_info->touch_time.tv_sec, &tm);
	seq_printf(m, "%d-%02d-%02d %02d:%02d:%02d.%09ld UTC Finger (%2u) %s\n",
		   tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
		   tm.tm_min, tm.tm_sec, event_info->touch_time.tv_nsec,
		   event_info->slot,
		   event_info->state == EVENT_DOWN ? "P" : "R");

	return 0;
}

static void event_stop(struct seq_file *m, void *v)
{
}

static const struct seq_operations last_touch_events_seq_ops = {
	.start = event_start,
	.next = event_next,
	.stop = event_stop,
	.show = event_show,
};

static int last_touch_events_open(struct inode *inode, struct file *file)
{
	return seq_open(file, &last_touch_events_seq_ops);
}

static const struct proc_ops last_touch_events_ops = {
	.proc_open = last_touch_events_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = seq_release,
};

static void xiaomi_touch_free_data(struct xiaomi_touch_pdata *pdata)
{
	kfree(pdata->touch_data[0]);
	pdata->touch_data[0] = NULL;
	kfree(pdata->touch_data[1]);
	pdata->touch_data[1] = NULL;
	kfree(pdata->last_touch_events);
	pdata->last_touch_events = NULL;
	if (pdata->raw_data) {
		free_pages_exact(pdata->raw_data, RAW_SIZE);
		pdata->raw_data = NULL;
	}
}

static int xiaomi_touch_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct xiaomi_touch_pdata *pdata;
	int ret;

	pr_info("%s: enter\n", __func__);

	pdata = devm_kzalloc(dev, sizeof(*pdata), GFP_KERNEL);
	if (!pdata)
		return -ENOMEM;

	/* "touch,name" is informative only; stock refused to probe without it */
	if (of_property_read_string(dev->of_node, "touch,name", &pdata->name))
		pdata->name = "xiaomi-touch";
	pr_info("%s: touch,name:%s\n", __func__, pdata->name);

	/* page aligned and physically contiguous, for mmap */
	pdata->raw_data = alloc_pages_exact(RAW_SIZE, GFP_KERNEL | __GFP_ZERO);
	if (!pdata->raw_data) {
		pr_err("%s: alloc mem for raw data\n", __func__);
		return -ENOMEM;
	}
	pdata->raw_head = 0;
	pdata->raw_tail = 0;
	pdata->phy_base = virt_to_phys(pdata->raw_data);
	spin_lock_init(&pdata->raw_lock);
	spin_lock_init(&pdata->events_lock);

	pdata->touch_data[0] = kzalloc(sizeof(struct xiaomi_touch_interface),
				       GFP_KERNEL);
	pdata->touch_data[1] = kzalloc(sizeof(struct xiaomi_touch_interface),
				       GFP_KERNEL);
	pdata->last_touch_events = kzalloc(sizeof(struct last_touch_event),
					   GFP_KERNEL);
	if (!pdata->touch_data[0] || !pdata->touch_data[1] ||
	    !pdata->last_touch_events) {
		pr_err("%s: alloc mem for touch_data\n", __func__);
		ret = -ENOMEM;
		goto free_data;
	}
	pdata->device = &xiaomi_touch_dev;

	if (!xiaomi_touch_dev.class) {
		xiaomi_touch_dev.class = class_create("touch");
		if (IS_ERR(xiaomi_touch_dev.class)) {
			ret = PTR_ERR(xiaomi_touch_dev.class);
			xiaomi_touch_dev.class = NULL;
			pr_err("%s: create device class err\n", __func__);
			goto free_data;
		}
	}

	touch_pdata = pdata;
	platform_set_drvdata(pdev, pdata);

	/*
	 * Attach touch_attr_groups prior to KOBJ_ADD so ueventd labels
	 * attributes (e.g. fod_press_status -> vendor_sysfs_udfps) atomically.
	 * Stock creates touch_dev with devt 'T' (0:84).
	 */
	xiaomi_touch_dev.dev = device_create_with_groups(xiaomi_touch_dev.class,
							 NULL, 'T', pdata,
							 touch_attr_groups,
							 "touch_dev");
	if (IS_ERR(xiaomi_touch_dev.dev)) {
		ret = PTR_ERR(xiaomi_touch_dev.dev);
		xiaomi_touch_dev.dev = NULL;
		touch_pdata = NULL;
		pr_err("%s: create device dev err\n", __func__);
		goto destroy_class;
	}

	/* last, so an open() always finds the device fully set up */
	ret = misc_register(&xiaomi_touch_dev.misc_dev);
	if (ret) {
		pr_err("%s: create misc device err:%d\n", __func__, ret);
		goto destroy_device;
	}

	pdata->last_touch_events_proc = proc_create("last_touch_events", 0644,
						    NULL,
						    &last_touch_events_ops);
	if (!pdata->last_touch_events_proc)
		pr_err("%s: can't create /proc/last_touch_events\n", __func__);

	pr_info("%s: over\n", __func__);

	return 0;

destroy_device:
	touch_pdata = NULL;
	device_destroy(xiaomi_touch_dev.class, 'T');
	xiaomi_touch_dev.dev = NULL;
destroy_class:
	class_destroy(xiaomi_touch_dev.class);
	xiaomi_touch_dev.class = NULL;
free_data:
	xiaomi_touch_free_data(pdata);
	pr_err("%s: fail!\n", __func__);

	return ret;
}

static void xiaomi_touch_remove(struct platform_device *pdev)
{
	struct xiaomi_touch_pdata *pdata = platform_get_drvdata(pdev);

	if (pdata->last_touch_events_proc) {
		proc_remove(pdata->last_touch_events_proc);
		pdata->last_touch_events_proc = NULL;
	}

	misc_deregister(&xiaomi_touch_dev.misc_dev);

	mutex_lock(&xiaomi_touch_dev.mutex);
	touch_pdata = NULL;
	mutex_unlock(&xiaomi_touch_dev.mutex);

	device_destroy(xiaomi_touch_dev.class, 'T');
	xiaomi_touch_dev.dev = NULL;
	class_destroy(xiaomi_touch_dev.class);
	xiaomi_touch_dev.class = NULL;

	xiaomi_touch_free_data(pdata);
}

static const struct of_device_id xiaomi_touch_of_match[] = {
	{ .compatible = "xiaomi-touch", },
	{ },
};
MODULE_DEVICE_TABLE(of, xiaomi_touch_of_match);

static struct platform_driver xiaomi_touch_device_driver = {
	.probe = xiaomi_touch_probe,
	.remove = xiaomi_touch_remove,
	.driver = {
		.name = "xiaomi-touch",
		.of_match_table = xiaomi_touch_of_match,
		/* the touch drivers keep pointers into it: no manual unbind */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(xiaomi_touch_device_driver);

MODULE_DESCRIPTION("Xiaomi touch feature interface");
MODULE_LICENSE("GPL");
