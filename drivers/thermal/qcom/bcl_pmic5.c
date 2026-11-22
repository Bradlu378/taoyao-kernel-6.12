// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2018-2021, The Linux Foundation. All rights reserved.
 *
 * PMIC5 battery current limit (BCL) peripheral driver, as used by the
 * Xiaomi taoyao (SM7325) msm-5.4 kernel, ported to the Linux 6.12 thermal
 * API:
 *  - thermal_zone_of_sensor_register() -> devm_thermal_of_zone_register()
 *    with struct thermal_zone_device_ops and thermal_zone_device_priv(),
 *  - of_thermal_handle_trip_temp() -> thermal_zone_device_update(); the
 *    level sensors report the PMIC IRQ status bit as their temperature,
 *    so the core sees the trip as soon as the level interrupt is latched,
 *  - the non-DT "vbat" zone is registered with its three hardware
 *    thresholds as static passive trips,
 *  - the "disable-thermal-zone" DT property of the msm-5.4 of-thermal is
 *    honoured for the zones this driver registers.
 * The sensor ids, zone names, the vbat zone and the shutdown sequence
 * Xiaomi added are the 5.4 ones.
 */

#define pr_fmt(fmt) "%s:%s " fmt, KBUILD_MODNAME, __func__

#include <linux/bits.h>
#include <linux/err.h>
#include <linux/idr.h>
#include <linux/interrupt.h>
#include <linux/ipc_logging.h>
#include <linux/kernel.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/thermal.h>

#include "thermal_zone_internal.h"

#define BCL_DRIVER_NAME       "bcl_pmic5"
#define BCL_MONITOR_EN        0x46
#define BCL_MONITOR_EN_TEMP   0xDA
#define BCL_IRQ_STATUS        0x08
#define BCL_IADC_BF_DGL_CTL   0x59
#define BCL_IADC_BF_DGL_16MS  0x0E

#define BCL_IBAT_HIGH             0x4B
#define BCL_IBAT_TOO_HIGH         0x4C
#define BCL_IBAT_READ             0x86
#define BCL_IBAT_SCALING_UA       78127
#define BCL_IBAT_CCM_SCALING_UA   15625

#define BCL_VBAT_READ         0x76
#define BCL_VBAT_ADC_LOW      0x48
#define BCL_VBAT_COMP_LOW     0x49
#define BCL_VBAT_COMP_TLOW    0x4A
#define BCL_VBAT_CONV_REQ     0x72

#define BCL_IRQ_L0       0x1
#define BCL_IRQ_L1       0x2
#define BCL_IRQ_L2       0x4

/*
 * 49827 = 64.879uV (one bit value) * 3 (voltage divider)
 *		* 256 (8 bit shift for MSB)
 */
#define BCL_VBAT_SCALING_UV   49827
#define BCL_VBAT_NO_READING   127
#define BCL_VBAT_BASE_MV      2000
#define BCL_VBAT_INC_MV       25
#define BCL_VBAT_MAX_MV       3600
#define BCL_VBAT_THRESH_BASE  2250
#define BCL_VBAT_TRIP_CT      3

#define BCL_IBAT_CCM_OFFSET   800
#define BCL_IBAT_CCM_LSB      100
#define BCL_IBAT_CCM_MAX_VAL  14

#define IPC_LOGPAGES          2

#define BCL_IPC(dev, msg, args...)      do { \
			if ((dev) && (dev)->ipc_log) { \
				ipc_log_string((dev)->ipc_log, \
					"[%s]: %s: " msg, \
					current->comm, __func__, args); \
			} \
		} while (0)

enum bcl_dev_type {
	BCL_IBAT_LVL0,
	BCL_IBAT_LVL1,
	BCL_VBAT_LVL0,
	BCL_VBAT_LVL1,
	BCL_VBAT_LVL2,
	BCL_LVL0,
	BCL_LVL1,
	BCL_LVL2,
	BCL_TYPE_MAX,
};

static const char * const bcl_int_names[BCL_TYPE_MAX] = {
	"bcl-ibat-lvl0",
	"bcl-ibat-lvl1",
	"bcl-vbat-lvl0",
	"bcl-vbat-lvl1",
	"bcl-vbat-lvl2",
	"bcl-lvl0",
	"bcl-lvl1",
	"bcl-lvl2",
};

enum bcl_ibat_ext_range_type {
	BCL_IBAT_RANGE_LVL0,
	BCL_IBAT_RANGE_LVL1,
	BCL_IBAT_RANGE_LVL2,
	BCL_IBAT_RANGE_MAX,
};

