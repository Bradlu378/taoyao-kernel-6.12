// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 *
 * /sys/hwconf of Xiaomi's msm-5.4 msm_drm.ko (mi_hwconf_manager.c):
 *  - hw_mon: a two level "component" : { "key" : "value" } list, printed
 *    in the stock JSON-like layout. The display registers the panel usage
 *    counts here (mi_dsi_panel_count.c), as the stock module does.
 *  - hw_info: the encrypted hardware info node; stock compiled its
 *    contents out and only keeps the key that is written to it, so it
 *    reads back empty here too.
 * Unlike 5.4 the item list is locked, and allocation failures are
 * reported to the caller.
 */

#define pr_fmt(fmt) "mi_hwconf:[%s:%d] " fmt, __func__, __LINE__

#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>

#include "mi_hwconf_manager.h"

#define HW_ITEM_MAX_LEN		256
#define HWCONF_KEY_LEN		32

struct hw_item {
	struct hw_item *next;
	struct hw_item *child;
	char name[HW_ITEM_MAX_LEN];
	char value[HW_ITEM_MAX_LEN];
};

struct hw_info_manager {
	struct hw_item *hw_monitor;
	struct kobject *hwconf_kobj;
	char crypto_key[HWCONF_KEY_LEN];
};

static struct hw_info_manager *info_manager;
/* protects info_manager and the item lists */
static DEFINE_MUTEX(hwconf_lock);

static RAW_NOTIFIER_HEAD(hw_mon_notifier_list);
static DEFINE_MUTEX(hw_mon_notifier_lock);

static void hw_item_free(struct hw_item *item)
{
	struct hw_item *next;

	while (item) {
		next = item->next;
		hw_item_free(item->child);
		kfree(item);
		item = next;
	}
}

static struct hw_item *hw_item_get_child(struct hw_item *root, const char *name)
{
	struct hw_item *item = root->child;

	while (item && strncmp(item->name, name, HW_ITEM_MAX_LEN))
		item = item->next;

	return item;
}

/* Append child item in registration order */
static int hw_item_add_child(struct hw_item *root, const char *name,
		const char *value)
{
	struct hw_item *item, *last;

	item = kzalloc(sizeof(*item), GFP_KERNEL);
	if (!item)
		return -ENOMEM;

	if (name)
		strscpy(item->name, name, sizeof(item->name));
	if (value)
		strscpy(item->value, value, sizeof(item->value));

	if (!root->child) {
		root->child = item;
	} else {
		for (last = root->child; last->next; last = last->next)
			;
		last->next = item;
	}

	return 0;
}

static void hw_item_remove(struct hw_item *root, const char *name)
{
	struct hw_item **link = &root->child;
	struct hw_item *item;

	for (item = *link; item; link = &item->next, item = *link) {
		if (!strncmp(item->name, name, HW_ITEM_MAX_LEN)) {
			*link = item->next;
			item->next = NULL;
			hw_item_free(item);
			return;
		}
	}
}

/* the component, as a list of items, needs hwconf_lock */
static struct hw_item *hw_mon_component(const char *component_name)
{
	if (!info_manager || !info_manager->hw_monitor || !component_name)
		return NULL;

	return hw_item_get_child(info_manager->hw_monitor, component_name);
}

/* hardware component info: not kept by 5.4 either */
int add_hw_component_info(const char *component_name, const char *key,
		const char *value)
{
	return 0;
}
EXPORT_SYMBOL(add_hw_component_info);

int register_hw_component_info(const char *component_name)
{
	return 0;
}
EXPORT_SYMBOL(register_hw_component_info);

int unregister_hw_component_info(const char *component_name)
{
	return 0;
}
EXPORT_SYMBOL(unregister_hw_component_info);

