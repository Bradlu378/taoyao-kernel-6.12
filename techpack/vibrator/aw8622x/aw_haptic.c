// SPDX-License-Identifier: GPL-2.0
/*
 * Awinic AW8622x and AW8624 LRA haptic I2C front end.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/interrupt.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeup.h>
#include "haptic.h"
#include "aw8624.h"
#include "aw8622x.h"

/******************************************************
 *
 * Marco
 *
 ******************************************************/
#define AWINIC_DRIVER_VERSION	("v0.1.0.1")
#define AWINIC_I2C_NAME		("awinic_haptic")
#define AWINIC_HAPTIC_NAME      ("awinic_haptic")
#define AW_READ_CHIPID_RETRIES	(5)
#define AW_I2C_RETRIES		(2)
#define AW8624_CHIP_ID		(0x24)
#define AW8622X_CHIP_ID		(0x00)
#define AW_REG_ID		(0x00)
#define AW8622X_REG_EFRD9	(0x64)

#ifdef ENABLE_PIN_CONTROL
static const char * const pctl_names[] = {
	"awinic_reset_reset",
	"awinic_reset_active",
	"awinic_interrupt_active",
};
#endif

static int awinic_i2c_read(struct awinic *awinic,
		unsigned char reg_addr, unsigned char *reg_data)
{
	int ret = -1;
	unsigned char cnt = 0;

	while (cnt < AW_I2C_RETRIES) {
		ret = i2c_smbus_read_byte_data(awinic->i2c, reg_addr);
		if (ret < 0) {
			aw_dev_err(awinic->dev, "%s: i2c_read cnt=%d error=%d\n",
				__func__, cnt, ret);
		} else {
			*reg_data = ret;
			break;
		}
		cnt++;
		usleep_range(2000, 3000);
	}

	return ret;
}

static int awinic_i2c_write(struct awinic *awinic,
		 unsigned char reg_addr, unsigned char reg_data)
{
	int ret = -1;
	unsigned char cnt = 0;

	while (cnt < AW_I2C_RETRIES) {
		ret =
		i2c_smbus_write_byte_data(awinic->i2c, reg_addr, reg_data);
		if (ret < 0) {
			aw_dev_err(awinic->dev, "%s: i2c_write cnt=%d error=%d\n",
				__func__, cnt, ret);
		} else {
			break;
		}
		cnt++;
		usleep_range(2000, 3000);
	}

	return ret;
}

#ifdef ENABLE_PIN_CONTROL
static int select_pin_ctl(struct awinic *awinic, const char *name)
{
	size_t i;
	int rc;

	for (i = 0; i < ARRAY_SIZE(awinic->pinctrl_state); i++) {
		const char *n = pctl_names[i];

		if (!strncmp(n, name, strlen(n))) {
			if (!awinic->pinctrl_state[i]) {
				rc = -EINVAL;
				goto exit;
			}
			rc = pinctrl_select_state(awinic->awinic_pinctrl,
						  awinic->pinctrl_state[i]);
			if (rc)
				aw_dev_err(awinic->dev,
					   "%s: cannot select '%s'\n", __func__, name);
			else
				aw_dev_dbg(awinic->dev,
					   "%s: selected '%s'\n", __func__, name);
			goto exit;
		}
	}

	rc = -EINVAL;
	aw_dev_dbg(awinic->dev, "%s: '%s' not found\n", __func__, name);

exit:
	return rc;
}

static int awinic_set_interrupt(struct awinic *awinic)
{
	int rc = select_pin_ctl(awinic, "awinic_interrupt_active");
	return rc;
}
#endif