static const u32 bcl_ibat_ext_ranges[BCL_IBAT_RANGE_MAX] = {
	10,		/* default range factor */
	20,
	25
};

struct bcl_device;

struct bcl_peripheral_data {
	int			irq_num;
	int			status_bit_idx;
	long			trip_thresh;
	int			last_val;
	struct mutex		state_trans_lock;
	bool			irq_enabled;
	enum bcl_dev_type	type;
	struct thermal_zone_device *tz_dev;
	struct bcl_device	*dev;
};

struct bcl_device {
	struct device			*dev;
	struct regmap			*regmap;
	u16				fg_bcl_addr;
	int				id;
	void				*ipc_log;
	bool				ibat_ccm_enabled;
	/*
	 * Per peripheral on 6.12: msm-5.4 kept these two flags in globals,
	 * so the PMIC that probed last decided the scaling of both BCLs.
	 */
	bool				ibat_use_qg_adc;
	bool				no_bit_shift;
	u32				ibat_ext_range_factor;
	struct bcl_peripheral_data	param[BCL_TYPE_MAX];
};

static DEFINE_IDA(bcl_ida);

static int bcl_read_register(struct bcl_device *bcl_perph, u16 reg_offset,
				unsigned int *data)
{
	int ret;

	ret = regmap_read(bcl_perph->regmap,
			  bcl_perph->fg_bcl_addr + reg_offset, data);
	if (ret < 0)
		pr_err("Error reading register 0x%04x err:%d\n",
				bcl_perph->fg_bcl_addr + reg_offset, ret);
	else
		pr_debug("Read register:0x%04x value:0x%02x\n",
				bcl_perph->fg_bcl_addr + reg_offset,
				*data);

	return ret;
}

static int bcl_write_register(struct bcl_device *bcl_perph,
				u16 reg_offset, u8 data)
{
	int ret;
	u16 base;

	if (!bcl_perph) {
		pr_err("BCL device not initialized\n");
		return -EINVAL;
	}
	base = bcl_perph->fg_bcl_addr;
	ret = regmap_write(bcl_perph->regmap, base + reg_offset, data);
	if (ret < 0) {
		pr_err("Error writing register:0x%04x val:0x%02x err:%d\n",
				base + reg_offset, data, ret);
		return ret;
	}
	pr_debug("wrote 0x%02x to 0x%04x\n", data, base + reg_offset);

	return ret;
}

static void convert_adc_to_vbat_thresh_val(struct bcl_device *bcl_perph,
					   int *val)
{
	/*
	 * Threshold register can be bit shifted from ADC MSB.
	 * So the scaling factor is half in those cases.
	 */
	if (bcl_perph->no_bit_shift)
		*val = (*val * BCL_VBAT_SCALING_UV) / 1000;
	else
		*val = (*val * BCL_VBAT_SCALING_UV) / 2000;
}

static void convert_adc_to_vbat_val(int *val)
{
	*val = (*val * BCL_VBAT_SCALING_UV) / 1000;
}

static void convert_ibat_to_adc_val(struct bcl_device *bcl_perph, int *val,
				    int scaling_factor)
{
	/*
	 * Threshold register can be bit shifted from ADC MSB.
	 * So the scaling factor is half in those cases.
	 */
	if (bcl_perph->ibat_use_qg_adc)
		*val = (int)div_s64((s64)*val * 2000 * 2, scaling_factor);
	else if (bcl_perph->no_bit_shift)
		*val = (int)div_s64((s64)*val * 1000 *
				bcl_ibat_ext_ranges[BCL_IBAT_RANGE_LVL0],
				scaling_factor);
	else
		*val = (int)div_s64((s64)*val * 2000 *
				bcl_ibat_ext_ranges[BCL_IBAT_RANGE_LVL0],
				scaling_factor);
}

static void convert_adc_to_ibat_val(struct bcl_device *bcl_perph, int *val,
				    int scaling_factor)
{
	/* Scaling factor will be half if ibat_use_qg_adc is true */
	if (bcl_perph->ibat_use_qg_adc)
		*val = (int)div_s64((s64)*val * scaling_factor, 2 * 1000);
	else
		*val = (int)div_s64((s64)*val * scaling_factor,
				1000 * bcl_ibat_ext_ranges[BCL_IBAT_RANGE_LVL0]);
}

static s8 convert_ibat_to_ccm_val(int ibat)
{
	int val;

	val = (ibat - BCL_IBAT_CCM_OFFSET) / BCL_IBAT_CCM_LSB;

	if (val > BCL_IBAT_CCM_MAX_VAL) {
		pr_err("CCM thresh:%d is invalid, use MAX supported threshold\n",
			ibat);
		val = BCL_IBAT_CCM_MAX_VAL;
	}

	return (s8)val;
}

