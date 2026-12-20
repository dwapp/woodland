// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_SHELL_INTERNAL_H
#define WOODLAND_SHELL_INTERNAL_H

#include <stdbool.h>

struct woodland_view;
struct woodland_server;
struct woodland_workspace;
struct woodland_output;
struct woodland_ssd_margins;
struct wlr_box;

/*
 * shell 内部的分工（不进 include/，对外仍是 include/view.h 那一套）：
 *
 *   shell.c           xdg toplevel 生命周期、popup、decoration、双后端访问器
 *   view_state.c      四维核心状态写入口与统一投影：
 *                     Presentation（mode/minimized）、Focus（activated/attention）、
 *                     Placement/Snap（workspace/always_on_top/dde_role/snap 写入与清理）
 *   toplevel_state.c  窗口元信息（标题/app_id/tag/parent）、
 *                     foreign-toplevel 句柄生命周期及事件监听
 *   interactive.c     交互式 move/resize、拖动吸附与松手铺满
 *   cursor.c          光标事件分发、SSD 按钮 hover/pressed
 *
 * 几个文件编进同一个 shell_lib，所以这里只放"确实需要跨文件"的少数符号，
 * 其余一律 static。方向是单向的：cursor → interactive → view_state / toplevel_state，
 * 反过来不依赖，避免回到互引用。
 */

/* ---- view_state.c ---- */

/* 下面函数给 interactive.c / window_menu.c / toplevel_state.c 用：拖动恢复、贴边恢复、松手铺满、句柄同步 */
void shell_view_apply_geometry(struct woodland_view *view, const struct wlr_box *box);
void shell_view_schedule_configure(struct woodland_view *view);
void shell_view_restore_to_geometry(struct woodland_view *view,
                                    const struct wlr_box *content_box);
void shell_view_sync_foreign_toplevel_presentation(struct woodland_view *view);
/** 视图从桌面卸载时静默清理易失瞬时标志（attention / pending_snap_edges）。 */
void shell_view_reset_detached_state(struct woodland_view *view);
/** 装饰边距变化后按新边距重贴合已映射的最大化/贴边窗口（不触碰 restore_geometry）。 */
void shell_view_refit_for_margin_change(struct woodland_view *view,
                                        struct woodland_output *prev_output,
                                        const struct woodland_ssd_margins *old_margins);

/* ---- shell.c ---- */

/** 解析视图将要落入的工作区（map 后用 view->workspace，map 前按光标所在输出推算）。 */
struct woodland_workspace *shell_view_target_workspace(const struct woodland_view *view);

/* ---- toplevel_state.c ---- */

/**
 * 挂上窗口状态相关的 xdg 监听器（max/fullscreen/minimize/title/app_id/parent）。
 *
 * 由 shell.c 在建视图时统一调用，免得注册逻辑散在三个文件里。
 */
void shell_toplevel_state_attach(struct woodland_view *view);

/* ---- interactive.c ---- */

/** 挂上 request_move / request_resize 监听器。 */
void shell_interactive_attach(struct woodland_view *view);

/** 光标拖动中的几何推进（由 cursor.c 按 cursor_mode 分派）。 */
void shell_process_cursor_move(struct woodland_server *server);
void shell_process_cursor_resize(struct woodland_server *server);

/** 松手时把"拖到边上的窗口"铺满（由 cursor.c 在释放分支调用）。 */
void shell_view_apply_snap(struct woodland_view *view);

/* ---- snap_preview.c ---- */
struct woodland_output;
void woodland_snap_preview_init(struct woodland_server *server);
void woodland_snap_preview_finish(struct woodland_server *server);
void woodland_snap_preview_show(struct woodland_server *server, struct woodland_view *view,
                                struct woodland_output *output, uint32_t edges);
void woodland_snap_preview_hide(struct woodland_server *server);
void woodland_snap_preview_destroy(struct woodland_server *server);
void woodland_snap_preview_update(struct woodland_server *server, struct woodland_view *view);

#endif
