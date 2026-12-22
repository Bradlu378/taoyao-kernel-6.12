 /*
  * Goodix Touchscreen Driver
  * Copyright (C) 2020 - 2021 Goodix, Inc.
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
  *
  */
#include <linux/version.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/irq.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/cpu.h>
#include <linux/input/mt.h>
#include <linux/power_supply.h>
#include <uapi/linux/sched/types.h>

#include "goodix_ts_core.h"

#define GOODIX_DEFAULT_CFG_NAME		"goodix_cfg_group.cfg"
#define GOOIDX_INPUT_PHYS			"goodix_ts/input0"


struct goodix_module goodix_modules;
int core_module_prob_sate = CORE_MODULE_UNPROBED;

struct goodix_ts_core *goodix_core_data;
extern struct device *global_spi_parent_device;

static int goodix_send_ic_config(struct goodix_ts_core *cd, int type);
static void goodix_set_gesture_work(struct work_struct *work);

/**
 * __do_register_ext_module - register external module
 * to register into touch core modules structure
 * return 0 on success, otherwise return < 0
 */
static int __do_register_ext_module(struct goodix_ext_module *module)
{
	struct goodix_ext_module *ext_module, *next;
	struct list_head *insert_point = &goodix_modules.head;

	/* prority level *must* be set */
	if (module->priority == EXTMOD_PRIO_RESERVED) {
		ts_err("Priority of module [%s] needs to be set",
		       module->name);
		return -EINVAL;
	}
	mutex_lock(&goodix_modules.mutex);
	/* find insert point for the specified priority */
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (ext_module == module) {
				ts_info("Module [%s] already exists",
					module->name);
				mutex_unlock(&goodix_modules.mutex);
				return 0;
			}
		}

		/* smaller priority value with higher priority level */
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (ext_module->priority >= module->priority) {
				insert_point = &ext_module->list;
				break;
			}
		}
	}

	if (module->funcs && module->funcs->init) {
		if (module->funcs->init(goodix_modules.core_data,
					module) < 0) {
			ts_err("Module [%s] init error",
			       module->name ? module->name : " ");
			mutex_unlock(&goodix_modules.mutex);
			return -EFAULT;
		}
	}

	list_add(&module->list, insert_point->prev);
	mutex_unlock(&goodix_modules.mutex);

	return 0;
}

static void goodix_register_ext_module_work(struct work_struct *work)
{
	struct goodix_ext_module *module =
			container_of(work, struct goodix_ext_module, work);

	ts_info("module register work IN");

	/* driver probe failed */
	if (core_module_prob_sate != CORE_MODULE_PROB_SUCCESS) {
		ts_err("Can't register ext_module core error");
		return;
	}

	if (__do_register_ext_module(module))
		ts_err("failed register module: %s", module->name);
	else
		ts_info("success register module: %s", module->name);
}

static void goodix_core_module_init(void)
{
	if (goodix_modules.initilized)
		return;
	goodix_modules.initilized = true;
	INIT_LIST_HEAD(&goodix_modules.head);
	mutex_init(&goodix_modules.mutex);
}

/**
 * goodix_register_ext_module - interface for register external module
 * to the core. This will create a workqueue to finish the real register
 * work and return immediately. The user need to check the final result
 * to make sure registe is success or fail.
 *
 * @module: pointer to external module to be register
 * return: 0 ok, <0 failed
 */
int goodix_register_ext_module(struct goodix_ext_module *module)
{
	if (!module)
		return -EINVAL;

	ts_info("IN");

	goodix_core_module_init();
	INIT_WORK(&module->work, goodix_register_ext_module_work);
	schedule_work(&module->work);

	ts_info("OUT");
	return 0;
}

/**
 * goodix_register_ext_module_no_wait
 * return: 0 ok, <0 failed
 */
int goodix_register_ext_module_no_wait(struct goodix_ext_module *module)
{
	if (!module)
		return -EINVAL;

	ts_info("IN");
	goodix_core_module_init();
	/* driver probe failed */
	if (core_module_prob_sate != CORE_MODULE_PROB_SUCCESS) {
		ts_err("Can't register ext_module core error");
		return -EINVAL;
	}
	return __do_register_ext_module(module);
}

/**
 * goodix_unregister_ext_module - interface for external module
 * to unregister external modules
 *
 * @module: pointer to external module
 * return: 0 ok, <0 failed
 */
int goodix_unregister_ext_module(struct goodix_ext_module *module)
{
	struct goodix_ext_module *ext_module, *next;
	bool found = false;

	if (!module)
		return -EINVAL;

	if (!goodix_modules.initilized)
		return -EINVAL;

	if (!goodix_modules.core_data)
		return -ENODEV;

	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next,
					 &goodix_modules.head, list) {
			if (ext_module == module) {
				found = true;
				break;
			}
		}
	} else {
		mutex_unlock(&goodix_modules.mutex);
		return 0;
	}

	if (!found) {
		ts_debug("Module [%s] never registed",
				module->name);
		mutex_unlock(&goodix_modules.mutex);
		return 0;
	}

	list_del(&module->list);
	mutex_unlock(&goodix_modules.mutex);

	if (module->funcs && module->funcs->exit)
		module->funcs->exit(goodix_modules.core_data, module);

	ts_info("Moudle [%s] unregistered",
		module->name ? module->name : " ");
	return 0;
}

static void goodix_ext_sysfs_release(struct kobject *kobj)
{
	ts_info("Kobject released!");
}

#define to_ext_module(kobj)	container_of(kobj,\
				struct goodix_ext_module, kobj)
#define to_ext_attr(attr)	container_of(attr,\
				struct goodix_ext_attribute, attr)

static ssize_t goodix_ext_sysfs_show(struct kobject *kobj,
		struct attribute *attr, char *buf)
{
	struct goodix_ext_module *module = to_ext_module(kobj);
	struct goodix_ext_attribute *ext_attr = to_ext_attr(attr);

	if (ext_attr->show)
		return ext_attr->show(module, buf);

	return -EIO;
}

static ssize_t goodix_ext_sysfs_store(struct kobject *kobj,
		struct attribute *attr, const char *buf, size_t count)
{
	struct goodix_ext_module *module = to_ext_module(kobj);
	struct goodix_ext_attribute *ext_attr = to_ext_attr(attr);

	if (ext_attr->store)
		return ext_attr->store(module, buf, count);

	return -EIO;
}

static const struct sysfs_ops goodix_ext_ops = {
	.show = goodix_ext_sysfs_show,
	.store = goodix_ext_sysfs_store
};

static struct kobj_type goodix_ext_ktype = {
	.release = goodix_ext_sysfs_release,
	.sysfs_ops = &goodix_ext_ops,
};

struct kobj_type *goodix_get_default_ktype(void)
{
	return &goodix_ext_ktype;
}

struct kobject *goodix_get_default_kobj(void)
{
	struct kobject *kobj = NULL;

	if (goodix_modules.core_data &&
			goodix_modules.core_data->pdev)
		kobj = &goodix_modules.core_data->pdev->dev.kobj;
	return kobj;
}

/* show driver infomation */
static ssize_t driver_info_show(struct device *dev,
		struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "DriverVersion:%s\n",
			GOODIX_DRIVER_VERSION);
}

/* show chip infoamtion */
static ssize_t chip_info_show(struct device  *dev,
		struct device_attribute *attr, char *buf)
{
	struct goodix_ts_core *cd = dev_get_drvdata(dev);
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	struct goodix_fw_version chip_ver;
	struct goodix_ic_info ic_info;
	u8 temp_pid[8] = {0};
	int ret;
	int cnt = 0;

	if (!hw_ops->read_version)
		return -EINVAL;
	ret = hw_ops->read_version(cd, &chip_ver);
	if (ret)
		return ret < 0 ? ret : -EINVAL;

	if (!hw_ops->get_ic_info)
		return -EINVAL;
	ret = hw_ops->get_ic_info(cd, &ic_info);
	if (ret)
		return ret < 0 ? ret : -EINVAL;

	memcpy(temp_pid, chip_ver.rom_pid, sizeof(chip_ver.rom_pid));
	cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt,
			 "rom_pid:%s\nrom_vid:%02x%02x%02x\n",
			 temp_pid, chip_ver.rom_vid[0],
			 chip_ver.rom_vid[1], chip_ver.rom_vid[2]);
	cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt,
			 "patch_pid:%.8s\npatch_vid:%02x%02x%02x%02x\n",
			 chip_ver.patch_pid, chip_ver.patch_vid[0],
			 chip_ver.patch_vid[1], chip_ver.patch_vid[2],
			 chip_ver.patch_vid[3]);
	cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt,
			 "sensorid:%d\n", chip_ver.sensor_id);
	cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt,
			 "config_id:%x\n", ic_info.version.config_id);
	cnt += scnprintf(buf + cnt, PAGE_SIZE - cnt,
			 "config_version:%x\n", ic_info.version.config_version);

	return cnt;
}

/* reset chip */
static ssize_t goodix_ts_reset_store(struct device *dev,
				     struct device_attribute *attr,
				     const char *buf,
				     size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;

	if (!buf || count <= 0)
		return -EINVAL;
	if (buf[0] != '0')
		hw_ops->reset(core_data, GOODIX_NORMAL_RESET_DELAY_MS);
	return count;
}

/* read config */
static ssize_t read_cfg_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	int ret;
	int i;
	int offset;
	char *cfg_buf = NULL;

	cfg_buf = kzalloc(PAGE_SIZE, GFP_KERNEL);
	if (!cfg_buf)
		return -ENOMEM;

	if (hw_ops->read_config)
		ret = hw_ops->read_config(core_data, cfg_buf, PAGE_SIZE);
	else
		ret = -EINVAL;

	if (ret > 0) {
		offset = 0;
		for (i = 0; i < 200; i++) { // only print 200 bytes
			offset += snprintf(&buf[offset], PAGE_SIZE - offset,
					"%02x,", cfg_buf[i]);
			if ((i + 1) % 20 == 0)
				buf[offset++] = '\n';
		}
	}

	kfree(cfg_buf);
	if (ret <= 0)
		return ret;

	return offset;
}

static u8 ascii2hex(u8 a)
{
	s8 value = 0;

	if (a >= '0' && a <= '9')
		value = a - '0';
	else if (a >= 'A' && a <= 'F')
		value = a - 'A' + 0x0A;
	else if (a >= 'a' && a <= 'f')
		value = a - 'a' + 0x0A;
	else
		value = 0xff;

	return value;
}

static int goodix_ts_convert_0x_data(const u8 *buf, int buf_size,
				     u8 *out_buf, int *out_buf_len)
{
	int i, m_size = 0;
	int temp_index = 0;
	u8 high, low;

	for (i = 0; i < buf_size; i++) {
		if (buf[i] == 'x' || buf[i] == 'X')
			m_size++;
	}

	if (m_size <= 1 || m_size > GOODIX_CFG_MAX_SIZE) {
		ts_err("cfg file ERROR, valid data count:%d", m_size);
		return -EINVAL;
	}
	*out_buf_len = m_size;

	for (i = 0; i < buf_size; i++) {
		if (buf[i] != 'x' && buf[i] != 'X')
			continue;

		if (temp_index >= m_size || i + 2 >= buf_size) {
			ts_err("exchange cfg data error, overflow, temp_index:%d,m_size:%d",
					temp_index, m_size);
			return -EINVAL;
		}
		high = ascii2hex(buf[i + 1]);
		low = ascii2hex(buf[i + 2]);
		if (high == 0xff || low == 0xff) {
			ts_err("failed convert: 0x%x, 0x%x",
				buf[i + 1], buf[i + 2]);
			return -EINVAL;
		}
		out_buf[temp_index++] = (high << 4) + low;
	}
	return 0;
}

/* send config */
static ssize_t goodix_ts_send_cfg_store(struct device *dev,
						struct device_attribute *attr,
						const char *buf, size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	struct goodix_ic_config *config = NULL;
	const struct firmware *cfg_img = NULL;
	int ret;

	if (buf[0] != '1')
		return -EINVAL;

	hw_ops->irq_enable(core_data, false);

	ret = request_firmware(&cfg_img, GOODIX_DEFAULT_CFG_NAME, dev);
	if (ret < 0) {
		ts_err("cfg file [%s] not available,errno:%d",
			GOODIX_DEFAULT_CFG_NAME, ret);
		goto exit;
	} else {
		ts_info("cfg file [%s] is ready", GOODIX_DEFAULT_CFG_NAME);
	}

	config = kzalloc(sizeof(*config), GFP_KERNEL);
	if (!config)
		goto exit;

	if (goodix_ts_convert_0x_data(cfg_img->data, cfg_img->size,
			config->data, &config->len)) {
		ts_err("convert config data FAILED");
		goto exit;
	}

	if (hw_ops->send_config) {
		ret = hw_ops->send_config(core_data, config->data, config->len);
		if (ret < 0)
			ts_err("send config failed");
	}

exit:
	hw_ops->irq_enable(core_data, true);
	kfree(config);
	if (cfg_img)
		release_firmware(cfg_img);

	return count;
}

/* reg read/write */
static u32 rw_addr;
static u32 rw_len;
static u8 rw_flag;
static u8 store_buf[32];
static u8 show_buf[PAGE_SIZE];
static ssize_t goodix_ts_reg_rw_show(struct device *dev,
			struct device_attribute *attr, char *buf)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	int ret;

	if (!rw_addr || !rw_len) {
		ts_err("address(0x%x) and length(%d) can't be null",
			rw_addr, rw_len);
		return -EINVAL;
	}

	if (rw_flag != 1 || rw_len > sizeof(show_buf)) {
		ts_err("invalid rw flag %d or len %u", rw_flag, rw_len);
		return -EINVAL;
	}

	ret = hw_ops->read(core_data, rw_addr, show_buf, rw_len);
	if (ret < 0) {
		ts_err("failed read addr(%x) length(%d)", rw_addr, rw_len);
		return snprintf(buf, PAGE_SIZE,
			"failed read addr(%x), len(%d)\n",
			rw_addr, rw_len);
	}

	return snprintf(buf, PAGE_SIZE, "0x%x,%d {%*ph}\n",
		rw_addr, rw_len, rw_len, show_buf);
}