/* Must be called with bat_data->state_trans_lock held */
static void bcl_irq_set_locked(struct bcl_peripheral_data *bat_data,
			       bool enable)
{
	if (!bat_data->irq_num || bat_data->irq_enabled == enable)
		return;

	if (enable)
		enable_irq(bat_data->irq_num);
	else
		disable_irq_nosync(bat_data->irq_num);
	bat_data->irq_enabled = enable;
	pr_debug("bcl[%s]: %s irq:%d\n", bcl_int_names[bat_data->type],
		 enable ? "enable" : "disable", bat_data->irq_num);
}

static int bcl_set_ibat(struct thermal_zone_device *tz, int low, int high)
{
	int ret = 0, ibat_ua, thresh_value;
	s8 val = 0;
	u16 addr;
	struct bcl_peripheral_data *bat_data = thermal_zone_device_priv(tz);
	struct bcl_device *bcl_perph = bat_data->dev;

	mutex_lock(&bat_data->state_trans_lock);
	thresh_value = high;
	if (bat_data->trip_thresh == thresh_value)
		goto set_trip_exit;

	bcl_irq_set_locked(bat_data, false);
	if (thresh_value == INT_MAX) {
		bat_data->trip_thresh = thresh_value;
		goto set_trip_exit;
	}

	ibat_ua = thresh_value;
	if (bcl_perph->ibat_ccm_enabled)
		convert_ibat_to_adc_val(bcl_perph, &thresh_value,
				BCL_IBAT_CCM_SCALING_UA *
				bcl_perph->ibat_ext_range_factor);
	else
		convert_ibat_to_adc_val(bcl_perph, &thresh_value,
				BCL_IBAT_SCALING_UA *
				bcl_perph->ibat_ext_range_factor);
	val = (s8)thresh_value;
	switch (bat_data->type) {
	case BCL_IBAT_LVL0:
		addr = BCL_IBAT_HIGH;
		pr_debug("ibat high threshold:%d mA ADC:0x%02x\n",
				ibat_ua, (u8)val);
		break;
	case BCL_IBAT_LVL1:
		addr = BCL_IBAT_TOO_HIGH;
		if (bcl_perph->ibat_ccm_enabled)
			val = convert_ibat_to_ccm_val(ibat_ua);
		pr_debug("ibat too high threshold:%d mA ADC:0x%02x\n",
				ibat_ua, (u8)val);
		break;
	default:
		goto set_trip_exit;
	}
	ret = bcl_write_register(bcl_perph, addr, (u8)val);
	if (ret)
		goto set_trip_exit;
	bat_data->trip_thresh = ibat_ua;

	bcl_irq_set_locked(bat_data, true);

set_trip_exit:
	mutex_unlock(&bat_data->state_trans_lock);

	return ret;
}

static int bcl_read_ibat_val(struct bcl_peripheral_data *bat_data,
			     int *adc_value)
{
	int ret;
	unsigned int val = 0;
	struct bcl_device *bcl_perph = bat_data->dev;

	*adc_value = 0;
	ret = bcl_read_register(bcl_perph, BCL_IBAT_READ, &val);
	if (ret)
		return ret;

	/* IBat ADC reading is in 2's compliment form */
	*adc_value = sign_extend32(val, 7);
	if (val == 0) {
		/*
		 * The sensor sometime can read a value 0 if there is
		 * consequtive reads
		 */
		*adc_value = bat_data->last_val;
	} else {
		if (bcl_perph->ibat_ccm_enabled)
			convert_adc_to_ibat_val(bcl_perph, adc_value,
				BCL_IBAT_CCM_SCALING_UA *
				bcl_perph->ibat_ext_range_factor);
		else
			convert_adc_to_ibat_val(bcl_perph, adc_value,
				BCL_IBAT_SCALING_UA *
				bcl_perph->ibat_ext_range_factor);
		bat_data->last_val = *adc_value;
	}
	pr_debug("ibat:%d mA ADC:0x%02x\n", bat_data->last_val, val);
	BCL_IPC(bcl_perph, "ibat:%d mA ADC:0x%02x\n",
		 bat_data->last_val, val);

	return 0;
}

static int bcl_read_ibat(struct thermal_zone_device *tz, int *adc_value)
{
	return bcl_read_ibat_val(thermal_zone_device_priv(tz), adc_value);
}

