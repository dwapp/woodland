// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口状态：最大化、全屏、最小化、标题、app_id、parent，以及
 * foreign-toplevel / ext-foreign-toplevel-list 句柄。
 *
 * 这些是同一件事的三层：
 *   1. 状态标志写在 view 上（合成器自己认的那份真值）；
 *   2. 同步给客户端（xdg 走 configure，X11 走 _NET_WM_STATE）；
 *   3. 同步给任务栏（foreign-toplevel 句柄的 set_*）。
 * 任何一处漏掉，都会出现"窗口铺满了但任务栏还显示普通尺寸"这类割裂。
 *
 * 几何只从 placement.c 取（最大化框、全屏框），这里负责落位与状态广播。
 */
#include "util/listener.h"
#include <stdlib.h>

#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include "scene.h"
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>

#include "config.h"
#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "effect.h"
#include "focus.h"
#include "output.h"
#include "layer.h"
#include "placement.h"
#include "selfcheck.h"
#include "shell_internal.h"
#include "show_desktop.h"
#include "ssd.h"
#include "view.h"
#include "window_menu.h"
#include "woodland.h"

/* ==================== 几何落位 ==================== */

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
        woodland_ssd_get_margins(view, &margins);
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
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        return;
    }
    if (view->xdg_toplevel && view->xdg_toplevel->base && view->xdg_toplevel->base->client) {
        wlr_xdg_surface_schedule_configure(view->xdg_toplevel->base);
    }
}

/* ==================== 状态标志的协议侧同步 ==================== */

static void view_apply_maximized_state(struct woodland_view *view, bool maximized)
{
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        if (view->xwayland_surface) {
            if (view->xwayland_surface->xwm) {
                wlr_xwayland_surface_set_maximized(view->xwayland_surface, maximized, maximized);
            } else {
                view->xwayland_surface->maximized_horz = maximized;
                view->xwayland_surface->maximized_vert = maximized;
            }
        }
        return;
    }
#endif
    if (view->xdg_toplevel && view->xdg_toplevel->base) {
        if (view->xdg_toplevel->base->client) {
            wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, maximized);
        } else {
            view->xdg_toplevel->scheduled.maximized = maximized;
        }
    }
}

static void view_apply_fullscreen_state(struct woodland_view *view, bool fullscreen)
{
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        if (view->xwayland_surface) {
            if (view->xwayland_surface->xwm) {
                wlr_xwayland_surface_set_fullscreen(view->xwayland_surface, fullscreen);
            } else {
                view->xwayland_surface->fullscreen = fullscreen;
            }
        }
        return;
    }
#endif
    if (view->xdg_toplevel && view->xdg_toplevel->base) {
        if (view->xdg_toplevel->base->client) {
            wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, fullscreen);
        } else {
            view->xdg_toplevel->scheduled.fullscreen = fullscreen;
        }
    }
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

    struct woodland_view_presentation *state = &view->presentation;
    enum woodland_view_mode old_mode = state->mode;
    if (old_mode == mode) {
        return;
    }

    struct woodland_server *server = view->server;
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

    bool is_max = (mode == WOODLAND_VIEW_MODE_MAXIMIZED);
    bool is_full = (mode == WOODLAND_VIEW_MODE_FULLSCREEN);
    view_apply_maximized_state(view, is_max);
    view_apply_fullscreen_state(view, is_full);
    shell_view_schedule_configure(view);

    if (view->toplevel_handle) {
        wlr_foreign_toplevel_handle_v1_set_maximized(view->toplevel_handle, is_max);
        wlr_foreign_toplevel_handle_v1_set_fullscreen(view->toplevel_handle, is_full);
    }
    if (view->ssd) {
        woodland_ssd_update(view);
    } else {
        woodland_effect_update(view);
    }
    woodland_view_update_outputs(view);
    woodland_signal_emit(&server->view_changed, view);
    if (old_mode == WOODLAND_VIEW_MODE_FULLSCREEN || is_full) {
        woodland_layer_update_top_layer_visibility(server);
    }
    woodland_selfcheck_schedule(server, "view_mode");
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
    if (view->scene_tree) {
        wlr_scene_node_set_enabled(&view->scene_tree->node, !minimized);
    }
    /* 单独恢复某个"被显示桌面藏起来"的窗口：清归属标记，全还原完就收模式 */
    if (!minimized) {
        woodland_show_desktop_note_restored(view);
    }
    if (minimized && was_focused) {
        /* 最小化掉焦点视图：交给焦点回退（挑同工作区下一个窗口），
         * 否则键盘焦点会悬空，用户必须先点一下才能继续输入 */
        woodland_focus_fallback(view->server);
    }
    if (view->toplevel_handle) {
        wlr_foreign_toplevel_handle_v1_set_minimized(view->toplevel_handle, minimized);
    }
    woodland_signal_emit(&view->server->view_changed, view);
    woodland_layer_update_top_layer_visibility(view->server);
    woodland_selfcheck_schedule(view->server, "view_minimized");
}

