// SPDX-License-Identifier: GPL-2.0-only
/*
 * 布局通用层：模式解析、实例生命周期、成员表维护、排布入口。
 *
 * 各布局的几何算法在各自的 translation unit 里（layout_stacking.c /
 * layout_master.c / layout_scrolling.c / layout_monocle.c），这里只做三件事：
 *
 *   1. 把"哪些窗口参与平铺"收口成一个判定（view_wants_tiling）；
 *   2. 维护成员表，并保证增删都让 revision 自增（调用方据此判断要不要重排）；
 *   3. 提供 arrange 的统一入口——先重建成员表，再按输出可用区交给 ops。
 *
 * 布局只写几何，从不碰场景树层级、焦点与工作区切换：那些是 shell / workspace
 * 的职责，布局越过这条线就会和贴边、全屏、拖动互相打架。
 */
#include "config.h"

#include <stdlib.h>
#include <string.h>

#include <wlr/util/log.h>

#include "focus.h"
#include "layout.h"
#include "layout_internal.h"
#include "output.h"
#include "placement.h"
#include "ssd.h"
#include "view.h"
#include "woodland.h"
#include "workspace.h"

/* ==================== 模式与名称 ==================== */

const char *woodland_layout_mode_name(enum woodland_layout_mode mode)
{
    switch (mode) {
    case WOODLAND_LAYOUT_MASTER:
        return "master";
    case WOODLAND_LAYOUT_SCROLLING:
        return "scrolling";
    case WOODLAND_LAYOUT_MONOCLE:
        return "monocle";
    case WOODLAND_LAYOUT_STACKING:
    default:
        return "stacking";
    }
}

bool woodland_layout_mode_parse(const char *name, enum woodland_layout_mode *out)
{
    if (!name || !out) {
        return false;
    }
    if (strcmp(name, "stacking") == 0) {
        *out = WOODLAND_LAYOUT_STACKING;
    } else if (strcmp(name, "master") == 0) {
        *out = WOODLAND_LAYOUT_MASTER;
    } else if (strcmp(name, "scrolling") == 0) {
        *out = WOODLAND_LAYOUT_SCROLLING;
    } else if (strcmp(name, "monocle") == 0) {
        *out = WOODLAND_LAYOUT_MONOCLE;
    } else {
        return false;
    }
    return true;
}

const struct woodland_layout_ops *woodland_layout_ops_for(enum woodland_layout_mode mode)
{
    switch (mode) {
    case WOODLAND_LAYOUT_MASTER:
        return &woodland_layout_master_ops;
    case WOODLAND_LAYOUT_SCROLLING:
        return &woodland_layout_scrolling_ops;
    case WOODLAND_LAYOUT_MONOCLE:
        return &woodland_layout_monocle_ops;
    case WOODLAND_LAYOUT_STACKING:
    default:
        return &woodland_layout_stacking_ops;
    }
}

/* ==================== 实例生命周期 ==================== */

/* 定义在"排布"段，set_mode 切回 stacking 时也要用 */
static void layout_sync_decorations(struct woodland_layout *layout);

/* ==================== 浮动几何保存与恢复 ==================== */

static int round_double(double v)
{
    return (int)(v >= 0.0 ? v + 0.5 : v - 0.5);
}

static bool view_eligible_for_float_restore(const struct woodland_view *view)
{
    return view && view->mapped && !view->destroying && view->scene_tree &&
           woodland_view_is_floating(view) && !view->presentation.minimized &&
           !view->parent && !view->override_redirect &&
           view->tag_kind == WOODLAND_VIEW_TAG_NONE;
}

/*
 * 两个轴上至少各 50% 落在可用区内才算"视口内"：
 * scrolling 焦点列居中（100% 可见）为 true，完全在视口外或只露出一小条的
 * 邻列为 false，避免把屏幕外多窗硬夹到边缘叠死在一起。
 */
static bool box_mostly_in_area(const struct wlr_box *box, const struct wlr_box *area)
{
    if (!box || !area || box->width <= 0 || box->height <= 0 ||
        area->width <= 0 || area->height <= 0) {
        return false;
    }
    int x1 = box->x > area->x ? box->x : area->x;
    int y1 = box->y > area->y ? box->y : area->y;
    int x2 = (box->x + box->width) < (area->x + area->width)
                 ? (box->x + box->width)
                 : (area->x + area->width);
    int y2 = (box->y + box->height) < (area->y + area->height)
                 ? (box->y + box->height)
                 : (area->y + area->height);
    int iw = x2 - x1;
    int ih = y2 - y1;
    return iw > 0 && ih > 0 && iw * 2 >= box->width && ih * 2 >= box->height;
}