static int bcl_get_vbat_trip(struct bcl_peripheral_data *bat_data,
			     int idx, int *trip)
{
	int ret;
	unsigned int val = 0;
	u16 addr;

	*trip = 0;
	switch (idx + BCL_VBAT_LVL0) {
	case BCL_VBAT_LVL0:
		addr = BCL_VBAT_ADC_LOW;
		break;
	case BCL_VBAT_LVL1:
		addr = BCL_VBAT_COMP_LOW;
		break;
	case BCL_VBAT_LVL2:
		addr = BCL_VBAT_COMP_TLOW;
		break;
	default:
		return -ENODEV;
	}

	ret = bcl_read_register(bat_data->dev, addr, &val);
	if (ret)
		return ret;

	if (addr == BCL_VBAT_ADC_LOW) {
		*trip = val;
		convert_adc_to_vbat_thresh_val(bat_data->dev, trip);
		pr_debug("vbat trip: %d mV ADC:0x%02x\n", *trip, val);
	} else {
		*trip = BCL_VBAT_THRESH_BASE + val * BCL_VBAT_INC_MV;
		if (*trip > BCL_VBAT_MAX_MV)
			*trip = BCL_VBAT_MAX_MV;
		pr_debug("vbat-%s-low trip: %d mV ADC:0x%02x\n",
				(addr == BCL_VBAT_COMP_LOW) ?
				"too" : "critical",
				*trip, val);
	}

	return 0;
}

static int bcl_read_vbat_val(struct bcl_peripheral_data *bat_data,
			     int *adc_value)
{
	int ret;
	unsigned int val = 0;

	*adc_value = 0;
	ret = bcl_read_register(bat_data->dev, BCL_VBAT_READ, &val);
	if (ret)
		return ret;

	*adc_value = val;
	if (*adc_value == BCL_VBAT_NO_READING) {
		*adc_value = bat_data->last_val;
	} else {
		convert_adc_to_vbat_val(adc_value);
		bat_data->last_val = *adc_value;
	}
	pr_debug("vbat:%d mv\n", bat_data->last_val);
	BCL_IPC(bat_data->dev, "vbat:%d mv ADC:0x%02x\n",
			bat_data->last_val, val);

	return 0;
}

static int bcl_read_vbat_tz(struct thermal_zone_device *tz, int *adc_value)
{
	return bcl_read_vbat_val(thermal_zone_device_priv(tz), adc_value);
}

static const struct thermal_zone_device_ops vbat_tzd_ops = {
	.get_temp = bcl_read_vbat_tz,
};

static const struct thermal_zone_params vbat_tzp = {
	.governor_name = "step_wise",
	.no_hwmon = true,
	.sustainable_power = 0,
	.k_po = 0,
	.k_pu = 0,
	.k_i = 0,
	.k_d = 0,
	.integral_cutoff = 0,
	.slope = 1,
	.offset = 0
};

static int bcl_set_lbat(struct thermal_zone_device *tz, int low, int high)
{
	struct bcl_peripheral_data *bat_data = thermal_zone_device_priv(tz);

	mutex_lock(&bat_data->state_trans_lock);
	bcl_irq_set_locked(bat_data, high != INT_MAX);
	mutex_unlock(&bat_data->state_trans_lock);

	return 0;
}

static int bcl_read_lbat(struct thermal_zone_device *tz, int *adc_value)
{
	int ret;
	int ibat = 0, vbat = 0;
	unsigned int val = 0;
	struct bcl_peripheral_data *bat_data = thermal_zone_device_priv(tz);
	struct bcl_device *bcl_perph = bat_data->dev;

	*adc_value = 0;
	ret = bcl_read_register(bcl_perph, BCL_IRQ_STATUS, &val);
	if (ret)
		return ret;

	switch (bat_data->type) {
	case BCL_LVL0:
		*adc_value = val & BCL_IRQ_L0;
		break;
	case BCL_LVL1:
		*adc_value = val & BCL_IRQ_L1;
		break;
	case BCL_LVL2:
		*adc_value = val & BCL_IRQ_L2;
		break;
	default:
		pr_err("Invalid sensor type:%d\n", bat_data->type);
		return -ENODEV;
	}
	bat_data->last_val = *adc_value;
	pr_debug("lbat:%d val:%d\n", bat_data->type,
			bat_data->last_val);
	if (bcl_perph->param[BCL_IBAT_LVL0].tz_dev)
		bcl_read_ibat_val(&bcl_perph->param[BCL_IBAT_LVL0], &ibat);
	if (bcl_perph->param[BCL_VBAT_LVL0].tz_dev)
		bcl_read_vbat_val(&bcl_perph->param[BCL_VBAT_LVL0], &vbat);
	BCL_IPC(bcl_perph, "LVLbat:%d val:%d\n", bat_data->type,
			bat_data->last_val);

	return 0;
}

