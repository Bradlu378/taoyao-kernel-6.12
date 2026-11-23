// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Force feedback support for AKSYS QRD USB/Bluetooth gamepad adapters
 * Copyright (c) 2020, Daniel@AKsys <daniel@aksys.co.kr>
 */

/* #define DEBUG */

#include <linux/input.h>
#include <linux/slab.h>
#include <linux/hid.h>
#include <linux/module.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#define USB_VENDER_ID_QUALCOMM		0x0a12
#define USB_VENDER_ID_TEMP_HHG_AKSY	0x1234
#define USB_PRODUCT_ID_AKSYS_HHG	0x1000

#define TOUCH_SCREEN 4 // (0x09, 0x04)
#define GAMEPAD 5 // (0x09, 0x05)

#define AKSYS_QRD_USB 0x1000
#define AKSYS_ANDROID_BT 0x0016

struct aksys_qrd_data {
	struct hid_device *hdev;
	unsigned int opened;
#ifdef CONFIG_AKSYS_QRD_FF
	struct work_struct bt_work;
	spinlock_t lock;
	u8 left, right;
	bool removing;
#endif
};

#ifdef CONFIG_AKSYS_QRD_FF
struct aksys_qrd_ff_device {
	struct hid_report *report;
};

static void aksys_qrd_bt_work(struct work_struct *work)
{
	struct aksys_qrd_data *data =
		container_of(work, struct aksys_qrd_data, bt_work);
	unsigned long flags;
	u8 *buf;

	buf = kmalloc(4, GFP_KERNEL);
	if (!buf)
		return;

	spin_lock_irqsave(&data->lock, flags);
	buf[0] = 0x03;			// Report ID
	buf[1] = 0x91;			// Vibration index
	buf[2] = data->left;		// Left Motor Force
	buf[3] = data->right;		// Right Motor Force
	spin_unlock_irqrestore(&data->lock, flags);

	hid_hw_output_report(data->hdev, buf, 4);
	kfree(buf);
}

static int aksys_qrd_play(struct input_dev *dev, void *data,
			 struct ff_effect *effect)
{
	u32 left, right;
	struct hid_device *hid = input_get_drvdata(dev);
	struct aksys_qrd_ff_device *ff = data;
	struct aksys_qrd_data *qrd;
	unsigned long flags;

	if (hid == NULL) {
		pr_err("aksys_qrd: Can not get hid device ......\n");
		return -ENODEV;
	}

	if (ff == NULL || ff->report == NULL) {
		hid_err(hid, "Can not get hid ff data ......\n");
		return -EINVAL;
	}

	qrd = hid_get_drvdata(hid);
	if (!qrd)
		return -ENODEV;

	left = effect->u.rumble.strong_magnitude / 256;
	right = effect->u.rumble.weak_magnitude / 256;
	if (hid->product == AKSYS_QRD_USB) {
		struct hid_field *field = ff->report->field[0];

		spin_lock_irqsave(&qrd->lock, flags);
		field->value[0] = 0x64;
		field->value[1] = left;
		field->value[2] = 0x64;
		if (field->report_count > 3)
			field->value[3] = right;
		spin_unlock_irqrestore(&qrd->lock, flags);

		hid_hw_request(hid, ff->report, HID_REQ_SET_REPORT);
	} else if (hid->product == AKSYS_ANDROID_BT) {
		spin_lock_irqsave(&qrd->lock, flags);
		qrd->left = (u8)left;
		qrd->right = (u8)right;
		if (!qrd->removing)
			schedule_work(&qrd->bt_work);
		spin_unlock_irqrestore(&qrd->lock, flags);
	}
	return 0;
}

static int aksys_qrd_ff_init(struct hid_device *hid)
{
	struct aksys_qrd_ff_device *ff;
	struct hid_report *report;
	struct hid_input *hidinput;
	struct list_head *report_list =
			&hid->report_enum[HID_OUTPUT_REPORT].report_list;
	struct list_head *report_ptr = report_list;
	struct input_dev *dev;
	int error;

	if (list_empty(report_list)) {
		hid_err(hid, "no output reports found\n");
		return -ENODEV;
	}

	list_for_each_entry(hidinput, &hid->inputs, list) {
		report_ptr = report_ptr->next;

		if (report_ptr == report_list) {
			hid_err(hid, "required output report is missing\n");
			return -ENODEV;
		}

		report = list_entry(report_ptr, struct hid_report, list);

		if (report->maxfield < 1) {
			hid_err(hid, "no fields in the report\n");
			return -ENODEV;
		}

		if (report->field[0]->report_count < 3) {
			hid_err(hid, "not enough values in the field\n");
			return -ENODEV;
		}

		dev = hidinput->input;

		if (dev->ff)
			continue;

		ff = kzalloc(sizeof(struct aksys_qrd_ff_device), GFP_KERNEL);
		if (!ff)
			return -ENOMEM;

		input_set_capability(dev, EV_FF, FF_RUMBLE);

		if (!test_bit(FF_RUMBLE, dev->ffbit))
			hid_err(hid, "aksys qrd vibrator FF_RUMBLE not set!\n");

		ff->report = report;
		error = input_ff_create_memless(dev, ff, aksys_qrd_play);
		if (error) {
			kfree(ff);
			return error;
		}
	}
	hid_info(hid, "Setup force feedback for aksys qrd USB gamepad\n");
	return 0;
}