static bool origin_collides_workspace(struct woodland_workspace *workspace,
                                      const struct woodland_view *exclude,
                                      int x, int y)
{
    struct woodland_server *server = workspace ? workspace->server : NULL;
    if (!server || !server->views.next) {
        return false;
    }
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view == exclude || view->workspace != workspace) {
            continue;
        }
        if (!view->mapped || view->destroying || !view->scene_tree ||
            woodland_view_is_minimized(view) || woodland_view_is_fullscreen(view) ||
            view->layout_float_restore.pending_restore) {
            continue;
        }
        struct wlr_box ob;
        woodland_view_outer_box(view, &ob);
        if (abs(x - ob.x) <= 4 && abs(y - ob.y) <= 4) {
            return true;
        }
    }
    return false;
}

static void compute_restored_outer_size(struct woodland_view *view,
                                        const struct wlr_box *area,
                                        const struct wlr_box *prev_tiled_box,
                                        int *out_w, int *out_h)
{
    struct woodland_ssd_margins margins;
    woodland_ssd_get_margins(view, &margins);
    int extra_w = margins.left + margins.right;
    int extra_h = margins.top + margins.bottom;

    int w = 0;
    int h = 0;
    if (view->layout_float_restore.has_size &&
        view->layout_float_restore.content_width > 0 &&
        view->layout_float_restore.content_height > 0) {
        w = view->layout_float_restore.content_width + extra_w;
        h = view->layout_float_restore.content_height + extra_h;
    } else {
        if (prev_tiled_box && prev_tiled_box->width > 0 && prev_tiled_box->height > 0) {
            w = prev_tiled_box->width;
            h = prev_tiled_box->height;
        } else {
            struct wlr_box cur;
            woodland_view_outer_box(view, &cur);
            if (cur.width > 0 && cur.height > 0) {
                w = cur.width;
                h = cur.height;
            } else {
                w = (area->width * 3) / 5;
                h = (area->height * 7) / 10;
            }
        }
        /* 满屏轴收敛：避免 scrolling 满高列或 monocle 格子退回 stacking 后像"假最大化"。 */
        if (w * 10 >= area->width * 9) {
            w = (area->width * 4) / 5;
        }
        if (h * 10 >= area->height * 9) {
            h = (area->height * 4) / 5;
        }
    }

    if (w > area->width) {
        w = area->width;
    }
    if (h > area->height) {
        h = area->height;
    }
    if (w < extra_w + 1) {
        w = extra_w + 1;
    }
    if (h < extra_h + 1) {
        h = extra_h + 1;
    }
    woodland_layout_clamp(view, &w, &h);
    *out_w = w;
    *out_h = h;
}

static size_t collect_workspace_obstacles(struct woodland_workspace *workspace,
                                          const struct woodland_view *exclude,
                                          struct wlr_box *out, size_t cap)
{
    struct woodland_server *server = workspace ? workspace->server : NULL;
    if (!server || !server->views.next || !out || cap == 0) {
        return 0;
    }
    size_t n = 0;
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (n >= cap) {
            break;
        }
        if (view == exclude || view->workspace != workspace) {
            continue;
        }
        if (!view->mapped || view->destroying || !view->scene_tree ||
            woodland_view_is_minimized(view) || woodland_view_is_fullscreen(view) ||
            view->layout_float_restore.pending_restore) {
            continue;
        }
        woodland_view_outer_box(view, &out[n++]);
    }
    return n;
}

static void place_recovered_outer_box(struct woodland_workspace *workspace,
                                      const struct wlr_box *area,
                                      struct woodland_view *view,
                                      int outer_w, int outer_h,
                                      int *cascade_idx,
                                      struct wlr_box *out_outer)
{
    struct woodland_ssd_margins margins;
    woodland_ssd_get_margins(view, &margins);
    int content_w = outer_w - margins.left - margins.right;
    int content_h = outer_h - margins.top - margins.bottom;
    if (content_w < 1) {
        content_w = 1;
    }
    if (content_h < 1) {
        content_h = 1;
    }

