// SPDX-License-Identifier: GPL-2.0
/*
 * Lontium LT8911EXB MIPI-DSI to eDP bridge driver
 *
 * The driver performs the board-specific bridge initialization through I2C:
 *   - pulse the bridge reset GPIO (typically routed through PCA9557)
 *   - verify the chip ID
 *   - program eDP/MIPI timing, PLLs, lane settings and PHY registers
 *   - start eDP link training and poll its status
 *
 * Device tree properties:
 *   reset-gpios        - bridge reset GPIO (LT_RST, active low)
 *   panel-timing       - phandle to the display-timing node to use
 *   lontium,mipi-lanes - number of MIPI input lanes (default 4)
 *   lontium,edp-lanes  - number of eDP output lanes (1/2/4, default 2)
 *   lontium,edp-rate   - eDP link rate in Mbps (1620 or 2700, default 2700)
 *   lontium,mipi-eq    - MIPI RX equalization value (default 0x62)
 *   lontium,edp-lane-swap - eDP lane order register value (default 0xe4)
 *   lontium,edp-pn-swap   - eDP P/N swap register value (default 0x00)
 *   lontium,scramble-mode - 0 = DP scramble, 1 = eDP scramble (default 0)
 *   lontium,reset-assert-ms / lontium,reset-release-ms (default 100 each)
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/slab.h>
#include <linux/version.h>
#include <linux/workqueue.h>

#define LT8911_REG_BANK			0xff

#define LT8911_CHIP_ID			0x17

#define LT8911_RESET_DELAY_MS		100
#define LT8911_PLL_RETRIES		5
#define LT8911_LINK_CHECK_RETRIES	10
#define LT8911_LINK_CHECK_DELAY_MS	100
#define LT8911_RETRY_MAX		50
#define LT8911_RETRY_DELAY_MS		200

struct lt8911_timing {
	u32 clock;
	u32 pclk_10khz;
	u32 pcr_m;
	u32 htotal;
	u32 hactive;
	u32 hsync;
	u32 hsync_hbp;
	u32 hfront;
	u32 vtotal;
	u32 vactive;
	u32 vsync;
	u32 vsync_vbp;
	u32 vfront;
};

struct lt8911 {
	struct i2c_client *client;
	struct gpio_desc *reset;
	struct lt8911_timing timing;
	u8 mipi_lanes;
	u8 edp_lanes;
	u16 edp_rate;
	u8 mipi_eq;
	u8 edp_lane_swap;
	u8 edp_pn_swap;
	u8 scramble_mode;
	u32 reset_assert_ms;
	u32 reset_release_ms;
	struct delayed_work retry_work;
	int retry_count;
};

static int lt8911_write(struct lt8911 *priv, u8 bank, u8 reg, u8 val)
{
	struct i2c_client *client = priv->client;
	int ret;

	ret = i2c_smbus_write_byte_data(client, LT8911_REG_BANK, bank);
	if (ret) {
		dev_err(&client->dev, "select bank 0x%02x failed: %d\n",
			bank, ret);
		return ret;
	}

	ret = i2c_smbus_write_byte_data(client, reg, val);
	if (ret)
		dev_err(&client->dev,
			"write bank 0x%02x reg 0x%02x = 0x%02x failed: %d\n",
			bank, reg, val, ret);

	return ret;
}

static int lt8911_read(struct lt8911 *priv, u8 bank, u8 reg)
{
	struct i2c_client *client = priv->client;
	int ret;

	ret = i2c_smbus_write_byte_data(client, LT8911_REG_BANK, bank);
	if (ret) {
		dev_err(&client->dev, "select bank 0x%02x failed: %d\n",
			bank, ret);
		return ret;
	}

	ret = i2c_smbus_read_byte_data(client, reg);
	if (ret < 0)
		dev_err(&client->dev,
			"read bank 0x%02x reg 0x%02x failed: %d\n",
			bank, reg, ret);

	return ret;
}

#define LT8911_WR(priv, bank, reg, val)					\
	do {								\
		int __ret = lt8911_write((priv), (bank), (reg), (val));	\
		if (__ret)						\
			return __ret;					\
	} while (0)

static void lt8911_reset_pulse(struct lt8911 *priv)
{
	/* With GPIO_ACTIVE_LOW, logical 1 asserts reset (physical low). */
	gpiod_set_value_cansleep(priv->reset, 1);
	msleep(priv->reset_assert_ms);
	gpiod_set_value_cansleep(priv->reset, 0);
	msleep(priv->reset_release_ms);
}

