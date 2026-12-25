// SPDX-License-Identifier: GPL-2.0-only
/*
 * GT9xx 触摸芯片 -> 鼠标事件翻译驱动
 *
 * 手势逻辑（单指点击/长按右键/双击冻结、双指滚动/缩放）统一在
 * touch_mouse.c 中实现，本驱动只负责读取芯片数据并解析出触点。
 *
 * 纯轮询模式（timer + work），不使用 INT 中断。
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/touchscreen.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/slab.h>

#include "touch_mouse.h"

#define GT9XX_POLL_INTERVAL_MS	17	/* 17ms = 60fps */
#define GT9XX_FIRST_POLL_DELAY_MS	300

#define GT9XX_REG_COORD		0x814E	/* status + 第一个点 */
#define GT9XX_READ_LEN		12	/* status(1) + point(8) + key(1) + rsv */

/* buffer-status / touch-key / touch-count 位定义 */
#define GT9XX_BUF_STATUS	BIT(7)
#define GT9XX_HAVE_KEY		BIT(4)
#define GT9XX_TOUCH_COUNT	0x0f

/* 调试开关：dump 原始状态字节 + 坐标 */
static bool dbg_raw = false;
module_param_named(dbg_raw, dbg_raw, bool, 0644);

struct gt9xx_mouse {
	struct i2c_client *client;
	struct wpi_tm tm;
	bool stop;
	bool last_contact;	/* 读数失败时沿用，防止误判手指抬起 */
	struct timer_list poll_timer;
	struct work_struct poll_work;
};

/* 16 位大端寄存器地址 + 连续读（自实现，不依赖旧驱动的 gtp_i2c_read） */
static int gt9xx_read_reg(struct i2c_client *client, u16 reg,
			  void *buf, size_t len)
{
	struct i2c_msg msg[] = {
		{
			.addr	= client->addr,
			.flags	= 0,
			.len	= 2,
			.buf	= (u8[]){ reg >> 8, reg & 0xff },
		},
		{
			.addr	= client->addr,
			.flags	= I2C_M_RD,
			.len	= len,
			.buf	= buf,
		}
	};
	int ret = i2c_transfer(client->adapter, msg, ARRAY_SIZE(msg));

	if (ret != ARRAY_SIZE(msg)) {
		dev_err(&client->dev, "%s failed: %d\n", __func__,
			ret < 0 ? ret : -EIO);
		return ret < 0 ? ret : -EIO;
	}
	return 0;
}

static int gt9xx_write_reg(struct i2c_client *client, u16 reg, u8 val)
{
	u8 buf[3] = { reg >> 8, reg & 0xff, val };
	int ret = i2c_master_send(client, buf, sizeof(buf));

	if (ret != sizeof(buf)) {
		dev_err(&client->dev, "%s failed: %d\n", __func__,
			ret < 0 ? ret : -EIO);
		return ret < 0 ? ret : -EIO;
	}
	return 0;
}

/* 从原始数据解析前 WPI_TM_MAX_POINTS 个点；返回点数 */
static unsigned int gt9xx_parse_points(struct gt9xx_mouse *priv,
				       const u8 *data, u8 touch_num,
				       struct wpi_tm_point *points)
{
	unsigned int n = 0, i;
	const u8 *c;

	n = min_t(unsigned int, touch_num, WPI_TM_MAX_POINTS);
	for (i = 0; i < n; i++) {
		/*
		 * 注意：我们的 gt9xx_read_reg 缓冲区没有旧驱动 gtp_i2c_read
		 * 的 2 字节地址前缀，data[0]=status，第 i 个点从 data[1+i*8] 起
		 * （旧驱动的 [3+i*8] 是含地址前缀的索引，不能照抄）。
		 */
		c = data + 1 + i * 8;
		points[i].id = c[0];
		points[i].x = c[1] | (c[2] << 8);
		points[i].y = c[3] | (c[4] << 8);
		dev_dbg(&priv->client->dev,
			"point[%u] id=%u x=%u y=%u\n",
			i, points[i].id, points[i].x, points[i].y);
	}
	return n;
}

