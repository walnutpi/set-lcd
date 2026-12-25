/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * 通用触摸芯片 -> 鼠标手势公共层
 *
 * 把触摸板模拟成绝对坐标鼠标，统一提供单指/双指手势。
 *
 * ====================== 行为时间线（宏对应阶段） ======================
 * 所有可调时长/距离参数都直接标在对应阶段里，修改下方对应宏即可。
 *
 * 一、单指（从空闲开始）：
 *
 *   落指
 *    │  立即上报坐标移动光标（不发任何按键）；判定期内不再跟随移动
 *    │  判定期 [WPI_TM_POINTER_WAIT_MS]：不发按键，只等待第二指
 *    ├─ 窗口内第2指落下 ──────────────> 双指手势（全程不发左键）
 *    ├─ 窗口内松手 ───────────────────> 左键按下，进入 CLICK_HELD
 *    │      保持 [WPI_TM_CLICK_HOLD_MS] → 松左键（单击，保证按下/抬起分离）
 *    └─ 超时仍单指 ───────────────────> 发左键按下，进入 LEFT_HELD
 *
 *   LEFT_HELD（左键已按下）：
 *    │  位移 <= [WPI_TM_MOVE_TOL_PX]：死区，光标钉在按下点，不取消长按
 *    │  位移 >  [WPI_TM_MOVE_TOL_PX]：进入拖动，光标跟手
 *    ├─ 松手（未拖动） ───────────────> 左键抬起（单击），记录双击落点
 *    ├─ 松手（拖动中） ───────────────> 左键抬起
 *    └─ 左键按下后持续 [WPI_TM_LONGPRESS_MS] 且未拖动
 *          ──────────────────────────> 松左键，进入 RIGHT_DELAY
 *          等 [WPI_TM_RIGHT_DELAY_MS] ─> 按右键，进入 RIGHT_HELD
 *          保持 [WPI_TM_RIGHT_HOLD_MS] -> 松右键（固定右键脉冲）
 *          （副作用：松左键可能在部分控件上触发一次左键点击）
 *
 *   CLICK_HELD（单击短脉冲期间）：忽略坐标移动和额外手指；脉冲结束：
 *       还有手指按着 -> CONSUMED（忽略到全部抬起）；已抬起 -> IDLE。
 *   RIGHT_DELAY / RIGHT_HELD（右键脉冲期间）：忽略坐标移动和额外手指；
 *   手指在此期间抬起也照完整个脉冲，脉冲结束：
 *       还有手指按着 -> CONSUMED（忽略到全部抬起）；已抬起 -> IDLE。
 *   单指模式之后出现的额外手指一律忽略（按 track id 继续跟踪第一指，
 *   第一指先抬起则结束手势，残余手指忽略到全部抬起）。
 *
 *   双击落点吸附（默认关闭，DT 属性 wpi,double-click-snap-dist 使能）：
 *   上次左键点击后 [WPI_TM_DC_WINDOW_MS] 内、吸附半径范围内的下一次落指
 *   沿用上次点击坐标，保证两次点击落点完全一致。
 *
 * 二、双指（落指判定期内出现第 2 指时进入，进入前从未发过左键）：
 *   双指手势期间不移动光标（光标停在第一指落点）。
 *
 *   进入 ── [WPI_TM_TWO_SETTLE_MS] 观测期 ──> 判定期
 *   判定期：从判定期结束点累计净运动，达到 [WPI_TM_TF_DECIDE_PX] 才锁定动作；
 *           期间位移只作证据不输出。
 *           间距变化占优 ([WPI_TM_TF_ZOOM_NUM]/[WPI_TM_TF_ZOOM_DEN] * pan)
 *               -> 缩放（Ctrl+REL_WHEEL）
 *           否则按质心位移轴向 ([WPI_TM_TF_AXIS_NUM]/[WPI_TM_TF_AXIS_DEN])
 *               -> 垂直滚动 / 水平滚动
 *   执行期：按输出锚点累计，每 [WPI_TM_SCROLL_STEP_PX] /
 *           [WPI_TM_HSCROLL_STEP_PX] / [WPI_TM_PINCH_STEP_PX] 发一格滚轮；
 *           单帧最多 [WPI_TM_TF_MAX_STEPS_PER_FRAME] 格防止爆发；
 *           停顿超过 [WPI_TM_TF_IDLE_MS] 后再次运动 -> 放弃旧动作重新判定；
 *           单帧位移超过 jump_px（屏幕长边/[WPI_TM_TF_JUMP_DIV]，最小
 *           [WPI_TM_TF_JUMP_MIN_PX]）视为换指/异常，重置判定基准回到判定期；
 *           缩放期间 Ctrl 由 [WPI_TM_ZOOM_CTRL_IDLE_MS] 兜底自动释放。
 *           任一指抬起 -> 结束手势组，残余手指忽略到全部抬起。
 *
 * 驱动使用方式：
 *   1) probe 中填好 struct wpi_tm_config（量程、input 名称、是否双指等）；
 *   2) wpi_tm_init() 一次完成 input_dev 创建/注册与状态、定时器初始化；
 *   3) 每次读到一帧触摸数据就调用 wpi_tm_report() 传入本次触点。
 */