static int bcl_lvl_change_mode(struct thermal_zone_device *tz,
			       enum thermal_device_mode mode)
{
	struct bcl_peripheral_data *bat_data = thermal_zone_device_priv(tz);

	/*
	 * A disabled zone never calls set_trips() again, so its level
	 * interrupt is masked here; enabling the zone restores it through
	 * set_trips(), as qti_tz_change_mode() resets the trip window.
	 */
	if (mode == THERMAL_DEVICE_DISABLED) {
		mutex_lock(&bat_data->state_trans_lock);
		bcl_irq_set_locked(bat_data, false);
		mutex_unlock(&bat_data->state_trans_lock);
	}

	return qti_tz_change_mode(tz, mode);
}

static const struct thermal_zone_device_ops bcl_ibat_ops = {
	.get_temp = bcl_read_ibat,
	.set_trips = bcl_set_ibat,
	.change_mode = qti_tz_change_mode,
};

static const struct thermal_zone_device_ops bcl_lvl_ops = {
	.get_temp = bcl_read_lbat,
	.set_trips = bcl_set_lbat,
	.change_mode = bcl_lvl_change_mode,
};

/*
 * msm-5.4 of-thermal registered a zone carrying "disable-thermal-zone"
 * in disabled mode. The 6.12 core ignores the property, so apply it to
 * the zones this driver registers.
 */
static void bcl_apply_dt_zone_mode(struct thermal_zone_device *tz)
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

static irqreturn_t bcl_handle_irq(int irq, void *data)
{
	struct bcl_peripheral_data *perph_data = data;
	struct bcl_device *bcl_perph = perph_data->dev;
	struct thermal_zone_device *tz = READ_ONCE(perph_data->tz_dev);
	unsigned int irq_status = 0;
	int ibat = 0, vbat = 0;

	/* bcl_lvl_init() updates the zone again once tz_dev is published */
	if (!tz)
		return IRQ_HANDLED;

	bcl_read_register(bcl_perph, BCL_IRQ_STATUS, &irq_status);
	if (bcl_perph->param[BCL_IBAT_LVL0].tz_dev)
		bcl_read_ibat_val(&bcl_perph->param[BCL_IBAT_LVL0], &ibat);
	if (bcl_perph->param[BCL_VBAT_LVL0].tz_dev)
		bcl_read_vbat_val(&bcl_perph->param[BCL_VBAT_LVL0], &vbat);

	if (irq_status & perph_data->status_bit_idx) {
		pr_debug("Irq:%d triggered for bcl type:%s. status:%u ibat=%d vbat=%d\n",
			irq, bcl_int_names[perph_data->type],
			irq_status, ibat, vbat);
		BCL_IPC(bcl_perph,
			"Irq:%d triggered for bcl type:%s. status:%u ibat=%d vbat=%d\n",
			irq, bcl_int_names[perph_data->type],
			irq_status, ibat, vbat);
		thermal_zone_device_update(tz, THERMAL_TRIP_VIOLATED);
	}

	return IRQ_HANDLED;
}

static int bcl_get_ibat_ext_range_factor(struct platform_device *pdev,
		u32 *ibat_range_factor)
{
	int ret;
	const char *name;
	struct nvmem_cell *cell;
	size_t len = 0;
	char *buf;
	u32 ext_range_index = 0;

	ret = of_property_read_string(pdev->dev.of_node, "nvmem-cell-names",
				      &name);
	if (ret) {
		*ibat_range_factor = bcl_ibat_ext_ranges[BCL_IBAT_RANGE_LVL0];
		pr_debug("Default ibat range factor enabled %u\n",
			 *ibat_range_factor);
		return 0;
	}

	cell = nvmem_cell_get(&pdev->dev, name);
	if (IS_ERR(cell))
		return dev_err_probe(&pdev->dev, PTR_ERR(cell),
				     "failed to get nvmem cell %s\n", name);

	buf = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (IS_ERR(buf)) {
		dev_err(&pdev->dev, "failed to read nvmem cell %s\n", name);
		return PTR_ERR(buf);
	}

	if (len == 0 || len > sizeof(u32)) {
		dev_err(&pdev->dev, "nvmem cell length out of range %zu\n",
			len);
		kfree(buf);
		return -EINVAL;
	}
	memcpy(&ext_range_index, buf, min(len, sizeof(ext_range_index)));
	kfree(buf);

	if (ext_range_index >= BCL_IBAT_RANGE_MAX) {
		dev_err(&pdev->dev, "invalid BCL ibat scaling factor %u\n",
			ext_range_index);
		return -EINVAL;
	}

	*ibat_range_factor = bcl_ibat_ext_ranges[ext_range_index];
	pr_debug("ext_range_index %u, ibat range factor %u\n",
			ext_range_index, *ibat_range_factor);

	return 0;
}

