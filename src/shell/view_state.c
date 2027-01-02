// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口状态写入与统一投影（Window State & Projection）。
 *
 * 收口窗口四维模型除基础生命周期外的主状态写入入口：
 *   1. Presentation：mode（NORMAL / MAXIMIZED / FULLSCREEN）与 minimized 正交管理；
 *   2. Focus：activated 与 attention 的状态写入及向客户端/SSD/FT 的统一投影；
 *   3. Placement / Snap：跨工作区/跨输出迁移、always_on_top / DDE 角色同步与贴边状态写入/清理；
 *   4. 状态变化或显式同步时，向 Scene、XDG / XWayland 协议、Foreign Toplevel、
 *      SSD/Effects 视觉装饰、输出归属、view_changed 与顶层 Layer Shell 做统一投影。
 */
#include "config.h"

#include <stdlib.h>

#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/edges.h>

#include "scene.h"

#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "effect.h"
#include "focus.h"
#include "layer.h"
#include "layout.h"
#include "multitask_view.h"
#include "output.h"
#include "placement.h"
#include "selfcheck.h"
#include "session_lock.h"
#include "shell_internal.h"
#include "show_desktop.h"
#include "ssd.h"
#include "trace.h"
#include "view.h"
#include "view_anim.h"
#include "window_switcher.h"
#include "woodland.h"
#include "workspace.h"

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
    /* 从已贴边进入最大化/全屏：保留最初的浮动几何而非半屏/四分之一屏矩形 */
    if (view->snapped_edges != 0 && view->snap_saved_geometry.width > 0 &&
        view->snap_saved_geometry.height > 0) {
        struct woodland_ssd_margins margins = {0};
        woodland_ssd_get_margins_for_mode(view, WOODLAND_VIEW_MODE_NORMAL, &margins);
        int cw = view->snap_saved_geometry.width - margins.left - margins.right;
        int ch = view->snap_saved_geometry.height - margins.top - margins.bottom;
        if (cw < 1) {
            cw = 1;
        }
        if (ch < 1) {
            ch = 1;
        }
        state->restore_geometry = (struct wlr_box){
            .x = view->snap_saved_geometry.x + margins.left,
            .y = view->snap_saved_geometry.y + margins.top,
            .width = cw,
            .height = ch,
        };
        state->restore_geometry_valid = true;
        return;
    }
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