    struct wlr_box geom;
    if (view->server && view->server->placement_policy == WOODLAND_PLACE_AUTOPLACE) {
        size_t cap = 0;
        if (view->server->views.next) {
            struct woodland_view *it;
            wl_list_for_each(it, &view->server->views, link) {
                if (it != view && it->workspace == workspace &&
                    !it->layout_float_restore.pending_restore) {
                    cap++;
                }
            }
        }
        struct wlr_box *obstacles = cap > 0 ? calloc(cap, sizeof(*obstacles)) : NULL;
        if (cap == 0 || obstacles) {
            size_t n_obstacles =
                obstacles ? collect_workspace_obstacles(workspace, view, obstacles, cap) : 0;
            int step = (*cascade_idx % WOODLAND_CASCADE_WRAP) * WOODLAND_CASCADE_STEP;
            woodland_placement_autoplace(area, content_w, content_h, &margins,
                                         obstacles, (int)n_obstacles, step, &geom);
            free(obstacles);
            (*cascade_idx)++;
            *out_outer = (struct wlr_box){
                .x = geom.x - margins.left,
                .y = geom.y - margins.top,
                .width = outer_w,
                .height = outer_h,
            };
            woodland_box_constrain(out_outer, area);
            return;
        }
        wlr_log(WLR_ERROR, "layout: failed to allocate obstacles for autoplace, falling back to cascade");
    }

    /*
     * 级联避让（零堆分配）：
     *   - 前 WOODLAND_CASCADE_WRAP 步沿用 woodland_view_placement() 的中心级联；
     *   - 超过一轮后按平移对角线遍历可用偏移网格，避免 9+ 个同尺寸窗口叠死在
     *     重复的 8 个原点上。
     */
    int avail_x = area->width > outer_w ? area->width - outer_w : 0;
    int avail_y = area->height > outer_h ? area->height - outer_h : 0;
    int step_px = WOODLAND_CASCADE_STEP;
    int cols = avail_x / step_px + 1;
    int rows = avail_y / step_px + 1;
    int grid_tries = (cols > 256 / rows) ? 256 : cols * rows;
    int max_tries = WOODLAND_CASCADE_WRAP + grid_tries;
    if (max_tries > 256) {
        max_tries = 256;
    }

    struct wlr_box cand = {
        .x = area->x,
        .y = area->y,
        .width = outer_w,
        .height = outer_h,
    };
    for (int attempt = 0; attempt < max_tries; attempt++) {
        int idx = (*cascade_idx)++;
        if (idx < WOODLAND_CASCADE_WRAP) {
            int step = idx * step_px;
            woodland_view_placement(area, content_w, content_h, &margins, step, &geom);
            cand = (struct wlr_box){
                .x = geom.x - margins.left,
                .y = geom.y - margins.top,
                .width = outer_w,
                .height = outer_h,
            };
        } else {
            int extra = idx - WOODLAND_CASCADE_WRAP;
            int diag = (extra / rows) % cols;
            int row = extra % rows;
            int col = (diag + row) % cols;
            cand = (struct wlr_box){
                .x = area->x + col * step_px,
                .y = area->y + row * step_px,
                .width = outer_w,
                .height = outer_h,
            };
        }
        woodland_box_constrain(&cand, area);
        if (!origin_collides_workspace(workspace, view, cand.x, cand.y)) {
            break;
        }
    }
    *out_outer = cand;
}

static void apply_restored_floating_box(struct woodland_view *view,
                                        const struct wlr_box *outer)
{
    woodland_view_apply_outer_geometry(view, outer);
    woodland_view_sync_bounds(view);
    woodland_view_sync_visuals(view);
}

void woodland_layout_remember_float(struct woodland_view *view,
                                    struct woodland_layout *layout)
{
    if (!view_eligible_for_float_restore(view)) {
        return;
    }
    struct wlr_box area = {0};
    bool has_area = layout && woodland_layout_work_area(layout, &area);
    if (!has_area) {
        struct woodland_output *wo = woodland_output_for_view(view);
        if (wo) {
            woodland_output_workarea(wo, &area);
            has_area = area.width > 0 && area.height > 0;
        }
    }
    if (has_area) {
        struct wlr_box outer;
        woodland_view_outer_box(view, &outer);
        view->layout_float_restore.pos_frac_x =
            (double)(outer.x - area.x) / (double)area.width;
        view->layout_float_restore.pos_frac_y =
            (double)(outer.y - area.y) / (double)area.height;
        view->layout_float_restore.has_pos = true;
    }
    struct wlr_box content;
    woodland_view_content_box(view, &content);
    if (content.width > 0 && content.height > 0) {
        view->layout_float_restore.content_width = content.width;
        view->layout_float_restore.content_height = content.height;
        view->layout_float_restore.has_size = true;
    }
}

void woodland_layout_remember_natural_size(struct woodland_view *view)
{
    if (!view || view->layout_float_restore.has_size) {
        return;
    }
    struct wlr_box content;
    woodland_view_content_box(view, &content);
    if (content.width > 0 && content.height > 0) {
        view->layout_float_restore.content_width = content.width;
        view->layout_float_restore.content_height = content.height;
        view->layout_float_restore.has_size = true;
    }
}