static ssize_t goodix_ts_reg_rw_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	char *pos = NULL;
	char *token = NULL;
	long result = 0;
	u8 local_buf[sizeof(store_buf)];
	u32 addr;
	u32 len;
	u8 flag;
	int ret;
	int i;

	if (!buf || count < 3) {
		ts_err("invalid parame");
		goto err_out;
	}

	if (buf[0] == 'r') {
		flag = 1;
	} else if (buf[0] == 'w') {
		flag = 2;
	} else {
		ts_err("string must start with 'r/w'");
		goto err_out;
	}

	/* get addr */
	pos = (char *)buf;
	pos += 2;
	token = strsep(&pos, ":");
	if (!token) {
		ts_err("invalid address info");
		goto err_out;
	}
	if (kstrtol(token, 16, &result) || result < 0) {
		ts_err("failed get addr info");
		goto err_out;
	}
	addr = (u32)result;
	ts_info("rw addr is 0x%x", addr);

	/* get length */
	token = strsep(&pos, ":");
	if (!token) {
		ts_err("invalid length info");
		goto err_out;
	}
	if (kstrtol(token, 0, &result) || result <= 0 ||
	    result > sizeof(store_buf) || result > sizeof(show_buf)) {
		ts_err("invalid data len %ld (max %zu)", result, sizeof(store_buf));
		goto err_out;
	}
	len = (u32)result;
	ts_info("rw length info is %u", len);

	if (flag == 1) {
		rw_flag = flag;
		rw_addr = addr;
		rw_len = len;
		return count;
	}

	for (i = 0; i < len; i++) {
		token = strsep(&pos, ":");
		if (!token) {
			ts_err("invalid data info");
			goto err_out;
		}
		if (kstrtol(token, 16, &result)) {
			ts_err("failed get data[%d] info", i);
			goto err_out;
		}
		local_buf[i] = (u8)result;
		ts_info("get data[%d]=0x%x", i, local_buf[i]);
	}
	memcpy(store_buf, local_buf, len);
	rw_flag = flag;
	rw_addr = addr;
	rw_len = len;
	ret = hw_ops->write(core_data, rw_addr, store_buf, rw_len);
	if (ret < 0) {
		ts_err("failed write addr(%x) data %*ph", rw_addr,
			rw_len, store_buf);
		goto err_out;
	}

	ts_info("%s write to addr (%x) with data %*ph",
		"success", rw_addr, rw_len, store_buf);

	return count;
err_out:
	snprintf(show_buf, PAGE_SIZE, "%s\n",
		"invalid params, format{r/w:4100:length:[41:21:31]}");
	return -EINVAL;

}

/* show irq infomation */
static ssize_t goodix_ts_irq_info_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct irq_desc *desc;
	size_t offset = 0;
	int r;

	r = snprintf(&buf[offset], PAGE_SIZE, "irq:%u\n", core_data->irq);
	if (r < 0)
		return -EINVAL;

	offset += r;
	r = snprintf(&buf[offset], PAGE_SIZE - offset, "state:%s\n",
		     atomic_read(&core_data->irq_enabled) ?
		     "enabled" : "disabled");
	if (r < 0)
		return -EINVAL;

	desc = irq_to_desc(core_data->irq);
	if (!desc)
		return -EINVAL;

	offset += r;
	r = snprintf(&buf[offset], PAGE_SIZE - offset, "disable-depth:%d\n",
		     desc->depth);
	if (r < 0)
		return -EINVAL;

	offset += r;
	r = snprintf(&buf[offset], PAGE_SIZE - offset, "trigger-count:%zu\n",
		core_data->irq_trig_cnt);
	if (r < 0)
		return -EINVAL;

	offset += r;
	r = snprintf(&buf[offset], PAGE_SIZE - offset,
		     "echo 0/1 > irq_info to disable/enable irq\n");
	if (r < 0)
		return -EINVAL;

	offset += r;
	return offset;
}

/* enable/disable irq */
static ssize_t goodix_ts_irq_info_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;

	if (!buf || count <= 0)
		return -EINVAL;

	if (buf[0] != '0')
		hw_ops->irq_enable(core_data, true);
	else
		hw_ops->irq_enable(core_data, false);
	return count;
}

/* show esd status */
static ssize_t goodix_ts_esd_info_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);
	struct goodix_ts_esd *ts_esd = &core_data->ts_esd;
	int r = 0;

	r = snprintf(buf, PAGE_SIZE, "state:%s\n",
		     atomic_read(&ts_esd->esd_on) ?
		     "enabled" : "disabled");

	return r;
}

/* enable/disable esd */
static ssize_t goodix_ts_esd_info_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);

	if (!buf || count <= 0)
		return -EINVAL;

	if (buf[0] != '0') {
		if (!core_data->esd_initialized)
			goodix_ts_esd_init(core_data);
		goodix_ts_blocking_notify(NOTIFY_ESD_ON, NULL);
	} else if (core_data->esd_initialized) {
		goodix_ts_blocking_notify(NOTIFY_ESD_OFF, NULL);
	}

	return count;
}

/* debug level show */
static ssize_t goodix_ts_debug_log_show(struct device *dev,
				       struct device_attribute *attr,
				       char *buf)
{
	int r = 0;

	r = snprintf(buf, PAGE_SIZE, "state:%s\n",
		    debug_log_flag ?
		    "enabled" : "disabled");

	return r;
}

/* debug level store */
static ssize_t goodix_ts_debug_log_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	if (!buf || count <= 0)
		return -EINVAL;

	if (buf[0] != '0')
		debug_log_flag = true;
	else
		debug_log_flag = false;
	return count;
}

/* show die package site and mcu fabs */
#define DIE_INFO_START_FLASH_ADDR 0x1F300
static ssize_t die_info_show(struct device  *dev,
		struct device_attribute *attr, char *buf)
{
	struct goodix_ts_core *cd = dev_get_drvdata(dev);
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	u8 temp_buf[21];
	u8 pkg_site;
	u8 mcu_fab;
	int ret;

	ret = hw_ops->read_flash(cd, DIE_INFO_START_FLASH_ADDR, temp_buf, sizeof(temp_buf));
	if (ret < 0) {
		ts_err("read flash failed");
		return 0;
	}

	ts_info("die info:%*ph", (int)sizeof(temp_buf), temp_buf);

	pkg_site = temp_buf[1];
	mcu_fab = temp_buf[20];
	ret = snprintf(buf, PAGE_SIZE, "package_id:0x%02X mcu_fab:0x%02X\n", pkg_site, mcu_fab);

	return ret;
}

/* double tap gesture show */
static ssize_t goodix_ts_double_tap_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "state: %s\n",
			goodix_core_data->double_wakeup ? "enabled" : "disabled");
}

/* double tap gesture store */
static ssize_t goodix_ts_double_tap_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	if (!buf || count <= 0)
		return -EINVAL;

	if (buf[0] != '0')
		goodix_core_data->double_wakeup = 1;
	else
		goodix_core_data->double_wakeup = 0;

	queue_work(goodix_core_data->gesture_wq, &goodix_core_data->gesture_work);

	return count;
}

/* aod gesture show */
static ssize_t goodix_ts_aod_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "state: %s\n",
			goodix_core_data->aod_status ? "enabled" : "disabled");
}

/* aod gesture_store */
static ssize_t goodix_ts_aod_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	if (!buf || count <= 0)
		return -EINVAL;

	if (buf[0] != '0')
		goodix_core_data->aod_status = 1;
	else
		goodix_core_data->aod_status = 0;

	queue_work(goodix_core_data->gesture_wq, &goodix_core_data->gesture_work);

	return count;
}

/* report_rate show */
static ssize_t goodix_report_rate_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "touch report rate: %s\n",
			goodix_core_data->report_rate == 240 ? "240HZ" : "480HZ");
}

/* report_rate_store */
static ssize_t goodix_report_rate_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct goodix_ts_core *core_data = dev_get_drvdata(dev);

	if (!buf || count <= 0)
		return -EINVAL;

	if (buf[0] != '0') {
		goodix_core_data->report_rate = 480;
		core_data->hw_ops->switch_report_rate(core_data, true);
	} else {
		goodix_core_data->report_rate = 240;
		core_data->hw_ops->switch_report_rate(core_data, false);
	}

	return count;
}

/* fod gesture show */
static ssize_t goodix_ts_fod_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	return snprintf(buf, PAGE_SIZE, "state:%s\n",
			goodix_core_data->fod_status ? "enabled" : "disabled");
}

/* fod gesture store */
static ssize_t goodix_ts_fod_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	if (!buf || count <= 0)
		return -EINVAL;

	if (buf[0] != '0')
		goodix_core_data->fod_status = 1;
	else
		goodix_core_data->fod_status = 0;

	queue_work(goodix_core_data->gesture_wq, &goodix_core_data->gesture_work);

	return count;
}

static DEVICE_ATTR(driver_info, 0440, driver_info_show, NULL);
static DEVICE_ATTR(chip_info, 0440, chip_info_show, NULL);
static DEVICE_ATTR(reset, 0220, NULL, goodix_ts_reset_store);
static DEVICE_ATTR(send_cfg, 0220, NULL, goodix_ts_send_cfg_store);
static DEVICE_ATTR(read_cfg, 0440, read_cfg_show, NULL);
static DEVICE_ATTR(reg_rw, 0664, goodix_ts_reg_rw_show, goodix_ts_reg_rw_store);
static DEVICE_ATTR(irq_info, 0664, goodix_ts_irq_info_show, goodix_ts_irq_info_store);
static DEVICE_ATTR(esd_info, 0664, goodix_ts_esd_info_show, goodix_ts_esd_info_store);
static DEVICE_ATTR(debug_log, 0664, goodix_ts_debug_log_show, goodix_ts_debug_log_store);
static DEVICE_ATTR(die_info, 0440, die_info_show, NULL);
static DEVICE_ATTR(double_tap_enable, 0664, goodix_ts_double_tap_show, goodix_ts_double_tap_store);
static DEVICE_ATTR(aod_enable, 0664, goodix_ts_aod_show, goodix_ts_aod_store);
static DEVICE_ATTR(switch_report_rate, 0664, goodix_report_rate_show, goodix_report_rate_store);
static DEVICE_ATTR(fod_enable, 0664, goodix_ts_fod_show, goodix_ts_fod_store);

static struct attribute *sysfs_attrs[] = {
	&dev_attr_driver_info.attr,
	&dev_attr_chip_info.attr,
	&dev_attr_reset.attr,
	&dev_attr_send_cfg.attr,
	&dev_attr_read_cfg.attr,
	&dev_attr_reg_rw.attr,
	&dev_attr_irq_info.attr,
	&dev_attr_esd_info.attr,
	&dev_attr_debug_log.attr,
	&dev_attr_die_info.attr,
	&dev_attr_double_tap_enable.attr,
	&dev_attr_aod_enable.attr,
	&dev_attr_switch_report_rate.attr,
	&dev_attr_fod_enable.attr,
	NULL,
};

static const struct attribute_group sysfs_group = {
	.attrs = sysfs_attrs,
};

static int goodix_ts_sysfs_init(struct goodix_ts_core *core_data)
{
	int ret;

	ret = sysfs_create_group(&core_data->pdev->dev.kobj, &sysfs_group);
	if (ret) {
		ts_err("failed create core sysfs group");
		return ret;
	}

	return ret;
}

static void goodix_ts_sysfs_exit(struct goodix_ts_core *core_data)
{
	sysfs_remove_group(&core_data->pdev->dev.kobj, &sysfs_group);
}

static void goodix_ts_wq_exit(struct goodix_ts_core *core_data)
{
	destroy_workqueue(core_data->gesture_wq);
	destroy_workqueue(core_data->event_wq);
}

/* prosfs create */
static int rawdata_proc_show(struct seq_file *m, void *v)
{
	struct ts_rawdata_info *info;
	struct goodix_ts_core *cd = m->private;
	int tx;
	int rx;
	int ret;
	int i;
	int index;

	if (!m || !v || !cd)
		return -EIO;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	ret = cd->hw_ops->get_capacitance_data(cd, info);
	if (ret < 0) {
		ts_err("failed to get_capacitance_data, exit!");
		goto exit;
	}

	rx = info->buff[0];
	tx = info->buff[1];
	seq_printf(m, "TX:%d  RX:%d\n", tx, rx);
	seq_puts(m, "mutual_rawdata:\n");
	index = 2;
	for (i = 0; i < tx * rx; i++) {
		seq_printf(m, "%5d,", info->buff[index + i]);
		if ((i + 1) % tx == 0)
			seq_puts(m, "\n");
	}
	seq_puts(m, "mutual_diffdata:\n");
	index += tx * rx;
	for (i = 0; i < tx * rx; i++) {
		seq_printf(m, "%3d,", info->buff[index + i]);
		if ((i + 1) % tx == 0)
			seq_puts(m, "\n");
	}

exit:
	kfree(info);
	return ret;
}

static int rawdata_proc_open(struct inode *inode, struct file *file)
{
	return single_open_size(file, rawdata_proc_show,
			pde_data(inode), PAGE_SIZE * 10);
}