static int awinic_hw_reset(struct awinic *awinic)
{
	aw_dev_info(awinic->dev, "%s enter\n", __func__);
#ifdef ENABLE_PIN_CONTROL
	select_pin_ctl(awinic, "awinic_reset_active");
	msleep(5);
	select_pin_ctl(awinic, "awinic_reset_reset");
	msleep(5);
	select_pin_ctl(awinic, "awinic_reset_active");
#endif

	if (awinic && gpio_is_valid(awinic->reset_gpio)) {
		gpio_set_value_cansleep(awinic->reset_gpio, 0);
		usleep_range(1000, 2000);
		gpio_set_value_cansleep(awinic->reset_gpio, 1);
		usleep_range(3500, 4000);
	} else {
		aw_dev_err(awinic->dev, "%s: failed\n", __func__);
	}
	return 0;
}

static int awinic_haptic_softreset(struct awinic *awinic)
{
	aw_dev_info(awinic->dev, "%s enter\n", __func__);
	awinic_i2c_write(awinic, AW_REG_ID, 0xAA);
	usleep_range(2000, 2500);
	return 0;
}

static int awinic_read_chipid(struct awinic *awinic,
				unsigned char *reg, unsigned char type)
{
	int ret = -1;
	unsigned char cnt = 0;

	aw_dev_info(awinic->dev, "%s: awinic i2c addr = 0x%02x", __func__, awinic->i2c->addr);
	while (cnt < AW_I2C_RETRIES) {
		ret = i2c_smbus_read_byte_data(awinic->i2c, AW_REG_ID);
		if (ret < 0) {
			if (type == AW_FIRST_TRY) {
				aw_dev_info(awinic->dev,
					"%s: reading chip id\n", __func__);
			} else if (type == AW_LAST_TRY) {
				aw_dev_err(awinic->dev,
					"%s: i2c_read cnt=%d error=%d\n",
					__func__, cnt, ret);
			} else {
				aw_dev_err(awinic->dev,
					"%s: type is error\n", __func__);
			}
		} else {
			*reg = ret;
			break;
		}
		cnt++;
		usleep_range(2000, 3000);
	}

	return ret;
}

static int awinic_parse_chipid(struct awinic *awinic)
{
	int ret = -1;
	unsigned char cnt = 0;
	unsigned char reg = 0;
	unsigned char ef_id = 0xff;
	u16 orig_addr = awinic->i2c->addr;

	while (cnt < AW_READ_CHIPID_RETRIES) {
		awinic->i2c->addr = orig_addr;
		awinic_hw_reset(awinic);

		ret = awinic_read_chipid(awinic, &reg, AW_FIRST_TRY);
		if (ret < 0 && awinic->aw8622x_i2c_addr) {
			awinic->i2c->addr = (u16)awinic->aw8622x_i2c_addr;
			aw_dev_info(awinic->dev,
				"%s: try to replace i2c addr [(0x%02X)] to read chip id again\n",
				__func__, awinic->i2c->addr);
			ret = awinic_read_chipid(awinic, &reg, AW_LAST_TRY);
			if (ret < 0) {
				awinic->i2c->addr = orig_addr;
				cnt++;
				usleep_range(2000, 3000);
				continue;
			}
		} else if (ret < 0) {
			cnt++;
			usleep_range(2000, 3000);
			continue;
		}

		switch (reg) {
		case AW8624_CHIP_ID:
			aw_dev_info(awinic->dev,
				"%s aw8624 detected\n", __func__);
			awinic->name = AW8624;
			awinic_haptic_softreset(awinic);
			return 0;
		case AW8622X_CHIP_ID:
			/* Distinguish products by AW8622X_REG_EFRD9. */
			awinic_i2c_read(awinic, AW8622X_REG_EFRD9, &ef_id);
			if ((ef_id & 0x41) == AW86224_5_EF_ID) {
				awinic->name = AW86224_5;
				aw_dev_info(awinic->dev,
					"%s aw86224_5 detected\n", __func__);
				awinic_haptic_softreset(awinic);
				return 0;
			} else if ((ef_id & 0x41) == AW86223_EF_ID) {
				awinic->name = AW86223;
				aw_dev_info(awinic->dev,
					"%s aw86223 detected\n", __func__);
				awinic_haptic_softreset(awinic);
				return 0;
			} else {
				aw_dev_info(awinic->dev,
					"%s unsupported ef_id = (0x%02X)\n",
					__func__, ef_id);
				break;
			}
		default:
			aw_dev_info(awinic->dev,
				"%s unsupported device revision (0x%x)\n",
			__func__, reg);
			break;
		}
		cnt++;

		usleep_range(2000, 3000);
	}

	return -EINVAL;
}