static bool compute_in_place_outer_box(const struct wlr_box *area,
                                       const struct wlr_box *prev_tiled_box,
                                       int outer_w, int outer_h,
                                       struct wlr_box *out_outer)
{
    if (!box_mostly_in_area(prev_tiled_box, area)) {
        return false;
    }
    struct wlr_box outer = {
        .x = prev_tiled_box->x + (prev_tiled_box->width - outer_w) / 2,
        .y = prev_tiled_box->y + (prev_tiled_box->height - outer_h) / 2,
        .width = outer_w,
        .height = outer_h,
    };
    woodland_box_constrain(&outer, area);
    *out_outer = outer;
    return true;
}

void woodland_layout_restore_floating_view(struct woodland_view *view,
                                           struct woodland_layout *layout,
                                           const struct wlr_box *prev_tiled_box)
{
    if (!layout || !view_eligible_for_float_restore(view)) {
        return;
    }
    struct wlr_box area;
    if (!woodland_layout_work_area(layout, &area)) {
        view->layout_float_restore.pending_tiled_box =
            prev_tiled_box ? *prev_tiled_box : (struct wlr_box){0};
        view->layout_float_restore.pending_restore = true;
        layout->has_pending_float_restore = true;
        return;
    }

    int outer_w = 0;
    int outer_h = 0;
    compute_restored_outer_size(view, &area, prev_tiled_box, &outer_w, &outer_h);

    struct wlr_box outer = {0};
    if (view->layout_float_restore.has_pos) {
        outer = (struct wlr_box){
            .x = area.x + round_double(view->layout_float_restore.pos_frac_x *
                                       (double)area.width),
            .y = area.y + round_double(view->layout_float_restore.pos_frac_y *
                                       (double)area.height),
            .width = outer_w,
            .height = outer_h,
        };
        woodland_box_constrain(&outer, &area);
    } else if (prev_tiled_box &&
               compute_in_place_outer_box(&area, prev_tiled_box, outer_w, outer_h,
                                          &outer) &&
               !origin_collides_workspace(layout->workspace, view, outer.x, outer.y)) {
        /* 视口内且无原点碰撞：就地保留并已按可用区拉回（含新 SSD 标题栏）。 */
    } else {
        int cascade_idx = 0;
        place_recovered_outer_box(layout->workspace, &area, view, outer_w, outer_h,
                                  &cascade_idx, &outer);
    }

    view->layout_float_restore.pending_restore = false;
    apply_restored_floating_box(view, &outer);
}

static void layout_flush_pending_float_restore(struct woodland_layout *layout,
                                               struct woodland_view *focused)
{
    if (!layout || !layout->has_pending_float_restore) {
        return;
    }
    struct wlr_box area;
    if (!woodland_layout_work_area(layout, &area)) {
        /* 输出暂不可用：保留 pending 标记，待重绑/启用后由 arrange 补齐。 */
        return;
    }
    layout->has_pending_float_restore = false;

    struct woodland_workspace *workspace = layout->workspace;
    struct woodland_server *server = workspace ? workspace->server : NULL;
    if (!server || !server->views.next) {
        return;
    }