static int lt8911_chip_id_check(struct lt8911 *priv)
{
	int id0, id1, id2;

	LT8911_WR(priv, 0x81, 0x08, 0x7f);

	id0 = lt8911_read(priv, 0x81, 0x00);
	if (id0 < 0)
		return id0;
	id1 = lt8911_read(priv, 0x81, 0x01);
	if (id1 < 0)
		return id1;
	id2 = lt8911_read(priv, 0x81, 0x02);
	if (id2 < 0)
		return id2;

	dev_info(&priv->client->dev, "LT8911EXB chip ID: 0x%02x 0x%02x 0x%02x\n",
		 id0, id1, id2);

	if (id0 != LT8911_CHIP_ID) {
		dev_err(&priv->client->dev,
			"unexpected chip ID 0x%02x (expected 0x%02x)\n",
			id0, LT8911_CHIP_ID);
		return -ENODEV;
	}

	return 0;
}

static int lt8911_edp_video_cfg(struct lt8911 *priv)
{
	const struct lt8911_timing *t = &priv->timing;

	LT8911_WR(priv, 0xa8, 0x2d, 0x88);
	LT8911_WR(priv, 0xa8, 0x05, (t->htotal >> 8) & 0xff);
	LT8911_WR(priv, 0xa8, 0x06, t->htotal & 0xff);
	LT8911_WR(priv, 0xa8, 0x07, (t->hsync_hbp >> 8) & 0xff);
	LT8911_WR(priv, 0xa8, 0x08, t->hsync_hbp & 0xff);
	LT8911_WR(priv, 0xa8, 0x09, (t->hsync >> 8) & 0xff);
	LT8911_WR(priv, 0xa8, 0x0a, t->hsync & 0xff);
	LT8911_WR(priv, 0xa8, 0x0b, (t->hactive >> 8) & 0xff);
	LT8911_WR(priv, 0xa8, 0x0c, t->hactive & 0xff);
	LT8911_WR(priv, 0xa8, 0x0d, (t->vtotal >> 8) & 0xff);
	LT8911_WR(priv, 0xa8, 0x0e, t->vtotal & 0xff);
	LT8911_WR(priv, 0xa8, 0x11, (t->vsync_vbp >> 8) & 0xff);
	LT8911_WR(priv, 0xa8, 0x12, t->vsync_vbp & 0xff);
	LT8911_WR(priv, 0xa8, 0x14, t->vsync & 0xff);
	LT8911_WR(priv, 0xa8, 0x15, (t->vactive >> 8) & 0xff);
	LT8911_WR(priv, 0xa8, 0x16, t->vactive & 0xff);

	return 0;
}

static int lt8911_mipi_video_timing(struct lt8911 *priv)
{
	const struct lt8911_timing *t = &priv->timing;

	LT8911_WR(priv, 0xd0, 0x0d, (t->vtotal >> 8) & 0xff);
	LT8911_WR(priv, 0xd0, 0x0e, t->vtotal & 0xff);
	LT8911_WR(priv, 0xd0, 0x0f, (t->vactive >> 8) & 0xff);
	LT8911_WR(priv, 0xd0, 0x10, t->vactive & 0xff);
	LT8911_WR(priv, 0xd0, 0x11, (t->htotal >> 8) & 0xff);
	LT8911_WR(priv, 0xd0, 0x12, t->htotal & 0xff);
	LT8911_WR(priv, 0xd0, 0x13, (t->hactive >> 8) & 0xff);
	LT8911_WR(priv, 0xd0, 0x14, t->hactive & 0xff);
	LT8911_WR(priv, 0xd0, 0x15, t->vsync & 0xff);
	LT8911_WR(priv, 0xd0, 0x16, t->hsync & 0xff);
	LT8911_WR(priv, 0xd0, 0x17, (t->vfront >> 8) & 0xff);
	LT8911_WR(priv, 0xd0, 0x18, t->vfront & 0xff);
	LT8911_WR(priv, 0xd0, 0x19, (t->hfront >> 8) & 0xff);
	LT8911_WR(priv, 0xd0, 0x1a, t->hfront & 0xff);

	return 0;
}

