// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2022, Qualcomm Innovation Center, Inc. All rights reserved.
 *
 * CPU pause cooling device for Linux 6.12 GKI.
 *
 * The msm-5.4 kernel of the Xiaomi taoyao mitigated the BCL and socd
 * thermal zones with cpu_isolate cooling devices (sched_isolate_cpu()),
 * the CLO 5.10+ kernels with thermal_pause cooling devices built on the
 * WALT pause API. Neither exists in this tree (no core isolation in GKI,
 * no WALT), so a paused CPU is taken offline with remove_cpu() and
 * brought back with add_cpu(), which gives the same result: no task, no
 * interrupt and no power drawn by that core while the mitigation holds.
 *
 * Bindings:
 *  - "qcom,thermal-pause" (CLO 5.10+, used by the yupik 6.12 devicetree):
 *    each child names its CPUs in "qcom,cpus" and its cooling device in
 *    "qcom,cdev-alias" (default "thermal-pause-<cpumask in hex>"),
 *  - "qcom,cpu-isolate" (msm-5.4): each child names one CPU in "qcom,cpu",
 *    the cooling device is "cpu-isolate<cpu>" as on msm-5.4.
 * Cooling state 1 pauses all the CPUs of a cooling device; a CPU stays
 * paused while any cooling device asks for it. While a CPU is paused,
 * onlining it from elsewhere (sysfs) is refused and replayed on resume, as
 * msm-5.4 cpu_isolate did for isolated CPUs.
 *
 * CPU0, the boot CPU, is never paused. msm-5.4 isolated it (cpu-isolate0 at
 * 110 C on cpu-0-0) and so kept it online for the timers, interrupts and
 * per-CPU work bound to it; here a pause is a real hotplug. A cooling
 * device that names only CPU0 is still registered under its DT name, so the
 * cooling maps bind and the vendor thermal daemons find it, but it pauses
 * nothing. A CPU the architecture cannot take offline is left out the same
 * way.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/cpumask.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/suspend.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#define THERMAL_PAUSE_LEVEL		1
#define THERMAL_PAUSE_RETRY_COUNT	5
#define THERMAL_PAUSE_RETRY_MS		100

enum thermal_pause_binding {
	THERMAL_PAUSE_BINDING_PAUSE,
	THERMAL_PAUSE_BINDING_ISOLATE,
};

struct thermal_pause_cdev {
	struct list_head		node;
	struct cpumask			cpu_mask;
	unsigned long			state;
	struct thermal_cooling_device	*cdev;
	struct device_node		*np;
	char				cdev_name[THERMAL_NAME_LENGTH];
};

static DEFINE_MUTEX(thermal_pause_lock);
static LIST_HEAD(thermal_pause_cdev_list);
/* CPUs at least one cooling device wants paused */
static struct cpumask cpus_pause_requested;
/* CPUs this driver took offline */
static struct cpumask cpus_paused_by_thermal;
/* CPUs whose onlining was refused because they were paused */
static struct cpumask cpus_pending_online;
static enum cpuhp_state thermal_pause_hp_state;
static bool thermal_pause_probed;
static bool thermal_pause_removing;
static int thermal_pause_retries;

static void thermal_pause_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(thermal_pause_work, thermal_pause_work_fn);

/* Must be called with thermal_pause_lock held */
static void thermal_pause_kick_locked(void)
{
	if (thermal_pause_removing)
		return;
	thermal_pause_retries = THERMAL_PAUSE_RETRY_COUNT;
	mod_delayed_work(system_highpri_wq, &thermal_pause_work, 0);
}

/* Must be called with thermal_pause_lock held */
static void thermal_pause_update_request_locked(void)
{
	struct thermal_pause_cdev *pause_cdev;

	cpumask_clear(&cpus_pause_requested);
	list_for_each_entry(pause_cdev, &thermal_pause_cdev_list, node) {
		if (pause_cdev->state)
			cpumask_or(&cpus_pause_requested,
				   &cpus_pause_requested,
				   &pause_cdev->cpu_mask);
	}
}