static int awinic_parse_dt(struct device *dev, struct awinic *awinic,
		struct device_node *np)
{
	unsigned int val = 0;

	awinic->reset_gpio = of_get_named_gpio(np, "reset-gpio", 0);
	if (awinic->reset_gpio >= 0) {
		aw_dev_dbg(awinic->dev,
			"%s: reset gpio provided ok\n", __func__);
	} else {

		int err = awinic->reset_gpio;

		awinic->reset_gpio = -1;
		aw_dev_err(awinic->dev,
			"%s: no reset gpio provided, will not HW reset device\n",
			__func__);
		return err == -EPROBE_DEFER ? err : -EINVAL;
	}

	awinic->irq_gpio = of_get_named_gpio(np, "irq-gpio", 0);
	if (awinic->irq_gpio == -EPROBE_DEFER)
		return -EPROBE_DEFER;
	if (awinic->irq_gpio < 0) {
		dev_err(dev, "%s: no irq gpio provided.\n", __func__);
		awinic->IsUsedIRQ = false;
	} else {
		aw_dev_info(awinic->dev,
			"%s: irq gpio provided ok.\n", __func__);
		awinic->IsUsedIRQ = true;
	}

	val = of_property_read_u32(np,
			"aw8622x_i2c_addr", &awinic->aw8622x_i2c_addr);
	if (val)
		aw_dev_dbg(awinic->dev,
			"%s: aw8622x_i2c_addr not specified, using client addr\n", __func__);
	else
		aw_dev_info(awinic->dev,
			"%s: configure aw8622x_i2c_addr ok\n", __func__);
	return 0;
}

/* Common FF part of the input device, as set up by the 5.4 probe. */
static void awinic_input_set_caps(struct input_dev *input_dev,
				  int effects_count)
{
	input_set_capability(input_dev, EV_FF, FF_CONSTANT);
	input_set_capability(input_dev, EV_FF, FF_GAIN);
	if (effects_count != 0) {
		input_set_capability(input_dev, EV_FF, FF_PERIODIC);
		input_set_capability(input_dev, EV_FF, FF_CUSTOM);
	}
}

static int awinic_aw8624_probe(struct awinic *awinic,
			       struct input_dev *input_dev,
			       struct device_node *np)
{
	struct i2c_client *i2c = awinic->i2c;
	struct aw8624 *aw8624;
	struct ff_device *ff;
	int effect_count_max;
	int irq_flags;
	int ret;

	aw8624 = devm_kzalloc(&i2c->dev, sizeof(*aw8624), GFP_KERNEL);
	if (!aw8624)
		return -ENOMEM;
	awinic->aw8624 = aw8624;

	aw8624->dev = awinic->dev;
	aw8624->i2c = awinic->i2c;
	aw8624->reset_gpio = awinic->reset_gpio;
	aw8624->irq_gpio = awinic->irq_gpio;

	device_init_wakeup(aw8624->dev, true);

	/* aw8624 rst & int */
	if (np) {
		ret = aw8624_parse_dt(&i2c->dev, aw8624, np);
		if (ret) {
			aw_dev_err(&i2c->dev,
				"%s: failed to parse device tree node\n",
				__func__);
			goto err_wakeup;
		}
	}

