// SPDX-License-Identifier: GPL-2.0
// SPI driven IR LED device driver
//
// Copyright (c) 2016 Samsung Electronics Co., Ltd.
// Copyright (c) Andi Shyti <andi@etezian.org>
//
// Besides the rc-core LIRC device, the driver offers the raw /dev/ir_spi
// character device of the Xiaomi msm-5.4 kernel, used by the MIUI/HyperOS
// ConsumerIr HAL: LIRC_SET_SEND_MODE sets the length of the following
// writes, and each write() is sent as is in one SPI transfer of 32-bit words
// at 1.92 MHz.

#include <linux/bits.h>
#include <linux/compat.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/math.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/uaccess.h>

#include <media/rc-core.h>
#include <uapi/linux/lirc.h>

#define IR_SPI_DRIVER_NAME		"ir-spi"

#define IR_SPI_DEFAULT_FREQUENCY	38000
#define IR_SPI_BITS_PER_PULSE		16
#ifndef CONFIG_MACH_XIAOMI
#define IR_SPI_MAX_BUFSIZE		4096
#else
#define IR_SPI_MAX_BUFSIZE		32768
#endif

/* /dev/ir_spi raw interface, as in the Xiaomi msm-5.4 ir-spi driver */
#define IR_SPI_RAW_DEV_NAME		"ir_spi"
#define IR_SPI_RAW_FREQUENCY		1920000
#define IR_SPI_RAW_BITS_PER_WORD	32
#define IR_SPI_RAW_BUFSIZE		150000

struct ir_spi_data {
	u32 freq;
	bool negated;

	u16 tx_buf[IR_SPI_MAX_BUFSIZE];
	u16 pulse;
	u16 space;

	struct rc_dev *rc;
	struct spi_device *spi;
	struct regulator *regulator;

	struct miscdevice raw_dev;
	struct mutex raw_lock;		/* raw_* fields below */
	u8 *raw_buf;
	size_t raw_buf_size;
	size_t raw_len;			/* set by LIRC_SET_SEND_MODE, 0: any */
	unsigned int raw_users;
};

static int ir_spi_tx(struct rc_dev *dev, unsigned int *buffer, unsigned int count)
{
	int i;
	int ret;
	unsigned int len = 0;
	struct ir_spi_data *idata = dev->priv;
	struct spi_transfer xfer;

	/* convert the pulse/space signal to raw binary signal */
	for (i = 0; i < count; i++) {
		unsigned int periods;
		int j;
		u16 val;

		periods = DIV_ROUND_CLOSEST_ULL((u64)buffer[i] * idata->freq,
						1000000);

		if (len + periods >= IR_SPI_MAX_BUFSIZE)
			return -EINVAL;

		/*
		 * The first value in buffer is a pulse, so that 0, 2, 4, ...
		 * contain a pulse duration. On the contrary, 1, 3, 5, ...
		 * contain a space duration.
		 */
		val = (i % 2) ? idata->space : idata->pulse;
		for (j = 0; j < periods; j++)
			idata->tx_buf[len++] = val;
	}

	memset(&xfer, 0, sizeof(xfer));

	xfer.speed_hz = idata->freq * IR_SPI_BITS_PER_PULSE;
	xfer.len = len * sizeof(*idata->tx_buf);
	xfer.tx_buf = idata->tx_buf;

	if (idata->regulator) {
		ret = regulator_enable(idata->regulator);
		if (ret)
			return ret;
	}

	ret = spi_sync_transfer(idata->spi, &xfer, 1);
	if (ret)
		dev_err(&idata->spi->dev, "unable to deliver the signal\n");

	if (idata->regulator)
		regulator_disable(idata->regulator);

	return ret ? ret : count;
}

static int ir_spi_set_tx_carrier(struct rc_dev *dev, u32 carrier)
{
	struct ir_spi_data *idata = dev->priv;

	if (!carrier)
		return -EINVAL;

	if (carrier > idata->spi->max_speed_hz / IR_SPI_BITS_PER_PULSE)
		return -EINVAL;

	idata->freq = carrier;

	return 0;
}

static int ir_spi_set_duty_cycle(struct rc_dev *dev, u32 duty_cycle)
{
	struct ir_spi_data *idata = dev->priv;
	int bits = (duty_cycle * 15) / 100;

	idata->pulse = GENMASK(bits, 0);

	if (idata->negated) {
		idata->pulse = ~idata->pulse;
		idata->space = 0xffff;
	} else {
		idata->space = 0;
	}

	return 0;
}