static int bcl_get_devicetree_data(struct platform_device *pdev,
					struct bcl_device *bcl_perph)
{
	int ret;
	u32 addr = 0;
	struct device_node *dev_node = pdev->dev.of_node;

	ret = of_property_read_u32(dev_node, "reg", &addr);
	if (ret || !addr || addr > U16_MAX) {
		dev_err(&pdev->dev, "No fg_bcl registers found\n");
		return -ENODEV;
	}
	bcl_perph->fg_bcl_addr = addr;
	pr_debug("fg_bcl@%04x\n", bcl_perph->fg_bcl_addr);

	bcl_perph->ibat_use_qg_adc = of_property_read_bool(dev_node,
				"qcom,ibat-use-qg-adc-5a");
	bcl_perph->no_bit_shift = of_property_read_bool(dev_node,
				"qcom,pmic7-threshold");
	bcl_perph->ibat_ccm_enabled = of_property_read_bool(dev_node,
				"qcom,ibat-ccm-hw-support");

	return bcl_get_ibat_ext_range_factor(pdev,
					&bcl_perph->ibat_ext_range_factor);
}

static int bcl_fetch_trip(struct platform_device *pdev, enum bcl_dev_type type,
		struct bcl_peripheral_data *data,
		irqreturn_t (*handle)(int, void *))
{
	int ret, irq_num;
	const char *int_name = bcl_int_names[type];

	mutex_lock(&data->state_trans_lock);
	data->irq_num = 0;
	data->irq_enabled = false;
	irq_num = platform_get_irq_byname_optional(pdev, int_name);
	if (irq_num <= 0 || !handle) {
		mutex_unlock(&data->state_trans_lock);
		return irq_num == -EPROBE_DEFER ? irq_num : 0;
	}

	/* Left masked until the thermal core programs a trip window */
	ret = devm_request_threaded_irq(&pdev->dev, irq_num, NULL, handle,
			IRQF_TRIGGER_RISING | IRQF_ONESHOT | IRQF_NO_AUTOEN,
			int_name, data);
	if (ret) {
		dev_err(&pdev->dev, "Error requesting trip irq. err:%d\n",
			ret);
		mutex_unlock(&data->state_trans_lock);
		return 0;
	}
	data->irq_num = irq_num;
	mutex_unlock(&data->state_trans_lock);

	return 0;
}

static void bcl_unregister_vbat(void *data)
{
	struct thermal_zone_device *tz = data;

	thermal_zone_device_unregister(tz);
}

static void bcl_vbat_init(struct platform_device *pdev,
		enum bcl_dev_type type, struct bcl_device *bcl_perph)
{
	struct bcl_peripheral_data *vbat = &bcl_perph->param[type];
	struct thermal_trip trips[BCL_VBAT_TRIP_CT] = {};
	struct thermal_zone_device *tz;
	unsigned int val = 0;
	int ret, i;

	mutex_init(&vbat->state_trans_lock);
	vbat->type = type;
	vbat->dev = bcl_perph;
	vbat->irq_num = 0;
	vbat->irq_enabled = false;
	vbat->tz_dev = NULL;
	ret = bcl_read_register(bcl_perph, BCL_VBAT_CONV_REQ, &val);
	if (ret || !val)
		return;

	/*
	 * The vbat zone is not described in devicetree. msm-5.4 read its
	 * three thresholds back from the PMIC on each trip query; they are
	 * fixed by the PMIC configuration, so read them once here.
	 */
	for (i = 0; i < BCL_VBAT_TRIP_CT; i++) {
		trips[i].type = THERMAL_TRIP_PASSIVE;
		if (bcl_get_vbat_trip(vbat, i, &trips[i].temperature))
			trips[i].temperature = THERMAL_TEMP_INVALID;
	}

	tz = thermal_zone_device_register_with_trips("vbat", trips,
			BCL_VBAT_TRIP_CT, vbat, &vbat_tzd_ops, &vbat_tzp, 0, 0);
	if (IS_ERR(tz)) {
		pr_debug("vbat[%s] register failed. err:%ld\n",
				bcl_int_names[type], PTR_ERR(tz));
		return;
	}
	if (devm_add_action_or_reset(&pdev->dev, bcl_unregister_vbat, tz))
		return;