/* 读一帧触摸数据并喂给公共手势层；返回是否视为有接触 */
static bool gt9xx_read_and_process(struct gt9xx_mouse *priv)
{
	struct i2c_client *client = priv->client;
	u8 data[2 + 8 * WPI_TM_MAX_POINTS] = { 0 };
	u8 tail[8 * WPI_TM_MAX_POINTS] = { 0 };
	struct wpi_tm_point points[WPI_TM_MAX_POINTS] = { 0 };
	unsigned int count = 0;
	bool contact;
	u8 status;
	int error;

	error = gt9xx_read_reg(client, GT9XX_REG_COORD, data, GT9XX_READ_LEN);
	if (error) {
		/*
		 * I2C 偶发失败不等价于手指抬起：沿用上一次接触状态，
		 * 否则长按计时被重置，永远凑不满长按时长。
		 */
		return priv->last_contact;
	}

	status = data[0];

	/* buffer-status 未置位：数据未就绪，视为无变化 */
	if (!(status & GT9XX_BUF_STATUS))
		return priv->last_contact;

	if (dbg_raw)
		dev_info(&client->dev,
			 "0x814E=0x%02X raw[%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X]\n",
			 status, data[1], data[2], data[3], data[4],
			 data[5], data[6], data[7], data[8], data[9], data[10]);

	/* 触摸键 / pen 按本帧无手指处理 */
	if (!(status & GT9XX_HAVE_KEY)) {
		u8 touch_num = status & GT9XX_TOUCH_COUNT;

		if (touch_num > 1) {
			/* 多指补读：第 2 个点在 0x814E+9（+1 status +8 首点）；
			 * 只缓存 WPI_TM_MAX_POINTS 个点，多余指不读 */
			unsigned int extra =
				min_t(u8, touch_num, WPI_TM_MAX_POINTS) - 1;

			error = gt9xx_read_reg(client,
					       GT9XX_REG_COORD + 9,
					       tail, 8 * extra);
			if (error) {
				/*
				 * 补读失败不等价于手指抬起：清 buffer 后沿用
				 * 上次接触状态，否则双指手势会被凭空打断。
				 */
				dev_err(&client->dev,
					"read extra points failed\n");
				gt9xx_write_reg(client, GT9XX_REG_COORD, 0);
				return priv->last_contact;
			}
			memcpy(&data[9], tail, 8 * extra);
		}

		count = gt9xx_parse_points(priv, data, touch_num, points);
	}

	/* 清 buffer，IC 才会更新下一帧数据 */
	error = gt9xx_write_reg(client, GT9XX_REG_COORD, 0);
	if (error)
		dev_err(&client->dev, "clear buffer failed: %d\n", error);

	contact = count >= 1;
	priv->last_contact = contact;
	wpi_tm_report(&priv->tm, points, count);

	return contact;
}

/* 无中断：timer + work 周期轮询 */
static void gt9xx_poll_work(struct work_struct *work)
{
	struct gt9xx_mouse *priv = container_of(work, struct gt9xx_mouse,
						poll_work);

	gt9xx_read_and_process(priv);
}

static void gt9xx_poll_timer_callback(struct timer_list *t)
{
	struct gt9xx_mouse *priv = from_timer(priv, t, poll_timer);

	schedule_work(&priv->poll_work);

	if (!priv->stop)
		mod_timer(&priv->poll_timer,
			  jiffies + msecs_to_jiffies(GT9XX_POLL_INTERVAL_MS));
}

static void gt9xx_hardware_reset(struct gpio_desc *reset_gpio)
{
	gpiod_set_value_cansleep(reset_gpio, 1);
	usleep_range(12000, 15000);
	gpiod_set_value_cansleep(reset_gpio, 0);
	msleep(300);
}

static void gt9xx_power_down(void *data)
{
	struct gpio_desc *reset_gpio = data;

	gpiod_set_value_cansleep(reset_gpio, 1);
}

static void gt9xx_stop(void *data)
{
	struct gt9xx_mouse *priv = data;

	priv->stop = true;
}

