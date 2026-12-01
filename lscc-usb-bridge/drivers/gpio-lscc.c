// SPDX-License-Identifier: GPL-2.0
/*
 * Lattice Semiconductor USB I/O bridge — GPIO driver
 *
 * Copyright (C) 2026 Lattice Semiconductor Corporation
 */
#include <linux/gpio/driver.h>
#include <linux/kernel.h>
#include <linux/mfd/lscc-mfd.h>
#include <linux/module.h>
#include <linux/platform_device.h>

struct lscc_gpio_data {
	struct gpio_chip gc;
	struct lscc_mfd_data *lscc;
	u8 bank;	/* GPIO bank/port number encoded in aux_info bits [7:0] */
};

static int lscc_gpio_get_direction(struct gpio_chip *gc, unsigned int offset)
{
	struct lscc_gpio_data *gdata = gpiochip_get_data(gc);
	const u16 target_id = (LSCC_DEV_GPIO << 8) | LSCC_DEV_NUM;
	u8 dir = 0;
	int ret;

	/*
	 * Ask firmware for the current direction of this pin.
	 * Firmware responds with LSCC_CMD_GPIO_GET_DIR_RESP (0x25), payload[0] = LSCC_GPIO_DIR_*.
	 * cmd_param = 1: expect 1 byte of direction data in the response.
	 */
	ret = lscc_mfd_transfer(gdata->lscc, target_id, LSCC_CMD_GPIO_GET_DIR,
				offset, LSCC_GPIO_AUX(gdata->bank), &dir, 1);
	if (ret < 0)
		return ret;

	return (dir == LSCC_GPIO_DIR_INPUT) ? GPIO_LINE_DIRECTION_IN
					    : GPIO_LINE_DIRECTION_OUT;
}

static int lscc_gpio_direction_input(struct gpio_chip *gc, unsigned int offset)
{
	struct lscc_gpio_data *gdata = gpiochip_get_data(gc);
	const u16 target_id = (LSCC_DEV_GPIO << 8) | LSCC_DEV_NUM;

	return lscc_mfd_transfer(gdata->lscc, target_id, LSCC_CMD_GPIO_SET_DIR,
				 offset, LSCC_GPIO_AUX(gdata->bank), NULL, LSCC_GPIO_DIR_INPUT);
}

static int lscc_gpio_direction_output(struct gpio_chip *gc, unsigned int offset, int value)
{
	struct lscc_gpio_data *gdata = gpiochip_get_data(gc);
	const u16 target_id = (LSCC_DEV_GPIO << 8) | LSCC_DEV_NUM;
	u8 val = value ? 1 : 0;
	int ret;

	ret = lscc_mfd_transfer(gdata->lscc, target_id, LSCC_CMD_GPIO_SET_DIR,
				offset, LSCC_GPIO_AUX(gdata->bank), NULL, LSCC_GPIO_DIR_OUTPUT);
	if (ret < 0)
		return ret;

	/* Drive initial output value immediately after configuring direction */
	return lscc_mfd_transfer(gdata->lscc, target_id, LSCC_CMD_GPIO_SET_PIN,
				 offset, LSCC_GPIO_AUX(gdata->bank), &val, 1);
}

static int lscc_gpio_get(struct gpio_chip *gc, unsigned int offset)
{
	struct lscc_gpio_data *gdata = gpiochip_get_data(gc);
	const u16 target_id = (LSCC_DEV_GPIO << 8) | LSCC_DEV_NUM;
	u8 val = 0;
	int ret;

	/*
	 * cmd_param = 1 requests 1 byte of data. lscc_mfd_transfer returns the
	 * number of bytes received (>= 0) on success for READ commands.
	 */
	ret = lscc_mfd_transfer(gdata->lscc, target_id, LSCC_CMD_GPIO_GET_PIN,
				offset, LSCC_GPIO_AUX(gdata->bank), &val, 1);
	if (ret < 0)
		return ret;

	return val & 0x01;
}

static void lscc_gpio_set(struct gpio_chip *gc, unsigned int offset, int value)
{
	struct lscc_gpio_data *gdata = gpiochip_get_data(gc);
	const u16 target_id = (LSCC_DEV_GPIO << 8) | LSCC_DEV_NUM;
	u8 val = value ? 1 : 0;

	lscc_mfd_transfer(gdata->lscc, target_id, LSCC_CMD_GPIO_SET_PIN,
			  offset, LSCC_GPIO_AUX(gdata->bank), &val, 1);
}