	aw8624->work_queue = alloc_workqueue("aw8624_vibrator_work_queue",
					     WQ_UNBOUND | WQ_HIGHPRI | WQ_MEM_RECLAIM,
					     1);
	if (!aw8624->work_queue) {
		dev_err(&i2c->dev,
			"%s: Error creating aw8624_vibrator_work_queue\n",
			__func__);
		ret = -ENOMEM;
		goto err_wakeup;
	}

	ret = aw8624_vibrator_init(aw8624);
	if (ret)
		goto err_wq;

	/* aw8624 irq */
	if (gpio_is_valid(aw8624->irq_gpio) &&
	    !(aw8624->flags & AW8624_FLAG_SKIP_INTERRUPTS)) {
		/* register irq handler */
		aw8624_interrupt_setup(aw8624);
		irq_flags = IRQF_TRIGGER_FALLING | IRQF_ONESHOT;
		ret = devm_request_threaded_irq(&i2c->dev,
				gpio_to_irq(aw8624->irq_gpio),
				NULL, aw8624_irq, irq_flags,
				"aw8624", aw8624);
		if (ret != 0) {
			dev_err(&i2c->dev, "%s: failed to request IRQ %d: %d\n",
				__func__, gpio_to_irq(aw8624->irq_gpio), ret);
			goto err_vibrator;
		}
		awinic->irq = gpio_to_irq(aw8624->irq_gpio);
		/* the IRQ is enabled; aw8624_haptic_play_mode() tracks it */
		aw8624->irq_sts_flag = 1;
		aw_dev_info(&i2c->dev, "%s: aw8624_irq success.\n", __func__);
	} else {
		aw_dev_info(&i2c->dev, "%s skipping IRQ registration\n", __func__);
		/* disable feature support if gpio was invalid */
		aw8624->flags |= AW8624_FLAG_SKIP_INTERRUPTS;
		aw_dev_info(&i2c->dev, "%s: aw8624_irq failed.\n", __func__);
	}

	aw8624_haptic_init(aw8624);
	aw8624_ram_init(aw8624);

	/* aw8624 input config */
	input_dev->name = "aw8624_haptic";
	input_set_drvdata(input_dev, aw8624);
	aw8624->input_dev = input_dev;
	awinic_input_set_caps(input_dev, aw8624->effects_count);
	if (aw8624->effects_count + 1 > FF_EFFECT_COUNT_MAX)
		effect_count_max = aw8624->effects_count + 1;
	else
		effect_count_max = FF_EFFECT_COUNT_MAX;
	ret = input_ff_create(input_dev, effect_count_max);
	if (ret < 0) {
		dev_err(aw8624->dev, "create FF input device failed, rc=%d\n",
			ret);
		goto err_irq;
	}
	/* set_gain_work: see aw8624_sw_init() */
	ff = input_dev->ff;
	ff->upload = aw8624_haptics_upload_effect;
	ff->playback = aw8624_haptics_playback;
	ff->erase = aw8624_haptics_erase;
	ff->set_gain = aw8624_haptics_set_gain;
	ret = input_register_device(input_dev);
	if (ret < 0) {
		dev_err(aw8624->dev, "register input device failed, rc=%d\n",
			ret);
		goto err_irq;
	}

	return 0;

	/* the FF state goes with the devm input device */
err_irq:
	if (awinic->irq) {
		devm_free_irq(&i2c->dev, awinic->irq, aw8624);
		awinic->irq = 0;
	}
err_vibrator:
	aw8624_haptic_remove(aw8624);
err_wq:
	if (aw8624->work_queue) {
		destroy_workqueue(aw8624->work_queue);
		aw8624->work_queue = NULL;
	}
err_wakeup:
	device_init_wakeup(aw8624->dev, false);
	awinic->aw8624 = NULL;
	return ret;
}

static int awinic_aw8622x_probe(struct awinic *awinic,
				struct input_dev *input_dev,
				struct device_node *np)
{
	struct i2c_client *i2c = awinic->i2c;
	struct aw8622x *aw8622x;
	struct ff_device *ff;
	int effect_count_max;
	int irq_flags;
	int ret;

