// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口元信息与协议句柄适配：标题、app_id、tag、parent，
 * XDG / foreign-toplevel 的请求事件分发，以及句柄生命周期与输出归属同步。
 *
 * 呈现、激活/注意、置顶与工作区状态转换及统一投影见 view_state.c。
 */
#include "config.h"

#include <stdlib.h>
#include <string.h>

#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_xdg_shell.h>

#include "scene.h"

#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "focus.h"
#include "layer.h"
#include "layout.h"
#include "output.h"
#include "rule_apply.h"
#include "shell_internal.h"
#include "ssd.h"
#include "util/listener.h"
#include "trace.h"
#include "view.h"
#include "popup.h"
#include "window_menu.h"
#include "woodland.h"

/* ==================== 协议请求分发 ==================== */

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

enum woodland_view_tag_kind woodland_view_tag_kind_from_string(const char *tag)
{
    if (!tag) {
        return WOODLAND_VIEW_TAG_NONE;
    }
    /*
     * 优先级链与 treeland 一致：privileged-overlay → im-candidate-panel → snap-mask。
     * 客户端实际上只会设一个 tag；按链取第一个命中，是为了"未来出现多 tag
     * 协议"时行为仍然确定，而不是取决于字符串比较的先后。
     */
    if (strcmp(tag, WOODLAND_TAG_PRIVILEGED_OVERLAY) == 0) {
        return WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY;
    }
    if (strcmp(tag, WOODLAND_TAG_IM_CANDIDATE_PANEL) == 0) {
        return WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL;
    }
    if (strcmp(tag, WOODLAND_TAG_SNAP_MASK) == 0) {
        return WOODLAND_VIEW_TAG_SNAP_MASK;
    }
    return WOODLAND_VIEW_TAG_NONE;
}