    /* 清理已不再具备恢复资格的视图标记。 */
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->workspace == workspace &&
            view->layout_float_restore.pending_restore &&
            !view_eligible_for_float_restore(view)) {
            view->layout_float_restore.pending_restore = false;
        }
    }

    /* Pass 1a：有浮动历史快照的窗口优先按比例位置与记忆尺寸还原。 */
    wl_list_for_each(view, &server->views, link) {
        if (view->workspace != workspace ||
            !view->layout_float_restore.pending_restore ||
            !view->layout_float_restore.has_pos) {
            continue;
        }
        int outer_w = 0;
        int outer_h = 0;
        compute_restored_outer_size(view, &area,
                                    &view->layout_float_restore.pending_tiled_box,
                                    &outer_w, &outer_h);
        struct wlr_box outer = {
            .x = area.x + round_double(view->layout_float_restore.pos_frac_x *
                                       (double)area.width),
            .y = area.y + round_double(view->layout_float_restore.pos_frac_y *
                                       (double)area.height),
            .width = outer_w,
            .height = outer_h,
        };
        woodland_box_constrain(&outer, &area);
        view->layout_float_restore.pending_restore = false;
        apply_restored_floating_box(view, &outer);
    }

    /*
     * Pass 1b：无历史快照但在视口内的窗口保留相对位置（优先处理焦点窗，
     * 这样 monocle 下焦点窗占住居中位，其余重叠窗留给 Pass 2 级联散开）。
     */
    for (int pass = 0; pass < 2; pass++) {
        wl_list_for_each(view, &server->views, link) {
            if (view->workspace != workspace ||
                !view->layout_float_restore.pending_restore) {
                continue;
            }
            bool is_focused = (view == focused);
            if ((pass == 0) != is_focused) {
                continue;
            }
            int outer_w = 0;
            int outer_h = 0;
            compute_restored_outer_size(view, &area,
                                        &view->layout_float_restore.pending_tiled_box,
                                        &outer_w, &outer_h);
            struct wlr_box outer;
            if (!compute_in_place_outer_box(&area,
                                            &view->layout_float_restore.pending_tiled_box,
                                            outer_w, outer_h, &outer)) {
                continue;
            }
            if (origin_collides_workspace(workspace, view, outer.x, outer.y)) {
                continue;
            }
            view->layout_float_restore.pending_restore = false;
            apply_restored_floating_box(view, &outer);
        }
    }

    /* Pass 2：视口外窗口与 Pass 1b 中发生原点碰撞的窗口按 placement 策略错开收回。 */
    int cascade_idx = 0;
    wl_list_for_each(view, &server->views, link) {
        if (view->workspace != workspace ||
            !view->layout_float_restore.pending_restore) {
            continue;
        }
        int outer_w = 0;
        int outer_h = 0;
        compute_restored_outer_size(view, &area,
                                    &view->layout_float_restore.pending_tiled_box,
                                    &outer_w, &outer_h);
        struct wlr_box outer;
        place_recovered_outer_box(workspace, &area, view, outer_w, outer_h,
                                  &cascade_idx, &outer);
        view->layout_float_restore.pending_restore = false;
        apply_restored_floating_box(view, &outer);
    }

    /* 保持焦点窗口在最顶层，防止刚收回屏幕的邻列盖住焦点窗。 */
    if (focused && focused->mapped && !focused->destroying &&
        !woodland_view_is_minimized(focused)) {
        woodland_view_raise(focused);
    }
}

void woodland_layout_init(struct woodland_layout *layout, struct woodland_workspace *workspace)
{
    if (!layout) {
        return;
    }
    memset(layout, 0, sizeof(*layout));
    layout->workspace = workspace;
    layout->ops = &woodland_layout_stacking_ops;
    wl_list_init(&layout->members);
    layout->master_fraction = 0.5;
    layout->master_count = 1;
    layout->column_width = 0.5;
    layout->scroll_offset = 0.0;
    layout->scroll_to_focus = true;
    layout->revision = 1;
}

void woodland_layout_finish(struct woodland_layout *layout)
{
    if (!layout) {
        return;
    }
    struct woodland_layout_member *member, *tmp;
    wl_list_for_each_safe(member, tmp, &layout->members, link) {
        wl_list_remove(&member->link);
        free(member);
    }
    wl_list_init(&layout->members);
    layout->ops = &woodland_layout_stacking_ops;
}