#ifndef _WPI_TOUCH_MOUSE_H
#define _WPI_TOUCH_MOUSE_H

#include <linux/device.h>
#include <linux/input.h>
#include <linux/input/touchscreen.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/types.h>

/* 手势引擎最多使用两个触点 */
#define WPI_TM_MAX_POINTS		2

/*
 * input 设备名统一约定：最终注册名为 "wpi-touch-mouse-<芯片名>"，
 * 用户态（如 bin/lcd-auto-rotation）按该前缀发现走本公共层的触摸设备，
 * 与具体芯片/屏幕无关；芯片名由各驱动的 cfg->name 提供（建议小写短名）。
 */
#define WPI_TM_NAME_PREFIX	"wpi-touch-mouse-"
#define WPI_TM_NAME_DEFAULT	"wpi-touch-mouse"

/* ------------------------- 单指时序 ------------------------- */
#define WPI_TM_POINTER_WAIT_MS		100	/* 落指判定期：等待第二指 */
#define WPI_TM_LONGPRESS_MS		1000	/* 左键按下后按住不动切右键 */
#define WPI_TM_CLICK_HOLD_MS		30	/* 判定期内松手单击：左键按下保持时长 */
#define WPI_TM_RIGHT_DELAY_MS		50	/* 松左键后到按右键的间隔 */
#define WPI_TM_RIGHT_HOLD_MS		50	/* 右键按下到松开的保持时间 */

/* ------------------------- 单指距离 ------------------------- */
#define WPI_TM_MOVE_TOL_PX		12	/* 死区：拖动/长按取消阈值(px) */
#define WPI_TM_DC_WINDOW_MS		200	/* 双击落点吸附时间窗 */
/* 吸附半径由 DT 属性 wpi,double-click-snap-dist 指定，不写或 0 = 关闭 */

/* ------------------------- 双指时序 ------------------------- */
#define WPI_TM_TWO_SETTLE_MS		100	/* 双指观测期（吸收落指抖动） */
#define WPI_TM_TF_DECIDE_PX		20	/* 锁定动作所需最小净运动(px) */
#define WPI_TM_TF_IDLE_MS		150	/* 停顿后重新判定动作的间隔 */
#define WPI_TM_ZOOM_CTRL_IDLE_MS	200	/* 缩放停顿自动释放 Ctrl */

/*
 * 双指动作判定（屏幕像素量纲）：
 *   zoom >= ZOOM_NUM/ZOOM_DEN * pan -> 缩放，
 *   否则按质心位移轴向：|dy| >= AXIS_NUM/AXIS_DEN * |dx| -> 垂直，否则水平。
 */
#define WPI_TM_TF_ZOOM_NUM		6
#define WPI_TM_TF_ZOOM_DEN		5
#define WPI_TM_TF_AXIS_NUM		6
#define WPI_TM_TF_AXIS_DEN		5

/* ------------------------- 双指输出/保护 ------------------------- */
#define WPI_TM_SCROLL_STEP_PX		30	/* 垂直滚动每格像素 */
#define WPI_TM_HSCROLL_STEP_PX		30	/* 水平滚动每格像素 */
#define WPI_TM_PINCH_STEP_PX		40	/* 缩放每步像素 */
#define WPI_TM_TF_MAX_STEPS_PER_FRAME	3	/* 单帧最多输出步数 */
#define WPI_TM_TF_JUMP_DIV		5	/* 跳变阈值 = 屏幕长边 / DIV */
#define WPI_TM_TF_JUMP_MIN_PX		120	/* 跳变阈值下限(px) */

struct wpi_tm_point {
	u8 id;		/* 芯片 track id；单指可填 0 */
	u16 x, y;	/* 原始坐标 */
};

/* 屏幕像素坐标（双指手势内部统一在此量纲下运算） */
struct wpi_tm_spoint {
	unsigned int x, y;
};

struct wpi_tm_config {
	const char *name;	/* input_dev 名称；注册时自动加 WPI_TM_NAME_PREFIX 前缀 */
	u8 bustype;		/* 0 默认 BUS_I2C */
	u32 raw_max_x;		/* 必填：芯片原始坐标量程上限 */
	u32 raw_max_y;
	u8 max_points;		/* 0/1=单指芯片；2=支持双指手势 */
	/*
	 * 某些芯片（如 gt9xx）上报坐标本身已经与 DT 的
	 * touchscreen-size-x/y 同一量程，此时设为 true：
	 * 解析完 DT 后以 input 绝对量程作为原始量程，不额外缩放。
	 */
	bool raw_is_input_range;
	/*
	 * true 时使用下面 prop 中的 swap/invert 标志覆盖内核
	 * touchscreen_parse_properties() 的解析结果（用于值语义 DT）。
	 */
	bool prop_override;
	struct touchscreen_properties prop;
	/*
	 * 双击落点吸附半径(px)：上次单击后该范围内的下一次落指沿用上次
	 * 点击坐标。0（或 DT 未写 wpi,double-click-snap-dist）时关闭该功能。
	 */
	u32 dc_snap_dist;
};