static const struct proc_ops rawdata_proc_fops = {
	.proc_open = rawdata_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

static int framedata_proc_show(struct seq_file *m, void *v)
{
	struct goodix_ts_core *cd = m->private;
	struct ts_framedata *info;
	int ret;
	int i;

	if (!cd || !cd->hw_ops->get_frame_data)
		return -EIO;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return -ENOMEM;

	ret = cd->hw_ops->get_frame_data(cd, info);
	if (ret < 0 || info->used_size == 0)
		goto exit;

	for (i = 0; i < info->used_size; i++) {
		seq_printf(m, "0x%02x,", info->buff[i]);
		if ((i + 1) % 32 == 0)
			seq_puts(m, "\n");
	}
	seq_puts(m, "\n");

exit:
	kfree(info);
	return 0;
}

static int framedata_proc_open(struct inode *inode, struct file *file)
{
	return single_open_size(file, framedata_proc_show,
			pde_data(inode), PAGE_SIZE * 10);
}

static const struct proc_ops framedata_proc_fops = {
	.proc_open = framedata_proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

/* stock: /proc/tp_data_dump, /proc/goodix_ts/{tp_capacitance_data,get_frame_data} */
static void goodix_ts_procfs_init(struct goodix_ts_core *core_data)
{
	struct proc_dir_entry *proc_entry;

	core_data->tp_data_dump_proc = proc_create_data("tp_data_dump",
			0444, NULL, &rawdata_proc_fops, core_data);
	if (!core_data->tp_data_dump_proc)
		ts_err("failed to create tp_data_dump");

	if (!proc_mkdir("goodix_ts", NULL))
		return;
	proc_entry = proc_create_data("goodix_ts/tp_capacitance_data",
			0444, NULL, &rawdata_proc_fops, core_data);
	if (!proc_entry)
		ts_err("failed to create proc entry");

	if (core_data->bus->ic_type == IC_TYPE_BERLIN_D) {
		proc_entry = proc_create_data("goodix_ts/get_frame_data",
				0664, NULL, &framedata_proc_fops, core_data);
		if (!proc_entry)
			ts_err("failed to create get_frame_data");
	}
}

static void goodix_ts_procfs_exit(struct goodix_ts_core *core_data)
{
	if (core_data->tp_data_dump_proc) {
		proc_remove(core_data->tp_data_dump_proc);
		core_data->tp_data_dump_proc = NULL;
	}
	remove_proc_subtree("goodix_ts", NULL);
}

/* event notifier */
static BLOCKING_NOTIFIER_HEAD(ts_notifier_list);
/**
 * goodix_ts_register_client - register a client notifier
 * @nb: notifier block to callback on events
 *  see enum ts_notify_event in goodix_ts_core.h
 */
int goodix_ts_register_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_register(&ts_notifier_list, nb);
}

/**
 * goodix_ts_unregister_client - unregister a client notifier
 * @nb: notifier block to callback on events
 *	see enum ts_notify_event in goodix_ts_core.h
 */
int goodix_ts_unregister_notifier(struct notifier_block *nb)
{
	return blocking_notifier_chain_unregister(&ts_notifier_list, nb);
}

/**
 * fb_notifier_call_chain - notify clients of fb_events
 *	see enum ts_notify_event in goodix_ts_core.h
 */
int goodix_ts_blocking_notify(enum ts_notify_event evt, void *v)
{
	int ret;

	ret = blocking_notifier_call_chain(&ts_notifier_list,
			(unsigned long)evt, v);
	return ret;
}

#if IS_ENABLED(CONFIG_OF)
/**
 * goodix_parse_dt_resolution - parse resolution from dt
 * @node: devicetree node
 * @board_data: pointer to board data structure
 * return: 0 - no error, <0 error
 */
static int goodix_parse_dt_resolution(struct device_node *node,
		struct goodix_ts_board_data *board_data)
{
	int ret;

	ret = of_property_read_u32(node, "goodix,panel-max-x",
				 &board_data->panel_max_x);
	if (ret) {
		ts_err("failed get panel-max-x");
		return ret;
	}

	ret = of_property_read_u32(node, "goodix,panel-max-y",
				 &board_data->panel_max_y);
	if (ret) {
		ts_err("failed get panel-max-y");
		return ret;
	}

	ret = of_property_read_u32(node, "goodix,panel-max-w",
				 &board_data->panel_max_w);
	if (ret) {
		ts_err("failed get panel-max-w");
		return ret;
	}

	ret = of_property_read_u32(node, "goodix,panel-max-p",
				 &board_data->panel_max_p);
	if (ret) {
		ts_err("failed get panel-max-p, use default");
		board_data->panel_max_p = GOODIX_PEN_MAX_PRESSURE;
	}

	return 0;
}

/**
 * goodix_parse_dt - parse board data from dt
 * @dev: pointer to device
 * @board_data: pointer to board data structure
 * return: 0 - no error, <0 error
 */
static int goodix_parse_dt(struct device_node *node,
	struct goodix_ts_board_data *board_data)
{
	const char *name_tmp;
	int r;

	if (!board_data) {
		ts_err("invalid board data");
		return -EINVAL;
	}

	r = of_get_named_gpio(node, "goodix,avdd-gpio", 0);
	if (r == -EPROBE_DEFER)
		return r;
	board_data->avdd_gpio = r;
	if (gpio_is_valid(r))
		ts_info("get avdd-gpio[%d] from dt", r);

	r = of_get_named_gpio(node, "goodix,iovdd-gpio", 0);
	if (r == -EPROBE_DEFER)
		return r;
	board_data->iovdd_gpio = r;
	if (gpio_is_valid(r))
		ts_info("get iovdd-gpio[%d] from dt", r);

	r = of_get_named_gpio(node, "goodix,reset-gpio", 0);
	if (r < 0) {
		if (r != -EPROBE_DEFER)
			ts_err("invalid reset-gpio in dt: %d", r);
		return r;
	}
	ts_info("get reset-gpio[%d] from dt", r);
	board_data->reset_gpio = r;

	r = of_get_named_gpio(node, "goodix,irq-gpio", 0);
	if (r < 0) {
		if (r != -EPROBE_DEFER)
			ts_err("invalid irq-gpio in dt: %d", r);
		return r;
	}
	ts_info("get irq-gpio[%d] from dt", r);
	board_data->irq_gpio = r;

	r = of_property_read_u32(node, "goodix,irq-flags",
			&board_data->irq_flags);
	if (r) {
		ts_err("invalid irq-flags");
		return -EINVAL;
	}

	memset(board_data->avdd_name, 0, sizeof(board_data->avdd_name));
	r = of_property_read_string(node, "goodix,avdd-name", &name_tmp);
	if (!r) {
		ts_info("avdd name from dt: %s", name_tmp);
		if (strlen(name_tmp) < sizeof(board_data->avdd_name))
			strncpy(board_data->avdd_name,
				name_tmp, sizeof(board_data->avdd_name));
		else
			ts_info("invalied avdd name length: %ld > %ld",
				strlen(name_tmp),
				sizeof(board_data->avdd_name));
	}

	memset(board_data->iovdd_name, 0, sizeof(board_data->iovdd_name));
	r = of_property_read_string(node, "goodix,iovdd-name", &name_tmp);
	if (!r) {
		ts_info("iovdd name from dt: %s", name_tmp);
		if (strlen(name_tmp) < sizeof(board_data->iovdd_name))
			strncpy(board_data->iovdd_name,
				name_tmp, sizeof(board_data->iovdd_name));
		else
			ts_info("invalied iovdd name length: %ld > %ld",
				strlen(name_tmp),
				sizeof(board_data->iovdd_name));
	}

	/* get firmware file name */
	r = of_property_read_string(node, "goodix,firmware-name", &name_tmp);
	if (!r) {
		ts_info("firmware name from dt: %s", name_tmp);
		strncpy(board_data->fw_name,
				name_tmp, sizeof(board_data->fw_name));
	} else {
		ts_info("can't find firmware name, use default: %s",
				TS_DEFAULT_FIRMWARE);
		strncpy(board_data->fw_name,
				TS_DEFAULT_FIRMWARE,
				sizeof(board_data->fw_name));
	}

	/* get config file name */
	r = of_property_read_string(node, "goodix,config-name", &name_tmp);
	if (!r) {
		ts_info("config name from dt: %s", name_tmp);
		strncpy(board_data->cfg_bin_name, name_tmp,
				sizeof(board_data->cfg_bin_name));
	} else {
		ts_info("can't find config name, use default: %s",
				TS_DEFAULT_CFG_BIN);
		strncpy(board_data->cfg_bin_name,
				TS_DEFAULT_CFG_BIN,
				sizeof(board_data->cfg_bin_name));
	}

	/* get xyz resolutions */
	r = goodix_parse_dt_resolution(node, board_data);
	if (r) {
		ts_err("Failed to parse resolutions:%d", r);
		return r;
	}

	/* get sleep mode flag */
	board_data->sleep_enable = of_property_read_bool(node,
			"goodix,sleep-enable");

	/*get pen-enable switch and pen keys, must after "key map"*/
	board_data->pen_enable = of_property_read_bool(node,
			"goodix,pen-enable");

	ts_info("[DT]x:%d, y:%d, w:%d, p:%d sleep_enable:%d pen_enable:%d",
		board_data->panel_max_x, board_data->panel_max_y,
		board_data->panel_max_w, board_data->panel_max_p,
		board_data->sleep_enable, board_data->pen_enable);
	return 0;
}
#endif

static void goodix_ts_report_pen(struct input_dev *dev,
		struct goodix_pen_data *pen_data)
{
	int i;

	mutex_lock(&dev->mutex);

	if (pen_data->coords.status == TS_TOUCH) {
		input_report_key(dev, BTN_TOUCH, 1);
		input_report_key(dev, pen_data->coords.tool_type, 1);
		input_report_abs(dev, ABS_X, pen_data->coords.x);
		input_report_abs(dev, ABS_Y, pen_data->coords.y);
		input_report_abs(dev, ABS_PRESSURE, pen_data->coords.p);
		if (pen_data->coords.p == 0)
			input_report_abs(dev, ABS_DISTANCE, 1);
		else
			input_report_abs(dev, ABS_DISTANCE, 0);
		input_report_abs(dev, ABS_TILT_X, pen_data->coords.tilt_x);
		input_report_abs(dev, ABS_TILT_Y, pen_data->coords.tilt_y);
		ts_debug("pen_data:x %d, y %d, p %d, tilt_x %d tilt_y %d key[%d %d]",
				pen_data->coords.x, pen_data->coords.y,
				pen_data->coords.p, pen_data->coords.tilt_x,
				pen_data->coords.tilt_y,
				pen_data->keys[0].status == TS_TOUCH ? 1 : 0,
				pen_data->keys[1].status == TS_TOUCH ? 1 : 0);
	} else {
		input_report_key(dev, BTN_TOUCH, 0);
		input_report_key(dev, pen_data->coords.tool_type, 0);
	}
	/* report pen button */
	for (i = 0; i < GOODIX_MAX_PEN_KEY; i++) {
		if (pen_data->keys[i].status == TS_TOUCH)
			input_report_key(dev, pen_data->keys[i].code, 1);
		else
			input_report_key(dev, pen_data->keys[i].code, 0);
	}

	input_sync(dev);
	mutex_unlock(&dev->mutex);
}

/*
 * Xiaomi Goodix FOD state encoding (cd->fod_status / Touch_Fod_Enable):
 *   -1  = uninitialized / no fingerprint enrolled (disabled)
 *    0  = FOD off
 *  1/2  = FOD enabled
 *  100  = finger-down active / screen-off FOD gesture disabled
 * Report FOD press state via BTN_INFO and xiaomi_touch (process context).
 */
void goodix_ts_fod_report(struct goodix_ts_core *cd, int pressed)
{
	struct input_dev *dev = cd->input_dev;

	if (dev) {
		mutex_lock(&dev->mutex);
		input_report_key(dev, BTN_INFO, !!pressed);
		if (!pressed)
			input_report_abs(dev, ABS_MT_WIDTH_MAJOR, 0);
		input_sync(dev);
		mutex_unlock(&dev->mutex);
	}
	cd->fod_finger = !!pressed;
	xiaomi_touch_fod_press(!!pressed);
}

/*
 * The firmware may report in another coordinate range than the board's
 * goodix,panel-max-x (taoyao: x10 "super resolution"); scale to the board
 * range by an integer ratio. 0 or equal: no scaling.
 */
void goodix_ts_scale_coords(struct goodix_ts_core *cd,
		unsigned int *x, unsigned int *y)
{
	unsigned int fw_x = cd->ic_info.other.screen_max_x;
	unsigned int fw_y = cd->ic_info.other.screen_max_y;
	unsigned int bd_x = cd->board_data.panel_max_x;
	unsigned int bd_y = cd->board_data.panel_max_y;
	unsigned int ratio;

	if (!fw_x || !fw_y || !bd_x || !bd_y || fw_x == bd_x)
		return;

	/* only a ratio that fits both axes: anything else is not a range */
	if (fw_x > bd_x) {
		ratio = fw_x / bd_x;
		if (fw_x != bd_x * ratio || fw_y != bd_y * ratio)
			return;
		*x /= ratio;
		*y /= ratio;
	} else {
		ratio = bd_x / fw_x;
		if (bd_x != fw_x * ratio || bd_y != fw_y * ratio)
			return;
		*x *= ratio;
		*y *= ratio;
	}
}

static void goodix_ts_pm_qos_work(struct work_struct *work)
{
	struct goodix_ts_core *cd = container_of(work, struct goodix_ts_core,
						 pm_qos_work.work);

	if (READ_ONCE(cd->pm_qos_active) &&
	    dev_pm_qos_request_active(&cd->pm_qos_req)) {
		dev_pm_qos_update_request(&cd->pm_qos_req,
					  PM_QOS_RESUME_LATENCY_NO_CONSTRAINT);
		WRITE_ONCE(cd->pm_qos_active, false);
	}
}

static void goodix_ts_report_finger(struct goodix_ts_core *cd,
		struct goodix_touch_data *touch_data, bool fp_flag)
{
	struct input_dev *dev = cd->input_dev;
	unsigned int touch_num = touch_data->touch_num;
	unsigned int overlay = 0;
	unsigned int x, y;
	int fod_change = -1;
	int i;

	if (touch_num > 0) {
		if (delayed_work_pending(&cd->pm_qos_work))
			cancel_delayed_work_sync(&cd->pm_qos_work);
		if (!READ_ONCE(cd->pm_qos_active) &&
		    dev_pm_qos_request_active(&cd->pm_qos_req)) {
			dev_pm_qos_update_request(&cd->pm_qos_req, 400);
			WRITE_ONCE(cd->pm_qos_active, true);
		}
	} else if (READ_ONCE(cd->pm_qos_active)) {
		mod_delayed_work(system_wq, &cd->pm_qos_work,
				 msecs_to_jiffies(50));
	}

	/* finger enters / leaves the FOD area (bit 3 of the event flag) */
	if (fp_flag && (cd->fod_status > 0 && cd->fod_status != 100) && !cd->fod_finger) {
		ts_info("fod down");
		cd->fod_finger = true;
		input_report_key(dev, BTN_INFO, 1);
		input_sync(dev);
		fod_change = 1;
	} else if (!fp_flag && cd->fod_finger) {
		ts_info("fod up");
		cd->fod_finger = false;
		input_report_key(dev, BTN_INFO, 0);
		input_report_abs(dev, ABS_MT_WIDTH_MAJOR, 0);
		input_sync(dev);
		fod_change = 0;
	}

	if (fp_flag && cd->fod_status > 0 && cd->fod_status != 100)
		overlay = touch_data->overlay;

	for (i = 0; i < GOODIX_MAX_TOUCH; i++) {
		if (touch_data->coords[i].status == TS_TOUCH) {
			x = touch_data->coords[i].x;
			y = touch_data->coords[i].y;
			goodix_ts_scale_coords(cd, &x, &y);
			input_mt_slot(dev, i);
			input_mt_report_slot_state(dev, MT_TOOL_FINGER, true);
			input_report_abs(dev, ABS_MT_POSITION_X, x);
			input_report_abs(dev, ABS_MT_POSITION_Y, y);
			input_report_abs(dev, ABS_MT_TOUCH_MAJOR, touch_data->coords[i].w);
			input_report_abs(dev, ABS_MT_WIDTH_MAJOR, overlay);
			last_touch_events_collect(i, 1);
		} else {
			input_mt_slot(dev, i);
			input_mt_report_slot_state(dev, MT_TOOL_FINGER, false);
			last_touch_events_collect(i, 0);
		}
	}

	input_report_key(dev, BTN_TOUCH, touch_num > 0 ? 1 : 0);
	input_report_key(dev, BTN_TOOL_FINGER, touch_num > 0 ? 1 : 0);

	if (unlikely(!cd->spi_autosuspend_init &&
		     global_spi_parent_device != NULL)) {
		cd->spi_autosuspend_init = true;
		pm_runtime_set_autosuspend_delay(global_spi_parent_device, 250);
		pm_runtime_use_autosuspend(global_spi_parent_device);
		if (!pm_runtime_enabled(global_spi_parent_device))
			pm_runtime_enable(global_spi_parent_device);
	}

	input_sync(dev);

	/* local HBM and fod_press_status (they sleep, keep them out of the lock) */
	if (fod_change >= 0)
		xiaomi_touch_fod_press(fod_change);
}

static int goodix_ts_request_handle(struct goodix_ts_core *cd,
	struct goodix_ts_event *ts_event)
{
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	int ret = -1;

	if (ts_event->request_code == REQUEST_TYPE_CONFIG)
		ret = goodix_send_ic_config(cd, CONFIG_TYPE_NORMAL);
	else if (ts_event->request_code == REQUEST_TYPE_RESET)
		ret = hw_ops->reset(cd, GOODIX_NORMAL_RESET_DELAY_MS);
	else
		ts_info("can not handle request type 0x%x",
			  ts_event->request_code);
	if (ret)
		ts_err("failed handle request 0x%x",
			 ts_event->request_code);
	else
		ts_info("success handle ic request 0x%x",
			  ts_event->request_code);
	return ret;
}

/**
 * goodix_ts_threadirq_func - Bottom half of interrupt
 * This functions is excuted in thread context,
 * sleep in this function is permit.
 *
 * @data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static irqreturn_t goodix_ts_threadirq_func(int irq, void *data)
{
	struct goodix_ts_core *core_data = data;
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	struct goodix_ext_module *ext_module, *next;
	struct goodix_ts_event *ts_event = &core_data->ts_event;
	struct goodix_ts_esd *ts_esd = &core_data->ts_esd;
	bool held_awake = false;
	int ret;

	ts_esd->irq_status = true;
	core_data->irq_trig_cnt++;

#ifdef CONFIG_PM
	if (unlikely(READ_ONCE(core_data->tp_pm_suspend))) {
		pm_stay_awake(core_data->bus->dev);
		held_awake = true;
		ret = wait_for_completion_timeout(&core_data->pm_resume_completion,
					msecs_to_jiffies(300));
		if (!ret) {
			pm_relax(core_data->bus->dev);
			ts_err("system can't finished resuming procedure");
			return IRQ_HANDLED;
		}
	}
#endif

	/* inform external module */
	mutex_lock(&goodix_modules.mutex);
	list_for_each_entry_safe(ext_module, next, &goodix_modules.head, list) {
		if (!ext_module->funcs->irq_event)
			continue;
		ret = ext_module->funcs->irq_event(core_data, ext_module);
		if (ret == EVT_CANCEL_IRQEVT) {
			mutex_unlock(&goodix_modules.mutex);
			if (unlikely(held_awake))
				pm_relax(core_data->bus->dev);
			return IRQ_HANDLED;
		}
	}
	mutex_unlock(&goodix_modules.mutex);

	/* read touch data from touch device */
	ret = hw_ops->event_handler(core_data, ts_event);
	if (likely(!ret)) {
		if (ts_event->event_type == EVENT_TOUCH) {
			/* report touch */
			goodix_ts_report_finger(core_data,
					&ts_event->touch_data,
					ts_event->fp_flag);
		}
		if (core_data->board_data.pen_enable &&
				ts_event->event_type == EVENT_PEN) {
			goodix_ts_report_pen(core_data->pen_dev,
					&ts_event->pen_data);
		}
		if (ts_event->event_type == EVENT_REQUEST)
			goodix_ts_request_handle(core_data, ts_event);
	}

	if (unlikely(held_awake))
		pm_relax(core_data->bus->dev);

	return IRQ_HANDLED;
}

