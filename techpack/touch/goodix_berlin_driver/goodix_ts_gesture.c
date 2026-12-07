/*
 * Goodix Gesture Module
 *
 * Copyright (C) 2019 - 2020 Goodix, Inc.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be a reference
 * to you, when you are integrating the GOODiX's CTP IC into your system,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 */
#include <linux/spinlock.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/input.h>
#include <linux/platform_device.h>
#include <linux/version.h>
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/input/mt.h>
#include "goodix_ts_core.h"

#define GOODIX_GESTURE_DOUBLE_TAP		0xCC
#define GOODIX_GESTURE_SINGLE_TAP		0x4C
#define GOODIX_GESTURE_FOD_DOWN			0x46
#define GOODIX_GESTURE_FOD_UP			0x55

/* gesture/type: one bit per gesture code */
#define GSX_GESTURE_TYPE_LEN			32
#define GSX_QUERYBIT(map, bit)	(!!((map)[(bit) / 8] & (1 << ((bit) % 8))))

/*
 * struct gesture_module - gesture module data
 * @registered: module register state
 * @sysfs_node_created: sysfs node state
 * @gesture_type: valid gesture type, each bit represent one gesture type
 * @gesture_data: store latest gesture code get from irq event
 * @gesture_ts_cmd: gesture command data
 */
struct gesture_module {
	atomic_t registered;
	struct goodix_ts_core *ts_core;
	struct goodix_ext_module module;
	/* Slot reported for the current screen-off FOD press. */
	unsigned int fod_slot;
	/*
	 * Stock gesture/type and gesture/data nodes: the tap codes that may
	 * report a key (all of them after each registration) and the last
	 * such code.
	 */
	rwlock_t rwlock;
	u8 gesture_codes[GSX_GESTURE_TYPE_LEN];
	u8 gesture_data;
};

static struct gesture_module *gsx_gesture; /*allocated in gesture init module*/
static bool module_initialized;

int goodix_gesture_enable(int enable)
{
	int ret = 0;

	if (!module_initialized)
		return 0;

	if (enable) {
		if (atomic_read(&gsx_gesture->registered))
			ts_info("gesture module has been already registered");
		else {
			ret = goodix_register_ext_module_no_wait(&gsx_gesture->module);
			/* a failed registration must be retried by the next call */
			if (!ret)
				atomic_set(&gsx_gesture->registered, 1);
		}
	} else {
		if (!atomic_read(&gsx_gesture->registered))
			ts_info("gesture module has been already unregistered");
		else {
			ret = goodix_unregister_ext_module(&gsx_gesture->module);
			if (!ret)
				atomic_set(&gsx_gesture->registered, 0);
		}
	}

	return ret;
}

static ssize_t gsx_double_type_show(struct goodix_ext_module *module,
		char *buf)
{
	struct gesture_module *gsx = module->priv_data;
	unsigned char type;

	if (!gsx)
		return -EIO;

	/* ts_core is only set once the module has been registered */
	if (atomic_read(&gsx->registered) == 0 || !gsx->ts_core) {
		ts_err("gesture module is not registered");
		return 0;
	}
	type = gsx->ts_core->gesture_type;

	return sprintf(buf, "%s\n",
			(type & GESTURE_DOUBLE_TAP) ? "enable" : "disable");
}

static ssize_t gsx_double_type_store(struct goodix_ext_module *module,
		const char *buf, size_t count)
{
	struct gesture_module *gsx = module->priv_data;

	if (!gsx)
		return -EIO;

	/* a 0 return would make the writer retry forever */
	if (atomic_read(&gsx->registered) == 0 || !gsx->ts_core) {
		ts_err("gesture module is not registered");
		return -ENODEV;
	}

	if (buf[0] == '1') {
		ts_info("enable double tap");
		gsx->ts_core->gesture_type |= GESTURE_DOUBLE_TAP;
	} else if (buf[0] == '0') {
		ts_info("disable double tap");
		gsx->ts_core->gesture_type &= ~GESTURE_DOUBLE_TAP;
	} else
		ts_err("invalid cmd[%d]", buf[0]);

	return count;
}