static void view_move_restore_position(struct woodland_view *view, int x, int y)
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
    /* 客户端 commit 会让 wlroots 重写 buffer opacity/dest_size：动画中途补写一次 */
    woodland_view_anim_sync_opacity(view);
    woodland_view_anim_sync_resize(view);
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
    struct wlr_scene_node *root = woodland_view_root_node(view);
    if (woodland_view_is_minimized(view)) {
        /* 淡出由动画接管，结束后才 disable；动画关闭时立即隐藏（与今天一致） */
        if (!woodland_view_anim_begin_hide(view)) {
            wlr_scene_node_set_enabled(root, false);
        }
        return;
    }
    bool was_enabled = root->enabled;
    wlr_scene_node_set_enabled(root, true);
    woodland_view_anim_begin_show(view, was_enabled);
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
        woodland_view_sync_suspended(view);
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
    if (!view || !view->server || view->destroying) {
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

/*
 * 状态写入口把 wants_tiling 的输入改了（mode / minimized / snapped_edges），
 * 成员表必须跟着重建——否则会出现"窗口已经最大化，布局还以为它是平铺成员"，
 * 结果是 SSD 不画、margins 为 0，最大化窗口缩在屏幕中间。
 *
 * 必须在应用几何**之前**调：arrange 里的 sync_decorations 会把 margins 与
 * SSD 对齐到新成员表，后面 apply_outer_geometry 读到的才是对的边距。
 * arrange 幂等，重复调用只是多算一次几何。
 */
static void view_relayout_workspace(struct woodland_view *view)
{
    if (!view || !view->workspace) {
        return;
    }
    woodland_workspace_layout_arrange(view->workspace);
}

void shell_view_reset_detached_state(struct woodland_view *view)
{
    if (!view) {
        return;
    }
    view->attention = false;
    view->pending_snap_edges = 0;
}

void shell_view_refit_for_margin_change(struct woodland_view *view,
                                        struct woodland_output *prev_output,
                                        const struct woodland_ssd_margins *old_margins)
{
    if (!view || !view->server || !view->mapped || view->destroying || !old_margins) {
        return;
    }
    struct woodland_ssd_margins new_margins = {0};
    woodland_ssd_get_margins(view, &new_margins);
    if (old_margins->top == new_margins.top && old_margins->bottom == new_margins.bottom &&
        old_margins->left == new_margins.left && old_margins->right == new_margins.right) {
        return;
    }

    struct woodland_output *wo = prev_output ? prev_output : woodland_output_for_view(view);
    if (woodland_view_is_maximized(view)) {
        struct wlr_box target = woodland_view_maximized_geometry_on(view->server, wo);
        if (target.width > 0 && target.height > 0) {
            woodland_view_apply_outer_geometry(view, &target);
            woodland_view_sync_visuals(view);
        }
    } else if (woodland_view_is_snapped(view) &&
               woodland_view_mode(view) == WOODLAND_VIEW_MODE_NORMAL &&
               !woodland_layout_view_is_tiled(view)) {
        struct wlr_box area = {0}, target = {0};
        if (wo) {
            woodland_output_workarea(wo, &area);
        }
        if (area.width > 0 && area.height > 0 &&
            woodland_snap_tile_box(&area, view->snapped_edges, &target)) {
            woodland_view_apply_outer_geometry(view, &target);
            woodland_view_sync_visuals(view);
        }
    }
}

void woodland_view_refit_for_margin_change(struct woodland_view *view,
                                           const struct woodland_ssd_margins *old_margins)
{
    shell_view_refit_for_margin_change(view, NULL, old_margins);
}

/* xdg-shell v4/v6/v7: configure_bounds、suspended 与 snap constrained 同步 */

void woodland_view_sync_bounds(struct woodland_view *view)
{
    if (!view || !view->server || view->destroying || view->type != WOODLAND_VIEW_XDG ||
        !view->xdg_toplevel || !view->xdg_toplevel->base) {
        return;
    }

    struct woodland_server *server = view->server;
    struct woodland_output *wo = NULL;
    if (view->mapped) {
        wo = woodland_output_for_view(view);
    } else if (view->parent && view->parent->mapped) {
        wo = woodland_output_for_view(view->parent);
    } else if (view->workspace && view->workspace->group && view->workspace->group->output) {
        wo = view->workspace->group->output;
    } else if (server->cursor) {
        wo = woodland_output_at(server, server->cursor->x, server->cursor->y);
    }
    if (!wo) {
        wo = woodland_output_first(server);
    }

    int32_t bounds_w = 0;
    int32_t bounds_h = 0;
    if (wo && wo->wlr_output) {
        struct wlr_box area = {0};
        woodland_output_workarea(wo, &area);
        if (area.width > 0 && area.height > 0) {
            struct woodland_ssd_margins margins = {0};
            bool no_margins =
                (view->tag_kind != WOODLAND_VIEW_TAG_NONE) ||
                woodland_layout_view_is_tiled(view) ||
                (!view->mapped &&
                 woodland_layout_view_would_tile(view, shell_view_target_workspace(view)));
            if (!no_margins) {
                woodland_ssd_get_margins_for_mode(view, WOODLAND_VIEW_MODE_NORMAL, &margins);
            }
            bounds_w = area.width - margins.left - margins.right;
            bounds_h = area.height - margins.top - margins.bottom;
            if (bounds_w < 1) {
                bounds_w = 1;
            }
            if (bounds_h < 1) {
                bounds_h = 1;
            }
        }
    }

    if (!view->bounds_configured && bounds_w == 0 && bounds_h == 0) {
        return;
    }
    if (view->bounds_configured && view->bounds_w == bounds_w && view->bounds_h == bounds_h) {
        return;
    }

    view->bounds_w = bounds_w;
    view->bounds_h = bounds_h;
    view->bounds_configured = true;
    if (view->xdg_toplevel->base->client && view->xdg_toplevel->base->initialized) {
        wlr_xdg_toplevel_set_bounds(view->xdg_toplevel, bounds_w, bounds_h);
    } else {
        view->xdg_toplevel->scheduled.bounds.width = bounds_w;
        view->xdg_toplevel->scheduled.bounds.height = bounds_h;
        view->xdg_toplevel->scheduled.fields |= WLR_XDG_TOPLEVEL_CONFIGURE_BOUNDS;
    }
}

bool woodland_view_should_suspend(const struct woodland_view *view)
{
    if (!view || !view->server || !view->mapped || view->destroying) {
        return false;
    }
    if (view->tag_kind == WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY ||
        view->tag_kind == WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL) {
        return false;
    }
    struct woodland_server *server = view->server;
    if (woodland_session_lock_is_locked(server)) {
        return true;
    }
    if (view->active_capture_count > 0) {
        return false;
    }
    if (woodland_window_switcher_preview_view(server, NULL) == view ||
        woodland_multitask_view_is_active(server)) {
        return false;
    }
    if (woodland_view_is_minimized(view)) {
        return true;
    }
    if (view->tag_kind == WOODLAND_VIEW_TAG_SNAP_MASK) {
        return false;
    }
    if (view->workspace && !woodland_workspace_is_active(view->workspace)) {
        return true;
    }
    return false;
}

void woodland_view_sync_suspended(struct woodland_view *view)
{
    if (!view || view->type != WOODLAND_VIEW_XDG || !view->xdg_toplevel ||
        !view->xdg_toplevel->base) {
        return;
    }
    bool suspended = woodland_view_should_suspend(view);
    if (view->xdg_toplevel->scheduled.suspended == suspended) {
        return;
    }
    if (view->xdg_toplevel->base->client && view->xdg_toplevel->base->initialized) {
        wlr_xdg_toplevel_set_suspended(view->xdg_toplevel, suspended);
    } else {
        view->xdg_toplevel->scheduled.suspended = suspended;
    }
}

void woodland_shell_sync_suspended(struct woodland_server *server)
{
    if (!server || !server->views.next) {
        return;
    }
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        woodland_view_sync_suspended(view);
    }
}

