// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2010-2011, 2020-2021, The Linux Foundation. All rights reserved.
 * Copyright (c) 2014, Sony Mobile Communications Inc.
 */

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/log2.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/sched.h>

#define PON_REV2			0x01

#define PON_SUBTYPE			0x05

#define PON_SUBTYPE_PRIMARY		0x01
#define PON_SUBTYPE_SECONDARY		0x02
#define PON_SUBTYPE_1REG		0x03
#define PON_SUBTYPE_GEN2_PRIMARY	0x04
#define PON_SUBTYPE_GEN2_SECONDARY	0x05
#define PON_SUBTYPE_GEN3_PBS		0x08
#define PON_SUBTYPE_GEN3_HLOS		0x09

#define PON_RT_STS			0x10
#define  PON_KPDPWR_N_SET		BIT(0)
#define  PON_RESIN_N_SET		BIT(1)
#define  PON_GEN3_RESIN_N_SET		BIT(6)
#define  PON_GEN3_KPDPWR_N_SET		BIT(7)

/*
 * S1 (bark) / S2 (reset) timers of a reset line; the KPDPWR block is at 0x40,
 * RESIN at 0x44 (offsets inside the PON, or PON_HLOS on GEN3, peripheral).
 */
#define PON_KPDPWR_S1_TIMER		0x40
#define PON_RESIN_S1_TIMER		0x44
#define PON_S1_TIMER			0x0
#define  PON_S1_TIMER_MASK		0xf
#define PON_S2_TIMER			0x1
#define  PON_S2_TIMER_MASK		0x7
#define PON_S2_CNTL			0x2
#define  PON_S2_CNTL_TYPE_MASK		0xf
#define PON_S2_CNTL2			0x3
#define  PON_S2_CNTL_EN			BIT(7)
#define PON_S1_TIMER_MAX_MS		10256
#define PON_S2_TIMER_MAX_MS		2000
#define PON_RESET_TYPE_MAX		0xf

/*
 * Restart reason the Xiaomi bootloader expects after a power key long-press
 * restart (msm-5.4 qcom-reboot-reason: restart command "lp_kthread" = 0x28).
 */
#define PON_LONGPRESS_RESTART_REASON	0x28

/* pm8941_pwrkey::longpress_state */
#define PON_LONGPRESS_IDLE		0	/* waiting for the bark IRQ */
#define PON_LONGPRESS_BARK		1	/* bark seen: restarting */
#define PON_LONGPRESS_STOPPED		2	/* driver going away */

#define PON_PS_HOLD_RST_CTL		0x5a
#define PON_PS_HOLD_RST_CTL2		0x5b
#define  PON_PS_HOLD_ENABLE		BIT(7)
#define  PON_PS_HOLD_TYPE_MASK		0x0f
#define  PON_PS_HOLD_TYPE_WARM_RESET	1
#define  PON_PS_HOLD_TYPE_SHUTDOWN	4
#define  PON_PS_HOLD_TYPE_HARD_RESET	7

#define PON_PULL_CTL			0x70
#define  PON_KPDPWR_PULL_UP		BIT(1)
#define  PON_RESIN_PULL_UP		BIT(0)

#define PON_DBC_CTL			0x71
#define  PON_DBC_DELAY_MASK_GEN1	0x7
#define  PON_DBC_DELAY_MASK_GEN2	0xf
#define  PON_DBC_SHIFT_GEN1		6
#define  PON_DBC_SHIFT_GEN2		14

struct pm8941_data {
	unsigned int	pull_up_bit;
	unsigned int	status_bit;
	unsigned int	reset_timer_base;
	bool		supports_ps_hold_poff_config;
	bool		supports_debounce_config;
	bool		has_pon_pbs;
	const char	*name;
	const char	*phys;
};

struct pm8941_pwrkey {
	struct device *dev;
	int irq;
	u32 baseaddr;
	u32 pon_pbs_baseaddr;
	struct regmap *regmap;
	struct input_dev *input;

