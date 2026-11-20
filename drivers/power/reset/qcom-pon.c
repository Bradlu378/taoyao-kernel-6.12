// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2017-18 Linaro Limited

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/reboot.h>
#include <linux/reboot-mode.h>
#include <linux/regmap.h>

#define PON_SOFT_RB_SPARE		0x8f

#define GEN1_REASON_SHIFT		2
#define GEN2_REASON_SHIFT		1

#define NO_REASON_SHIFT			0

#define PON_REV2			0x01
#define PON_PERPH_SUBTYPE		0x05
#define  PON_SUBTYPE_PRIMARY		0x01
#define  PON_SUBTYPE_SECONDARY		0x02

/*
 * S1 (bark) / S2 (reset) timers of the KPDPWR + RESIN (power + volume down)
 * combination, programmed from a msm-5.4 style "qcom,pon_3" child with
 * qcom,pon-type = <3> (PON_POWER_ON_TYPE_KPDPWR_RESIN). The KPDPWR and RESIN
 * lines themselves are set up by their pm8941-pwrkey nodes.
 */
#define PON_TYPE_KPDPWR_RESIN		3
#define PON_KPDPWR_RESIN_S1_TIMER	0x48
#define PON_S1_TIMER			0x0
#define  PON_S1_TIMER_MASK		GENMASK(3, 0)
#define PON_S2_TIMER			0x1
#define  PON_S2_TIMER_MASK		GENMASK(2, 0)
#define PON_S2_CNTL			0x2
#define  PON_S2_CNTL_TYPE_MASK		GENMASK(3, 0)
#define PON_S2_CNTL2			0x3
#define  PON_S2_CNTL_EN			BIT(7)
#define PON_S1_TIMER_MAX_MS		10256
#define PON_S2_TIMER_MAX_MS		2000
#define PON_RESET_TYPE_MAX		0xf

/* S1 timer settings in ms, indexed by the S1_TIMER register value */
static const u32 pon_s1_delay_ms[] = {
	0, 32, 56, 80, 138, 184, 272, 408, 608, 904, 1352, 2048, 3072, 4480,
	6720, 10256
};

struct pm8916_pon {
	struct device *dev;
	struct regmap *regmap;
	u32 baseaddr;
	struct reboot_mode_driver reboot_mode;
	long reason_shift;
};

static int pm8916_reboot_mode_write(struct reboot_mode_driver *reboot,
				    unsigned int magic)
{
	struct pm8916_pon *pon = container_of
			(reboot, struct pm8916_pon, reboot_mode);
	int ret;

	ret = regmap_update_bits(pon->regmap,
				 pon->baseaddr + PON_SOFT_RB_SPARE,
				 GENMASK(7, pon->reason_shift),
				 magic << pon->reason_shift);
	if (ret < 0)
		dev_err(pon->dev, "update reboot mode bits failed\n");

	return ret;
}

/*
 * Same register sequence as msm-5.4 qpnp_config_reset(): disable S2, set the
 * S1/S2 timers and the S2 reset type, enable S2 again. qcom,support-reset =
 * <0> only disables the S2 reset; no qcom,support-reset leaves it as is.
 */
static int pm8916_pon_config_combo_reset(struct pm8916_pon *pon,
					 struct device_node *np)
{
	unsigned int base = pon->baseaddr + PON_KPDPWR_RESIN_S1_TIMER;
	unsigned int subtype, rev, s2_en_reg, s1_val, s2_val = 0;
	u32 support_reset, s1_timer_ms, s2_timer_ms, s2_type;
	int ret;

	if (of_property_read_u32(np, "qcom,support-reset", &support_reset))
		return 0;

	ret = regmap_read(pon->regmap, pon->baseaddr + PON_PERPH_SUBTYPE,
			  &subtype);
	if (ret)
		return ret;

	ret = regmap_read(pon->regmap, pon->baseaddr + PON_REV2, &rev);
	if (ret)
		return ret;

	/* Only a GEN1 PON of revision 0 has the S2 enable bit in S2_CNTL */
	if ((subtype == PON_SUBTYPE_PRIMARY ||
	     subtype == PON_SUBTYPE_SECONDARY) && !rev)
		s2_en_reg = base + PON_S2_CNTL;
	else
		s2_en_reg = base + PON_S2_CNTL2;

	if (!support_reset)
		return regmap_update_bits(pon->regmap, s2_en_reg,
					  PON_S2_CNTL_EN, 0);

	if (of_property_read_u32(np, "qcom,s1-timer", &s1_timer_ms) ||
	    s1_timer_ms > PON_S1_TIMER_MAX_MS ||
	    of_property_read_u32(np, "qcom,s2-timer", &s2_timer_ms) ||
	    s2_timer_ms > PON_S2_TIMER_MAX_MS ||
	    of_property_read_u32(np, "qcom,s2-type", &s2_type) ||
	    s2_type > PON_RESET_TYPE_MAX)
		return -EINVAL;

