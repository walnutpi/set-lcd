// SPDX-License-Identifier: GPL-2.0-only
/*
 * 通用触摸芯片 -> 鼠标手势公共层实现
 *
 * 参数与行为时间线见 touch_mouse.h 顶部说明。
 */
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/slab.h>

#include "touch_mouse.h"

static long wpi_tm_abs(long v)
{
	return v < 0 ? -v : v;
}

/* 原始触摸坐标 -> 屏幕像素坐标（DT 旋转/镜像 + 逐轴缩放） */
static void wpi_tm_to_screen(const struct wpi_tm *tm,
			     unsigned int raw_x, unsigned int raw_y,
			     unsigned int *sx, unsigned int *sy)
{
	const struct touchscreen_properties *prop = &tm->prop;

	/* 与内核 touchscreen_report_pos 同序：先交换轴，再按原始量程翻转 */
	if (prop->swap_x_y)
		swap(raw_x, raw_y);
	if (prop->invert_x)
		raw_x = tm->raw_max_x - raw_x;
	if (prop->invert_y)
		raw_y = tm->raw_max_y - raw_y;

	*sx = (u64)raw_x * tm->abs_max_x / tm->raw_max_x;
	*sy = (u64)raw_y * tm->abs_max_y / tm->raw_max_y;
}

/* 上报按键事件，附带当前已记录的绝对坐标 */
static void wpi_tm_report_key(struct wpi_tm *tm, unsigned int code,
			      bool pressed)
{
	input_report_abs(tm->input, ABS_X, tm->sent_sx);
	input_report_abs(tm->input, ABS_Y, tm->sent_sy);
	input_report_key(tm->input, code, pressed ? 1 : 0);
	input_sync(tm->input);
}

/* 上报鼠标光标位置 */
static void wpi_tm_report_move(struct wpi_tm *tm, unsigned int sx,
			       unsigned int sy)
{
	input_report_abs(tm->input, ABS_X, sx);
	input_report_abs(tm->input, ABS_Y, sy);
	input_sync(tm->input);
	tm->sent_sx = sx;
	tm->sent_sy = sy;
}

/* 发一步垂直滚动：delta>0 向下滚，delta<0 向上滚 */
static void wpi_tm_scroll_step(struct wpi_tm *tm, int delta)
{
	input_report_rel(tm->input, REL_WHEEL, delta);
	input_sync(tm->input);
}

/* 发一步水平滚动：delta>0 向右滚，delta<0 向左滚 */
static void wpi_tm_hscroll_step(struct wpi_tm *tm, int delta)
{
	input_report_rel(tm->input, REL_HWHEEL, delta);
	input_sync(tm->input);
}

/* 发一步缩放：delta>0 放大（滚轮上），delta<0 缩小（滚轮下）；Ctrl 由手势层保持 */
static void wpi_tm_pinch_step(struct wpi_tm *tm, int delta)
{
	input_report_rel(tm->input, REL_WHEEL, delta);
	input_sync(tm->input);
}

/*
 * 缩放期间 Ctrl 修饰键保持：按下/释放都单独占一个 SYN 帧，不与滚轮同帧，
 * 避免 X11/Chromium 按帧合并时滚轮事件拿不到修饰状态。调用方持 tm->lock。
 */
static void wpi_tm_zoom_ctrl_press(struct wpi_tm *tm)
{
	if (!tm->zoom_ctrl_down) {
		tm->zoom_ctrl_down = true;
		input_report_key(tm->input, KEY_LEFTCTRL, 1);
		input_sync(tm->input);
	}
	mod_timer(&tm->zoom_ctrl_timer,
		  jiffies + msecs_to_jiffies(WPI_TM_ZOOM_CTRL_IDLE_MS));
}

static void wpi_tm_zoom_ctrl_release(struct wpi_tm *tm)
{
	if (!tm->zoom_ctrl_down)
		return;
	tm->zoom_ctrl_down = false;
	del_timer(&tm->zoom_ctrl_timer);
	input_report_key(tm->input, KEY_LEFTCTRL, 0);
	input_sync(tm->input);
}