void woodland_view_set_attention(struct woodland_view *view, bool attention)
{
    if (!view || view->attention == attention) {
        return;
    }
    view->attention = attention;
    woodland_signal_emit(&view->server->view_changed, view);
}

static void xdg_toplevel_request_maximize(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, request_maximize);
    if (!view->xdg_toplevel->base->initialized) {
        return;
    }
    woodland_view_set_maximized(view, view->xdg_toplevel->requested.maximized);
    (void)data;
}

static void xdg_toplevel_request_fullscreen(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, request_fullscreen);
    if (!view->xdg_toplevel->base->initialized) {
        return;
    }
    woodland_view_set_fullscreen(view, view->xdg_toplevel->requested.fullscreen,
                                 view->xdg_toplevel->requested.fullscreen_output);
    (void)data;
}
static void xdg_toplevel_request_minimize(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, request_minimize);
    woodland_view_set_minimized(view, view->xdg_toplevel->requested.minimized);
    (void)data;
}

static void xdg_toplevel_request_show_window_menu(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, request_show_window_menu);
    struct wlr_xdg_toplevel_show_window_menu_event *event = data;
    /*
     * xdg_toplevel.show_window_menu 的 x/y 是相对 wl_surface 原点（含客户端
     * CSD 阴影边距 geometry.x/y），而 view->scene_tree 位于 window geometry 原点，
     * surface_tree 在其内部偏移 (-geometry.x, -geometry.y)。不减去边距会把
     * 窗口菜单向右下多推一个阴影宽度。
     */
    int geo_x = 0, geo_y = 0;
    if (view->xdg_toplevel && view->xdg_toplevel->base) {
        geo_x = view->xdg_toplevel->base->geometry.x;
        geo_y = view->xdg_toplevel->base->geometry.y;
    }
    double lx = (view->scene_tree ? view->scene_tree->node.x : 0) + event->x - geo_x;
    double ly = (view->scene_tree ? view->scene_tree->node.y : 0) + event->y - geo_y;
    woodland_window_menu_show(view, lx, ly);
}

/* ==================== 标题 / app_id / parent / tag ==================== */

/* 客户端/合成器侧销毁句柄时清指针，避免视图销毁时二次释放 */
static void ext_toplevel_handle_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, ext_handle_destroy);
    wl_list_remove(&view->ext_handle_destroy.link);
    view->ext_toplevel_handle = NULL;
    (void)data;
}

/* ext-foreign-toplevel-list 的句柄状态：只有 title/app_id 两项 */
static void ext_toplevel_sync_state(struct woodland_view *view)
{
    if (!view->ext_toplevel_handle) {
        return;
    }
    struct wlr_ext_foreign_toplevel_handle_v1_state state = {
        .title = view->title,
        .app_id = view->app_id,
    };
    wlr_ext_foreign_toplevel_handle_v1_update_state(view->ext_toplevel_handle, &state);
}

void woodland_view_set_title(struct woodland_view *view, const char *title)
{
    char *copy = title ? strdup(title) : NULL;
    if (title && !copy) {
        return;
    }
    free(view->title);
    view->title = copy;
    /* wlroots 的 set_title 不接受 NULL（内部 strdup），空标题就不下发 */
    if (view->toplevel_handle && view->title) {
        wlr_foreign_toplevel_handle_v1_set_title(view->toplevel_handle, view->title);
    }
    ext_toplevel_sync_state(view);
    /* 标题变化时刷新 SSD 标题文本 */
    if (view->ssd) {
        woodland_ssd_update(view);
    }
    woodland_signal_emit(&view->server->view_changed, view);
}

void woodland_view_set_tag(struct woodland_view *view, const char *tag)
{
    char *copy = tag ? strdup(tag) : NULL;
    if (tag && !copy) {
        return;
    }
    free(view->tag);
    view->tag = copy;
}

