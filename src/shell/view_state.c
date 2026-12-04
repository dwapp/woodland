// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口呈现状态与统一投影（Window Presentation State & Projection）。
 *
 * 写入呈现模型（view->presentation）的唯一入口模块：
 *   1. mode（NORMAL / MAXIMIZED / FULLSCREEN）与 minimized 正交管理；
 *   2. 状态变化或显式同步时，统一向 Scene 可见性、XDG / XWayland 协议、
 *      Foreign Toplevel 句柄、SSD/Effects 视觉装饰、输出归属、
 *      view_changed 信号与顶层 Layer Shell 可见性做状态投影。
 */
#include "config.h"

#include <stdlib.h>

#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_xdg_shell.h>

#include "scene.h"

#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "effect.h"
#include "focus.h"
#include "layer.h"
#include "output.h"
#include "placement.h"
#include "selfcheck.h"
#include "shell_internal.h"
#include "show_desktop.h"
#include "ssd.h"
#include "view.h"
#include "window_switcher.h"
#include "woodland.h"

/* ==================== 几何落位与输出辅助 ==================== */

static struct woodland_output *output_for_wlr_output(struct woodland_server *server,
                                                    struct wlr_output *wlr_output)
{
    if (!server || !wlr_output || !server->outputs.next) {
        return NULL;
    }
    struct woodland_output *wo;
    wl_list_for_each(wo, &server->outputs, link)
    {
        if (wo->wlr_output == wlr_output) {
            return wo;
        }
    }
    return NULL;
}

static struct wlr_output *resolve_fullscreen_output(struct woodland_view *view,
                                                  struct wlr_output *output)
{
    if (output) {
        return output;
    }
    /* 无指定输出：落到窗口当前所在的输出（多输出下不能固定主屏） */
    struct woodland_output *wo = woodland_output_for_view(view);
    if (!wo) {
        wo = woodland_output_first(view->server);
    }
    return wo ? wo->wlr_output : NULL;
}

static void view_save_restore_geometry(struct woodland_view *view)
{
    struct woodland_view_presentation *state = &view->presentation;
    struct wlr_box content;
    woodland_view_content_box(view, &content);
    if (!view->mapped && content.width <= 0 && content.height <= 0) {
        struct woodland_output *wo = woodland_output_for_view(view);
        if (!wo) {
            wo = woodland_output_first(view->server);
        }
        struct wlr_box area = {0};
        if (wo) {
            woodland_output_workarea(wo, &area);
        }
        struct woodland_ssd_margins margins = {0};
        woodland_ssd_get_margins_for_mode(view, WOODLAND_VIEW_MODE_NORMAL, &margins);
        state->restore_geometry = (struct wlr_box){
            .x = area.x + margins.left,
            .y = area.y + margins.top,
            .width = 0,
            .height = 0,
        };
    } else {
        state->restore_geometry.x = view->scene_tree ? view->scene_tree->node.x : 0;
        state->restore_geometry.y = view->scene_tree ? view->scene_tree->node.y : 0;
        state->restore_geometry.width = content.width;
        state->restore_geometry.height = content.height;
    }
    state->restore_geometry_valid = true;
}

void shell_view_apply_geometry(struct woodland_view *view, const struct wlr_box *box)
{
    if (!view || !box) {
        return;
    }
    /* 先落位置再改尺寸：X11 的 configure 会把当前位置一并发给客户端 */
    if (view->scene_tree) {
        wlr_scene_node_set_position(&view->scene_tree->node, box->x, box->y);
    }
    woodland_view_request_size(view, box->width, box->height);
    woodland_view_update_outputs(view);
}

void shell_view_move_restore_position(struct woodland_view *view, int x, int y)
{
    if (!view || !view->presentation.restore_geometry_valid) {
        return;
    }
    view->presentation.restore_geometry.x = x;
    view->presentation.restore_geometry.y = y;
}