/* 缩放停顿超时兜底：无新帧时自动释放 Ctrl，防止修饰键卡住 */
static void wpi_tm_zoom_ctrl_timer(struct timer_list *t)
{
	struct wpi_tm *tm = from_timer(tm, t, zoom_ctrl_timer);
	unsigned long flags;

	spin_lock_irqsave(&tm->lock, flags);
	if (tm->zoom_ctrl_down) {
		tm->zoom_ctrl_down = false;
		input_report_key(tm->input, KEY_LEFTCTRL, 0);
		input_sync(tm->input);
	}
	spin_unlock_irqrestore(&tm->lock, flags);
}

/* 屏幕像素下两点间距平方（仅用于开方/比较，不追求亚像素精度） */
static unsigned long wpi_tm_sdist2(const struct wpi_tm_spoint *a,
				   const struct wpi_tm_spoint *b)
{
	long dx = (long)a->x - (long)b->x;
	long dy = (long)a->y - (long)b->y;

	return (unsigned long)(dx * dx + dy * dy);
}

/* 两点间距（px） */
static long wpi_tm_sdist(const struct wpi_tm_spoint *a,
			 const struct wpi_tm_spoint *b)
{
	return int_sqrt(wpi_tm_sdist2(a, b));
}

/* 两点质心（px，整数除法足够） */
static long wpi_tm_scent_x(const struct wpi_tm_spoint *a,
			   const struct wpi_tm_spoint *b)
{
	return ((long)a->x + (long)b->x) / 2;
}

static long wpi_tm_scent_y(const struct wpi_tm_spoint *a,
			   const struct wpi_tm_spoint *b)
{
	return ((long)a->y + (long)b->y) / 2;
}

/* 按 track id 在本帧触点中找手指，找不到返回 NULL */
static const struct wpi_tm_point *
wpi_tm_find_point(const struct wpi_tm_point *points, unsigned int count,
		  u8 id)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		if (points[i].id == id)
			return &points[i];

	return NULL;
}

/*
 * 动作判定：zoom/pan/jcx/jcy 均为相对判定基准的净量（px）。
 * 间距变化占优（zoom >= 1.2*pan）-> 缩放；否则按质心位移轴向切
 * 垂直/水平滚动。
 */
static enum wpi_tm_tf_action wpi_tm_tf_classify(long zoom, long pan,
						long jcx, long jcy)
{
	if (zoom * WPI_TM_TF_ZOOM_DEN >= pan * WPI_TM_TF_ZOOM_NUM)
		return WPI_TM_TF_ZOOM;
	if (wpi_tm_abs(jcy) * WPI_TM_TF_AXIS_DEN >=
	    wpi_tm_abs(jcx) * WPI_TM_TF_AXIS_NUM)
		return WPI_TM_TF_VSCROLL;
	return WPI_TM_TF_HSCROLL;
}

/* 重置判定基准到当前两点（判定期起点 / 跳变恢复用） */
static void wpi_tm_tf_reset_judge(struct wpi_tm *tm,
				  const struct wpi_tm_spoint *s0,
				  const struct wpi_tm_spoint *s1)
{
	/* 离开缩放/跳变恢复时先释放可能按住的 Ctrl */
	wpi_tm_zoom_ctrl_release(tm);
	tm->tf_judge0 = *s0;
	tm->tf_judge1 = *s1;
	tm->tf_phase = WPI_TM_TF_DECIDE;
	tm->tf_action = WPI_TM_TF_NONE;
}

/* 进入双指态：记首帧两点并开始观测期 */
static void wpi_tm_tf_begin(struct wpi_tm *tm,
			    const struct wpi_tm_point *points)
{
	wpi_tm_to_screen(tm, points[0].x, points[0].y,
			 &tm->tf_prev0.x, &tm->tf_prev0.y);
	wpi_tm_to_screen(tm, points[1].x, points[1].y,
			 &tm->tf_prev1.x, &tm->tf_prev1.y);

	wpi_tm_tf_reset_judge(tm, &tm->tf_prev0, &tm->tf_prev1);
	tm->tf_enter_jiffies = jiffies;
	tm->tf_frame_jiffies = jiffies;
	tm->tf_out_d = 0;
	tm->tf_out_cx = 0;
	tm->tf_out_cy = 0;
	tm->dc_valid = false;
}

