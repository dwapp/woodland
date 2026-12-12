// SPDX-License-Identifier: GPL-2.0-only
/*
 * 合成器动作层：所有“用户/客户端想改变窗口状态”的请求在这里执行。
 *
 * 协议适配器只做协议枚举 → `enum woodland_action` 的翻译；菜单、seat、IPC
 * 也只构造 request。这样窗口动作的校验、光标落点、工作区边界和浮层开关
 * 只有一份实现，protocol 不再需要 include window_menu/multitask 等 UI 头。
 */
#include <wayland-server-core.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/util/edges.h>

#include "action.h"
#include "focus.h"
#include "layout.h"
#include "magnifier.h"
#include "multitask_view.h"
#include "output.h"
#include "placement.h"
#include "scene.h"
#include "shell_internal.h"
#include "show_desktop.h"
#include "ssd.h"
#include "trace.h"
#include "view.h"
#include "window_menu.h"
#include "window_switcher.h"
#include "woodland.h"
#include "workspace.h"

static struct woodland_view *action_resolve_view(struct woodland_server *server,
                                                 const struct woodland_action_request *req)
{
    struct woodland_view *view = req->view;
    if (!view) {
        view = woodland_focus_current(server);
    }
    return (view && view->mapped) ? view : NULL;
}

/* 菜单里的“移动/缩放”没有按住鼠标，需要把光标放到可拖拽的位置 */
static void action_warp_for_interactive(struct woodland_server *server,
                                        struct woodland_view *view, bool resize)
{
    if (!server->cursor) {
        return;
    }
    struct wlr_box content;
    woodland_view_content_box(view, &content);
    struct woodland_ssd_margins margins;
    woodland_ssd_get_margins(view, &margins);
    int node_x = view->scene_tree ? view->scene_tree->node.x : 0;
    int node_y = view->scene_tree ? view->scene_tree->node.y : 0;
    double x = node_x + content.x + content.width / 2.0;
    double y = node_y + content.y - margins.top / 2.0;
    if (resize) {
        x = node_x + content.x + content.width + margins.right;
        y = node_y + content.y + content.height + margins.bottom;
    }
    wlr_cursor_warp(server->cursor, NULL, x, y);
}

static enum woodland_action_result action_move_to_output(struct woodland_view *view,
                                                         struct woodland_output *target)
{
    if (!target || !target->wlr_output) {
        return WOODLAND_ACTION_REJECTED;
    }
    struct woodland_server *server = view->server;
    struct wlr_box workarea = {0};
    woodland_output_workarea(target, &workarea);
    if (woodland_view_mode(view) != WOODLAND_VIEW_MODE_NORMAL) {
        shell_view_move_restore_position(view, workarea.x + 50, workarea.y + 50);
        if (!woodland_view_transition_ok(
                woodland_view_set_mode(view, woodland_view_mode(view), target->wlr_output))) {
            return WOODLAND_ACTION_REJECTED;
        }
    } else {
        if (view->snapped_edges != 0) {
            woodland_view_clear_snap(view);
        }
        struct woodland_ssd_margins margins;
        woodland_ssd_get_margins(view, &margins);
        struct wlr_box cur;
        woodland_view_content_box(view, &cur);
        int outer_w = cur.width + margins.left + margins.right;
        int outer_h = cur.height + margins.top + margins.bottom;
        struct wlr_box new_box = {
            .x = workarea.x + (workarea.width - outer_w) / 2,
            .y = workarea.y + (workarea.height - outer_h) / 2,
            .width = outer_w,
            .height = outer_h,
        };
        woodland_view_apply_outer_geometry(view, &new_box);
        shell_view_schedule_configure(view);
        woodland_view_sync_visuals(view);
    }
    woodland_view_update_outputs(view);
    /* 跨输出移动时，工作区归属也要跟着目标输出走，否则视图会留在原输出的组里。 */
    struct woodland_workspace *target_ws =
        woodland_workspace_active_for_output(server, target);
    if (target_ws) {
        woodland_workspace_move_view(view, target_ws);
    }
    woodland_focus_view(view, true);
    return WOODLAND_ACTION_OK;
}