static int gt9xx_mouse_probe(struct i2c_client *client,
			     const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct gt9xx_mouse *priv;
	struct gpio_desc *reset_gpio;
	struct wpi_tm_config cfg = {
		.name = "GT9xx Mouse",
		.raw_max_x = 1023,
		.raw_max_y = 1023,
		.max_points = 2,
		.raw_is_input_range = true,
		.prop_override = true,
	};
	unsigned int swap_xy = 0, inv_x = 0, inv_y = 0;
	int error;

	dev_dbg(dev, "Probing GT9xx I2C mouse-emulating touchscreen driver");

	reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(reset_gpio))
		return PTR_ERR(reset_gpio);

	if (reset_gpio) {
		error = devm_add_action_or_reset(dev, gt9xx_power_down,
						 reset_gpio);
		if (error)
			return error;

		gt9xx_hardware_reset(reset_gpio);
	}

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	i2c_set_clientdata(client, priv);

	/*
	 * 方向属性按值语义解析：存在且非 0 才生效，<0> 或缺省均不生效。
	 * 公共层默认走标准 touchscreen_parse_properties（存在即生效），
	 * 这里用 prop_override 覆盖方向标志，同时保留 DT
	 * touchscreen-size-x/y 对 ABS 量程的影响。
	 */
	device_property_read_u32(dev, "touchscreen-swap-x-y", &swap_xy);
	device_property_read_u32(dev, "touchscreen-invert-x", &inv_x);
	device_property_read_u32(dev, "touchscreen-invert-y", &inv_y);
	if (swap_xy)
		cfg.prop.swap_x_y = true;
	if (inv_x)
		cfg.prop.invert_x = true;
	if (inv_y)
		cfg.prop.invert_y = true;
	if (swap_xy || inv_x || inv_y)
		dev_info(dev, "transform: swap=%u invert_x=%u invert_y=%u\n",
			 swap_xy, inv_x, inv_y);

	/* 双击落点吸附半径(px)：DT 不写或写 0 = 关闭 */
	device_property_read_u32(dev, "wpi,double-click-snap-dist",
				 &cfg.dc_snap_dist);

	error = wpi_tm_init(&priv->tm, dev, &cfg);
	if (error) {
		dev_err(dev, "Cannot init touch mouse, err: %d\n", error);
		return error;
	}

	timer_setup(&priv->poll_timer, gt9xx_poll_timer_callback, 0);
	INIT_WORK(&priv->poll_work, gt9xx_poll_work);
	mod_timer(&priv->poll_timer,
		  jiffies + msecs_to_jiffies(GT9XX_FIRST_POLL_DELAY_MS));

	error = devm_add_action_or_reset(dev, gt9xx_stop, priv);
	if (error)
		return error;

	dev_info(dev, "GT9xx mouse driver ready, polling every %dms\n",
		 GT9XX_POLL_INTERVAL_MS);

	return 0;
}

static int gt9xx_mouse_remove(struct i2c_client *client)
{
	struct gt9xx_mouse *priv = i2c_get_clientdata(client);

	del_timer(&priv->poll_timer);
	cancel_work_sync(&priv->poll_work);

	return 0;
}

static const struct i2c_device_id gt9xx_mouse_id[] = {
	{ "wpi-gt9xx-mouse", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, gt9xx_mouse_id);

static const struct of_device_id gt9xx_mouse_dt_ids[] = {
	{ .compatible = "goodix,wpi-gt9xx-mouse" },
	{ }
};
MODULE_DEVICE_TABLE(of, gt9xx_mouse_dt_ids);

static struct i2c_driver gt9xx_mouse_driver = {
	.driver = {
		.name = "wpi-gt9xx-mouse",
		.of_match_table = gt9xx_mouse_dt_ids,
	},
	.id_table = gt9xx_mouse_id,
	.probe = gt9xx_mouse_probe,
	.remove = gt9xx_mouse_remove,
};
module_i2c_driver(gt9xx_mouse_driver);

MODULE_AUTHOR("walnutpi");
MODULE_DESCRIPTION("GT9xx I2C Touchscreen -> Mouse Gesture Driver (polling, 2-finger scroll/pinch)");
MODULE_LICENSE("GPL");