static uint32_t snap_constrained_edges(uint32_t edges)
{
    if (edges == WLR_EDGE_LEFT) {
        return WLR_EDGE_LEFT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM;
    }
    if (edges == WLR_EDGE_RIGHT) {
        return WLR_EDGE_RIGHT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM;
    }
    return edges;
}

enum woodland_view_transition_result
woodland_view_set_snap(struct woodland_view *view, uint32_t edges,
                       struct woodland_output *output)
{
    if (!view || !view->server || !view->mapped || view->destroying || edges == 0) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    if (woodland_view_mode(view) != WOODLAND_VIEW_MODE_NORMAL) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    if (!output) {
        output = woodland_output_for_view(view);
    }
    if (!output) {
        return WOODLAND_VIEW_TRANSITION_NO_OUTPUT;
    }
    struct wlr_box area;
    woodland_output_workarea(output, &area);
    if (area.width <= 0 || area.height <= 0) {
        return WOODLAND_VIEW_TRANSITION_NO_OUTPUT;
    }

    /* 只有上边贴住 = 最大化：由 mode 单独表达，不再叠加 snapped_edges */
    if (edges == WLR_EDGE_TOP) {
        enum woodland_view_transition_result res =
            woodland_view_set_mode(view, WOODLAND_VIEW_MODE_MAXIMIZED, output->wlr_output);
        if (woodland_view_transition_ok(res)) {
            woodland_trace_add("snap", view->id, "apply output=%s edges=top (maximize)",
                               output->wlr_output ? output->wlr_output->name : "-");
        }
        return res;
    }

    struct wlr_box tile;
    if (!woodland_snap_tile_box(&area, edges, &tile)) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    /* 仅从非贴边进入贴边时保存原始外框；连续在左右贴边之间切换不覆盖原始浮动几何 */
    if (view->snapped_edges == 0) {
        woodland_view_outer_box(view, &view->snap_saved_geometry);
    }
    view->snapped_edges = edges;
    /*
     * 贴边 = 离开布局成员表：先重建成员表，margins/SSD 才是贴边状态下的值，
     * 否则 apply_outer_geometry 会按平铺成员的零边距算，把内容铺出贴边格子；
     * 同时布局 detach 会把 tiled 清 0，因此必须先 relayout 再下发新的 tiled 边掩码。
     */
    view_relayout_workspace(view);
    woodland_view_set_tiled(view, edges);
    woodland_view_set_constrained(view, snap_constrained_edges(edges));
    woodland_view_apply_outer_geometry(view, &tile);
    /*
     * 走统一投影而不是手搓 sync_visuals + emit + selfcheck：贴边不改 mode，
     * 投影里那几步（场景可见性 / FT / 协议模式）此刻都是幂等的，但少写一遍就少一处漂移。
     * configure 不必在此排程——request_size 的 wlr_xdg_toplevel_set_size() 与
     * set_tiled() 各自都会 schedule_configure（见 shell.c 的 initialized 守卫注释）。
     */
    view_project_presentation(view, &(const struct view_projection_opts){
        .sync_visuals = true,
        .sync_outputs = true,
        .emit_changed = true,
        .selfcheck_reason = "snap",
    });
    woodland_trace_add("snap", view->id, "apply output=%s edges=%u tile=%dx%d at %d,%d",
                       output->wlr_output ? output->wlr_output->name : "-",
                       edges, tile.width, tile.height, tile.x, tile.y);
    return WOODLAND_VIEW_TRANSITION_CHANGED;
}