enum woodland_action_result woodland_action_run(struct woodland_server *server,
                                                const struct woodland_action_request *req)
{
    if (!server || !req) {
        return WOODLAND_ACTION_REJECTED;
    }

    switch (req->action) {
    case WOODLAND_ACTION_MAXIMIZE:
    case WOODLAND_ACTION_MINIMIZE:
    case WOODLAND_ACTION_FULLSCREEN:
    case WOODLAND_ACTION_ALWAYS_ON_TOP:
    case WOODLAND_ACTION_CLOSE:
    case WOODLAND_ACTION_MOVE:
    case WOODLAND_ACTION_RESIZE:
    case WOODLAND_ACTION_SHOW_WINDOW_MENU:
    case WOODLAND_ACTION_MOVE_TO_OUTPUT:
    case WOODLAND_ACTION_MOVE_TO_WORKSPACE:
    case WOODLAND_ACTION_MOVE_TO_PREV_WORKSPACE:
    case WOODLAND_ACTION_MOVE_TO_NEXT_WORKSPACE:
    case WOODLAND_ACTION_TILE:
    case WOODLAND_ACTION_FOCUS: {
        struct woodland_view *view = action_resolve_view(server, req);
        if (!view) {
            return WOODLAND_ACTION_NO_VIEW;
        }

        switch (req->action) {
        case WOODLAND_ACTION_MAXIMIZE:
            return woodland_view_transition_ok(woodland_view_set_maximized(view, req->enable))
                       ? WOODLAND_ACTION_OK
                       : WOODLAND_ACTION_REJECTED;
        case WOODLAND_ACTION_MINIMIZE:
            woodland_view_set_minimized(view, req->enable);
            return WOODLAND_ACTION_OK;
        case WOODLAND_ACTION_FULLSCREEN:
            return woodland_view_transition_ok(
                       woodland_view_set_fullscreen(view, req->enable, req->fullscreen_output))
                       ? WOODLAND_ACTION_OK
                       : WOODLAND_ACTION_REJECTED;
        case WOODLAND_ACTION_ALWAYS_ON_TOP:
            woodland_view_set_always_on_top(view, req->enable);
            return WOODLAND_ACTION_OK;
        case WOODLAND_ACTION_CLOSE:
            woodland_view_close(view);
            return WOODLAND_ACTION_OK;
        case WOODLAND_ACTION_MOVE:
            if (req->warp_cursor) {
                action_warp_for_interactive(server, view, false);
            }
            woodland_view_begin_interactive(view, WOODLAND_CURSOR_MOVE, 0);
            return WOODLAND_ACTION_OK;
        case WOODLAND_ACTION_RESIZE:
            if (req->warp_cursor) {
                action_warp_for_interactive(server, view, true);
            }
            woodland_view_begin_interactive(view, WOODLAND_CURSOR_RESIZE,
                                            WLR_EDGE_BOTTOM | WLR_EDGE_RIGHT);
            return WOODLAND_ACTION_OK;
        case WOODLAND_ACTION_SHOW_WINDOW_MENU:
            if (woodland_window_menu_is_active(server)) {
                woodland_window_menu_hide(server);
                return WOODLAND_ACTION_OK;
            }
            if (!woodland_view_is_floating(view)) {
                return WOODLAND_ACTION_REJECTED;
            }
            woodland_window_menu_show_for_view(view);
            return WOODLAND_ACTION_OK;
        case WOODLAND_ACTION_MOVE_TO_OUTPUT:
            return action_move_to_output(view, req->output);
        case WOODLAND_ACTION_MOVE_TO_WORKSPACE:
            if (!req->workspace) {
                return WOODLAND_ACTION_NO_WORKSPACE;
            }
            if (view->workspace != req->workspace) {
                woodland_view_move_to_workspace(view, req->workspace, true);
            }
            return WOODLAND_ACTION_OK;
        case WOODLAND_ACTION_MOVE_TO_PREV_WORKSPACE:
        case WOODLAND_ACTION_MOVE_TO_NEXT_WORKSPACE: {
            bool next = req->action == WOODLAND_ACTION_MOVE_TO_NEXT_WORKSPACE;
            struct woodland_workspace *target = woodland_workspace_adjacent(server, next);
            if (!target) {
                return WOODLAND_ACTION_NO_WORKSPACE;
            }
            woodland_view_move_to_workspace(view, target, true);
            return WOODLAND_ACTION_OK;
        }
        case WOODLAND_ACTION_TILE:
            return woodland_view_transition_ok(
                       woodland_view_set_snap(view, req->tile_edges, NULL))
                       ? WOODLAND_ACTION_OK
                       : WOODLAND_ACTION_REJECTED;
        case WOODLAND_ACTION_FOCUS:
            if (req->force_focus) {
                return woodland_focus_force_activate(view) ? WOODLAND_ACTION_OK
                                                           : WOODLAND_ACTION_REJECTED;
            }
            /* 普通聚焦沿用 focus_view 的语义：切换工作区、恢复最小化后再聚焦 */
            woodland_focus_view(view, true);
            return WOODLAND_ACTION_OK;
        default:
            break;
        }
        break;
    }
    case WOODLAND_ACTION_WORKSPACE_SWITCH:
        if (!req->workspace) {
            return WOODLAND_ACTION_NO_WORKSPACE;
        }
        woodland_workspace_switch(server, req->workspace);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_WORKSPACE_PREV:
    case WOODLAND_ACTION_WORKSPACE_NEXT: {
        bool next = req->action == WOODLAND_ACTION_WORKSPACE_NEXT;
        struct woodland_workspace *target = woodland_workspace_adjacent(server, next);
        if (!target) {
            return WOODLAND_ACTION_NO_WORKSPACE;
        }
        woodland_workspace_switch(server, target);
        return WOODLAND_ACTION_OK;
    }
    case WOODLAND_ACTION_MULTITASK_OPEN:
        woodland_multitask_view_open(server);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_MULTITASK_CLOSE:
        woodland_multitask_view_close(server, false);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_MULTITASK_TOGGLE:
        woodland_multitask_view_toggle(server);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_SHOW_DESKTOP_TOGGLE:
        return woodland_show_desktop_toggle(server) ? WOODLAND_ACTION_OK
                                                    : WOODLAND_ACTION_NO_VIEW;
    case WOODLAND_ACTION_FOCUS_NONE:
        woodland_focus_none(server);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_WINDOW_SWITCHER: {
        /*
         * begin() 自己挡掉锁屏、多任务视图开着、拖拽/缩放进行中、以及
         * 一个候选都没有这几种情况；它返回 false 时调用方（协议/seat）
         * 不该把这一下按键吞掉。同 app 变体额外要求过滤后至少两个候选。
         */
        bool opened = req->same_app ? woodland_window_switcher_begin_same_app(server, req->enable)
                                    : woodland_window_switcher_begin(server, req->enable);
        return opened ? WOODLAND_ACTION_OK : WOODLAND_ACTION_NO_VIEW;
    }
    case WOODLAND_ACTION_LAYOUT_SET: {
        /*
         * 目标工作区：显式指定优先，否则当前活动工作区。stacking 也允许切
         * （那是"退回浮动"的正常出口），所以这里不做 UNSUPPORTED 判定。
         */
        struct woodland_workspace *ws = req->workspace ? req->workspace
                                                        : server->active_workspace;
        if (!ws) {
            return WOODLAND_ACTION_NO_WORKSPACE;
        }
        if (req->layout_mode >= (uint32_t)WOODLAND_LAYOUT_MODE_COUNT) {
            return WOODLAND_ACTION_UNSUPPORTED;
        }
        woodland_workspace_layout_set_mode(ws, (enum woodland_layout_mode)req->layout_mode);
        /*
         * 切入 monocle 时焦点并没有变化，woodland_focus_view() 不会再来抬一次；
         * 这里主动把当前焦点成员抬到重叠窗口的最上层。
         */
        if (req->layout_mode == WOODLAND_LAYOUT_MONOCLE && server->focused_view &&
            server->focused_view->workspace == ws &&
            woodland_layout_view_is_tiled(server->focused_view)) {
            woodland_view_raise(server->focused_view);
        }
        woodland_trace_add("layout", 0, "ws=%s mode=%s", ws->name,
                           woodland_layout_mode_name(woodland_layout_mode(&ws->layout)));
        return WOODLAND_ACTION_OK;
    }
    case WOODLAND_ACTION_LAYOUT_FOCUS_DIR: {
        struct woodland_view *from = action_resolve_view(server, req);
        if (!from || !from->workspace) {
            return WOODLAND_ACTION_NO_VIEW;
        }
        struct woodland_layout *layout = &from->workspace->layout;
        /*
         * stacking 不排几何、没有"布局邻居"：返回 UNSUPPORTED 而不是 NO_VIEW，
         * 让快捷键适配器知道"这个动作在这台机器上不适用"，从而把按键放行。
         */
        if (woodland_layout_mode(layout) == WOODLAND_LAYOUT_STACKING) {
            return WOODLAND_ACTION_UNSUPPORTED;
        }
        struct woodland_view *target =
            woodland_layout_neighbor(layout, from, req->horizontal, req->forward);
        if (!target) {
            /* 到边界：没有可移的邻居，按"不能执行的动作直接忽略"处理。 */
            return WOODLAND_ACTION_REJECTED;
        }
        woodland_focus_view(target, true);
        return WOODLAND_ACTION_OK;
    }
    case WOODLAND_ACTION_MAGNIFIER_ZOOM_IN:
        woodland_magnifier_zoom(server, +1);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_MAGNIFIER_ZOOM_OUT:
        woodland_magnifier_zoom(server, -1);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_MAGNIFIER_RESET:
        woodland_magnifier_close(server);
        return WOODLAND_ACTION_OK;
    default:
        return WOODLAND_ACTION_UNSUPPORTED;
    }
    return WOODLAND_ACTION_UNSUPPORTED;
}

bool woodland_action_show_desktop_is_active(const struct woodland_server *server)
{
    return woodland_show_desktop_is_active(server);
}