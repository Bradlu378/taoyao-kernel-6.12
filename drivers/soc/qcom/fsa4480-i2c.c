// SPDX-License-Identifier: GPL-2.0-only
/* Copyright (c) 2018-2020, The Linux Foundation. All rights reserved.
 *
 * FSA4480 (and the pin compatible ET7480 / DIO4480) USB-C analog audio
 * switch, as used by the msm-5.4 audio stack: the WCD MBHC and the lahaina
 * machine driver call fsa4480_reg_notifier() / fsa4480_switch_event()
 * (include/linux/soc/qcom/fsa4480-i2c.h) on the node behind their
 * "fsa4480-i2c-handle" phandle. Analog audio accessory insertion is learnt
 * from the QTI UCSI glink connector status notifier
 * (include/linux/usb/ucsi_glink.h).
 */
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/soc/qcom/fsa4480-i2c.h>
#include <linux/usb/typec.h>
#include <linux/usb/ucsi_glink.h>
#include <linux/workqueue.h>

#define FSA4480_I2C_NAME	"fsa4480-driver"

#define ET7480_ID		0x00
#define FSA4480_SWITCH_SETTINGS	0x04
#define FSA4480_SWITCH_CONTROL	0x05
#define FSA4480_SWITCH_STATUS1	0x07
#define FSA4480_SLOW_L		0x08
#define FSA4480_SLOW_R		0x09
#define FSA4480_SLOW_MIC	0x0A
#define FSA4480_SLOW_SENSE	0x0B
#define FSA4480_SLOW_GND	0x0C
#define FSA4480_DELAY_L_R	0x0D
#define FSA4480_DELAY_L_MIC	0x0E
#define FSA4480_DELAY_L_SENSE	0x0F
#define FSA4480_DELAY_L_AGND	0x10
#define FSA4480_RESET		0x1E
#define ET7480_ID_VALUE		0x88
#define DIO4480_ID_VALUE	0xF1

struct fsa4480_priv {
	struct regmap *regmap;
	struct device *dev;
	struct notifier_block nb;
	atomic_t usbc_mode;
	struct work_struct usbc_analog_work;
	struct blocking_notifier_head fsa4480_notifier;
	struct mutex notification_lock;
	unsigned int switch_control;
	bool dio4480;
};

struct fsa4480_reg_val {
	u16 reg;
	u8 val;
};

static const struct regmap_config fsa4480_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = FSA4480_RESET,
};

static const struct fsa4480_reg_val fsa_reg_i2c_defaults[] = {
	{FSA4480_SLOW_L, 0x00},
	{FSA4480_SLOW_R, 0x00},
	{FSA4480_SLOW_MIC, 0x00},
	{FSA4480_SLOW_SENSE, 0x00},
	{FSA4480_SLOW_GND, 0x00},
	{FSA4480_DELAY_L_R, 0x00},
	{FSA4480_DELAY_L_MIC, 0x00},
	{FSA4480_DELAY_L_SENSE, 0x00},
	{FSA4480_DELAY_L_AGND, 0x09},
	{FSA4480_SWITCH_SETTINGS, 0xF8},
};

static void fsa4480_usbc_update_settings(struct fsa4480_priv *fsa_priv,
		u32 switch_control, u32 switch_enable)
{
	unsigned int prev_control = 0, prev_enable = 0;

	if (!fsa_priv->regmap) {
		dev_err(fsa_priv->dev, "%s: regmap invalid\n", __func__);
		return;
	}

	regmap_read(fsa_priv->regmap, FSA4480_SWITCH_CONTROL, &prev_control);
	regmap_read(fsa_priv->regmap, FSA4480_SWITCH_SETTINGS, &prev_enable);

	if (prev_control == switch_control && prev_enable == switch_enable) {
		dev_dbg(fsa_priv->dev, "%s: settings unchanged\n", __func__);
		return;
	}

	regmap_write(fsa_priv->regmap, FSA4480_SWITCH_SETTINGS, 0x80);
	regmap_write(fsa_priv->regmap, FSA4480_SWITCH_CONTROL, switch_control);
	/* FSA4480 chip hardware requirement */
	usleep_range(50, 55);
	regmap_write(fsa_priv->regmap, FSA4480_SWITCH_SETTINGS, switch_enable);
}