/**
 * goodix_ts_init_irq - Requset interrput line from system
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static int goodix_ts_irq_setup(struct goodix_ts_core *core_data)
{
	const struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	struct device *cpu_dev = get_cpu_device(2);
	int ret;

	INIT_DELAYED_WORK(&core_data->pm_qos_work, goodix_ts_pm_qos_work);
	if (cpu_dev)
		dev_pm_qos_add_request(cpu_dev, &core_data->pm_qos_req,
				       DEV_PM_QOS_RESUME_LATENCY,
				       PM_QOS_RESUME_LATENCY_NO_CONSTRAINT);

	/* if ts_bdata-> irq is invalid */
	core_data->irq = gpio_to_irq(ts_bdata->irq_gpio);
	if (core_data->irq < 0) {
		ts_err("failed get irq num %d", core_data->irq);
		if (dev_pm_qos_request_active(&core_data->pm_qos_req))
			dev_pm_qos_remove_request(&core_data->pm_qos_req);
		return -EINVAL;
	}

	ts_info("IRQ:%u,flags:%d", core_data->irq, (int)ts_bdata->irq_flags);
	ret = devm_request_threaded_irq(&core_data->pdev->dev,
				      core_data->irq, NULL,
				      goodix_ts_threadirq_func,
				      ts_bdata->irq_flags | IRQF_ONESHOT,
				      GOODIX_CORE_DRIVER_NAME,
				      core_data);
	if (ret < 0) {
		ts_err("Failed to requeset threaded irq:%d", ret);
		if (dev_pm_qos_request_active(&core_data->pm_qos_req))
			dev_pm_qos_remove_request(&core_data->pm_qos_req);
	} else {
		struct irq_desc *desc = irq_to_desc(core_data->irq);

		if (cpu_online(2)) {
			irq_set_affinity(core_data->irq, cpumask_of(2));
			if (desc && desc->action && desc->action->thread)
				set_cpus_allowed_ptr(desc->action->thread,
						     cpumask_of(2));
		}
#ifdef CONFIG_UCLAMP_TASK
		if (desc && desc->action && desc->action->thread) {
			struct sched_attr attr = {
				.sched_flags = SCHED_FLAG_KEEP_PARAMS |
					       SCHED_FLAG_UTIL_CLAMP_MIN,
				.sched_util_min = 384,
			};
			sched_setattr_nocheck(desc->action->thread, &attr);
		}
#endif
		atomic_set(&core_data->irq_enabled, 1);
	}

	return ret;
}

/**
 * goodix_ts_power_init - Get regulator for touch device
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static int goodix_ts_power_init(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	struct device *dev = core_data->bus->dev;
	int ret = 0;

	ts_info("Power init");
	if (strlen(ts_bdata->avdd_name)) {
		core_data->avdd = devm_regulator_get(dev, ts_bdata->avdd_name);
		if (IS_ERR_OR_NULL(core_data->avdd)) {
			ret = PTR_ERR(core_data->avdd);
			ts_err("Failed to get regulator avdd:%d", ret);
			core_data->avdd = NULL;
			return ret;
		}

		ret = regulator_set_voltage(core_data->avdd, 3000000, 3000000);
		ts_info("avdd regulator power set 3v");
		if (ret < 0) {
			ts_err("set avdd voltage failed");
			return ret;
		}
	} else {
		ts_info("Avdd name is NULL");
	}

	if (strlen(ts_bdata->iovdd_name)) {
		core_data->iovdd = devm_regulator_get(dev, ts_bdata->iovdd_name);
		if (IS_ERR_OR_NULL(core_data->iovdd)) {
			ret = PTR_ERR(core_data->iovdd);
			ts_err("Failed to get regulator iovdd:%d", ret);
			core_data->iovdd = NULL;
			return ret ? ret : -ENODEV;
		}

		ret = regulator_set_voltage(core_data->iovdd, 1800000, 1800000);
		ts_info("iovdd regulator power set 1.8v");
		if (ret < 0) {
			ts_err("set iovdd voltage failed");
			return ret;
		}
	} else {
		ts_info("iovdd name is NULL");
	}

	return ret;
}

/**
 * goodix_ts_power_on - Turn on power to the touch device
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
int goodix_ts_power_on(struct goodix_ts_core *cd)
{
	int ret = 0;

	ts_info("Device power on");
	if (cd->power_on)
		return 0;

	ret = cd->hw_ops->power_on(cd, true);
	if (!ret)
		cd->power_on = 1;
	else
		ts_err("failed power on, %d", ret);
	return ret;
}

/**
 * goodix_ts_power_off - Turn off power to the touch device
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
int goodix_ts_power_off(struct goodix_ts_core *cd)
{
	int ret;

	ts_info("Device power off");
	if (!cd->power_on)
		return 0;

	ret = cd->hw_ops->power_on(cd, false);
	if (!ret)
		cd->power_on = 0;
	else
		ts_err("failed power off, %d", ret);

	return ret;
}

/**
 * goodix_ts_gpio_setup - Request gpio resources from GPIO subsysten
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static int goodix_ts_gpio_setup(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	int r = 0;

	ts_info("GPIO setup,reset-gpio:%d, irq-gpio:%d",
		ts_bdata->reset_gpio, ts_bdata->irq_gpio);
	/*
	 * after kenerl3.13, gpio_ api is deprecated, new
	 * driver should use gpiod_ api.
	 */
	r = devm_gpio_request_one(&core_data->pdev->dev, ts_bdata->reset_gpio,
				  GPIOF_OUT_INIT_LOW, "ts_reset_gpio");
	if (r < 0) {
		ts_err("Failed to request reset gpio, r:%d", r);
		return r;
	}

	r = devm_gpio_request_one(&core_data->pdev->dev, ts_bdata->irq_gpio,
				  GPIOF_IN, "ts_irq_gpio");
	if (r < 0) {
		ts_err("Failed to request irq gpio, r:%d", r);
		return r;
	}

	if (gpio_is_valid(ts_bdata->avdd_gpio)) {
		r = devm_gpio_request_one(&core_data->pdev->dev, ts_bdata->avdd_gpio,
				GPIOF_OUT_INIT_LOW, "ts_avdd_gpio");
		if (r < 0) {
			ts_err("Failed to request avdd-gpio, r:%d", r);
			return r;
		}
	}

	if (gpio_is_valid(ts_bdata->iovdd_gpio)) {
		r = devm_gpio_request_one(&core_data->pdev->dev, ts_bdata->iovdd_gpio,
				GPIOF_OUT_INIT_LOW, "ts_iovdd_gpio");
		if (r < 0) {
			ts_err("Failed to request iovdd-gpio, r:%d", r);
			return r;
		}
	}

	return 0;
}

/**
 * goodix_ts_input_dev_config - Requset and config a input device
 *  then register it to input sybsystem.
 * @core_data: pointer to touch core data
 * return: 0 ok, <0 failed
 */
static int goodix_ts_input_dev_config(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	struct input_dev *input_dev = NULL;
	int r;

	input_dev = input_allocate_device();
	if (!input_dev) {
		ts_err("Failed to allocated input device");
		return -ENOMEM;
	}

	input_dev->name = GOODIX_CORE_DRIVER_NAME;
	input_dev->phys = GOOIDX_INPUT_PHYS;
	input_dev->id.product = 0xDEAD;
	input_dev->id.vendor = 0xBEEF;
	input_dev->id.version = 10427;

	set_bit(EV_SYN, input_dev->evbit);
	set_bit(EV_KEY, input_dev->evbit);
	set_bit(EV_ABS, input_dev->evbit);
	set_bit(BTN_TOUCH, input_dev->keybit);
	set_bit(BTN_TOOL_FINGER, input_dev->keybit);
	set_bit(INPUT_PROP_DIRECT, input_dev->propbit);

	/* set input parameters */
	input_set_abs_params(input_dev, ABS_MT_POSITION_X,
			     0, ts_bdata->panel_max_x, 0, 0);
	input_set_abs_params(input_dev, ABS_MT_POSITION_Y,
			     0, ts_bdata->panel_max_y, 0, 0);
	input_set_abs_params(input_dev, ABS_MT_TOUCH_MAJOR,
			     0, ts_bdata->panel_max_w, 0, 0);
	/* FOD overlap area (0..100) */
	input_set_abs_params(input_dev, ABS_MT_WIDTH_MAJOR, 0, 100, 0, 0);
	input_mt_init_slots(input_dev, GOODIX_MAX_TOUCH, INPUT_MT_DIRECT);

	input_set_capability(input_dev, EV_KEY, KEY_POWER);
	input_set_capability(input_dev, EV_KEY, KEY_WAKEUP);
	input_set_capability(input_dev, EV_KEY, KEY_GOTO);
	input_set_capability(input_dev, EV_KEY, BTN_INFO);

	r = input_register_device(input_dev);
	if (r < 0) {
		ts_err("Unable to register input device");
		input_free_device(input_dev);
		return r;
	}

	core_data->input_dev = input_dev;
	input_set_drvdata(input_dev, core_data);

	return 0;
}

static int goodix_ts_pen_dev_config(struct goodix_ts_core *core_data)
{
	struct goodix_ts_board_data *ts_bdata = board_data(core_data);
	struct input_dev *pen_dev = NULL;
	int r;

	pen_dev = input_allocate_device();
	if (!pen_dev) {
		ts_err("Failed to allocated pen device");
		return -ENOMEM;
	}

	pen_dev->name = GOODIX_PEN_DRIVER_NAME;
	pen_dev->id.product = 0xDEAD;
	pen_dev->id.vendor = 0xBEEF;
	pen_dev->id.version = 10427;

	pen_dev->evbit[0] |= BIT_MASK(EV_KEY) | BIT_MASK(EV_ABS);
	set_bit(ABS_X, pen_dev->absbit);
	set_bit(ABS_Y, pen_dev->absbit);
	set_bit(ABS_TILT_X, pen_dev->absbit);
	set_bit(ABS_TILT_Y, pen_dev->absbit);
	set_bit(BTN_STYLUS, pen_dev->keybit);
	set_bit(BTN_STYLUS2, pen_dev->keybit);
	set_bit(BTN_TOUCH, pen_dev->keybit);
	set_bit(BTN_TOOL_PEN, pen_dev->keybit);
	set_bit(INPUT_PROP_DIRECT, pen_dev->propbit);
	input_set_abs_params(pen_dev, ABS_X, 0, ts_bdata->panel_max_x, 0, 0);
	input_set_abs_params(pen_dev, ABS_Y, 0, ts_bdata->panel_max_y, 0, 0);
	input_set_abs_params(pen_dev, ABS_PRESSURE, 0,
			     ts_bdata->panel_max_p, 0, 0);
	input_set_abs_params(pen_dev, ABS_DISTANCE, 0, 255, 0, 0);
	input_set_abs_params(pen_dev, ABS_TILT_X,
			-GOODIX_PEN_MAX_TILT, GOODIX_PEN_MAX_TILT, 0, 0);
	input_set_abs_params(pen_dev, ABS_TILT_Y,
			-GOODIX_PEN_MAX_TILT, GOODIX_PEN_MAX_TILT, 0, 0);

	r = input_register_device(pen_dev);
	if (r < 0) {
		ts_err("Unable to register pen device");
		input_free_device(pen_dev);
		return r;
	}

	core_data->pen_dev = pen_dev;
	input_set_drvdata(pen_dev, core_data);

	return 0;
}