	unsigned int revision;
	unsigned int subtype;
	struct notifier_block reboot_notifier;

	u32 code;
	u32 sw_debounce_time_us;
	ktime_t sw_debounce_end_time;
	bool last_status;
	const struct pm8941_data *data;

	/* Long-press restart (msm-5.4 qpnp-power-on "qcom,use-bark") */
	int bark_irq;
	u32 s1_timer_ms;
	u32 s2_timer_ms;
	ktime_t bark_time;
	atomic_t longpress_state;
	struct task_struct *longpress_task;
	struct nvmem_cell *restart_reason;
	bool restart_reason_deferred;

	/* Device whose wakeup setting arms the IRQs for system wakeup */
	struct device *wakeup_dev;
};

/* S1 timer settings in ms, indexed by the PON_S1_TIMER register value */
static const u32 pon_s1_delay_ms[] = {
	0, 32, 56, 80, 138, 184, 272, 408, 608, 904, 1352, 2048, 3072, 4480,
	6720, 10256
};

static int pm8941_reboot_notify(struct notifier_block *nb,
				unsigned long code, void *unused)
{
	struct pm8941_pwrkey *pwrkey = container_of(nb, struct pm8941_pwrkey,
						    reboot_notifier);
	unsigned int enable_reg;
	unsigned int reset_type;
	int error;

	/* PMICs with revision 0 have the enable bit in same register as ctrl */
	if (pwrkey->revision == 0)
		enable_reg = PON_PS_HOLD_RST_CTL;
	else
		enable_reg = PON_PS_HOLD_RST_CTL2;

	error = regmap_update_bits(pwrkey->regmap,
				   pwrkey->baseaddr + enable_reg,
				   PON_PS_HOLD_ENABLE,
				   0);
	if (error)
		dev_err(pwrkey->dev,
			"unable to clear ps hold reset enable: %d\n",
			error);

	/*
	 * Updates of PON_PS_HOLD_ENABLE requires 3 sleep cycles between
	 * writes.
	 */
	usleep_range(100, 1000);

	switch (code) {
	case SYS_HALT:
	case SYS_POWER_OFF:
		reset_type = PON_PS_HOLD_TYPE_SHUTDOWN;
		break;
	case SYS_RESTART:
	default:
		if (reboot_mode == REBOOT_WARM)
			reset_type = PON_PS_HOLD_TYPE_WARM_RESET;
		else
			reset_type = PON_PS_HOLD_TYPE_HARD_RESET;
		break;
	}

	error = regmap_update_bits(pwrkey->regmap,
				   pwrkey->baseaddr + PON_PS_HOLD_RST_CTL,
				   PON_PS_HOLD_TYPE_MASK,
				   reset_type);
	if (error)
		dev_err(pwrkey->dev, "unable to set ps hold reset type: %d\n",
			error);

	error = regmap_update_bits(pwrkey->regmap,
				   pwrkey->baseaddr + enable_reg,
				   PON_PS_HOLD_ENABLE,
				   PON_PS_HOLD_ENABLE);
	if (error)
		dev_err(pwrkey->dev, "unable to re-set enable: %d\n", error);

	return NOTIFY_DONE;
}

static irqreturn_t pm8941_pwrkey_irq(int irq, void *_data)
{
	struct pm8941_pwrkey *pwrkey = _data;
	unsigned int sts;
	int err;

	if (pwrkey->sw_debounce_time_us) {
		if (ktime_before(ktime_get(), pwrkey->sw_debounce_end_time)) {
			dev_dbg(pwrkey->dev,
				"ignoring key event received before debounce end %llu us\n",
				pwrkey->sw_debounce_end_time);
			return IRQ_HANDLED;
		}
	}

	err = regmap_read(pwrkey->regmap, pwrkey->baseaddr + PON_RT_STS, &sts);
	if (err)
		return IRQ_HANDLED;

	sts &= pwrkey->data->status_bit;

	if (pwrkey->sw_debounce_time_us && !sts)
		pwrkey->sw_debounce_end_time = ktime_add_us(ktime_get(),
						pwrkey->sw_debounce_time_us);

	/*
	 * Simulate a press event in case a release event occurred without a
	 * corresponding press event.
	 */
	if (!pwrkey->last_status && !sts) {
		input_report_key(pwrkey->input, pwrkey->code, 1);
		input_sync(pwrkey->input);
	}
	pwrkey->last_status = sts;

	input_report_key(pwrkey->input, pwrkey->code, sts);
	input_sync(pwrkey->input);

	return IRQ_HANDLED;
}