	aw8622x = devm_kzalloc(&i2c->dev, sizeof(*aw8622x), GFP_KERNEL);
	if (!aw8622x)
		return -ENOMEM;
	awinic->aw8622x = aw8622x;

	aw8622x->dev = awinic->dev;
	aw8622x->i2c = awinic->i2c;
	aw8622x->reset_gpio = awinic->reset_gpio;
	aw8622x->irq_gpio = awinic->irq_gpio;
	aw8622x->isUsedIntn = awinic->IsUsedIRQ;

	aw8622x->level = 0x80;

	device_init_wakeup(aw8622x->dev, true);

	/* chip qualify */
	if (!aw8622x_check_qualify(aw8622x)) {
		aw_dev_err(&i2c->dev,
			"%s:unqualified chip!\n", __func__);

		ret = -ENODEV;
		goto err_out;
	}
	if (np) {
		ret = aw8622x_parse_dt(&i2c->dev, aw8622x, np);
		if (ret) {
			aw_dev_err(&i2c->dev,
				"%s: failed to parse device tree node\n",
				__func__);
			goto err_out;
		}
	}

	aw8622x->work_queue = alloc_workqueue("aw8622x_vibrator_work_queue",
					      WQ_UNBOUND | WQ_HIGHPRI | WQ_MEM_RECLAIM,
					      1);
	if (!aw8622x->work_queue) {
		dev_err(&i2c->dev,
			"%s: Error creating aw8622x_vibrator_work_queue\n",
			__func__);
		ret = -ENOMEM;
		goto err_out;
	}

	ret = aw8622x_vibrator_init(aw8622x);
	if (ret)
		goto err_wq;

	/* aw8622x irq */
	if (gpio_is_valid(aw8622x->irq_gpio) &&
	    !(aw8622x->flags & AW8622X_FLAG_SKIP_INTERRUPTS)) {
		/* register irq handler */
		aw8622x_interrupt_setup(aw8622x);
		irq_flags = IRQF_TRIGGER_FALLING | IRQF_ONESHOT;
		ret = devm_request_threaded_irq(&i2c->dev,
				gpio_to_irq(aw8622x->irq_gpio),
				NULL, aw8622x_irq, irq_flags,
				"aw8622x", aw8622x);
		if (ret != 0) {
			aw_dev_err(&i2c->dev,
				"%s: failed to request IRQ %d: %d\n",
				__func__,
				gpio_to_irq(aw8622x->irq_gpio),
				ret);
			goto err_vibrator;
		}
		awinic->irq = gpio_to_irq(aw8622x->irq_gpio);
	} else {
		aw_dev_err(&i2c->dev,
			"%s skipping IRQ registration\n", __func__);
		/* disable feature support if gpio was invalid */
		aw8622x->flags |= AW8622X_FLAG_SKIP_INTERRUPTS;
	}

	aw8622x_haptic_init(aw8622x);
	aw8622x_ram_work_init(aw8622x);

	/* aw8622x input config */
	input_dev->name = "awinic_haptic";
	input_set_drvdata(input_dev, aw8622x);
	aw8622x->input_dev = input_dev;
	awinic_input_set_caps(input_dev, aw8622x->effects_count);

	if (aw8622x->effects_count + 1 > FF_EFFECT_COUNT_MAX)
		effect_count_max = aw8622x->effects_count + 1;
	else
		effect_count_max = FF_EFFECT_COUNT_MAX;
	ret = input_ff_create(input_dev, effect_count_max);
	if (ret < 0) {
		dev_err(aw8622x->dev, "create FF input device failed, rc=%d\n",
			ret);
		goto err_irq;
	}
	/* set_gain_work: see aw8622x_sw_init() */
	ff = input_dev->ff;
	ff->upload = aw8622x_haptics_upload_effect;
	ff->playback = aw8622x_haptics_playback;
	ff->erase = aw8622x_haptics_erase;
	ff->set_gain = aw8622x_haptics_set_gain;
	ret = input_register_device(input_dev);
	if (ret < 0) {
		aw_dev_err(aw8622x->dev, "register input device failed, rc=%d\n",
			ret);
		goto err_irq;
	}