static int lt8911_hw_init_seq(struct lt8911 *priv)
{
	const struct lt8911_timing *t = &priv->timing;
	u8 v;
	int i, ret;

	LT8911_WR(priv, 0x81, 0x08, 0x7f);
	LT8911_WR(priv, 0x81, 0x49, 0xff);
	LT8911_WR(priv, 0x82, 0x5a, 0x0e);

	LT8911_WR(priv, 0x81, 0x05, 0x06);
	LT8911_WR(priv, 0x81, 0x43, 0x00);
	LT8911_WR(priv, 0x81, 0x44, 0x1f);
	if (priv->edp_lanes == 4) {
		LT8911_WR(priv, 0x81, 0x45, 0xff);
		LT8911_WR(priv, 0x81, 0x46, 0xfe);
	} else {
		LT8911_WR(priv, 0x81, 0x45, 0xf7);
		LT8911_WR(priv, 0x81, 0x46, 0xf6);
	}
	LT8911_WR(priv, 0x81, 0x49, 0x7f);

	if (priv->edp_lanes == 4)
		v = 0xff;
	else if (priv->edp_lanes == 2)
		v = 0x33;
	else
		v = 0x11;
	LT8911_WR(priv, 0x82, 0x12, v);

	/* MIPI RX analog */
	LT8911_WR(priv, 0x82, 0x32, 0x51);
	LT8911_WR(priv, 0x82, 0x35, priv->mipi_eq);
	LT8911_WR(priv, 0x82, 0x3a, 0x77);
	LT8911_WR(priv, 0x82, 0x3b, 0x77);
	LT8911_WR(priv, 0x82, 0x4c, 0x0c);
	LT8911_WR(priv, 0x82, 0x4d, 0x00);

	/* PCR PLL pixel clock range */
	LT8911_WR(priv, 0x82, 0x6a, 0x40);
	LT8911_WR(priv, 0x82, 0x6b, 0x40);
	if (t->pclk_10khz < 8800)
		v = 0x82;
	else if (t->pclk_10khz < 17600)
		v = 0x81;
	else
		v = 0x80;
	LT8911_WR(priv, 0x82, 0x6e, v);

	/* dessc PLL digital */
	LT8911_WR(priv, 0x85, 0xa9, 0x31);
	LT8911_WR(priv, 0x85, 0xaa, 0x17);
	LT8911_WR(priv, 0x85, 0xab, 0xba);
	LT8911_WR(priv, 0x85, 0xac, 0xe1);
	LT8911_WR(priv, 0x85, 0xad, 0x47);
	LT8911_WR(priv, 0x85, 0xae, 0x01);
	LT8911_WR(priv, 0x85, 0xae, 0x11);

	/* digital top: MIPI RX, 8-bit, dither off */
	LT8911_WR(priv, 0x85, 0xc0, 0x01);
	LT8911_WR(priv, 0x85, 0xb0, 0x00);

	/* MIPI RX digital */
	LT8911_WR(priv, 0xd0, 0x00, priv->mipi_lanes % 4);
	LT8911_WR(priv, 0xd0, 0x02, 0x08);
	LT8911_WR(priv, 0xd0, 0x03, 0x00);
	LT8911_WR(priv, 0xd0, 0x08, 0x00);
	LT8911_WR(priv, 0xd0, 0x0c, 0x80);
	LT8911_WR(priv, 0xd0, 0x1c, 0x80);
	LT8911_WR(priv, 0xd0, 0x24, 0x70);
	LT8911_WR(priv, 0xd0, 0x31, 0x0a);
	LT8911_WR(priv, 0xd0, 0x25, 0x90);
	LT8911_WR(priv, 0xd0, 0x2a, 0x3a);
	LT8911_WR(priv, 0xd0, 0x21, 0x4f);
	LT8911_WR(priv, 0xd0, 0x22, 0xff);
	LT8911_WR(priv, 0xd0, 0x0a, 0x02);
	LT8911_WR(priv, 0xd0, 0x38, 0x02);
	LT8911_WR(priv, 0xd0, 0x39, 0x04);
	LT8911_WR(priv, 0xd0, 0x3a, 0x08);
	LT8911_WR(priv, 0xd0, 0x3b, 0x10);
	LT8911_WR(priv, 0xd0, 0x3f, 0x04);
	LT8911_WR(priv, 0xd0, 0x40, 0x08);
	LT8911_WR(priv, 0xd0, 0x41, 0x10);
	LT8911_WR(priv, 0xd0, 0x42, 0x60);
	LT8911_WR(priv, 0xd0, 0x1e, 0x01);
	LT8911_WR(priv, 0xd0, 0x23, 0xf0);
	LT8911_WR(priv, 0xd0, 0x2b, 0x80);
	LT8911_WR(priv, 0xd0, 0x26, t->pcr_m);

	ret = lt8911_mipi_video_timing(priv);
	if (ret)
		return ret;

	/* PCR reset */
	LT8911_WR(priv, 0x81, 0x03, 0x7b);
	LT8911_WR(priv, 0x81, 0x03, 0xff);

	/* eDP TX PLL */
	LT8911_WR(priv, 0x87, 0x19, 0x31);
	if (priv->edp_rate == 1620) {
		LT8911_WR(priv, 0x87, 0x1a, 0x20);
		LT8911_WR(priv, 0x87, 0x1b, 0x19);
		LT8911_WR(priv, 0x87, 0x1c, 0x99);
	} else {
		LT8911_WR(priv, 0x87, 0x1a, 0x1b);
		LT8911_WR(priv, 0x87, 0x1b, 0x00);
		LT8911_WR(priv, 0x87, 0x1c, 0x00);
	}
	LT8911_WR(priv, 0x82, 0x09, 0x00);
	LT8911_WR(priv, 0x82, 0x02, 0x42);
	LT8911_WR(priv, 0x82, 0x03, 0x00);
	LT8911_WR(priv, 0x82, 0x03, 0x01);
	if (priv->edp_rate != 1620) {
		LT8911_WR(priv, 0x82, 0x0a, 0x1b);
		LT8911_WR(priv, 0x82, 0x04, 0x2a);
	}
	LT8911_WR(priv, 0x87, 0x0c, 0x10);
	LT8911_WR(priv, 0x81, 0x09, 0xfc);
	LT8911_WR(priv, 0x81, 0x09, 0xfd);
	LT8911_WR(priv, 0x87, 0x0c, 0x11);

	/* SSC */
	LT8911_WR(priv, 0x87, 0x13, 0x83);
	LT8911_WR(priv, 0x87, 0x14, 0x41);
	LT8911_WR(priv, 0x87, 0x16, 0x0a);
	LT8911_WR(priv, 0x87, 0x18, 0x0a);
	LT8911_WR(priv, 0x87, 0x19, 0x33);

	/* TX PLL lock detect */
	v = (priv->edp_rate == 1620) ? 0x20 : 0x36;
	for (i = 0; i < LT8911_PLL_RETRIES; i++) {
		usleep_range(5000, 6000);
		ret = lt8911_read(priv, 0x87, 0x37);
		if (ret < 0)
			return ret;
		if (ret & 0x02) {
			dev_info(&priv->client->dev, "LT8911EXB TX PLL locked\n");
			LT8911_WR(priv, 0x87, 0x1a, v);
			LT8911_WR(priv, 0x82, 0x0a, v);
			LT8911_WR(priv, 0x82, 0x04, 0x3a);
			break;
		}
		dev_info(&priv->client->dev,
			 "LT8911EXB TX PLL unlocked, retry %d\n", i + 1);
		LT8911_WR(priv, 0x81, 0x09, 0xfc);
		LT8911_WR(priv, 0x81, 0x09, 0xfd);
		LT8911_WR(priv, 0x87, 0x0c, 0x10);
		LT8911_WR(priv, 0x87, 0x0c, 0x11);
	}
	if (i == LT8911_PLL_RETRIES)
		dev_warn(&priv->client->dev,
			 "LT8911EXB TX PLL did not lock\n");

	/* eDP lane order / P-N swap */
	LT8911_WR(priv, 0xac, 0x15, priv->edp_lane_swap);
	LT8911_WR(priv, 0xac, 0x16, priv->edp_pn_swap);

	/* AUX reset */
	LT8911_WR(priv, 0x81, 0x07, 0xfe);
	LT8911_WR(priv, 0x81, 0x07, 0xff);
	LT8911_WR(priv, 0x81, 0x0a, 0xfc);
	LT8911_WR(priv, 0x81, 0x0a, 0xfe);

	/* TX PHY */
	LT8911_WR(priv, 0x82, 0x11, 0x00);
	LT8911_WR(priv, 0x82, 0x13, 0x10);
	LT8911_WR(priv, 0x82, 0x14, 0x0c);
	LT8911_WR(priv, 0x82, 0x14, 0x08);
	LT8911_WR(priv, 0x82, 0x13, 0x20);
	LT8911_WR(priv, 0x82, 0x0e, 0x35);

	/* eDP TX digital */
	LT8911_WR(priv, 0xa8, 0x27, 0x10);
	LT8911_WR(priv, 0xa8, 0x17, 0x10);
	LT8911_WR(priv, 0xa8, 0x18, 0x20);

	/* nvid */
	LT8911_WR(priv, 0xa0, 0x00, 0x08);
	LT8911_WR(priv, 0xa0, 0x01, 0x00);

	return 0;
}