enum wpi_tm_state {
	WPI_TM_IDLE = 0,	/* 无手指 */
	WPI_TM_PENDING,		/* 单指落指判定期，等待第二指 */
	WPI_TM_CLICK_HELD,	/* 判定期内松手后的左键短脉冲 */
	WPI_TM_LEFT_HELD,	/* 左键按住中（可拖动/可切右键） */
	WPI_TM_RIGHT_DELAY,	/* 已松左键，等待按右键 */
	WPI_TM_RIGHT_HELD,	/* 右键按下保持中，等待到点松开 */
	WPI_TM_TWO_FINGER,	/* 双指手势进行中 */
	WPI_TM_CONSUMED,	/* 手势已消费，忽略残余手指直到全部抬起 */
};

/* 双指手势阶段 */
enum wpi_tm_tf_phase {
	WPI_TM_TF_DECIDE = 0,	/* 观测/判定期：累计证据，待锁定动作 */
	WPI_TM_TF_ACTIVE,	/* 执行期：动作已锁定，按锚点输出 */
};

/* 双指手势动作 */
enum wpi_tm_tf_action {
	WPI_TM_TF_NONE = 0,
	WPI_TM_TF_ZOOM,		/* 间距变化 -> Ctrl+REL_WHEEL */
	WPI_TM_TF_VSCROLL,	/* 质心上下移动 -> REL_WHEEL */
	WPI_TM_TF_HSCROLL,	/* 质心左右移动 -> REL_HWHEEL */
};

/* 公共层内部状态，驱动只嵌入不直接访问 */
struct wpi_tm {
	struct device *dev;
	struct input_dev *input;
	spinlock_t lock;
	struct timer_list state_timer;	/* 判定期超时/长按切右键 */
	struct timer_list zoom_ctrl_timer;	/* 缩放停顿自动释放 Ctrl */

	u32 raw_max_x, raw_max_y;
	u32 abs_max_x, abs_max_y;
	u8 max_points;
	struct touchscreen_properties prop;

	enum wpi_tm_state state;
	bool contact;			/* 最近一帧是否有手指 */
	unsigned long down_jiffies;	/* 手指落下的时刻 */
	bool moved;			/* 距按下起点已超死区 */
	unsigned int down_sx, down_sy;	/* 按下起点的屏幕像素坐标 */
	unsigned int sent_sx, sent_sy;	/* 上次上报的屏幕像素坐标 */
	unsigned int last_sx, last_sy;	/* 本帧单指最新屏幕像素坐标 */
	u8 one_id;			/* 单指手势跟踪的 track id */
	bool one_multi;			/* 单指期间见过被忽略的额外手指 */

	/*
	 * 双指手势（全部为屏幕像素量纲）：
	 *   prev*    上一帧两点，用于点序配对与跳变检查
	 *   judge*   判定基准点，净运动相对它计算（观测期每帧刷新）
	 *   out_*    执行期输出锚点，每发一步推进一个 step
	 */
	enum wpi_tm_tf_phase tf_phase;
	enum wpi_tm_tf_action tf_action;
	struct wpi_tm_spoint tf_prev0, tf_prev1;
	struct wpi_tm_spoint tf_judge0, tf_judge1;
	long tf_out_d;			/* 间距输出锚点(px) */
	long tf_out_cx, tf_out_cy;	/* 质心输出锚点(px) */
	unsigned long tf_enter_jiffies;	/* 进入双指态/阶段切换参考时刻 */
	unsigned long tf_frame_jiffies;	/* 上一帧时刻，用于停顿重判 */
	u32 tf_jump_px;			/* 单帧跳变阈值(px) */
	bool zoom_ctrl_down;		/* 缩放期间已按下 KEY_LEFTCTRL */

	/* 双击落点吸附（半径由 DT wpi,double-click-snap-dist 指定，0=关闭） */
	bool dc_valid;
	unsigned long dc_up_jiffies;
	unsigned int dc_sx, dc_sy;
	u32 dc_snap_dist;
};

int wpi_tm_init(struct wpi_tm *tm, struct device *dev,
		const struct wpi_tm_config *cfg);

/*
 * 喂入一帧触摸数据（count=0 表示本帧无手指/抬起）。
 * 返回本帧是否视为有接触（count >= 1）。
 * 触摸芯片读数失败时驱动不要调用本函数，自行沿用上次返回值即可。
 */
bool wpi_tm_report(struct wpi_tm *tm, const struct wpi_tm_point *points,
		   unsigned int count);

#endif /* _WPI_TOUCH_MOUSE_H */
