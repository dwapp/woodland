// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_VIEW_ANIM_H
#define WOODLAND_VIEW_ANIM_H

#include <stdbool.h>

#include "anim.h"

struct woodland_server;
struct woodland_output;
struct woodland_view;

/*
 * 视图动画状态（按值内嵌在 woodland_view）。
 *
 * opacity.current 是动画系数 [0,1]；写进场景的最终 alpha 是
 * base_alpha（[appearance] window_opacity，未设为 1）× 系数。
 * driver 是推进 tween 的那个输出：一个 tween 只能被一个 output 的
 * frame 推进（照放大镜的多输出守卫）。
 */
struct woodland_view_anim {
    struct woodland_anim_tween opacity;
    struct woodland_output *driver;
};

/*
 * 窗口首次/再次 map 之后调用：开始 0→1 淡入。
 * [animation] enabled=false、open.enabled=false 或 open.duration_ms=0 时
 * 什么都不改（行为与今天逐字节一致）。
 */
void woodland_view_anim_begin_open(struct woodland_view *view);

/* 视图销毁/卸载时清状态（driver 置 NULL，tween 停止）。 */
void woodland_view_anim_cancel(struct woodland_view *view);

/* output frame 入口（经 server->hooks.animation 调用）：推进该输出认领的 tween。 */
bool woodland_animation_tick(struct woodland_server *server, struct woodland_output *output);

/* 当前是否有动画在跑（commit 期据此抑制 direct scanout）。 */
bool woodland_animation_active(const struct woodland_server *server);

#endif /* WOODLAND_VIEW_ANIM_H */
