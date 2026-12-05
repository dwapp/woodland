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

#include <wlr/util/edges.h>
#include <wlr/util/log.h>

#include "layout_internal.h"
#include "view.h"

/* master 与 stack 之间的间隙，以及区内行间隙（px）。 */
#define MASTER_GAP 8

/* master_fraction 的安全范围：太窄主区没法用，太宽 stack 会被挤没。 */
#define MASTER_FRACTION_MIN 0.1
#define MASTER_FRACTION_MAX 0.9

static double clamp_master_fraction(double f)
{
    if (f < MASTER_FRACTION_MIN) {
        return MASTER_FRACTION_MIN;
    }
    if (f > MASTER_FRACTION_MAX) {
        return MASTER_FRACTION_MAX;
    }
    return f;
}

/*
 * 把 area 纵向切成 rows 个行框，按 weight 分摊高度，行间留 gap。
 *
 * 权重口径同 mango 的 scroller_normalize_stack_weights：新成员还没被调过
 * 比例时拿"已有权重的平均值"而不是恒定的 1.0。否则往一个调过比例的区里
 * 加一个窗口，会把别人精心调好的比例冲掉。
 *
 * **归一化只在局部数组里算，不写回 member->weight**：写回之后就分不清
 * "用户调过"和"自动补的"，下一次加窗口时平均值会被自动值污染。
 *
 * 整数除法会留下余数：全部给最后一行，保证总高度严格等于 area->height，
 * 否则窗口之间会出现一条越攒越大的缝。
 */
static bool split_rows(const struct wlr_box *area, struct woodland_layout_member **rows,
                       size_t n, int gap, struct wlr_box *out)
{
    if (n == 0) {
        return true;
    }
    double *effective = calloc(n, sizeof(*effective));
    if (!effective) {
        return false;
    }
    double total = 0.0;
    size_t counted = 0;
    for (size_t i = 0; i < n; i++) {
        if (rows[i]->weight > 0.0) {
            total += rows[i]->weight;
            counted++;
        }
    }
    if (total <= 0.0) {
        /* 一个调过的都没有：全部等分。 */
        for (size_t i = 0; i < n; i++) {
            effective[i] = 1.0;
        }
        total = (double)n;
    } else {
        double average = total / (double)counted;
        for (size_t i = 0; i < n; i++) {
            effective[i] = rows[i]->weight > 0.0 ? rows[i]->weight : average;
            total += rows[i]->weight > 0.0 ? 0.0 : average;
        }
    }

    int avail = area->height - gap * (int)(n - 1);
    if (avail < (int)n) {
        avail = (int)n; /* 每个窗口至少 1px，宁可溢出也不给零高度 */
    }

    int y = area->y;
    int used = 0;
    for (size_t i = 0; i < n; i++) {
        int h = (int)((double)avail * effective[i] / total);
        if (i + 1 == n) {
            h = avail - used; /* 最后一行吃掉余数 */
        }
        if (h < 1) {
            h = 1;
        }
        out[i] = (struct wlr_box){
            .x = area->x,
            .y = y,
            .width = area->width,
            .height = h,
        };
        y += h + gap;
        used += h;
    }
    free(effective);
    return true;
}

/* 行的 tiled 边：上下都有邻居时上下都贴，只有自己时都不贴。 */
static uint32_t row_edges(size_t index, size_t n)
{
    uint32_t edges = 0;
    if (index > 0) {
        edges |= WLR_EDGE_TOP;
    }
    if (index + 1 < n) {
        edges |= WLR_EDGE_BOTTOM;
    }
    return edges;
}

static void arrange_area(struct woodland_layout *layout, const struct wlr_box *area,
                         struct woodland_layout_member **rows, size_t n, int gap)
{
    (void)layout;
    if (n == 0) {
        return;
    }
    struct wlr_box *boxes = calloc(n, sizeof(*boxes));
    struct woodland_layout_member **batch = calloc(n, sizeof(*batch));
    if (!boxes || !batch) {
        free(boxes);
        free(batch);
        wlr_log(WLR_ERROR, "failed to allocate master rows");
        return;
    }
    memcpy(batch, rows, n * sizeof(*batch));
    if (!split_rows(area, batch, n, gap, boxes)) {
        free(boxes);
        free(batch);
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
        woodland_layout_apply(batch[i]->view, &box,         row_edges(i, n));
    }
    free(boxes);
    free(batch);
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
    size_t stack_n = total - master_n;

    /*
     * smartgaps：整区只有一个窗口时不给间隙（mango 同款）。否则单窗口四周
     * 会留一圈 8px 的缝，看着像没铺满。
     */
    int gap = total == 1 ? 0 : MASTER_GAP;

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

    struct wlr_box master_area = *area;
    struct wlr_box stack_area = *area;
    if (master_n > 0 && stack_n > 0) {
        double frac = clamp_master_fraction(layout->master_fraction);
        int master_w = (int)((double)area->width * frac);
        int stack_w = area->width - master_w - gap;
        /* 两侧都得能用：stack 被挤到过窄时把宽度还给 stack。 */
        if (stack_w < area->width / 4) {
            stack_w = area->width / 4;
            master_w = area->width - stack_w - gap;
        }
        if (master_w < 1) {
            master_w = 1;
        }
        master_area.width = master_w;
        stack_area.x = area->x + master_w + gap;
        stack_area.width = stack_w;
    }
    /* 只有一区时它占满整个可用区（上面已经各自复制了 area）。 */

    arrange_area(layout, &master_area, master_rows, mi, gap);
    arrange_area(layout, &stack_area, stack_rows, si, gap);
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
    double frac = clamp_master_fraction(layout->master_fraction + delta);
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
