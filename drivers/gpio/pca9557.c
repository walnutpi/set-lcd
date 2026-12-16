// SPDX-License-Identifier: GPL-2.0
/*
 * PCA9557 8-bit I2C GPIO expander driver
 *
 * Registers:
 *   0x00 Input Port             (R)
 *   0x01 Output Port            (R/W)
 *   0x02 Polarity Inversion     (R/W)
 *   0x03 Configuration          (R/W, 0 = output, 1 = input, default 0xff)
 *
 * Optional board initialization is described by the following device tree
 * properties (all values are raw register values):
 *   wpi,init-pol   - write to Polarity Inversion register first
 *   wpi,init-out   - write to Output Port register (before configuring outputs)
 *   wpi,init-cfg   - write to Configuration register last
 */

#include <linux/gpio/driver.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/version.h>

#define PCA9557_REG_INPUT	0x00
#define PCA9557_REG_OUTPUT	0x01
#define PCA9557_REG_POLARITY	0x02
#define PCA9557_REG_CONFIG	0x03

#define PCA9557_NGPIO		8

#ifndef GPIO_LINE_DIRECTION_IN
#define GPIO_LINE_DIRECTION_IN	1
#define GPIO_LINE_DIRECTION_OUT	0
#endif

struct pca9557 {
	struct i2c_client *client;
	struct gpio_chip gc;
	struct mutex lock;
	u8 out;
	u8 cfg;
};

static int pca9557_write(struct pca9557 *priv, u8 reg, u8 val)
{
	int ret;

	ret = i2c_smbus_write_byte_data(priv->client, reg, val);
	if (ret)
		dev_err(&priv->client->dev,
			"write reg 0x%02x = 0x%02x failed: %d\n",
			reg, val, ret);

	return ret;
}

static int pca9557_get_direction(struct gpio_chip *gc, unsigned int offset)
{
	struct pca9557 *priv = gpiochip_get_data(gc);
	int dir;

	mutex_lock(&priv->lock);
	dir = (priv->cfg & BIT(offset)) ?
		GPIO_LINE_DIRECTION_IN : GPIO_LINE_DIRECTION_OUT;
	mutex_unlock(&priv->lock);

	return dir;
}

static int pca9557_direction_input(struct gpio_chip *gc, unsigned int offset)
{
	struct pca9557 *priv = gpiochip_get_data(gc);
	u8 cfg;
	int ret;

	mutex_lock(&priv->lock);
	cfg = priv->cfg | BIT(offset);
	ret = pca9557_write(priv, PCA9557_REG_CONFIG, cfg);
	if (!ret)
		priv->cfg = cfg;
	mutex_unlock(&priv->lock);

	return ret;
}

static int pca9557_direction_output(struct gpio_chip *gc, unsigned int offset,
				    int value)
{
	struct pca9557 *priv = gpiochip_get_data(gc);
	u8 out, cfg;
	int ret;

	mutex_lock(&priv->lock);

	/* Set the output latch before switching the pin to output direction. */
	if (value)
		out = priv->out | BIT(offset);
	else
		out = priv->out & ~BIT(offset);

	ret = pca9557_write(priv, PCA9557_REG_OUTPUT, out);
	if (ret)
		goto out_unlock;
	priv->out = out;

	cfg = priv->cfg & ~BIT(offset);
	ret = pca9557_write(priv, PCA9557_REG_CONFIG, cfg);
	if (!ret)
		priv->cfg = cfg;

out_unlock:
	mutex_unlock(&priv->lock);

	return ret;
}

static int pca9557_get(struct gpio_chip *gc, unsigned int offset)
{
	struct pca9557 *priv = gpiochip_get_data(gc);
	int val;

	val = i2c_smbus_read_byte_data(priv->client, PCA9557_REG_INPUT);
	if (val < 0) {
		dev_err(&priv->client->dev,
			"read input register failed: %d\n", val);
		return val;
	}

	return !!(val & BIT(offset));
}

static void pca9557_set(struct gpio_chip *gc, unsigned int offset, int value)
{
	struct pca9557 *priv = gpiochip_get_data(gc);
	u8 out;
	int ret;

	mutex_lock(&priv->lock);

	if (value)
		out = priv->out | BIT(offset);
	else
		out = priv->out & ~BIT(offset);

	if (out != priv->out) {
		ret = pca9557_write(priv, PCA9557_REG_OUTPUT, out);
		if (!ret)
			priv->out = out;
	}

	mutex_unlock(&priv->lock);
}

