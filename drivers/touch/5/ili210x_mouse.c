// SPDX-License-Identifier: GPL-2.0-only
/*
 * ILI210X 触摸芯片 -> 鼠标事件翻译驱动
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <asm/unaligned.h>

#include "touch_mouse.h"

#define ILI2XXX_POLL_PERIOD	15

#define ILI210X_DATA_SIZE	64
#define ILI211X_DATA_SIZE	43
#define ILI251X_DATA_SIZE1	31
#define ILI251X_DATA_SIZE2	20

/* 触摸命令寄存器 */
#define REG_TOUCHDATA		0x10
#define REG_PANEL_INFO		0x20
#define REG_FIRMWARE_VERSION	0x40
#define REG_PROTOCOL_VERSION	0x42
#define REG_KERNEL_VERSION	0x61
#define REG_IC_BUSY		0x80
#define REG_IC_BUSY_NOT_BUSY	0x50
#define REG_GET_MODE		0xc0
#define REG_GET_MODE_AP		0x5a
#define REG_GET_MODE_BL		0x55
#define REG_SET_MODE_AP		0xc1
#define REG_SET_MODE_BL		0xc2
#define REG_WRITE_DATA		0xc3
#define REG_WRITE_ENABLE	0xc4
#define REG_READ_DATA_CRC	0xc7
#define REG_CALIBRATE		0xcc

struct ili2xxx_chip {
	int (*read_reg)(struct i2c_client *client, u8 reg,
			void *buf, size_t len);
	int (*get_touch_data)(struct i2c_client *client, u8 *data);
	bool (*parse_touch_data)(const u8 *data, unsigned int finger,
				 unsigned int *x, unsigned int *y,
				 unsigned int *z);
	unsigned int max_touches;
	unsigned int resolution;
	bool has_panel_info;	/* 可从 REG_PANEL_INFO 读每轴实际分辨率 */
};

struct ili210x {
	struct i2c_client *client;
	struct gpio_desc *reset_gpio;
	const struct ili2xxx_chip *chip;
	struct wpi_tm tm;
	bool stop;
	bool last_contact;	/* 读数失败时沿用，防止误判手指抬起 */
	struct timer_list poll_timer;
	struct work_struct poll_work;
};

static int ili210x_read_reg(struct i2c_client *client,
			    u8 reg, void *buf, size_t len)
{
	struct i2c_msg msg[] = {
		{
			.addr	= client->addr,
			.flags	= 0,
			.len	= 1,
			.buf	= &reg,
		},
		{
			.addr	= client->addr,
			.flags	= I2C_M_RD,
			.len	= len,
			.buf	= buf,
		}
	};
	int error, ret;

	ret = i2c_transfer(client->adapter, msg, ARRAY_SIZE(msg));
	if (ret != ARRAY_SIZE(msg)) {
		error = ret < 0 ? ret : -EIO;
		dev_err(&client->dev, "%s failed: %d\n", __func__, error);
		return error;
	}

	return 0;
}

static int ili210x_read_touch_data(struct i2c_client *client, u8 *data)
{
	return ili210x_read_reg(client, REG_TOUCHDATA,
				data, ILI210X_DATA_SIZE);
}

static bool ili210x_touchdata_to_coords(const u8 *touchdata,
					unsigned int finger,
					unsigned int *x, unsigned int *y,
					unsigned int *z)
{
	if (!(touchdata[0] & BIT(finger)))
		return false;

	*x = get_unaligned_be16(touchdata + 1 + (finger * 4) + 0);
	*y = get_unaligned_be16(touchdata + 1 + (finger * 4) + 2);

	return true;
}

static const struct ili2xxx_chip ili210x_chip = {
	.read_reg		= ili210x_read_reg,
	.get_touch_data		= ili210x_read_touch_data,
	.parse_touch_data	= ili210x_touchdata_to_coords,
	.max_touches		= 2,
};

static int ili211x_read_touch_data(struct i2c_client *client, u8 *data)
{
	s16 sum = 0;
	int error;
	int ret;
	int i;

	ret = i2c_master_recv(client, data, ILI211X_DATA_SIZE);
	if (ret != ILI211X_DATA_SIZE) {
		error = ret < 0 ? ret : -EIO;
		dev_err(&client->dev, "%s failed: %d\n", __func__, error);
		return error;
	}

	/* This chip uses custom checksum at the end of data */
	for (i = 0; i < ILI211X_DATA_SIZE - 1; i++)
		sum = (sum + data[i]) & 0xff;

	if ((-sum & 0xff) != data[ILI211X_DATA_SIZE - 1]) {
		dev_err(&client->dev,
			"CRC error (crc=0x%02x expected=0x%02x)\n",
			sum, data[ILI211X_DATA_SIZE - 1]);
		return -EIO;
	}

	return 0;
}