/* X11 的 configure 已由 woodland_view_request_size 直接发出，无需再排程 */
void shell_view_schedule_configure(struct woodland_view *view)
{
    if (!view || view->type == WOODLAND_VIEW_XWAYLAND) {
        return;
    }
    if (view->xdg_toplevel && view->xdg_toplevel->base && view->xdg_toplevel->base->client &&
        view->xdg_toplevel->base->initialized) {
        wlr_xdg_surface_schedule_configure(view->xdg_toplevel->base);
    }
}

/* ==================== 统一状态投影 ==================== */

struct view_projection_opts {
    bool force_protocol_mode;
    bool force_protocol_min;
    bool sync_visuals;
    bool sync_outputs;
    bool emit_changed;
    bool sync_top_layer;
    const char *selfcheck_reason;
};

void woodland_view_sync_visuals(struct woodland_view *view)
{
    if (!view) {
        return;
    }
    /* SSD 更新内部已经联动圆角/模糊/阴影；CSD 无 SSD 时直接刷新特效 */
    if (view->ssd) {
        woodland_ssd_update(view);
    } else {
        woodland_effect_update(view);
    }
}

void shell_view_sync_foreign_toplevel_presentation(struct woodland_view *view)
{
    if (!view || !view->toplevel_handle) {
        return;
    }
    wlr_foreign_toplevel_handle_v1_set_maximized(view->toplevel_handle,
                                                 woodland_view_is_maximized(view));
    wlr_foreign_toplevel_handle_v1_set_fullscreen(view->toplevel_handle,
                                                  woodland_view_is_fullscreen(view));
    wlr_foreign_toplevel_handle_v1_set_minimized(view->toplevel_handle,
                                                 woodland_view_is_minimized(view));
}

static void view_sync_scene_visibility(struct woodland_view *view)
{
    if (!view || !view->scene_tree) {
        return;
    }
    /* 切换器正借用该最小化窗口做临时预览时，由切换器管理场景可见性 */
    if (view->server && woodland_window_switcher_preview_view(view->server, NULL) == view) {
        return;
    }
    wlr_scene_node_set_enabled(&view->scene_tree->node, !woodland_view_is_minimized(view));
}

static void view_sync_protocol_presentation(struct woodland_view *view,
                                            bool force_mode, bool force_min)
{
    if (!view) {
        return;
    }
    bool is_max = woodland_view_is_maximized(view);
    bool is_full = woodland_view_is_fullscreen(view);

#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
        if (!xsurface) {
            return;
        }
        bool is_min = woodland_view_is_minimized(view);
        if (xsurface->xwm) {
            if (force_mode || xsurface->maximized_horz != is_max ||
                xsurface->maximized_vert != is_max) {
                wlr_xwayland_surface_set_maximized(xsurface, is_max, is_max);
            }
            if (force_mode || xsurface->fullscreen != is_full) {
                wlr_xwayland_surface_set_fullscreen(xsurface, is_full);
            }
            if (force_min || xsurface->minimized != is_min) {
                wlr_xwayland_surface_set_minimized(xsurface, is_min);
            }
        } else {
            xsurface->maximized_horz = is_max;
            xsurface->maximized_vert = is_max;
            xsurface->fullscreen = is_full;
            xsurface->minimized = is_min;
        }
        return;
    }
#else
    (void)force_min;
#endif

    if (view->xdg_toplevel && view->xdg_toplevel->base) {
        bool dirty = (view->xdg_toplevel->scheduled.maximized != is_max) ||
                     (view->xdg_toplevel->scheduled.fullscreen != is_full);
        if (view->xdg_toplevel->base->client && view->xdg_toplevel->base->initialized) {
            if (force_mode || dirty) {
                wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, is_max);
                wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, is_full);
                wlr_xdg_surface_schedule_configure(view->xdg_toplevel->base);
            }
        } else {
            view->xdg_toplevel->scheduled.maximized = is_max;
            view->xdg_toplevel->scheduled.fullscreen = is_full;
        }
    }
}