static int lt8911_tx_swing_preset(struct lt8911 *priv)
{
	LT8911_WR(priv, 0x82, 0x22, 0x82);
	LT8911_WR(priv, 0x82, 0x23, 0x00);
	LT8911_WR(priv, 0x82, 0x24, 0x80);
	LT8911_WR(priv, 0x82, 0x25, 0x00);
	if (priv->edp_lanes >= 2) {
		LT8911_WR(priv, 0x82, 0x26, 0x82);
		LT8911_WR(priv, 0x82, 0x27, 0x00);
		LT8911_WR(priv, 0x82, 0x28, 0x80);
		LT8911_WR(priv, 0x82, 0x29, 0x00);
	}

	return 0;
}

static int lt8911_link_train(struct lt8911 *priv)
{
	LT8911_WR(priv, 0x81, 0x06, 0xdf);
	LT8911_WR(priv, 0x81, 0x06, 0xff);
	if (priv->scramble_mode == 1) {
		LT8911_WR(priv, 0x85, 0xa1, 0x82);
		LT8911_WR(priv, 0xac, 0x00, 0x20);
		LT8911_WR(priv, 0xa6, 0x2a, 0x01);
	} else {
		LT8911_WR(priv, 0x85, 0xa1, 0x02);
	}
	LT8911_WR(priv, 0xac, 0x00, 0x60);
	LT8911_WR(priv, 0xa6, 0x2a, 0x00);
	LT8911_WR(priv, 0x81, 0x07, 0xfe);
	LT8911_WR(priv, 0x81, 0x07, 0xff);
	LT8911_WR(priv, 0x81, 0x0a, 0xfc);
	LT8911_WR(priv, 0x81, 0x0a, 0xfe);
	LT8911_WR(priv, 0x85, 0x1a, priv->edp_lanes);
	LT8911_WR(priv, 0xac, 0x00, 0x64);
	LT8911_WR(priv, 0xac, 0x01, 0x0a);
	LT8911_WR(priv, 0xac, 0x0c, 0x85);
	LT8911_WR(priv, 0xac, 0x0c, 0xc5);

	return 0;
}

