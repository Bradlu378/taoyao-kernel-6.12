// SPDX-License-Identifier: GPL-2.0
/*
 * GPIO testing mode detection for the modem (Xiaomi "md_testing_mode").
 *
 * The status GPIOs report whether an RF/antenna test fixture is attached.
 * /sys/devices/.../<dev>/status reads 1 while any of them is high, and a
 * KOBJ_CHANGE uevent with STATUS=<level> is sent once a GPIO edge has stayed
 * stable for debounce-time ms. Ported from the Xiaomi msm-5.4 kernel.
 */

#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kobject.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/bitops.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#define MD_TESTING_DEFAULT_DEBOUNCE_MS	5
#define MAX_MSG_LENGTH			20

struct gpio_data {
	struct gpio_desc *gpiod;
	int irq;
	int gpio_status;
};

struct ant_gpio_data {
	struct device *dev;
	int count;
	u32 debounce_time;
	spinlock_t lock;
	unsigned long pending_mask;
	struct gpio_data *data;
	struct delayed_work debounce_work;
};

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct ant_gpio_data *ant_data = dev_get_drvdata(dev);
	int result = 0;
	int i;

	for (i = 0; i < ant_data->count; i++) {
		if (ant_data->data[i].gpio_status == 1)
			result = 1;
	}

	return sysfs_emit(buf, "%d\n", result);
}
static DEVICE_ATTR_RO(status);

static struct attribute *md_testing_mode_attrs[] = {
	&dev_attr_status.attr,
	NULL,
};
ATTRIBUTE_GROUPS(md_testing_mode);

static void gpio_debounce_work(struct work_struct *work)
{
	struct ant_gpio_data *ant_data = container_of(to_delayed_work(work),
					struct ant_gpio_data, debounce_work);
	struct device *dev = ant_data->dev;
	char status_env[MAX_MSG_LENGTH];
	char *envp[] = { status_env, NULL };
	unsigned long flags, pending;
	int gpio_status;
	int i;

	spin_lock_irqsave(&ant_data->lock, flags);
	pending = ant_data->pending_mask;
	ant_data->pending_mask = 0;
	spin_unlock_irqrestore(&ant_data->lock, flags);

	for_each_set_bit(i, &pending, ant_data->count) {
		gpio_status = gpiod_get_value_cansleep(ant_data->data[i].gpiod);
		if (gpio_status == READ_ONCE(ant_data->data[i].gpio_status)) {
			snprintf(status_env, MAX_MSG_LENGTH, "STATUS=%d",
				 gpio_status);
			dev_info(dev, "Update testing mode status: %d\n",
				 gpio_status);
			kobject_uevent_env(&dev->kobj, KOBJ_CHANGE, envp);
		}
	}
}

static irqreturn_t md_testing_threaded_irq_handler(int irq, void *irq_data)
{
	struct ant_gpio_data *ant_data = irq_data;
	unsigned long flags;
	int i;

	dev_info(ant_data->dev, "irq [%d] triggered\n", irq);

	for (i = 0; i < ant_data->count; i++) {
		if (irq == ant_data->data[i].irq) {
			int val = gpiod_get_value_cansleep(ant_data->data[i].gpiod);

			WRITE_ONCE(ant_data->data[i].gpio_status, val);
			spin_lock_irqsave(&ant_data->lock, flags);
			__set_bit(i, &ant_data->pending_mask);
			spin_unlock_irqrestore(&ant_data->lock, flags);
			break;
		}
	}

	mod_delayed_work(system_wq, &ant_data->debounce_work,
			 msecs_to_jiffies(ant_data->debounce_time));

	return IRQ_HANDLED;
}

static void md_testing_mode_cancel_work(void *data)
{
	struct ant_gpio_data *ant_data = data;

	cancel_delayed_work_sync(&ant_data->debounce_work);
}

static void md_testing_mode_disable_wakeup(void *data)
{
	device_init_wakeup(data, false);
}