/* 双指点序配对：按与上一帧的最近邻回退，容忍 id 变化/换指 */
static void wpi_tm_tf_pair(struct wpi_tm *tm,
			   const struct wpi_tm_point *points,
			   struct wpi_tm_spoint *s0,
			   struct wpi_tm_spoint *s1)
{
	struct wpi_tm_spoint c0, c1;
	unsigned long keep, cross;
	bool swapped;

	wpi_tm_to_screen(tm, points[0].x, points[0].y, &c0.x, &c0.y);
	wpi_tm_to_screen(tm, points[1].x, points[1].y, &c1.x, &c1.y);

	keep = wpi_tm_sdist2(&c0, &tm->tf_prev0) +
	       wpi_tm_sdist2(&c1, &tm->tf_prev1);
	cross = wpi_tm_sdist2(&c0, &tm->tf_prev1) +
		wpi_tm_sdist2(&c1, &tm->tf_prev0);
	swapped = cross < keep;

	*s0 = swapped ? c1 : c0;
	*s1 = swapped ? c0 : c1;
}

/*
 * 执行期输出：按当前动作从锚点累计并逐步发出，单帧步数有上限。
 * 返回本帧实际发出的步数。
 */
static int wpi_tm_tf_emit(struct wpi_tm *tm, enum wpi_tm_tf_action action,
			  long d, long cx, long cy)
{
	long acc;
	int n = 0, sign;

	switch (action) {
	case WPI_TM_TF_ZOOM:
		acc = d - tm->tf_out_d;
		while (wpi_tm_abs(acc) >= WPI_TM_PINCH_STEP_PX &&
		       n < WPI_TM_TF_MAX_STEPS_PER_FRAME) {
			sign = acc > 0 ? 1 : -1;
			/* 两指远离 -> 放大（滚轮 +1）；靠近 -> 缩小(-1) */
			wpi_tm_pinch_step(tm, sign);
			tm->tf_out_d += sign * WPI_TM_PINCH_STEP_PX;
			acc = d - tm->tf_out_d;
			n++;
		}
		if (n >= WPI_TM_TF_MAX_STEPS_PER_FRAME)
			tm->tf_out_d = d;	/* 丢弃超限余量，防爆发 */
		break;

	case WPI_TM_TF_VSCROLL:
		acc = cy - tm->tf_out_cy;
		while (wpi_tm_abs(acc) >= WPI_TM_SCROLL_STEP_PX &&
		       n < WPI_TM_TF_MAX_STEPS_PER_FRAME) {
			sign = acc > 0 ? 1 : -1;
			/* 手指下滑 -> 内容上滚 -> 滚轮向下(+1) */
			wpi_tm_scroll_step(tm, sign);
			tm->tf_out_cy += sign * WPI_TM_SCROLL_STEP_PX;
			acc = cy - tm->tf_out_cy;
			n++;
		}
		if (n >= WPI_TM_TF_MAX_STEPS_PER_FRAME)
			tm->tf_out_cy = cy;
		break;

	case WPI_TM_TF_HSCROLL:
		acc = cx - tm->tf_out_cx;
		while (wpi_tm_abs(acc) >= WPI_TM_HSCROLL_STEP_PX &&
		       n < WPI_TM_TF_MAX_STEPS_PER_FRAME) {
			sign = acc > 0 ? 1 : -1;
			/* 手指右移 -> 内容左移 -> 水平滚轮向左(-1) */
			wpi_tm_hscroll_step(tm, -sign);
			tm->tf_out_cx += sign * WPI_TM_HSCROLL_STEP_PX;
			acc = cx - tm->tf_out_cx;
			n++;
		}
		if (n >= WPI_TM_TF_MAX_STEPS_PER_FRAME)
			tm->tf_out_cx = cx;
		break;

	default:
		break;
	}

	return n;
}

