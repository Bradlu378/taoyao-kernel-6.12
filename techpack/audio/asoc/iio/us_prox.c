// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2018 XiaoMi, Inc.
 *
 * Ultrasound proximity IIO device driver (us_prox_iio).
 */

#include <linux/device.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/err.h>
#include <linux/types.h>
#include <linux/mutex.h>
#include <linux/interrupt.h>
#include <linux/timekeeping.h>
#include <linux/iio/iio.h>
#include <linux/iio/sysfs.h>
#include <linux/iio/trigger.h>
#include <linux/iio/buffer.h>
#include <linux/iio/trigger_consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include "us_prox_iio.h"

#define US_PROX_IIO_NAME		"distance"

struct us_prox_data {
	struct platform_device	*pdev;
	/* common state */
	struct mutex		mutex;
	/* for proximity sensor */
	struct iio_dev		*prox_idev;
	bool			prox_enabled;
	int				raw_data;
};

static struct us_prox_data *g_us_prox;

struct us_prox_el_data {
	uint16_t data1;
	uint16_t data2;
	int64_t timestamp;
};

#define US_SENSORS_CHANNELS(device_type, mask, index, mod, \
					ch2, s, endian, rbits, sbits, addr) \
{ \
	.type = device_type, \
	.modified = mod, \
	.info_mask_separate = mask, \
	.scan_index = index, \
	.channel2 = ch2, \
	.address = addr, \
	.scan_type = { \
		.sign = s, \
		.realbits = rbits, \
		.shift = sbits - rbits, \
		.storagebits = sbits, \
		.endianness = endian, \
	}, \
}

static const struct iio_chan_spec us_proximity_channels[] = {
	US_SENSORS_CHANNELS(IIO_PROXIMITY,
		BIT(IIO_CHAN_INFO_RAW) | BIT(IIO_CHAN_INFO_SAMP_FREQ),
		0, 0, IIO_NO_MOD, 'u', IIO_LE, 16, 16, 0),
	IIO_CHAN_SOFT_TIMESTAMP(2)
};

static int us_buffer_postenable(struct iio_dev *indio_dev)
{
	int ret = 0;
	return ret;
}

static int us_buffer_predisable(struct iio_dev *indio_dev)
{
	int ret = 0;
	return ret;
}

static const struct iio_buffer_setup_ops us_buffer_setup_ops = {
	.postenable = us_buffer_postenable,
	.predisable = us_buffer_predisable,
};

static const struct iio_trigger_ops us_sensor_trigger_ops = {
};

/*
 * Bottom half of the (software only, never fired) trigger: data reaches the
 * buffer through us_afe_callback().
 */
static irqreturn_t us_prox_trigger_handler(int irq, void *p)
{
	struct iio_poll_func *pf = p;

	iio_trigger_notify_done(pf->indio_dev->trig);
	return IRQ_HANDLED;
}

static int us_setup_trigger_sensor(struct iio_dev *indio_dev)
{
	struct iio_trigger *trigger;
	int ret;

	trigger = iio_trigger_alloc(indio_dev->dev.parent, "%s-dev%d",
				    indio_dev->name, iio_device_id(indio_dev));
	if (!trigger)
		return -ENOMEM;

	trigger->ops = &us_sensor_trigger_ops;
	ret = iio_trigger_register(trigger);
	if (ret < 0)
		goto exit_free_trigger;

	indio_dev->trig = iio_trigger_get(trigger);

	return 0;

exit_free_trigger:
	iio_trigger_free(trigger);
	return ret;
}

int us_afe_callback(int data)
{
	int ret;
	struct us_prox_el_data el_data;

	memset(&el_data, 0, sizeof(el_data));
	el_data.timestamp = ktime_get_real_ns();
	pr_info("%s: data = %d\n", __func__, data);

	if (!data)
		el_data.data1 = 0;
	else
		el_data.data1 = 5;

	if (g_us_prox && g_us_prox->prox_idev) {
		ret = iio_push_to_buffers(g_us_prox->prox_idev, (unsigned char *)&el_data);
		if (ret < 0)
			pr_err("%s: failed to push us prox data to buffer, err=%d\n", __func__, ret);
	}

	return 0;
}
EXPORT_SYMBOL(us_afe_callback);