static void thermal_pause_work_fn(struct work_struct *work)
{
	struct cpumask to_pause, to_resume;
	unsigned int cpu;
	bool retry = false;
	int ret;

	mutex_lock(&thermal_pause_lock);
	cpumask_andnot(&to_pause, &cpus_pause_requested,
		       &cpus_paused_by_thermal);
	cpumask_or(&to_resume, &cpus_paused_by_thermal, &cpus_pending_online);
	cpumask_andnot(&to_resume, &to_resume, &cpus_pause_requested);
	mutex_unlock(&thermal_pause_lock);

	/*
	 * add_cpu()/remove_cpu() run the hotplug callbacks, including
	 * thermal_pause_hp_online(), so thermal_pause_lock is dropped
	 * around them. The request is checked again for each CPU since a
	 * cooling device may have changed state meanwhile; any change
	 * requeues this work.
	 */
	for_each_cpu(cpu, &to_resume) {
		mutex_lock(&thermal_pause_lock);
		if (cpumask_test_cpu(cpu, &cpus_pause_requested)) {
			mutex_unlock(&thermal_pause_lock);
			continue;
		}
		cpumask_clear_cpu(cpu, &cpus_paused_by_thermal);
		cpumask_clear_cpu(cpu, &cpus_pending_online);
		mutex_unlock(&thermal_pause_lock);

		ret = add_cpu(cpu);
		if (ret < 0) {
			pr_err("CPU%u resume error:%d\n", cpu, ret);
			mutex_lock(&thermal_pause_lock);
			cpumask_set_cpu(cpu, &cpus_paused_by_thermal);
			mutex_unlock(&thermal_pause_lock);
			retry = true;
		} else {
			pr_debug("CPU%u resumed\n", cpu);
		}
	}

	for_each_cpu(cpu, &to_pause) {
		mutex_lock(&thermal_pause_lock);
		if (!cpumask_test_cpu(cpu, &cpus_pause_requested)) {
			mutex_unlock(&thermal_pause_lock);
			continue;
		}
		mutex_unlock(&thermal_pause_lock);

		/* Offline already, not by us: nothing to pause or resume */
		if (!cpu_online(cpu))
			continue;

		ret = remove_cpu(cpu);
		if (ret < 0) {
			/* -EBUSY while suspending or with hotplug disabled */
			pr_err("CPU%u pause error:%d\n", cpu, ret);
			retry = true;
			continue;
		}
		if (ret > 0)
			continue;

		mutex_lock(&thermal_pause_lock);
		cpumask_set_cpu(cpu, &cpus_paused_by_thermal);
		mutex_unlock(&thermal_pause_lock);
		pr_debug("CPU%u paused\n", cpu);
	}

	mutex_lock(&thermal_pause_lock);
	if (retry && !thermal_pause_removing && thermal_pause_retries > 0) {
		thermal_pause_retries--;
		queue_delayed_work(system_highpri_wq, &thermal_pause_work,
				   msecs_to_jiffies(THERMAL_PAUSE_RETRY_MS));
	}
	mutex_unlock(&thermal_pause_lock);
}

static int thermal_pause_hp_online(unsigned int online_cpu)
{
	int ret = 0;

	mutex_lock(&thermal_pause_lock);
	if (cpumask_test_cpu(online_cpu, &cpus_pause_requested)) {
		pr_debug("CPU%u is paused by thermal, online deferred\n",
			 online_cpu);
		cpumask_set_cpu(online_cpu, &cpus_pending_online);
		ret = -EBUSY;
	}
	mutex_unlock(&thermal_pause_lock);

	return ret;
}

