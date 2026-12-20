// SPDX-License-Identifier: GPL-2.0-only
/*
 * 各布局共享的几何工具：成员计数、应用外框、尺寸夹取。
 *
 * 应用外框走 placement 的 woodland_view_apply_outer_geometry()——它已经处理
 * 了"外框减去 SSD 边距 = 内容尺寸"这条换算，布局不该再实现一遍（两套换算
 * 必然分叉，表现为标题栏被挤出窗口）。
 */
#include "config.h"

#include <stddef.h>

#include <wlr/util/edges.h>

#include "layout_internal.h"
#include "placement.h"
#include "ssd.h"
#include "view.h"

size_t woodland_layout_member_count(const struct woodland_layout *layout)
{
    if (!layout || !layout->members.next) {
        return 0;
    }
    return wl_list_length(&layout->members);
}

int woodland_layout_max_column(const struct woodland_layout *layout)
{
    if (!layout || !layout->members.next) {
        return 0;
    }
    int max = -1;
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        if (member->column > max) {
            max = member->column;
        }
    }
    return max + 1;
}

void woodland_layout_apply(struct woodland_view *view, const struct wlr_box *outer,
                           uint32_t edges)
{
    if (!view || !outer) {
        return;
    }
    const uint32_t all_edges = WLR_EDGE_LEFT | WLR_EDGE_RIGHT |
                               WLR_EDGE_TOP | WLR_EDGE_BOTTOM;
    woodland_view_apply_outer_geometry(view, outer);
    woodland_view_set_tiled(view, edges);
    woodland_view_set_constrained(view, all_edges);
}

void woodland_layout_clamp(struct woodland_view *view, int *width, int *height)
{
    if (!view || !width || !height) {
        return;
    }
    int min_w = 1, min_h = 1, max_w = 0, max_h = 0;
    woodland_view_size_limits(view, &min_w, &min_h, &max_w, &max_h);

    /*
     * 目标尺寸是外框，客户端的 min/max 是内容尺寸：换算时要把 SSD 边距加回去，
     * 否则带标题栏的窗口会被夹得比目标小一圈。
     */
    struct woodland_ssd_margins margins;
    woodland_ssd_get_margins(view, &margins);
    int extra_w = margins.left + margins.right;
    int extra_h = margins.top + margins.bottom;

    int lo_w = min_w + extra_w;
    int lo_h = min_h + extra_h;
    if (*width < lo_w) {
        *width = lo_w;
    }
    if (*height < lo_h) {
        *height = lo_h;
    }
    if (max_w > 0 && *width > max_w + extra_w) {
        *width = max_w + extra_w;
    }
    if (max_h > 0 && *height > max_h + extra_h) {
        *height = max_h + extra_h;
    }
    if (*width < 1) {
        *width = 1;
    }
    if (*height < 1) {
        *height = 1;
    }
}

bool woodland_layout_member_outer(const struct woodland_view *view, struct wlr_box *out)
{
    if (!view || !out || !view->scene_tree) {
        return false;
    }
    woodland_view_outer_box(view, out);
    return out->width > 0 && out->height > 0;
}