static ssize_t gsx_single_type_show(struct goodix_ext_module *module,
		char *buf)
{
	struct gesture_module *gsx = module->priv_data;
	unsigned char type;

	if (!gsx)
		return -EIO;

	/* ts_core is only set once the module has been registered */
	if (atomic_read(&gsx->registered) == 0 || !gsx->ts_core) {
		ts_err("gesture module is not registered");
		return 0;
	}
	type = gsx->ts_core->gesture_type;

	return sprintf(buf, "%s\n",
			(type & GESTURE_SINGLE_TAP) ? "enable" : "disable");
}

static ssize_t gsx_single_type_store(struct goodix_ext_module *module,
		const char *buf, size_t count)
{
	struct gesture_module *gsx = module->priv_data;

	if (!gsx)
		return -EIO;

	/* a 0 return would make the writer retry forever */
	if (atomic_read(&gsx->registered) == 0 || !gsx->ts_core) {
		ts_err("gesture module is not registered");
		return -ENODEV;
	}

	if (buf[0] == '1') {
		ts_info("enable single tap");
		gsx->ts_core->gesture_type |= GESTURE_SINGLE_TAP;
	} else if (buf[0] == '0') {
		ts_info("disable single tap");
		gsx->ts_core->gesture_type &= ~GESTURE_SINGLE_TAP;
	} else
		ts_err("invalid cmd[%d]", buf[0]);

	return count;
}

static ssize_t gsx_fod_type_show(struct goodix_ext_module *module,
		char *buf)
{
	struct gesture_module *gsx = module->priv_data;
	unsigned char type;

	if (!gsx)
		return -EIO;

	/* ts_core is only set once the module has been registered */
	if (atomic_read(&gsx->registered) == 0 || !gsx->ts_core) {
		ts_err("gesture module is not registered");
		return 0;
	}
	type = gsx->ts_core->gesture_type;

	return sprintf(buf, "%s\n",
			(type & GESTURE_FOD_PRESS) ? "enable" : "disable");
}

static ssize_t gsx_fod_type_store(struct goodix_ext_module *module,
		const char *buf, size_t count)
{
	struct gesture_module *gsx = module->priv_data;

	if (!gsx)
		return -EIO;

	/* a 0 return would make the writer retry forever */
	if (atomic_read(&gsx->registered) == 0 || !gsx->ts_core) {
		ts_err("gesture module is not registered");
		return -ENODEV;
	}

	if (buf[0] == '1') {
		ts_info("enable fod");
		gsx->ts_core->gesture_type |= GESTURE_FOD_PRESS;
	} else if (buf[0] == '0') {
		ts_info("disable fod");
		gsx->ts_core->gesture_type &= ~GESTURE_FOD_PRESS;
	} else
		ts_err("invalid cmd[%d]", buf[0]);

	return count;
}

static ssize_t gsx_gesture_enable_show(struct goodix_ext_module *module,
		char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", atomic_read(&gsx_gesture->registered));
}

static ssize_t gsx_gesture_enable_store(struct goodix_ext_module *module,
		const char *buf, size_t count)
{
	bool val;
	int ret;

	ret = kstrtobool(buf, &val);
	if (ret < 0)
		return ret;

	ret = goodix_gesture_enable(val);

	return ret ? ret : count;
}

/* stock gesture/type: the enabled gesture codes, "cc,4c,..." */
static ssize_t gsx_gesture_type_show(struct goodix_ext_module *module,
		char *buf)
{
	struct gesture_module *gsx = module->priv_data;
	int count = 0;
	int i;

	read_lock(&gsx->rwlock);
	for (i = 0; i < GSX_GESTURE_TYPE_LEN * 8; i++)
		if (GSX_QUERYBIT(gsx->gesture_codes, i))
			count += scnprintf(buf + count, PAGE_SIZE - count,
					   "%02x,", i);
	read_unlock(&gsx->rwlock);
	if (count > 0)
		count += scnprintf(buf + count, PAGE_SIZE - count, "\n");

	return count;
}

/* stock gesture/type: each byte written is a gesture code to enable */
static ssize_t gsx_gesture_type_store(struct goodix_ext_module *module,
		const char *buf, size_t count)
{
	struct gesture_module *gsx = module->priv_data;
	size_t i;
	u8 code;

	if (!buf || count == 0 || count > GSX_GESTURE_TYPE_LEN * 8)
		return -EINVAL;

	write_lock(&gsx->rwlock);
	memset(gsx->gesture_codes, 0, GSX_GESTURE_TYPE_LEN);
	for (i = 0; i < count; i++) {
		code = buf[i];
		gsx->gesture_codes[code / 8] |= 1 << (code % 8);
	}
	write_unlock(&gsx->rwlock);

	return count;
}