static int pm8941_pwrkey_sw_debounce_init(struct pm8941_pwrkey *pwrkey)
{
	unsigned int val, addr, mask;
	int error;

	if (pwrkey->data->has_pon_pbs && !pwrkey->pon_pbs_baseaddr) {
		dev_err(pwrkey->dev,
			"PON_PBS address missing, can't read HW debounce time\n");
		return 0;
	}

	if (pwrkey->pon_pbs_baseaddr)
		addr = pwrkey->pon_pbs_baseaddr + PON_DBC_CTL;
	else
		addr = pwrkey->baseaddr + PON_DBC_CTL;
	error = regmap_read(pwrkey->regmap, addr, &val);
	if (error)
		return error;

	if (pwrkey->subtype >= PON_SUBTYPE_GEN2_PRIMARY)
		mask = 0xf;
	else
		mask = 0x7;

	pwrkey->sw_debounce_time_us =
		2 * USEC_PER_SEC / (1 << (mask - (val & mask)));

	dev_dbg(pwrkey->dev, "SW debounce time = %u us\n",
		pwrkey->sw_debounce_time_us);

	return 0;
}

/*
 * Register with the S2 reset enable bit of the reset line at @base: only a
 * GEN1 PON of revision 0 has it in S2_CNTL itself (msm-5.4 QPNP_PON_GEN1_V1),
 * every later PON, PMK8350's GEN3 PON_HLOS included, has it in S2_CNTL2.
 */
static unsigned int pm8941_pwrkey_s2_en_reg(struct pm8941_pwrkey *pwrkey,
					    unsigned int base)
{
	if ((pwrkey->subtype == PON_SUBTYPE_PRIMARY ||
	     pwrkey->subtype == PON_SUBTYPE_SECONDARY) && !pwrkey->revision)
		return base + PON_S2_CNTL;

	return base + PON_S2_CNTL2;
}

/*
 * Program the S1 (bark) and S2 (reset) timers and the S2 reset type of this
 * reset line, as the msm-5.4 qpnp-power-on driver did for a "qcom,pon_N"
 * node with qcom,support-reset = <1>.
 */
static int pm8941_pwrkey_config_reset(struct pm8941_pwrkey *pwrkey,
				      u32 s1_timer_ms, u32 s2_timer_ms,
				      u32 s2_type)
{
	unsigned int base = pwrkey->baseaddr + pwrkey->data->reset_timer_base;
	unsigned int s2_en_reg, s1_val, s2_val = 0;
	int error;

	s2_en_reg = pm8941_pwrkey_s2_en_reg(pwrkey, base);

	/* Disable S2 reset while the timers change */
	error = regmap_update_bits(pwrkey->regmap, s2_en_reg, PON_S2_CNTL_EN, 0);
	if (error)
		return error;

	usleep_range(100, 120);

	for (s1_val = 0; s1_val < ARRAY_SIZE(pon_s1_delay_ms) - 1; s1_val++)
		if (s1_timer_ms <= pon_s1_delay_ms[s1_val])
			break;

	error = regmap_update_bits(pwrkey->regmap, base + PON_S1_TIMER,
				   PON_S1_TIMER_MASK, s1_val);
	if (error)
		return error;

	if (s2_timer_ms)
		s2_val = ilog2(s2_timer_ms / 10 + 1);

	error = regmap_update_bits(pwrkey->regmap, base + PON_S2_TIMER,
				   PON_S2_TIMER_MASK, s2_val);
	if (error)
		return error;

	error = regmap_update_bits(pwrkey->regmap, base + PON_S2_CNTL,
				   PON_S2_CNTL_TYPE_MASK, s2_type);
	if (error)
		return error;

	return regmap_update_bits(pwrkey->regmap, s2_en_reg, PON_S2_CNTL_EN,
				  PON_S2_CNTL_EN);
}

