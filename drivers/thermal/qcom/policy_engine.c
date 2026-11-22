// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020-2021, The Linux Foundation. All rights reserved.
 *
 * RDPM policy engine sensor of the msm-5.4 kernel of the Xiaomi taoyao,
 * ported to the Linux 6.12 thermal API: the sensor value is the mitigation
 * table index recommended by the hardware, of_thermal_handle_trip_temp()
 * became thermal_zone_device_update().
 */

#include <linux/err.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/thermal.h>

#include "thermal_zone_internal.h"

#define PE_SENS_DRIVER		"policy-engine-sensor"
#define PE_INT_ENABLE_OFFSET	0x530
#define PE_STATUS_OFFSET	0x590
#define PE_INT_STATUS_OFFSET	0x620
#define PE_INT_STATUS1_OFFSET	0x630
#define PE_INTR_CFG		0x11000
#define PE_INTR_CLEAR		0x11111
#define PE_STS_CLEAR		0xFFFF
#define PE_READ_MITIGATION_IDX(val) (((val) >> 16) & 0x1F)

struct pe_sensor_data {
	struct device			*dev;
	struct thermal_zone_device	*tz_dev;
	int32_t				high_thresh;
	int32_t				low_thresh;
	int32_t				irq_num;
	void __iomem			*regmap;
	struct mutex			mutex;
};

static int fetch_mitigation_table_idx(struct pe_sensor_data *pe_sens, int *temp)
{
	u32 data;

	data = readl_relaxed(pe_sens->regmap + PE_STATUS_OFFSET);
	*temp = PE_READ_MITIGATION_IDX(data);
	dev_dbg(pe_sens->dev, "PE data:%u index:%d\n", data, *temp);

	return 0;
}

static int pe_sensor_read(struct thermal_zone_device *tz, int *temp)
{
	return fetch_mitigation_table_idx(thermal_zone_device_priv(tz), temp);
}

static int pe_sensor_set_trips(struct thermal_zone_device *tz, int low,
			       int high)
{
	struct pe_sensor_data *pe_sens = thermal_zone_device_priv(tz);

	mutex_lock(&pe_sens->mutex);
	if (pe_sens->high_thresh == high &&
		pe_sens->low_thresh == low)
		goto unlock_exit;
	pe_sens->high_thresh = high;
	pe_sens->low_thresh = low;
	dev_dbg(pe_sens->dev, "PE rail set trip. high:%d low:%d\n",
				high, low);

unlock_exit:
	mutex_unlock(&pe_sens->mutex);
	return 0;
}

static const struct thermal_zone_device_ops pe_sensor_ops = {
	.get_temp = pe_sensor_read,
	.set_trips = pe_sensor_set_trips,
	.change_mode = qti_tz_change_mode,
};

static irqreturn_t pe_handle_irq(int irq, void *data)
{
	struct pe_sensor_data *pe_sens = data;
	struct thermal_zone_device *tz;
	int val = 0, ret;

	writel_relaxed(PE_INTR_CLEAR, pe_sens->regmap + PE_INT_STATUS_OFFSET);
	writel_relaxed(PE_STS_CLEAR, pe_sens->regmap + PE_INT_STATUS1_OFFSET);

	ret = fetch_mitigation_table_idx(pe_sens, &val);
	if (ret)
		return IRQ_HANDLED;

	mutex_lock(&pe_sens->mutex);
	dev_dbg(pe_sens->dev, "Policy Engine interrupt fired value:%d\n", val);
	tz = pe_sens->tz_dev;
	if (tz && (val >= pe_sens->high_thresh ||
			val <= pe_sens->low_thresh)) {
		mutex_unlock(&pe_sens->mutex);
		thermal_zone_device_update(tz, THERMAL_TRIP_VIOLATED);
	} else {
		mutex_unlock(&pe_sens->mutex);
	}

	return IRQ_HANDLED;
}

static void pe_sens_disable_irq_wake(void *data)
{
	struct pe_sensor_data *pe_sens = data;

	disable_irq_wake(pe_sens->irq_num);
}

static int pe_sens_device_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct thermal_zone_device *tz;
	struct pe_sensor_data *pe_sens;
	int ret;

	pe_sens = devm_kzalloc(dev, sizeof(*pe_sens), GFP_KERNEL);
	if (!pe_sens)
		return -ENOMEM;
	pe_sens->dev = dev;
	pe_sens->high_thresh = INT_MAX;
	pe_sens->low_thresh = INT_MIN;
	mutex_init(&pe_sens->mutex);

	platform_set_drvdata(pdev, pe_sens);

	pe_sens->regmap = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(pe_sens->regmap)) {
		dev_err(dev, "Couldn't get regmap\n");
		return PTR_ERR(pe_sens->regmap);
	}

	pe_sens->irq_num = platform_get_irq(pdev, 0);
	if (pe_sens->irq_num < 0)
		return pe_sens->irq_num;

	tz = devm_thermal_of_zone_register(dev, 0, pe_sens, &pe_sensor_ops);
	if (IS_ERR(tz)) {
		ret = PTR_ERR(tz);
		if (ret != -ENODEV)
			dev_err(dev, "sensor register failed. ret:%d\n", ret);
		return ret;
	}
	mutex_lock(&pe_sens->mutex);
	pe_sens->tz_dev = tz;
	mutex_unlock(&pe_sens->mutex);

	writel_relaxed(PE_INTR_CFG, pe_sens->regmap + PE_INT_ENABLE_OFFSET);
	writel_relaxed(PE_INTR_CLEAR, pe_sens->regmap + PE_INT_STATUS_OFFSET);
	writel_relaxed(PE_STS_CLEAR, pe_sens->regmap + PE_INT_STATUS1_OFFSET);
	ret = devm_request_threaded_irq(dev, pe_sens->irq_num, NULL,
				pe_handle_irq,
				IRQF_TRIGGER_HIGH | IRQF_ONESHOT,
				dev_name(dev), pe_sens);
	if (ret) {
		dev_err(dev, "Couldn't get irq registered\n");
		return ret;
	}
	if (!enable_irq_wake(pe_sens->irq_num)) {
		ret = devm_add_action_or_reset(dev, pe_sens_disable_irq_wake,
					       pe_sens);
		if (ret)
			return ret;
	}

	dev_dbg(dev, "PE sensor register success\n");

	return 0;
}

static void pe_sens_device_remove(struct platform_device *pdev)
{
	struct pe_sensor_data *pe_sens = platform_get_drvdata(pdev);

	/*
	 * The zone is unregistered by devm before the interrupt is freed:
	 * stop the handler from reporting to it first.
	 */
	disable_irq(pe_sens->irq_num);
	mutex_lock(&pe_sens->mutex);
	pe_sens->tz_dev = NULL;
	mutex_unlock(&pe_sens->mutex);
}

static const struct of_device_id pe_sens_device_match[] = {
	{.compatible = "qcom,policy-engine"},
	{}
};
MODULE_DEVICE_TABLE(of, pe_sens_device_match);

static struct platform_driver pe_sens_device_driver = {
	.probe          = pe_sens_device_probe,
	.remove         = pe_sens_device_remove,
	.driver         = {
		.name   = PE_SENS_DRIVER,
		.of_match_table = pe_sens_device_match,
	},
};

module_platform_driver(pe_sens_device_driver);
MODULE_DESCRIPTION("QTI RDPM policy engine sensor driver");
MODULE_LICENSE("GPL v2");