static void view_project_presentation(struct woodland_view *view,
                                      const struct view_projection_opts *opts)
{
    if (!view || !view->server || !opts) {
        return;
    }
    struct woodland_server *server = view->server;
    view_sync_scene_visibility(view);
    view_sync_protocol_presentation(view, opts->force_protocol_mode, opts->force_protocol_min);
    shell_view_sync_foreign_toplevel_presentation(view);
    if (opts->sync_visuals) {
        woodland_view_sync_visuals(view);
    }
    if (opts->sync_outputs) {
        woodland_view_update_outputs(view);
    }
    if (opts->emit_changed) {
        woodland_signal_emit(&server->view_changed, view);
    }
    if (opts->sync_top_layer) {
        woodland_layer_update_top_layer_visibility(server);
    }
    if (opts->selfcheck_reason) {
        woodland_selfcheck_schedule(server, opts->selfcheck_reason);
    }
}

void woodland_view_sync_presentation(struct woodland_view *view)
{
    if (!view || !view->server) {
        return;
    }
    const struct view_projection_opts opts = {
        .force_protocol_mode = false,
        .force_protocol_min = false,
        .sync_visuals = true,
        .sync_outputs = true,
        .emit_changed = true,
        .sync_top_layer = true,
        .selfcheck_reason = NULL,
    };
    view_project_presentation(view, &opts);
}

/* ==================== 窗口呈现状态转换 ==================== */

void woodland_view_set_mode(struct woodland_view *view, enum woodland_view_mode mode,
                            struct wlr_output *output)
{
    if (!view || !view->server) {
        return;
    }
    if (mode != WOODLAND_VIEW_MODE_NORMAL && mode != WOODLAND_VIEW_MODE_MAXIMIZED &&
        mode != WOODLAND_VIEW_MODE_FULLSCREEN) {
        return;
    }

    struct woodland_server *server = view->server;
    struct woodland_view_presentation *state = &view->presentation;
    enum woodland_view_mode old_mode = state->mode;
    bool same_mode = (old_mode == mode);
    if (same_mode) {
        if (mode == WOODLAND_VIEW_MODE_NORMAL || !output) {
            return;
        }
        struct woodland_output *target_wo = output_for_wlr_output(server, output);
        if (!target_wo || target_wo == woodland_output_for_view(view)) {
            return;
        }
    }

    struct wlr_box target_box = {0};
    bool is_outer_box = false;

    if (mode == WOODLAND_VIEW_MODE_NORMAL) {
        if (state->restore_geometry_valid) {
            target_box = state->restore_geometry;
        } else {
            target_box.x = view->scene_tree ? view->scene_tree->node.x : 0;
            target_box.y = view->scene_tree ? view->scene_tree->node.y : 0;
            if (view->type == WOODLAND_VIEW_XWAYLAND) {
                struct wlr_box content;
                woodland_view_content_box(view, &content);
                target_box.width = content.width > 0 ? content.width : 640;
                target_box.height = content.height > 0 ? content.height : 480;
            }
        }
    } else if (mode == WOODLAND_VIEW_MODE_MAXIMIZED) {
        struct woodland_output *wo = output_for_wlr_output(server, output);
        if (!wo) {
            wo = woodland_output_for_view(view);
        }
        target_box = woodland_view_maximized_geometry_on(server, wo);
        if (target_box.width <= 0 || target_box.height <= 0) {
            shell_view_schedule_configure(view);
            return;
        }
        is_outer_box = true;
    } else {
        struct wlr_output *target_output = resolve_fullscreen_output(view, output);
        target_box = woodland_view_fullscreen_geometry(server, target_output);
        if (target_box.width <= 0 || target_box.height <= 0) {
            shell_view_schedule_configure(view);
            return;
        }
        is_outer_box = true;
    }

    /* 从普通状态进入特殊模式时保存原始几何；MAXIMIZED <-> FULLSCREEN 保留最初的普通几何 */
    if (old_mode == WOODLAND_VIEW_MODE_NORMAL && mode != WOODLAND_VIEW_MODE_NORMAL) {
        view_save_restore_geometry(view);
    }

    /* 先更新模型，再落位和同步外部状态（apply_outer_geometry 依赖新模式的 SSD 边距） */
    state->mode = mode;
    if (mode == WOODLAND_VIEW_MODE_NORMAL) {
        state->restore_geometry_valid = false;
    }