/* stock gesture/data: the last tap gesture code */
static ssize_t gsx_gesture_data_show(struct goodix_ext_module *module,
		char *buf)
{
	struct gesture_module *gsx = module->priv_data;
	ssize_t count;

	read_lock(&gsx->rwlock);
	count = scnprintf(buf, PAGE_SIZE, "gesture type code:0x%x\n",
			  gsx->gesture_data);
	read_unlock(&gsx->rwlock);

	return count;
}

const struct goodix_ext_attribute gesture_attrs[] = {
	__EXTMOD_ATTR(type, 0664,
			gsx_gesture_type_show, gsx_gesture_type_store),
	__EXTMOD_ATTR(enable, 0664,
			gsx_gesture_enable_show, gsx_gesture_enable_store),
	__EXTMOD_ATTR(data, 0444, gsx_gesture_data_show, NULL),
	__EXTMOD_ATTR(double_en, 0664,
			gsx_double_type_show, gsx_double_type_store),
	__EXTMOD_ATTR(single_en, 0664,
			gsx_single_type_show, gsx_single_type_store),
	__EXTMOD_ATTR(fod_en, 0664,
			gsx_fod_type_show, gsx_fod_type_store),
};

static int gsx_gesture_init(struct goodix_ts_core *cd,
		struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;

	if (!cd || !cd->hw_ops->gesture) {
		ts_err("gesture unsupported");
		return -EINVAL;
	}

	gsx->ts_core = cd;
	gsx->ts_core->gesture_type = GESTURE_SINGLE_TAP | GESTURE_DOUBLE_TAP |
				     GESTURE_FOD_PRESS;
	write_lock(&gsx->rwlock);
	memset(gsx->gesture_codes, 0xff, GSX_GESTURE_TYPE_LEN);
	write_unlock(&gsx->rwlock);
	atomic_set(&gsx->registered, 1);

	return 0;
}

static int gsx_gesture_exit(struct goodix_ts_core *cd,
		struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;

	if (!cd || !cd->hw_ops->gesture) {
		ts_err("gesture unsupported");
		return -EINVAL;
	}

	cd->gesture_type = 0;
	write_lock(&gsx->rwlock);
	memset(gsx->gesture_codes, 0, GSX_GESTURE_TYPE_LEN);
	write_unlock(&gsx->rwlock);
	atomic_set(&gsx->registered, 0);

	return 0;
}

/* a tap gesture code enabled in gesture/type; remembered for gesture/data */
static bool gsx_gesture_code_valid(struct gesture_module *gsx, u8 code)
{
	bool valid;

	write_lock(&gsx->rwlock);
	valid = GSX_QUERYBIT(gsx->gesture_codes, code);
	if (valid)
		gsx->gesture_data = code;
	write_unlock(&gsx->rwlock);

	if (!valid)
		ts_info("gesture 0x%x disabled in gesture/type", code);
	return valid;
}

/**
 * gsx_gesture_ist - Gesture Irq handle
 * This functions is excuted when interrupt happended and
 * ic in doze mode.
 *
 * @cd: pointer to touch core data
 * @module: pointer to goodix_ext_module struct
 * return: 0 goon execute, EVT_CANCEL_IRQEVT  stop execute
 */