static int fsa4480_usbc_event_changed(struct notifier_block *nb_ptr,
				      unsigned long evt, void *ptr)
{
	struct fsa4480_priv *fsa_priv =
			container_of(nb_ptr, struct fsa4480_priv, nb);
	struct ucsi_glink_constat_info *info = ptr;
	struct device *dev = fsa_priv->dev;
	enum typec_accessory acc;

	if (!info)
		return NOTIFY_DONE;

	acc = info->acc;

	dev_dbg(dev, "%s: USB change event received, audio switch %s, accessory %d, usbc mode %d, expected %d\n",
		__func__, fsa_priv->dio4480 ? "dio4480" : "fsa4480/et7480",
		acc, atomic_read(&fsa_priv->usbc_mode), TYPEC_ACCESSORY_AUDIO);

	switch (acc) {
	case TYPEC_ACCESSORY_AUDIO:
	case TYPEC_ACCESSORY_NONE:
		if (atomic_read(&fsa_priv->usbc_mode) == acc)
			break; /* filter notifications received before */
		atomic_set(&fsa_priv->usbc_mode, acc);

		dev_dbg(dev, "%s: queueing usbc_analog_work\n", __func__);
		pm_stay_awake(fsa_priv->dev);
		queue_work(system_freezable_wq, &fsa_priv->usbc_analog_work);
		break;
	default:
		break;
	}

	return NOTIFY_OK;
}

static int fsa4480_usbc_analog_setup_switches(struct fsa4480_priv *fsa_priv)
{
	struct device *dev = fsa_priv->dev;
	int mode;

	mutex_lock(&fsa_priv->notification_lock);
	/* get latest mode again within locked context */
	mode = atomic_read(&fsa_priv->usbc_mode);

	dev_dbg(dev, "%s: setting GPIOs active = %d\n",
		__func__, mode != TYPEC_ACCESSORY_NONE);

	switch (mode) {
	/* add all modes FSA should notify for in here */
	case TYPEC_ACCESSORY_AUDIO:
		/* activate switches */
		fsa4480_usbc_update_settings(fsa_priv, 0x00, 0x9F);

		/* notify call chain on event */
		blocking_notifier_call_chain(&fsa_priv->fsa4480_notifier,
					     mode, NULL);
		break;
	case TYPEC_ACCESSORY_NONE:
		/* notify call chain on event */
		blocking_notifier_call_chain(&fsa_priv->fsa4480_notifier,
					     TYPEC_ACCESSORY_NONE, NULL);

		/* deactivate switches */
		fsa4480_usbc_update_settings(fsa_priv, 0x18, 0xF8);
		break;
	default:
		/* ignore other usb connection modes */
		break;
	}

	mutex_unlock(&fsa_priv->notification_lock);
	return 0;
}

/*
 * Look up the bound FSA4480 behind @node. Returns the driver data with a
 * reference on the i2c client that the caller drops with put_device(), or
 * an ERR_PTR: -EINVAL for a bad node, -EPROBE_DEFER while the device has
 * not been created or bound yet.
 */
static struct fsa4480_priv *fsa4480_get_priv(struct device_node *node,
					     struct i2c_client **client)
{
	struct fsa4480_priv *fsa_priv;

	if (!node)
		return ERR_PTR(-EINVAL);

	*client = of_find_i2c_device_by_node(node);
	if (!*client)
		return ERR_PTR(-EPROBE_DEFER);

	fsa_priv = i2c_get_clientdata(*client);
	if (!fsa_priv) {
		put_device(&(*client)->dev);
		*client = NULL;
		return ERR_PTR(-EPROBE_DEFER);
	}

	return fsa_priv;
}

/*
 * fsa4480_reg_notifier - register notifier block with fsa driver
 *
 * @nb - notifier block of fsa4480
 * @node - phandle node to fsa4480 device
 *
 * Returns 0 on success, or error code
 */
int fsa4480_reg_notifier(struct notifier_block *nb,
			 struct device_node *node)
{
	struct i2c_client *client = NULL;
	struct fsa4480_priv *fsa_priv;
	int rc;

	fsa_priv = fsa4480_get_priv(node, &client);
	if (IS_ERR(fsa_priv))
		return PTR_ERR(fsa_priv);

	rc = blocking_notifier_chain_register(&fsa_priv->fsa4480_notifier, nb);
	if (rc)
		goto out;

	/*
	 * as part of the init sequence check if there is a connected
	 * USB C analog adapter
	 */
	dev_dbg(fsa_priv->dev, "%s: verify if USB adapter is already inserted\n",
		__func__);
	rc = fsa4480_usbc_analog_setup_switches(fsa_priv);
	mutex_lock(&fsa_priv->notification_lock);
	regmap_update_bits(fsa_priv->regmap, FSA4480_SWITCH_CONTROL, 0x07,
			   fsa_priv->switch_control);
	mutex_unlock(&fsa_priv->notification_lock);
out:
	put_device(&client->dev);
	return rc;
}
EXPORT_SYMBOL(fsa4480_reg_notifier);

