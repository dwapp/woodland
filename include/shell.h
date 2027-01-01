// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_SHELL_H
#define WOODLAND_SHELL_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon.h>

#include "ssd.h"

struct woodland_server;
struct woodland_view;
struct wlr_surface;

bool woodland_shell_init(struct woodland_server *server);
void woodland_shell_finish(struct woodland_server *server);

/** 命中测试：返回 (lx,ly) 处的视图及其 surface 局部坐标。 */
struct woodland_view *woodland_view_at(struct woodland_server *server, double lx, double ly,
                                       struct wlr_surface **surface, double *sx, double *sy);

/**
 * 查找 (lx, ly) 处应响应指针事件的 SSD 视图。
 *
 * surface_view 为同一坐标下客户端 surface 的命中视图（可为 NULL）：
 * 仅当某个处于活动工作区、已映射且未最小化的视图在 Z 序上严格位于
 * surface_view 之上，且其 SSD（含向外扩展的 resize 抓取区）命中 (lx, ly)
 * 时返回该视图；否则返回 NULL。
 */
struct woodland_view *woodland_cursor_ssd_at(struct woodland_server *server,
                                             struct woodland_view *surface_view, double lx,
                                             double ly, enum woodland_ssd_part *out_part,
                                             uint32_t *out_edges);

/**
 * 判断 (lx, ly) 处命中的客户端 surface 是否处于高于普通窗口 SSD 的层级
 * （任意 xdg_popup、IME 候选框、TOP/OVERLAY layer-shell 表面或 Xwayland
 * override-redirect 悬浮窗），若是则不得穿透该表面悬停或点击下层 SSD。
 */
bool woodland_cursor_surface_blocks_ssd(struct woodland_server *server,
                                        struct wlr_surface *surface, double lx, double ly);

/** 交互式移动/缩放的指针 motion 处理。 */
void woodland_cursor_process_motion(struct woodland_server *server, uint32_t time);

/**
 * 一次指针按键的合成器侧处理（锁屏 / 菜单 / 拖拽 / SSD / 点击聚焦 / 下发给客户端）。
 * 物理指针与触摸的鼠标模拟共用这一条路，别在调用方复制其中任何一段。
 */
void woodland_cursor_handle_button(struct woodland_server *server, uint32_t time_msec,
                                   uint32_t button, enum wl_pointer_button_state state);

/** 结束交互式 move/resize。 */
void woodland_cursor_reset_mode(struct woodland_server *server);

/** 交互式 move/resize 期间的键盘处理（Enter确认、Escape取消、方向键移动）。返回 true 表示已消费。 */
bool woodland_interactive_handle_key(struct woodland_server *server, xkb_keysym_t sym,
                                     uint32_t modifiers);

/** 接线 cursor 事件监听器（motion/button/axis/frame）。 */
void woodland_cursor_init_events(struct woodland_server *server);
void woodland_cursor_finish_events(struct woodland_server *server);

#endif