	return 0;

	/* the FF state goes with the devm input device */
err_irq:
	if (awinic->irq) {
		devm_free_irq(&i2c->dev, awinic->irq, aw8622x);
		awinic->irq = 0;
	}
err_vibrator:
	aw8622x_haptic_remove(aw8622x);
err_wq:
	if (aw8622x->work_queue) {
		destroy_workqueue(aw8622x->work_queue);
		aw8622x->work_queue = NULL;
	}
err_out:
	device_init_wakeup(aw8622x->dev, false);
	awinic->aw8622x = NULL;
	return ret;
}

static int awinic_i2c_probe(struct i2c_client *i2c)
{
	struct awinic *awinic;
	struct input_dev *input_dev;
	struct device_node *np = i2c->dev.of_node;
	int ret = -1;
#ifdef ENABLE_PIN_CONTROL
	int i;
#endif

	aw_dev_dbg(&i2c->dev, "%s enter\n", __func__);
	if (!i2c_check_functionality(i2c->adapter, I2C_FUNC_I2C)) {
		aw_dev_err(&i2c->dev, "check_functionality failed\n");
		return -EIO;
	}

	awinic = devm_kzalloc(&i2c->dev, sizeof(struct awinic), GFP_KERNEL);
	if (awinic == NULL)
		return -ENOMEM;

	input_dev = devm_input_allocate_device(&i2c->dev);
	if (!input_dev)
		return -ENOMEM;

	awinic->dev = &i2c->dev;
	awinic->i2c = i2c;

	i2c_set_clientdata(i2c, awinic);
	/* awinic rst & int */
	if (np) {
		ret = awinic_parse_dt(&i2c->dev, awinic, np);
		if (ret) {
			aw_dev_err(&i2c->dev,
				"%s: failed to parse device tree node\n",
				__func__);
			return ret;
		}
	}
	awinic->enable_pin_control = 0;
#ifdef ENABLE_PIN_CONTROL
	awinic->awinic_pinctrl = devm_pinctrl_get(&i2c->dev);
	if (IS_ERR(awinic->awinic_pinctrl)) {
		if (PTR_ERR(awinic->awinic_pinctrl) == -EPROBE_DEFER) {
			aw_dev_err(&i2c->dev, "pinctrl not ready\n");
			return -EPROBE_DEFER;
		}
		aw_dev_err(&i2c->dev, "Target does not use pinctrl\n");
		awinic->awinic_pinctrl = NULL;
		return -EINVAL;
	}
	for (i = 0; i < ARRAY_SIZE(awinic->pinctrl_state); i++) {
		const char *n = pctl_names[i];
		struct pinctrl_state *state =
			pinctrl_lookup_state(awinic->awinic_pinctrl, n);

		if (!IS_ERR(state)) {
			aw_dev_dbg(&i2c->dev, "%s: found pin control %s\n",
				   __func__, n);
			awinic->pinctrl_state[i] = state;
			awinic->enable_pin_control = 1;
			continue;
		}
		aw_dev_err(&i2c->dev, "cannot find '%s'\n", n);
	}
	if (awinic->enable_pin_control)
		awinic_set_interrupt(awinic);
#endif
	if (!awinic->enable_pin_control) {
		if (gpio_is_valid(awinic->reset_gpio)) {
			ret = devm_gpio_request_one(&i2c->dev, awinic->reset_gpio,
				GPIOF_OUT_INIT_LOW, "awinic_rst");
			if (ret) {
				aw_dev_err(&i2c->dev,
					"%s: rst request failed\n", __func__);
				return ret;
			}
		}
	}
	if (gpio_is_valid(awinic->irq_gpio)) {
		ret = devm_gpio_request_one(&i2c->dev, awinic->irq_gpio,
			GPIOF_IN, "awinic_int");
		if (ret) {
			aw_dev_err(&i2c->dev,
				"%s: int request failed\n", __func__);
			return ret;
		}
	}
	/* parse chip id */
	ret = awinic_parse_chipid(awinic);
	if (ret < 0) {
		aw_dev_err(&i2c->dev, "%s: awinic parse chipid failed\n",
			__func__);
		return ret;
	}

	if (awinic->name == AW8624)
		ret = awinic_aw8624_probe(awinic, input_dev, np);
	else if (awinic->name == AW86223 || awinic->name == AW86224_5)
		ret = awinic_aw8622x_probe(awinic, input_dev, np);
	else
		ret = -ENODEV;
	if (ret)
		return ret;

	aw_dev_info(&i2c->dev, "%s probe completed successfully!\n", __func__);
	return 0;
}