void goodix_ts_input_dev_remove(struct goodix_ts_core *core_data)
{
	if (!core_data->input_dev)
		return;
	input_unregister_device(core_data->input_dev);
	core_data->input_dev = NULL;
}

void goodix_ts_pen_dev_remove(struct goodix_ts_core *core_data)
{
	if (!core_data->pen_dev)
		return;
	input_unregister_device(core_data->pen_dev);
	core_data->pen_dev = NULL;
}

/**
 * goodix_ts_esd_work - check hardware status and recovery
 *  the hardware if needed.
 */
static void goodix_ts_esd_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct goodix_ts_esd *ts_esd = container_of(dwork,
			struct goodix_ts_esd, esd_work);
	struct goodix_ts_core *cd = container_of(ts_esd,
			struct goodix_ts_core, ts_esd);
	const struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;
	int ret = 0;

	if (ts_esd->irq_status)
		goto exit;

	if (!atomic_read(&ts_esd->esd_on))
		return;

	if (!hw_ops->esd_check)
		return;

	ret = hw_ops->esd_check(cd);
	if (ret) {
		ts_err("esd check failed");
		goodix_ts_power_off(cd);
		usleep_range(5000, 5100);
		goodix_ts_power_on(cd);
	}

exit:
	ts_esd->irq_status = false;
	if (atomic_read(&ts_esd->esd_on))
		queue_delayed_work(system_power_efficient_wq,
				   &ts_esd->esd_work,
				   round_jiffies_relative(2 * HZ));
}

/**
 * goodix_ts_esd_on - turn on esd protection
 */
static void goodix_ts_esd_on(struct goodix_ts_core *cd)
{
	struct goodix_ic_info_misc *misc = &cd->ic_info.misc;
	struct goodix_ts_esd *ts_esd = &cd->ts_esd;

	if (!misc->esd_addr)
		return;

	if (atomic_read(&ts_esd->esd_on))
		return;

	atomic_set(&ts_esd->esd_on, 1);
	if (!queue_delayed_work(system_power_efficient_wq,
				&ts_esd->esd_work,
				round_jiffies_relative(2 * HZ)))
		ts_info("esd work already in workqueue");

	ts_info("esd on");
}

/**
 * goodix_ts_esd_off - turn off esd protection
 */
static void goodix_ts_esd_off(struct goodix_ts_core *cd)
{
	struct goodix_ts_esd *ts_esd = &cd->ts_esd;
	int ret;

	if (!atomic_read(&ts_esd->esd_on))
		return;

	atomic_set(&ts_esd->esd_on, 0);
	ret = cancel_delayed_work_sync(&ts_esd->esd_work);
	ts_info("Esd off, esd work state %d", ret);
}

/**
 * goodix_esd_notifier_callback - notification callback
 *  under certain condition, we need to turn off/on the esd
 *  protector, we use kernel notify call chain to achieve this.
 *
 *  for example: before firmware update we need to turn off the
 *  esd protector and after firmware update finished, we should
 *  turn on the esd protector.
 */
static int goodix_esd_notifier_callback(struct notifier_block *nb,
		unsigned long action, void *data)
{
	struct goodix_ts_esd *ts_esd = container_of(nb,
			struct goodix_ts_esd, esd_notifier);

	switch (action) {
	case NOTIFY_FWUPDATE_START:
	case NOTIFY_SUSPEND:
	case NOTIFY_ESD_OFF:
		goodix_ts_esd_off(ts_esd->ts_core);
		break;
	case NOTIFY_FWUPDATE_FAILED:
	case NOTIFY_FWUPDATE_SUCCESS:
	case NOTIFY_RESUME:
	case NOTIFY_ESD_ON:
		goodix_ts_esd_on(ts_esd->ts_core);
		break;
	default:
		break;
	}

	return 0;
}

/**
 * goodix_ts_esd_init - initialize esd protection
 */
int goodix_ts_esd_init(struct goodix_ts_core *cd)
{
	struct goodix_ic_info_misc *misc = &cd->ic_info.misc;
	struct goodix_ts_esd *ts_esd = &cd->ts_esd;

	if (!cd->hw_ops->esd_check || !misc->esd_addr) {
		ts_info("missing key info for esd check");
		return 0;
	}

	INIT_DEFERRABLE_WORK(&ts_esd->esd_work, goodix_ts_esd_work);
	ts_esd->ts_core = cd;
	atomic_set(&ts_esd->esd_on, 0);
	ts_esd->esd_notifier.notifier_call = goodix_esd_notifier_callback;
	goodix_ts_register_notifier(&ts_esd->esd_notifier);
	goodix_ts_esd_on(cd);
	cd->esd_initialized = true;

	return 0;
}

/*
 * Wake capability of the touch interrupt. Both the gesture module (screen
 * off) and the PM callbacks (system suspend) ask for it; keep one reference.
 */
void goodix_ts_irq_wake(struct goodix_ts_core *cd, bool enable)
{
	if (cd->irq <= 0)
		return;

	mutex_lock(&cd->irq_wake_lock);
	if (enable != cd->irq_wake) {
		if (enable) {
			if (!enable_irq_wake(cd->irq))
				cd->irq_wake = true;
		} else {
			disable_irq_wake(cd->irq);
			cd->irq_wake = false;
		}
	}
	mutex_unlock(&cd->irq_wake_lock);
}

static void goodix_ts_release_connects(struct goodix_ts_core *core_data)
{
	struct input_dev *input_dev = core_data->input_dev;
	int i;

	mutex_lock(&input_dev->mutex);

	for (i = 0; i < GOODIX_MAX_TOUCH; i++) {
		input_mt_slot(input_dev, i);
		input_mt_report_slot_state(input_dev, MT_TOOL_FINGER, false);
		last_touch_events_collect(i, 0);
	}
	input_report_key(input_dev, BTN_TOUCH, 0);
	input_report_key(input_dev, BTN_TOOL_FINGER, 0);
	input_mt_sync_frame(input_dev);
	input_sync(input_dev);

	mutex_unlock(&input_dev->mutex);
	if (core_data->gesture_type)
		core_data->hw_ops->after_event_handler(core_data);
}

/**
 * goodix_ts_suspend - Touchscreen suspend function
 * Called by PM/FB/EARLYSUSPEN module to put the device to sleep
 */
static int goodix_ts_suspend(struct goodix_ts_core *core_data)
{
	struct goodix_ext_module *ext_module, *next;
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	int ret;

	if (core_data->init_stage < CORE_INIT_STAGE2 || atomic_read(&core_data->suspended))
		return 0;

	ts_info("Suspend start");
	atomic_set(&core_data->suspended, 1);
	/* disable irq */
	hw_ops->irq_enable(core_data, false);
	cancel_delayed_work_sync(&core_data->pm_qos_work);
	if (READ_ONCE(core_data->pm_qos_active) &&
	    dev_pm_qos_request_active(&core_data->pm_qos_req)) {
		dev_pm_qos_update_request(&core_data->pm_qos_req,
					  PM_QOS_RESUME_LATENCY_NO_CONSTRAINT);
		WRITE_ONCE(core_data->pm_qos_active, false);
	}

	/*
	 * notify suspend event, inform the esd protector
	 * and charger detector to turn off the work
	 */
	goodix_ts_blocking_notify(NOTIFY_SUSPEND, NULL);

	/* inform external module */
	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next, &goodix_modules.head, list) {
			if (!ext_module->funcs->before_suspend)
				continue;

			ret = ext_module->funcs->before_suspend(core_data, ext_module);
			if (ret == EVT_CANCEL_SUSPEND) {
				mutex_unlock(&goodix_modules.mutex);
				ts_info("Canceled by module:%s", ext_module->name);
				goto out;
			}
		}
	}
	mutex_unlock(&goodix_modules.mutex);

	/* enter sleep mode or power off */
	if (core_data->board_data.sleep_enable) {
		hw_ops->suspend(core_data);
		core_data ->work_status = TP_SLEEP;
	} else
		goodix_ts_power_off(core_data);

	/* no gesture mode: the finger-up on the FOD area would be lost */
	if (core_data->fod_finger)
		goodix_ts_fod_report(core_data, 0);

	/* inform exteranl modules */
	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next, &goodix_modules.head, list) {
			if (!ext_module->funcs->after_suspend)
				continue;

			ret = ext_module->funcs->after_suspend(core_data, ext_module);
			if (ret == EVT_CANCEL_SUSPEND) {
				mutex_unlock(&goodix_modules.mutex);
				ts_info("Canceled by module:%s", ext_module->name);
				goto out;
			}
		}
	}
	mutex_unlock(&goodix_modules.mutex);

out:
	goodix_ts_release_connects(core_data);
	ts_info("Suspend end");
	return 0;
}

#ifdef GOODIX_XIAOMI_TOUCHFEATURE
static bool goodix_game_mode_on(void);
#endif

/**
 * goodix_ts_resume - Touchscreen resume function
 * Called by PM/FB/EARLYSUSPEN module to wakeup device
 */
static int goodix_ts_resume(struct goodix_ts_core *core_data)
{
	struct goodix_ext_module *ext_module, *next;
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	int ret;

	if (core_data->init_stage < CORE_INIT_STAGE2 ||
			!atomic_read(&core_data->suspended))
		return 0;

	ts_info("Resume start");
	atomic_set(&core_data->suspended, 0);

	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next, &goodix_modules.head, list) {
			if (!ext_module->funcs->before_resume)
				continue;

			ret = ext_module->funcs->before_resume(core_data, ext_module);
			if (ret == EVT_CANCEL_RESUME) {
				mutex_unlock(&goodix_modules.mutex);
				ts_info("Canceled by module:%s", ext_module->name);
				goto out;
			}
		}
	}
	mutex_unlock(&goodix_modules.mutex);

	/* reset device or power on*/
	if (core_data->board_data.sleep_enable) {
		hw_ops->resume(core_data);
		core_data->work_status = TP_NORMAL;
	} else
		goodix_ts_power_on(core_data);

	mutex_lock(&goodix_modules.mutex);
	if (!list_empty(&goodix_modules.head)) {
		list_for_each_entry_safe(ext_module, next, &goodix_modules.head, list) {
			if (!ext_module->funcs->after_resume)
				continue;

			ret = ext_module->funcs->after_resume(core_data, ext_module);
			if (ret == EVT_CANCEL_RESUME) {
				mutex_unlock(&goodix_modules.mutex);
				ts_info("Canceled by module:%s", ext_module->name);
				goto out;
			}
		}
	}
	mutex_unlock(&goodix_modules.mutex);

out:
	/* awake, whichever way the IC slept */
	core_data->work_status = TP_NORMAL;
	goodix_ts_irq_wake(core_data, false);

	/* enable charger mode */
	if (core_data->charger_status > 0)
		hw_ops->charger_on(core_data, true);

	/* enable palm sensor */
	if (core_data->palm_status)
		ret = hw_ops->palm_on(core_data, core_data->palm_status);

	/* the reset dropped the report rate and game mode, send them again */
	if (core_data->report_rate == 480)
		hw_ops->switch_report_rate(core_data, true);
#ifdef GOODIX_XIAOMI_TOUCHFEATURE
	if (core_data->game_wq && goodix_game_mode_on())
		queue_work(core_data->game_wq, &core_data->game_work);
#endif

	/* enable irq */
	hw_ops->irq_enable(core_data, true);
	/* open esd */
	goodix_ts_blocking_notify(NOTIFY_RESUME, NULL);
	ts_info("Resume end");
	return 0;
}

static void goodix_ts_resume_work(struct work_struct *work)
{
	struct goodix_ts_core *core_data =
		container_of(work, struct goodix_ts_core, resume_work);

	goodix_ts_resume(core_data);
	xiaomi_touch_set_suspend_state(XIAOMI_TOUCH_RESUME);
}

static void goodix_ts_suspend_work(struct work_struct *work)
{
	struct goodix_ts_core *core_data =
		container_of(work, struct goodix_ts_core, suspend_work);

	goodix_ts_suspend(core_data);
	xiaomi_touch_set_suspend_state(READ_ONCE(core_data->suspend_state));
}

#if IS_ENABLED(CONFIG_PM)
/**
 * goodix_ts_pm_suspend - PM suspend function
 * Called by kernel during system suspend phrase
 */
static int goodix_ts_pm_suspend(struct device *dev)
{
	struct goodix_ts_core *core_data =
		dev_get_drvdata(dev);

	if (device_may_wakeup(dev) && core_data->gesture_enabled)
		goodix_ts_irq_wake(core_data, true);

	core_data->tp_pm_suspend = true;
	reinit_completion(&core_data->pm_resume_completion);
	return 0;
}
/**
 * goodix_ts_pm_resume - PM resume function
 * Called by kernel during system wakeup
 */
static int goodix_ts_pm_resume(struct device *dev)
{
	struct goodix_ts_core *core_data =
		dev_get_drvdata(dev);

	/* the gesture module keeps it while the screen is off */
	if (device_may_wakeup(dev) && core_data->gesture_enabled &&
	    !atomic_read(&core_data->suspended))
		goodix_ts_irq_wake(core_data, false);

	core_data->tp_pm_suspend = false;
	complete(&core_data->pm_resume_completion);
	return 0;
}
#endif

#ifdef CONFIG_DRM_PANEL
static struct drm_panel *active_panel;

static void goodix_panel_notifier_callback(enum panel_event_notifier_tag tag,
		struct panel_event_notification *notification, void *client_data)
{
	struct goodix_ts_core *core_data = client_data;

	if (!notification)
		return;

	switch (notification->notif_type) {
	case DRM_PANEL_EVENT_BLANK:
	case DRM_PANEL_EVENT_BLANK_LP:
		if (notification->notif_data.early_trigger) {
			ts_info("touchpanel suspend by %s",
				notification->notif_type == DRM_PANEL_EVENT_BLANK ?
				"blank" : "doze");
			WRITE_ONCE(core_data->suspend_state,
				   notification->notif_type == DRM_PANEL_EVENT_BLANK ?
				   XIAOMI_TOUCH_SUSPEND : XIAOMI_TOUCH_LP1);
			queue_work(core_data->event_wq, &core_data->suspend_work);
		}
		break;
	case DRM_PANEL_EVENT_UNBLANK:
		if (!notification->notif_data.early_trigger)
			queue_work(core_data->event_wq, &core_data->resume_work);
		break;
	default:
		break;
	}
}
#endif

/**
 * goodix_generic_noti_callback - generic notifier callback
 *  for goodix touch notification event.
 */