    if (is_outer_box) {
        woodland_view_apply_outer_geometry(view, &target_box);
    } else {
        shell_view_apply_geometry(view, &target_box);
    }

    const struct view_projection_opts opts = {
        .force_protocol_mode = true,
        .force_protocol_min = false,
        .sync_visuals = true,
        .sync_outputs = true,
        .emit_changed = true,
        .sync_top_layer = (old_mode == WOODLAND_VIEW_MODE_FULLSCREEN ||
                           mode == WOODLAND_VIEW_MODE_FULLSCREEN),
        .selfcheck_reason = "view_mode",
    };
    view_project_presentation(view, &opts);
}

void shell_view_restore_to_geometry(struct woodland_view *view,
                                    const struct wlr_box *content_box)
{
    if (!view || !view->server || !content_box) {
        return;
    }
    struct woodland_view_presentation *state = &view->presentation;
    /*
     * 唯一调用点（interactive.c 的 view_unsnap_for_drag）只在 mode != NORMAL 时
     * 进来，所以这里不做「已是 NORMAL 就只落几何」的短路：那种写法会漏掉
     * view_changed / 顶层图层可见性 / selfcheck，正是本模块要消灭的「状态与几何脱钩」。
     * mode 本来就是 NORMAL 时下面的赋值与投影都是幂等的。
     */
    enum woodland_view_mode old_mode = state->mode;
    state->mode = WOODLAND_VIEW_MODE_NORMAL;
    state->restore_geometry_valid = false;
    shell_view_apply_geometry(view, content_box);

    const struct view_projection_opts opts = {
        .force_protocol_mode = true,
        .force_protocol_min = false,
        .sync_visuals = true,
        .sync_outputs = true,
        .emit_changed = true,
        .sync_top_layer = (old_mode == WOODLAND_VIEW_MODE_FULLSCREEN),
        .selfcheck_reason = "view_mode",
    };
    view_project_presentation(view, &opts);
}

void woodland_view_set_maximized(struct woodland_view *view, bool maximized)
{
    if (!view) {
        return;
    }
    if (maximized) {
        woodland_view_set_mode(view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    } else if (view->presentation.mode == WOODLAND_VIEW_MODE_MAXIMIZED) {
        woodland_view_set_mode(view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    }
}

void woodland_view_set_fullscreen(struct woodland_view *view, bool fullscreen,
                                  struct wlr_output *output)
{
    if (!view) {
        return;
    }
    if (fullscreen) {
        woodland_view_set_mode(view, WOODLAND_VIEW_MODE_FULLSCREEN, output);
    } else if (view->presentation.mode == WOODLAND_VIEW_MODE_FULLSCREEN) {
        woodland_view_set_mode(view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    }
}

void woodland_view_set_minimized(struct woodland_view *view, bool minimized)
{
    if (!view || !view->server || minimized == view->presentation.minimized) {
        return;
    }
    /* 先于置 minimized 判定是否为当前焦点：置位后 focusable 变假，无键盘下 focus_current 会返回 NULL */
    bool was_focused = (view->server->focused_view == view) ||
                       (woodland_focus_current(view->server) == view);
    view->presentation.minimized = minimized;
    view_sync_scene_visibility(view);
    /* 单独恢复某个"被显示桌面藏起来"的窗口：清归属标记，全还原完就收模式 */
    if (!minimized) {
        woodland_show_desktop_note_restored(view);
    }
    if (minimized && was_focused) {
        /* 最小化掉焦点视图：交给焦点回退（挑同工作区下一个窗口），
         * 否则键盘焦点会悬空，用户必须先点一下才能继续输入 */
        woodland_focus_fallback(view->server);
    }

    const struct view_projection_opts opts = {
        .force_protocol_mode = false,
        .force_protocol_min = true,
        .sync_visuals = false,
        .sync_outputs = false,
        .emit_changed = true,
        .sync_top_layer = true,
        .selfcheck_reason = "view_minimized",
    };
    view_project_presentation(view, &opts);
}