static int pm8941_pwrkey_reset_init(struct pm8941_pwrkey *pwrkey)
{
	struct device_node *np = pwrkey->dev->of_node;
	unsigned int base, s2_en_reg;
	u32 support_reset, s2_type;
	int error;

	/* Without qcom,support-reset the bootloader's reset setup stays */
	if (of_property_read_u32(np, "qcom,support-reset", &support_reset))
		return 0;

	if (!pwrkey->data->reset_timer_base)
		return 0;

	if (!support_reset) {
		base = pwrkey->baseaddr + pwrkey->data->reset_timer_base;
		s2_en_reg = pm8941_pwrkey_s2_en_reg(pwrkey, base);
		return regmap_update_bits(pwrkey->regmap, s2_en_reg,
					  PON_S2_CNTL_EN, 0);
	}

	error = of_property_read_u32(np, "qcom,s1-timer", &pwrkey->s1_timer_ms);
	if (error || pwrkey->s1_timer_ms > PON_S1_TIMER_MAX_MS) {
		dev_err(pwrkey->dev, "invalid or missing qcom,s1-timer\n");
		return -EINVAL;
	}

	error = of_property_read_u32(np, "qcom,s2-timer", &pwrkey->s2_timer_ms);
	if (error || pwrkey->s2_timer_ms > PON_S2_TIMER_MAX_MS) {
		dev_err(pwrkey->dev, "invalid or missing qcom,s2-timer\n");
		return -EINVAL;
	}

	error = of_property_read_u32(np, "qcom,s2-type", &s2_type);
	if (error || s2_type > PON_RESET_TYPE_MAX) {
		dev_err(pwrkey->dev, "invalid or missing qcom,s2-type\n");
		return -EINVAL;
	}

	error = pm8941_pwrkey_config_reset(pwrkey, pwrkey->s1_timer_ms,
					   pwrkey->s2_timer_ms, s2_type);
	if (error)
		dev_err(pwrkey->dev, "failed to configure S1/S2 reset: %d\n",
			error);

	return error;
}

/*
 * The power key was held for the S1 time: as on the stock msm-5.4 kernel,
 * wait for the S2 time and then restart with the Xiaomi long-press restart
 * reason, whether or not the key is still held. The emergency restart skips
 * the reboot notifiers and device shutdown, which may hang on the stuck
 * system the user is trying to get out of, and still hands the kernel log
 * to the kmsg dumpers (pstore).
 *
 * Until then the thread waits in TASK_IDLE, which is not counted in the
 * load average and is skipped by the hung-task detector. (A thread that is
 * only created and never woken sleeps in TASK_UNINTERRUPTIBLE in kthread()
 * instead: "task longpress blocked for more than 120 seconds".)
 */
static bool pm8941_pwrkey_longpress_wait(struct pm8941_pwrkey *pwrkey)
{
	for (;;) {
		set_current_state(TASK_IDLE);
		if (kthread_should_stop()) {
			__set_current_state(TASK_RUNNING);
			return false;
		}
		/* Pairs with the fully ordered cmpxchg in the bark IRQ */
		if (atomic_read_acquire(&pwrkey->longpress_state) ==
		    PON_LONGPRESS_BARK)
			break;
		schedule();
	}
	__set_current_state(TASK_RUNNING);

	return true;
}

