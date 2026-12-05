// SPDX-License-Identifier: GPL-2.0-only
/*
 * Monocle：所有平铺成员占同一个外框，靠焦点提升 Z 序露出当前窗口。
 *
 *   ┌──────────────────────┐
 *   │ C  B  A ← 焦点在最上层 │
 *   └──────────────────────┘
 *
 * 几何上不是"只给焦点窗口排布"：每个成员都拿到整块可用区，所以焦点切换时
 * 不需要重新 configure，也不会出现新窗口从旧尺寸跳到全区域的一帧。窗口的
 * 堆叠顺序由 woodland_focus_view(..., raise=true) 维护；布局层不碰场景树 Z 序。
 *
 * 这是 mango 的 monocle_core() 语义：遍历可见平铺客户端，把同一个 monitor
 * workarea 下发给每一个。mango 的 tab 合并是另一套 UI（tab bar / group），
 * woodland 现在没有 tab 组，因此只实现"重叠 + 焦点轮换"。
 *
 * 与 maximized / fullscreen 的区别：这里仍是布局成员，不用 xdg-toplevel 的
 * maximized/fullscreen 状态；可用区由 layer-shell 的 exclusive zone 决定，
 * 状态栏等图层依旧可见。move/resize 与 SSD 规则与 master/scrolling 一致。
 */
#include "config.h"

#include <stddef.h>
#include <stdlib.h>

#include <wlr/util/edges.h>

#include "layout_internal.h"
#include "view.h"

static void monocle_arrange(struct woodland_layout *layout, const struct wlr_box *area)
{
    if (!area || area->width <= 0 || area->height <= 0) {
        return;
    }

    /*
     * 四边都贴住工作区：给客户端发完整的 tiled 状态，让它收掉圆角和朝外的
     * 阴影。与 master/scrolling 的"哪边有邻居"不同，monocle 的外框就是可用区。
     */
    const uint32_t edges = WLR_EDGE_LEFT | WLR_EDGE_RIGHT |
                           WLR_EDGE_TOP | WLR_EDGE_BOTTOM;
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        struct wlr_box box = *area;
        woodland_layout_clamp(member->view, &box.width, &box.height);
        /* 夹取后可能超出 area：贴左上，右侧/底部允许被裁（与 master 同语义）。 */
        if (box.x + box.width > area->x + area->width) {
            box.x = area->x + area->width - box.width;
        }
        if (box.x < area->x) {
            box.x = area->x;
        }
        if (box.y + box.height > area->y + area->height) {
            box.y = area->y + area->height - box.height;
        }
        if (box.y < area->y) {
            box.y = area->y;
        }
        member->target = box;
        woodland_layout_apply(member->view, &box, edges);
    }
}

/*
 * Monocle 没有空间方向：四个方向都沿成员表（z 序）循环切换焦点。
 * 与 mango 的 focus_stack 一样首尾相接；只有一个成员时返回 NULL，避免
 * "焦点没变"却被 action 报成 OK。
 */
static struct woodland_view *monocle_neighbor(struct woodland_layout *layout,
                                              struct woodland_view *from,
                                              bool horizontal, bool forward)
{
    (void)horizontal;
    if (!layout || !from) {
        return NULL;
    }
    size_t count = woodland_layout_member_count(layout);
    if (count < 2) {
        return NULL;
    }
    struct woodland_layout_member **all = calloc(count, sizeof(*all));
    if (!all) {
        return NULL;
    }

    size_t n = 0;
    size_t from_index = count;
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        if (n >= count) {
            break;
        }
        if (member->view == from) {
            from_index = n;
        }
        all[n++] = member;
    }
    if (from_index >= n || n < 2) {
        free(all);
        return NULL;
    }

    size_t target = forward ? (from_index + 1) % n
                            : (from_index + n - 1) % n;
    struct woodland_view *result = all[target]->view;
    free(all);
    return result;
}

const struct woodland_layout_ops woodland_layout_monocle_ops = {
    .name = "monocle",
    .mode = WOODLAND_LAYOUT_MONOCLE,
    .arrange = monocle_arrange,
    .attach = NULL,
    .detach = NULL,
    .neighbor = monocle_neighbor,
    .resize_primary = NULL,
};
