// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 *
 * Battery state of charge (socd) sensor of the msm-5.4 kernel of the
 * Xiaomi taoyao, ported to the Linux 6.12 thermal API. The sensor value is
 * the battery depletion in percent (100 - capacity) of the "battery" power
 * supply; of_thermal_handle_trip_temp() became thermal_zone_device_update()
 * and the msm-5.4 "disable-thermal-zone" property is honoured.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#include "thermal_zone_internal.h"

#define BCL_DRIVER_NAME       "bcl_soc_peripheral"

struct bcl_device {
	struct device				*dev;
	struct notifier_block			psy_nb;
	struct work_struct			soc_eval_work;
	long					trip_temp;
	int					trip_val;
	struct mutex				state_trans_lock;
	bool					irq_enabled;
	bool					removing;
	bool					psy_nb_registered;
	struct mutex				psy_lock;
	struct power_supply			*batt_psy;
	struct thermal_zone_device		*tz_dev;
};

static int bcl_set_soc(struct thermal_zone_device *tz, int low, int high)
{
	struct bcl_device *bcl_perph = thermal_zone_device_priv(tz);

	mutex_lock(&bcl_perph->state_trans_lock);
	if (high == bcl_perph->trip_temp)
		goto unlock_and_exit;

	pr_debug("socd threshold:%d\n", high);
	bcl_perph->trip_temp = high;
	if (high == INT_MAX) {
		bcl_perph->irq_enabled = false;
		goto unlock_and_exit;
	}
	bcl_perph->irq_enabled = true;
	if (!bcl_perph->removing)
		schedule_work(&bcl_perph->soc_eval_work);

unlock_and_exit:
	mutex_unlock(&bcl_perph->state_trans_lock);
	return 0;
}

static int bcl_read_soc_val(struct bcl_device *bcl_perph, int *val)
{
	union power_supply_propval ret = {0,};
	int err = 0;

	*val = 0;
	mutex_lock(&bcl_perph->psy_lock);
	if (!bcl_perph->batt_psy)
		bcl_perph->batt_psy = power_supply_get_by_name("battery");
	if (!bcl_perph->batt_psy) {
		mutex_unlock(&bcl_perph->psy_lock);
		return -EAGAIN;
	}
	err = power_supply_get_property(bcl_perph->batt_psy,
			POWER_SUPPLY_PROP_CAPACITY, &ret);
	if (err) {
		mutex_unlock(&bcl_perph->psy_lock);
		pr_err("battery percentage read error:%d\n",
			err);
		return err;
	}
	*val = 100 - ret.intval;
	mutex_unlock(&bcl_perph->psy_lock);
	pr_debug("soc:%d\n", *val);

	return err;
}

static int bcl_read_soc(struct thermal_zone_device *tz, int *val)
{
	return bcl_read_soc_val(thermal_zone_device_priv(tz), val);
}

static const struct thermal_zone_device_ops bcl_soc_ops = {
	.get_temp = bcl_read_soc,
	.set_trips = bcl_set_soc,
	.change_mode = qti_tz_change_mode,
};

static void bcl_evaluate_soc(struct work_struct *work)
{
	struct bcl_device *bcl_perph = container_of(work, struct bcl_device,
						    soc_eval_work);
	struct thermal_zone_device *tz = READ_ONCE(bcl_perph->tz_dev);
	int battery_depletion;

	if (!tz)
		return;

	if (bcl_read_soc_val(bcl_perph, &battery_depletion))
		return;

	mutex_lock(&bcl_perph->state_trans_lock);
	if (!bcl_perph->irq_enabled)
		goto eval_exit;
	if (battery_depletion < bcl_perph->trip_temp)
		goto eval_exit;

	bcl_perph->trip_val = battery_depletion;
	mutex_unlock(&bcl_perph->state_trans_lock);
	thermal_zone_device_update(tz, THERMAL_TRIP_VIOLATED);

	return;
eval_exit:
	mutex_unlock(&bcl_perph->state_trans_lock);
}

static int battery_supply_callback(struct notifier_block *nb,
			unsigned long event, void *data)
{
	struct power_supply *psy = data;
	struct bcl_device *bcl_perph = container_of(nb, struct bcl_device,
						    psy_nb);

	if (!psy->desc->name || strcmp(psy->desc->name, "battery"))
		return NOTIFY_OK;
	schedule_work(&bcl_perph->soc_eval_work);

	return NOTIFY_OK;
}