static int gsx_gesture_ist(struct goodix_ts_core *cd,
	struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	struct goodix_ts_event gs_event = {0};
	struct input_dev *input_dev = cd->input_dev;
	unsigned int fodx, fody, overlay_area, fod_id;
	int key_value = 0;
	int ret;

	if (atomic_read(&cd->suspended) == 0 || cd->gesture_type == 0)
		return EVT_CONTINUE;

	ret = hw_ops->event_handler(cd, &gs_event);
	if (ret) {
		ts_err("failed get gesture data");
		goto re_send_ges_cmd;
	}

	if (!(gs_event.event_type & EVENT_GESTURE)) {
		ts_err("invalid event type: 0x%x", gs_event.event_type);
		goto re_send_ges_cmd;
	}

	/*
	 * gesture_data[] is the event from byte 8: x, y (le16), overlap
	 * area, ..., [9] the finger id.
	 */
	fod_id = gs_event.gesture_data[9];

	switch (gs_event.gesture_type) {
	case GOODIX_GESTURE_FOD_DOWN:
		if (cd->fod_finger)
			break;
		if (fod_id >= GOODIX_MAX_TOUCH) {
			ts_info("UDFPS: invalid gesture slot %u", fod_id);
			break;
		}
		if (cd->fod_status <= 0 || cd->fod_status == 100 ||
		    !gs_event.fp_flag || cd->nonui_status == 2 ||
		    !(cd->gesture_type & GESTURE_FOD_PRESS)) {
			ts_info("UDFPS: skip gesture down: fod=%d fp=%d nonui=%d mask=%#x",
				cd->fod_status, gs_event.fp_flag, cd->nonui_status,
				cd->gesture_type);
			break;
		}
		fodx = le16_to_cpup((__le16 *)gs_event.gesture_data);
		fody = le16_to_cpup((__le16 *)(gs_event.gesture_data + 2));
		goodix_ts_scale_coords(cd, &fodx, &fody);
		overlay_area = gs_event.gesture_data[4];
		ts_info("fod down, x:%u y:%u overlap:%u id:%u",
			fodx, fody, overlay_area, fod_id);
		mutex_lock(&input_dev->mutex);
		input_report_key(input_dev, BTN_INFO, 1);
		input_sync(input_dev);
		input_mt_slot(input_dev, fod_id);
		input_mt_report_slot_state(input_dev, MT_TOOL_FINGER, 1);
		input_report_key(input_dev, BTN_TOUCH, 1);
		input_report_key(input_dev, BTN_TOOL_FINGER, 1);
		input_report_abs(input_dev, ABS_MT_POSITION_X, fodx);
		input_report_abs(input_dev, ABS_MT_POSITION_Y, fody);
		input_report_abs(input_dev, ABS_MT_WIDTH_MAJOR, overlay_area);
		input_sync(input_dev);
		mutex_unlock(&input_dev->mutex);
		cd->fod_finger = true;
		gsx->fod_slot = fod_id;
		xiaomi_touch_fod_press(1);
		break;
	case GOODIX_GESTURE_FOD_UP:
		/* Release the reported slot even if UP lacks the FOD flag. */
		if (!cd->fod_finger || gsx->fod_slot >= GOODIX_MAX_TOUCH)
			break;
		fod_id = gsx->fod_slot;
		gsx->fod_slot = GOODIX_MAX_TOUCH;
		ts_info("fod up, id:%u", fod_id);
		cd->fod_finger = false;
		mutex_lock(&input_dev->mutex);
		input_report_key(input_dev, BTN_INFO, 0);
		input_report_abs(input_dev, ABS_MT_WIDTH_MAJOR, 0);
		input_sync(input_dev);
		input_mt_slot(input_dev, fod_id);
		input_mt_report_slot_state(input_dev, MT_TOOL_FINGER, 0);
		input_report_key(input_dev, BTN_TOUCH, 0);
		input_report_key(input_dev, BTN_TOOL_FINGER, 0);
		input_sync(input_dev);
		mutex_unlock(&input_dev->mutex);
		xiaomi_touch_fod_press(0);
		break;
	case GOODIX_GESTURE_DOUBLE_TAP:
		if (!gsx_gesture_code_valid(gsx, gs_event.gesture_type))
			break;
		if (cd->double_wakeup && (cd->gesture_type & GESTURE_DOUBLE_TAP)) {
			ts_info("GTP gesture report double tap");
			key_value = KEY_WAKEUP;
			notify_gesture_double_tap();
		}
		break;
	case GOODIX_GESTURE_SINGLE_TAP:
		if (!gsx_gesture_code_valid(gsx, gs_event.gesture_type))
			break;
		/* the FOD icon or AOD shows on single tap, not in pocket mode */
		if ((cd->fod_icon_status || cd->aod_status) &&
		    cd->nonui_status == 0 &&
		    (cd->gesture_type & GESTURE_SINGLE_TAP)) {
			ts_info("GTP gesture report single tap");
			key_value = KEY_GOTO;
			notify_gesture_single_tap();
		}
		break;
	default:
		ts_info("unsupported gesture:%x", gs_event.gesture_type);
		break;
	}

	if (key_value) {
		mutex_lock(&input_dev->mutex);
		input_report_key(input_dev, key_value, 1);
		input_sync(input_dev);
		input_report_key(input_dev, key_value, 0);
		input_sync(input_dev);
		mutex_unlock(&input_dev->mutex);
	}

re_send_ges_cmd:
	if (hw_ops->gesture(cd, 0))
		ts_info("warning: failed re_send gesture cmd");
	return EVT_CANCEL_IRQEVT;
}

