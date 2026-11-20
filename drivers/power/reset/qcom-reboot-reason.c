// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2019, 2021 The Linux Foundation. All rights reserved.
 * Copyright (c) 2023 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/bits.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/panic_notifier.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/pm.h>
#include <linux/of_address.h>
#include <linux/nvmem-consumer.h>
#include <linux/sched/mm.h>

/*
 * Restart reason codes stored in the PMK8350 SDAM "restart_reason" cell and
 * read back by the bootloader. The Xiaomi taoyao (msm-5.4) kernel adds a
 * "normal reboot" default (0x20, also used for an unknown command), a panic
 * code (0x21, written from a panic notifier) and a long-press power key code
 * (0x28, restart command "lp_kthread"); the values are bootloader ABI.
 */
#define RESTART_REASON_NORMAL		0x20
#define RESTART_REASON_PANIC		0x21

struct qcom_reboot_reason {
	struct device *dev;
	struct notifier_block reboot_nb;
	struct notifier_block panic_nb;
	struct notifier_block restart_nb;
	struct nvmem_cell *nvmem_cell;
	/* Direct SDAM access for atomic context, see qcom_reboot_reason_atomic_init() */
	struct regmap *regmap;
	unsigned int reg;
	unsigned int mask;
	unsigned int shift;
};

struct poweroff_reason {
	const char *cmd;
	unsigned char pon_reason;
};

/* Reboot notifier: a command not listed here (or none) is RESTART_REASON_NORMAL */
static const struct poweroff_reason reasons[] = {
	{ "recovery",			0x01 },
	{ "bootloader",			0x02 },
	{ "rtc",			0x03 },
	{ "dm-verity device corrupted",	0x04 },
	{ "dm-verity enforcing",	0x05 },
	{ "keys clear",			0x06 },
	{ "panic",			RESTART_REASON_PANIC },
	{}
};

/*
 * Restart handler: only for restarts that skip the reboot notifier chain,
 * such as the power key long-press handler; other commands are left alone.
 */
static const struct poweroff_reason restart_reasons[] = {
	{ "lp_kthread",			0x28 },
	{}
};

static void qcom_reboot_reason_write(struct qcom_reboot_reason *reboot,
				     unsigned char pon_reason)
{
	u8 val = pon_reason;
	int ret;

	ret = nvmem_cell_write(reboot->nvmem_cell, &val, sizeof(val));
	if (ret < 0)
		pr_err("qcom-reboot-reason: failed to write reason 0x%02x: %d\n",
		       pon_reason, ret);
}

/*
 * The panic notifier and the restart handler run with interrupts off.
 * nvmem_cell_write() on the bit-field "restart_reason" cell allocates its
 * bounce buffer with GFP_KERNEL, so there the same bits are updated through
 * the PMIC regmap of the SDAM that holds the cell: a fast_io (spinlock)
 * regmap, no allocation. The location is taken from the DT cell itself.
 */
static void qcom_reboot_reason_atomic_init(struct qcom_reboot_reason *reboot)
{
	struct device_node *np = reboot->dev->of_node;
	struct device_node *cell_np, *sdam_np;
	struct platform_device *sdam;
	struct regmap *regmap = NULL;
	u32 reg[2], bits[2], base;
	int idx;

	idx = of_property_match_string(np, "nvmem-cell-names", "restart_reason");
	if (idx < 0)
		return;

	cell_np = of_parse_phandle(np, "nvmem-cells", idx);
	if (!cell_np)
		return;
	sdam_np = of_get_parent(cell_np);

	if (!of_device_is_compatible(sdam_np, "qcom,spmi-sdam") ||
	    of_property_read_u32(sdam_np, "reg", &base) ||
	    of_property_read_u32_array(cell_np, "reg", reg, 2) || reg[1] != 1)
		goto out;

	if (of_property_read_u32_array(cell_np, "bits", bits, 2)) {
		bits[0] = 0;
		bits[1] = BITS_PER_BYTE;
	}
	if (!bits[1] || bits[0] + bits[1] > BITS_PER_BYTE)
		goto out;

	sdam = of_find_device_by_node(sdam_np);
	if (!sdam)
		goto out;
	/* The SDAM nvmem provider accesses the cell through this regmap too */
	if (sdam->dev.parent)
		regmap = dev_get_regmap(sdam->dev.parent, NULL);
	put_device(&sdam->dev);
	if (!regmap || regmap_might_sleep(regmap))
		goto out;

	reboot->regmap = regmap;
	reboot->reg = base + reg[0];
	reboot->shift = bits[0];
	reboot->mask = GENMASK(bits[0] + bits[1] - 1, bits[0]);
out:
	of_node_put(sdam_np);
	of_node_put(cell_np);
}