void woodland_view_set_app_id(struct woodland_view *view, const char *app_id)
{
    char *copy = app_id ? strdup(app_id) : NULL;
    if (app_id && !copy) {
        return;
    }
    free(view->app_id);
    view->app_id = copy;
    if (view->toplevel_handle && view->app_id) {
        wlr_foreign_toplevel_handle_v1_set_app_id(view->toplevel_handle, view->app_id);
    }
    ext_toplevel_sync_state(view);
    if (view->ssd) {
        woodland_ssd_update(view);
    }
    woodland_signal_emit(&view->server->view_changed, view);
}

void woodland_view_set_parent(struct woodland_view *view, struct woodland_view *parent)
{
    view->parent = parent;
    /* 同步 foreign-toplevel parent */
    if (view->toplevel_handle) {
        struct wlr_foreign_toplevel_handle_v1 *parent_handle =
            (parent && parent->toplevel_handle) ? parent->toplevel_handle : NULL;
        wlr_foreign_toplevel_handle_v1_set_parent(view->toplevel_handle, parent_handle);
    }
    woodland_signal_emit(&view->server->view_changed, view);
}

static void xdg_toplevel_set_title(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, set_title);
    woodland_view_set_title(view, view->xdg_toplevel->title);
    (void)data;
}

static void xdg_toplevel_set_app_id(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, set_app_id);
    woodland_view_set_app_id(view, view->xdg_toplevel->app_id);
    (void)data;
}

static void xdg_toplevel_set_parent(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, set_parent);
    struct wlr_xdg_toplevel *parent = view->xdg_toplevel->parent;
    struct woodland_view *parent_view = NULL;
    if (parent && parent->base->data) {
        struct wlr_scene_tree *parent_tree = parent->base->data;
        parent_view = parent_tree->node.data;
    }
    woodland_view_set_parent(view, parent_view);
    (void)data;
}

/* ==================== foreign-toplevel 请求 ==================== */

static void ft_request_activate(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, ft_request_activate);
    woodland_focus_force_activate(view);
    (void)data;
}

static void ft_request_maximize(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, ft_request_maximize);
    struct wlr_foreign_toplevel_handle_v1_maximized_event *event = data;
    woodland_view_set_maximized(view, event->maximized);
}

static void ft_request_fullscreen(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, ft_request_fullscreen);
    struct wlr_foreign_toplevel_handle_v1_fullscreen_event *event = data;
    woodland_view_set_fullscreen(view, event->fullscreen, event->output);
}

static void ft_request_minimize(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, ft_request_minimize);
    struct wlr_foreign_toplevel_handle_v1_minimized_event *event = data;
    woodland_view_set_minimized(view, event->minimized);
}

static void ft_request_close(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, ft_request_close);
    woodland_view_close(view);
    (void)data;
}

bool woodland_view_wants_foreign_toplevel(const struct woodland_view *view)
{
    if (!view) {
        return false;
    }
    if (view->dde_shell.active && (view->dde_shell.skip_flags & 0x2)) {
        return false;
    }
    if (view->type == WOODLAND_VIEW_XDG) {
        return true;
    }
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
        if (!xsurface) {
            return false;
        }
        if (xsurface->override_redirect || view->override_redirect) {
            return false;
        }
        if (xsurface->skip_taskbar) {
            return false;
        }
        if (xsurface->xwm) {
            if (wlr_xwayland_surface_icccm_input_model(xsurface) == WLR_ICCCM_INPUT_MODEL_NONE) {
                return false;
            }
            if (xsurface->window_type_len > 0) {
                bool is_normal_or_dialog =
                    wlr_xwayland_surface_has_window_type(xsurface,
                                                         WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL) ||
                    wlr_xwayland_surface_has_window_type(xsurface,
                                                         WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG);
                if (!is_normal_or_dialog) {
                    return false;
                }
            }
        }
        return true;
    }
#endif
    return true;
}

void woodland_view_finish_handles(struct woodland_view *view)
{
    if (!view) {
        return;
    }
    if (view->toplevel_handle) {
        wl_list_remove(&view->ft_request_activate.link);
        wl_list_remove(&view->ft_request_maximize.link);
        wl_list_remove(&view->ft_request_fullscreen.link);
        wl_list_remove(&view->ft_request_minimize.link);
        wl_list_remove(&view->ft_request_close.link);
        wlr_foreign_toplevel_handle_v1_destroy(view->toplevel_handle);
        view->toplevel_handle = NULL;
    }
    if (view->ext_toplevel_handle) {
        wl_list_remove(&view->ext_handle_destroy.link);
        wlr_ext_foreign_toplevel_handle_v1_destroy(view->ext_toplevel_handle);
        view->ext_toplevel_handle = NULL;
    }
}