/*
 * 双指手势每帧处理（两点均在屏上，screen 坐标）：
 *
 *   观测期（DECIDE 前 TWO_SETTLE_MS）：只刷新判定基准点；
 *   判定期 DECIDE：相对判定基准累计净运动，达到 TF_DECIDE_PX 后一次性
 *                  按 zoom/pan 与质心轴向锁定动作，并把输出锚点归到
 *                  当前位置（判定期位移作为证据不吐出）；
 *   执行期 ACTIVE：按锚点累计输出，抖动在锚点段内抵消；两帧间隔超过
 *                  TF_IDLE_MS 说明手指停顿后重新运动，回到判定期重新
 *                  判动作（从上一帧起算，支持同一手势内换动作且无需抬手）。
 *   单帧位移超过 tf_jump_px 视为换指/坐标异常：重置基准回判定期，
 *   既不让旧动作灌出爆发事件，也不因此丢弃整个手势。
 */
static void wpi_tm_tf_frame(struct wpi_tm *tm,
			    const struct wpi_tm_point *points)
{
	struct wpi_tm_spoint s0, s1, old0, old1;
	unsigned long jump2 = (unsigned long)tm->tf_jump_px * tm->tf_jump_px;
	bool idle_gap;
	long d, cx, cy;

	old0 = tm->tf_prev0;
	old1 = tm->tf_prev1;
	wpi_tm_tf_pair(tm, points, &s0, &s1);
	tm->tf_prev0 = s0;
	tm->tf_prev1 = s1;

	if (wpi_tm_sdist2(&s0, &old0) > jump2 ||
	    wpi_tm_sdist2(&s1, &old1) > jump2) {
		wpi_tm_tf_reset_judge(tm, &s0, &s1);
		tm->tf_frame_jiffies = jiffies;
		return;
	}

	idle_gap = time_after(jiffies, tm->tf_frame_jiffies +
			      msecs_to_jiffies(WPI_TM_TF_IDLE_MS));
	tm->tf_frame_jiffies = jiffies;

	/* 观测期：每帧把判定基准刷新到当前两点 */
	if (tm->tf_phase == WPI_TM_TF_DECIDE &&
	    time_before(jiffies, tm->tf_enter_jiffies +
			msecs_to_jiffies(WPI_TM_TWO_SETTLE_MS))) {
		tm->tf_judge0 = s0;
		tm->tf_judge1 = s1;
		return;
	}

	cx = wpi_tm_scent_x(&s0, &s1);
	cy = wpi_tm_scent_y(&s0, &s1);
	d = wpi_tm_sdist(&s0, &s1);

	/* 停顿后重新运动：放弃旧动作，从上一帧起重新收集证据 */
	if (idle_gap && tm->tf_phase == WPI_TM_TF_ACTIVE) {
		wpi_tm_tf_reset_judge(tm, &old0, &old1);
	} else if (idle_gap && tm->tf_phase == WPI_TM_TF_DECIDE) {
		tm->tf_judge0 = old0;
		tm->tf_judge1 = old1;
	}

	if (tm->tf_phase == WPI_TM_TF_DECIDE) {
		long ad = wpi_tm_sdist(&tm->tf_judge0, &tm->tf_judge1);
		long acx = wpi_tm_scent_x(&tm->tf_judge0, &tm->tf_judge1);
		long acy = wpi_tm_scent_y(&tm->tf_judge0, &tm->tf_judge1);
		long zoom = wpi_tm_abs(d - ad);
		long jcx = cx - acx;
		long jcy = cy - acy;
		long pan = int_sqrt((unsigned long)(jcx * jcx + jcy * jcy));
		long motion = zoom > pan ? zoom : pan;
		enum wpi_tm_tf_action action;

		if (motion < WPI_TM_TF_DECIDE_PX)
			return;

		action = wpi_tm_tf_classify(zoom, pan, jcx, jcy);
		tm->tf_action = action;
		tm->tf_phase = WPI_TM_TF_ACTIVE;
		tm->tf_out_d = d;
		tm->tf_out_cx = cx;
		tm->tf_out_cy = cy;
		return;
	}

	/* 执行期 */
	if (tm->tf_action == WPI_TM_TF_ZOOM)
		wpi_tm_zoom_ctrl_press(tm);

	wpi_tm_tf_emit(tm, tm->tf_action, d, cx, cy);
}