void woodland_layout_set_mode(struct woodland_layout *layout, enum woodland_layout_mode mode)
{
    if (!layout || mode >= WOODLAND_LAYOUT_MODE_COUNT) {
        return;
    }
    const struct woodland_layout_ops *ops = woodland_layout_ops_for(mode);
    if (layout->ops == ops) {
        return;
    }
    const struct woodland_layout_ops *old_ops = layout->ops;
    bool from_stacking = !old_ops || old_ops->mode == WOODLAND_LAYOUT_STACKING;
    struct woodland_server *server = layout->workspace ? layout->workspace->server : NULL;

    /*
     * 从 stacking 切入平铺布局前，记录当前浮动窗口的比例位置与内容尺寸。
     * 若此前因输出断开留下了 pending_restore，不要把尚未收回的屏幕外位置
     * 误存为浮动快照。平铺布局之间互切（master ↔ scrolling ↔ monocle）不覆盖
     * 已有快照。
     */
    if (from_stacking && mode != WOODLAND_LAYOUT_STACKING &&
        server && server->views.next) {
        layout->has_pending_float_restore = false;
        struct woodland_view *view;
        wl_list_for_each(view, &server->views, link) {
            if (view->workspace == layout->workspace) {
                if (!view->layout_float_restore.pending_restore &&
                    view_eligible_for_float_restore(view) &&
                    view->policy.floating != WOODLAND_TRI_TRUE) {
                    woodland_layout_remember_float(view, layout);
                }
                view->layout_float_restore.pending_restore = false;
            }
        }
    }

    /*
     * 成员表原样带过去：切到平铺布局时用户已经在 stacking 里摆好的窗口会
     * 立刻被重排，这正是"换布局"的语义；反过来切回 stacking 时先把待恢复
     * 目标外框直接记到各 view 上（零堆分配，且输出断开时可留待重连补齐），
     * 清空成员表并恢复 SSD 后再按工作区所属输出的可用区分级还原。
     */
    if (mode == WOODLAND_LAYOUT_STACKING) {
        struct woodland_view *focused =
            (server && server->focused_view &&
             server->focused_view->workspace == layout->workspace)
                ? server->focused_view
                : NULL;

        layout->ops = ops;
        layout->revision++;
        layout->scroll_offset = 0.0;

        bool any_pending = false;
        struct woodland_layout_member *member, *tmp;
        wl_list_for_each_safe(member, tmp, &layout->members, link) {
            struct woodland_view *mview = member->view;
            if (mview) {
                struct wlr_box box = member->target;
                if (box.width <= 0 || box.height <= 0) {
                    woodland_view_outer_box(mview, &box);
                }
                mview->layout_float_restore.pending_tiled_box = box;
                mview->layout_float_restore.pending_restore = true;
                any_pending = true;
            }
            woodland_view_set_constrained(mview, 0);
            wl_list_remove(&member->link);
            free(member);
        }
        wl_list_init(&layout->members);
        if (any_pending) {
            layout->has_pending_float_restore = true;
        }
        /* stacking 下要撤掉 tiled 状态，否则客户端以为还被平铺着。 */
        if (server && server->views.next) {
            struct woodland_view *view;
            wl_list_for_each(view, &server->views, link) {
                if (view->workspace == layout->workspace) {
                    woodland_view_set_tiled(view, 0);
                    if (view->snapped_edges == 0) {
                        woodland_view_set_constrained(view, 0);
                    }
                }
            }
        }
        /* 成员表空了：这些窗口不再被平铺，SSD 与装饰模式要按策略位恢复，
         * 且必须先于下面的外框还原，确保 margins 已是浮动边距。 */
        layout_sync_decorations(layout);
        layout_flush_pending_float_restore(layout, focused);
        return;
    }

    layout->ops = ops;
    layout->revision++;
    /* 新布局也要初始化保留下来的成员（例如 master → scrolling 分配列号）。 */
    if (ops->attach) {
        struct woodland_layout_member *member;
        wl_list_for_each(member, &layout->members, link) {
            ops->attach(layout, member);
        }
    }
    woodland_layout_arrange(layout);
}

enum woodland_layout_mode woodland_layout_mode(const struct woodland_layout *layout)
{
    return layout && layout->ops ? layout->ops->mode : WOODLAND_LAYOUT_STACKING;
}

/* ==================== 成员管理 ==================== */

/*
 * "这个窗口该不该进成员表"的唯一判定。
 *
 * require_mapped=true 是运行期口径（成员表只装已 map 的窗口）；false 是协商
 * 口径（initial commit 时窗口还没 map，但装饰模式必须提前定下来）。两者的
 * 排除规则必须逐条相同，否则会出现"协商时以为是平铺、map 后其实不是"，
 * 表现为客户端白撤一次 CSD 标题栏。
 *
 * ignore_policy=true 表示"只看规则之外的事实"：判据不读 view->policy.floating。
 * 规则引擎求值时用它算 floating 条件的取值——否则"规则里写了 floating"会通过
 * 这个函数反过来影响"当前是不是 floating"，形成自指（详见
 * docs/window-rules.md §4.3.1）。用参数而不是复制一份 view，是因为
 * struct woodland_view 里全是 wl_listener 钩子，整份拷贝既浪费又容易误用。
 */
static bool layout_view_wants_tiling(const struct woodland_view *view,
                                     const struct woodland_workspace *workspace,
                                     bool require_mapped, bool ignore_policy)
{
    if (!view || !workspace) {
        return false;
    }
    /* initial commit 还没选工作区，允许调用方给出唯一的目标工作区做预判；
     * 一旦已有归属，就不能跨工作区猜平铺。 */
    if (view->workspace && view->workspace != workspace) {
        return false;
    }
    if (view->destroying || !view->scene_tree) {
        return false;
    }
    if (require_mapped && !view->mapped) {
        return false;
    }
    /*
     * 这些状态各自有专门的几何归属：全屏/最大化由 view_state 投影到输出，
     * 贴边由 snap 逻辑管，最小化根本不显示，transient 要跟着父窗口居中，
     * override-redirect 连装饰和焦点都没有。布局跟它们抢几何只会互相覆盖。
     */
    if (view->presentation.mode != WOODLAND_VIEW_MODE_NORMAL) {
        return false;
    }
    if (view->presentation.minimized || view->snapped_edges != 0) {
        return false;
    }
    if (view->parent != NULL || view->override_redirect) {
        return false;
    }
    /*
     * 窗口规则声明"这个窗口应该浮动"：永不进成员表。
     *
     * 这里判 TRI_TRUE 而**不是** !UNSET：TRI_FALSE（规则强制平铺）不在这里
     * 处理——它需要 arrange 后主动 add，属于后续阶段。读 policy 而不是重跑
     * 匹配，是为了避免"floating 条件 ↔ floating 效果"自指
     * （见 docs/window-rules.md §4.3.1）。
     */
    if (view->policy.floating == WOODLAND_TRI_TRUE && !ignore_policy) {
        return false;
    }
    /*
     * tag 特判窗口（贴边遮罩 / 输入法候选面板 / 特权覆盖层）由客户端自己
     * 决定几何，布局不该跟它们抢。它们在 map 时被搬进专用场景树，本来也
     * 不属于任何工作区成员表，这里显式写出来是为了让"为什么没进成员表"
     * 在代码里可读。
     */
    if (view->tag_kind != WOODLAND_VIEW_TAG_NONE) {
        return false;
    }
    /* stacking 不排几何，成员表恒空——让"要不要平铺"在所有模式下只有一个答案。 */
    const struct woodland_layout *layout = &workspace->layout;
    if (!layout->ops || layout->ops->mode == WOODLAND_LAYOUT_STACKING) {
        return false;
    }
    return true;
}