static int goodix_generic_noti_callback(struct notifier_block *self,
		unsigned long action, void *data)
{
	struct goodix_ts_core *cd = container_of(self,
			struct goodix_ts_core, ts_notifier);
	const struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;

	if (cd->init_stage < CORE_INIT_STAGE2)
		return 0;

	ts_info("notify event type 0x%x", (unsigned int)action);
	switch (action) {
	case NOTIFY_FWUPDATE_START:
		hw_ops->irq_enable(cd, 0);
		break;
	case NOTIFY_FWUPDATE_SUCCESS:
	case NOTIFY_FWUPDATE_FAILED:
		if (hw_ops->read_version(cd, &cd->fw_version))
			ts_info("failed read fw version info[ignore]");
		hw_ops->irq_enable(cd, 1);
		break;
	default:
		break;
	}
	return 0;
}

#ifdef GOODIX_QGKI
static int goodix_get_charging_status(void)
{
	struct power_supply *usb_psy;
	union power_supply_propval val;
	int rc = 0;

	usb_psy = power_supply_get_by_name("usb");
	if (usb_psy) {
		rc = power_supply_get_property(usb_psy, POWER_SUPPLY_PROP_ONLINE, &val);
		power_supply_put(usb_psy);
		if (!rc)
			return val.intval;
	}

	ts_err("Couldn't get usb online status, rc=%d\n", rc);
	return 0;
}

static void charger_power_supply_work(struct work_struct *work)
{
	struct goodix_ts_core *core_data = container_of(work,
			struct goodix_ts_core, power_supply_work);
	const struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	int charge_status = 0;

	if (core_data->init_stage < CORE_INIT_STAGE2) {
		ts_debug("Init stage,forbid changing charger status");
		return;
	}

	charge_status = !!goodix_get_charging_status();
	if (atomic_read(&core_data->suspended)) {
		core_data->charger_status = charge_status;
		return;
	}
	if (charge_status != core_data->charger_status || core_data->charger_status < 0) {
		core_data->charger_status = charge_status;
		hw_ops->charger_on(core_data, charge_status ? true : false);
	}
}
#endif

static int charger_status_event_callback(struct notifier_block *nb, unsigned long event, void *ptr)
{
#ifdef GOODIX_QGKI
	struct goodix_ts_core *core_data = container_of(nb, struct goodix_ts_core, charger_notifier);

	queue_work(core_data->event_wq, &core_data->power_supply_work);
#endif

	return 0;
}

static int goodix_ts_get_lockdown_info(struct goodix_ts_core *cd)
{
	int ret = 0;
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;

	ret = hw_ops->read(cd, TS_LOCKDOWN_REG, cd->lockdown_info,
			   GOODIX_LOCKDOWN_SIZE);
	if (ret) {
		ts_err("can't get lockdown");
		return -EINVAL;
	}

	ts_info("lockdown is:%*ph", GOODIX_LOCKDOWN_SIZE, cd->lockdown_info);
	return 0;
}

int goodix_ts_stage2_init(struct goodix_ts_core *cd)
{
	int ret;

	/* alloc/config/register input device */
	ret = goodix_ts_input_dev_config(cd);
	if (ret < 0) {
		ts_err("failed set input device");
		return ret;
	}

	if (cd->board_data.pen_enable) {
		ret = goodix_ts_pen_dev_config(cd);
		if (ret < 0) {
			ts_err("failed set pen device");
			goto err_finger;
		}
	}
	/* request irq line */
	ret = goodix_ts_irq_setup(cd);
	if (ret < 0) {
		ts_info("failed set irq");
		goto exit;
	}
	ts_info("success register irq");

	cd->event_wq = alloc_workqueue("gtp-event-queue",
					WQ_UNBOUND | WQ_HIGHPRI, 1);
	if (!cd->event_wq) {
		ts_err("goodix cannot create event work thread");
		ret = -ENOMEM;
		goto exit;
	}

	cd->gesture_wq = alloc_workqueue("gtp-gesture-queue",
					WQ_UNBOUND | WQ_HIGHPRI, 1);
	if (!cd->gesture_wq) {
		ts_err("goodix cannot create gesture work thread");
		ret = -ENOMEM;
		goto exit;
	}

	INIT_WORK(&cd->gesture_work, goodix_set_gesture_work);

	/* register suspend and resume notifier callchain */
	INIT_WORK(&cd->suspend_work, goodix_ts_suspend_work);
	INIT_WORK(&cd->resume_work, goodix_ts_resume_work);

#ifdef CONFIG_DRM_PANEL
	cd->notifier_cookie = panel_event_notifier_register(
			PANEL_EVENT_NOTIFICATION_PRIMARY,
			PANEL_EVENT_NOTIFIER_CLIENT_PRIMARY_TOUCH, active_panel,
			goodix_panel_notifier_callback, cd);
	if (IS_ERR(cd->notifier_cookie)) {
		ts_err("Failed to register panel event notifier, ret=%ld\n",
		       PTR_ERR(cd->notifier_cookie));
		cd->notifier_cookie = NULL;
	}
#endif

#ifdef GOODIX_QGKI
	/* register charger status change notifier */
	INIT_WORK(&cd->power_supply_work, charger_power_supply_work);
#endif

	cd->charger_notifier.notifier_call = charger_status_event_callback;
	ret = power_supply_reg_notifier(&cd->charger_notifier);
	if (ret)
		ts_err("Failed to register charger notifier client:%d", ret);

	/* get ts lockdown info */
	goodix_ts_get_lockdown_info(cd);

	/* create sysfs files */
	goodix_ts_sysfs_init(cd);

	/* create procfs files */
	goodix_ts_procfs_init(cd);

	/* gesture init */
	gesture_module_init();

	/* inspect init */
	inspect_module_init(cd);

	return 0;
exit:
	goodix_ts_pen_dev_remove(cd);
err_finger:
	goodix_ts_input_dev_remove(cd);
	return ret;
}

/* try send the config specified with type */
static int goodix_send_ic_config(struct goodix_ts_core *cd, int type)
{
	u32 config_id;
	struct goodix_ic_config *cfg;

	if (type >= GOODIX_MAX_CONFIG_GROUP) {
		ts_err("unsupproted config type %d", type);
		return -EINVAL;
	}

	cfg = cd->ic_configs[type];
	if (!cfg || cfg->len <= 0) {
		ts_info("no valid normal config found");
		return -EINVAL;
	}

	config_id = goodix_get_file_config_id(cfg->data);
	if (cd->ic_info.version.config_id == config_id) {
		ts_info("config id is equal 0x%x, skiped", config_id);
		return 0;
	}

	ts_info("try send config, id=0x%x", config_id);
	return cd->hw_ops->send_config(cd, cfg->data, cfg->len);
}

/**
 * goodix_later_init_thread - init IC fw and config
 * @data: point to goodix_ts_core
 *
 * This function respond for get fw version and try upgrade fw and config.
 * Note: when init encounter error, need release all resource allocated here.
 */
static int goodix_later_init_thread(void *data)
{
	int ret, i;
	int update_flag = UPDATE_MODE_BLOCK | UPDATE_MODE_SRC_REQUEST;
	struct goodix_ts_core *cd = data;
	struct goodix_ts_hw_ops *hw_ops = cd->hw_ops;

	/* step 1: read version */
	ret = cd->hw_ops->read_version(cd, &cd->fw_version);
	if (ret < 0) {
		ts_err("failed to get version info, try to upgrade");
		update_flag |= UPDATE_MODE_FORCE;
		goto upgrade;
	}

	/* step 2: get config data from config bin */
	ret = goodix_get_config_proc(cd);
	if (ret)
		ts_info("no valid ic config found");
	else
		ts_info("success get valid ic config");

upgrade:
	/* step 3: init fw struct add try do fw upgrade */
	ret = goodix_fw_update_init(cd);
	if (ret) {
		ts_err("failed init fw update module");
		goto err_out;
	}

	ts_info("update flag: 0x%X", update_flag);
	ret = goodix_do_fw_update(cd->ic_configs[CONFIG_TYPE_NORMAL],
			update_flag);
	if (ret)
		ts_err("failed do fw update");

	/* step 4: get fw version and ic_info
	 * at this step we believe that the ic is in normal mode,
	 * if the version info is invalid there must have some
	 * problem we cann't cover so exit init directly.
	 */
	ret = hw_ops->read_version(cd, &cd->fw_version);
	if (ret) {
		ts_err("invalid fw version, abort");
		goto uninit_fw;
	}
	ret = hw_ops->get_ic_info(cd, &cd->ic_info);
	if (ret) {
		ts_err("invalid ic info, abort");
		goto uninit_fw;
	}

	/* the recomend way to update ic config is throuth ISP,
	 * if not we will send config with interactive mode
	 */
	goodix_send_ic_config(cd, CONFIG_TYPE_NORMAL);

	/* init other resources */
	ret = goodix_ts_stage2_init(cd);
	if (ret) {
		ts_err("stage2 init failed");
		goto uninit_fw;
	}
	cd->init_stage = CORE_INIT_STAGE2;

#ifdef GOODIX_XIAOMI_TOUCHFEATURE
	/* modes userspace set while the firmware was loading */
	queue_work(cd->gesture_wq, &cd->gesture_work);
	if (cd->game_wq && goodix_game_mode_on())
		queue_work(cd->game_wq, &cd->game_work);
#endif

	return 0;

uninit_fw:
	goodix_fw_update_uninit();
err_out:
	ts_err("stage2 init failed");
	cd->init_stage = CORE_INIT_FAIL;
	for (i = 0; i < GOODIX_MAX_CONFIG_GROUP; i++) {
		kfree(cd->ic_configs[i]);
		cd->ic_configs[i] = NULL;
	}
	return ret;
}

static int goodix_start_later_init(struct goodix_ts_core *ts_core)
{
	struct task_struct *init_thrd;
	/* create and run update thread */
	init_thrd = kthread_run(goodix_later_init_thread,
				ts_core, "goodix_init_thread");
	if (IS_ERR_OR_NULL(init_thrd)) {
		ts_err("Failed to create update thread:%ld",
		       PTR_ERR(init_thrd));
		return -EFAULT;
	}
	return 0;
}

#ifdef GOODIX_XIAOMI_TOUCHFEATURE
static struct xiaomi_touch_interface xm_intf;

/* Enable gesture doze mode when double-tap, AOD, or FOD is active. */
static void goodix_set_gesture_work(struct work_struct *work)
{
	struct goodix_ts_core *core_data =
		container_of(work, struct goodix_ts_core, gesture_work);

	ts_debug("double:%d aod:%d fod:%d fod_icon:%d",
		 core_data->double_wakeup, core_data->aod_status,
		 core_data->fod_status, core_data->fod_icon_status);
	if (core_data->double_wakeup || core_data->aod_status ||
	    (core_data->fod_status > 0 && core_data->fod_status != 100))
		core_data->gesture_enabled |= (1 << 0);
	else
		core_data->gesture_enabled &= ~(1 << 0);

	ts_debug("set gesture_enabled:%d", core_data->gesture_enabled);
	goodix_gesture_enable(core_data->gesture_enabled);

	/*
	 * Already in gesture mode: give the IC the new tap switches now.
	 * goodix_modules.mutex orders this against the resume reset (and the
	 * gesture interrupt), so the command never lands on an awake IC.
	 */
	mutex_lock(&goodix_modules.mutex);
	if (atomic_read(&core_data->suspended) &&
	    core_data->work_status == TP_GESTURE && core_data->gesture_enabled)
		core_data->hw_ops->gesture(core_data, 0);
	mutex_unlock(&goodix_modules.mutex);
}

static void goodix_set_game_work(struct work_struct *work)
{
	struct goodix_ts_hw_ops *hw_ops = goodix_core_data->hw_ops;
	u8 data0 = 0, data1 = 0;
	u8 temp_value = 0;
	bool on = false;
	int ret = 0, i = 0;

	/* sleep or gesture mode: resume sends the modes again */
	if (goodix_core_data->work_status != TP_NORMAL ||
	    atomic_read(&goodix_core_data->suspended)) {
		ts_info("suspended, skip");
		return;
	}

	for (i = 0; i <= Touch_Panel_Orientation; i++) {
		switch (i) {
		case Touch_Game_Mode:
			temp_value = xm_intf.touch_mode[Touch_Game_Mode][SET_CUR_VALUE];
			on = !!temp_value;
			break;
		case Touch_UP_THRESHOLD:
			temp_value = xm_intf.touch_mode[Touch_UP_THRESHOLD][SET_CUR_VALUE];
			data0 &= 0xF8;
			data0 |= temp_value;
			break;
		case Touch_Tolerance:
			temp_value = xm_intf.touch_mode[Touch_Tolerance][SET_CUR_VALUE];
			data0 &= 0xC7;
			data0 |= (temp_value << 3);
			break;
		case Touch_Panel_Orientation:
			temp_value = xm_intf.touch_mode[Touch_Panel_Orientation][SET_CUR_VALUE];
			switch (temp_value) {
			case PANEL_ORIENTATION_DEGREE_90:
				temp_value = 1;
				break;
			case PANEL_ORIENTATION_DEGREE_270:
				temp_value = 2;
				break;
			default:
				temp_value = 0;
				break;
			}

			data0 &= 0x3F;
			data0 |= (temp_value << 6);
			break;
		case Touch_Aim_Sensitivity:
			temp_value = xm_intf.touch_mode[Touch_Aim_Sensitivity][SET_CUR_VALUE];
			data1 &= 0xC7;
			data1 |= (temp_value << 3);
			break;
		case Touch_Tap_Stability:
			temp_value = xm_intf.touch_mode[Touch_Tap_Stability][SET_CUR_VALUE];
			data1 &= 0xF8;
			data1 |= temp_value;
			break;
		case Touch_Edge_Filter:
			temp_value = xm_intf.touch_mode[Touch_Edge_Filter][SET_CUR_VALUE];
			data1 &= 0x3F;
			data1 |= (temp_value << 6);
			break;
		default:
			break;
		}
	}

	ret = hw_ops->game(goodix_core_data, data0, data1, !!on);
	if (ret < 0)
		ts_err("send game mode fail");
}

static bool goodix_game_mode_on(void)
{
	return !!xm_intf.touch_mode[Touch_Game_Mode][SET_CUR_VALUE];
}