static int lscc_gpio_set_config(struct gpio_chip *gc, unsigned int offset,
				unsigned long config)
{
	/* No pull-up/pull-down or drive-strength config supported yet */
	return -ENOTSUPP;
}

/* sysfs: expose pin count */
static ssize_t gpio_count_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct lscc_gpio_data *gdata = dev_get_drvdata(dev);
	return sysfs_emit(buf, "%d\n", gdata->gc.ngpio);
}
static DEVICE_ATTR_RO(gpio_count);

static struct attribute *lscc_gpio_attrs[] = {
	&dev_attr_gpio_count.attr,
	NULL,
};

static const struct attribute_group lscc_gpio_group = {
	.attrs = lscc_gpio_attrs,
};

/*
 * Line names exposed via gpioinfo / GPIO character-device interface.
 * "All input" on first boot is correct — firmware initialises all pins as
 * inputs (gpio_init mask = 0x0).  gpioget reads the live pin level.
 * gpioset internally calls direction_output, which sends SET_DIR then
 * SET_PIN over USB; the line transitions to "output" after the first set.
 */
static const char * const lscc_gpio_line_names[LSCC_GPIO_NUM_PINS] = {
	"gpio0",  "gpio1",  "gpio2",  "gpio3",
	"gpio4",  "gpio5",  "gpio6",  "gpio7",
	"gpio8",  "gpio9",  "gpio10", "gpio11",
	"gpio12", "gpio13", "gpio14", "gpio15",
};

static int lscc_gpio_probe(struct platform_device *pdev)
{
	struct lscc_mfd_data *lscc = dev_get_drvdata(pdev->dev.parent);
	struct lscc_gpio_data *gdata;
	int ret;

	if (!lscc) {
		dev_err(&pdev->dev, "Failed to get parent MFD data\n");
		return -EINVAL;
	}

	gdata = devm_kzalloc(&pdev->dev, sizeof(*gdata), GFP_KERNEL);
	if (!gdata)
		return -ENOMEM;

	gdata->lscc = lscc;
	gdata->bank = 0;	/* TODO: read from platform data if multi-bank */

	gdata->gc.label		= "lscc-gpio";
	gdata->gc.owner		= THIS_MODULE;
	gdata->gc.parent	= &pdev->dev;
	gdata->gc.base		= -1; /* dynamic assignment */
	gdata->gc.ngpio		= LSCC_GPIO_NUM_PINS;
	gdata->gc.names		= lscc_gpio_line_names;
	gdata->gc.can_sleep	= true; /* USB transfers may sleep */
	gdata->gc.get_direction	= lscc_gpio_get_direction;
	gdata->gc.direction_input	= lscc_gpio_direction_input;
	gdata->gc.direction_output	= lscc_gpio_direction_output;
	gdata->gc.get		= lscc_gpio_get;
	gdata->gc.set		= lscc_gpio_set;
	gdata->gc.set_config	= lscc_gpio_set_config;

	ret = devm_gpiochip_add_data(&pdev->dev, &gdata->gc, gdata);
	if (ret) {
		dev_err(&pdev->dev, "Failed to register GPIO chip: %d\n", ret);
		return ret;
	}

	platform_set_drvdata(pdev, gdata);

	ret = devm_device_add_group(&pdev->dev, &lscc_gpio_group);
	if (ret) {
		dev_err(&pdev->dev, "Failed to create sysfs GPIO group: %d\n", ret);
		return ret;
	}

	dev_info(&pdev->dev, "LSCC GPIO chip registered with %d pins\n",
		 LSCC_GPIO_NUM_PINS);
	return 0;
}

static struct platform_driver lscc_gpio_driver = {
	.driver = {
		.name = "lscc-gpio",
	},
	.probe = lscc_gpio_probe,
};

module_platform_driver(lscc_gpio_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Joyce Ooi <joyce.ooi@latticesemi.com>");
MODULE_DESCRIPTION("Lattice Semiconductor USB-GPIO Driver");
MODULE_ALIAS("platform:lscc-gpio");
