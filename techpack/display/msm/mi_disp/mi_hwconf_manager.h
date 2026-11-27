/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 * Copyright (C) 2020 XiaoMi, Inc.
 */

#ifndef _MI_HWCONF_MANAGER_H_
#define _MI_HWCONF_MANAGER_H_

#include <linux/notifier.h>

/*
 * /sys/hwconf/hw_mon: "component" -> "key" : "value" monitor items that the
 * stock msm-5.4 msm_drm.ko kept (mi_hwconf_manager.c) and filled with the
 * panel usage counts (component "display", or "display2" for a secondary
 * panel). /sys/hwconf/hw_info is the encrypted hardware info node, which
 * stock left empty.
 */
int register_hw_component_info(const char *component_name);
int add_hw_component_info(const char *component_name, const char *key,
		const char *value);
int unregister_hw_component_info(const char *component_name);
int register_hw_monitor_info(const char *component_name);
int add_hw_monitor_info(const char *component_name, const char *mon_key,
		const char *mon_value);
int update_hw_monitor_info(const char *component_name, const char *mon_key,
		const char *mon_value);
int unregister_hw_monitor_info(const char *component_name);
int hw_monitor_notifier_register(struct notifier_block *nb);
int hw_monitor_notifier_unregister(struct notifier_block *nb);

int hwconf_init(void);
void hwconf_exit(void);

#endif /* _MI_HWCONF_MANAGER_H_ */