static bool ili211x_touchdata_to_coords(const u8 *touchdata,
					unsigned int finger,
					unsigned int *x, unsigned int *y,
					unsigned int *z)
{
	u32 data;

	data = get_unaligned_be32(touchdata + 1 + (finger * 4) + 0);
	if (data == 0xffffffff)	/* Finger up */
		return false;

	*x = ((touchdata[1 + (finger * 4) + 0] & 0xf0) << 4) |
	     touchdata[1 + (finger * 4) + 1];
	*y = ((touchdata[1 + (finger * 4) + 0] & 0x0f) << 8) |
	     touchdata[1 + (finger * 4) + 2];

	return true;
}

static const struct ili2xxx_chip ili211x_chip = {
	.read_reg		= ili210x_read_reg,
	.get_touch_data		= ili211x_read_touch_data,
	.parse_touch_data	= ili211x_touchdata_to_coords,
	.max_touches		= 10,
	.resolution		= 2048,
};

static bool ili212x_touchdata_to_coords(const u8 *touchdata,
					unsigned int finger,
					unsigned int *x, unsigned int *y,
					unsigned int *z)
{
	u16 val;

	val = get_unaligned_be16(touchdata + 3 + (finger * 5) + 0);
	if (!(val & BIT(15)))	/* Touch indication */
		return false;

	*x = val & 0x3fff;
	*y = get_unaligned_be16(touchdata + 3 + (finger * 5) + 2);

	return true;
}

static const struct ili2xxx_chip ili212x_chip = {
	.read_reg		= ili210x_read_reg,
	.get_touch_data		= ili210x_read_touch_data,
	.parse_touch_data	= ili212x_touchdata_to_coords,
	.max_touches		= 10,
	.resolution		= 16384,
};

static int ili251x_read_reg_common(struct i2c_client *client,
				   u8 reg, void *buf, size_t len,
				   unsigned int delay)
{
	int error;
	int ret;

	ret = i2c_master_send(client, &reg, 1);
	if (ret == 1) {
		if (delay)
			usleep_range(delay, delay + 500);

		ret = i2c_master_recv(client, buf, len);
		if (ret == len)
			return 0;
	}

	error = ret < 0 ? ret : -EIO;
	dev_err(&client->dev, "%s failed: %d\n", __func__, error);
	return ret;
}

static int ili251x_read_reg(struct i2c_client *client,
			    u8 reg, void *buf, size_t len)
{
	return ili251x_read_reg_common(client, reg, buf, len, 5000);
}

static int ili251x_read_touch_data(struct i2c_client *client, u8 *data)
{
	int error;

	error = ili251x_read_reg_common(client, REG_TOUCHDATA,
					data, ILI251X_DATA_SIZE1, 0);
	if (!error && data[0] == 2) {
		error = i2c_master_recv(client, data + ILI251X_DATA_SIZE1,
					ILI251X_DATA_SIZE2);
		if (error >= 0)
			error = error == ILI251X_DATA_SIZE2 ? 0 : -EIO;
	}

	return error;
}

static bool ili251x_touchdata_to_coords(const u8 *touchdata,
					unsigned int finger,
					unsigned int *x, unsigned int *y,
					unsigned int *z)
{
	u16 val;

	val = get_unaligned_be16(touchdata + 1 + (finger * 5) + 0);
	if (!(val & BIT(15)))	/* Touch indication */
		return false;

	*x = val & 0x3fff;
	*y = get_unaligned_be16(touchdata + 1 + (finger * 5) + 2);
	*z = touchdata[1 + (finger * 5) + 4];

	return true;
}

static const struct ili2xxx_chip ili251x_chip = {
	.read_reg		= ili251x_read_reg,
	.get_touch_data		= ili251x_read_touch_data,
	.parse_touch_data	= ili251x_touchdata_to_coords,
	.max_touches		= 10,
	.resolution		= 16384,	/* 14bit 坐标 (x & 0x3fff) */
	.has_panel_info		= true,
};

