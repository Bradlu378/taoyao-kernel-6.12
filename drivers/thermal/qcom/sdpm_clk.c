// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2020, The Linux Foundation. All rights reserved.
 *
 * SDPM clock monitor of the msm-5.4 kernel of the Xiaomi taoyao, ported to
 * Linux 6.12. It mirrors the rate of the listed clocks (and optionally of
 * one CPU) in MHz into the SDPM CSR registers, so that the RDPM hardware
 * can estimate the rail power. Changes from msm-5.4:
 *  - notifier registration is devm managed and unwound on probe errors,
 *  - a missing "<clock-name>-supply" is optional instead of a dummy
 *    regulator,
 *  - the CSR range check tests the CSR id (msm-5.4 tested the return code),
 *  - a CPU transition notifier the cpufreq core refuses (fast switching
 *    in use) is reported instead of being ignored. On SM7325 the CPU
 *    frequencies are written by qcom-cpufreq-hw from "qcom,sdpm-cx-mx-*".
 */

#include <linux/clk.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#define SDPM_DRIVER		"sdpm-clk-notify"
#define CSR_MAX_VAL		7
#define CSR_OFFSET		0xF00
#define FREQ_HZ_TO_MHZ(f)	((f) / 1000000)
#define FREQ_KHZ_TO_MHZ(f)	((f) / 1000)

struct sdpm_clk_instance;
struct sdpm_clk_data {
	struct notifier_block		clk_rate_nb;
	struct clk			*clk;
	const char			*clock_name;
	struct notifier_block		reg_nb;
	struct regulator		*reg;
	u8				reg_enable;
	u32				cpu_id;
	u32				csr_id;
	unsigned long			last_freq;
	struct mutex			sdpm_mutex;
	struct sdpm_clk_instance	*sdpm_inst;
};

struct sdpm_clk_instance {
	struct device			*dev;
	void __iomem			*regmap;
	u32				clk_ct;
	bool				cpu_nb_registered;
	struct sdpm_clk_data		*clk_data;
};

static void sdpm_csr_write(struct sdpm_clk_data *sdpm_data,
				unsigned long clk_rate)
{
	struct sdpm_clk_instance *sdpm_inst = sdpm_data->sdpm_inst;
	u32 val = sdpm_data->reg_enable ? clk_rate : 0;

	sdpm_data->last_freq = clk_rate;

	dev_dbg(sdpm_inst->dev, "clock:%s offset:0x%x frequency:%u\n",
			(sdpm_data->clock_name) ? sdpm_data->clock_name :
			"cpu", CSR_OFFSET + sdpm_data->csr_id * 4,
			val);
	writel_relaxed(val,
		sdpm_inst->regmap + CSR_OFFSET + sdpm_data->csr_id * 4);
}

static int sdpm_cpu_notifier(struct notifier_block *nb,
					unsigned long event, void *data)
{
	struct cpufreq_freqs *freq_data = data;
	struct sdpm_clk_data *sdpm_data = container_of(nb,
				struct sdpm_clk_data, clk_rate_nb);

	if (freq_data->policy->cpu != sdpm_data->cpu_id)
		return NOTIFY_DONE;
	dev_dbg(sdpm_data->sdpm_inst->dev, "CPU%d event:%lu\n",
			freq_data->policy->cpu, event);
	switch (event) {
	case CPUFREQ_PRECHANGE:
		if (freq_data->new > freq_data->old) {
			mutex_lock(&sdpm_data->sdpm_mutex);
			sdpm_csr_write(sdpm_data,
					FREQ_KHZ_TO_MHZ(freq_data->new));
			mutex_unlock(&sdpm_data->sdpm_mutex);
		}
		return NOTIFY_DONE;
	case CPUFREQ_POSTCHANGE:
		if (freq_data->new < freq_data->old) {
			mutex_lock(&sdpm_data->sdpm_mutex);
			sdpm_csr_write(sdpm_data,
					FREQ_KHZ_TO_MHZ(freq_data->new));
			mutex_unlock(&sdpm_data->sdpm_mutex);
		}
		return NOTIFY_DONE;
	default:
		return NOTIFY_DONE;
	}
}

static int sdpm_reg_notifier(struct notifier_block *nb, unsigned long event,
				void *data)
{
	struct sdpm_clk_data *sdpm_data = container_of(nb,
			struct sdpm_clk_data, reg_nb);

	dev_dbg(sdpm_data->sdpm_inst->dev, "reg:%s event:%lu\n",
			sdpm_data->clock_name, event);
	switch (event) {
	case REGULATOR_EVENT_ENABLE:
		mutex_lock(&sdpm_data->sdpm_mutex);
		sdpm_data->reg_enable = 1;
		sdpm_csr_write(sdpm_data, sdpm_data->last_freq);
		mutex_unlock(&sdpm_data->sdpm_mutex);
		return NOTIFY_OK;
	case REGULATOR_EVENT_DISABLE:
		mutex_lock(&sdpm_data->sdpm_mutex);
		sdpm_data->reg_enable = 0;
		sdpm_csr_write(sdpm_data, sdpm_data->last_freq);
		mutex_unlock(&sdpm_data->sdpm_mutex);
		return NOTIFY_OK;
	default:
		return NOTIFY_OK;
	}
}