void woodland_view_set_tag(struct woodland_view *view, const char *tag)
{
    if (!view) {
        return;
    }
    char *copy = tag ? strdup(tag) : NULL;
    if (tag && !copy) {
        return;
    }
    bool changed = (view->tag == NULL) != (copy == NULL) ||
                   (copy && view->tag && strcmp(view->tag, copy) != 0);
    free(view->tag);
    view->tag = copy;
    view->tag_kind = woodland_view_tag_kind_from_string(view->tag);

    /*
     * tag 会改变层级、场景树归属、可聚焦性与列表可见性，所以它必须像
     * title/app_id 一样广播 view_changed —— 这是原实现漏掉的一环，导致
     * "协议绑上了但什么都没发生"。
     */
    woodland_view_sync_special_state(view);
    if (changed) {
        woodland_trace_add("tag", view->id, "kind=%d tag=%s", view->tag_kind,
                           view->tag ? view->tag : "(null)");
        /*
         * tag 也是规则的一个匹配条件（match.tag），所以 tag 变化必须重求值：
         * 否则"我 tag 设上了，但规则当初按无 tag 求值的结果一直生效"，
         * 而 first_map 之后 tag 才到达是常态（协议 set_tag 往往晚于 map）。
         */
        woodland_view_rules_reeval(view);
        woodland_signal_emit(&view->server->view_changed, view);
    }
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

void woodland_view_set_pending_icon(struct woodland_view *view, const char *name,
                                    const struct woodland_icon_buffer_input *buffers,
                                    size_t buffer_count)
{
    if (!view || view->destroying) {
        return;
    }
    woodland_view_icon_set_pending(&view->icon, name, buffers, buffer_count);
}

void woodland_view_commit_icon(struct woodland_view *view)
{
    if (!view || view->destroying) {
        return;
    }
    if (!woodland_view_icon_commit(&view->icon)) {
        return;
    }
    woodland_trace_add("icon", view->id, "name=%s buffers=%zu",
                       view->icon.name ? view->icon.name : "(null)", view->icon.buffer_count);
    if (view->ssd) {
        woodland_ssd_update(view);
    }
    if (view->server) {
        woodland_signal_emit(&view->server->view_changed, view);
    }
}

void woodland_view_set_icon(struct woodland_view *view, const char *name,
                            const struct woodland_icon_buffer_input *buffers,
                            size_t buffer_count)
{
    if (!view || view->destroying) {
        return;
    }
    woodland_view_set_pending_icon(view, name, buffers, buffer_count);
    woodland_view_commit_icon(view);
}

static bool view_has_ancestor(const struct woodland_view *view,
                              const struct woodland_view *candidate)
{
    const struct woodland_view *cur = view;
    for (int i = 0; i < 64 && cur; i++) {
        if (cur == candidate) {
            return true;
        }
        cur = cur->parent;
    }
    return false;
}

static struct woodland_output *view_sync_output_with_parent(struct woodland_view *view,
                                                            struct woodland_view *parent,
                                                            struct woodland_output *parent_wo)
{
    if (!view || !parent || !view->mapped || !parent->mapped || !view->scene_tree ||
        !parent->scene_tree) {
        return NULL;
    }
    if (!parent_wo) {
        parent_wo = woodland_output_for_view(parent);
    }
    if (!parent_wo) {
        return NULL;
    }
    struct woodland_output *view_wo = woodland_output_for_view(view);
    if (view_wo == parent_wo) {
        return parent_wo;
    }

    enum woodland_view_mode mode = woodland_view_mode(view);
    if (mode != WOODLAND_VIEW_MODE_NORMAL) {
        if (parent_wo->wlr_output &&
            woodland_view_transition_ok(
                woodland_view_set_mode(view, mode, parent_wo->wlr_output))) {
            struct wlr_box workarea = {0};
            woodland_output_workarea(parent_wo, &workarea);
            if (view->presentation.restore_geometry_valid &&
                workarea.width > 0 && workarea.height > 0) {
                struct woodland_ssd_margins margins = {0};
                woodland_ssd_get_margins_for_mode(view, WOODLAND_VIEW_MODE_NORMAL, &margins);
                struct wlr_box outer = {
                    .x = workarea.x + 50 - margins.left,
                    .y = workarea.y + 50 - margins.top,
                    .width = view->presentation.restore_geometry.width + margins.left +
                             margins.right,
                    .height = view->presentation.restore_geometry.height + margins.top +
                              margins.bottom,
                };
                woodland_box_constrain(&outer, &workarea);
                view->presentation.restore_geometry.x = outer.x + margins.left;
                view->presentation.restore_geometry.y = outer.y + margins.top;
            }
            return parent_wo;
        }
        return view_wo;
    }
    if (view->snapped_edges != 0) {
        if (woodland_view_transition_ok(
                woodland_view_set_snap(view, view->snapped_edges, parent_wo))) {
            return parent_wo;
        }
        return view_wo;
    }
    if (woodland_layout_view_is_tiled(view)) {
        return view_wo;
    }

    struct wlr_box area = {0};
    woodland_output_workarea(parent_wo, &area);
    if (area.width <= 0 || area.height <= 0) {
        return view_wo;
    }
    struct woodland_ssd_margins margins = {0};
    woodland_ssd_get_margins(view, &margins);
    struct wlr_box content = {0};
    woodland_view_content_box(view, &content);
    struct wlr_box parent_outer = {0};
    woodland_view_outer_box(parent, &parent_outer);
    struct wlr_box geometry = {0};
    woodland_view_center_on(&parent_outer, content.width, content.height, &margins, &area,
                            &geometry);
    wlr_scene_node_set_position(&view->scene_tree->node, geometry.x, geometry.y);
    woodland_view_update_outputs(view);
    woodland_view_sync_visuals(view);
    woodland_view_sync_bounds(view);
    woodland_trace_add("place", view->id, "reparent on parent=%u %dx%d at %d,%d",
                       parent->id, content.width, content.height, geometry.x, geometry.y);
    return parent_wo;
}

struct descendant_entry {
    struct woodland_view *view;
    struct woodland_output *wo;
    size_t parent_idx;
};

static bool array_contains_view(const struct wl_array *arr, const struct woodland_view *target)
{
    const struct descendant_entry *it;
    wl_array_for_each(it, arr) {
        if (it->view == target) {
            return true;
        }
    }
    return false;
}

static void view_sync_descendants_workspace_and_output(struct woodland_view *root,
                                                       struct woodland_output *root_wo)
{
    if (!root || !root->server || !root->server->views.next) {
        return;
    }
    struct wl_array queue;
    wl_array_init(&queue);
    struct descendant_entry *entry = wl_array_add(&queue, sizeof(*entry));
    if (!entry) {
        wl_array_release(&queue);
        return;
    }
    *entry = (struct descendant_entry){
        .view = root,
        .wo = root_wo,
        .parent_idx = 0,
    };

    size_t count = 1;
    for (size_t idx = 0; idx < count && count < 64; idx++) {
        struct descendant_entry *items = queue.data;
        struct woodland_view *cur = items[idx].view;
        struct woodland_view *it;
        wl_list_for_each(it, &root->server->views, link) {
            if (count >= 64) {
                break;
            }
            if (it->parent != cur || !it->mapped || it->destroying ||
                woodland_view_tag_is_special(it) || array_contains_view(&queue, it)) {
                continue;
            }
            entry = wl_array_add(&queue, sizeof(*entry));
            if (!entry) {
                break;
            }
            *entry = (struct descendant_entry){
                .view = it,
                .wo = NULL,
                .parent_idx = idx,
            };
            count++;
        }
    }

    struct descendant_entry *items = queue.data;
    for (size_t idx = 1; idx < count; idx++) {
        struct woodland_view *desc = items[idx].view;
        struct woodland_output *parent_wo = items[items[idx].parent_idx].wo;
        if (desc->parent && desc->parent->workspace &&
            desc->workspace != desc->parent->workspace) {
            woodland_view_move_to_workspace(desc, desc->parent->workspace, false);
        }
        items[idx].wo = view_sync_output_with_parent(desc, desc->parent, parent_wo);
    }
    wl_array_release(&queue);
}

void woodland_view_set_parent(struct woodland_view *view, struct woodland_view *parent)
{
    if (!view || view->destroying) {
        return;
    }
    if (parent && (parent == view || parent->destroying || view_has_ancestor(parent, view))) {
        parent = NULL;
    }
    if (view->parent == parent) {
        return;
    }
    enum woodland_view_layer old_layer = woodland_view_get_layer(view);
    view->parent = parent;
    /* 同步 foreign-toplevel parent */
    if (view->toplevel_handle) {
        struct wlr_foreign_toplevel_handle_v1 *parent_handle =
            (parent && parent->toplevel_handle) ? parent->toplevel_handle : NULL;
        wlr_foreign_toplevel_handle_v1_set_parent(view->toplevel_handle, parent_handle);
    }
    woodland_trace_add("parent", view->id, "parent=%u mapped=%d",
                       parent ? parent->id : 0, view->mapped ? 1 : 0);
    if (view->mapped) {
        /* 跨工作区对齐：已映射子窗口挂到父窗口后跟随至父窗口所在工作区（特判 tag 窗口除外） */
        if (parent && parent->mapped && parent->workspace &&
            view->workspace != parent->workspace && !woodland_view_tag_is_special(view)) {
            woodland_view_move_to_workspace(view, parent->workspace, false);
        }
        /* parent / parent_app_id 是窗口规则条件，变化后重新求值（内部已触发工作区布局重排） */
        woodland_view_rules_reeval(view);
        /* 规则求值确定最终 SSD 边距与浮动状态后，若父窗口在另一输出则同步几何并同步后代分支 */
        if (parent && parent->mapped && !woodland_view_tag_is_special(view)) {
            struct woodland_output *dest_wo = view_sync_output_with_parent(view, parent, NULL);
            view_sync_descendants_workspace_and_output(view, dest_wo);
        }
        enum woodland_view_layer new_layer = woodland_view_get_layer(view);
        /* 挂接时压在父窗口之上；解绑导致有效层回落时同样重栈，避免滞留在置顶层 */
        if ((parent && parent->mapped) || new_layer != old_layer) {
            woodland_view_restack(view);
        }
    } else {
        /* 未映射阶段仅更新规则策略快照（first_map 会统一应用） */
        woodland_view_rules_reeval(view);
    }
    if (view->server) {
        woodland_signal_emit(&view->server->view_changed, view);
    }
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
    if (parent && parent->base && parent->base->data) {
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
    /*
     * tag 特判窗口不进任务栏/切换器/多任务：它们在 treeland 里是"壳体的一部分"
     * 而不是用户窗口。跳过判定必须放在按后端分支之前——否则会先被 XDG 分支
     * 直接 return true 吃掉。
     */
    if (view->tag_kind != WOODLAND_VIEW_TAG_NONE) {
        return false;
    }
    /*
     * 规则 skip_taskbar = true：xdg-shell 没有客户端可设的 skip_taskbar 请求，
     * 规则的"不进任务栏"只能落在这里。只认 TRUE：FALSE 表示"不干预"而不是
     * "强制进任务栏"，不能覆盖客户端自己设的 X11 skip_taskbar / window_type。
     */
    if (view->policy.skip_taskbar == WOODLAND_TRI_TRUE) {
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
            shell_view_sync_foreign_toplevel_presentation(view);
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
    view->outputs_initialized = false;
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
    if (view->mapped) {
        woodland_view_sync_bounds(view);
        /* 视图移动/缩放/输出归属变化后，popup 容器跟随并重新约束 reactive popup */
        woodland_view_sync_popups(view);
    }

    /* 3. X11 滤波与 SSD 缩放：内部自带有 scale 比对闸门 */
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND && server->hooks.xwayland &&
        server->hooks.xwayland->update_scale_filter) {
        server->hooks.xwayland->update_scale_filter(view);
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
