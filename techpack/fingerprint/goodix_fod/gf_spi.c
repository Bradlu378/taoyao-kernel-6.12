// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Goodix optical under-display fingerprint platform driver (goodix_fod).
 *
 * Sensor SPI transactions execute inside TrustZone; HLOS manages regulator
 * power, reset/IRQ GPIOs, wakeup source, key input events, and netlink IRQ
 * notifications to the fingerprint HAL.
 */
#define pr_fmt(fmt)	KBUILD_MODNAME ": " fmt

#include <linux/init.h>
#include <linux/module.h>
#include <linux/ioctl.h>
#include <linux/fs.h>
#include <linux/device.h>
#include <linux/input.h>
#include <linux/err.h>
#include <linux/list.h>
#include <linux/errno.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/compat.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/gpio.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/regulator/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/platform_device.h>

#include "gf_spi.h"

#define VER_MAJOR   1
#define VER_MINOR   2
#define PATCH_LEVEL 1

#define WAKELOCK_HOLD_TIME 2000	/* in ms */

#define GF_SPIDEV_NAME			"goodix,fingerprint"
/* device name after register in charater */
#define GF_DEV_NAME			"goodix_fp"
#define GF_INPUT_NAME			"uinput-goodix"	/* "goodix_fp" */

#define CHRD_DRIVER_NAME		"goodix_fp_spi"
#define CLASS_NAME			"goodix_fp"

#define N_SPI_MINORS			32	/* ... up to 256 */

/* Support both l11c_vdd and l3c_vdd supply property names */
#define GF_VREG_NAME			"l11c_vdd"
#define GF_VREG_NAME_ALT		"l3c_vdd"
#define GF_VREG_LOAD_UA			200000

static int SPIDEV_MAJOR;

static DECLARE_BITMAP(minors, N_SPI_MINORS);
static LIST_HEAD(device_list);
static DEFINE_MUTEX(device_list_lock);
static struct wakeup_source *fp_wakelock;
static struct gf_dev gf;
static struct class *gf_class;

static const struct gf_key_map maps[] = {
	{ EV_KEY, GF_KEY_INPUT_HOME },
	{ EV_KEY, GF_KEY_INPUT_MENU },
	{ EV_KEY, GF_KEY_INPUT_BACK },
	{ EV_KEY, GF_KEY_INPUT_POWER },
#if defined(SUPPORT_NAV_EVENT)
	{ EV_KEY, GF_NAV_INPUT_UP },
	{ EV_KEY, GF_NAV_INPUT_DOWN },
	{ EV_KEY, GF_NAV_INPUT_RIGHT },
	{ EV_KEY, GF_NAV_INPUT_LEFT },
	{ EV_KEY, GF_KEY_INPUT_CAMERA },
	{ EV_KEY, GF_NAV_INPUT_CLICK },
	{ EV_KEY, GF_NAV_INPUT_DOUBLE_CLICK },
	{ EV_KEY, GF_NAV_INPUT_LONG_PRESS },
	{ EV_KEY, GF_NAV_INPUT_HEAVY },
#endif
};

static int gf_regulator_enable(struct gf_dev *gf_dev)
{
	struct device *dev = &gf_dev->spi->dev;
	const char *name = GF_VREG_NAME;
	int rc;

	if (!of_property_present(dev->of_node, GF_VREG_NAME "-supply") &&
	    of_property_present(dev->of_node, GF_VREG_NAME_ALT "-supply"))
		name = GF_VREG_NAME_ALT;

	gf_dev->vreg = devm_regulator_get(dev, name);
	if (IS_ERR(gf_dev->vreg)) {
		rc = PTR_ERR(gf_dev->vreg);
		gf_dev->vreg = NULL;
		dev_err(dev, "fp %s: no %s vreg found: %d\n", __func__, name, rc);
		return rc;
	}
	dev_info(dev, "fp %s: %s vreg found\n", __func__, name);

	rc = regulator_set_load(gf_dev->vreg, GF_VREG_LOAD_UA);
	if (rc) {
		dev_err(dev, "fp %s: set load failed: %d\n", __func__, rc);
		return rc;
	}

	rc = regulator_enable(gf_dev->vreg);
	if (rc) {
		dev_err(dev, "fp %s: enable failed: %d\n", __func__, rc);
		return rc;
	}
	gf_dev->vreg_enabled = true;

	return 0;
}