static int lt8911_link_train_check(struct lt8911 *priv)
{
	int i, status = 0;

	for (i = 0; i < LT8911_LINK_CHECK_RETRIES; i++) {
		status = lt8911_read(priv, 0xac, 0x82);
		if (status < 0)
			return status;
		if ((status & 0x20) && ((status & 0x1f) == 0x1e))
			return 0;
		msleep(LT8911_LINK_CHECK_DELAY_MS);
	}

	dev_warn(&priv->client->dev,
		 "LT8911EXB link training not confirmed (0xac/0x82 = 0x%02x)\n",
		 status);
	return -ETIMEDOUT;
}

static int lt8911_init_hw(struct lt8911 *priv, bool *link_ok)
{
	int ret;

	lt8911_reset_pulse(priv);

	ret = lt8911_chip_id_check(priv);
	if (ret)
		return ret;

	ret = lt8911_edp_video_cfg(priv);
	if (ret)
		return ret;

	ret = lt8911_hw_init_seq(priv);
	if (ret)
		return ret;

	ret = lt8911_tx_swing_preset(priv);
	if (ret)
		return ret;

	ret = lt8911_link_train(priv);
	if (ret)
		return ret;

	ret = lt8911_link_train_check(priv);
	if (ret == -ETIMEDOUT) {
		*link_ok = false;
		return 0;
	}
	if (ret)
		return ret;

	*link_ok = true;
	return 0;
}