	WRITE_ONCE(vbat->tz_dev, tz);
	ret = thermal_zone_device_enable(tz);
	if (ret)
		pr_debug("vbat zone enable failed. err:%d\n", ret);
}

static void bcl_probe_vbat(struct platform_device *pdev,
					struct bcl_device *bcl_perph)
{
	bcl_vbat_init(pdev, BCL_VBAT_LVL0, bcl_perph);
}

static void bcl_ibat_init(struct platform_device *pdev,
			enum bcl_dev_type type, struct bcl_device *bcl_perph)
{
	struct bcl_peripheral_data *ibat = &bcl_perph->param[type];
	struct thermal_zone_device *tz;

	mutex_init(&ibat->state_trans_lock);
	ibat->type = type;
	ibat->dev = bcl_perph;
	ibat->irq_num = 0;
	ibat->irq_enabled = false;
	ibat->trip_thresh = 0;
	tz = devm_thermal_of_zone_register(&pdev->dev, type, ibat,
					   &bcl_ibat_ops);
	if (IS_ERR(tz)) {
		pr_debug("ibat:[%s] register failed. err:%ld\n",
				bcl_int_names[type], PTR_ERR(tz));
		return;
	}
	WRITE_ONCE(ibat->tz_dev, tz);
	bcl_apply_dt_zone_mode(tz);
}

static void bcl_probe_ibat(struct platform_device *pdev,
					struct bcl_device *bcl_perph)
{
	bcl_ibat_init(pdev, BCL_IBAT_LVL0, bcl_perph);
	bcl_ibat_init(pdev, BCL_IBAT_LVL1, bcl_perph);
}

static int bcl_lvl_init(struct platform_device *pdev,
	enum bcl_dev_type type, int sts_bit_idx, struct bcl_device *bcl_perph)
{
	struct bcl_peripheral_data *lbat = &bcl_perph->param[type];
	struct thermal_zone_device *tz;
	int ret;

	mutex_init(&lbat->state_trans_lock);
	lbat->type = type;
	lbat->dev = bcl_perph;
	lbat->status_bit_idx = sts_bit_idx;
	ret = bcl_fetch_trip(pdev, type, lbat, bcl_handle_irq);
	if (ret)
		return ret;
	if (lbat->irq_num <= 0)
		return 0;

	tz = devm_thermal_of_zone_register(&pdev->dev, type, lbat,
					   &bcl_lvl_ops);
	if (IS_ERR(tz)) {
		pr_debug("lbat:[%s] register failed. err:%ld\n",
				bcl_int_names[type], PTR_ERR(tz));
		/* Nothing to report to: keep the level interrupt masked */
		mutex_lock(&lbat->state_trans_lock);
		bcl_irq_set_locked(lbat, false);
		mutex_unlock(&lbat->state_trans_lock);
		return 0;
	}
	WRITE_ONCE(lbat->tz_dev, tz);
	bcl_apply_dt_zone_mode(tz);
	/* Catch a level interrupt that fired before tz_dev was published */
	thermal_zone_device_update(tz, THERMAL_DEVICE_UP);

	return 0;
}

static int bcl_probe_lvls(struct platform_device *pdev,
					struct bcl_device *bcl_perph)
{
	int ret;

	ret = bcl_lvl_init(pdev, BCL_LVL0, BCL_IRQ_L0, bcl_perph);
	if (ret)
		return ret;
	ret = bcl_lvl_init(pdev, BCL_LVL1, BCL_IRQ_L1, bcl_perph);
	if (ret)
		return ret;
	return bcl_lvl_init(pdev, BCL_LVL2, BCL_IRQ_L2, bcl_perph);
}

static void bcl_iadc_bf_degl_set(struct bcl_device *bcl_perph, int time)
{
	int ret;
	unsigned int data = 0;

	ret = bcl_read_register(bcl_perph, BCL_IADC_BF_DGL_CTL, &data);
	if (ret)
		return;
	data = (data & 0xF0) | time;
	bcl_write_register(bcl_perph, BCL_IADC_BF_DGL_CTL, (u8)data);
}

static void bcl_configure_bcl_peripheral(struct bcl_device *bcl_perph)
{
	bcl_write_register(bcl_perph, BCL_MONITOR_EN, BIT(7));
	bcl_iadc_bf_degl_set(bcl_perph, BCL_IADC_BF_DGL_16MS);
}

static void bcl_free_id(void *data)
{
	ida_free(&bcl_ida, (unsigned int)(uintptr_t)data);
}