bool woodland_layout_view_wants_tiling(const struct woodland_view *view,
                                       const struct woodland_workspace *workspace)
{
    return layout_view_wants_tiling(view, workspace, true, false);
}

bool woodland_layout_view_would_tile(const struct woodland_view *view,
                                     const struct woodland_workspace *workspace)
{
    return layout_view_wants_tiling(view, workspace, false, false);
}

bool woodland_layout_view_wants_tiling_ignoring_policy(
    const struct woodland_view *view, const struct woodland_workspace *workspace)
{
    return layout_view_wants_tiling(view, workspace, true, true);
}

bool woodland_layout_view_is_tiled(const struct woodland_view *view)
{
    if (!view || !view->workspace) {
        return false;
    }
    return woodland_layout_member_of(&view->workspace->layout, view) != NULL;
}

struct woodland_layout_member *woodland_layout_member_of(struct woodland_layout *layout,
                                                         const struct woodland_view *view)
{
    if (!layout || !view || !layout->members.next) {
        return NULL;
    }
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        if (member->view == view) {
            return member;
        }
    }
    return NULL;
}

void woodland_layout_add(struct woodland_layout *layout, struct woodland_view *view)
{
    if (!layout || !view) {
        return;
    }
    if (woodland_layout_member_of(layout, view)) {
        return;
    }
    struct woodland_layout_member *member = calloc(1, sizeof(*member));
    if (!member) {
        return;
    }
    member->view = view;
    view->layout_float_restore.pending_restore = false;
    /*
     * 0 表示"还没被调过比例"：布局在 arrange 里按"已有权重的平均值"给它补一个
     * （mango 的 scroller_normalize_stack_weights 口径）。给恒定 1.0 的话，往
     * 一个调过比例的区/列里加窗口会把别人的比例冲掉。
     */
    member->weight = 0.0;
    member->column = -1; /* 由布局在 attach 里分配 */
    wl_list_insert(layout->members.prev, &member->link);
    layout->revision++;
    if (layout->ops && layout->ops->attach) {
        layout->ops->attach(layout, member);
    }
}

void woodland_layout_remove(struct woodland_layout *layout, struct woodland_view *view)
{
    if (!layout || !view) {
        return;
    }
    struct woodland_layout_member *member = woodland_layout_member_of(layout, view);
    if (!member) {
        return;
    }
    if (layout->ops && layout->ops->detach) {
        layout->ops->detach(layout, member);
    }
    woodland_view_set_tiled(view, 0);
    woodland_view_set_constrained(view, 0);
    wl_list_remove(&member->link);
    free(member);
    layout->revision++;
}