/**
 * gsx_gesture_before_suspend - execute gesture suspend routine
 * This functions is excuted to set ic into doze mode
 *
 * @cd: pointer to touch core data
 * @module: pointer to goodix_ext_module struct
 * return: 0 goon execute, EVT_IRQCANCLED  stop execute
 */
static int gsx_gesture_before_suspend(struct goodix_ts_core *cd,
	struct goodix_ext_module *module)
{
	struct gesture_module *gsx = module->priv_data;
	int ret;
	const struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;

	if (cd->gesture_type == 0)
		return EVT_CONTINUE;

	ret = hw_ops->gesture(cd, cd->gesture_enabled);
	if (ret) {
		ts_err("failed enter gesture mode");
		return EVT_CONTINUE;
	}

	gsx->fod_slot = GOODIX_MAX_TOUCH;
	ts_info("enter gesture mode, type[0x%02X]", cd->gesture_type);

	cd->work_status = TP_GESTURE;
	hw_ops->irq_enable(cd, true);
	goodix_ts_irq_wake(cd, true);

	return EVT_CANCEL_SUSPEND;
}

static int gsx_gesture_before_resume(struct goodix_ts_core *cd,
	struct goodix_ext_module *module)
{
	const struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;

	if (cd->gesture_type == 0)
		return EVT_CONTINUE;

	hw_ops->irq_enable(cd, false);
	goodix_ts_irq_wake(cd, false);
	hw_ops->reset(cd, GOODIX_NORMAL_RESET_DELAY_MS);
	cd->work_status = TP_NORMAL;

	return EVT_CANCEL_RESUME;
}

static struct goodix_ext_module_funcs gsx_gesture_funcs = {
	.irq_event = gsx_gesture_ist,
	.init = gsx_gesture_init,
	.exit = gsx_gesture_exit,
	.before_suspend = gsx_gesture_before_suspend,
	.before_resume = gsx_gesture_before_resume,
};

int gesture_module_init(void)
{
	int ret;
	int i;
	struct kobject *def_kobj = goodix_get_default_kobj();
	struct kobj_type *def_kobj_type = goodix_get_default_ktype();

	gsx_gesture = kzalloc(sizeof(struct gesture_module), GFP_KERNEL);
	if (!gsx_gesture)
		return -ENOMEM;

	gsx_gesture->module.funcs = &gsx_gesture_funcs;
	gsx_gesture->module.priority = EXTMOD_PRIO_GESTURE;
	gsx_gesture->module.name = "Goodix_gsx_gesture";
	gsx_gesture->module.priv_data = gsx_gesture;

	atomic_set(&gsx_gesture->registered, 0);
	rwlock_init(&gsx_gesture->rwlock);

	/* gesture sysfs init */
	ret = kobject_init_and_add(&gsx_gesture->module.kobj,
			def_kobj_type, def_kobj, "gesture");
	if (ret) {
		ts_err("failed create gesture sysfs node!");
		goto err_out;
	}

	for (i = 0; i < ARRAY_SIZE(gesture_attrs) && !ret; i++)
		ret = sysfs_create_file(&gsx_gesture->module.kobj,
				&gesture_attrs[i].attr);
	if (ret) {
		ts_err("failed create gst sysfs files");
		while (--i >= 0)
			sysfs_remove_file(&gsx_gesture->module.kobj,
					&gesture_attrs[i].attr);

		kobject_put(&gsx_gesture->module.kobj);
		goto err_out;
	}

	module_initialized = true;
	/* registered by the core's gesture work once a gesture is wanted */
	ts_info("gesture module init success");

	return 0;

err_out:
	ts_err("gesture module init failed!");
	kfree(gsx_gesture);
	return ret;
}

void gesture_module_exit(void)
{
	int i;

	ts_info("gesture module exit");
	if (!module_initialized)
		return;

	goodix_gesture_enable(0);

	/* deinit sysfs */
	for (i = 0; i < ARRAY_SIZE(gesture_attrs); i++)
		sysfs_remove_file(&gsx_gesture->module.kobj,
					&gesture_attrs[i].attr);

	kobject_put(&gsx_gesture->module.kobj);
	kfree(gsx_gesture);
	module_initialized = false;
}