static void gf_regulator_disable(struct gf_dev *gf_dev)
{
	if (gf_dev->vreg && gf_dev->vreg_enabled) {
		regulator_disable(gf_dev->vreg);
		gf_dev->vreg_enabled = false;
	}
}

static void gf_enable_irq(struct gf_dev *gf_dev)
{
	if (gf_dev->irq_enabled) {
		pr_warn("IRQ has been enabled.\n");
	} else {
		enable_irq(gf_dev->irq);
		gf_dev->irq_enabled = 1;
	}
}

static void gf_disable_irq(struct gf_dev *gf_dev)
{
	if (gf_dev->irq_enabled) {
		gf_dev->irq_enabled = 0;
		disable_irq(gf_dev->irq);
	} else {
		pr_warn("IRQ has been disabled.\n");
	}
}

#if defined(SUPPORT_NAV_EVENT)
static void nav_event_input(struct gf_dev *gf_dev, gf_nav_event_t nav_event)
{
	uint32_t nav_input = 0;

	switch (nav_event) {
	case GF_NAV_FINGER_DOWN:
		pr_debug("%s nav finger down\n", __func__);
		break;

	case GF_NAV_FINGER_UP:
		pr_debug("%s nav finger up\n", __func__);
		break;

	case GF_NAV_DOWN:
		nav_input = GF_NAV_INPUT_DOWN;
		pr_debug("%s nav down\n", __func__);
		break;

	case GF_NAV_UP:
		nav_input = GF_NAV_INPUT_UP;
		pr_debug("%s nav up\n", __func__);
		break;

	case GF_NAV_LEFT:
		nav_input = GF_NAV_INPUT_LEFT;
		pr_debug("%s nav left\n", __func__);
		break;

	case GF_NAV_RIGHT:
		nav_input = GF_NAV_INPUT_RIGHT;
		pr_debug("%s nav right\n", __func__);
		break;

	case GF_NAV_CLICK:
		nav_input = GF_NAV_INPUT_CLICK;
		pr_debug("%s nav click\n", __func__);
		break;

	case GF_NAV_HEAVY:
		nav_input = GF_NAV_INPUT_HEAVY;
		pr_debug("%s nav heavy\n", __func__);
		break;

	case GF_NAV_LONG_PRESS:
		nav_input = GF_NAV_INPUT_LONG_PRESS;
		pr_debug("%s nav long press\n", __func__);
		break;

	case GF_NAV_DOUBLE_CLICK:
		nav_input = GF_NAV_INPUT_DOUBLE_CLICK;
		pr_debug("%s nav double click\n", __func__);
		break;

	default:
		pr_warn("%s unknown nav event: %d\n", __func__, nav_event);
		break;
	}

	if ((nav_event != GF_NAV_FINGER_DOWN) &&
	    (nav_event != GF_NAV_FINGER_UP)) {
		input_report_key(gf_dev->input, nav_input, 1);
		input_sync(gf_dev->input);
		input_report_key(gf_dev->input, nav_input, 0);
		input_sync(gf_dev->input);
	}
}
#endif

static void gf_kernel_key_input(struct gf_dev *gf_dev, struct gf_key *gf_key)
{
	uint32_t key_input = 0;

	if (gf_key->key == GF_KEY_HOME)
		key_input = GF_KEY_INPUT_HOME;
	else if (gf_key->key == GF_KEY_POWER)
		key_input = GF_KEY_INPUT_POWER;
	else if (gf_key->key == GF_KEY_CAMERA)
		key_input = GF_KEY_INPUT_CAMERA;
	else
		/* add special key define */
		key_input = gf_key->key;

	pr_debug("%s: received key event[%u], key=%d, value=%u\n",
		 __func__, key_input, gf_key->key, gf_key->value);

	if ((gf_key->key == GF_KEY_POWER || gf_key->key == GF_KEY_CAMERA) &&
	    (gf_key->value == 1)) {
		input_report_key(gf_dev->input, key_input, 1);
		input_sync(gf_dev->input);
		input_report_key(gf_dev->input, key_input, 0);
		input_sync(gf_dev->input);
	}

	if (gf_key->key == GF_KEY_HOME) {
		input_report_key(gf_dev->input, key_input, gf_key->value);
		input_sync(gf_dev->input);
	}
}