static void awinic_i2c_remove(struct i2c_client *i2c)
{
	struct awinic *awinic = i2c_get_clientdata(i2c);

	aw_dev_info(&i2c->dev, "%s enter\n", __func__);

	if (awinic->name == AW8624 && awinic->aw8624) {
		aw_dev_err(&i2c->dev, "%s remove aw8624\n", __func__);
		/* no new FF requests, then no new interrupts, then teardown */
		input_unregister_device(awinic->aw8624->input_dev);
		if (awinic->irq) {
			devm_free_irq(&i2c->dev, awinic->irq, awinic->aw8624);
			awinic->irq = 0;
		}
		aw8624_haptic_remove(awinic->aw8624);
		device_init_wakeup(awinic->aw8624->dev, false);
		awinic->aw8624 = NULL;
	} else if ((awinic->name == AW86223 || awinic->name == AW86224_5) &&
		   awinic->aw8622x) {
		aw_dev_err(&i2c->dev, "%s remove aw8622x\n", __func__);
		input_unregister_device(awinic->aw8622x->input_dev);
		if (awinic->irq) {
			devm_free_irq(&i2c->dev, awinic->irq, awinic->aw8622x);
			awinic->irq = 0;
		}
		aw8622x_haptic_remove(awinic->aw8622x);
		device_init_wakeup(awinic->dev, false);
		awinic->aw8622x = NULL;
	} else {
		aw_dev_err(&i2c->dev, "%s no chip\n", __func__);
	}

	aw_dev_info(&i2c->dev, "%s exit\n", __func__);
}

static const struct i2c_device_id awinic_i2c_id[] = {
	{ AWINIC_I2C_NAME, 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, awinic_i2c_id);

static const struct of_device_id awinic_dt_match[] = {
	{ .compatible = "awinic,awinic_haptic" },
	{ },
};
MODULE_DEVICE_TABLE(of, awinic_dt_match);

static struct i2c_driver awinic_i2c_driver = {
	.driver = {
		.name = AWINIC_I2C_NAME,
		.of_match_table = awinic_dt_match,
		.suppress_bind_attrs = true,
	},
	.probe = awinic_i2c_probe,
	.remove = awinic_i2c_remove,
	.id_table = awinic_i2c_id,
};

static int __init awinic_i2c_init(void)
{
	int ret = 0;

	pr_info("awinic driver version %s\n", AWINIC_DRIVER_VERSION);

	ret = i2c_add_driver(&awinic_i2c_driver);
	if (ret) {
		pr_err("fail to add awinic device into i2c\n");
		return ret;
	}

	return 0;
}

late_initcall(awinic_i2c_init);

static void __exit awinic_i2c_exit(void)
{
	i2c_del_driver(&awinic_i2c_driver);
}
module_exit(awinic_i2c_exit);

MODULE_DESCRIPTION("awinic Haptic Driver");
MODULE_LICENSE("GPL v2");