static void bcl_destroy_ipc_log(void *data)
{
	struct bcl_device *bcl_perph = data;

	if (bcl_perph->ipc_log) {
		ipc_log_context_destroy(bcl_perph->ipc_log);
		bcl_perph->ipc_log = NULL;
	}
}

static void bcl_remove(struct platform_device *pdev)
{
	struct bcl_device *bcl_perph = platform_get_drvdata(pdev);
	int i;

	/*
	 * The zones and interrupts are devm managed and released after
	 * this returns, zones first. Quiesce the level interrupts now so
	 * that no handler can reach a zone that is already gone.
	 */
	for (i = BCL_LVL0; i < BCL_TYPE_MAX; i++) {
		struct bcl_peripheral_data *data = &bcl_perph->param[i];

		if (!data->irq_num)
			continue;
		disable_irq(data->irq_num);
		WRITE_ONCE(data->tz_dev, NULL);
	}
}

static int bcl_probe(struct platform_device *pdev)
{
	struct bcl_device *bcl_perph;
	char bcl_name[40];
	int err, id;

	bcl_perph = devm_kzalloc(&pdev->dev, sizeof(*bcl_perph), GFP_KERNEL);
	if (!bcl_perph)
		return -ENOMEM;
	bcl_perph->dev = &pdev->dev;

	bcl_perph->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!bcl_perph->regmap) {
		dev_err(&pdev->dev, "Couldn't get parent's regmap\n");
		return -EINVAL;
	}

	err = bcl_get_devicetree_data(pdev, bcl_perph);
	if (err)
		return err;

	id = ida_alloc(&bcl_ida, GFP_KERNEL);
	if (id < 0)
		return id;
	err = devm_add_action_or_reset(&pdev->dev, bcl_free_id,
				       (void *)(uintptr_t)id);
	if (err)
		return err;
	bcl_perph->id = id;

	platform_set_drvdata(pdev, bcl_perph);

	snprintf(bcl_name, sizeof(bcl_name), "bcl_0x%04x_%d",
					bcl_perph->fg_bcl_addr, id);
	bcl_perph->ipc_log = ipc_log_context_create(IPC_LOGPAGES,
							bcl_name, 0);
	if (!bcl_perph->ipc_log)
		pr_err("unable to create IPC Logging for %s\n", bcl_name);
	err = devm_add_action_or_reset(&pdev->dev, bcl_destroy_ipc_log,
				       bcl_perph);
	if (err)
		return err;

	bcl_probe_vbat(pdev, bcl_perph);
	bcl_probe_ibat(pdev, bcl_perph);
	err = bcl_probe_lvls(pdev, bcl_perph);
	if (err) {
		bcl_remove(pdev);
		return err;
	}
	bcl_configure_bcl_peripheral(bcl_perph);

	return 0;
}

/* Xiaomi: stop BCL monitoring before the PMIC loses power */
static void bcl_shutdown(struct platform_device *pdev)
{
	int ret;
	unsigned int data = 0;
	struct bcl_device *bcl_perph = platform_get_drvdata(pdev);

	if (!bcl_perph)
		return;

	ret = bcl_read_register(bcl_perph, BCL_MONITOR_EN, &data);
	if (ret)
		return;
	dev_dbg(&pdev->dev, "monitor_en before shutdown: 0x%02x\n", data);
	data &= 0x7F;
	ret = bcl_write_register(bcl_perph, BCL_MONITOR_EN, (u8)data);
	if (ret)
		return;
	dev_dbg(&pdev->dev, "monitor_en after shutdown: 0x%02x\n", data);

	ret = bcl_read_register(bcl_perph, BCL_MONITOR_EN_TEMP, &data);
	if (ret)
		return;
	dev_dbg(&pdev->dev, "monitor_en_temp before shutdown: 0x%02x\n", data);
	data = 0x05;
	ret = bcl_write_register(bcl_perph, BCL_MONITOR_EN_TEMP, (u8)data);
	if (ret)
		return;
	dev_dbg(&pdev->dev, "monitor_en_temp after shutdown: 0x%02x\n", data);
}

static const struct of_device_id bcl_match[] = {
	{
		.compatible = "qcom,bcl-v5",
	},
	{},
};
MODULE_DEVICE_TABLE(of, bcl_match);

static struct platform_driver bcl_driver = {
	.probe  = bcl_probe,
	.remove = bcl_remove,
	.shutdown = bcl_shutdown,
	.driver = {
		.name           = BCL_DRIVER_NAME,
		.of_match_table = bcl_match,
	},
};

module_platform_driver(bcl_driver);
MODULE_DESCRIPTION("QTI PMIC5 BCL peripheral driver");
MODULE_LICENSE("GPL v2");