int update_hw_monitor_info(const char *component_name, const char *mon_key,
		const char *mon_value)
{
	struct hw_item *component, *child;
	int ret = -EINVAL;

	if (!mon_key)
		return -EINVAL;

	mutex_lock(&hwconf_lock);
	component = hw_mon_component(component_name);
	child = component ? hw_item_get_child(component, mon_key) : NULL;
	if (child) {
		memset(child->value, 0, sizeof(child->value));
		if (mon_value)
			strscpy(child->value, mon_value, sizeof(child->value));
		ret = 0;
	}
	mutex_unlock(&hwconf_lock);

	return ret;
}
EXPORT_SYMBOL(update_hw_monitor_info);

int add_hw_monitor_info(const char *component_name, const char *mon_key,
		const char *mon_value)
{
	struct hw_item *component;
	int ret = -EINVAL;

	if (!mon_key)
		return -EINVAL;

	mutex_lock(&hwconf_lock);
	component = hw_mon_component(component_name);
	if (component && !hw_item_get_child(component, mon_key))
		ret = hw_item_add_child(component, mon_key, mon_value);
	mutex_unlock(&hwconf_lock);

	return ret;
}
EXPORT_SYMBOL(add_hw_monitor_info);

int register_hw_monitor_info(const char *component_name)
{
	int ret = -EINVAL;

	if (!component_name)
		return -EINVAL;

	mutex_lock(&hwconf_lock);
	if (info_manager && info_manager->hw_monitor &&
	    !hw_mon_component(component_name))
		ret = hw_item_add_child(info_manager->hw_monitor,
				component_name, NULL);
	mutex_unlock(&hwconf_lock);

	return ret;
}
EXPORT_SYMBOL(register_hw_monitor_info);

int unregister_hw_monitor_info(const char *component_name)
{
	int ret = -EINVAL;

	if (!component_name)
		return -EINVAL;

	mutex_lock(&hwconf_lock);
	if (hw_mon_component(component_name)) {
		hw_item_remove(info_manager->hw_monitor, component_name);
		ret = 0;
	}
	mutex_unlock(&hwconf_lock);

	return ret;
}
EXPORT_SYMBOL(unregister_hw_monitor_info);

struct hw_item_printer {
	char *buf;
	size_t size;
	size_t len;
};

static void hw_item_emit(struct hw_item_printer *p, const char *str)
{
	p->len += scnprintf(p->buf + p->len, p->size - p->len, "%s", str);
}

static void hw_item_indent(struct hw_item_printer *p, int ident)
{
	int i;

	for (i = 0; i < ident * 4; i++)
		hw_item_emit(p, " ");
}

/* the layout of 5.4's hw_item_print() */
static void hw_item_print(struct hw_item_printer *p, struct hw_item *item,
		int ident)
{
	struct hw_item *next;
	bool named;

	if (ident == 0)
		hw_item_emit(p, "{\n");

	for (; item; item = next) {
		next = item->next;
		named = item->name[0] != '\0';

		if (item->child) {
			if (named) {
				hw_item_indent(p, ident + 1);
				hw_item_emit(p, "\"");
				hw_item_emit(p, item->name);
				hw_item_emit(p, "\" : {\n");
			}

			hw_item_print(p, item->child, named ? ident + 2 : ident + 1);

			if (named) {
				hw_item_indent(p, ident + 1);
				hw_item_emit(p, next ? "},\n" : "}\n");
			}
		} else {
			hw_item_indent(p, ident + 1);
			hw_item_emit(p, "\"");
			hw_item_emit(p, item->name);
			hw_item_emit(p, "\" : ");
			if (item->value[0]) {
				hw_item_emit(p, "\"");
				hw_item_emit(p, item->value);
				hw_item_emit(p, next ? "\"," : "\"");
			}
			hw_item_emit(p, "\n");
		}
	}

	if (ident == 0)
		hw_item_emit(p, "}\n");
}

static ssize_t hw_info_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	/* the encrypted dump is compiled out of the stock module as well */
	return 0;
}

static ssize_t hw_info_store(struct kobject *kobj, struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	mutex_lock(&hwconf_lock);
	if (info_manager) {
		memset(info_manager->crypto_key, 0, sizeof(info_manager->crypto_key));
		memcpy(info_manager->crypto_key, buf,
				min(count, sizeof(info_manager->crypto_key)));
	}
	mutex_unlock(&hwconf_lock);

	return count;
}