static int thermal_pause_pm_notify(struct notifier_block *nb,
				   unsigned long mode, void *unused)
{
	switch (mode) {
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
	case PM_POST_SUSPEND:
		/* Hotplug was refused while suspending: settle now */
		mutex_lock(&thermal_pause_lock);
		thermal_pause_kick_locked();
		mutex_unlock(&thermal_pause_lock);
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block thermal_pause_pm_nb = {
	.notifier_call = thermal_pause_pm_notify,
};

/**
 * thermal_pause_set_cur_state - callback function to set the current cooling
 *				state.
 * @cdev: thermal cooling device pointer.
 * @state: set this variable to the current cooling state.
 *
 * Callback for the thermal cooling device to pause or resume the CPUs of
 * the cooling device. The hotplug operation itself runs asynchronously.
 *
 * Return: 0 on success, an error code otherwise.
 */
static int thermal_pause_set_cur_state(struct thermal_cooling_device *cdev,
				       unsigned long state)
{
	struct thermal_pause_cdev *pause_cdev = cdev->devdata;

	/* Request state should be less than max_level */
	if (state > THERMAL_PAUSE_LEVEL)
		return -EINVAL;

	state = !!state;
	mutex_lock(&thermal_pause_lock);
	if (pause_cdev->state != state) {
		pause_cdev->state = state;
		pr_debug("%s: %s CPU:%*pbl\n", pause_cdev->cdev_name,
			 state ? "pause" : "resume",
			 cpumask_pr_args(&pause_cdev->cpu_mask));
		thermal_pause_update_request_locked();
		thermal_pause_kick_locked();
	}
	mutex_unlock(&thermal_pause_lock);

	return 0;
}

/**
 * thermal_pause_get_cur_state - callback function to get the current cooling
 *				state.
 * @cdev: thermal cooling device pointer.
 * @state: fill this variable with the current cooling state.
 *
 * Return: 0 on success, an error code otherwise.
 */
static int thermal_pause_get_cur_state(struct thermal_cooling_device *cdev,
				       unsigned long *state)
{
	struct thermal_pause_cdev *pause_cdev = cdev->devdata;

	*state = READ_ONCE(pause_cdev->state);

	return 0;
}

/**
 * thermal_pause_get_max_state - callback function to get the max cooling
 *				state.
 * @cdev: thermal cooling device pointer.
 * @state: fill this variable with the max cooling state.
 *
 * Return: 0 on success, an error code otherwise.
 */
static int thermal_pause_get_max_state(struct thermal_cooling_device *cdev,
				       unsigned long *state)
{
	*state = THERMAL_PAUSE_LEVEL;

	return 0;
}

static const struct thermal_cooling_device_ops thermal_pause_cooling_ops = {
	.get_max_state = thermal_pause_get_max_state,
	.get_cur_state = thermal_pause_get_cur_state,
	.set_cur_state = thermal_pause_set_cur_state,
};

static bool thermal_pause_cpu_pausable(unsigned int cpu)
{
	return cpu != 0 && cpu_is_hotpluggable(cpu);
}

static int thermal_pause_parse_cpus(struct device *dev,
				    struct device_node *np,
				    struct cpumask *mask)
{
	const char *prop = "qcom,cpus";
	struct device_node *cpu_np;
	int count, i, cpu;

	cpumask_clear(mask);
	count = of_count_phandle_with_args(np, prop, NULL);
	if (count <= 0) {
		prop = "qcom,cpu";
		count = of_count_phandle_with_args(np, prop, NULL);
	}
	if (count <= 0)
		return -EINVAL;

	for (i = 0; i < count; i++) {
		cpu_np = of_parse_phandle(np, prop, i);
		if (!cpu_np)
			return -EINVAL;
		cpu = of_cpu_node_to_id(cpu_np);
		of_node_put(cpu_np);
		if (cpu < 0) {
			dev_err(dev, "%pOFn: invalid CPU phandle %d\n", np, i);
			return -EINVAL;
		}
		cpumask_set_cpu(cpu, mask);
	}

	return 0;
}

static void thermal_pause_teardown(void)
{
	struct thermal_pause_cdev *pause_cdev, *next;
	struct cpumask to_resume;
	unsigned int cpu;
	int ret;

	unregister_pm_notifier(&thermal_pause_pm_nb);

	/* No more requests from the thermal core... */
	list_for_each_entry(pause_cdev, &thermal_pause_cdev_list, node) {
		if (!pause_cdev->cdev)
			continue;
		thermal_cooling_device_unregister(pause_cdev->cdev);
		pause_cdev->cdev = NULL;
	}

	/* ...and from the work, then give every paused CPU back */
	mutex_lock(&thermal_pause_lock);
	thermal_pause_removing = true;
	list_for_each_entry(pause_cdev, &thermal_pause_cdev_list, node)
		pause_cdev->state = 0;
	cpumask_clear(&cpus_pause_requested);
	mutex_unlock(&thermal_pause_lock);
	cancel_delayed_work_sync(&thermal_pause_work);

	if (thermal_pause_hp_state > 0) {
		cpuhp_remove_state_nocalls(thermal_pause_hp_state);
		thermal_pause_hp_state = 0;
	}

	mutex_lock(&thermal_pause_lock);
	cpumask_or(&to_resume, &cpus_paused_by_thermal, &cpus_pending_online);
	cpumask_clear(&cpus_paused_by_thermal);
	cpumask_clear(&cpus_pending_online);
	mutex_unlock(&thermal_pause_lock);
	for_each_cpu(cpu, &to_resume) {
		ret = add_cpu(cpu);
		if (ret < 0)
			pr_err("CPU%u online error:%d\n", cpu, ret);
	}

	mutex_lock(&thermal_pause_lock);
	list_for_each_entry_safe(pause_cdev, next, &thermal_pause_cdev_list,
				 node) {
		list_del(&pause_cdev->node);
		of_node_put(pause_cdev->np);
	}
	thermal_pause_removing = false;
	thermal_pause_probed = false;
	mutex_unlock(&thermal_pause_lock);
}

static int thermal_pause_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node, *subsys_np;
	struct thermal_pause_cdev *pause_cdev;
	struct thermal_cooling_device *cdev;
	enum thermal_pause_binding binding;
	const char *alias;
	unsigned int cpu;
	int ret;

	binding = (enum thermal_pause_binding)(uintptr_t)
			of_device_get_match_data(dev);

	mutex_lock(&thermal_pause_lock);
	if (thermal_pause_probed) {
		mutex_unlock(&thermal_pause_lock);
		dev_err(dev, "only one CPU pause node is supported\n");
		return -EBUSY;
	}
	thermal_pause_probed = true;
	mutex_unlock(&thermal_pause_lock);

	ret = cpuhp_setup_state(CPUHP_AP_ONLINE_DYN, "thermal-pause/cdev:online",
				thermal_pause_hp_online, NULL);
	if (ret < 0) {
		mutex_lock(&thermal_pause_lock);
		thermal_pause_probed = false;
		mutex_unlock(&thermal_pause_lock);
		return ret;
	}
	thermal_pause_hp_state = ret;
	register_pm_notifier(&thermal_pause_pm_nb);

	for_each_available_child_of_node(np, subsys_np) {
		pause_cdev = devm_kzalloc(dev, sizeof(*pause_cdev), GFP_KERNEL);
		if (!pause_cdev) {
			of_node_put(subsys_np);
			thermal_pause_teardown();
			return -ENOMEM;
		}

		if (thermal_pause_parse_cpus(dev, subsys_np,
					     &pause_cdev->cpu_mask)) {
			dev_err(dev, "%pOFn: no valid CPU\n", subsys_np);
			continue;
		}

		if (!of_property_read_string(subsys_np, "qcom,cdev-alias",
					     &alias))
			strscpy(pause_cdev->cdev_name, alias,
				THERMAL_NAME_LENGTH);
		else if (binding == THERMAL_PAUSE_BINDING_ISOLATE)
			snprintf(pause_cdev->cdev_name, THERMAL_NAME_LENGTH,
				 "cpu-isolate%u",
				 cpumask_first(&pause_cdev->cpu_mask));
		else
			snprintf(pause_cdev->cdev_name, THERMAL_NAME_LENGTH,
				 "thermal-pause-%lX",
				 cpumask_bits(&pause_cdev->cpu_mask)[0]);

		/* The name follows the DT CPUs, the pause only the pausable ones */
		for_each_cpu(cpu, &pause_cdev->cpu_mask) {
			if (thermal_pause_cpu_pausable(cpu))
				continue;
			cpumask_clear_cpu(cpu, &pause_cdev->cpu_mask);
			dev_info(dev, "%s: CPU%u is never paused\n",
				 pause_cdev->cdev_name, cpu);
		}

		pause_cdev->np = of_node_get(subsys_np);
		pause_cdev->state = 0;
		mutex_lock(&thermal_pause_lock);
		list_add_tail(&pause_cdev->node, &thermal_pause_cdev_list);
		mutex_unlock(&thermal_pause_lock);

		cdev = thermal_of_cooling_device_register(pause_cdev->np,
				pause_cdev->cdev_name, pause_cdev,
				&thermal_pause_cooling_ops);
		if (IS_ERR(cdev)) {
			dev_err(dev, "Cooling register failed for %s, ret:%ld\n",
				pause_cdev->cdev_name, PTR_ERR(cdev));
			continue;
		}
		pause_cdev->cdev = cdev;
		dev_dbg(dev, "Cooling device [%s] registered for CPU:%*pbl\n",
			pause_cdev->cdev_name,
			cpumask_pr_args(&pause_cdev->cpu_mask));
	}

	return 0;
}

static void thermal_pause_remove(struct platform_device *pdev)
{
	thermal_pause_teardown();
}

static const struct of_device_id thermal_pause_match[] = {
	{
		.compatible = "qcom,thermal-pause",
		.data = (void *)THERMAL_PAUSE_BINDING_PAUSE,
	},
	{
		.compatible = "qcom,cpu-isolate",
		.data = (void *)THERMAL_PAUSE_BINDING_ISOLATE,
	},
	{},
};
MODULE_DEVICE_TABLE(of, thermal_pause_match);

static struct platform_driver thermal_pause_driver = {
	.probe		= thermal_pause_probe,
	.remove		= thermal_pause_remove,
	.driver		= {
		.name = KBUILD_MODNAME,
		.of_match_table = thermal_pause_match,
	},
};
module_platform_driver(thermal_pause_driver);
MODULE_DESCRIPTION("QTI CPU pause (hotplug based) cooling device driver");
MODULE_LICENSE("GPL");
