// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * platform indepent driver interface
 *
 * Coypritht (c) 2017 Goodix
 */
#define pr_fmt(fmt)	"gf_platform: " fmt

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/gpio.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/platform_device.h>

#include "gf_spi.h"

/* Propagate -EPROBE_DEFER when pinctrl probes after this module. */
static int gf_gpio_err(int gpio)
{
	return gpio == -EPROBE_DEFER ? -EPROBE_DEFER : -EPERM;
}

int gf_parse_dts(struct gf_dev *gf_dev)
{
	struct device_node *np = gf_dev->spi->dev.of_node;

	/* get reset resource */
	gf_dev->reset_gpio = of_get_named_gpio(np, "goodix,gpio-reset", 0);
	if (!gpio_is_valid(gf_dev->reset_gpio)) {
		if (gf_dev->reset_gpio != -EPROBE_DEFER)
			pr_err("RESET GPIO is invalid: %d\n", gf_dev->reset_gpio);
		return gf_gpio_err(gf_dev->reset_gpio);
	}
	pr_debug("gf::gpio-reset:%d\n", gf_dev->reset_gpio);

	/* get irq resource */
	gf_dev->irq_gpio = of_get_named_gpio(np, "goodix,gpio-irq", 0);
	if (!gpio_is_valid(gf_dev->irq_gpio)) {
		if (gf_dev->irq_gpio != -EPROBE_DEFER)
			pr_err("IRQ GPIO is invalid: %d\n", gf_dev->irq_gpio);
		return gf_gpio_err(gf_dev->irq_gpio);
	}
	pr_debug("gf::irq_gpio:%d\n", gf_dev->irq_gpio);

	return 0;
}

/* gives back the GPIOs gf_open() took; never frees one it did not request */
void gf_cleanup(struct gf_dev *gf_dev)
{
	if (!gf_dev->gpios_requested)
		return;

	if (gpio_is_valid(gf_dev->irq_gpio))
		gpio_free(gf_dev->irq_gpio);

	if (gpio_is_valid(gf_dev->reset_gpio))
		gpio_free(gf_dev->reset_gpio);

	gf_dev->gpios_requested = false;
}

/* the rail stays on from probe (stock); power on is only the settle time */
int gf_power_on(struct gf_dev *gf_dev)
{
	msleep(10);
	return 0;
}

int gf_power_off(struct gf_dev *gf_dev)
{
	return 0;
}

int gf_hw_reset(struct gf_dev *gf_dev, unsigned int delay_ms)
{
	if (!gf_dev) {
		pr_info("Input buff is NULL.\n");
		return -EPERM;
	}

	gpio_direction_output(gf_dev->reset_gpio, 0);
	usleep_range(3000, 3500);
	gpio_set_value(gf_dev->reset_gpio, 1);
	if (delay_ms)
		fsleep(delay_ms * 1000);
	pr_debug("%s\n", __func__);

	return 0;
}

int gf_irq_num(struct gf_dev *gf_dev)
{
	if (!gf_dev) {
		pr_info("Input buff is NULL.\n");
		return -EPERM;
	}

	return gpio_to_irq(gf_dev->irq_gpio);
}