static ssize_t hw_mon_show(struct kobject *kobj, struct kobj_attribute *attr,
		char *buf)
{
	struct hw_item_printer p = {
		.buf = buf,
		.size = PAGE_SIZE,
	};

	/* let the users refresh their values first */
	mutex_lock(&hw_mon_notifier_lock);
	raw_notifier_call_chain(&hw_mon_notifier_list, 0, NULL);
	mutex_unlock(&hw_mon_notifier_lock);

	mutex_lock(&hwconf_lock);
	if (info_manager && info_manager->hw_monitor)
		hw_item_print(&p, info_manager->hw_monitor, 0);
	mutex_unlock(&hwconf_lock);

	hw_item_emit(&p, "\n");

	return p.len;
}

static ssize_t hw_mon_store(struct kobject *kobj, struct kobj_attribute *attr,
		const char *buf, size_t count)
{
	return count;
}

static struct kobj_attribute hw_info_attr = __ATTR_RW(hw_info);
static struct kobj_attribute hw_mon_attr = __ATTR_RW(hw_mon);

static struct attribute *hwconf_attrs[] = {
	&hw_info_attr.attr,
	&hw_mon_attr.attr,
	NULL,
};

static const struct attribute_group hwconf_attr_group = {
	.attrs = hwconf_attrs,
};

int hw_monitor_notifier_register(struct notifier_block *nb)
{
	int ret;

	if (!nb || !info_manager)
		return -EINVAL;

	mutex_lock(&hw_mon_notifier_lock);
	ret = raw_notifier_chain_register(&hw_mon_notifier_list, nb);
	if (!ret)
		nb->notifier_call(nb, 0, NULL);
	mutex_unlock(&hw_mon_notifier_lock);

	return ret;
}
EXPORT_SYMBOL(hw_monitor_notifier_register);

int hw_monitor_notifier_unregister(struct notifier_block *nb)
{
	int ret;

	if (!nb || !info_manager)
		return -EINVAL;

	mutex_lock(&hw_mon_notifier_lock);
	ret = raw_notifier_chain_unregister(&hw_mon_notifier_list, nb);
	mutex_unlock(&hw_mon_notifier_lock);

	return ret;
}
EXPORT_SYMBOL(hw_monitor_notifier_unregister);

int hwconf_init(void)
{
	struct hw_info_manager *manager;
	int ret = -ENOMEM;

	if (info_manager)
		return 0;

	manager = kzalloc(sizeof(*manager), GFP_KERNEL);
	if (!manager)
		return -ENOMEM;

	manager->hw_monitor = kzalloc(sizeof(*manager->hw_monitor), GFP_KERNEL);
	if (!manager->hw_monitor)
		goto err_free_manager;

	strscpy(manager->crypto_key, "0123456789", sizeof(manager->crypto_key));

	/* /sys/hwconf */
	manager->hwconf_kobj = kobject_create_and_add("hwconf", NULL);
	if (!manager->hwconf_kobj)
		goto err_free_monitor;

	ret = sysfs_create_group(manager->hwconf_kobj, &hwconf_attr_group);
	if (ret)
		goto err_put_kobj;

	mutex_lock(&hwconf_lock);
	info_manager = manager;
	mutex_unlock(&hwconf_lock);

	return 0;

err_put_kobj:
	kobject_put(manager->hwconf_kobj);
err_free_monitor:
	kfree(manager->hw_monitor);
err_free_manager:
	kfree(manager);
	pr_err("failed to create /sys/hwconf, ret=%d\n", ret);
	return ret;
}

void hwconf_exit(void)
{
	struct hw_info_manager *manager;

	mutex_lock(&hwconf_lock);
	manager = info_manager;
	info_manager = NULL;
	mutex_unlock(&hwconf_lock);

	if (!manager)
		return;

	sysfs_remove_group(manager->hwconf_kobj, &hwconf_attr_group);
	kobject_put(manager->hwconf_kobj);
	hw_item_free(manager->hw_monitor);
	kfree(manager);
}