static ssize_t us_show_dump_output(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct us_prox_data *data;
	unsigned long value;

	data = *((struct us_prox_data **)iio_priv(dev_to_iio_dev(dev)));

	mutex_lock(&data->mutex);
	value = data->raw_data;
	mutex_unlock(&data->mutex);

	return scnprintf(buf, PAGE_SIZE, "%lu\n", value);
}

static ssize_t us_store_dump_output(struct device *dev,
		struct device_attribute *attr, const char *buf, size_t size)
{
	return size;
}

static DEVICE_ATTR(dump_output, 0644,
		us_show_dump_output, us_store_dump_output);


static struct attribute *us_prox_attributes[] = {
	&dev_attr_dump_output.attr,
	NULL,
};

static const struct attribute_group us_prox_attribute_group = {
	.attrs = us_prox_attributes,
};

static const struct iio_info us_proximity_info = {
	.attrs = &us_prox_attribute_group,
};

/* triggered kfifo buffer, with the module's own kfifo (kefifo_buf.c) */
static int iio_trigger_buffer_setup(struct iio_dev *indio_dev,
        irqreturn_t (*h)(int irq, void *p),
        irqreturn_t (*thread)(int irq, void *p),
        const struct iio_buffer_setup_ops *setup_ops)
{
	struct iio_buffer *buffer;
	int ret;

	buffer = iio_kefifo_allocate();
	if (!buffer) {
		ret = -ENOMEM;
		goto error_ret;
	}

	ret = iio_device_attach_buffer(indio_dev, buffer);
	if (ret < 0)
		goto error_kfifo_free;

	indio_dev->pollfunc = iio_alloc_pollfunc(h,
			thread,
			IRQF_ONESHOT,
			indio_dev,
			"%s_consumer%d",
			indio_dev->name,
			iio_device_id(indio_dev));
	if (indio_dev->pollfunc == NULL) {
		ret = -ENOMEM;
		goto error_kfifo_free;
	}

	/* Ring buffer functions - here trigger setup related */
	indio_dev->setup_ops = setup_ops;

	/* Flag that polled ring buffering is possible */
	indio_dev->modes |= INDIO_BUFFER_TRIGGERED;

	return 0;

error_kfifo_free:
	/* the reference iio_device_attach_buffer() took goes with the device */
	iio_kefifo_free(buffer);
error_ret:
	return ret;
}

static void iio_trigger_buffer_cleanup(struct iio_dev *indio_dev)
{
	iio_dealloc_pollfunc(indio_dev->pollfunc);
	indio_dev->pollfunc = NULL;
	/* drops the allocation reference; the device drops its own */
	iio_kefifo_free(indio_dev->buffer);
}

static void us_trigger_cleanup(struct iio_dev *indio_dev)
{
	struct iio_trigger *trig = indio_dev->trig;

	iio_trigger_unregister(trig);
	/*
	 * The device reference (iio_trigger_get()) is dropped when the device
	 * is freed; this drops the one from iio_trigger_alloc().
	 */
	iio_trigger_free(trig);
}

static int us_proximity_iio_setup(struct us_prox_data *data)
{
	struct iio_dev *idev;
	struct us_prox_data **priv_data;
	int ret = 0;

	idev = iio_device_alloc(&data->pdev->dev, sizeof(*priv_data));
	if (!idev) {
		pr_err("us prox IIO memory alloc fail\n");
		return -ENOMEM;
	}

	data->prox_idev = idev;

	idev->channels = us_proximity_channels;
	idev->num_channels = ARRAY_SIZE(us_proximity_channels);
	idev->info = &us_proximity_info;
	idev->name = US_PROX_IIO_NAME;
	idev->modes = INDIO_DIRECT_MODE;

	priv_data = iio_priv(idev);
	*priv_data = data;
	ret = iio_trigger_buffer_setup(idev, iio_pollfunc_store_time,
					us_prox_trigger_handler,
					&us_buffer_setup_ops);
	if (ret < 0)
		goto free_iio_p;

	ret = us_setup_trigger_sensor(idev);
	if (ret < 0)
		goto free_buffer_p;

	ret = iio_device_register(idev);
	if (ret) {
		pr_err("Proximity IIO register fail\n");
		goto free_trigger_p;
	}
	return ret;

free_trigger_p:
	us_trigger_cleanup(idev);
free_buffer_p:
	iio_trigger_buffer_cleanup(idev);
free_iio_p:
	data->prox_idev = NULL;
	iio_device_free(idev);
	return ret;
}