static void lt8911_retry_work(struct work_struct *work)
{
	struct lt8911 *priv = container_of(work, struct lt8911,
					   retry_work.work);
	struct device *dev = &priv->client->dev;
	bool link_ok = false;
	int ret;

	ret = lt8911_init_hw(priv, &link_ok);
	if (!ret && link_ok) {
		dev_info(dev,
			 "LT8911EXB link training succeeded after %d retries\n",
			 priv->retry_count);
		return;
	}

	if (ret)
		dev_warn(dev, "LT8911EXB init failed: %d (retry %d/%d)\n",
			 ret, priv->retry_count + 1, LT8911_RETRY_MAX);
	else
		dev_dbg(dev,
			"LT8911EXB link training failed (retry %d/%d)\n",
			priv->retry_count + 1, LT8911_RETRY_MAX);

	if (++priv->retry_count < LT8911_RETRY_MAX)
		schedule_delayed_work(&priv->retry_work,
				      msecs_to_jiffies(LT8911_RETRY_DELAY_MS));
	else
		dev_err(dev,
			"LT8911EXB init/link training failed after %d retries\n",
			LT8911_RETRY_MAX);
}

static int lt8911_parse_timing(struct lt8911 *priv)
{
	struct device *dev = &priv->client->dev;
	struct lt8911_timing *t = &priv->timing;
	struct device_node *tnp;
	u32 hback, vback, v;
	int ret;

	tnp = of_parse_phandle(dev->of_node, "panel-timing", 0);
	if (!tnp) {
		dev_err(dev, "missing panel-timing phandle\n");
		return -EINVAL;
	}

#define LT8911_PARSE_TIMING_PROP(name, field)				\
	do {								\
		ret = of_property_read_u32(tnp, (name), &v);		\
		if (ret) {						\
			dev_err(dev, "panel-timing missing '%s'\n",	\
				(name));				\
			of_node_put(tnp);				\
			return ret;					\
		}							\
		(field) = v;						\
	} while (0)

	LT8911_PARSE_TIMING_PROP("clock-frequency", t->clock);
	LT8911_PARSE_TIMING_PROP("hactive", t->hactive);
	LT8911_PARSE_TIMING_PROP("hsync-len", t->hsync);
	LT8911_PARSE_TIMING_PROP("hfront-porch", t->hfront);
	LT8911_PARSE_TIMING_PROP("hback-porch", hback);
	LT8911_PARSE_TIMING_PROP("vactive", t->vactive);
	LT8911_PARSE_TIMING_PROP("vsync-len", t->vsync);
	LT8911_PARSE_TIMING_PROP("vfront-porch", t->vfront);
	LT8911_PARSE_TIMING_PROP("vback-porch", vback);
#undef LT8911_PARSE_TIMING_PROP

	of_node_put(tnp);

	t->htotal = t->hactive + t->hfront + t->hsync + hback;
	t->vtotal = t->vactive + t->vfront + t->vsync + vback;
	t->hsync_hbp = t->hsync + hback;
	t->vsync_vbp = t->vsync + vback;
	t->pclk_10khz = t->clock / 10000;
	t->pcr_m = t->pclk_10khz * 4 / 25 / 100;

	if (!t->clock || !t->hactive || !t->vactive) {
		dev_err(dev, "invalid panel-timing values\n");
		return -EINVAL;
	}

	dev_info(dev,
		 "timing: %ux%u pclk=%uHz htotal=%u vtotal=%u hbp=%u vbp=%u pcr_m=%u\n",
		 t->hactive, t->vactive, t->clock, t->htotal, t->vtotal,
		 hback, vback, t->pcr_m);

	return 0;
}

static int lt8911_read_u32_prop(struct device *dev, const char *name,
				u32 def, u32 min, u32 max, u32 *out)
{
	u32 v = def;
	int ret;

	ret = device_property_read_u32(dev, name, &v);
	if (ret && ret != -EINVAL)
		return ret;
	if (v < min || v > max) {
		dev_err(dev, "%s value %u out of range [%u, %u]\n",
			name, v, min, max);
		return -EINVAL;
	}

	*out = v;
	return 0;
}