static void aksys_qrd_ff_setup(struct aksys_qrd_data *data)
{
	INIT_WORK(&data->bt_work, aksys_qrd_bt_work);
	spin_lock_init(&data->lock);
}

static void aksys_qrd_ff_stop(struct aksys_qrd_data *data)
{
	unsigned long flags;

	spin_lock_irqsave(&data->lock, flags);
	data->removing = true;
	spin_unlock_irqrestore(&data->lock, flags);
	cancel_work_sync(&data->bt_work);
}
#else
static inline int aksys_qrd_ff_init(struct hid_device *hid)
{
	hid_info(hid, "aksys_qrd_ff_init nothing\n");
	return 0;
}

static inline void aksys_qrd_ff_setup(struct aksys_qrd_data *data)
{
}

static inline void aksys_qrd_ff_stop(struct aksys_qrd_data *data)
{
}
#endif

static int aksys_qrd_input_configured(struct hid_device *hdev,
					struct hid_input *hidinput)
{
	struct aksys_qrd_data *data = hid_get_drvdata(hdev);
	int ret;

	ret = hid_hw_open(hdev);
	if (ret < 0) {
		hid_err(hdev, "hw open failed\n");
		return ret;
	}
	if (data)
		data->opened++;

	/* Non-fatal if the controller exposes no FF output reports */
	aksys_qrd_ff_init(hdev);

	hid_info(hdev, "aksys qrd hid vibrator configured");
	return 0;
}

static int aksys_qrd_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct aksys_qrd_data *data;
	int ret;

	if (!hdev->dev_rdesc || !hdev->dev_rsize ||
	    hdev->dev_rdesc[0] != GAMEPAD) {
		/* the 5.4 driver claims these and leaves them stopped */
		hid_info(hdev, "ignore non-gamepad devices");
		return 0;
	}
	hid_info(hdev, "aksys qrd vibrator probing");

	data = devm_kzalloc(&hdev->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;
	data->hdev = hdev;
	aksys_qrd_ff_setup(data);
	hid_set_drvdata(hdev, data);

	hdev->quirks |= id->driver_data;

	ret = hid_parse(hdev);
	if (ret) {
		hid_err(hdev, "aksys qrd parse failed\n");
		goto err;
	}

	ret = hid_hw_start(hdev, HID_CONNECT_DEFAULT & ~HID_CONNECT_FF);
	if (ret) {
		hid_err(hdev, "hw start failed");
		goto err;
	}

	hid_info(hdev, "aksys qrd vibrator probing end.");
	return 0;
err:
	aksys_qrd_ff_stop(data);
	/* undo the hid_hw_open() of input_configured() if hw_start failed late */
	while (data->opened) {
		hid_hw_close(hdev);
		data->opened--;
	}
	hid_set_drvdata(hdev, NULL);
	hid_err(hdev, "aksys_qrd_probe failed!\n");
	return ret;
}

static void aksys_qrd_remove(struct hid_device *hdev)
{
	struct aksys_qrd_data *data = hid_get_drvdata(hdev);

	if (!data)
		return;		/* never started: nothing to stop */

	aksys_qrd_ff_stop(data);
	while (data->opened) {
		hid_hw_close(hdev);
		data->opened--;
	}
	hid_hw_stop(hdev);
}

static const struct hid_device_id aksys_qrd_devices[] = {
	{ HID_USB_DEVICE(USB_VENDER_ID_QUALCOMM, USB_PRODUCT_ID_AKSYS_HHG)},
	{ HID_USB_DEVICE(USB_VENDER_ID_TEMP_HHG_AKSY, USB_PRODUCT_ID_AKSYS_HHG)},
	{ HID_BLUETOOTH_DEVICE(0x0A12, 0x0016)},
	{ }
};
MODULE_DEVICE_TABLE(hid, aksys_qrd_devices);

static struct hid_driver aksys_qrd_driver = {
	.name = "aksys_qrd_gamepad",
	.id_table = aksys_qrd_devices,
	.input_configured = aksys_qrd_input_configured,
	.probe = aksys_qrd_probe,
	.remove = aksys_qrd_remove,
};

module_hid_driver(aksys_qrd_driver);

MODULE_DESCRIPTION("AKSys QRD gamepad USB/Bluetooth adapter rumble support");
MODULE_LICENSE("GPL");
MODULE_AUTHOR("Daniel G");