/*
 * fsa4480_unreg_notifier - unregister notifier block with fsa driver
 *
 * @nb - notifier block of fsa4480
 * @node - phandle node to fsa4480 device
 *
 * Returns 0 on pass, or error code
 */
int fsa4480_unreg_notifier(struct notifier_block *nb,
			   struct device_node *node)
{
	struct i2c_client *client = NULL;
	struct fsa4480_priv *fsa_priv;
	int rc;

	fsa_priv = fsa4480_get_priv(node, &client);
	if (IS_ERR(fsa_priv))
		return PTR_ERR(fsa_priv) == -EPROBE_DEFER ? -EINVAL :
							   PTR_ERR(fsa_priv);

	mutex_lock(&fsa_priv->notification_lock);
	fsa4480_usbc_update_settings(fsa_priv, 0x18, 0xF8);
	rc = blocking_notifier_chain_unregister(&fsa_priv->fsa4480_notifier,
						nb);
	mutex_unlock(&fsa_priv->notification_lock);

	put_device(&client->dev);
	return rc;
}
EXPORT_SYMBOL(fsa4480_unreg_notifier);

static int fsa4480_validate_display_port_settings(struct fsa4480_priv *fsa_priv)
{
	unsigned int switch_status = 0;

	regmap_read(fsa_priv->regmap, FSA4480_SWITCH_STATUS1, &switch_status);

	if ((switch_status != 0x23) && (switch_status != 0x1C)) {
		dev_err(fsa_priv->dev, "AUX SBU1/2 switch status is invalid = %u\n",
			switch_status);
		return -EIO;
	}

	return 0;
}

/*
 * fsa4480_switch_event - configure FSA switch position based on event
 *
 * @node - phandle node to fsa4480 device
 * @event - fsa_function enum
 *
 * Returns int on whether the switch happened or not
 */
int fsa4480_switch_event(struct device_node *node,
			 enum fsa_function event)
{
	struct i2c_client *client = NULL;
	struct fsa4480_priv *fsa_priv;
	int rc = 0;

	fsa_priv = fsa4480_get_priv(node, &client);
	if (IS_ERR(fsa_priv))
		return -EINVAL;

	if (!fsa_priv->regmap) {
		rc = -EINVAL;
		goto out;
	}

	mutex_lock(&fsa_priv->notification_lock);
	switch (event) {
	case FSA_MIC_GND_SWAP:
		regmap_read(fsa_priv->regmap, FSA4480_SWITCH_CONTROL,
			    &fsa_priv->switch_control);
		if ((fsa_priv->switch_control & 0x07) == 0x07)
			fsa_priv->switch_control = 0x0;
		else
			fsa_priv->switch_control = 0x7;
		fsa4480_usbc_update_settings(fsa_priv, fsa_priv->switch_control,
					     0x9F);
		break;
	case FSA_USBC_ORIENTATION_CC1:
		fsa4480_usbc_update_settings(fsa_priv, 0x18, 0xF8);
		rc = fsa4480_validate_display_port_settings(fsa_priv);
		break;
	case FSA_USBC_ORIENTATION_CC2:
		fsa4480_usbc_update_settings(fsa_priv, 0x78, 0xF8);
		rc = fsa4480_validate_display_port_settings(fsa_priv);
		break;
	case FSA_USBC_DISPLAYPORT_DISCONNECTED:
		fsa4480_usbc_update_settings(fsa_priv, 0x18, 0xF8);
		break;
	default:
		break;
	}
	mutex_unlock(&fsa_priv->notification_lock);

out:
	put_device(&client->dev);
	return rc;
}
EXPORT_SYMBOL(fsa4480_switch_event);

static void fsa4480_usbc_analog_work_fn(struct work_struct *work)
{
	struct fsa4480_priv *fsa_priv =
		container_of(work, struct fsa4480_priv, usbc_analog_work);

	fsa4480_usbc_analog_setup_switches(fsa_priv);
	pm_relax(fsa_priv->dev);
}

static void fsa4480_update_reg_defaults(struct regmap *regmap)
{
	u8 i;

	for (i = 0; i < ARRAY_SIZE(fsa_reg_i2c_defaults); i++)
		regmap_write(regmap, fsa_reg_i2c_defaults[i].reg,
			     fsa_reg_i2c_defaults[i].val);
}

