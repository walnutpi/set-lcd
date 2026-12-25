// SPDX-License-Identifier: GPL-2.0-only
/*
 * JD9366 触摸芯片 -> 鼠标事件翻译驱动
 *
 * 手势逻辑（单指点击/长按右键/双击冻结、双指滚动/缩放）统一在
 * touch_mouse.c 中实现，本驱动只负责读取芯片数据并解析出触点。
 *
 * 轮询模式（高优先级 workqueue + delayed_work），不使用 INT 中断。
 */
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "touch_mouse.h"

#define JD9366_POLL_INTERVAL_MS	15

#define JD9366_CMD_TOUCH	0x20
#define JD9366_TOUCH_LEN	80
#define JD9366_POINT_OFFSET	3
#define JD9366_POINT_SIZE	5
#define JD9366_MAX_POINTS	10

#define JD9366_CHIP_ID		0x9032

/* 调试开关：仅在有触摸的帧 dump 原始触摸数据（空闲帧不打印） */
static bool dbg_raw = false;
module_param_named(dbg_raw, dbg_raw, bool, 0644);

struct jd9366_mouse {
	struct i2c_client *client;
	struct wpi_tm tm;
	bool stop;
	bool last_contact;	/* 读数失败时沿用，防止误判手指抬起 */
	u32 max_x;
	u32 max_y;
	struct workqueue_struct *wq;
	struct delayed_work work;
};

/* 读取芯片 ID，校验是否为目标芯片 */
static int jd9366_mouse_check_chip(struct i2c_client *client)
{
	u8 cmd[] = { 0x40, 0x00, 0x80, 0x76 };
	u8 data[2];
	u16 chip_id;
	int ret;

	ret = i2c_master_send(client, cmd, sizeof(cmd));
	if (ret != sizeof(cmd))
		return ret < 0 ? ret : -EIO;

	ret = i2c_master_recv(client, data, sizeof(data));
	if (ret != sizeof(data))
		return ret < 0 ? ret : -EIO;

	chip_id = (data[1] << 8) | data[0];
	dev_info(&client->dev, "JD9366 Chip ID: 0x%04X\n", chip_id);

	if (chip_id != JD9366_CHIP_ID) {
		dev_err(&client->dev, "Invalid chip ID detected: 0x%04X\n",
			chip_id);
		return -ENODEV;
	}

	return 0;
}

/*
 * 从原始数据解析前两个槽位（槽 0、槽 1），返回有效点数。
 *
 * 数据布局（与旧版 wpi-jd9366-touch 一致）：
 *   data[0]     = 0 表示本帧无触摸
 *   data[3 + i*5 + 0] = x 高层坐标(x_area_id)
 *   data[3 + i*5 + 1] = x 低层坐标
 *   data[3 + i*5 + 2] = y 高层坐标(y_area_id)
 *   data[3 + i*5 + 3] = y 低层坐标
 *   data[3 + i*5 + 4] = 未知字段
 * area_id > 100 视为无效槽位；坐标 = area_id * 255 + 分量，并钳制到屏幕量程。
 * 公共手势层最多使用两个触点，这里只解析前两个槽位，避免槽 2~9 的
 * 残留/幽灵触点被误判为第二指。
 */
static unsigned int jd9366_mouse_parse_points(struct jd9366_mouse *priv,
					      const u8 *data,
					      struct wpi_tm_point *points)
{
	unsigned int n = 0, i;

	if (data[0] == 0)
		return 0;

	for (i = 0; i < WPI_TM_MAX_POINTS; i++) {
		const u8 *p = data + JD9366_POINT_OFFSET + i * JD9366_POINT_SIZE;
		u32 x, y;

		if (p[0] > 100 || p[2] > 100)
			continue;

		x = (u32)p[0] * 255 + p[1];
		y = (u32)p[2] * 255 + p[3];
		if (x > priv->max_x)
			x = priv->max_x;
		if (y > priv->max_y)
			y = priv->max_y;

		points[n].id = i;
		points[n].x = x;
		points[n].y = y;
		n++;
	}

	return n;
}