static int ir_spi_raw_open(struct inode *inode, struct file *file)
{
	struct ir_spi_data *idata = container_of(file->private_data,
						 struct ir_spi_data, raw_dev);

	mutex_lock(&idata->raw_lock);
	if (idata->raw_users >= (unsigned int)SHRT_MAX) {
		mutex_unlock(&idata->raw_lock);
		dev_err(&idata->spi->dev, "device busy\n");
		return -EBUSY;
	}
	idata->raw_users++;
	mutex_unlock(&idata->raw_lock);

	file->private_data = idata;

	return 0;
}

static int ir_spi_raw_release(struct inode *inode, struct file *file)
{
	struct ir_spi_data *idata = file->private_data;

	mutex_lock(&idata->raw_lock);
	/* The last user gone: writes may have any length again */
	if (!--idata->raw_users)
		idata->raw_len = 0;
	mutex_unlock(&idata->raw_lock);

	return 0;
}

static ssize_t ir_spi_raw_write(struct file *file, const char __user *buffer,
				size_t length, loff_t *offset)
{
	struct ir_spi_data *idata = file->private_data;
	struct spi_transfer xfer = {};
	u8 *buf, *tmp_buf = NULL;
	int ret;

	mutex_lock(&idata->raw_lock);

	if (idata->raw_len && idata->raw_len != length) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if (!length) {
		ret = 0;
		goto out_unlock;
	}

	if (length > SZ_512K) {
		ret = -EINVAL;
		goto out_unlock;
	}

	if (length > idata->raw_buf_size) {
		/* No (or a smaller) length was set: a buffer for this write */
		tmp_buf = kmalloc(length, GFP_KERNEL | __GFP_NOWARN);
		if (!tmp_buf) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		buf = tmp_buf;
	} else {
		buf = idata->raw_buf;
	}

	if (copy_from_user(buf, buffer, length)) {
		ret = -EFAULT;
		goto out_free;
	}

	xfer.tx_buf = buf;
	xfer.len = length;
	xfer.bits_per_word = IR_SPI_RAW_BITS_PER_WORD;
	xfer.speed_hz = IR_SPI_RAW_FREQUENCY;

	if (idata->regulator) {
		ret = regulator_enable(idata->regulator);
		if (ret)
			goto out_free;
	}

	ret = spi_sync_transfer(idata->spi, &xfer, 1);
	if (ret)
		dev_err(&idata->spi->dev, "unable to deliver the signal\n");

	if (idata->regulator)
		regulator_disable(idata->regulator);

out_free:
	kfree(tmp_buf);
out_unlock:
	mutex_unlock(&idata->raw_lock);

	return ret ? (ssize_t)ret : (ssize_t)length;
}

static long ir_spi_raw_ioctl(struct file *file, unsigned int cmd,
			     unsigned long arg)
{
	struct ir_spi_data *idata = file->private_data;
	u32 len;
	u8 *new_buf;
	long ret = 0;

	if (cmd != LIRC_SET_SEND_MODE)
		return -EINVAL;

	if (get_user(len, (u32 __user *)arg))
		return -EFAULT;

	if (len > SZ_512K)
		return -EINVAL;

	mutex_lock(&idata->raw_lock);

	if (idata->raw_len == len)
		goto out_unlock;

	/* Several users must agree on one length */
	if (idata->raw_users > 1) {
		ret = -EPERM;
		goto out_unlock;
	}

	if (len > idata->raw_buf_size) {
		new_buf = kmalloc(len, GFP_KERNEL | __GFP_NOWARN);
		if (!new_buf) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		kfree(idata->raw_buf);
		idata->raw_buf = new_buf;
		idata->raw_buf_size = len;
	}

	idata->raw_len = len;

out_unlock:
	mutex_unlock(&idata->raw_lock);

	return ret;
}