static int fsa4480_probe(struct i2c_client *i2c)
{
	struct fsa4480_priv *fsa_priv;
	unsigned int reg_val = 0;
	u32 use_powersupply = 0;
	int rc;

	fsa_priv = devm_kzalloc(&i2c->dev, sizeof(*fsa_priv), GFP_KERNEL);
	if (!fsa_priv)
		return -ENOMEM;

	fsa_priv->dev = &i2c->dev;

	if (!of_property_read_u32(i2c->dev.of_node, "qcom,use-power-supply",
				  &use_powersupply) && use_powersupply)
		dev_warn(&i2c->dev,
			 "qcom,use-power-supply is not supported, using UCSI glink\n");

	fsa_priv->regmap = devm_regmap_init_i2c(i2c, &fsa4480_regmap_config);
	if (IS_ERR(fsa_priv->regmap)) {
		rc = PTR_ERR(fsa_priv->regmap);
		dev_err(&i2c->dev, "%s: Failed to initialize regmap: %d\n",
			__func__, rc);
		return rc;
	}

	fsa4480_update_reg_defaults(fsa_priv->regmap);

	atomic_set(&fsa_priv->usbc_mode, TYPEC_ACCESSORY_NONE);
	mutex_init(&fsa_priv->notification_lock);
	BLOCKING_INIT_NOTIFIER_HEAD(&fsa_priv->fsa4480_notifier);
	INIT_WORK(&fsa_priv->usbc_analog_work, fsa4480_usbc_analog_work_fn);
	if (!IS_ENABLED(CONFIG_QCOM_FSA4480_NO_WAKEUP))
		device_init_wakeup(fsa_priv->dev, true);

	if (!regmap_read(fsa_priv->regmap, ET7480_ID, &reg_val) &&
	    reg_val == DIO4480_ID_VALUE) {
		fsa_priv->dio4480 = true;
		dev_dbg(&i2c->dev, "audio switch is dio4480, id 0x%x\n", reg_val);
	} else {
		fsa_priv->dio4480 = false;
		dev_dbg(&i2c->dev, "audio switch is fsa4480/et7480, id 0x%x\n",
			reg_val);
	}

	fsa_priv->nb.notifier_call = fsa4480_usbc_event_changed;
	fsa_priv->nb.priority = 0;
	rc = register_ucsi_glink_notifier(&fsa_priv->nb);
	if (rc) {
		dev_err(&i2c->dev,
			"%s: ucsi glink notifier registration failed: %d\n",
			__func__, rc);
		cancel_work_sync(&fsa_priv->usbc_analog_work);
		pm_relax(fsa_priv->dev);
		device_init_wakeup(fsa_priv->dev, false);
		mutex_destroy(&fsa_priv->notification_lock);
		return rc;
	}

	/* the audio drivers look the driver data up through the i2c client */
	i2c_set_clientdata(i2c, fsa_priv);

	return 0;
}

static void fsa4480_remove(struct i2c_client *i2c)
{
	struct fsa4480_priv *fsa_priv = i2c_get_clientdata(i2c);

	if (!fsa_priv)
		return;

	unregister_ucsi_glink_notifier(&fsa_priv->nb);
	cancel_work_sync(&fsa_priv->usbc_analog_work);
	fsa4480_usbc_update_settings(fsa_priv, 0x18, 0xF8);
	pm_relax(fsa_priv->dev);
	device_init_wakeup(fsa_priv->dev, false);
	i2c_set_clientdata(i2c, NULL);
	mutex_destroy(&fsa_priv->notification_lock);
}

static const struct of_device_id fsa4480_i2c_dt_match[] = {
	{
		.compatible = "qcom,fsa4480-i2c",
	},
	{}
};
MODULE_DEVICE_TABLE(of, fsa4480_i2c_dt_match);

static struct i2c_driver fsa4480_i2c_driver = {
	.driver = {
		.name = FSA4480_I2C_NAME,
		.of_match_table = fsa4480_i2c_dt_match,
	},
	.probe = fsa4480_probe,
	.remove = fsa4480_remove,
};

static int __init fsa4480_init(void)
{
	int rc;

	rc = i2c_add_driver(&fsa4480_i2c_driver);
	if (rc)
		pr_err("fsa4480: Failed to register I2C driver: %d\n", rc);

	return rc;
}
module_init(fsa4480_init);

static void __exit fsa4480_exit(void)
{
	i2c_del_driver(&fsa4480_i2c_driver);
}
module_exit(fsa4480_exit);

MODULE_DESCRIPTION("FSA4480 I2C driver");
MODULE_LICENSE("GPL v2");