static int sdpm_clock_notifier(struct notifier_block *nb,
					unsigned long event, void *data)
{
	struct clk_notifier_data *ndata = data;
	struct sdpm_clk_data *sdpm_data = container_of(nb,
				struct sdpm_clk_data, clk_rate_nb);

	dev_dbg(sdpm_data->sdpm_inst->dev, "clock:%s event:%lu\n",
			sdpm_data->clock_name, event);
	switch (event) {
	case PRE_RATE_CHANGE:
		mutex_lock(&sdpm_data->sdpm_mutex);
		if (ndata->new_rate > ndata->old_rate)
			sdpm_csr_write(sdpm_data,
					FREQ_HZ_TO_MHZ(ndata->new_rate));
		mutex_unlock(&sdpm_data->sdpm_mutex);
		return NOTIFY_DONE;
	case POST_RATE_CHANGE:
		mutex_lock(&sdpm_data->sdpm_mutex);
		if (ndata->new_rate < ndata->old_rate)
			sdpm_csr_write(sdpm_data,
					FREQ_HZ_TO_MHZ(ndata->new_rate));
		mutex_unlock(&sdpm_data->sdpm_mutex);
		return NOTIFY_DONE;
	case ABORT_RATE_CHANGE:
		mutex_lock(&sdpm_data->sdpm_mutex);
		if (ndata->new_rate > ndata->old_rate)
			sdpm_csr_write(sdpm_data,
					FREQ_HZ_TO_MHZ(ndata->old_rate));
		mutex_unlock(&sdpm_data->sdpm_mutex);
		return NOTIFY_DONE;
	default:
		return NOTIFY_DONE;
	}
}

static int sdpm_read_csr(struct device *dev, int idx, u32 *csr)
{
	int ret;

	ret = of_property_read_u32_index(dev->of_node, "csr-id", idx, csr);
	if (ret < 0) {
		dev_err(dev, "Couldn't get CSR for index:%d. %d\n", idx, ret);
		return ret;
	}
	if (*csr > CSR_MAX_VAL) {
		dev_err(dev, "Invalid CSR %u\n", *csr);
		return -EINVAL;
	}

	return 0;
}

static int sdpm_clk_init_cpu(struct sdpm_clk_instance *sdpm_clk, int idx)
{
	struct device *dev = sdpm_clk->dev;
	struct sdpm_clk_data *cpu_data = &sdpm_clk->clk_data[idx];
	struct device_node *cpu_phandle;
	struct device *cpu_dev;
	struct dev_pm_opp *opp;
	unsigned long freq;
	int ret, cpu;
	u32 csr;

	cpu_phandle = of_parse_phandle(dev->of_node, "cpu", 0);
	if (!cpu_phandle)
		return 0;

	for_each_possible_cpu(cpu) {
		cpu_dev = get_cpu_device(cpu);
		if (!cpu_dev || cpu_dev->of_node != cpu_phandle)
			continue;

		ret = sdpm_read_csr(dev, idx, &csr);
		if (ret)
			goto out;

		cpu_data->clk = NULL;
		cpu_data->clock_name = NULL;
		cpu_data->reg = NULL;
		cpu_data->reg_enable = 1;
		dev_dbg(dev, "CPU%d clock csr:%u initialized\n", cpu, csr);
		cpu_data->csr_id = csr;
		cpu_data->cpu_id = cpu;
		cpu_data->sdpm_inst = sdpm_clk;
		cpu_data->clk_rate_nb.notifier_call = sdpm_cpu_notifier;
		mutex_init(&cpu_data->sdpm_mutex);
		freq = ULONG_MAX;
		opp = dev_pm_opp_find_freq_floor(cpu_dev, &freq);
		if (IS_ERR(opp)) {
			ret = PTR_ERR(opp);
			dev_err(dev, "OPP for CPU%d fetch error:%d\n", cpu, ret);
			goto out;
		}
		dev_pm_opp_put(opp);
		cpu_data->last_freq = FREQ_HZ_TO_MHZ(freq);
		sdpm_csr_write(cpu_data, cpu_data->last_freq);
		ret = cpufreq_register_notifier(&cpu_data->clk_rate_nb,
					CPUFREQ_TRANSITION_NOTIFIER);
		if (ret)
			/* -EBUSY: the CPU frequency driver fast switches */
			dev_warn(dev, "CPU%d transition notifier error:%d\n",
				 cpu, ret);
		else
			sdpm_clk->cpu_nb_registered = true;
		ret = 0;
		goto out;
	}
	ret = 0;
out:
	of_node_put(cpu_phandle);
	return ret;
}