void woodland_view_clear_snap(struct woodland_view *view)
{
    if (!view) {
        return;
    }
    bool had_tiled = (view->snapped_edges != 0) ||
                     (view->type == WOODLAND_VIEW_XDG && view->xdg_toplevel &&
                      (view->xdg_toplevel->scheduled.tiled != 0 ||
                       view->xdg_toplevel->scheduled.constrained != 0));
    view->snapped_edges = 0;
    view->pending_snap_edges = 0;
    view->snap_saved_geometry = (struct wlr_box){0};
    if (had_tiled) {
        woodland_view_set_tiled(view, 0);
        woodland_view_set_constrained(view, 0);
        /* 撤掉贴边后窗口可能重新满足 wants_tiling：重建成员表让它回到布局里 */
        view_relayout_workspace(view);
        woodland_selfcheck_schedule(view->server, "snap");
    }
}

/* ==================== 窗口呈现状态转换 ==================== */

static enum woodland_view_transition_result
view_set_mode(struct woodland_view *view, enum woodland_view_mode mode, struct wlr_output *output,
              bool restore_override, enum woodland_view_mode restore_mode)
{
    if (!view || !view->server || view->destroying) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    if (mode != WOODLAND_VIEW_MODE_NORMAL && mode != WOODLAND_VIEW_MODE_MAXIMIZED &&
        mode != WOODLAND_VIEW_MODE_FULLSCREEN) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }

    struct woodland_server *server = view->server;
    struct woodland_view_presentation *state = &view->presentation;
    enum woodland_view_mode old_mode = state->mode;
    bool same_mode = (old_mode == mode);
    if (same_mode) {
        bool restore_changed = false;
        if (mode == WOODLAND_VIEW_MODE_FULLSCREEN && restore_override &&
            state->restore_mode != restore_mode) {
            /* 已是全屏，只更新退出时的还原目标（如规则重载改为同时要求最大化）；
             * 几何不变，不重入全屏切换 */
            state->restore_mode = restore_mode;
            restore_changed = true;
            woodland_selfcheck_schedule(server, "fullscreen_restore");
        }
        if (mode == WOODLAND_VIEW_MODE_NORMAL || !output) {
            return restore_changed ? WOODLAND_VIEW_TRANSITION_CHANGED
                                   : WOODLAND_VIEW_TRANSITION_UNCHANGED;
        }
        struct woodland_output *target_wo = output_for_wlr_output(server, output);
        if (!target_wo) {
            return WOODLAND_VIEW_TRANSITION_NO_OUTPUT;
        }
        if (target_wo == woodland_output_for_view(view)) {
            return restore_changed ? WOODLAND_VIEW_TRANSITION_CHANGED
                                   : WOODLAND_VIEW_TRANSITION_UNCHANGED;
        }
    }

    struct wlr_box target_box = {0};
    bool is_outer_box = false;
    struct wlr_output *resolved_output = NULL;

    if (mode == WOODLAND_VIEW_MODE_NORMAL) {
        if (state->restore_geometry_valid) {
            target_box = state->restore_geometry;
        } else {
            target_box.x = view->scene_tree ? view->scene_tree->node.x : 0;
            target_box.y = view->scene_tree ? view->scene_tree->node.y : 0;
            /* X11 的 surface 即窗口本身；XDG 走这里是防御路径（正常应先
             * save restore_geometry）。两者都用 content_box 兜底，避免把
             * 0 尺寸 configure 发给客户端。 */
            struct wlr_box content;
            woodland_view_content_box(view, &content);
            target_box.width = content.width > 0 ? content.width : 640;
            target_box.height = content.height > 0 ? content.height : 480;
        }
    } else if (mode == WOODLAND_VIEW_MODE_MAXIMIZED) {
        struct woodland_output *wo = output_for_wlr_output(server, output);
        if (!wo) {
            wo = woodland_output_for_view(view);
        }
        target_box = woodland_view_maximized_geometry_on(server, wo);
        if (target_box.width <= 0 || target_box.height <= 0) {
            /* 这条 configure 不是冗余：客户端请求只置 requested.maximized 并发信号
             * （wlr_xdg_toplevel.c 的 handle_set_maximized），不会自己排 configure。
             * 拒绝转换时也得发一次当前状态，否则客户端一直等 ack。 */
            shell_view_schedule_configure(view);
            return WOODLAND_VIEW_TRANSITION_NO_OUTPUT;
        }
        is_outer_box = true;
    } else {
        struct wlr_output *target_output = resolve_fullscreen_output(view, output);
        resolved_output = target_output;
        target_box = woodland_view_fullscreen_geometry(server, target_output);
        if (target_box.width <= 0 || target_box.height <= 0) {
            /* 同上：拒绝也要 ack 客户端的 fullscreen 请求 */
            shell_view_schedule_configure(view);
            return WOODLAND_VIEW_TRANSITION_NO_OUTPUT;
        }
        is_outer_box = true;
    }

    /* 从普通状态进入特殊模式时保存原始几何；MAXIMIZED <-> FULLSCREEN 保留最初的普通几何 */
    if (old_mode == WOODLAND_VIEW_MODE_NORMAL && mode != WOODLAND_VIEW_MODE_NORMAL) {
        view_save_restore_geometry(view);
    }

    /* 先更新模型，再落位和同步外部状态（apply_outer_geometry 依赖新模式的 SSD 边距） */
    /*
     * 记下退出全屏时要还原的模式：从最大化进入全屏，退出应回到最大化；
     * 从普通态进入则回普通态。显式 restore_override（组合规则）直接指定
     * 还原目标；全屏期间切输出（old_mode 也是 FULLSCREEN）保留原值。
     * 离开全屏（或显式切到其它模式）后清零。同时记下全屏目标输出，退出还原
     * 最大化时直接用它，不按几何中心重新猜屏。
     */
    if (mode == WOODLAND_VIEW_MODE_FULLSCREEN) {
        if (restore_override) {
            state->restore_mode = restore_mode;
        } else if (old_mode != WOODLAND_VIEW_MODE_FULLSCREEN) {
            state->restore_mode = (old_mode == WOODLAND_VIEW_MODE_MAXIMIZED)
                                      ? WOODLAND_VIEW_MODE_MAXIMIZED
                                      : WOODLAND_VIEW_MODE_NORMAL;
        }
        state->fullscreen_output = resolved_output;
    } else {
        state->restore_mode = WOODLAND_VIEW_MODE_NORMAL;
        state->fullscreen_output = NULL;
    }
    state->mode = mode;
    if (mode == WOODLAND_VIEW_MODE_NORMAL) {
        state->restore_geometry_valid = false;
    } else {
        /* MAXIMIZED / FULLSCREEN 与 snapped_edges 严格互斥 */
        woodland_view_clear_snap(view);
    }
    /* 进出特殊模式 = 进出布局成员表：先重建成员表，margins/SSD 才是新状态下的值 */
    view_relayout_workspace(view);

    /* 恢复 NORMAL 后布局已经接管并算出新格子：不能再拿切换前的旧几何覆盖。
     * 否则其他窗口增减/换布局后，这个窗口会停在新成员表之外的旧位置。 */
    if (!is_outer_box && woodland_layout_view_is_tiled(view)) {
        view_project_presentation(view, &(const struct view_projection_opts){
            .force_protocol_mode = true,
            .sync_visuals = true,
            .sync_outputs = true,
            .emit_changed = true,
            .sync_top_layer = (old_mode == WOODLAND_VIEW_MODE_FULLSCREEN),
            .selfcheck_reason = "view_mode",
        });
        return WOODLAND_VIEW_TRANSITION_CHANGED;
    }

    if (is_outer_box) {
        woodland_view_apply_outer_geometry(view, &target_box);
        /* 退出全屏不补间（§P1）：FULLSCREEN -> MAXIMIZED 同样直接跳变 */
        if (old_mode == WOODLAND_VIEW_MODE_FULLSCREEN) {
            woodland_view_anim_settle_geometry(view);
            woodland_view_anim_settle_resize(view);
        }
    } else {
        /* 还原到浮动几何：不经 apply_outer_geometry，在这里单独接补间。
         * 不放进 shell_view_apply_geometry——拖动也走它，必须瞬时。 */
        struct wlr_box from_outer, from_content, to_outer;
        woodland_view_outer_box(view, &from_outer);
        woodland_view_content_box(view, &from_content);
        shell_view_apply_geometry(view, &target_box);
        woodland_view_outer_box(view, &to_outer);
        /* 退出全屏不补间（§P1：全屏切入/切出直接跳变） */
        if (old_mode == WOODLAND_VIEW_MODE_FULLSCREEN) {
            woodland_view_anim_settle_geometry(view);
            woodland_view_anim_settle_resize(view);
        } else {
            woodland_view_anim_begin_geometry(view, &from_outer, &to_outer);
            /* 目标尺寸用请求还原的 target_box，而非尚未收到 commit 的旧 content_box */
            woodland_view_anim_begin_resize(view, from_content.width, from_content.height,
                                            target_box.width, target_box.height);
        }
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
    return WOODLAND_VIEW_TRANSITION_CHANGED;
}

