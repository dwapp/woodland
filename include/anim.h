// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_ANIM_H
#define WOODLAND_ANIM_H

/*
 * 动画公共层：单调时钟、缓动曲线、补间进度。纯数据与纯函数，
 * 不 include 任何项目内头（见 docs/animation.md §4.2 头文件归属），
 * 因此 shell / protocol / magnifier 都可以安全包含。
 */

#include <stdbool.h>
#include <stdint.h>

struct wlr_box;

/* 内置曲线；CUSTOM 使用 woodland_anim_curve 里的 bezier 控制点 */
enum woodland_anim_curve_kind {
    WOODLAND_ANIM_EASE_OUT_CUBIC = 0,
    WOODLAND_ANIM_EASE_IN_OUT_CUBIC,
    WOODLAND_ANIM_LINEAR,
    WOODLAND_ANIM_CUBIC_BEZIER,
};

struct woodland_anim_curve {
    enum woodland_anim_curve_kind kind;
    double x1, y1, x2, y2; /* 仅 CUBIC_BEZIER 有效，x1/x2 夹到 [0,1] */
};

/* 单调毫秒时钟（CLOCK_MONOTONIC）。 */
int64_t woodland_anim_now_ms(void);

double woodland_anim_clamp(double v, double lo, double hi);

/* t∈[0,1] → 进度；t 越界先夹取。曲线端点必为 0 / 1。 */
double woodland_anim_ease(const struct woodland_anim_curve *curve, double t);

/* ease-out-cubic 的快捷入口（放大镜沿用）。 */
double woodland_anim_ease_out_cubic(double t);

/*
 * 解析曲线名："ease-out-cubic" / "ease-in-out-cubic" / "linear" /
 * "cubic-bezier(a,b,c,d)"。成功返回 true 并写 *out；失败不改 *out。
 */
bool woodland_anim_curve_parse(const char *text, struct woodland_anim_curve *out);

/* 单个标量补间：from→target，墙钟消逝时间驱动，掉帧不拖长。 */
struct woodland_anim_tween {
    double from;
    double target;
    double current;
    int64_t started_ms;
    uint32_t duration_ms;
    bool running;
};

/*
 * 开始（或重启）补间。from 取调用时的 current（中途反转不跳变）；
 * duration_ms==0 视为瞬间完成：current=target、running=false。
 * 若 tween 从未运行过，先用 init 设置 current。
 */
void woodland_anim_tween_init(struct woodland_anim_tween *tw, double value);
void woodland_anim_tween_begin(struct woodland_anim_tween *tw, double target,
                               uint32_t duration_ms, int64_t now_ms);

/* 推进到 now_ms；仍在运行返回 true，结束时落到 target 并返回 false。 */
bool woodland_anim_tween_tick(struct woodland_anim_tween *tw,
                              const struct woodland_anim_curve *curve, int64_t now_ms);

#endif /* WOODLAND_ANIM_H */