/* 读一帧触摸数据并喂给公共手势层；返回是否视为有接触 */
static bool jd9366_mouse_read_and_process(struct jd9366_mouse *priv)
{
	struct i2c_client *client = priv->client;
	u8 cmd[] = { JD9366_CMD_TOUCH, 0x02, 0x11, 0x20 }; /* 32 位地址倒序 */
	u8 data[JD9366_TOUCH_LEN];
	struct wpi_tm_point points[WPI_TM_MAX_POINTS] = { 0 };
	unsigned int count;
	bool contact;
	int ret;

	ret = i2c_master_send(client, cmd, sizeof(cmd));
	if (ret != sizeof(cmd)) {
		dev_err_ratelimited(&client->dev,
				    "send touch cmd failed: %d\n", ret);
		return priv->last_contact;
	}

	ret = i2c_master_recv(client, data, sizeof(data));
	if (ret != sizeof(data)) {
		dev_err_ratelimited(&client->dev,
				    "read touch data failed: %d\n", ret);
		return priv->last_contact;
	}

	/*
	 * 只在有触摸的帧 dump：空闲帧全是 ffff 填充，逐帧打印会以轮询频率
	 * 刷爆 dmesg，且无调试价值。
	 */
	count = jd9366_mouse_parse_points(priv, data, points);
	contact = count >= 1;

	if (dbg_raw && contact)
		dev_info(&client->dev, "raw: %*phN\n",
			 JD9366_POINT_OFFSET +
				 JD9366_MAX_POINTS * JD9366_POINT_SIZE,
			 data);

	priv->last_contact = contact;
	wpi_tm_report(&priv->tm, points, count);

	return contact;
}

static void jd9366_mouse_poll_work(struct work_struct *work)
{
	struct jd9366_mouse *priv =
		container_of(to_delayed_work(work), struct jd9366_mouse, work);
	unsigned long next;

	if (priv->stop)
		return;

	next = jiffies + msecs_to_jiffies(JD9366_POLL_INTERVAL_MS);
	jd9366_mouse_read_and_process(priv);

	if (priv->stop)
		return;

	/*
	 * 固定节拍：下次触发按本次起点 + 15ms 计算，把 I2C 耗时从周期中扣除，
	 * 避免“处理耗时 + 15ms”导致实际周期拉长和抖动。
	 */
	if (time_after(jiffies, next))
		queue_delayed_work(priv->wq, &priv->work, 0);
	else
		queue_delayed_work(priv->wq, &priv->work, next - jiffies);
}

static int jd9366_mouse_probe(struct i2c_client *client,
			      const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct jd9366_mouse *priv;
	struct wpi_tm_config cfg = {
		.name = "JD9366 Mouse",
		.raw_max_x = 800,
		.raw_max_y = 1280,
		.max_points = 2,
		.raw_is_input_range = true,
		.prop_override = true,
	};
	u32 max_x = 0, max_y = 0;
	u32 swap_xy = 0, inv_x = 0, inv_y = 0;
	int error;

	dev_dbg(dev, "Probing JD9366 I2C mouse-emulating touchscreen driver\n");

	error = jd9366_mouse_check_chip(client);
	if (error)
		return error;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->client = client;
	i2c_set_clientdata(client, priv);

	device_property_read_u32(dev, "touchscreen-size-x", &max_x);
	device_property_read_u32(dev, "touchscreen-size-y", &max_y);
	if (!max_x)
		max_x = cfg.raw_max_x;
	if (!max_y)
		max_y = cfg.raw_max_y;
	priv->max_x = max_x;
	priv->max_y = max_y;
	cfg.raw_max_x = max_x;
	cfg.raw_max_y = max_y;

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

	priv->wq = alloc_workqueue("wpi_jd9366_mouse_wq",
				   WQ_HIGHPRI | WQ_UNBOUND, 1);
	if (!priv->wq)
		return -ENOMEM;

	INIT_DELAYED_WORK(&priv->work, jd9366_mouse_poll_work);
	queue_delayed_work(priv->wq, &priv->work,
			   msecs_to_jiffies(JD9366_POLL_INTERVAL_MS));

	dev_info(dev, "JD9366 mouse driver ready, polling every %dms\n",
		 JD9366_POLL_INTERVAL_MS);

	return 0;
}

static int jd9366_mouse_remove(struct i2c_client *client)
{
	struct jd9366_mouse *priv = i2c_get_clientdata(client);

	priv->stop = true;
	cancel_delayed_work_sync(&priv->work);
	destroy_workqueue(priv->wq);

	return 0;
}

static const struct i2c_device_id jd9366_mouse_id[] = {
	{ "wpi-jd9366-mouse", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, jd9366_mouse_id);

static const struct of_device_id jd9366_mouse_dt_ids[] = {
	{ .compatible = "wpi-jd9366-mouse" },
	{ }
};
MODULE_DEVICE_TABLE(of, jd9366_mouse_dt_ids);

static struct i2c_driver jd9366_mouse_driver = {
	.driver = {
		.name = "wpi-jd9366-mouse",
		.of_match_table = jd9366_mouse_dt_ids,
	},
	.id_table = jd9366_mouse_id,
	.probe = jd9366_mouse_probe,
	.remove = jd9366_mouse_remove,
};
module_i2c_driver(jd9366_mouse_driver);

MODULE_AUTHOR("walnutpi");
MODULE_DESCRIPTION("JD9366 I2C Touchscreen -> Mouse Gesture Driver (polling, 2-finger scroll/pinch)");
MODULE_LICENSE("GPL");