/* the modes the 5.4 driver keeps as driver state, not as IC parameters */
static bool goodix_set_state_mode(int gtp_mode, int gtp_value, bool ready)
{
	struct goodix_ts_core *cd = goodix_core_data;

	switch (gtp_mode) {
	case Touch_Doubletap_Mode:
		cd->double_wakeup = gtp_value;
		break;
	case Touch_Aod_Enable:
		cd->aod_status = gtp_value;
		break;
	case Touch_Fod_Enable:
		cd->fod_status = gtp_value;
		break;
	case Touch_FodIcon_Enable:
		cd->fod_icon_status = gtp_value;
		break;
	case Touch_Nonui_Mode:
		cd->nonui_status = gtp_value;
		break;
	default:
		return false;
	}

	ts_info("mode %d value [%d]", gtp_mode, gtp_value);
	/* stock reads these back as 0; report the value that was set */
	xm_intf.touch_mode[gtp_mode][SET_CUR_VALUE] = gtp_value;
	xm_intf.touch_mode[gtp_mode][GET_CUR_VALUE] = gtp_value;
	if (ready)
		queue_work(cd->gesture_wq, &cd->gesture_work);
	return true;
}

static int goodix_set_cur_value(int gtp_mode, int gtp_value)
{
	bool ready;

	ts_info("mode:%d, value:%d", gtp_mode, gtp_value);
	if (!goodix_core_data)
		return 0;

	if (gtp_mode < 0 || gtp_mode >= Touch_Mode_NUM) {
		ts_err("gtp mode is error:%d", gtp_mode);
		return -EINVAL;
	}

	/*
	 * The 5.4 driver dropped modes set before the firmware was up; keep
	 * them, the later init thread applies them once it is.
	 */
	ready = goodix_core_data->init_stage == CORE_INIT_STAGE2;
	if (!ready)
		ts_info("initialization not completed, applied later");

	if (gtp_value >= 0 && goodix_set_state_mode(gtp_mode, gtp_value, ready))
		return 0;

	xm_intf.touch_mode[gtp_mode][SET_CUR_VALUE] = gtp_value;

	if (xm_intf.touch_mode[gtp_mode][SET_CUR_VALUE] >
			xm_intf.touch_mode[gtp_mode][GET_MAX_VALUE]) {
		xm_intf.touch_mode[gtp_mode][SET_CUR_VALUE] =
			xm_intf.touch_mode[gtp_mode][GET_MAX_VALUE];
	} else if (xm_intf.touch_mode[gtp_mode][SET_CUR_VALUE] <
			xm_intf.touch_mode[gtp_mode][GET_MIN_VALUE]) {
		xm_intf.touch_mode[gtp_mode][SET_CUR_VALUE] =
			xm_intf.touch_mode[gtp_mode][GET_MIN_VALUE];
	}

	xm_intf.touch_mode[gtp_mode][GET_CUR_VALUE] =
		xm_intf.touch_mode[gtp_mode][SET_CUR_VALUE];
	/* power state and the rest need no game command */
	if (ready && gtp_mode <= Touch_Panel_Orientation)
		queue_work(goodix_core_data->game_wq, &goodix_core_data->game_work);

	return 0;
}

static int goodix_get_mode_value(int mode, int value_type)
{
	int value = -1;

	if (mode < Touch_Mode_NUM && mode >= 0 &&
	    value_type >= 0 && value_type < VALUE_TYPE_SIZE)
		value = xm_intf.touch_mode[mode][value_type];
	else
		ts_err("don't support");

	return value;
}

static int goodix_get_mode_all(int mode, int *value)
{
	if (mode < Touch_Mode_NUM && mode >= 0) {
		value[0] = xm_intf.touch_mode[mode][GET_CUR_VALUE];
		value[1] = xm_intf.touch_mode[mode][GET_DEF_VALUE];
		value[2] = xm_intf.touch_mode[mode][GET_MIN_VALUE];
		value[3] = xm_intf.touch_mode[mode][GET_MAX_VALUE];
		ts_info("mode: %d, value: %d: %d: %d: %d", mode, value[0], value[1], value[2], value[3]);
	} else {
		ts_err("don't support");
	}

	return 0;
}

static int goodix_reset_mode(int mode)
{
	int i = 0;

	ts_info("mode:%d", mode);
	if (!goodix_core_data || !goodix_core_data->game_wq ||
	    goodix_core_data->init_stage != CORE_INIT_STAGE2)
		return 0;

	if (mode < Touch_Mode_NUM && mode > 0) {
		xm_intf.touch_mode[mode][SET_CUR_VALUE] =
			xm_intf.touch_mode[mode][GET_DEF_VALUE];
		queue_work(goodix_core_data->game_wq, &goodix_core_data->game_work);
	} else if (mode == 0) {
		for (i = 0; i <= Touch_Panel_Orientation; i++) {
			/* the orientation follows the screen, keep it */
			if (i == Touch_Panel_Orientation)
				continue;
			xm_intf.touch_mode[i][SET_CUR_VALUE] =
				xm_intf.touch_mode[i][GET_DEF_VALUE];
			xm_intf.touch_mode[i][GET_CUR_VALUE] =
				xm_intf.touch_mode[i][SET_CUR_VALUE];
		}
		queue_work(goodix_core_data->game_wq, &goodix_core_data->game_work);
	} else {
		ts_err("don't support");
	}

	return 0;
}

static void goodix_set_mode_range(int mode, int max, int min, int def)
{
	xm_intf.touch_mode[mode][GET_MAX_VALUE] = max;
	xm_intf.touch_mode[mode][GET_MIN_VALUE] = min;
	xm_intf.touch_mode[mode][GET_DEF_VALUE] = def;
	xm_intf.touch_mode[mode][SET_CUR_VALUE] = def;
	xm_intf.touch_mode[mode][GET_CUR_VALUE] = def;
}

/* default/min/max of each mode, the values of taoyao's 5.4 driver */
static void goodix_init_touchmode_data(void)
{
	int i;

	/*                                  max min def */
	goodix_set_mode_range(Touch_Game_Mode,		1, 0, 0);
	goodix_set_mode_range(Touch_Active_MODE,	1, 0, 0);
	goodix_set_mode_range(Touch_UP_THRESHOLD,	4, 0, 0);	/* tap sensitivity */
	goodix_set_mode_range(Touch_Tolerance,		4, 0, 0);	/* latency */
	goodix_set_mode_range(Touch_Aim_Sensitivity,	4, 0, 0);
	goodix_set_mode_range(Touch_Tap_Stability,	4, 0, 0);
	goodix_set_mode_range(Touch_Edge_Filter,	3, 0, 2);
	goodix_set_mode_range(Touch_Panel_Orientation,	3, 0, 0);

	for (i = 0; i < Touch_Mode_NUM; i++)
		ts_debug("mode:%d, set cur:%d, get cur:%d, def:%d min:%d max:%d",
			 i, xm_intf.touch_mode[i][SET_CUR_VALUE],
			 xm_intf.touch_mode[i][GET_CUR_VALUE],
			 xm_intf.touch_mode[i][GET_DEF_VALUE],
			 xm_intf.touch_mode[i][GET_MIN_VALUE],
			 xm_intf.touch_mode[i][GET_MAX_VALUE]);
}

static u8 goodix_panel_vendor_read(void)
{
	if (!goodix_core_data)
		return 0;
	return goodix_core_data->lockdown_info[0];
}

static u8 goodix_panel_display_read(void)
{
	if (!goodix_core_data)
		return 0;
	return goodix_core_data->lockdown_info[1];
}

static u8 goodix_panel_color_read(void)
{
	if (!goodix_core_data)
		return 0;
	return goodix_core_data->lockdown_info[2];
}

static char goodix_touch_vendor_read(void)
{
	return '2';
}

static int goodix_palm_sensor_write(int value)
{
	struct goodix_ts_hw_ops *hw_ops;
	int ret = 0;

	ts_info("palm sensor value : %d", value);
	if (!goodix_core_data) {
		ts_err("goodix core data os NULL");
		return -EINVAL;
	}
	hw_ops = goodix_core_data->hw_ops;

	goodix_core_data->palm_status = value;
	if (goodix_core_data->init_stage == CORE_INIT_STAGE2 &&
	    goodix_core_data->work_status == TP_NORMAL)
		ret = hw_ops->palm_on(goodix_core_data, !!value);

	return ret;
}

/* Switch touch report rate between 480 Hz (on) and 240 Hz (off). */
static int goodix_bump_sample_rate(int on)
{
	struct goodix_ts_core *cd = goodix_core_data;

	if (!cd || cd->init_stage != CORE_INIT_STAGE2)
		return -ENODEV;

	cd->report_rate = on ? 480 : 240;
	/* resume sends it again after the reset */
	if (cd->work_status == TP_SLEEP || atomic_read(&cd->suspended))
		return 0;

	return cd->hw_ops->switch_report_rate(cd, !!on);
}

static int goodix_get_super_resolution_factor(void)
{
	return goodix_core_data ? goodix_core_data->resolution_factor : 1;
}
#endif

/* /proc/tp_lockdown_info, as stock: the 8 lockdown bytes */
static ssize_t goodix_lockdown_info_read(struct file *file, char __user *buf,
					 size_t count, loff_t *pos)
{
	struct goodix_ts_core *cd = goodix_core_data;
	char tmp[64];
	int cnt;

	if (!cd)
		return 0;

	cnt = scnprintf(tmp, sizeof(tmp),
			"0x%02x,0x%02x,0x%02x,0x%02x,0x%02x,0x%02x,0x%02x,0x%02x\n",
			cd->lockdown_info[0], cd->lockdown_info[1],
			cd->lockdown_info[2], cd->lockdown_info[3],
			cd->lockdown_info[4], cd->lockdown_info[5],
			cd->lockdown_info[6], cd->lockdown_info[7]);

	return simple_read_from_buffer(buf, count, pos, tmp, cnt);
}

static const struct proc_ops goodix_lockdown_info_ops = {
	.proc_read = goodix_lockdown_info_read,
	.proc_lseek = default_llseek,
};

/* /proc/tp_fw_version, as stock: patch pid/vid and config version */
static ssize_t goodix_fw_version_info_read(struct file *file, char __user *buf,
					   size_t count, loff_t *pos)
{
	struct goodix_ts_core *cd = goodix_core_data;
	struct goodix_fw_version chip_ver;
	char k_buf[100];
	int cnt = 0;

	if (!cd || !cd->hw_ops)
		return 0;
	/* the whole text is produced by the first read */
	if (*pos != 0)
		return 0;
	if (cd->init_stage != CORE_INIT_STAGE2)
		return -ENODEV;

	if (cd->hw_ops->read_version &&
	    !cd->hw_ops->read_version(cd, &chip_ver))
		cnt += scnprintf(k_buf + cnt, sizeof(k_buf) - cnt,
				 "patch_pid:%.*s\npatch_vid:%02x%02x%02x%02x\n",
				 (int)sizeof(chip_ver.patch_pid),
				 chip_ver.patch_pid,
				 chip_ver.patch_vid[0], chip_ver.patch_vid[1],
				 chip_ver.patch_vid[2], chip_ver.patch_vid[3]);

	if (cd->hw_ops->get_ic_info &&
	    !cd->hw_ops->get_ic_info(cd, &cd->ic_info))
		cnt += scnprintf(k_buf + cnt, sizeof(k_buf) - cnt,
				 "config_version:%x\n",
				 cd->ic_info.version.config_version);

	return simple_read_from_buffer(buf, count, pos, k_buf, cnt);
}

static const struct proc_ops goodix_fw_version_info_ops = {
	.proc_read = goodix_fw_version_info_read,
	.proc_lseek = default_llseek,
};

/*
 * /proc/tp_selftest, as stock: write "short"/"open" (the inspect test with
 * the limits in goodix_test_limits_*.csv) or "i2c" (bus check), read the
 * result: 0 invalid, 1 fail, 2 pass.
 */
static ssize_t goodix_selftest_read(struct file *file, char __user *buf,
				    size_t count, loff_t *pos)
{
	char tmp[8];
	int cnt;

	if (!goodix_core_data)
		return 0;

	cnt = scnprintf(tmp, sizeof(tmp), "%d\n", goodix_core_data->result_type);
	return simple_read_from_buffer(buf, count, pos, tmp, cnt);
}

static int goodix_short_open_test(void)
{
	struct ts_rawdata_info *info = NULL;
	int test_result;

	info = kzalloc(sizeof(*info), GFP_KERNEL);
	if (!info)
		return GTP_RESULT_INVALID;

	if (goodix_get_rawdata(&goodix_core_data->pdev->dev, info)) {
		ts_err("Factory_test FAIL");
		test_result = GTP_RESULT_INVALID;
		goto exit;
	}

	/* result text starts with "[PASS]" or "[FAIL]" */
	if (info->result[1] == 'P') {
		ts_info("test PASS!");
		test_result = GTP_RESULT_PASS;
	} else {
		ts_err("test FAILED!");
		test_result = GTP_RESULT_FAIL;
	}

exit:
	ts_info("resultInfo: %s", info->result);
	kfree(info);
	return test_result;
}

static ssize_t goodix_selftest_write(struct file *file, const char __user *buf,
				     size_t count, loff_t *pos)
{
	struct goodix_ts_core *cd = goodix_core_data;
	struct goodix_fw_version chip_ver;
	int retval = GTP_RESULT_INVALID;
	char tmp[8] = { 0 };

	if (!cd)
		return -ENODEV;
	if (copy_from_user(tmp, buf, min(count, sizeof(tmp) - 1)))
		return -EFAULT;
	if (cd->init_stage != CORE_INIT_STAGE2)
		return -ENODEV;

	mutex_lock(&cd->selftest_mutex);
	if (!strncmp("short", tmp, 5) || !strncmp("open", tmp, 4)) {
		retval = goodix_short_open_test();
	} else if (!strncmp("i2c", tmp, 3)) {
		if (!cd->hw_ops->read_version(cd, &chip_ver) &&
		    chip_ver.sensor_id == 255)
			retval = GTP_RESULT_PASS;
		else
			retval = GTP_RESULT_FAIL;
	}
	cd->result_type = retval;
	mutex_unlock(&cd->selftest_mutex);

	return count;
}

static const struct proc_ops goodix_selftest_ops = {
	.proc_read = goodix_selftest_read,
	.proc_write = goodix_selftest_write,
	.proc_lseek = default_llseek,
};

static void goodix_ts_xiaomi_procfs_init(struct goodix_ts_core *cd)
{
	cd->tp_lockdown_info_proc = proc_create("tp_lockdown_info", 0664,
						NULL, &goodix_lockdown_info_ops);
	cd->tp_fw_version_proc = proc_create("tp_fw_version", 0664,
					     NULL, &goodix_fw_version_info_ops);
	cd->tp_selftest_proc = proc_create("tp_selftest", 0664,
					   NULL, &goodix_selftest_ops);
	if (!cd->tp_lockdown_info_proc || !cd->tp_fw_version_proc ||
	    !cd->tp_selftest_proc)
		ts_err("failed to create the tp_* proc entries");
}