/*
 * 判定期超时提交左键：永远按在落点（保证摸到的东西被抓到），
 * 按住期间位移已超死区则随即把光标从落点带到手指当前位置再继续拖动。
 */
static void wpi_tm_commit_left(struct wpi_tm *tm)
{
	long dx, dy;

	if (!tm->moved) {
		dx = (long)tm->last_sx - (long)tm->down_sx;
		dy = (long)tm->last_sy - (long)tm->down_sy;
		if (dx * dx + dy * dy >
		    (long)WPI_TM_MOVE_TOL_PX * WPI_TM_MOVE_TOL_PX)
			tm->moved = true;
	}

	/* 按下帧：光标钉在落点，左键按下 */
	tm->sent_sx = tm->down_sx;
	tm->sent_sy = tm->down_sy;
	wpi_tm_report_key(tm, BTN_LEFT, true);

	/*
	 * 判定期内已滑出死区：补一次移动把光标带到手指当前位置，
	 * 之后由 LEFT_HELD 每帧继续跟随（超时时手指已停住不再出帧
	 * 也能保证光标到位）。
	 */
	if (tm->moved)
		wpi_tm_report_move(tm, tm->last_sx, tm->last_sy);
	tm->dc_valid = false;
	tm->state = WPI_TM_LEFT_HELD;
	mod_timer(&tm->state_timer,
		  jiffies + msecs_to_jiffies(WPI_TM_LONGPRESS_MS));
}

static void wpi_tm_record_click(struct wpi_tm *tm);

/*
 * 状态定时器（手指静止时驱动可能不出帧，由定时器推进状态）：
 *   PENDING    到点 -> 提交左键，重装为长按定时器；
 *   CLICK_HELD 到点 -> 松左键，按当前接触状态收尾；
 *   LEFT_HELD  到点且未移动 -> 松左键，进入 RIGHT_DELAY；
 *   RIGHT_DELAY 到点 -> 按右键，进入 RIGHT_HELD；
 *   RIGHT_HELD  到点 -> 松右键，按当前接触状态收尾。
 * 单击/长按触发后按固定节拍完成脉冲，期间手指抬起也照完整个脉冲。
 */
static void wpi_tm_state_timer(struct timer_list *t)
{
	struct wpi_tm *tm = from_timer(tm, t, state_timer);
	unsigned long flags;

	spin_lock_irqsave(&tm->lock, flags);
	switch (tm->state) {
	case WPI_TM_PENDING:
		wpi_tm_commit_left(tm);
		break;

	case WPI_TM_CLICK_HELD:
		wpi_tm_report_key(tm, BTN_LEFT, false);
		tm->one_multi = false;
		wpi_tm_record_click(tm);
		tm->state = tm->contact ? WPI_TM_CONSUMED : WPI_TM_IDLE;
		break;

	case WPI_TM_LEFT_HELD:
		if (tm->moved)
			break;
		/* 松左键可能在部分控件上触发一次左键点击，属已知副作用 */
		wpi_tm_report_key(tm, BTN_LEFT, false);
		tm->dc_valid = false;
		tm->state = WPI_TM_RIGHT_DELAY;
		mod_timer(&tm->state_timer,
			  jiffies + msecs_to_jiffies(WPI_TM_RIGHT_DELAY_MS));
		break;

	case WPI_TM_RIGHT_DELAY:
		wpi_tm_report_key(tm, BTN_RIGHT, true);
		tm->state = WPI_TM_RIGHT_HELD;
		mod_timer(&tm->state_timer,
			  jiffies + msecs_to_jiffies(WPI_TM_RIGHT_HOLD_MS));
		break;

	case WPI_TM_RIGHT_HELD:
		wpi_tm_report_key(tm, BTN_RIGHT, false);
		tm->one_multi = false;
		tm->state = tm->contact ? WPI_TM_CONSUMED : WPI_TM_IDLE;
		break;

	default:
		break;
	}
	spin_unlock_irqrestore(&tm->lock, flags);
}