static int pm8941_pwrkey_longpress_thread(void *data)
{
	struct pm8941_pwrkey *pwrkey = data;
	u8 reason = PON_LONGPRESS_RESTART_REASON;
	struct nvmem_cell *cell = pwrkey->restart_reason;
	s64 wait_ms;

	if (!pm8941_pwrkey_longpress_wait(pwrkey))
		return 0;

	dev_emerg(pwrkey->dev,
		  "long press: power key held for %u ms, restarting (lp_kthread)\n",
		  pwrkey->s1_timer_ms);

	wait_ms = (s64)pwrkey->s2_timer_ms -
		  ktime_ms_delta(ktime_get(), pwrkey->bark_time);
	if (wait_ms > 0)
		msleep(wait_ms);

	/* The SDAM provider may have come up after this driver probed */
	if (!cell && pwrkey->restart_reason_deferred) {
		cell = nvmem_cell_get(pwrkey->dev, "restart_reason");
		if (IS_ERR(cell))
			cell = NULL;
	}

	if (cell && nvmem_cell_write(cell, &reason, sizeof(reason)) < 0)
		dev_err(pwrkey->dev, "failed to set the restart reason\n");

	emergency_restart();

	return 0;
}

static irqreturn_t pm8941_pwrkey_bark_irq(int irq, void *_data)
{
	struct pm8941_pwrkey *pwrkey = _data;
	ktime_t now = ktime_get();

	if (atomic_read(&pwrkey->longpress_state) != PON_LONGPRESS_IDLE)
		return IRQ_HANDLED;

	/*
	 * Store the bark time before the state changes: the thread can see
	 * PON_LONGPRESS_BARK before this handler wakes it.
	 */
	pwrkey->bark_time = now;
	if (atomic_cmpxchg(&pwrkey->longpress_state, PON_LONGPRESS_IDLE,
			   PON_LONGPRESS_BARK) != PON_LONGPRESS_IDLE)
		return IRQ_HANDLED;

	disable_irq_nosync(irq);
	dev_err(pwrkey->dev, "power key bark (long press)\n");
	wake_up_process(pwrkey->longpress_task);

	return IRQ_HANDLED;
}

static void pm8941_pwrkey_longpress_stop(void *data)
{
	struct pm8941_pwrkey *pwrkey = data;

	/* After a bark the thread restarts the system and never returns */
	if (atomic_cmpxchg(&pwrkey->longpress_state, PON_LONGPRESS_IDLE,
			   PON_LONGPRESS_STOPPED) == PON_LONGPRESS_IDLE)
		kthread_stop(pwrkey->longpress_task);
}

static int pm8941_pwrkey_longpress_init(struct pm8941_pwrkey *pwrkey,
					struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int error;

	if (!of_property_read_bool(dev->of_node, "qcom,use-bark"))
		return 0;

	pwrkey->bark_irq = platform_get_irq_byname(pdev, "kpdpwr-bark");
	if (pwrkey->bark_irq < 0)
		return pwrkey->bark_irq;

	/*
	 * Do not hold the power key back for the SDAM nvmem provider: if it
	 * is not there yet, the long-press thread looks the cell up itself.
	 */
	pwrkey->restart_reason = devm_nvmem_cell_get(dev, "restart_reason");
	if (IS_ERR(pwrkey->restart_reason)) {
		error = PTR_ERR(pwrkey->restart_reason);
		pwrkey->restart_reason = NULL;
		if (error == -EPROBE_DEFER)
			pwrkey->restart_reason_deferred = true;
		else
			dev_warn(dev, "no restart_reason cell (%d), long-press restart reason not set\n",
				 error);
	}

	atomic_set(&pwrkey->longpress_state, PON_LONGPRESS_IDLE);
	pwrkey->longpress_task = kthread_create(pm8941_pwrkey_longpress_thread,
						pwrkey, "longpress");
	if (IS_ERR(pwrkey->longpress_task)) {
		error = PTR_ERR(pwrkey->longpress_task);
		pwrkey->longpress_task = NULL;
		return error;
	}
	sched_set_fifo(pwrkey->longpress_task);
	/* Let it run now so that it waits in TASK_IDLE, not in kthread() */
	wake_up_process(pwrkey->longpress_task);

	error = devm_add_action_or_reset(dev, pm8941_pwrkey_longpress_stop,
					 pwrkey);
	if (error) {
		pwrkey->longpress_task = NULL;
		return error;
	}

	error = devm_request_threaded_irq(dev, pwrkey->bark_irq, NULL,
					  pm8941_pwrkey_bark_irq, IRQF_ONESHOT,
					  "pon_kpdpwr_bark", pwrkey);
	if (error) {
		dev_err(dev, "failed requesting bark IRQ: %d\n", error);
		return error;
	}

	return 0;
}