enum woodland_view_transition_result
woodland_view_set_mode(struct woodland_view *view, enum woodland_view_mode mode,
                       struct wlr_output *output)
{
    return view_set_mode(view, mode, output, false, WOODLAND_VIEW_MODE_NORMAL);
}

enum woodland_view_transition_result
woodland_view_set_fullscreen_restoring(struct woodland_view *view, struct wlr_output *output,
                                       enum woodland_view_mode restore_mode)
{
    if (!view || !view->server || view->destroying) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    if (restore_mode != WOODLAND_VIEW_MODE_NORMAL &&
        restore_mode != WOODLAND_VIEW_MODE_MAXIMIZED) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    return view_set_mode(view, WOODLAND_VIEW_MODE_FULLSCREEN, output, true, restore_mode);
}

void shell_view_restore_to_geometry(struct woodland_view *view,
                                    const struct wlr_box *content_box)
{
    if (!view || !view->server || !content_box || view->destroying) {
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
    state->restore_mode = WOODLAND_VIEW_MODE_NORMAL;
    state->fullscreen_output = NULL;
    state->restore_geometry_valid = false;
    woodland_view_clear_snap(view);
    view_relayout_workspace(view);
    if (!woodland_layout_view_is_tiled(view)) {
        shell_view_apply_geometry(view, content_box);
    }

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

enum woodland_view_transition_result
woodland_view_set_maximized(struct woodland_view *view, bool maximized)
{
    if (!view) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    if (maximized) {
        return woodland_view_set_mode(view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    }
    if (view->presentation.mode == WOODLAND_VIEW_MODE_MAXIMIZED) {
        return woodland_view_set_mode(view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    }
    return WOODLAND_VIEW_TRANSITION_UNCHANGED;
}

enum woodland_view_transition_result
woodland_view_set_fullscreen(struct woodland_view *view, bool fullscreen,
                             struct wlr_output *output)
{
    if (!view) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    if (fullscreen) {
        return woodland_view_set_mode(view, WOODLAND_VIEW_MODE_FULLSCREEN, output);
    }
    if (view->presentation.mode == WOODLAND_VIEW_MODE_FULLSCREEN) {
        /* 全屏前是最大化（或规则要求两者兼具）则退回最大化，保留最初普通几何 */
        if (view->presentation.restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED) {
            /* 用全屏期间记下的目标输出还原，避免按"新位置 + 旧已提交尺寸"猜错屏 */
            enum woodland_view_transition_result res = woodland_view_set_mode(
                view, WOODLAND_VIEW_MODE_MAXIMIZED, view->presentation.fullscreen_output);
            if (res != WOODLAND_VIEW_TRANSITION_NO_OUTPUT) {
                return res;
            }
            /* 目标工作区不可用（整块被面板占住等）时不能把窗口卡在全屏：
             * 仍退出到普通态并恢复最初的普通几何 */
        }
        return woodland_view_set_mode(view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    }
    return WOODLAND_VIEW_TRANSITION_UNCHANGED;
}

void woodland_view_set_minimized(struct woodland_view *view, bool minimized)
{
    if (!view || !view->server || view->destroying ||
        minimized == view->presentation.minimized) {
        return;
    }
    /* 先于置 minimized 判定是否为当前焦点：置位后 focusable 变假，无键盘下 focus_current 会返回 NULL */
    bool was_focused = (view->server->focused_view == view) ||
                       (woodland_focus_current(view->server) == view);
    view->presentation.minimized = minimized;
    view_sync_scene_visibility(view);
    /* 最小化进出成员表：剩下的窗口要重新铺满，恢复时也要重新排 */
    view_relayout_workspace(view);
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

/* ==================== 焦点与交互放置状态转换 ==================== */

void woodland_view_set_activated(struct woodland_view *view, bool activated)
{
    /* 销毁阶段允许 activated=false 完成失焦清理，但禁止重新激活 */
    if (!view || (view->destroying && activated)) {
        return;
    }
    bool changed = (view->activated != activated) || (activated && view->attention);
    /* 记下我们要求的状态：X11 后端没有可回读的 activated 字段，
     * 而三态同步与不变量检查都需要这个真值 */
    view->activated = activated;
    if (activated && view->attention) {
        view->attention = false;
    }

    woodland_ssd_set_active(view, activated);
    if (view->toplevel_handle) {
        wlr_foreign_toplevel_handle_v1_set_activated(view->toplevel_handle, activated);
    }

#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        if (view->xwayland_surface && view->xwayland_surface->xwm) {
            wlr_xwayland_surface_activate(view->xwayland_surface, activated);
            if (view->server && view->server->hooks.xwayland &&
                view->server->hooks.xwayland->flush) {
                view->server->hooks.xwayland->flush(view->server);
            }
        }
        if (changed && view->server) {
            woodland_signal_emit(&view->server->view_changed, view);
        }
        return;
    }
#endif
    if (view->xdg_toplevel && view->xdg_toplevel->base) {
        if (view->xdg_toplevel->base->client && view->xdg_toplevel->base->initialized) {
            if (changed || view->xdg_toplevel->scheduled.activated != activated) {
                wlr_xdg_toplevel_set_activated(view->xdg_toplevel, activated);
            }
        } else {
            view->xdg_toplevel->scheduled.activated = activated;
        }
    }
    if (changed && view->server) {
        woodland_signal_emit(&view->server->view_changed, view);
    }
}

void woodland_view_set_attention(struct woodland_view *view, bool attention)
{
    if (!view || (view->destroying && attention) || view->attention == attention) {
        return;
    }
    /* 允许在已激活窗口上置 attention（Wine 状态协议存在此合法用例） */
    view->attention = attention;
    if (view->server) {
        woodland_signal_emit(&view->server->view_changed, view);
    }
}

void woodland_view_set_always_on_top(struct woodland_view *view, bool always_on_top)
{
    if (!view || view->destroying || view->always_on_top == always_on_top) {
        return;
    }
    view->always_on_top = always_on_top;
    if (view->dde_shell.active) {
        enum woodland_dde_shell_role next_role = view->dde_shell.role;
        if (always_on_top) {
            next_role = WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP;
        } else if (view->dde_shell.role == WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP) {
            /* 仅回退置顶角色：OVERLAY 由 dde_shell 独立控制，取消置顶时不得降级 */
            next_role = WOODLAND_DDE_SHELL_ROLE_NORMAL;
        }
        if (view->dde_shell.role != next_role) {
            view->dde_shell.role = next_role;
            if (view->dde_shell.role_notify) {
                view->dde_shell.role_notify(view, view->dde_shell.user_data);
            }
        }
    }
    woodland_view_restack(view);
    if (view->server) {
        woodland_signal_emit(&view->server->view_changed, view);
        woodland_selfcheck_schedule(view->server, "always_on_top");
    }
}

void woodland_view_sync_dde_role(struct woodland_view *view, enum woodland_dde_shell_role role)
{
    if (!view || view->destroying) {
        return;
    }
    bool next_aot = (role == WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP);
    bool changed = (view->dde_shell.role != role) || (view->always_on_top != next_aot);
    view->dde_shell.role = role;
    view->always_on_top = next_aot;
    if (!view->mapped) {
        return;
    }
    woodland_view_restack(view);
    if (changed && view->server) {
        woodland_signal_emit(&view->server->view_changed, view);
        woodland_selfcheck_schedule(view->server, "dde_role");
    }
}

void woodland_view_move_to_workspace(struct woodland_view *view,
                                     struct woodland_workspace *target, bool follow)
{
    if (!view || !target || view->destroying) {
        return;
    }
    struct woodland_server *server = view->server;
    /* 未映射时仅记录目标工作区预设，等 woodland_view_map() 统一挂树 */
    if (!view->mapped) {
        view->workspace = target;
        return;
    }
    if (view->workspace == target) {
        if (follow && server && target != server->active_workspace) {
            woodland_workspace_switch_focus(server, target, false);
            woodland_focus_view(view, true);
        }
        return;
    }

    bool was_focused = server &&
                       (server->focused_view == view || woodland_focus_current(server) == view);
    struct woodland_workspace_group *old_group = view->workspace ? view->workspace->group : NULL;
    woodland_workspace_move_view(view, target);
    woodland_view_restack(view);
    if (follow && server) {
        woodland_workspace_switch_focus(server, target, false);
        woodland_focus_view(view, true);
    } else if (server && target != server->active_workspace) {
        if (was_focused) {
            if (server->seat) {
                /* 限定在原组内回退：多输出下 target 可能是另一输出的活动工作区，
                 * 全局 fallback 会选中刚被抬到顶层的 view（或目标输出窗口）并把
                 * active_workspace 切过去，违背 follow=false。 */
                if (old_group) {
                    woodland_focus_fallback_in_group(server, old_group);
                } else {
                    woodland_focus_fallback(server);
                }
            } else {
                if (server->focused_view == view) {
                    server->focused_view = NULL;
                }
                woodland_view_set_activated(view, false);
            }
        } else if (view->activated) {
            woodland_view_set_activated(view, false);
        }
    }
    if (server) {
        woodland_layer_update_top_layer_visibility(server);
        woodland_signal_emit(&server->view_changed, view);
        woodland_selfcheck_schedule(server, "move_workspace");
    }
    woodland_view_sync_suspended(view);
    woodland_view_sync_bounds(view);
}

enum woodland_view_transition_result
woodland_view_move_to_output(struct woodland_view *view, struct woodland_output *target)
{
    if (!view || !view->server || !view->mapped || view->destroying) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    /* target 必填：NULL 是调用方错误，与 set_snap 的「参数非法 = REJECTED」对齐；
     * 输出存在但不可用（销毁中/未启用/无 wlr_output）才是 NO_OUTPUT。 */
    if (!target) {
        return WOODLAND_VIEW_TRANSITION_REJECTED;
    }
    if (target->destroying || !target->wlr_output || !target->wlr_output->enabled) {
        return WOODLAND_VIEW_TRANSITION_NO_OUTPUT;
    }

    struct woodland_server *server = view->server;
    enum woodland_view_mode mode = woodland_view_mode(view);
    struct wlr_box workarea = {0};
    woodland_output_workarea(target, &workarea);
    if (mode == WOODLAND_VIEW_MODE_FULLSCREEN) {
        struct wlr_box full = woodland_view_fullscreen_geometry(server, target->wlr_output);
        if (full.width <= 0 || full.height <= 0) {
            return WOODLAND_VIEW_TRANSITION_NO_OUTPUT;
        }
    } else if (workarea.width <= 0 || workarea.height <= 0) {
        return WOODLAND_VIEW_TRANSITION_NO_OUTPUT;
    }

    struct woodland_workspace *target_ws = woodland_workspace_active_for_output(server, target);
    bool same_output = (woodland_output_for_view(view) == target);
    /* active_for_output 在目标输出没有组时会回退到 server->active_workspace，
     * 所以 !target_ws 只在「整个 server 还没有任何工作区」时成立，不是常规路径；
     * 那时没有可迁的工作区，只能按输出判定。 */
    bool same_ws = (!target_ws || view->workspace == target_ws);
    if (same_output && same_ws) {
        return WOODLAND_VIEW_TRANSITION_UNCHANGED;
    }

    /* 先经统一工作区入口迁移：确保 reparent、Z 序、布局成员/装饰、焦点与图层同步完整执行 */
    bool switched_ws = (target_ws && view->workspace != target_ws);
    if (switched_ws) {
        woodland_view_move_to_workspace(view, target_ws, true);
    }

    if (mode != WOODLAND_VIEW_MODE_NORMAL) {
        if (!same_output && workarea.width > 0 && workarea.height > 0) {
            view_move_restore_position(view, workarea.x + 50, workarea.y + 50);
        }
        enum woodland_view_transition_result res =
            woodland_view_set_mode(view, mode, target->wlr_output);
        if (!woodland_view_transition_ok(res)) {
            return res;
        }
    } else {
        if (view->snapped_edges != 0) {
            woodland_view_clear_snap(view);
        }
        /* 目标工作区若为平铺布局，clear_snap/move_to_workspace 已按布局落位，不覆盖其几何 */
        if (!woodland_layout_view_is_tiled(view)) {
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
            woodland_box_constrain(&new_box, &workarea);
            /* apply_outer_geometry 内部 request_size → set_size 已排过本次 configure */
            woodland_view_apply_outer_geometry(view, &new_box);
        }
        /* 工作区归属（上面的 move_to_workspace）与这里的「几何+模式」是两次独立
         * 状态变更，各自发一条 view_changed；消费者要幂等，别指望合并成一条。 */
        view_project_presentation(view, &(const struct view_projection_opts){
            .sync_visuals = true,
            .sync_outputs = true,
            .emit_changed = true,
            .sync_top_layer = true,
            .selfcheck_reason = "move_output",
        });
    }

    if (!switched_ws) {
        if (target_ws && target_ws != server->active_workspace) {
            woodland_view_move_to_workspace(view, target_ws, true);
        } else {
            woodland_focus_view(view, true);
        }
    }

    return WOODLAND_VIEW_TRANSITION_CHANGED;
}