/* 记录本次左键单击落点，供双击落点吸附使用 */
static void wpi_tm_record_click(struct wpi_tm *tm)
{
	if (tm->moved)
		return;
	tm->dc_valid = true;
	tm->dc_up_jiffies = jiffies;
	tm->dc_sx = tm->down_sx;
	tm->dc_sy = tm->down_sy;
}

/* 单指按住阶段（LEFT_HELD）：按 track id 跟踪第一指，额外手指忽略 */
static void wpi_tm_single_held(struct wpi_tm *tm,
			       const struct wpi_tm_point *points,
			       unsigned int count)
{
	const struct wpi_tm_point *p;
	unsigned int sx, sy;
	long dx, dy;

	if (count == 0) {
		del_timer(&tm->state_timer);
		wpi_tm_report_key(tm, BTN_LEFT, false);
		wpi_tm_record_click(tm);
		tm->one_multi = false;
		tm->state = WPI_TM_IDLE;
		return;
	}

	p = wpi_tm_find_point(points, count, tm->one_id);
	if (!p) {
		/*
		 * 未找到跟踪的第一指：若只见过额外手指且只剩一根，说明第一指
		 * 已抬起、剩下的是被忽略的手指，结束手势；否则视为 IC 重分配
		 * id，单指情况下直接接管。
		 */
		if (count == 1 && !tm->one_multi) {
			p = &points[0];
			tm->one_id = p->id;
		} else {
			del_timer(&tm->state_timer);
			wpi_tm_report_key(tm, BTN_LEFT, false);
			tm->one_multi = false;
			tm->state = WPI_TM_CONSUMED;
			return;
		}
	}
	if (count >= 2)
		tm->one_multi = true;

	wpi_tm_to_screen(tm, p->x, p->y, &sx, &sy);
	tm->last_sx = sx;
	tm->last_sy = sy;

	if (!tm->moved) {
		dx = (long)sx - (long)tm->down_sx;
		dy = (long)sy - (long)tm->down_sy;
		if (dx * dx + dy * dy >
		    (long)WPI_TM_MOVE_TOL_PX * WPI_TM_MOVE_TOL_PX) {
			tm->moved = true;
			tm->dc_valid = false;
			wpi_tm_report_move(tm, sx, sy);
		}
		return;
	}

	if (sx != tm->sent_sx || sy != tm->sent_sy)
		wpi_tm_report_move(tm, sx, sy);
}