/* Share the parent PON wakeup source when parent PON wakeup is enabled. */
static struct device *pm8941_pwrkey_wakeup_dev(struct device *dev,
					       bool pon_child)
{
	if (IS_ENABLED(CONFIG_POWER_RESET_QCOM_PON_PARENT_WAKEUP) && pon_child &&
	    device_can_wakeup(dev->parent))
		return dev->parent;

	return dev;
}

static int pm8941_pwrkey_suspend(struct device *dev)
{
	struct pm8941_pwrkey *pwrkey = dev_get_drvdata(dev);

	if (device_may_wakeup(pwrkey->wakeup_dev)) {
		enable_irq_wake(pwrkey->irq);
		if (pwrkey->bark_irq > 0)
			enable_irq_wake(pwrkey->bark_irq);
	}

	return 0;
}

static int pm8941_pwrkey_resume(struct device *dev)
{
	struct pm8941_pwrkey *pwrkey = dev_get_drvdata(dev);

	if (device_may_wakeup(pwrkey->wakeup_dev)) {
		disable_irq_wake(pwrkey->irq);
		if (pwrkey->bark_irq > 0)
			disable_irq_wake(pwrkey->bark_irq);
	}

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pm8941_pwr_key_pm_ops,
				pm8941_pwrkey_suspend, pm8941_pwrkey_resume);

