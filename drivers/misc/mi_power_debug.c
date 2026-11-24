// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xiaomi /sys/class/power_debug interface for power-save mode notifications
 * and battery capacity mapping on SM7325 platforms.
 */

#include <linux/device/class.h>
#include <linux/export.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/kstrtox.h>
#include <linux/minmax.h>
#include <linux/notifier.h>
#include <linux/printk.h>
#include <linux/sysfs.h>
#include <linux/types.h>

static ATOMIC_NOTIFIER_HEAD(power_mode_notifier_chain);

static u8 gpower_mode;
static bool gpower_debug_enable;
static bool gpio_debug_mask;

int power_mode_register_notifier(struct notifier_block *nb)
{
	return atomic_notifier_chain_register(&power_mode_notifier_chain, nb);
}
EXPORT_SYMBOL(power_mode_register_notifier);

int power_mode_unregister_notifier(struct notifier_block *nb)
{
	return atomic_notifier_chain_unregister(&power_mode_notifier_chain, nb);
}
EXPORT_SYMBOL(power_mode_unregister_notifier);

bool power_debug_print_enabled(void)
{
	return READ_ONCE(gpower_debug_enable);
}
EXPORT_SYMBOL(power_debug_print_enabled);

/* power modes 1..4 are reported as 2..5, anything else as 1 */
int mi_power_mode(void)
{
	u8 mode = READ_ONCE(gpower_mode);

	if (mode >= 1 && mode <= 4)
		return mode + 1;

	return 1;
}
EXPORT_SYMBOL(mi_power_mode);

/*
 * Battery capacity mapping in power-save modes 2..4: 0..20% maps to 0..25%
 * and 21..100% maps to 26..100%, clamped to 0..100.
 */
int mi_power_save_battery_cave(long soc)
{
	u8 mode = READ_ONCE(gpower_mode);
	long cave;

	if (mode < 2 || mode > 4)
		return soc;

	if (soc >= 21)
		cave = (soc * 100 - 1894) / 107 + 25;
	else if (soc >= 0)
		cave = (soc * 100 + 79) / 80;
	else
		cave = soc;

	return clamp_val(cave, 0, 100);
}
EXPORT_SYMBOL(mi_power_save_battery_cave);

static ssize_t power_mode_show(const struct class *class,
			       const struct class_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(gpower_mode));
}

static ssize_t power_mode_store(const struct class *class,
				const struct class_attribute *attr,
				const char *buf, size_t count)
{
	unsigned long long val = 0;
	u8 mode;

	if (kstrtoull(buf, 10, &val))
		return -EINVAL;

	mode = (u8)val;
	WRITE_ONCE(gpower_mode, mode);
	printk(KERN_DEFAULT "power_mode change to %d \n", mode);
	atomic_notifier_call_chain(&power_mode_notifier_chain,
				   mi_power_mode(), NULL);

	return count;
}

static ssize_t power_debug_enable_show(const struct class *class,
				       const struct class_attribute *attr,
				       char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(gpower_debug_enable));
}

static ssize_t power_debug_enable_store(const struct class *class,
					const struct class_attribute *attr,
					const char *buf, size_t count)
{
	unsigned long long val = 0;

	if (kstrtoull(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(gpower_debug_enable, val != 0);
	WRITE_ONCE(gpio_debug_mask, val != 0);

	return count;
}

static ssize_t gpio_debug_show(const struct class *class,
			       const struct class_attribute *attr, char *buf)
{
	printk(KERN_DEFAULT "power-debug:  pm_system_dbg_info_print : type: %d\n", 3);

	return scnprintf(buf, PAGE_SIZE, "%d\n", READ_ONCE(gpio_debug_mask));
}

static ssize_t gpio_debug_store(const struct class *class,
				const struct class_attribute *attr,
				const char *buf, size_t count)
{
	unsigned long long val = 0;

	if (kstrtoull(buf, 10, &val))
		return -EINVAL;

	WRITE_ONCE(gpio_debug_mask, val != 0);

	return count;
}

static ssize_t wakeup_device_list_show(const struct class *class,
				       const struct class_attribute *attr,
				       char *buf)
{
	return sysfs_emit(buf, "\n");
}

static ssize_t wakeup_device_list_store(const struct class *class,
					const struct class_attribute *attr,
					const char *buf, size_t count)
{
	return count;
}
static struct class_attribute power_debug_attrs[] = {
	__ATTR(wakeup_device_list, 0664, wakeup_device_list_show,
	       wakeup_device_list_store),
	__ATTR(gpio_debug, 0664, gpio_debug_show, gpio_debug_store),
	__ATTR(power_debug_enable, 0664, power_debug_enable_show,
	       power_debug_enable_store),
	__ATTR(power_mode, 0664, power_mode_show, power_mode_store),
};

static int power_mode_notifier(struct notifier_block *nb,
			       unsigned long action, void *data)
{
	switch (action) {
	case 1:
	case 2:
		printk(KERN_DEFAULT "power_mode notifiyer exit save mode \n");
		break;
	case 3:
	case 4:
	case 5:
		printk(KERN_DEFAULT "power_mode notifiyer ernter save mode \n");
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static struct notifier_block power_mode_notifier_block = {
	.notifier_call = power_mode_notifier,
};

static const struct class power_debug_class = {
	.name = "power_debug",
};

static int __init pm_debug_init(void)
{
	int i, ret;

	ret = class_register(&power_debug_class);
	if (ret) {
		printk(KERN_DEFAULT "failed to create power debug class\n");
		return ret;
	}

	for (i = 0; i < ARRAY_SIZE(power_debug_attrs); i++) {
		ret = class_create_file(&power_debug_class,
					&power_debug_attrs[i]);
		if (ret) {
			printk(KERN_DEFAULT "failed to create attribute file\n");
			return ret;
		}
	}

	atomic_notifier_chain_register(&power_mode_notifier_chain,
				       &power_mode_notifier_block);

	return 0;
}
core_initcall(pm_debug_init);