/* foreign-toplevel 与 ext-foreign-toplevel-list 句柄：两个后端共用 */
void woodland_view_init_handles(struct woodland_view *view)
{
    if (!view || view->toplevel_handle) {
        return;
    }
    if (!woodland_view_wants_foreign_toplevel(view)) {
        return;
    }
    struct woodland_server *server = view->server;
    if (!server) {
        return;
    }

    if (server->foreign_toplevel_manager) {
        view->toplevel_handle =
            wlr_foreign_toplevel_handle_v1_create(server->foreign_toplevel_manager);
        if (view->toplevel_handle) {
            view->toplevel_handle->data = view;
            woodland_listener_connect(&view->ft_request_activate,
                                      &view->toplevel_handle->events.request_activate,
                                      ft_request_activate, "toplevel_state.request_activate");
            woodland_listener_connect(&view->ft_request_maximize,
                                      &view->toplevel_handle->events.request_maximize,
                                      ft_request_maximize, "toplevel_state.request_maximize");
            woodland_listener_connect(&view->ft_request_fullscreen,
                                      &view->toplevel_handle->events.request_fullscreen,
                                      ft_request_fullscreen, "toplevel_state.request_fullscreen");
            woodland_listener_connect(&view->ft_request_minimize,
                                      &view->toplevel_handle->events.request_minimize,
                                      ft_request_minimize, "toplevel_state.request_minimize");
            woodland_listener_connect(&view->ft_request_close,
                                      &view->toplevel_handle->events.request_close,
                                      ft_request_close, "toplevel_state.request_close");
            if (view->title) {
                wlr_foreign_toplevel_handle_v1_set_title(view->toplevel_handle, view->title);
            }
            if (view->app_id) {
                wlr_foreign_toplevel_handle_v1_set_app_id(view->toplevel_handle, view->app_id);
            }
            if (woodland_view_is_maximized(view)) {
                wlr_foreign_toplevel_handle_v1_set_maximized(view->toplevel_handle, true);
            }
            if (woodland_view_is_fullscreen(view)) {
                wlr_foreign_toplevel_handle_v1_set_fullscreen(view->toplevel_handle, true);
            }
            if (woodland_view_is_minimized(view)) {
                wlr_foreign_toplevel_handle_v1_set_minimized(view->toplevel_handle, true);
            }
            if (view->activated) {
                wlr_foreign_toplevel_handle_v1_set_activated(view->toplevel_handle, true);
            }
            if (view->parent && view->parent->toplevel_handle) {
                wlr_foreign_toplevel_handle_v1_set_parent(view->toplevel_handle,
                                                          view->parent->toplevel_handle);
            }
        }
    }

    /* ext-foreign-toplevel-list-v1 句柄：截图/任务栏类客户端（lswt、grim -T）用。
     * handle->data 指回 view，capture 模块据它建「按窗口取源」。 */
    if (server->ext_toplevel_list) {
        struct wlr_ext_foreign_toplevel_handle_v1_state state = {
            .title = view->title,
            .app_id = view->app_id,
        };
        view->ext_toplevel_handle =
            wlr_ext_foreign_toplevel_handle_v1_create(server->ext_toplevel_list, &state);
        if (view->ext_toplevel_handle) {
            view->ext_toplevel_handle->data = view;
            woodland_listener_connect(&view->ext_handle_destroy,
                                      &view->ext_toplevel_handle->events.destroy,
                                      ext_toplevel_handle_destroy, "toplevel_state.destroy");
        }
    }
    woodland_view_update_outputs(view);
}

void woodland_view_update_taskbar_presence(struct woodland_view *view)
{
    if (!view || !view->server) {
        return;
    }
    bool wants = view->mapped && woodland_view_wants_foreign_toplevel(view);
    if (wants) {
        if (!view->toplevel_handle) {
            woodland_view_init_handles(view);
            woodland_signal_emit(&view->server->view_mapped, view);
        }
    } else {
        if (view->toplevel_handle) {
            woodland_signal_emit(&view->server->view_unmapped, view);
            woodland_view_finish_handles(view);
        }
    }
}