static int pm8941_pwrkey_probe(struct platform_device *pdev)
{
	struct pm8941_pwrkey *pwrkey;
	bool pull_up;
	struct device *parent;
	struct device_node *regmap_node;
	const __be32 *addr;
	u32 req_delay, mask, delay_shift;
	int error;

	if (of_property_read_u32(pdev->dev.of_node, "debounce", &req_delay))
		req_delay = 15625;

	if (req_delay > 2000000 || req_delay == 0) {
		dev_err(&pdev->dev, "invalid debounce time: %u\n", req_delay);
		return -EINVAL;
	}

	pull_up = of_property_read_bool(pdev->dev.of_node, "bias-pull-up");

	pwrkey = devm_kzalloc(&pdev->dev, sizeof(*pwrkey), GFP_KERNEL);
	if (!pwrkey)
		return -ENOMEM;

	pwrkey->dev = &pdev->dev;
	pwrkey->data = of_device_get_match_data(&pdev->dev);

	parent = pdev->dev.parent;
	regmap_node = pdev->dev.of_node;
	pwrkey->regmap = dev_get_regmap(parent, NULL);
	if (!pwrkey->regmap) {
		regmap_node = parent->of_node;
		/*
		 * We failed to get regmap for parent. Let's see if we are
		 * a child of pon node and read regmap and reg from its
		 * parent.
		 */
		pwrkey->regmap = dev_get_regmap(parent->parent, NULL);
		if (!pwrkey->regmap) {
			dev_err(&pdev->dev, "failed to locate regmap\n");
			return -ENODEV;
		}
	}

	addr = of_get_address(regmap_node, 0, NULL, NULL);
	if (!addr) {
		dev_err(&pdev->dev, "reg property missing\n");
		return -EINVAL;
	}
	pwrkey->baseaddr = be32_to_cpup(addr);

	if (pwrkey->data->has_pon_pbs) {
		/* PON_PBS base address is optional */
		addr = of_get_address(regmap_node, 1, NULL, NULL);
		if (addr)
			pwrkey->pon_pbs_baseaddr = be32_to_cpup(addr);
	}

	pwrkey->irq = platform_get_irq(pdev, 0);
	if (pwrkey->irq < 0)
		return pwrkey->irq;

	error = regmap_read(pwrkey->regmap, pwrkey->baseaddr + PON_REV2,
			    &pwrkey->revision);
	if (error) {
		dev_err(&pdev->dev, "failed to read revision: %d\n", error);
		return error;
	}

	error = regmap_read(pwrkey->regmap, pwrkey->baseaddr + PON_SUBTYPE,
			    &pwrkey->subtype);
	if (error) {
		dev_err(&pdev->dev, "failed to read subtype: %d\n", error);
		return error;
	}

	error = of_property_read_u32(pdev->dev.of_node, "linux,code",
				     &pwrkey->code);
	if (error) {
		dev_dbg(&pdev->dev,
			"no linux,code assuming power (%d)\n", error);
		pwrkey->code = KEY_POWER;
	}

	pwrkey->input = devm_input_allocate_device(&pdev->dev);
	if (!pwrkey->input) {
		dev_dbg(&pdev->dev, "unable to allocate input device\n");
		return -ENOMEM;
	}

	input_set_capability(pwrkey->input, EV_KEY, pwrkey->code);

	pwrkey->input->name = pwrkey->data->name;
	pwrkey->input->phys = pwrkey->data->phys;

	if (pwrkey->data->supports_debounce_config) {
		if (pwrkey->subtype >= PON_SUBTYPE_GEN2_PRIMARY) {
			mask = PON_DBC_DELAY_MASK_GEN2;
			delay_shift = PON_DBC_SHIFT_GEN2;
		} else {
			mask = PON_DBC_DELAY_MASK_GEN1;
			delay_shift = PON_DBC_SHIFT_GEN1;
		}

		req_delay = (req_delay << delay_shift) / USEC_PER_SEC;
		req_delay = ilog2(req_delay);

		error = regmap_update_bits(pwrkey->regmap,
					   pwrkey->baseaddr + PON_DBC_CTL,
					   mask,
					   req_delay);
		if (error) {
			dev_err(&pdev->dev, "failed to set debounce: %d\n",
				error);
			return error;
		}
	}

	error = pm8941_pwrkey_sw_debounce_init(pwrkey);
	if (error)
		return error;

	/*
	 * A GEN3 PON has no DBC setting here; a "debounce" property then
	 * sets the SW window instead (msm-5.4 qcom,kpdpwr-sw-debounce with
	 * qcom,pon-dbc-delay).
	 */
	if (!pwrkey->data->supports_debounce_config &&
	    of_property_present(pdev->dev.of_node, "debounce"))
		pwrkey->sw_debounce_time_us = req_delay;

	if (pwrkey->data->pull_up_bit) {
		error = regmap_update_bits(pwrkey->regmap,
					   pwrkey->baseaddr + PON_PULL_CTL,
					   pwrkey->data->pull_up_bit,
					   pull_up ? pwrkey->data->pull_up_bit :
						     0);
		if (error) {
			dev_err(&pdev->dev, "failed to set pull: %d\n", error);
			return error;
		}
	}

	error = pm8941_pwrkey_reset_init(pwrkey);
	if (error)
		return error;

	error = devm_request_threaded_irq(&pdev->dev, pwrkey->irq,
					  NULL, pm8941_pwrkey_irq,
					  IRQF_ONESHOT,
					  pwrkey->data->name, pwrkey);
	if (error) {
		dev_err(&pdev->dev, "failed requesting IRQ: %d\n", error);
		return error;
	}

	error = pm8941_pwrkey_longpress_init(pwrkey, pdev);
	if (error)
		return error;

	error = input_register_device(pwrkey->input);
	if (error) {
		dev_err(&pdev->dev, "failed to register input device: %d\n",
			error);
		return error;
	}

	if (pwrkey->data->supports_ps_hold_poff_config) {
		pwrkey->reboot_notifier.notifier_call = pm8941_reboot_notify;
		error = register_reboot_notifier(&pwrkey->reboot_notifier);
		if (error) {
			dev_err(&pdev->dev, "failed to register reboot notifier: %d\n",
				error);
			return error;
		}
	}

	platform_set_drvdata(pdev, pwrkey);

	/* A child of the PON node takes its regmap and reg from the PON */
	pwrkey->wakeup_dev = pm8941_pwrkey_wakeup_dev(&pdev->dev,
					regmap_node != pdev->dev.of_node);
	if (pwrkey->wakeup_dev == &pdev->dev)
		device_init_wakeup(&pdev->dev, 1);

	return 0;
}