/* 解析前 WPI_TM_MAX_POINTS 个有效触点 */
static unsigned int ili210x_parse_points(struct ili210x *priv,
					 const u8 *touchdata,
					 struct wpi_tm_point *points)
{
	unsigned int n = 0, i;
	unsigned int x, y, z;

	for (i = 0; i < priv->chip->max_touches &&
		    n < WPI_TM_MAX_POINTS; i++) {
		if (priv->chip->parse_touch_data(touchdata, i, &x, &y, &z)) {
			points[n].id = i;
			points[n].x = x;
			points[n].y = y;
			n++;
		}
	}

	return n;
}

/* 读一帧触摸数据并上报；返回是否视为有接触 */
static bool ili210x_read_and_process(struct ili210x *priv)
{
	struct i2c_client *client = priv->client;
	u8 touchdata[ILI210X_DATA_SIZE] = { 0 };
	struct wpi_tm_point points[WPI_TM_MAX_POINTS] = { 0 };
	unsigned int count;
	int error;

	error = priv->chip->get_touch_data(client, touchdata);
	if (error) {
		dev_err(&client->dev, "Unable to get touch data: %d\n", error);
		/*
		 * I2C 偶发失败不等价于手指抬起：沿用上一次接触状态，
		 * 否则长按计时被重置，永远凑不满长按时长。
		 */
		return priv->last_contact;
	}

	count = ili210x_parse_points(priv, touchdata, points);
	priv->last_contact = count > 0;
	wpi_tm_report(&priv->tm, points, count);

	return priv->last_contact;
}

static irqreturn_t ili210x_irq(int irq, void *irq_data)
{
	struct ili210x *priv = irq_data;
	ktime_t time_next;
	s64 time_delta;
	bool keep_polling;

	do {
		time_next = ktime_add_ms(ktime_get(), ILI2XXX_POLL_PERIOD);
		keep_polling = ili210x_read_and_process(priv);

		/* 只要手指仍在屏上就持续轮询 */
		if (keep_polling) {
			time_delta = ktime_us_delta(time_next, ktime_get());
			if (time_delta > 0)
				usleep_range(time_delta, time_delta + 1000);
		}
	} while (!priv->stop && keep_polling);

	return IRQ_HANDLED;
}

/* 无中断的 DT 节点：定时器轮询兜底 */
static void ili210x_poll_work(struct work_struct *work)
{
	struct ili210x *priv = container_of(work, struct ili210x, poll_work);

	ili210x_read_and_process(priv);
}

static void ili210x_poll_timer_callback(struct timer_list *t)
{
	struct ili210x *priv = from_timer(priv, t, poll_timer);

	schedule_work(&priv->poll_work);

	if (!priv->stop)
		mod_timer(&priv->poll_timer,
			  jiffies + msecs_to_jiffies(ILI2XXX_POLL_PERIOD));
}

static void ili210x_hardware_reset(struct gpio_desc *reset_gpio)
{
	/* Reset the controller */
	gpiod_set_value_cansleep(reset_gpio, 1);
	usleep_range(12000, 15000);
	gpiod_set_value_cansleep(reset_gpio, 0);
	msleep(300);
}

static void ili210x_power_down(void *data)
{
	struct gpio_desc *reset_gpio = data;

	gpiod_set_value_cansleep(reset_gpio, 1);
}

static void ili210x_stop(void *data)
{
	struct ili210x *priv = data;

	priv->stop = true;
}