void woodland_layout_sync_members(struct woodland_layout *layout)
{
    if (!layout || !layout->workspace) {
        return;
    }
    struct woodland_workspace *workspace = layout->workspace;
    struct woodland_server *server = workspace->server;
    if (!server || !server->views.next) {
        return;
    }

    /* 先摘掉不再想平铺的（状态变了、换了工作区、已经销毁）。 */
    struct woodland_layout_member *member, *tmp;
    wl_list_for_each_safe(member, tmp, &layout->members, link) {
        if (!woodland_layout_view_wants_tiling(member->view, workspace)) {
            if (layout->ops && layout->ops->detach) {
                layout->ops->detach(layout, member);
            }
            /* 客户端必须同步退出 tiled 状态，否则最大化/最小化/迁出布局后
             * 仍会按平铺约束自己的尺寸。 */
            woodland_view_set_tiled(member->view, 0);
            woodland_view_set_constrained(member->view, 0);
            wl_list_remove(&member->link);
            free(member);
            layout->revision++;
        }
    }

    /* 再按 z 序补进新窗口：链表顺序即 z 序，新成员总落在已有成员之后。 */
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (!woodland_layout_view_wants_tiling(view, workspace)) {
            continue;
        }
        if (woodland_layout_member_of(layout, view)) {
            continue;
        }
        struct woodland_layout_member *added = calloc(1, sizeof(*added));
        if (!added) {
            continue;
        }
        added->view = view;
        view->layout_float_restore.pending_restore = false;
        added->weight = 0.0; /* 见 woodland_layout_add 的权重口径说明 */
        added->column = -1;
        wl_list_insert(layout->members.prev, &added->link);
        layout->revision++;
        if (layout->ops && layout->ops->attach) {
            layout->ops->attach(layout, added);
        }
    }
}

/* ==================== 排布 ==================== */

/*
 * 成员表变了之后，把工作区里每个窗口的装饰状态对齐到新成员表。
 *
 * 平铺成员不画 SSD（margins 为 0），离开成员表的窗口要按策略位把 SSD 建回来。
 * 放在 arrange **之前**同步：外框到内容框的换算读的是 margins，先把边距改对，
 * 再算几何，否则第一次 arrange 会按旧标题栏高度算小一圈、下一帧才对。
 */
static void layout_sync_decorations(struct woodland_layout *layout)
{
    struct woodland_workspace *workspace = layout->workspace;
    struct woodland_server *server = workspace ? workspace->server : NULL;
    if (!server || !server->views.next) {
        return;
    }
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->workspace == workspace) {
            woodland_view_sync_layout_decoration(view);
        }
    }
}

bool woodland_layout_work_area(struct woodland_layout *layout, struct wlr_box *out)
{
    if (!layout || !layout->workspace || !out) {
        return false;
    }
    struct woodland_workspace_group *group = layout->workspace->group;
    if (!group || !group->output || group->output->destroying) {
        return false;
    }
    if (!group->output->wlr_output || !group->output->wlr_output->enabled) {
        return false;
    }
    woodland_output_workarea(group->output, out);
    return out->width > 0 && out->height > 0;
}

void woodland_layout_arrange(struct woodland_layout *layout)
{
    if (!layout || !layout->ops || !layout->ops->arrange) {
        return;
    }
    /* stacking 的 arrange 什么都不做，但成员表仍要重建——它恒空。 */
    woodland_layout_sync_members(layout);
    layout_sync_decorations(layout);
    if (layout->ops->mode == WOODLAND_LAYOUT_STACKING) {
        if (layout->has_pending_float_restore) {
            struct woodland_server *server =
                layout->workspace ? layout->workspace->server : NULL;
            struct woodland_view *focused =
                (server && server->focused_view &&
                 server->focused_view->workspace == layout->workspace)
                    ? server->focused_view
                    : NULL;
            layout_flush_pending_float_restore(layout, focused);
        }
        layout->ops->arrange(layout, NULL);
        return;
    }
    struct wlr_box area;
    if (!woodland_layout_work_area(layout, &area)) {
        /* 输出还没就绪 / 被禁用：不给看不见的工作区算几何。 */
        return;
    }
    layout->ops->arrange(layout, &area);
}

struct woodland_view *woodland_layout_neighbor(struct woodland_layout *layout,
                                               struct woodland_view *from,
                                               bool horizontal, bool forward)
{
    if (!layout || !layout->ops || !layout->ops->neighbor || !from) {
        return NULL;
    }
    return layout->ops->neighbor(layout, from, horizontal, forward);
}

/* ==================== 按工作区的便捷入口 ==================== */

void woodland_workspace_layout_arrange(struct woodland_workspace *workspace)
{
    if (!workspace) {
        return;
    }
    woodland_layout_arrange(&workspace->layout);
}

void woodland_workspace_layout_add(struct woodland_workspace *workspace,
                                   struct woodland_view *view)
{
    if (!workspace || !view) {
        return;
    }
    if (!woodland_layout_view_wants_tiling(view, workspace)) {
        return;
    }
    woodland_layout_add(&workspace->layout, view);
}

void woodland_workspace_layout_remove(struct woodland_workspace *workspace,
                                      struct woodland_view *view)
{
    if (!workspace || !view) {
        return;
    }
    woodland_layout_remove(&workspace->layout, view);
}

void woodland_workspace_layout_set_mode(struct woodland_workspace *workspace,
                                        enum woodland_layout_mode mode)
{
    if (!workspace) {
        return;
    }
    woodland_layout_set_mode(&workspace->layout, mode);
}