static void pm8941_pwrkey_remove(struct platform_device *pdev)
{
	struct pm8941_pwrkey *pwrkey = platform_get_drvdata(pdev);

	if (pwrkey->data->supports_ps_hold_poff_config)
		unregister_reboot_notifier(&pwrkey->reboot_notifier);
}

static const struct pm8941_data pwrkey_data = {
	.pull_up_bit = PON_KPDPWR_PULL_UP,
	.status_bit = PON_KPDPWR_N_SET,
	.reset_timer_base = PON_KPDPWR_S1_TIMER,
	.name = "pm8941_pwrkey",
	.phys = "pm8941_pwrkey/input0",
	.supports_ps_hold_poff_config = true,
	.supports_debounce_config = true,
	.has_pon_pbs = false,
};

static const struct pm8941_data resin_data = {
	.pull_up_bit = PON_RESIN_PULL_UP,
	.status_bit = PON_RESIN_N_SET,
	.reset_timer_base = PON_RESIN_S1_TIMER,
	.name = "pm8941_resin",
	.phys = "pm8941_resin/input0",
	.supports_ps_hold_poff_config = true,
	.supports_debounce_config = true,
	.has_pon_pbs = false,
};

static const struct pm8941_data pon_gen3_pwrkey_data = {
	.status_bit = PON_GEN3_KPDPWR_N_SET,
	.reset_timer_base = PON_KPDPWR_S1_TIMER,
	.name = "pmic_pwrkey",
	.phys = "pmic_pwrkey/input0",
	.supports_ps_hold_poff_config = false,
	.supports_debounce_config = false,
	.has_pon_pbs = true,
};

static const struct pm8941_data pon_gen3_resin_data = {
	.status_bit = PON_GEN3_RESIN_N_SET,
	.reset_timer_base = PON_RESIN_S1_TIMER,
	.name = "pmic_resin",
	.phys = "pmic_resin/input0",
	.supports_ps_hold_poff_config = false,
	.supports_debounce_config = false,
	.has_pon_pbs = true,
};

static const struct of_device_id pm8941_pwr_key_id_table[] = {
	{ .compatible = "qcom,pm8941-pwrkey", .data = &pwrkey_data },
	{ .compatible = "qcom,pm8941-resin", .data = &resin_data },
	{ .compatible = "qcom,pmk8350-pwrkey", .data = &pon_gen3_pwrkey_data },
	{ .compatible = "qcom,pmk8350-resin", .data = &pon_gen3_resin_data },
	{ }
};
MODULE_DEVICE_TABLE(of, pm8941_pwr_key_id_table);

static struct platform_driver pm8941_pwrkey_driver = {
	.probe = pm8941_pwrkey_probe,
	.remove_new = pm8941_pwrkey_remove,
	.driver = {
		.name = "pm8941-pwrkey",
		.pm = pm_sleep_ptr(&pm8941_pwr_key_pm_ops),
		.of_match_table = of_match_ptr(pm8941_pwr_key_id_table),
	},
};
module_platform_driver(pm8941_pwrkey_driver);

MODULE_DESCRIPTION("PM8941 Power Key driver");
MODULE_LICENSE("GPL v2");
