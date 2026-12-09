// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_MAGNIFIER_H
#define WOODLAND_MAGNIFIER_H

#include <stdbool.h>

struct woodland_server;
struct woodland_output;

/* [a11y] 步进取值边界与默认值（单位 %），config 与 wctl 共用 */
#define WOODLAND_MAGNIFIER_STEP_MIN 25
#define WOODLAND_MAGNIFIER_STEP_MAX 400
#define WOODLAND_MAGNIFIER_STEP_DEFAULT 100
/* 缩放上限 */
#define WOODLAND_MAGNIFIER_ZOOM_MAX 16.0

void woodland_magnifier_init(struct woodland_server *server);
void woodland_magnifier_finish(struct woodland_server *server);

/* 配置热重载：更新 step/animate，不打断进行中的动画 */
void woodland_magnifier_apply_config(struct woodland_server *server, int step,
                                     bool animate);

/* Win+Plus/Minus：direction 为 +1/-1。未开启且 +1 时直接开启。 */
void woodland_magnifier_zoom(struct woodland_server *server, int direction);
/* Win+Esc：平滑回到 1.0 并关闭 */
void woodland_magnifier_close(struct woodland_server *server);

/* 输出销毁钩子（output.c 在 free 前调用） */
void woodland_magnifier_output_destroyed(struct woodland_server *server,
                                         struct woodland_output *output);

/* 当前放大状态（wctl 查询用） */
bool woodland_magnifier_active(const struct woodland_server *server);
double woodland_magnifier_current_zoom(const struct woodland_server *server);
double woodland_magnifier_target_zoom(const struct woodland_server *server);
int woodland_magnifier_step(const struct woodland_server *server);
bool woodland_magnifier_animate(const struct woodland_server *server);

/*
 * 渲染期缩放：output 是当前放大输出时返回 true，*scale 为 base × zoom。
 * 只用于 woodland_output_commit 的 build_state；不改 wlr_output->scale，
 * 因此布局 box、客户端 scale 与 SSD 都不受影响。
 */
bool woodland_magnifier_render_scale(const struct woodland_server *server,
                                     const struct woodland_output *output, float *scale);

/* output frame handler 每帧调用：推进 tween，动画中返回 true */
bool woodland_magnifier_tick(struct woodland_server *server);
/* output frame 入口：仅放大输出（或尚无放大输出时）推进 tween */
bool woodland_magnifier_tick_output(struct woodland_server *server,
                                    const struct woodland_output *output);
/* 视野/光标已变后请求当前输出再出一帧 */
void woodland_magnifier_schedule(struct woodland_server *server);

#endif /* WOODLAND_MAGNIFIER_H */