/* 总手势状态机：每读到一帧触摸数据调用一次（调用方持锁） */
static void wpi_tm_gesture_update(struct wpi_tm *tm,
				  const struct wpi_tm_point *points,
				  unsigned int count)
{
	enum wpi_tm_state old_state = tm->state;
	unsigned int sx = 0, sy = 0;

	tm->contact = count >= 1;

	switch (tm->state) {
	case WPI_TM_IDLE:
		if (count >= 2) {
			/*
			 * 两指同帧落下：先把光标移到第一指落点，
			 * 再进双指手势（不发左键）。
			 */
			wpi_tm_to_screen(tm, points[0].x, points[0].y,
					 &sx, &sy);
			wpi_tm_report_move(tm, sx, sy);
			wpi_tm_tf_begin(tm, points);
			tm->one_multi = false;
			tm->state = WPI_TM_TWO_FINGER;
			break;
		}
		if (count == 1) {
			wpi_tm_to_screen(tm, points[0].x, points[0].y,
					 &sx, &sy);
			/* 双击落点吸附：使能且时间与距离都满足则沿用上次点击点 */
			if (tm->dc_snap_dist && tm->dc_valid &&
			    time_before(jiffies, tm->dc_up_jiffies +
					msecs_to_jiffies(WPI_TM_DC_WINDOW_MS))) {
				long ddx = (long)sx - (long)tm->dc_sx;
				long ddy = (long)sy - (long)tm->dc_sy;

				if (ddx * ddx + ddy * ddy <=
				    (long)tm->dc_snap_dist *
				    tm->dc_snap_dist) {
					sx = tm->dc_sx;
					sy = tm->dc_sy;
				}
			}
			tm->dc_valid = false;
			tm->state = WPI_TM_PENDING;
			tm->down_jiffies = jiffies;
			tm->moved = false;
			tm->down_sx = sx;
			tm->down_sy = sy;
			tm->sent_sx = sx;
			tm->sent_sy = sy;
			tm->last_sx = sx;
			tm->last_sy = sy;
			tm->one_id = points[0].id;
			tm->one_multi = false;
			/* 落指立即移动光标（不发按键），判定期内不再跟随 */
			wpi_tm_report_move(tm, sx, sy);
			mod_timer(&tm->state_timer,
				  jiffies +
				  msecs_to_jiffies(WPI_TM_POINTER_WAIT_MS));
		}
		break;

	case WPI_TM_PENDING:
		if (count >= 2) {
			/* 判定期内第二指落下 -> 双指，全程未发左键 */
			del_timer(&tm->state_timer);
			wpi_tm_tf_begin(tm, points);
			tm->one_multi = false;
			tm->state = WPI_TM_TWO_FINGER;
			break;
		}
		if (count == 1) {
			wpi_tm_to_screen(tm, points[0].x, points[0].y,
					 &sx, &sy);
			tm->last_sx = sx;
			tm->last_sy = sy;
			tm->one_id = points[0].id;
			break;
		}
		/* 判定期内抬手 -> 单击短脉冲：先按左键，定时器到点再松 */
		del_timer(&tm->state_timer);
		tm->sent_sx = tm->down_sx;
		tm->sent_sy = tm->down_sy;
		wpi_tm_report_key(tm, BTN_LEFT, true);
		tm->one_multi = false;
		tm->moved = false;
		tm->state = WPI_TM_CLICK_HELD;
		mod_timer(&tm->state_timer,
			  jiffies + msecs_to_jiffies(WPI_TM_CLICK_HOLD_MS));
		break;

	case WPI_TM_CLICK_HELD:
		/* 单击短脉冲期间只跟踪接触状态，忽略坐标与额外手指 */
		break;

	case WPI_TM_LEFT_HELD:
		wpi_tm_single_held(tm, points, count);
		break;

	case WPI_TM_RIGHT_DELAY:
	case WPI_TM_RIGHT_HELD:
		/* 右键脉冲期间只跟踪接触状态，忽略坐标与额外手指 */
		break;

	case WPI_TM_TWO_FINGER:
		if (count >= 2) {
			wpi_tm_tf_frame(tm, points);
		} else {
			/* 任一指抬起 -> 释放 Ctrl，结束手势组，忽略残余 */
			wpi_tm_zoom_ctrl_release(tm);
			tm->state = count ? WPI_TM_CONSUMED : WPI_TM_IDLE;
		}
		break;

	case WPI_TM_CONSUMED:
		if (count == 0) {
			tm->one_multi = false;
			tm->state = WPI_TM_IDLE;
		}
		break;
	}

	if (old_state != tm->state)
		dev_dbg(tm->dev, "gesture: %d -> %d\n",
			old_state, tm->state);
}

static void wpi_tm_cleanup(void *data)
{
	struct wpi_tm *tm = data;
	unsigned long flags;

	del_timer_sync(&tm->zoom_ctrl_timer);
	del_timer_sync(&tm->state_timer);

	spin_lock_irqsave(&tm->lock, flags);
	if (tm->zoom_ctrl_down) {
		tm->zoom_ctrl_down = false;
		input_report_key(tm->input, KEY_LEFTCTRL, 0);
		input_sync(tm->input);
	}
	spin_unlock_irqrestore(&tm->lock, flags);
}