static int md_testing_mode_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct ant_gpio_data *ant_data;
	int ret, i;

	ant_data = devm_kzalloc(dev, sizeof(*ant_data), GFP_KERNEL);
	if (!ant_data)
		return -ENOMEM;

	ant_data->dev = dev;
	spin_lock_init(&ant_data->lock);

	ant_data->count = gpiod_count(dev, "status");
	if (ant_data->count < 1 || ant_data->count > BITS_PER_LONG)
		return -EINVAL;

	ant_data->data = devm_kcalloc(dev, ant_data->count,
				      sizeof(*ant_data->data), GFP_KERNEL);
	if (!ant_data->data)
		return -ENOMEM;

	if (of_property_read_u32(dev->of_node, "debounce-time",
				 &ant_data->debounce_time)) {
		dev_info(dev, "Failed to get debounce-time, use default.\n");
		ant_data->debounce_time = MD_TESTING_DEFAULT_DEBOUNCE_MS;
	}

	INIT_DELAYED_WORK(&ant_data->debounce_work, gpio_debounce_work);
	/* Registered before the IRQs, so it runs after they are freed */
	ret = devm_add_action_or_reset(dev, md_testing_mode_cancel_work,
				       ant_data);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, ant_data);

	device_init_wakeup(dev, true);
	ret = devm_add_action_or_reset(dev, md_testing_mode_disable_wakeup, dev);
	if (ret)
		return ret;

	for (i = 0; i < ant_data->count; i++) {
		struct gpio_data *gdata = &ant_data->data[i];

		gdata->gpiod = devm_gpiod_get_index(dev, "status", i, GPIOD_IN);
		if (IS_ERR(gdata->gpiod))
			return dev_err_probe(dev, PTR_ERR(gdata->gpiod),
					     "Request gpio failed #%d\n", i);

		gdata->irq = gpiod_to_irq(gdata->gpiod);
		if (gdata->irq < 0)
			return dev_err_probe(dev, gdata->irq,
					     "No irq for gpio #%d\n", i);

		gdata->gpio_status = gpiod_get_value_cansleep(gdata->gpiod);
		dev_info(dev, "GPIO [%d] status: %d\n", i, gdata->gpio_status);

		ret = devm_request_threaded_irq(dev, gdata->irq, NULL,
						md_testing_threaded_irq_handler,
						IRQF_ONESHOT |
						IRQF_TRIGGER_RISING |
						IRQF_TRIGGER_FALLING,
						"md_testing_mode", ant_data);
		if (ret < 0) {
			dev_err(dev, "Failed to request irq.\n");
			return ret;
		}
	}

	return 0;
}

/*
 * Only the first status GPIO wakes the system, as on msm-5.4: the Xiaomi
 * driver calls dev_pm_set_wake_irq() for every GPIO, and every call after
 * the first fails with -EEXIST (one wake IRQ per device). Edges of the other
 * GPIOs during suspend are handled after the next resume.
 */
static int md_testing_mode_suspend(struct device *dev)
{
	struct ant_gpio_data *ant_data = dev_get_drvdata(dev);

	if (device_may_wakeup(dev))
		enable_irq_wake(ant_data->data[0].irq);

	return 0;
}

static int md_testing_mode_resume(struct device *dev)
{
	struct ant_gpio_data *ant_data = dev_get_drvdata(dev);

	if (device_may_wakeup(dev))
		disable_irq_wake(ant_data->data[0].irq);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(md_testing_mode_pm_ops,
				md_testing_mode_suspend, md_testing_mode_resume);

static const struct of_device_id md_testing_mode_of_match[] = {
	{ .compatible = "modem,md-testing-mode", },
	{},
};
MODULE_DEVICE_TABLE(of, md_testing_mode_of_match);

static struct platform_driver md_testing_mode_driver = {
	.driver = {
		.name = "md-testing-mode",
		.of_match_table = md_testing_mode_of_match,
		.dev_groups = md_testing_mode_groups,
		.pm = pm_sleep_ptr(&md_testing_mode_pm_ops),
	},
	.probe = md_testing_mode_probe,
};
module_platform_driver(md_testing_mode_driver);

MODULE_DESCRIPTION("A simple driver for GPIO testing mode for md controller");
MODULE_LICENSE("GPL");