void woodland_view_update_outputs(struct woodland_view *view)
{
    if (!view || !view->server) {
        return;
    }
    struct woodland_server *server = view->server;

    /*
     * 1. 计算窗口当前相交的 outputs 位掩码（labwc 同款差量闸门）
     */
    uint64_t new_outputs = 0;
    if (view->mapped && server->output_layout) {
        struct woodland_output *wo;
        int idx = 0;
        wl_list_for_each(wo, &server->outputs, link)
        {
            if (!wo->wlr_output) {
                continue;
            }
            if (wo->id_bit == 0) {
                wo->id_bit = (idx < 64) ? (1ULL << idx) : 1ULL;
            }
            idx++;
            if (woodland_view_on_output(view, wo->wlr_output)) {
                new_outputs |= wo->id_bit;
            }
        }
    }

    bool outputs_changed = (new_outputs != view->outputs) || !view->outputs_initialized;
    view->outputs = new_outputs;
    view->outputs_initialized = true;

    /*
     * 2. 只有当所属输出真正发生变动时，才广播状态并更新 foreign-toplevel output 列表。
     * 同屏内微小平移跳过无谓的协议广播与几何求交，彻底消除高频拖动下的事件循环阻塞。
     */
    if (outputs_changed) {
        woodland_signal_emit(&server->view_changed, view);
        if (woodland_view_is_fullscreen(view)) {
            woodland_layer_update_top_layer_visibility(server);
        }
        if (view->toplevel_handle && server->output_layout) {
            struct woodland_output *wo;
            wl_list_for_each(wo, &server->outputs, link)
            {
                if (!wo->wlr_output) {
                    continue;
                }
                if (new_outputs & wo->id_bit) {
                    wlr_foreign_toplevel_handle_v1_output_enter(view->toplevel_handle, wo->wlr_output);
                } else {
                    wlr_foreign_toplevel_handle_v1_output_leave(view->toplevel_handle, wo->wlr_output);
                }
            }
        }
    }

    /* 3. X11 滤波与 SSD 缩放：内部自带有 scale 比对闸门 */
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND && server->xwayland_scale_filter_hook) {
        server->xwayland_scale_filter_hook(view);
    }
#endif
    if (view->ssd) {
        struct woodland_output *wo = woodland_output_for_view(view);
        float current_scale = 1.0f;
        if (wo && wo->wlr_output && wo->wlr_output->scale > 0.0f) {
            current_scale = wo->wlr_output->scale;
        }
        if (woodland_ssd_get_scale(view) != current_scale) {
            woodland_ssd_update(view);
        }
    }
}

bool woodland_view_on_output(struct woodland_view *view, struct wlr_output *output)
{
    if (!view || !view->server || !output) {
        return false;
    }
    /* 没 map 的窗口不属于任何输出：它的位置只是"下次摆在哪"的草稿 */
    if (!view->mapped) {
        return false;
    }
    struct wlr_box box = {0};
    woodland_view_outer_box(view, &box);
    if (box.width > 0 && box.height > 0) {
        return view->server->output_layout &&
               wlr_output_layout_intersects(view->server->output_layout, output, &box);
    }
    /* 外框还没算出来（刚 map、客户端还没提交内容）：退到"窗口所属输出"。
     * 不这么做会得到"这个窗口哪个输出都不在"的短暂真空，Dock 那一侧的
     * output_enter 就永远补不上了。 */
    struct woodland_output *wo = woodland_output_for_view(view);
    return wo && wo->wlr_output == output;
}

/* ==================== 监听器注册 ==================== */

void shell_toplevel_state_attach(struct woodland_view *view)
{
    woodland_listener_connect(&view->request_maximize, &view->xdg_toplevel->events.request_maximize,
                              xdg_toplevel_request_maximize, "toplevel_state.request_maximize");
    woodland_listener_connect(&view->request_fullscreen,
                              &view->xdg_toplevel->events.request_fullscreen,
                              xdg_toplevel_request_fullscreen, "toplevel_state.request_fullscreen");
    woodland_listener_connect(&view->request_minimize, &view->xdg_toplevel->events.request_minimize,
                              xdg_toplevel_request_minimize, "toplevel_state.request_minimize");
    woodland_listener_connect(&view->request_show_window_menu,
                              &view->xdg_toplevel->events.request_show_window_menu,
                              xdg_toplevel_request_show_window_menu,
                              "toplevel_state.request_show_window_menu");
    woodland_listener_connect(&view->set_title, &view->xdg_toplevel->events.set_title,
                              xdg_toplevel_set_title, "toplevel_state.set_title");
    woodland_listener_connect(&view->set_app_id, &view->xdg_toplevel->events.set_app_id,
                              xdg_toplevel_set_app_id, "toplevel_state.set_app_id");
    woodland_listener_connect(&view->set_parent, &view->xdg_toplevel->events.set_parent,
                              xdg_toplevel_set_parent, "toplevel_state.set_parent");
}