int wpi_tm_init(struct wpi_tm *tm, struct device *dev,
		const struct wpi_tm_config *cfg)
{
	struct input_dev *input;
	unsigned int max_points;
	u32 long_side;
	int error;

	if (!tm || !dev || !cfg || !cfg->raw_max_x || !cfg->raw_max_y)
		return -EINVAL;

	memset(tm, 0, sizeof(*tm));
	tm->dev = dev;
	tm->raw_max_x = cfg->raw_max_x;
	tm->raw_max_y = cfg->raw_max_y;

	max_points = cfg->max_points ? cfg->max_points : 1;
	if (max_points > WPI_TM_MAX_POINTS)
		max_points = WPI_TM_MAX_POINTS;
	tm->max_points = max_points;

	tm->dc_snap_dist = cfg->dc_snap_dist;
	if (tm->dc_snap_dist)
		dev_info(dev, "double-click snap dist: %u px\n",
			 tm->dc_snap_dist);

	tm->state = WPI_TM_IDLE;
	tm->tf_phase = WPI_TM_TF_DECIDE;
	tm->tf_action = WPI_TM_TF_NONE;
	spin_lock_init(&tm->lock);
	timer_setup(&tm->state_timer, wpi_tm_state_timer, 0);
	timer_setup(&tm->zoom_ctrl_timer, wpi_tm_zoom_ctrl_timer, 0);

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	/*
	 * 绝对指针：左右键 + 绝对坐标；支持双指的设备额外开放
	 * 垂直/水平滚轮和左 Ctrl（用于双指缩放）。
	 *
	 * input 名称统一加 wpi-touch-mouse- 前缀（见 touch_mouse.h 约定），
	 * 分配失败时回退芯片原始名，保证设备仍可被识别。
	 */
	input->name = WPI_TM_NAME_DEFAULT;
	if (cfg->name) {
		input->name = devm_kasprintf(dev, GFP_KERNEL,
					     WPI_TM_NAME_PREFIX "%s",
					     cfg->name);
		if (!input->name)
			input->name = cfg->name;
	}
	input->id.bustype = cfg->bustype ? cfg->bustype : BUS_I2C;
	input_set_capability(input, EV_KEY, BTN_LEFT);
	input_set_capability(input, EV_KEY, BTN_RIGHT);
	if (max_points >= 2) {
		input_set_capability(input, EV_KEY, KEY_LEFTCTRL);
		input_set_capability(input, EV_REL, REL_WHEEL);
		input_set_capability(input, EV_REL, REL_HWHEEL);
	}

	/* 先按芯片原始量程设置 ABS，DT 的 touchscreen-size-x/y 可覆盖 */
	input_set_abs_params(input, ABS_X, 0, tm->raw_max_x, 0, 0);
	input_set_abs_params(input, ABS_Y, 0, tm->raw_max_y, 0, 0);

	touchscreen_parse_properties(input, false, &tm->prop);
	if (cfg->prop_override)
		tm->prop = cfg->prop;

	if (cfg->raw_is_input_range) {
		tm->raw_max_x = input_abs_get_max(input, ABS_X) ?
				input_abs_get_max(input, ABS_X) : tm->raw_max_x;
		tm->raw_max_y = input_abs_get_max(input, ABS_Y) ?
				input_abs_get_max(input, ABS_Y) : tm->raw_max_y;
	}
	tm->abs_max_x = input_abs_get_max(input, ABS_X) ?
			input_abs_get_max(input, ABS_X) : tm->raw_max_x;
	tm->abs_max_y = input_abs_get_max(input, ABS_Y) ?
			input_abs_get_max(input, ABS_Y) : tm->raw_max_y;

	/* 双指跳变阈值随屏幕分辨率伸缩 */
	long_side = max(tm->abs_max_x, tm->abs_max_y);
	tm->tf_jump_px = long_side / WPI_TM_TF_JUMP_DIV;
	if (tm->tf_jump_px < WPI_TM_TF_JUMP_MIN_PX)
		tm->tf_jump_px = WPI_TM_TF_JUMP_MIN_PX;

	tm->input = input;

	error = devm_add_action_or_reset(dev, wpi_tm_cleanup, tm);
	if (error)
		return error;

	error = input_register_device(input);
	if (error)
		return error;

	return 0;
}

bool wpi_tm_report(struct wpi_tm *tm, const struct wpi_tm_point *points,
		   unsigned int count)
{
	unsigned long flags;

	if (!points)
		count = 0;
	if (count > tm->max_points)
		count = tm->max_points;
	if (count > WPI_TM_MAX_POINTS)
		count = WPI_TM_MAX_POINTS;

	spin_lock_irqsave(&tm->lock, flags);
	wpi_tm_gesture_update(tm, points, count);
	spin_unlock_irqrestore(&tm->lock, flags);

	return count >= 1;
}