/* See bcl_pmic5.c: msm-5.4 of-thermal "disable-thermal-zone" support */
static void bcl_soc_apply_dt_zone_mode(struct thermal_zone_device *tz)
{
	struct device_node *zones, *zone;
	bool disable = false;

	for_each_node_by_name(zones, "thermal-zones") {
		zone = of_get_child_by_name(zones, thermal_zone_device_type(tz));
		if (zone) {
			disable = of_property_read_bool(zone,
							"disable-thermal-zone");
			of_node_put(zone);
			of_node_put(zones);
			break;
		}
	}

	if (disable) {
		pr_debug("%s disabled by devicetree\n",
			 thermal_zone_device_type(tz));
		thermal_zone_device_disable(tz);
	}
}

static void bcl_soc_cleanup(struct bcl_device *bcl_perph)
{
	struct thermal_zone_device *tz;

	/* No new evaluation from the power supply class... */
	if (bcl_perph->psy_nb_registered) {
		power_supply_unreg_notifier(&bcl_perph->psy_nb);
		bcl_perph->psy_nb_registered = false;
	}
	/* ...nor from set_trips(), then wait for the one in flight */
	mutex_lock(&bcl_perph->state_trans_lock);
	bcl_perph->removing = true;
	tz = bcl_perph->tz_dev;
	WRITE_ONCE(bcl_perph->tz_dev, NULL);
	mutex_unlock(&bcl_perph->state_trans_lock);
	cancel_work_sync(&bcl_perph->soc_eval_work);
	if (tz)
		devm_thermal_of_zone_unregister(bcl_perph->dev, tz);
	if (bcl_perph->batt_psy) {
		power_supply_put(bcl_perph->batt_psy);
		bcl_perph->batt_psy = NULL;
	}
}

static void bcl_soc_remove(struct platform_device *pdev)
{
	bcl_soc_cleanup(platform_get_drvdata(pdev));
}

static int bcl_soc_probe(struct platform_device *pdev)
{
	struct bcl_device *bcl_perph;
	struct thermal_zone_device *tz;
	int ret;

	bcl_perph = devm_kzalloc(&pdev->dev, sizeof(*bcl_perph), GFP_KERNEL);
	if (!bcl_perph)
		return -ENOMEM;

	mutex_init(&bcl_perph->state_trans_lock);
	mutex_init(&bcl_perph->psy_lock);
	bcl_perph->dev = &pdev->dev;
	INIT_WORK(&bcl_perph->soc_eval_work, bcl_evaluate_soc);
	platform_set_drvdata(pdev, bcl_perph);

	bcl_perph->psy_nb.notifier_call = battery_supply_callback;
	ret = power_supply_reg_notifier(&bcl_perph->psy_nb);
	if (ret < 0) {
		pr_err("soc notifier registration error. defer. err:%d\n",
			ret);
		return -EPROBE_DEFER;
	}
	bcl_perph->psy_nb_registered = true;

	tz = devm_thermal_of_zone_register(&pdev->dev, 0, bcl_perph,
					   &bcl_soc_ops);
	if (IS_ERR(tz)) {
		ret = PTR_ERR(tz);
		pr_err("soc TZ register failed. err:%d\n", ret);
		bcl_soc_cleanup(bcl_perph);
		return ret;
	}
	mutex_lock(&bcl_perph->state_trans_lock);
	WRITE_ONCE(bcl_perph->tz_dev, tz);
	mutex_unlock(&bcl_perph->state_trans_lock);
	bcl_soc_apply_dt_zone_mode(tz);
	thermal_zone_device_update(tz, THERMAL_DEVICE_UP);
	schedule_work(&bcl_perph->soc_eval_work);

	return 0;
}

static const struct of_device_id bcl_match[] = {
	{
		.compatible = "qcom,msm-bcl-soc",
	},
	{},
};
MODULE_DEVICE_TABLE(of, bcl_match);

static struct platform_driver bcl_driver = {
	.probe  = bcl_soc_probe,
	.remove = bcl_soc_remove,
	.driver = {
		.name           = BCL_DRIVER_NAME,
		.of_match_table = bcl_match,
	},
};

module_platform_driver(bcl_driver);
MODULE_DESCRIPTION("QTI battery state of charge BCL sensor driver");
MODULE_LICENSE("GPL v2");