static long gf_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct gf_dev *gf_dev = filp->private_data;
	void __user *argp = (void __user *)arg;
	struct gf_key gf_key;
#if defined(SUPPORT_NAV_EVENT)
	gf_nav_event_t nav_event = GF_NAV_NONE;
#endif
	int retval = 0;
	u8 netlink_route = NETLINK_TEST;
	struct gf_ioc_chip_info info;

	if (!gf_dev || _IOC_TYPE(cmd) != GF_IOC_MAGIC)
		return -ENOTTY;

	if (_IOC_DIR(cmd) & (_IOC_READ | _IOC_WRITE)) {
		if (!access_ok(argp, _IOC_SIZE(cmd)))
			return -EFAULT;
	}

	mutex_lock(&device_list_lock);
	if (gf_dev->device_available == 0 &&
	    cmd != GF_IOC_ENABLE_POWER && cmd != GF_IOC_DISABLE_POWER) {
		pr_debug("get cmd %d, but sensor is power off currently.\n",
			 _IOC_NR(cmd));
		mutex_unlock(&device_list_lock);
		return -ENODEV;
	}

	switch (cmd) {
	case GF_IOC_INIT:
		pr_debug("%s GF_IOC_INIT\n", __func__);
		if (copy_to_user(argp, &netlink_route, sizeof(u8)))
			retval = -EFAULT;
		break;

	case GF_IOC_EXIT:
		pr_debug("%s GF_IOC_EXIT\n", __func__);
		break;

	case GF_IOC_DISABLE_IRQ:
		pr_debug("%s GF_IOC_DISABEL_IRQ\n", __func__);
		gf_disable_irq(gf_dev);
		break;

	case GF_IOC_ENABLE_IRQ:
		pr_debug("%s GF_IOC_ENABLE_IRQ\n", __func__);
		gf_enable_irq(gf_dev);
		break;

	case GF_IOC_RESET:
		pr_debug("%s GF_IOC_RESET.\n", __func__);
		gf_hw_reset(gf_dev, 3);
		break;

	case GF_IOC_INPUT_KEY_EVENT:
		if (copy_from_user(&gf_key, argp, sizeof(struct gf_key))) {
			pr_debug("Failed to copy input key event from user to kernel\n");
			retval = -EFAULT;
			break;
		}

		gf_kernel_key_input(gf_dev, &gf_key);
		break;

#if defined(SUPPORT_NAV_EVENT)
	case GF_IOC_NAV_EVENT:
		pr_debug("%s GF_IOC_NAV_EVENT\n", __func__);
		if (copy_from_user(&nav_event, argp, sizeof(gf_nav_event_t))) {
			pr_debug("Failed to copy nav event from user to kernel\n");
			retval = -EFAULT;
			break;
		}

		nav_event_input(gf_dev, nav_event);
		break;
#endif

	case GF_IOC_ENABLE_SPI_CLK:
	case GF_IOC_DISABLE_SPI_CLK:
		/* the SPI clocks belong to TrustZone (no AP_CONTROL_CLK) */
		break;

	case GF_IOC_ENABLE_POWER:
		pr_debug("%s GF_IOC_ENABLE_POWER\n", __func__);
		if (gf_dev->device_available == 1)
			pr_debug("Sensor has already powered-on.\n");
		else
			gf_power_on(gf_dev);

		gf_dev->device_available = 1;
		break;

	case GF_IOC_DISABLE_POWER:
		pr_debug("%s GF_IOC_DISABLE_POWER\n", __func__);
		if (gf_dev->device_available == 0)
			pr_debug("Sensor has already powered-off.\n");
		else
			gf_power_off(gf_dev);

		gf_dev->device_available = 0;
		break;

	case GF_IOC_ENTER_SLEEP_MODE:
		pr_debug("%s GF_IOC_ENTER_SLEEP_MODE\n", __func__);
		break;

	case GF_IOC_GET_FW_INFO:
		pr_debug("%s GF_IOC_GET_FW_INFO\n", __func__);
		break;

	case GF_IOC_REMOVE:
		pr_debug("%s GF_IOC_REMOVE\n", __func__);
		break;

	case GF_IOC_CHIP_INFO:
		pr_debug("%s GF_IOC_CHIP_INFO\n", __func__);
		if (copy_from_user(&info, argp, sizeof(struct gf_ioc_chip_info))) {
			retval = -EFAULT;
			break;
		}

		pr_debug("vendor_id : 0x%x\n", info.vendor_id);
		pr_debug("mode : 0x%x\n", info.mode);
		pr_debug("operation: 0x%x\n", info.operation);
		break;

	default:
		pr_warn("unsupport cmd:0x%x\n", cmd);
		retval = -ENOTTY;
		break;
	}

	mutex_unlock(&device_list_lock);
	return retval;
}