static int us_proximity_teardown(struct us_prox_data *data)
{
	struct iio_dev *idev = data->prox_idev;

	iio_device_unregister(idev);
	data->prox_idev = NULL;
	us_trigger_cleanup(idev);
	iio_trigger_buffer_cleanup(idev);
	iio_device_free(idev);

	return 0;
}

static int us_prox_probe(struct platform_device *pdev)
{
	int ret = 0;
	struct us_prox_data *us_prox;

	pr_info("%s: start\n", __func__);

	us_prox = kzalloc(sizeof(*us_prox), GFP_KERNEL);
	if (!us_prox)
		return -ENOMEM;

	us_prox->pdev = pdev;
	dev_set_drvdata(&pdev->dev, us_prox);

	mutex_init(&us_prox->mutex);
	ret = us_proximity_iio_setup(us_prox);
	if (ret < 0) {
		pr_err("%s: iio setup failed ret = %d\n", __func__, ret);
		dev_set_drvdata(&pdev->dev, NULL);
		mutex_destroy(&us_prox->mutex);
		kfree(us_prox);
		return ret;
	}

	g_us_prox = us_prox;

	pr_info("%s: end\n", __func__);
	return ret;
}

static void us_prox_remove(struct platform_device *pdev)
{
	struct us_prox_data *us_prox;

	us_prox = dev_get_drvdata(&pdev->dev);

	dev_set_drvdata(&pdev->dev, NULL);

	if (us_prox) {
		if (g_us_prox == us_prox)
			g_us_prox = NULL;
		us_proximity_teardown(us_prox);
		mutex_destroy(&us_prox->mutex);
		kfree(us_prox);
	}
}

static const struct of_device_id dt_match[] = {
	{ .compatible = "us_prox" },
	{}
};

static struct platform_driver us_prox_driver = {
	.probe		= us_prox_probe,
	.remove		= us_prox_remove,
	.driver		= {
		.name		= "us_prox",
		.of_match_table	= dt_match,
	},
};

/* "us_prox.0", the device the vendor sepolicy labels */
static struct platform_device *us_prox_dev;

static int __init us_prox_init(void)
{
	int ret;

	us_prox_dev = platform_device_alloc("us_prox", 0);
	if (!us_prox_dev)
		return -ENOMEM;

	/*
	 * The node only carries the "iio1" alias (it has no compatible, so
	 * nothing else creates a device for it); the platform device release
	 * drops the reference of_find_node_by_path() took.
	 */
	device_set_node(&us_prox_dev->dev,
			of_fwnode_handle(of_find_node_by_path("/us-prox-iio")));

	ret = platform_device_add(us_prox_dev);
	if (ret) {
		platform_device_put(us_prox_dev);
		us_prox_dev = NULL;
		return ret;
	}

	ret = platform_driver_register(&us_prox_driver);
	if (ret) {
		platform_device_unregister(us_prox_dev);
		us_prox_dev = NULL;
	}

	return ret;
}
module_init(us_prox_init);

static void __exit us_prox_exit(void)
{
	platform_driver_unregister(&us_prox_driver);
	platform_device_unregister(us_prox_dev);
}
module_exit(us_prox_exit);

MODULE_AUTHOR("xiaomi");
MODULE_DESCRIPTION("Ultrasound IIO driver");
MODULE_LICENSE("GPL");
