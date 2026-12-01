// SPDX-License-Identifier: GPL-2.0
/*
 * Lattice Semiconductor USB I/O bridge — I2C adapter driver
 *
 * Copyright (C) 2026 Lattice Semiconductor Corporation
 */
#include <linux/i2c.h>
#include <linux/kernel.h>
#include <linux/mfd/lscc-mfd.h>
#include <linux/module.h>
#include <linux/platform_device.h>

/* USB High-speed max packet size = 512 bytes.
 * Overhead: Header(12) + CRC(2) = 14 bytes.
 * Max I2C data (msg->len) = 512 - 14 = 498 bytes
 */
#define LSCC_MAX_I2C_DATA_SIZE		498

#define LSCC_I2C_SPEED_100K		0x01
#define LSCC_I2C_SPEED_400K		0x04

static int lscc_i2c_set_speed(struct lscc_mfd_data *lscc, u8 speed)
{
	const u16 target_id = (LSCC_DEV_I2C << 8) | LSCC_DEV_NUM;
	/*
	 * aux_info = 0: I2C CONFIG carries no register address.
	 * Speed is encoded in cmd_param.
	 */
	int ret = lscc_mfd_transfer(lscc, target_id, LSCC_CMD_I2C_CONFIG, 0, 0, NULL, speed);
	if (ret == 0)
		lscc->i2c_speed = speed;
	return ret;
}

/**
 * i2c_speed_show - Read current speed from /sys
 */
static ssize_t i2c_speed_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct lscc_mfd_data *lscc = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%d\n", (lscc->i2c_speed == LSCC_I2C_SPEED_400K) ? 400000 : 100000);
}

/**
 * i2c_speed_store - Write new speed to /sys
 * Usage: echo 400000 > /sys/bus/usb/devices/.../i2c_speed
 */
static ssize_t i2c_speed_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct lscc_mfd_data *lscc = dev_get_drvdata(dev);
	u32 val;
	u8 speed;
	int ret;

	if (kstrtou32(buf, 10, &val))
		return -EINVAL;

	if (val == 400000)
		speed = LSCC_I2C_SPEED_400K;
	else if (val == 100000)
		speed = LSCC_I2C_SPEED_100K;
	else
		return -EINVAL;

	ret = lscc_i2c_set_speed(lscc, speed);
	if (ret < 0)
		return ret;

	return count;
}
static DEVICE_ATTR_RW(i2c_speed);

static struct attribute *lscc_i2c_attrs[] = {
	&dev_attr_i2c_speed.attr,
	NULL,
};

static const struct attribute_group lscc_i2c_group = {
	.attrs = lscc_i2c_attrs,
};

static int lscc_i2c_xfer(struct i2c_adapter *adap, struct i2c_msg *msgs, int num)
{
	struct lscc_mfd_data *lscc = i2c_get_adapdata(adap);
	int ret, i;
	const u16 target_id = (LSCC_DEV_I2C << 8) | LSCC_DEV_NUM;

	dev_dbg(&adap->dev, "Starting I2C transfer with %d messages\n", num);

	for (i = 0; i < num; i++) {
		struct i2c_msg *msg = &msgs[i];
		u8 cmd = (msg->flags & I2C_M_RD) ? LSCC_CMD_I2C_READ : LSCC_CMD_I2C_WRITE;
		/*
		 * io_info carries the slave address (msg->addr) positionally.
		 * aux_info = 0: raw mode, no sub-register address.
		 * TODO: when register-addressed mode is needed, set
		 * LSCC_I2C_TYPE_REG_EN in io_info and pass the register
		 * address in aux_info.
		 */
		u16 aux_info = 0;

		if (msg->len > LSCC_MAX_I2C_DATA_SIZE)
			return -EINVAL; /* Too big for USB 64-byte limit */

		ret = lscc_mfd_transfer(lscc, target_id, cmd, msg->addr,
					aux_info, msg->buf, msg->len);
		if (ret < 0) {
			dev_err(&adap->dev, "Transfer %d failed: %d\n", i, ret);
			return ret;
		}
	}

	return num;
}

static u32 lscc_i2c_func(struct i2c_adapter *adap)
{
	dev_dbg(&adap->dev, "lscc_i2c_func called\n");
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL | I2C_FUNC_10BIT_ADDR;
}

static const struct i2c_adapter_quirks lscc_i2c_quirks = {
	.flags = 0,
	.max_read_len = LSCC_MAX_I2C_DATA_SIZE,
	.max_write_len = LSCC_MAX_I2C_DATA_SIZE,
};

static const struct i2c_algorithm lscc_i2c_algo = {
	.xfer = lscc_i2c_xfer,
	.functionality = lscc_i2c_func,
};

static int lscc_i2c_probe(struct platform_device *pdev)
{
	struct lscc_mfd_data *lscc = dev_get_drvdata(pdev->dev.parent);
	struct i2c_adapter *adap;
	int ret;

	if (!lscc) {
		dev_err(&pdev->dev, "Failed to get parent MFD data\n");
		return -EINVAL;
	}

	adap = devm_kzalloc(&pdev->dev, sizeof(*adap), GFP_KERNEL);
	if (!adap)
		return -ENOMEM;

	adap->owner = THIS_MODULE;
	adap->class = I2C_CLASS_HWMON;
	adap->algo = &lscc_i2c_algo;
	adap->quirks = &lscc_i2c_quirks,
	adap->dev.parent = &pdev->dev;
	adap->dev.of_node = pdev->dev.of_node;

	strscpy(adap->name, "lscc_i2c", sizeof(adap->name));

	i2c_set_adapdata(adap, lscc);

	//TODO: need to link adapter back to MFD data? if yes, then enable it
	lscc->adap = adap;

	//TODO: enable after registers are confirmed
	//lscc_i2c_reset(lscc);

	ret = devm_i2c_add_adapter(&pdev->dev, adap);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, adap);

	ret = devm_device_add_group(&pdev->dev, &lscc_i2c_group);
	if (ret) {
		dev_err(&pdev->dev, "Failed to create sysfs I2C group: %d\n", ret);
		return ret;
	}

	dev_info(&pdev->dev, "LSCC I2C adapter registered\n");

	return 0;
}

static void lscc_i2c_remove(struct platform_device *pdev)
{
	struct lscc_mfd_data *lscc = dev_get_drvdata(pdev->dev.parent);

	//TODO: if adapter is linked back to MFD in probe, then need to clear
	//back-reference to prevent dangling pointers in the MFD parent
	if (lscc)
		lscc->adap = NULL;
}

static struct platform_driver lscc_i2c_driver = {
	.driver = {
		.name = "lscc-i2c",
	},
	.probe = lscc_i2c_probe,
	.remove = lscc_i2c_remove,
};

module_platform_driver(lscc_i2c_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Joyce Ooi <joyce.ooi@latticesemi.com>");
MODULE_DESCRIPTION("Lattice Semiconductor USB-I2C Adapter Driver");
MODULE_ALIAS("platform:lscc-i2c");