#ifdef CONFIG_COMPAT
static long gf_compat_ioctl(struct file *filp, unsigned int cmd,
			    unsigned long arg)
{
	return gf_ioctl(filp, cmd, (unsigned long)compat_ptr(arg));
}
#endif /* CONFIG_COMPAT */

static irqreturn_t gf_irq(int irq, void *handle)
{
#if defined(GF_NETLINK_ENABLE)
	char temp[4] = { 0x0 };

	temp[0] = GF_NET_EVENT_IRQ;
	pr_debug("%s enter\n", __func__);
	if (fp_wakelock)
		__pm_wakeup_event(fp_wakelock, WAKELOCK_HOLD_TIME);
	gf_sendnlmsg(temp);
#endif
	return IRQ_HANDLED;
}

static int gf_open(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf_dev;
	int status = -ENXIO;
	int rc;

	mutex_lock(&device_list_lock);

	list_for_each_entry(gf_dev, &device_list, device_entry) {
		if (gf_dev->devt == inode->i_rdev) {
			pr_debug("Found\n");
			status = 0;
			break;
		}
	}

	if (status) {
		pr_debug("No device for minor %d\n", iminor(inode));
		mutex_unlock(&device_list_lock);
		return status;
	}

	/* stock: the GPIOs and the interrupt belong to the opener */
	if (gf_dev->users) {
		dev_err(&gf_dev->spi->dev, "already open\n");
		mutex_unlock(&device_list_lock);
		return -EPERM;
	}

	rc = gpio_request(gf_dev->reset_gpio, "gpio-reset");
	if (rc) {
		dev_err(&gf_dev->spi->dev,
			"Failed to request RESET GPIO. rc = %d\n", rc);
		mutex_unlock(&device_list_lock);
		return -EPERM;
	}
	dev_info(&gf_dev->spi->dev, "requestd RESET GPIO = %d\n",
		 gf_dev->reset_gpio);
	gpio_direction_output(gf_dev->reset_gpio, 0);

	rc = gpio_request(gf_dev->irq_gpio, "gpio-irq");
	if (rc) {
		dev_err(&gf_dev->spi->dev,
			"Failed to request IRQ GPIO %d . rc = %d\n",
			gf_dev->irq_gpio, rc);
		goto err_reset_gpio;
	}
	gpio_direction_input(gf_dev->irq_gpio);
	gf_dev->gpios_requested = true;

	rc = request_threaded_irq(gf_dev->irq, NULL, gf_irq,
				  IRQF_TRIGGER_RISING | IRQF_ONESHOT,
				  "gf", gf_dev);
	if (rc) {
		dev_err(&gf_dev->spi->dev, "Failed to request irq %d: %d\n",
			gf_dev->irq, rc);
		goto err_gpios;
	}
	gf_dev->irq_requested = true;

	enable_irq_wake(gf_dev->irq);
	gf_dev->irq_enabled = 1;
	gf_disable_irq(gf_dev);

	gf_dev->users++;
	filp->private_data = gf_dev;
	nonseekable_open(inode, filp);
	pr_debug("Succeed to open device. irq = %d\n", gf_dev->irq);

	mutex_unlock(&device_list_lock);

	return 0;

err_gpios:
	gf_dev->gpios_requested = false;
	gpio_free(gf_dev->irq_gpio);
err_reset_gpio:
	gpio_free(gf_dev->reset_gpio);
	mutex_unlock(&device_list_lock);

	return -EPERM;
}

static void gf_release_irq(struct gf_dev *gf_dev)
{
	if (!gf_dev->irq_requested)
		return;

	gf_disable_irq(gf_dev);
	disable_irq_wake(gf_dev->irq);
	free_irq(gf_dev->irq, gf_dev);
	gf_dev->irq_requested = false;
}

