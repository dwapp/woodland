// SPDX-License-Identifier: GPL-2.0-only
/*
 * 布局纯算术实现，见 include/layout_calc.h。
 *
 * 不得 include view.h / layout.h / scene.h / server 相关头：这是 layout_calc_lib
 * 零依赖的前提，由 check-layering.sh 的白名单与 tests/unit/test_layout_calc.c
 * 的最小链接集守着。
 */
#include "layout_calc.h"

#include <stdlib.h>

#include <wlr/util/edges.h>

static double clamp_range(double v, double lo, double hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return v;
}

bool woodland_layout_calc_split_rows(const struct wlr_box *area, const double *weights,
                                     size_t n, int gap, struct wlr_box *out)
{
    if (n == 0) {
        return true;
    }
    if (!area || !out) {
        return false;
    }
    if (gap < 0) {
        gap = 0;
    }

    double *effective = calloc(n, sizeof(*effective));
    if (!effective) {
        return false;
    }
    double total = 0.0;
    size_t counted = 0;
    if (weights) {
        for (size_t i = 0; i < n; i++) {
            if (weights[i] > 0.0) {
                total += weights[i];
                counted++;
            }
        }
    }
    if (total <= 0.0) {
        /* 一个调过的都没有（或未提供权重）：全部等分。 */
        for (size_t i = 0; i < n; i++) {
            effective[i] = 1.0;
        }
        total = (double)n;
    } else {
        double average = total / (double)counted;
        for (size_t i = 0; i < n; i++) {
            if (weights[i] > 0.0) {
                effective[i] = weights[i];
            } else {
                effective[i] = average;
                total += average;
            }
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

uint32_t woodland_layout_calc_row_edges(size_t index, size_t count)
{
    uint32_t edges = 0;
    if (index > 0) {
        edges |= WLR_EDGE_TOP;
    }
    if (index + 1 < count) {
        edges |= WLR_EDGE_BOTTOM;
    }
    return edges;
}

double woodland_layout_calc_clamp_master_fraction(double fraction)
{
    return clamp_range(fraction, WOODLAND_LAYOUT_MASTER_FRACTION_MIN,
                       WOODLAND_LAYOUT_MASTER_FRACTION_MAX);
}

bool woodland_layout_calc_master_zones(const struct wlr_box *area,
                                       const struct woodland_layout_master_params *params,
                                       struct woodland_layout_master_zones *out)
{
    if (!area || !params || !out || area->width <= 0 || area->height <= 0) {
        return false;
    }

    size_t total = params->master_count + params->stack_count;
    int gap = (total <= 1 || params->gap < 0) ? 0 : params->gap;

    out->master = *area;
    out->stack = *area;
    out->gap = gap;

    if (params->master_count > 0 && params->stack_count > 0) {
        double frac = woodland_layout_calc_clamp_master_fraction(params->fraction);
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
        out->master.width = master_w;
        out->stack.x = area->x + master_w + gap;
        out->stack.width = stack_w;
    }
    return true;
}

double woodland_layout_calc_clamp_column_width(double fraction)
{
    return clamp_range(fraction, WOODLAND_LAYOUT_SCROLL_WIDTH_MIN,
                       WOODLAND_LAYOUT_SCROLL_WIDTH_MAX);
}

bool woodland_layout_calc_scroll_plan(const struct wlr_box *area,
                                      const struct woodland_layout_scroll_params *params,
                                      struct woodland_layout_scroll_plan *out)
{
    if (!area || !params || !out || area->width <= 0 || area->height <= 0 ||
        params->columns <= 0) {
        return false;
    }

    int gap = (params->columns == 1 || params->gap < 0) ? 0 : params->gap;
    int col_w = (int)((double)area->width *
                      woodland_layout_calc_clamp_column_width(params->column_width));
    if (col_w < 1) {
        col_w = 1;
    }
    int focus = params->focus_column;
    if (focus < 0) {
        focus = 0;
    }
    if (focus >= params->columns) {
        focus = params->columns - 1;
    }

    /*
     * 焦点列的 x：scroll_to_focus 时居中，否则按 scroll_offset 从可用区左缘
     * 推算。左右列再相对焦点列推导，所以列间距恒定。
     */
    int focus_x;
    if (params->scroll_to_focus) {
        focus_x = area->x + (area->width - col_w) / 2;
    } else {
        focus_x = area->x - (int)params->scroll_offset;
    }

    out->gap = gap;
    out->col_width = col_w;
    out->focus_column = focus;
    out->focus_x = focus_x;
    out->scroll_offset = (double)(area->x - focus_x);
    return true;
}

struct wlr_box woodland_layout_calc_scroll_column_box(
    const struct wlr_box *area, const struct woodland_layout_scroll_plan *plan, int column)
{
    if (!area || !plan) {
        return (struct wlr_box){0};
    }
    return (struct wlr_box){
        .x = plan->focus_x + (column - plan->focus_column) * (plan->gap + plan->col_width),
        .y = area->y,
        .width = plan->col_width,
        .height = area->height,
    };
}