static const struct file_operations ir_spi_raw_fops = {
	.owner		= THIS_MODULE,
	.write		= ir_spi_raw_write,
	.open		= ir_spi_raw_open,
	.release	= ir_spi_raw_release,
	.llseek		= noop_llseek,
	.unlocked_ioctl	= ir_spi_raw_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static void ir_spi_raw_unregister(void *data)
{
	struct ir_spi_data *idata = data;

	misc_deregister(&idata->raw_dev);
}

static void ir_spi_raw_free(void *data)
{
	struct ir_spi_data *idata = data;

	kfree(idata->raw_buf);
	idata->raw_buf = NULL;
	idata->raw_buf_size = 0;
}

static int ir_spi_raw_init(struct ir_spi_data *idata)
{
	struct device *dev = &idata->spi->dev;
	int ret;

	mutex_init(&idata->raw_lock);

	ret = devm_add_action_or_reset(dev, ir_spi_raw_free, idata);
	if (ret)
		return ret;

	/* Allocated while memory is not fragmented yet; grown on demand */
	idata->raw_buf = kmalloc(IR_SPI_RAW_BUFSIZE, GFP_KERNEL | __GFP_NOWARN);
	if (idata->raw_buf)
		idata->raw_buf_size = IR_SPI_RAW_BUFSIZE;

	idata->raw_dev.minor = MISC_DYNAMIC_MINOR;
	idata->raw_dev.name = IR_SPI_RAW_DEV_NAME;
	idata->raw_dev.nodename = IR_SPI_RAW_DEV_NAME;
	idata->raw_dev.mode = 0666;
	idata->raw_dev.fops = &ir_spi_raw_fops;
	idata->raw_dev.parent = dev;

	ret = misc_register(&idata->raw_dev);
	if (ret) {
		/* Only one /dev/ir_spi; LIRC keeps working without it */
		dev_warn(dev, "cannot register /dev/%s: %d\n",
			 IR_SPI_RAW_DEV_NAME, ret);
		return 0;
	}

	return devm_add_action_or_reset(dev, ir_spi_raw_unregister, idata);
}

static int ir_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	int ret;
	u8 dc;
	struct ir_spi_data *idata;

	idata = devm_kzalloc(dev, sizeof(*idata), GFP_KERNEL);
	if (!idata)
		return -ENOMEM;

	idata->regulator = devm_regulator_get_optional(dev, "irda_regulator");
	if (IS_ERR(idata->regulator)) {
		if (PTR_ERR(idata->regulator) != -ENODEV)
			return PTR_ERR(idata->regulator);
		idata->regulator = NULL;
	}

	idata->rc = devm_rc_allocate_device(&spi->dev, RC_DRIVER_IR_RAW_TX);
	if (!idata->rc)
		return -ENOMEM;

	idata->rc->tx_ir           = ir_spi_tx;
	idata->rc->s_tx_carrier    = ir_spi_set_tx_carrier;
	idata->rc->s_tx_duty_cycle = ir_spi_set_duty_cycle;
	idata->rc->device_name	   = "IR SPI";
	idata->rc->driver_name     = IR_SPI_DRIVER_NAME;
	idata->rc->priv            = idata;
	idata->spi                 = spi;

	idata->negated = device_property_read_bool(dev, "led-active-low");
	ret = device_property_read_u8(dev, "duty-cycle", &dc);
	if (ret)
		dc = 50;

	/*
	 * ir_spi_set_duty_cycle() cannot fail, it returns int
	 * to be compatible with the rc->s_tx_duty_cycle function.
	 */
	ir_spi_set_duty_cycle(idata->rc, dc);

	idata->freq = IR_SPI_DEFAULT_FREQUENCY;

	ret = devm_rc_register_device(dev, idata->rc);
	if (ret)
		return ret;

	return ir_spi_raw_init(idata);
}

static const struct of_device_id ir_spi_of_match[] = {
	{ .compatible = "ir-spi-led" },
	/* Xiaomi msm-5.4 binding */
	{ .compatible = "ir-spi" },
	{}
};
MODULE_DEVICE_TABLE(of, ir_spi_of_match);

static const struct spi_device_id ir_spi_ids[] = {
	{ "ir-spi-led" },
	{ "ir-spi" },
	{}
};
MODULE_DEVICE_TABLE(spi, ir_spi_ids);

static struct spi_driver ir_spi_driver = {
	.probe = ir_spi_probe,
	.id_table = ir_spi_ids,
	.driver = {
		.name = IR_SPI_DRIVER_NAME,
		.of_match_table = ir_spi_of_match,
		.suppress_bind_attrs = true,
	},
};
module_spi_driver(ir_spi_driver);

MODULE_AUTHOR("Andi Shyti <andi@etezian.org>");
MODULE_DESCRIPTION("SPI IR LED");
MODULE_LICENSE("GPL v2");