static int pca9557_read_init_prop(struct i2c_client *client, const char *prop,
				  u32 *val, bool *present)
{
	int ret;

	ret = of_property_read_u32(client->dev.of_node, prop, val);
	if (ret == -EINVAL) {
		*present = false;
		return 0;
	}
	if (ret)
		return ret;
	if (*val > 0xff) {
		dev_err(&client->dev, "%s value 0x%x out of range\n",
			prop, *val);
		return -EINVAL;
	}

	*present = true;
	return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
static int pca9557_probe(struct i2c_client *client,
			 const struct i2c_device_id *id)
#else
static int pca9557_probe(struct i2c_client *client)
#endif
{
	struct pca9557 *priv;
	u32 init_pol = 0, init_out = 0, init_cfg = 0;
	bool has_pol = false, has_out = false, has_cfg = false;
	int ret;

	priv = devm_kzalloc(&client->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	mutex_init(&priv->lock);

	ret = i2c_smbus_read_byte_data(client, PCA9557_REG_CONFIG);
	if (ret < 0) {
		dev_err(&client->dev, "failed to read config register: %d\n",
			ret);
		return ret;
	}
	priv->cfg = ret;

	ret = i2c_smbus_read_byte_data(client, PCA9557_REG_OUTPUT);
	if (ret < 0) {
		dev_err(&client->dev, "failed to read output register: %d\n",
			ret);
		return ret;
	}
	priv->out = ret;

	ret = pca9557_read_init_prop(client, "wpi,init-pol", &init_pol,
				     &has_pol);
	if (ret)
		return ret;
	ret = pca9557_read_init_prop(client, "wpi,init-out", &init_out,
				     &has_out);
	if (ret)
		return ret;
	ret = pca9557_read_init_prop(client, "wpi,init-cfg", &init_cfg,
				     &has_cfg);
	if (ret)
		return ret;

	if (has_pol || has_out || has_cfg) {
		mutex_lock(&priv->lock);
		if (has_pol) {
			ret = pca9557_write(priv, PCA9557_REG_POLARITY,
					    init_pol);
			if (ret)
				goto init_unlock;
		}
		if (has_out) {
			ret = pca9557_write(priv, PCA9557_REG_OUTPUT,
					    init_out);
			if (ret)
				goto init_unlock;
			priv->out = init_out;
		}
		if (has_cfg) {
			ret = pca9557_write(priv, PCA9557_REG_CONFIG,
					    init_cfg);
			if (ret)
				goto init_unlock;
			priv->cfg = init_cfg;
		}
init_unlock:
		mutex_unlock(&priv->lock);
		if (ret)
			return ret;
	}

	priv->gc.label = "pca9557";
	priv->gc.parent = &client->dev;
	priv->gc.owner = THIS_MODULE;
	priv->gc.base = -1;
	priv->gc.ngpio = PCA9557_NGPIO;
	priv->gc.can_sleep = true;
#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 2, 0)
	priv->gc.of_node = client->dev.of_node;
	priv->gc.of_gpio_n_cells = 2;
#endif
	priv->gc.direction_input = pca9557_direction_input;
	priv->gc.direction_output = pca9557_direction_output;
	priv->gc.get = pca9557_get;
	priv->gc.set = pca9557_set;
	priv->gc.get_direction = pca9557_get_direction;

	ret = devm_gpiochip_add_data(&client->dev, &priv->gc, priv);
	if (ret) {
		dev_err(&client->dev, "failed to register gpio chip: %d\n",
			ret);
		return ret;
	}

	dev_info(&client->dev,
		 "PCA9557 gpio chip registered (out=0x%02x cfg=0x%02x)\n",
		 priv->out, priv->cfg);

	return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
static int pca9557_remove(struct i2c_client *client)
{
	return 0;
}
#else
static void pca9557_remove(struct i2c_client *client)
{
}
#endif

static const struct of_device_id pca9557_of_match[] = {
	{ .compatible = "wpi,pca9557" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, pca9557_of_match);

static const struct i2c_device_id pca9557_id[] = {
	{ "pca9557", 0 },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, pca9557_id);

static struct i2c_driver pca9557_driver = {
	.driver = {
		.name		= "pca9557",
		.of_match_table	= of_match_ptr(pca9557_of_match),
	},
	.probe		= pca9557_probe,
	.remove		= pca9557_remove,
	.id_table	= pca9557_id,
};

module_i2c_driver(pca9557_driver);

MODULE_AUTHOR("WalnutPi");
MODULE_DESCRIPTION("PCA9557 I2C 8-bit GPIO expander driver");
MODULE_LICENSE("GPL");