static int lt8911_parse_props(struct lt8911 *priv)
{
	struct device *dev = &priv->client->dev;
	u32 v;
	int ret;

	ret = lt8911_read_u32_prop(dev, "lontium,mipi-lanes", 4, 1, 4, &v);
	if (ret)
		return ret;
	priv->mipi_lanes = v;

	ret = lt8911_read_u32_prop(dev, "lontium,edp-lanes", 2, 1, 4, &v);
	if (ret)
		return ret;
	if (v != 1 && v != 2 && v != 4) {
		dev_err(dev, "unsupported eDP lane count %u\n", v);
		return -EINVAL;
	}
	priv->edp_lanes = v;

	ret = lt8911_read_u32_prop(dev, "lontium,edp-rate", 2700, 1620, 2700,
				   &v);
	if (ret)
		return ret;
	if (v != 1620 && v != 2700) {
		dev_err(dev, "unsupported eDP rate %u Mbps\n", v);
		return -EINVAL;
	}
	priv->edp_rate = v;

	ret = lt8911_read_u32_prop(dev, "lontium,mipi-eq", 0x62, 0, 0xff, &v);
	if (ret)
		return ret;
	priv->mipi_eq = v;

	ret = lt8911_read_u32_prop(dev, "lontium,edp-lane-swap", 0xe4, 0, 0xff,
				   &v);
	if (ret)
		return ret;
	priv->edp_lane_swap = v;

	ret = lt8911_read_u32_prop(dev, "lontium,edp-pn-swap", 0x00, 0, 0xff,
				   &v);
	if (ret)
		return ret;
	priv->edp_pn_swap = v;

	ret = lt8911_read_u32_prop(dev, "lontium,scramble-mode", 0, 0, 1, &v);
	if (ret)
		return ret;
	priv->scramble_mode = v;

	ret = lt8911_read_u32_prop(dev, "lontium,reset-assert-ms",
				   LT8911_RESET_DELAY_MS, 1, 5000, &v);
	if (ret)
		return ret;
	priv->reset_assert_ms = v;

	ret = lt8911_read_u32_prop(dev, "lontium,reset-release-ms",
				   LT8911_RESET_DELAY_MS, 1, 5000, &v);
	if (ret)
		return ret;
	priv->reset_release_ms = v;

	return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 3, 0)
static int lt8911_probe(struct i2c_client *client,
			const struct i2c_device_id *id)
#else
static int lt8911_probe(struct i2c_client *client)
#endif
{
	struct device *dev = &client->dev;
	struct lt8911 *priv;
	bool link_ok = false;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	i2c_set_clientdata(client, priv);

	ret = lt8911_parse_timing(priv);
	if (ret)
		return ret;

	ret = lt8911_parse_props(priv);
	if (ret)
		return ret;

	priv->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(priv->reset)) {
		ret = PTR_ERR(priv->reset);
		if (ret != -EPROBE_DEFER)
			dev_err(dev, "failed to get reset gpio: %d\n", ret);
		return ret;
	}

	INIT_DELAYED_WORK(&priv->retry_work, lt8911_retry_work);
	priv->retry_count = 0;

	ret = lt8911_init_hw(priv, &link_ok);
	if (ret) {
		dev_err(dev, "LT8911EXB initialization failed: %d\n", ret);
		return ret;
	}

	if (link_ok) {
		dev_info(dev, "LT8911EXB initialized, link training succeeded\n");
	} else {
		dev_warn(dev,
			 "LT8911EXB initialized, link training not confirmed, retrying in background\n");
		schedule_delayed_work(&priv->retry_work,
				      msecs_to_jiffies(LT8911_RETRY_DELAY_MS));
	}

	return 0;
}

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
static int lt8911_remove(struct i2c_client *client)
#else
static void lt8911_remove(struct i2c_client *client)
#endif
{
	struct lt8911 *priv = i2c_get_clientdata(client);

	cancel_delayed_work_sync(&priv->retry_work);
	/* Put the bridge into reset. */
	gpiod_set_value_cansleep(priv->reset, 1);

#if LINUX_VERSION_CODE < KERNEL_VERSION(6, 1, 0)
	return 0;
#endif
}

static const struct of_device_id lt8911_of_match[] = {
	{ .compatible = "wpi,lt8911exb" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, lt8911_of_match);

static const struct i2c_device_id lt8911_id[] = {
	{ "lt8911exb", 0 },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(i2c, lt8911_id);

static struct i2c_driver lt8911_driver = {
	.driver = {
		.name		= "lt8911exb",
		.of_match_table	= of_match_ptr(lt8911_of_match),
	},
	.probe		= lt8911_probe,
	.remove		= lt8911_remove,
	.id_table	= lt8911_id,
};

module_i2c_driver(lt8911_driver);

MODULE_AUTHOR("WalnutPi");
MODULE_DESCRIPTION("Lontium LT8911EXB MIPI-DSI to eDP bridge driver");
MODULE_LICENSE("GPL");