	ret = regmap_update_bits(pon->regmap, s2_en_reg, PON_S2_CNTL_EN, 0);
	if (ret)
		return ret;

	usleep_range(100, 120);

	for (s1_val = 0; s1_val < ARRAY_SIZE(pon_s1_delay_ms) - 1; s1_val++)
		if (s1_timer_ms <= pon_s1_delay_ms[s1_val])
			break;

	ret = regmap_update_bits(pon->regmap, base + PON_S1_TIMER,
				 PON_S1_TIMER_MASK, s1_val);
	if (ret)
		return ret;

	if (s2_timer_ms)
		s2_val = ilog2(s2_timer_ms / 10 + 1);

	ret = regmap_update_bits(pon->regmap, base + PON_S2_TIMER,
				 PON_S2_TIMER_MASK, s2_val);
	if (ret)
		return ret;

	ret = regmap_update_bits(pon->regmap, base + PON_S2_CNTL,
				 PON_S2_CNTL_TYPE_MASK, s2_type);
	if (ret)
		return ret;

	return regmap_update_bits(pon->regmap, s2_en_reg, PON_S2_CNTL_EN,
				  PON_S2_CNTL_EN);
}

static void pm8916_pon_config_resets(struct pm8916_pon *pon)
{
	u32 pon_type;
	int ret;

	for_each_available_child_of_node_scoped(pon->dev->of_node, child) {
		/* The pwrkey/resin device nodes are not stock qcom,pon_N nodes */
		if (of_property_present(child, "compatible") ||
		    of_property_read_u32(child, "qcom,pon-type", &pon_type) ||
		    pon_type != PON_TYPE_KPDPWR_RESIN)
			continue;

		/* A bad combo setup must not cost the power and volume keys */
		ret = pm8916_pon_config_combo_reset(pon, child);
		if (ret)
			dev_err(pon->dev, "failed to configure %pOFn reset: %d\n",
				child, ret);
	}
}

static void pm8916_pon_wakeup_release(void *dev)
{
	device_init_wakeup(dev, false);
}

/*
 * Register a single wakeup source on the parent pon_hlos@1300 device to match
 * vendor sepolicy sysfs_wakeup labeling for pwrkey and resin.
 */
static void pm8916_pon_init_wakeup(struct device *dev)
{
	int error;

	if (!IS_ENABLED(CONFIG_POWER_RESET_QCOM_PON_PARENT_WAKEUP))
		return;

	error = device_init_wakeup(dev, true);
	if (!error)
		error = devm_add_action_or_reset(dev, pm8916_pon_wakeup_release,
						 dev);
	if (error) {
		/* Not wakeup capable: the keys use wakeup sources of their own */
		device_init_wakeup(dev, false);
		dev_warn(dev, "no PON wakeup source: %d\n", error);
	}
}

static int pm8916_pon_probe(struct platform_device *pdev)
{
	struct pm8916_pon *pon;
	long reason_shift;
	int error;

	pon = devm_kzalloc(&pdev->dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;

	pon->dev = &pdev->dev;

	pon->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!pon->regmap) {
		dev_err(&pdev->dev, "failed to locate regmap\n");
		return -ENODEV;
	}

	error = of_property_read_u32(pdev->dev.of_node, "reg",
				     &pon->baseaddr);
	if (error)
		return error;

	reason_shift = (long)of_device_get_match_data(&pdev->dev);

	if (reason_shift != NO_REASON_SHIFT) {
		pon->reboot_mode.dev = &pdev->dev;
		pon->reason_shift = reason_shift;
		pon->reboot_mode.write = pm8916_reboot_mode_write;
		error = devm_reboot_mode_register(&pdev->dev, &pon->reboot_mode);
		if (error) {
			dev_err(&pdev->dev, "can't register reboot mode\n");
			return error;
		}
	}

	platform_set_drvdata(pdev, pon);

	pm8916_pon_config_resets(pon);

	pm8916_pon_init_wakeup(&pdev->dev);

	return devm_of_platform_populate(&pdev->dev);
}

static const struct of_device_id pm8916_pon_id_table[] = {
	{ .compatible = "qcom,pm8916-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8941-pon", .data = (void *)NO_REASON_SHIFT },
	{ .compatible = "qcom,pms405-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8998-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ .compatible = "qcom,pmk8350-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8916_pon_id_table);

static struct platform_driver pm8916_pon_driver = {
	.probe = pm8916_pon_probe,
	.driver = {
		.name = "pm8916-pon",
		.of_match_table = pm8916_pon_id_table,
	},
};
module_platform_driver(pm8916_pon_driver);

MODULE_DESCRIPTION("pm8916 Power On driver");
MODULE_LICENSE("GPL v2");