static void qcom_reboot_reason_write_atomic(struct qcom_reboot_reason *reboot,
					    unsigned char pon_reason)
{
	unsigned int noreclaim;
	int ret;

	if (reboot->regmap) {
		ret = regmap_update_bits(reboot->regmap, reboot->reg, reboot->mask,
					 (pon_reason << reboot->shift) & reboot->mask);
		if (ret)
			pr_err("qcom-reboot-reason: failed to write reason 0x%02x: %d\n",
			       pon_reason, ret);
		return;
	}

	/* No direct path: at least keep the nvmem bounce buffer out of reclaim */
	noreclaim = memalloc_noreclaim_save();
	qcom_reboot_reason_write(reboot, pon_reason);
	memalloc_noreclaim_restore(noreclaim);
}

static int qcom_reboot_reason_reboot(struct notifier_block *this,
				     unsigned long event, void *ptr)
{
	char *cmd = ptr;
	struct qcom_reboot_reason *reboot = container_of(this,
		struct qcom_reboot_reason, reboot_nb);
	const struct poweroff_reason *reason;
	unsigned char pon_reason = RESTART_REASON_NORMAL;

	if (cmd) {
		for (reason = reasons; reason->cmd; reason++) {
			if (!strcmp(cmd, reason->cmd)) {
				pon_reason = reason->pon_reason;
				break;
			}
		}
	}

	qcom_reboot_reason_write(reboot, pon_reason);

	return NOTIFY_OK;
}

static int qcom_restart_reason_reboot(struct notifier_block *this,
				      unsigned long event, void *ptr)
{
	char *cmd = ptr;
	struct qcom_reboot_reason *reboot = container_of(this,
		struct qcom_reboot_reason, restart_nb);
	const struct poweroff_reason *reason;

	if (!cmd)
		return NOTIFY_OK;

	for (reason = restart_reasons; reason->cmd; reason++) {
		if (!strcmp(cmd, reason->cmd)) {
			qcom_reboot_reason_write_atomic(reboot, reason->pon_reason);
			pr_info("restart reason: %s\n", cmd);
			break;
		}
	}

	return NOTIFY_OK;
}

static int qcom_reboot_reason_panic(struct notifier_block *this,
				    unsigned long event, void *ptr)
{
	struct qcom_reboot_reason *reboot = container_of(this,
		struct qcom_reboot_reason, panic_nb);

	qcom_reboot_reason_write_atomic(reboot, RESTART_REASON_PANIC);

	return NOTIFY_DONE;
}

static int qcom_reboot_reason_probe(struct platform_device *pdev)
{
	struct qcom_reboot_reason *reboot;
	int ret;

	reboot = devm_kzalloc(&pdev->dev, sizeof(*reboot), GFP_KERNEL);
	if (!reboot)
		return -ENOMEM;

	reboot->dev = &pdev->dev;

	reboot->nvmem_cell = devm_nvmem_cell_get(reboot->dev, "restart_reason");
	if (IS_ERR(reboot->nvmem_cell))
		return PTR_ERR(reboot->nvmem_cell);

	qcom_reboot_reason_atomic_init(reboot);
	if (!reboot->regmap)
		dev_warn(reboot->dev, "no direct SDAM access, panic reason goes through nvmem\n");

	platform_set_drvdata(pdev, reboot);

	reboot->reboot_nb.notifier_call = qcom_reboot_reason_reboot;
	reboot->reboot_nb.priority = 255;
	ret = register_reboot_notifier(&reboot->reboot_nb);
	if (ret)
		return ret;

	reboot->panic_nb.notifier_call = qcom_reboot_reason_panic;
	reboot->panic_nb.priority = INT_MAX;
	atomic_notifier_chain_register(&panic_notifier_list, &reboot->panic_nb);

	/* Runs ahead of the PSCI restart handler (priority 129) */
	reboot->restart_nb.notifier_call = qcom_restart_reason_reboot;
	reboot->restart_nb.priority = 200;
	ret = register_restart_handler(&reboot->restart_nb);
	if (ret) {
		atomic_notifier_chain_unregister(&panic_notifier_list,
						 &reboot->panic_nb);
		unregister_reboot_notifier(&reboot->reboot_nb);
		return ret;
	}

	return 0;
}

static void qcom_reboot_reason_remove(struct platform_device *pdev)
{
	struct qcom_reboot_reason *reboot = platform_get_drvdata(pdev);

	unregister_restart_handler(&reboot->restart_nb);
	atomic_notifier_chain_unregister(&panic_notifier_list, &reboot->panic_nb);
	unregister_reboot_notifier(&reboot->reboot_nb);
}

static const struct of_device_id of_qcom_reboot_reason_match[] = {
	{ .compatible = "qcom,reboot-reason", },
	{},
};
MODULE_DEVICE_TABLE(of, of_qcom_reboot_reason_match);

static struct platform_driver qcom_reboot_reason_driver = {
	.probe = qcom_reboot_reason_probe,
	.remove = qcom_reboot_reason_remove,
	.driver = {
		.name = "qcom-reboot-reason",
		.of_match_table = of_match_ptr(of_qcom_reboot_reason_match),
	},
};

module_platform_driver(qcom_reboot_reason_driver);

MODULE_DESCRIPTION("MSM Reboot Reason Driver");
MODULE_LICENSE("GPL");
