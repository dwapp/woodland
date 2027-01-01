// SPDX-License-Identifier: GPL-2.0-only
/*
 * Master：左边一个 master 区，右边一个 stack 区，两区内部都按行纵向平分。
 *
 *   ┌───────────┬─────────┐
 *   │           │  stack0 │
 *   │  master   ├─────────┤
 *   │           │  stack1 │
 *   └───────────┴─────────┘
 *
 * 规则：
 *   - 成员表的前 master_count 个进 master 区，其余进 stack 区；
 *   - 只有 master 时 master 占满整个可用区（不预留一半空位）；
 *   - 只有 stack（master_count 被调成 0）时同理；
 *   - 行高按 weight 分摊，新窗口默认 1.0。
 *
 * 为什么不按 umbriel 的 Area/Column/tab 那套实现：那边有 tab 组、center 模式、
 * 空 stack 占位、resize grab 等一整套交互，6300 行 C++。woodland 现在只需要
 * "两区 + 行平分 + 主区宽度可调"，用 wlr_box 直接算就够；等真的要 tab 组或
 * 交互式 resize 时再在这个接口后面加，不必一开始就背上整套状态机。
 */
#include "config.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include <wlr/util/log.h>

#include "layout_calc.h"
#include "layout_internal.h"
#include "view.h"

static void arrange_area(struct woodland_layout *layout, const struct wlr_box *area,
                         struct woodland_layout_member **rows, size_t n, int gap)
{
    (void)layout;
    if (n == 0) {
        return;
    }
    struct wlr_box *boxes = calloc(n, sizeof(*boxes));
    struct woodland_layout_member **batch = calloc(n, sizeof(*batch));
    double *weights = calloc(n, sizeof(*weights));
    if (!boxes || !batch || !weights) {
        free(boxes);
        free(batch);
        free(weights);
        wlr_log(WLR_ERROR, "failed to allocate master rows");
        return;
    }
    memcpy(batch, rows, n * sizeof(*batch));
    for (size_t i = 0; i < n; i++) {
        weights[i] = batch[i]->weight;
    }
    if (!woodland_layout_calc_split_rows(area, weights, n, gap, boxes)) {
        free(boxes);
        free(batch);
        free(weights);
        return;
    }

    for (size_t i = 0; i < n; i++) {
        struct wlr_box box = boxes[i];
        woodland_layout_clamp(batch[i]->view, &box.width, &box.height);
        /* 夹取后可能超出 area：贴左上，右侧/底部允许被裁（与浮动约束同语义）。 */
        if (box.x + box.width > area->x + area->width) {
            box.x = area->x + area->width - box.width;
        }
        if (box.x < area->x) {
            box.x = area->x;
        }
        batch[i]->target = box;
        woodland_layout_apply(batch[i]->view, &box,
                              woodland_layout_calc_row_edges(i, n));
    }
    free(boxes);
    free(batch);
    free(weights);
}

static void master_arrange(struct woodland_layout *layout, const struct wlr_box *area)
{
    if (!area || area->width <= 0 || area->height <= 0) {
        return;
    }
    size_t total = woodland_layout_member_count(layout);
    if (total == 0) {
        return;
    }

    size_t master_n = layout->master_count > 0 ? (size_t)layout->master_count : 0;
    if (master_n > total) {
        master_n = total;
    }

    /* 收集两区成员（保持成员表顺序 = z 序）。 */
    struct woodland_layout_member **master_rows = calloc(total, sizeof(*master_rows));
    struct woodland_layout_member **stack_rows = calloc(total, sizeof(*stack_rows));
    if (!master_rows || !stack_rows) {
        free(master_rows);
        free(stack_rows);
        wlr_log(WLR_ERROR, "failed to allocate master layout");
        return;
    }
    size_t mi = 0, si = 0;
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        if (mi < master_n) {
            master_rows[mi++] = member;
        } else {
            stack_rows[si++] = member;
        }
    }

    struct woodland_layout_master_params params = {
        .fraction = layout->master_fraction,
        .master_count = mi,
        .stack_count = si,
        .gap = WOODLAND_LAYOUT_MASTER_GAP,
    };
    struct woodland_layout_master_zones zones = {0};
    if (!woodland_layout_calc_master_zones(area, &params, &zones)) {
        free(master_rows);
        free(stack_rows);
        return;
    }

    arrange_area(layout, &zones.master, master_rows, mi, zones.gap);
    arrange_area(layout, &zones.stack, stack_rows, si, zones.gap);
    free(master_rows);
    free(stack_rows);
}

static struct woodland_view *master_neighbor(struct woodland_layout *layout,
                                             struct woodland_view *from,
                                             bool horizontal, bool forward)
{
    if (!from) {
        return NULL;
    }
    size_t total = woodland_layout_member_count(layout);
    if (total == 0) {
        return NULL;
    }
    size_t master_n = layout->master_count > 0 ? (size_t)layout->master_count : 0;
    if (master_n > total) {
        master_n = total;
    }

    /* 把成员摊成数组，按"区 + 行"定位；成员数量不设上限。 */
    struct woodland_layout_member **all = calloc(total, sizeof(*all));
    if (!all) {
        return NULL;
    }
    size_t n = 0;
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        all[n++] = member;
    }
    size_t from_index = n;
    for (size_t i = 0; i < n; i++) {
        if (all[i]->view == from) {
            from_index = i;
            break;
        }
    }
    if (from_index == n) {
        free(all);
        return NULL; /* from 不在这个布局里 */
    }

    bool in_master = from_index < master_n;
    size_t area_start = in_master ? 0 : master_n;
    size_t area_len = in_master ? master_n : n - master_n;
    size_t row = from_index - area_start;
    size_t target = n;

    if (horizontal) {
        /* 横向：master ↔ stack 互跳，落在对方区的第一行。 */
        if (master_n > 0 && master_n < n) {
            target = in_master ? master_n : 0;
        }
    } else if (forward) {
        /* 纵向：同区内上下移动，到边界返回 NULL（不绕回）。 */
        if (row + 1 < area_len) {
            target = area_start + row + 1;
        }
    } else if (row > 0) {
        target = area_start + row - 1;
    }
    struct woodland_view *result = target < n ? all[target]->view : NULL;
    free(all);
    return result;
}

static bool master_resize_primary(struct woodland_layout *layout, double delta)
{
    double frac = woodland_layout_calc_clamp_master_fraction(layout->master_fraction + delta);
    if (frac == layout->master_fraction) {
        return false; /* 已到边界，什么都没发生 */
    }
    layout->master_fraction = frac;
    layout->revision++;
    return true;
}

const struct woodland_layout_ops woodland_layout_master_ops = {
    .name = "master",
    .mode = WOODLAND_LAYOUT_MASTER,
    .arrange = master_arrange,
    .attach = NULL,
    .detach = NULL,
    .neighbor = master_neighbor,
    .resize_primary = master_resize_primary,
};