static int gf_release(struct inode *inode, struct file *filp)
{
	struct gf_dev *gf_dev;

	pr_debug("%s\n", __func__);

	mutex_lock(&device_list_lock);

	gf_dev = filp->private_data;
	filp->private_data = NULL;

	if (gf_dev->users)
		gf_dev->users--;

	if (!gf_dev->users) {
		pr_debug("disble_irq. irq = %d\n", gf_dev->irq);
		/* power off the sensor */
		gf_dev->device_available = 0;
		gf_release_irq(gf_dev);
		gf_cleanup(gf_dev);
		gf_power_off(gf_dev);
	}

	mutex_unlock(&device_list_lock);

	return 0;
}

static const struct file_operations gf_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = gf_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = gf_compat_ioctl,
#endif /* CONFIG_COMPAT */
	.open = gf_open,
	.release = gf_release,
};

static int gf_probe(struct platform_device *pdev)
{
	struct gf_dev *gf_dev = &gf;
	unsigned long minor;
	struct device *dev;
	int status;
	int i;

	/* Initialize the driver data */
	INIT_LIST_HEAD(&gf_dev->device_entry);
	gf_dev->spi = pdev;
	gf_dev->irq_gpio = -EINVAL;
	gf_dev->reset_gpio = -EINVAL;
	gf_dev->device_available = 0;
	gf_dev->users = 0;
	gf_dev->devt = 0;
	gf_dev->input = NULL;
	gf_dev->gpios_requested = false;
	gf_dev->irq_requested = false;
	gf_dev->irq_enabled = 0;
	gf_dev->vreg = NULL;
	gf_dev->vreg_enabled = false;

	status = gf_parse_dts(gf_dev);
	if (status)
		return status;

	/* before anything is registered, so a deferral needs no unwinding */
	gf_dev->irq = gf_irq_num(gf_dev);
	if (gf_dev->irq == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (gf_dev->irq < 0) {
		pr_err("no irq for gpio %d: %d\n", gf_dev->irq_gpio,
		       gf_dev->irq);
		return gf_dev->irq;
	}

	/* input device subsystem */
	gf_dev->input = input_allocate_device();
	if (!gf_dev->input) {
		pr_err("%s, failed to allocate input device\n", __func__);
		return -ENOMEM;
	}

	for (i = 0; i < ARRAY_SIZE(maps); i++)
		input_set_capability(gf_dev->input, maps[i].type, maps[i].code);

	gf_dev->input->name = GF_INPUT_NAME;
	status = input_register_device(gf_dev->input);
	if (status) {
		pr_err("failed to register input device\n");
		input_free_device(gf_dev->input);
		gf_dev->input = NULL;
		return status;
	}

	status = gf_regulator_enable(gf_dev);
	if (status)
		goto error_input;

	fp_wakelock = wakeup_source_register(&pdev->dev, "fp_wakelock");
	if (!fp_wakelock) {
		pr_err("create fp wakelock failed.\n");
		status = -ENOMEM;
		goto error_regulator;
	}

	mutex_lock(&device_list_lock);
	minor = find_first_zero_bit(minors, N_SPI_MINORS);
	if (minor >= N_SPI_MINORS) {
		dev_dbg(&pdev->dev, "no minor number available!\n");
		mutex_unlock(&device_list_lock);
		status = -ENODEV;
		goto error_wakelock;
	}

	gf_dev->devt = MKDEV(SPIDEV_MAJOR, minor);
	dev = device_create(gf_class, &pdev->dev, gf_dev->devt, gf_dev,
			    GF_DEV_NAME);
	if (IS_ERR(dev)) {
		status = PTR_ERR(dev);
		gf_dev->devt = 0;
		mutex_unlock(&device_list_lock);
		goto error_wakelock;
	}
	set_bit(minor, minors);
	list_add(&gf_dev->device_entry, &device_list);
	mutex_unlock(&device_list_lock);

	platform_set_drvdata(pdev, gf_dev);
	pr_debug("version V%d.%d.%02d\n", VER_MAJOR, VER_MINOR, PATCH_LEVEL);

	return 0;

error_wakelock:
	wakeup_source_unregister(fp_wakelock);
	fp_wakelock = NULL;
error_regulator:
	gf_regulator_disable(gf_dev);
error_input:
	input_unregister_device(gf_dev->input);
	gf_dev->input = NULL;
	gf_dev->device_available = 0;

	return status;
}

static void gf_remove(struct platform_device *pdev)
{
	struct gf_dev *gf_dev = &gf;

	/* make sure ops on existing fds can abort cleanly */
	mutex_lock(&device_list_lock);
	gf_release_irq(gf_dev);
	gf_cleanup(gf_dev);
	mutex_unlock(&device_list_lock);

	wakeup_source_unregister(fp_wakelock);
	fp_wakelock = NULL;

	if (gf_dev->input) {
		input_unregister_device(gf_dev->input);
		gf_dev->input = NULL;
	}

	gf_regulator_disable(gf_dev);

	/* prevent new opens */
	mutex_lock(&device_list_lock);
	list_del(&gf_dev->device_entry);
	device_destroy(gf_class, gf_dev->devt);
	clear_bit(MINOR(gf_dev->devt), minors);
	gf_dev->devt = 0;
	mutex_unlock(&device_list_lock);
}

static int __maybe_unused gf_suspend(struct device *dev)
{
	struct gf_dev *gf_dev = dev_get_drvdata(dev);

	if (gf_dev && gf_dev->vreg && gf_dev->vreg_enabled)
		regulator_set_load(gf_dev->vreg, 0);

	return 0;
}

static int __maybe_unused gf_resume(struct device *dev)
{
	struct gf_dev *gf_dev = dev_get_drvdata(dev);

	if (gf_dev && gf_dev->vreg && gf_dev->vreg_enabled)
		regulator_set_load(gf_dev->vreg, GF_VREG_LOAD_UA);

	return 0;
}

static SIMPLE_DEV_PM_OPS(gf_pm_ops, gf_suspend, gf_resume);

static const struct of_device_id gx_match_table[] = {
	{ .compatible = GF_SPIDEV_NAME },
	{},
};
MODULE_DEVICE_TABLE(of, gx_match_table);

static struct platform_driver gf_driver = {
	.driver = {
		.name = GF_DEV_NAME,
		.of_match_table = gx_match_table,
		.pm = &gf_pm_ops,
		/*
		 * An open /dev/goodix_fp keeps using the input device, IRQ
		 * and GPIOs that remove() gives back: no manual unbind.
		 */
		.suppress_bind_attrs = true,
	},
	.probe = gf_probe,
	.remove = gf_remove,
};

static int __init gf_init(void)
{
	int status;

	/*
	 * Claim our 256 reserved device numbers. Then register a class
	 * that will key udev/mdev to add/remove /dev nodes. Last, register
	 * the driver which manages those device numbers.
	 */
	BUILD_BUG_ON(N_SPI_MINORS > 256);

#ifdef GF_NETLINK_ENABLE
	status = gf_netlink_init();
	if (status)
		return status;
#endif

	status = register_chrdev(SPIDEV_MAJOR, CHRD_DRIVER_NAME, &gf_fops);
	if (status < 0) {
		pr_warn("Failed to register char device!\n");
		goto err_netlink;
	}
	SPIDEV_MAJOR = status;

	gf_class = class_create(CLASS_NAME);
	if (IS_ERR(gf_class)) {
		status = PTR_ERR(gf_class);
		pr_warn("Failed to create class.\n");
		goto err_chrdev;
	}

	status = platform_driver_register(&gf_driver);
	if (status < 0) {
		pr_warn("Failed to register SPI driver.\n");
		goto err_class;
	}

	pr_debug("goodix status = 0x%x\n", status);

	return 0;

err_class:
	class_destroy(gf_class);
err_chrdev:
	unregister_chrdev(SPIDEV_MAJOR, CHRD_DRIVER_NAME);
err_netlink:
#ifdef GF_NETLINK_ENABLE
	gf_netlink_exit();
#endif
	return status;
}
module_init(gf_init);

static void __exit gf_exit(void)
{
	platform_driver_unregister(&gf_driver);
	class_destroy(gf_class);
	unregister_chrdev(SPIDEV_MAJOR, CHRD_DRIVER_NAME);
#ifdef GF_NETLINK_ENABLE
	gf_netlink_exit();
#endif
}
module_exit(gf_exit);

MODULE_DESCRIPTION("fingerprint sensor device driver");
MODULE_LICENSE("GPL v2");