static int sdpm_clk_device_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret, idx, clk_ct, csr_ct;
	struct sdpm_clk_instance *sdpm_clk;
	struct device_node *dev_node = dev->of_node;
	u32 csr;

	sdpm_clk = devm_kzalloc(dev, sizeof(*sdpm_clk), GFP_KERNEL);
	if (!sdpm_clk)
		return -ENOMEM;
	sdpm_clk->dev = dev;
	platform_set_drvdata(pdev, sdpm_clk);

	sdpm_clk->regmap = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(sdpm_clk->regmap)) {
		dev_err(dev, "Couldn't get regmap\n");
		return PTR_ERR(sdpm_clk->regmap);
	}

	ret = of_property_count_strings(dev_node, "clock-names");
	if (ret < 0) {
		dev_err(dev, "Couldn't get clock names. %d\n", ret);
		return ret;
	}
	clk_ct = ret;
	ret = of_property_count_u32_elems(dev_node, "csr-id");
	if (ret <= 0) {
		dev_err(dev, "Couldn't get csr ID array. %d\n", ret);
		return ret ? ret : -EINVAL;
	}
	csr_ct = ret;
	if (clk_ct > csr_ct || (csr_ct - clk_ct > 1)) {
		dev_err(dev, "Invalid csr:%d and clk:%d count.\n", csr_ct,
				clk_ct);
		return -EINVAL;
	}
	sdpm_clk->clk_ct = clk_ct;
	sdpm_clk->clk_data = devm_kcalloc(dev, clk_ct + 1,
				sizeof(*sdpm_clk->clk_data), GFP_KERNEL);
	if (!sdpm_clk->clk_data)
		return -ENOMEM;

	for (idx = 0; idx < sdpm_clk->clk_ct; idx++) {
		struct sdpm_clk_data *clk_data = &sdpm_clk->clk_data[idx];

		ret = of_property_read_string_index(dev_node, "clock-names",
				idx, &clk_data->clock_name);
		if (ret < 0) {
			dev_err(dev, "Couldn't get clk name index:%d. %d\n",
					idx, ret);
			return ret;
		}

		clk_data->clk = devm_clk_get(dev, clk_data->clock_name);
		if (IS_ERR(clk_data->clk))
			return dev_err_probe(dev, PTR_ERR(clk_data->clk),
					     "clock:%s get error\n",
					     clk_data->clock_name);

		ret = sdpm_read_csr(dev, idx, &csr);
		if (ret)
			return ret;

		/* devm releases in reverse order: get the supply first */
		clk_data->reg = devm_regulator_get_optional(dev,
					clk_data->clock_name);
		if (IS_ERR(clk_data->reg)) {
			ret = PTR_ERR(clk_data->reg);
			clk_data->reg = NULL;
			if (ret == -EPROBE_DEFER)
				return ret;
			if (ret != -ENODEV)
				dev_err(dev, "regulator:%s get err:%d\n",
					clk_data->clock_name, ret);
		}

		dev_dbg(dev, "SDPM clock:%s csr:%u initialized\n",
				clk_data->clock_name, csr);
		clk_data->csr_id = csr;
		clk_data->sdpm_inst = sdpm_clk;
		clk_data->clk_rate_nb.notifier_call = sdpm_clock_notifier;
		mutex_init(&clk_data->sdpm_mutex);
		clk_data->last_freq = FREQ_HZ_TO_MHZ(clk_get_rate(clk_data->clk));
		clk_data->reg_enable = 1;
		sdpm_csr_write(clk_data, clk_data->last_freq);

		ret = devm_clk_notifier_register(dev, clk_data->clk,
						 &clk_data->clk_rate_nb);
		if (ret) {
			dev_err(dev, "clock:%s notifier error:%d\n",
				clk_data->clock_name, ret);
			return ret;
		}

		if (clk_data->reg) {
			clk_data->reg_nb.notifier_call = sdpm_reg_notifier;
			ret = devm_regulator_register_notifier(clk_data->reg,
							&clk_data->reg_nb);
			if (ret)
				dev_err(dev, "regulator:%s notifier error:%d\n",
					clk_data->clock_name, ret);
		}
	}

	return sdpm_clk_init_cpu(sdpm_clk, idx);
}

static void sdpm_clk_device_remove(struct platform_device *pdev)
{
	struct sdpm_clk_instance *sdpm_clk = platform_get_drvdata(pdev);

	/* The clock and regulator notifiers are devm managed */
	if (sdpm_clk->cpu_nb_registered) {
		cpufreq_unregister_notifier(
			&sdpm_clk->clk_data[sdpm_clk->clk_ct].clk_rate_nb,
			CPUFREQ_TRANSITION_NOTIFIER);
		sdpm_clk->cpu_nb_registered = false;
	}
}

static const struct of_device_id sdpm_clk_device_match[] = {
	{.compatible = "qcom,sdpm"},
	{}
};
MODULE_DEVICE_TABLE(of, sdpm_clk_device_match);

static struct platform_driver sdpm_clk_device_driver = {
	.probe          = sdpm_clk_device_probe,
	.remove         = sdpm_clk_device_remove,
	.driver         = {
		.name   = SDPM_DRIVER,
		.of_match_table = sdpm_clk_device_match,
	},
};

module_platform_driver(sdpm_clk_device_driver);
MODULE_DESCRIPTION("QTI SDPM clock monitor driver");
MODULE_LICENSE("GPL v2");