static int ili210x_i2c_probe(struct i2c_client *client,
			     const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	const struct ili2xxx_chip *chip;
	struct ili210x *priv;
	struct gpio_desc *reset_gpio;
	struct wpi_tm_config cfg = {
		.name = "ILI210x Mouse",
		.max_points = 2,	/* 解析前两个有效触点，支持双指手势 */
	};
	unsigned int max_xy;
	int error;

	dev_dbg(dev, "Probing for ILI210X I2C mouse-emulating touchscreen driver");

	chip = device_get_match_data(dev);
	if (!chip && id)
		chip = (const struct ili2xxx_chip *)id->driver_data;
	if (!chip) {
		dev_err(&client->dev, "unknown device model\n");
		return -ENODEV;
	}

	reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset_gpio))
		return PTR_ERR(reset_gpio);

	if (reset_gpio) {
		error = devm_add_action_or_reset(dev, ili210x_power_down,
						 reset_gpio);
		if (error)
			return error;

		ili210x_hardware_reset(reset_gpio);
	}

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	priv->reset_gpio = reset_gpio;
	priv->chip = chip;
	i2c_set_clientdata(client, priv);

	/* 先按芯片分辨率兜底 */
	max_xy = (chip->resolution ?: SZ_64K) - 1;
	cfg.raw_max_x = max_xy;
	cfg.raw_max_y = max_xy;

	/*
	 * IC 的满量程只对应长边（等比网格），短边原始上限更小
	 * （如 1920x1080 屏：raw_x 上限 16383，raw_y 上限仅约 9216）。
	 * 有 PANEL_INFO 的芯片读固件上报的每轴实际分辨率来缩放。
	 */
	if (chip->has_panel_info) {
		u8 rs[10] = { 0 };
		u16 resx, resy;

		if (!chip->read_reg(client, REG_PANEL_INFO, &rs, sizeof(rs))) {
			resx = le16_to_cpup((__le16 *)rs);
			resy = le16_to_cpup((__le16 *)(rs + 2));
			if (resx && resx != 0xffff &&
			    resy && resy != 0xffff) {
				cfg.raw_max_x = resx - 1;
				cfg.raw_max_y = resy - 1;
				dev_info(dev, "panel resolution %ux%u\n",
					 resx, resy);
			}
		}
	}

	/* 双击落点吸附半径(px)：DT 不写或写 0 = 关闭 */
	device_property_read_u32(dev, "wpi,double-click-snap-dist",
				 &cfg.dc_snap_dist);

	error = wpi_tm_init(&priv->tm, dev, &cfg);
	if (error) {
		dev_err(dev, "Cannot init touch mouse, err: %d\n", error);
		return error;
	}

	if (client->irq) {
		error = devm_request_threaded_irq(dev, client->irq, NULL, ili210x_irq,
					IRQF_ONESHOT, client->name, priv);
		if (error) {
			dev_err(dev, "Unable to request touchscreen IRQ, err: %d\n", error);
			return error;
		}
	} else {
		dev_info(dev, "No interrupt, falling back to timer polling\n");
		timer_setup(&priv->poll_timer, ili210x_poll_timer_callback, 0);
		INIT_WORK(&priv->poll_work, ili210x_poll_work);
		mod_timer(&priv->poll_timer,
			  jiffies + msecs_to_jiffies(ILI2XXX_POLL_PERIOD));
	}

	error = devm_add_action_or_reset(dev, ili210x_stop, priv);
	if (error)
		return error;

	return 0;
}

static const struct i2c_device_id ili210x_i2c_id[] = {
	{ "ili210x", (long)&ili210x_chip },
	{ "ili2117", (long)&ili211x_chip },
	{ "ili2120", (long)&ili212x_chip },
	{ "ili251x", (long)&ili251x_chip },
	{ }
};
MODULE_DEVICE_TABLE(i2c, ili210x_i2c_id);

static const struct of_device_id ili210x_dt_ids[] = {
	{ .compatible = "wpi,ili210x", .data = &ili210x_chip },
	{ .compatible = "wpi,ili2117", .data = &ili211x_chip },
	{ .compatible = "wpi,ili2120", .data = &ili212x_chip },
	{ .compatible = "wpi,ili251x", .data = &ili251x_chip },
	{ }
};
MODULE_DEVICE_TABLE(of, ili210x_dt_ids);

static int ili210x_i2c_remove(struct i2c_client *client)
{
	struct ili210x *priv = i2c_get_clientdata(client);

	if (!client->irq) {
		del_timer(&priv->poll_timer);
		cancel_work_sync(&priv->poll_work);
	}

	return 0;
}

static struct i2c_driver ili210x_mouse_driver = {
	.driver = {
		.name = "ili210x_mouse_i2c",
		.of_match_table = ili210x_dt_ids,
	},
	.id_table = ili210x_i2c_id,
	.probe = ili210x_i2c_probe,
	.remove = ili210x_i2c_remove,
};
module_i2c_driver(ili210x_mouse_driver);

MODULE_AUTHOR("walnutpi");
MODULE_DESCRIPTION("ILI210X I2C Touchscreen -> Mouse Gesture Driver");
MODULE_LICENSE("GPL");