static void goodix_ts_xiaomi_procfs_exit(struct goodix_ts_core *cd)
{
	proc_remove(cd->tp_selftest_proc);
	proc_remove(cd->tp_fw_version_proc);
	proc_remove(cd->tp_lockdown_info_proc);
	cd->tp_selftest_proc = NULL;
	cd->tp_fw_version_proc = NULL;
	cd->tp_lockdown_info_proc = NULL;
}

/*
 * /sys/class/touch/tp_dev/fod_test (stock): simulate a press on the FOD
 * area (X 5400, Y 21490 in panel coordinates), with local HBM and
 * fod_press_status.
 */
static ssize_t goodix_ts_fod_test_show(struct device *dev,
				       struct device_attribute *attr, char *buf)
{
	struct goodix_ts_core *info = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", info->fod_test_value);
}

static ssize_t goodix_ts_fod_test_store(struct device *dev,
					struct device_attribute *attr,
					const char *buf, size_t count)
{
	struct goodix_ts_core *info = dev_get_drvdata(dev);
	struct input_dev *input_dev = info->input_dev;
	int value = 0;

	if (kstrtoint(buf, 10, &value))
		return -EINVAL;
	if (!input_dev)
		return -ENODEV;

	ts_info("fod_test: %d", value);
	info->fod_test_value = value;
	mutex_lock(&input_dev->mutex);
	if (value) {
		input_report_key(input_dev, BTN_INFO, 1);
		input_sync(input_dev);
		input_mt_slot(input_dev, 0);
		input_mt_report_slot_state(input_dev, MT_TOOL_FINGER, 1);
		input_report_key(input_dev, BTN_TOUCH, 1);
		input_report_key(input_dev, BTN_TOOL_FINGER, 1);
		input_report_abs(input_dev, ABS_MT_POSITION_X, 5400);
		input_report_abs(input_dev, ABS_MT_POSITION_Y, 21490);
		input_sync(input_dev);
	} else {
		input_mt_slot(input_dev, 0);
		input_mt_report_slot_state(input_dev, MT_TOOL_FINGER, 0);
		input_report_key(input_dev, BTN_TOUCH, 0);
		input_report_key(input_dev, BTN_TOOL_FINGER, 0);
		input_report_key(input_dev, BTN_INFO, 0);
		input_sync(input_dev);
	}
	mutex_unlock(&input_dev->mutex);
	xiaomi_touch_fod_press(!!value);

	return count;
}

/*
 * /sys/class/touch/tp_dev/fod_status: the stock vendor init chowns it for
 * the touchfeature HAL (Xiaomi's taoyao kernel never created it); same
 * meaning as Touch_Fod_Enable.
 */
static ssize_t goodix_ts_fod_status_show(struct device *dev,
					 struct device_attribute *attr, char *buf)
{
	struct goodix_ts_core *info = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", info->fod_status);
}

static ssize_t goodix_ts_fod_status_store(struct device *dev,
					  struct device_attribute *attr,
					  const char *buf, size_t count)
{
	struct goodix_ts_core *info = dev_get_drvdata(dev);
	int value;

	if (kstrtoint(buf, 10, &value))
		return -EINVAL;

	info->fod_status = value;
	/* before that, the later init thread applies it */
	if (info->init_stage == CORE_INIT_STAGE2)
		queue_work(info->gesture_wq, &info->gesture_work);

	return count;
}

static struct device_attribute dev_attr_tp_fod_test =
	__ATTR(fod_test, 0664, goodix_ts_fod_test_show, goodix_ts_fod_test_store);
static struct device_attribute dev_attr_tp_fod_status =
	__ATTR(fod_status, 0664, goodix_ts_fod_status_show,
	       goodix_ts_fod_status_store);

static struct attribute *goodix_tp_dev_attrs[] = {
	&dev_attr_tp_fod_test.attr,
	&dev_attr_tp_fod_status.attr,
	NULL,
};

static const struct attribute_group goodix_tp_dev_group = {
	.attrs = goodix_tp_dev_attrs,
};

static const struct attribute_group *goodix_tp_dev_groups[] = {
	&goodix_tp_dev_group,
	NULL,
};

#ifdef CONFIG_DRM_PANEL
static int goodix_check_dt(struct device_node *np)
{
	int i;
	int count;
	struct device_node *node;
	struct drm_panel *panel;

	count = of_count_phandle_with_args(np, "qcom,display-panels", NULL);
	if (count <= 0)
		return 0;

	for (i = 0; i < count; i++) {
		node = of_parse_phandle(np, "qcom,display-panels", i);
		panel = of_drm_find_panel(node);
		of_node_put(node);
		if (!IS_ERR(panel)) {
			active_panel = panel;
			return 0;
		}
	}

	return PTR_ERR(panel);
}
#endif

/**
 * goodix_ts_probe - called by kernel when Goodix touch
 *  platform driver is added.
 */
static int goodix_ts_probe(struct platform_device *pdev)
{
	struct goodix_ts_core *core_data = NULL;
	struct goodix_bus_interface *bus_interface;
	int ret;

	ts_info("IN");

	bus_interface = pdev->dev.platform_data;
	if (!bus_interface) {
		ts_err("Invalid touch device");
		core_module_prob_sate = CORE_MODULE_PROB_FAILED;
		return -ENODEV;
	}

#ifdef CONFIG_DRM_PANEL
	ret = goodix_check_dt(bus_interface->dev->of_node);
	if (ret)
		return (ret == -EPROBE_DEFER) ? ret : -ENODEV;
#endif

	core_data = devm_kzalloc(&pdev->dev,
			sizeof(struct goodix_ts_core), GFP_KERNEL);
	if (!core_data) {
		core_module_prob_sate = CORE_MODULE_PROB_FAILED;
		return -ENOMEM;
	}
	goodix_core_data = core_data;

	if (IS_ENABLED(CONFIG_OF) && bus_interface->dev->of_node) {
		/* parse devicetree property */
		ret = goodix_parse_dt(bus_interface->dev->of_node,
					&core_data->board_data);
		if (ret) {
			ts_err("failed parse device info form dts, %d", ret);
			return ret;
		}
	} else {
		ts_err("no valid device tree node found");
		return -ENODEV;
	}

	core_data->hw_ops = goodix_get_hw_ops();
	if (!core_data->hw_ops) {
		ts_err("hw ops is NULL");
		core_module_prob_sate = CORE_MODULE_PROB_FAILED;
		return -EINVAL;
	}
	goodix_core_module_init();
	/* touch core layer is a platform driver */
	core_data->pdev = pdev;
	core_data->bus = bus_interface;
	platform_set_drvdata(pdev, core_data);

	/* get GPIO resource */
	ret = goodix_ts_gpio_setup(core_data);
	if (ret) {
		ts_err("failed init gpio");
		goto err_out;
	}

	ret = goodix_ts_power_init(core_data);
	if (ret) {
		ts_err("failed init power");
		goto err_out;
	}

	ret = goodix_ts_power_on(core_data);
	if (ret) {
		ts_err("failed power on");
		goto err_out;
	}

	/* generic notifier callback */
	core_data->ts_notifier.notifier_call = goodix_generic_noti_callback;
	goodix_ts_register_notifier(&core_data->ts_notifier);

	/* debug node init */
	goodix_tools_init();

	/* state the later init thread and the interrupt rely on */
	init_completion(&core_data->pm_resume_completion);
	mutex_init(&core_data->selftest_mutex);
	mutex_init(&core_data->irq_wake_lock);
	core_data->tp_pm_suspend = false;
	core_data->charger_status = -1;
	core_data->report_rate = 240;
	/* -1: the fingerprint HAL has not set Touch_Fod_Enable yet */
	core_data->fod_status = -1;
	core_data->suspend_state = XIAOMI_TOUCH_SUSPEND;
	core_data->gesture_cmd_two_bytes = of_property_read_bool(
			bus_interface->dev->of_node, "goodix,two-byte-gesture-cmd");
	if (of_property_read_u32(bus_interface->dev->of_node,
				 "goodix,super-resolution-factor",
				 &core_data->resolution_factor) ||
	    core_data->resolution_factor < 1)
		core_data->resolution_factor = 1;

#ifdef GOODIX_XIAOMI_TOUCHFEATURE
	core_data->game_wq = alloc_workqueue("gtp-game-queue",
				WQ_UNBOUND | WQ_HIGHPRI, 1);
	if (!core_data->game_wq) {
		ts_err("goodix cannot create game work thread");
		ret = -ENOMEM;
		goto err_power_off;
	}
	INIT_WORK(&core_data->game_work, goodix_set_game_work);
	memset(&xm_intf, 0x00, sizeof(struct xiaomi_touch_interface));
	xm_intf.setModeValue = goodix_set_cur_value;
	xm_intf.getModeValue = goodix_get_mode_value;
	xm_intf.resetMode = goodix_reset_mode;
	xm_intf.getModeAll = goodix_get_mode_all;
	xm_intf.panel_display_read = goodix_panel_display_read;
	xm_intf.panel_vendor_read = goodix_panel_vendor_read;
	xm_intf.panel_color_read = goodix_panel_color_read;
	xm_intf.touch_vendor_read = goodix_touch_vendor_read;
	xm_intf.palm_sensor_write = goodix_palm_sensor_write;
	xm_intf.bump_sample_rate = goodix_bump_sample_rate;
	if (core_data->resolution_factor > 1)
		xm_intf.get_touch_super_resolution_factor =
			goodix_get_super_resolution_factor;

	goodix_init_touchmode_data();
	ret = xiaomitouch_register_modedata(0, &xm_intf);
	if (ret)
		ts_err("xiaomi_touch not ready, touch modes unavailable: %d", ret);

	/* /sys/class/touch/tp_dev (devt 0x38 as stock) */
	core_data->goodix_tp_class = get_xiaomi_touch_class();
	if (core_data->goodix_tp_class) {
		core_data->goodix_touch_dev = device_create_with_groups(
				core_data->goodix_tp_class, NULL, 0x38,
				core_data, goodix_tp_dev_groups, "tp_dev");
		if (IS_ERR(core_data->goodix_touch_dev)) {
			ts_err("Failed to create tp_dev: %ld",
			       PTR_ERR(core_data->goodix_touch_dev));
			core_data->goodix_touch_dev = NULL;
		}
	} else {
		ts_err("no touch class, tp_dev not created");
	}
#endif

	/* /proc/tp_lockdown_info, tp_fw_version, tp_selftest */
	goodix_ts_xiaomi_procfs_init(core_data);

	device_init_wakeup(&pdev->dev, 1);
	device_init_wakeup(core_data->bus->dev, 1);

	core_data->init_stage = CORE_INIT_STAGE1;
	goodix_modules.core_data = core_data;
	core_module_prob_sate = CORE_MODULE_PROB_SUCCESS;

	/* Try start a thread to get config-bin info */
	goodix_start_later_init(core_data);

	ts_info("goodix_ts_core probe success");
	return 0;

#ifdef GOODIX_XIAOMI_TOUCHFEATURE
err_power_off:
	goodix_tools_exit();
	goodix_ts_unregister_notifier(&core_data->ts_notifier);
	goodix_ts_power_off(core_data);
#endif
err_out:
	core_data->init_stage = CORE_INIT_FAIL;
	core_module_prob_sate = CORE_MODULE_PROB_FAILED;
	ts_err("goodix_ts_core failed, ret:%d", ret);
	return ret;
}

static void goodix_ts_remove(struct platform_device *pdev)
{
	struct goodix_ts_core *core_data = platform_get_drvdata(pdev);
	struct goodix_ts_hw_ops *hw_ops = core_data->hw_ops;
	struct goodix_ts_esd *ts_esd = &core_data->ts_esd;

	goodix_ts_xiaomi_procfs_exit(core_data);
	if (core_data->goodix_touch_dev) {
		device_destroy(core_data->goodix_tp_class, 0x38);
		core_data->goodix_touch_dev = NULL;
	}

	if (core_data->init_stage >= CORE_INIT_STAGE2) {
		hw_ops->irq_enable(core_data, false);
		cancel_delayed_work_sync(&core_data->pm_qos_work);
		if (dev_pm_qos_request_active(&core_data->pm_qos_req))
			dev_pm_qos_remove_request(&core_data->pm_qos_req);
		goodix_ts_irq_wake(core_data, false);
		inspect_module_exit();
		gesture_module_exit();

		core_module_prob_sate = CORE_MODULE_REMOVED;
		if (atomic_read(&core_data->ts_esd.esd_on))
			goodix_ts_esd_off(core_data);

		goodix_ts_procfs_exit(core_data);
		goodix_ts_sysfs_exit(core_data);

		goodix_ts_unregister_notifier(&ts_esd->esd_notifier);
		power_supply_unreg_notifier(&core_data->charger_notifier);
#ifdef CONFIG_DRM_PANEL
		if (core_data->notifier_cookie)
			panel_event_notifier_unregister(core_data->notifier_cookie);
#endif
		goodix_ts_pen_dev_remove(core_data);
		goodix_ts_input_dev_remove(core_data);

		goodix_fw_update_uninit();
		goodix_ts_wq_exit(core_data);
	}

	if (core_data->game_wq)
		destroy_workqueue(core_data->game_wq);
	goodix_tools_exit();
	goodix_ts_unregister_notifier(&core_data->ts_notifier);
	goodix_ts_power_off(core_data);
}

#if IS_ENABLED(CONFIG_PM)
static const struct dev_pm_ops dev_pm_ops = {
	.suspend = goodix_ts_pm_suspend,
	.resume = goodix_ts_pm_resume,
};
#endif

static const struct platform_device_id ts_core_ids[] = {
	{.name = GOODIX_CORE_DRIVER_NAME},
	{}
};
MODULE_DEVICE_TABLE(platform, ts_core_ids);

static struct platform_driver goodix_ts_driver = {
	.driver = {
		.name = GOODIX_CORE_DRIVER_NAME,
		.owner = THIS_MODULE,
#if IS_ENABLED(CONFIG_PM)
		.pm = &dev_pm_ops,
#endif
	},
	.probe = goodix_ts_probe,
	.remove = goodix_ts_remove,
	.id_table = ts_core_ids,
};

static int __init goodix_ts_core_init(void)
{
	int ret;

	ts_info("Core layer init:%s", GOODIX_DRIVER_VERSION);
	ret = goodix_spi_bus_init();
	if (ret) {
		ts_err("failed add bus driver");
		return ret;
	}
	return platform_driver_register(&goodix_ts_driver);
}

static void __exit goodix_ts_core_exit(void)
{
	ts_info("Core layer exit");
	platform_driver_unregister(&goodix_ts_driver);
	goodix_spi_bus_exit();
}

late_initcall(goodix_ts_core_init);
module_exit(goodix_ts_core_exit);

MODULE_DESCRIPTION("Goodix Touchscreen Core Module");
MODULE_AUTHOR("Goodix, Inc.");
MODULE_LICENSE("GPL v2");
