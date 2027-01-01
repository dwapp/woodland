// SPDX-License-Identifier: GPL-2.0-only
/*
 * 布局纯算术单测（src/layout_calc）：加权行切分、master 两区切分、scrolling 列定位。
 *
 * 只链 layout_calc_lib：不建 display / scene / server，毫秒级验证排布算术与边界。
 * 所有被测调用都放在 assert() 外，保证 -DNDEBUG -Werror 下不丢失调用也不产生未用变量。
 */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>

#include <wlr/util/edges.h>

#include "layout_calc.h"

static void test_split_rows(void)
{
    struct wlr_box area = {.x = 10, .y = 20, .width = 400, .height = 100};
    struct wlr_box rows[4] = {0};

    /* n == 0 与空指针边界 */
    bool ok = woodland_layout_calc_split_rows(NULL, NULL, 0, 8, NULL);
    assert(ok);
    ok = woodland_layout_calc_split_rows(NULL, NULL, 2, 8, rows);
    assert(!ok);
    ok = woodland_layout_calc_split_rows(&area, NULL, 2, 8, NULL);
    assert(!ok);

    /* NULL 权重：等分 + 余数给最后一行（无 gap） */
    ok = woodland_layout_calc_split_rows(&area, NULL, 3, 0, rows);
    assert(ok);
    assert(rows[0].x == 10 && rows[0].y == 20 && rows[0].width == 400 && rows[0].height == 33);
    assert(rows[1].x == 10 && rows[1].y == 53 && rows[1].height == 33);
    assert(rows[2].x == 10 && rows[2].y == 86 && rows[2].height == 34);

    /* 带 gap 与负数 gap 夹取为 0 */
    ok = woodland_layout_calc_split_rows(&area, NULL, 3, 8, rows);
    assert(ok);
    /* avail = 100 - 16 = 84 -> 28, 28, 28 */
    assert(rows[0].y == 20 && rows[0].height == 28);
    assert(rows[1].y == 56 && rows[1].height == 28);
    assert(rows[2].y == 92 && rows[2].height == 28);
    ok = woodland_layout_calc_split_rows(&area, NULL, 2, -5, rows);
    assert(ok);
    assert(rows[0].height == 50 && rows[1].height == 50 && rows[1].y == 70);

    /* 未调整权重（0.0）取正权重的平均值，且不写回输入数组 */
    double weights[3] = {2.0, 4.0, 0.0};
    struct wlr_box warea = {.x = 0, .y = 0, .width = 300, .height = 90};
    ok = woodland_layout_calc_split_rows(&warea, weights, 3, 0, rows);
    assert(ok);
    /* avg = 3.0, total = 9.0 -> 20, 40, 30 */
    assert(rows[0].height == 20 && rows[1].height == 40 && rows[2].height == 30);
    assert(weights[2] == 0.0);

    /* 全部 <= 0：退化为等分 */
    double zero_weights[2] = {0.0, -1.0};
    ok = woodland_layout_calc_split_rows(&warea, zero_weights, 2, 0, rows);
    assert(ok);
    assert(rows[0].height == 45 && rows[1].height == 45);

    /* 极小高度：avail < n 时每行至少 1px */
    struct wlr_box tiny = {.x = 5, .y = 6, .width = 100, .height = 2};
    ok = woodland_layout_calc_split_rows(&tiny, NULL, 3, 8, rows);
    assert(ok);
    assert(rows[0].height == 1 && rows[1].height == 1 && rows[2].height == 1);
    assert(rows[0].y == 6 && rows[1].y == 15 && rows[2].y == 24);
    (void)ok;
}

static void test_row_edges(void)
{
    uint32_t e = woodland_layout_calc_row_edges(0, 1);
    assert(e == 0);

    e = woodland_layout_calc_row_edges(0, 2);
    assert(e == WLR_EDGE_BOTTOM);
    e = woodland_layout_calc_row_edges(1, 2);
    assert(e == WLR_EDGE_TOP);

    e = woodland_layout_calc_row_edges(0, 3);
    assert(e == WLR_EDGE_BOTTOM);
    e = woodland_layout_calc_row_edges(1, 3);
    assert(e == (WLR_EDGE_TOP | WLR_EDGE_BOTTOM));
    e = woodland_layout_calc_row_edges(2, 3);
    assert(e == WLR_EDGE_TOP);
    (void)e;
}

static void test_master_zones(void)
{
    double f = woodland_layout_calc_clamp_master_fraction(-1.0);
    assert(f == WOODLAND_LAYOUT_MASTER_FRACTION_MIN);
    f = woodland_layout_calc_clamp_master_fraction(2.0);
    assert(f == WOODLAND_LAYOUT_MASTER_FRACTION_MAX);
    f = woodland_layout_calc_clamp_master_fraction(0.55);
    assert(f == 0.55);
    (void)f;

    struct wlr_box area = {.x = 10, .y = 20, .width = 1000, .height = 600};
    struct woodland_layout_master_zones zones = {0};
    struct woodland_layout_master_params params = {
        .fraction = 0.5,
        .master_count = 1,
        .stack_count = 0,
        .gap = WOODLAND_LAYOUT_MASTER_GAP,
    };

    /* 非法参数 */
    struct wlr_box empty = {.x = 0, .y = 0, .width = 0, .height = 600};
    bool ok = woodland_layout_calc_master_zones(NULL, &params, &zones);
    assert(!ok);
    ok = woodland_layout_calc_master_zones(&area, NULL, &zones);
    assert(!ok);
    ok = woodland_layout_calc_master_zones(&area, &params, NULL);
    assert(!ok);
    ok = woodland_layout_calc_master_zones(&empty, &params, &zones);
    assert(!ok);

    /* 单窗口：smartgaps 下 gap == 0 且占满可用区 */
    ok = woodland_layout_calc_master_zones(&area, &params, &zones);
    assert(ok);
    assert(zones.gap == 0);
    assert(zones.master.x == 10 && zones.master.y == 20 &&
           zones.master.width == 1000 && zones.master.height == 600);

    /* 只有 master（多窗口）或只有 stack（多窗口）：各自占满整个 area */
    params.master_count = 2;
    params.stack_count = 0;
    ok = woodland_layout_calc_master_zones(&area, &params, &zones);
    assert(ok);
    assert(zones.gap == WOODLAND_LAYOUT_MASTER_GAP);
    assert(zones.master.x == 10 && zones.master.width == 1000);

    params.master_count = 0;
    params.stack_count = 2;
    ok = woodland_layout_calc_master_zones(&area, &params, &zones);
    assert(ok);
    assert(zones.gap == WOODLAND_LAYOUT_MASTER_GAP);
    assert(zones.stack.x == 10 && zones.stack.width == 1000);

    /* 两区 50/50 切分 */
    params.master_count = 1;
    params.stack_count = 2;
    params.fraction = 0.5;
    ok = woodland_layout_calc_master_zones(&area, &params, &zones);
    assert(ok);
    assert(zones.gap == 8);
    assert(zones.master.x == 10 && zones.master.width == 500);
    assert(zones.stack.x == 518 && zones.stack.width == 492);

    /* 高占比时保证 stack 至少 1/4 宽 */
    params.fraction = 0.9;
    ok = woodland_layout_calc_master_zones(&area, &params, &zones);
    assert(ok);
    assert(zones.stack.width == 250);
    assert(zones.master.width == 742);
    assert(zones.stack.x == 10 + 742 + 8);

    /* 极窄区域：master 宽度至少 1px */
    struct wlr_box narrow = {.x = 0, .y = 0, .width = 4, .height = 100};
    params.fraction = 0.5;
    params.gap = 8;
    ok = woodland_layout_calc_master_zones(&narrow, &params, &zones);
    assert(ok);
    assert(zones.master.width >= 1);
    (void)ok;
}

static void test_scrolling(void)
{
    double w = woodland_layout_calc_clamp_column_width(0.0);
    assert(w == WOODLAND_LAYOUT_SCROLL_WIDTH_MIN);
    w = woodland_layout_calc_clamp_column_width(1.5);
    assert(w == WOODLAND_LAYOUT_SCROLL_WIDTH_MAX);
    w = woodland_layout_calc_clamp_column_width(0.6);
    assert(w == 0.6);
    (void)w;

    struct wlr_box area = {.x = 100, .y = 50, .width = 1000, .height = 600};
    struct woodland_layout_scroll_plan plan = {0};
    struct woodland_layout_scroll_params params = {
        .column_width = 0.6,
        .scroll_offset = 0.0,
        .scroll_to_focus = true,
        .columns = 0,
        .focus_column = 0,
        .gap = WOODLAND_LAYOUT_SCROLL_GAP,
    };

    /* 非法参数 */
    bool ok = woodland_layout_calc_scroll_plan(NULL, &params, &plan);
    assert(!ok);
    ok = woodland_layout_calc_scroll_plan(&area, NULL, &plan);
    assert(!ok);
    ok = woodland_layout_calc_scroll_plan(&area, &params, NULL);
    assert(!ok);
    ok = woodland_layout_calc_scroll_plan(&area, &params, &plan);
    assert(!ok);
    struct wlr_box zero_box = woodland_layout_calc_scroll_column_box(NULL, &plan, 0);
    assert(zero_box.width == 0 && zero_box.height == 0);
    zero_box = woodland_layout_calc_scroll_column_box(&area, NULL, 0);
    assert(zero_box.width == 0 && zero_box.height == 0);
    (void)zero_box;

    /* 单列居中且 gap == 0 */
    params.columns = 1;
    ok = woodland_layout_calc_scroll_plan(&area, &params, &plan);
    assert(ok);
    assert(plan.gap == 0);
    assert(plan.col_width == 600);
    assert(plan.focus_column == 0);
    assert(plan.focus_x == 100 + (1000 - 600) / 2);
    assert(plan.scroll_offset == (double)(100 - plan.focus_x));

    /* 多列相对焦点列左右推导 */
    params.columns = 4;
    params.focus_column = 2;
    params.column_width = 0.5;
    params.scroll_to_focus = true;
    ok = woodland_layout_calc_scroll_plan(&area, &params, &plan);
    assert(ok);
    assert(plan.gap == 8 && plan.col_width == 500);
    assert(plan.focus_x == 350);
    struct wlr_box c1 = woodland_layout_calc_scroll_column_box(&area, &plan, 1);
    struct wlr_box c2 = woodland_layout_calc_scroll_column_box(&area, &plan, 2);
    struct wlr_box c3 = woodland_layout_calc_scroll_column_box(&area, &plan, 3);
    assert(c1.x == 350 - 508 && c1.y == 50 && c1.width == 500 && c1.height == 600);
    assert(c2.x == 350 && c2.y == 50 && c2.width == 500 && c2.height == 600);
    assert(c3.x == 350 + 508 && c3.y == 50 && c3.width == 500 && c3.height == 600);
    (void)c1;
    (void)c2;
    (void)c3;

    /* scroll_to_focus == false：按 scroll_offset 推导并回写 */
    params.scroll_to_focus = false;
    params.scroll_offset = 120.0;
    params.focus_column = 99; /* 越界夹取到 columns - 1 */
    ok = woodland_layout_calc_scroll_plan(&area, &params, &plan);
    assert(ok);
    assert(plan.focus_column == 3);
    assert(plan.focus_x == 100 - 120);
    assert(plan.scroll_offset == 120.0);

    params.focus_column = -5; /* 负下标夹取到 0 */
    ok = woodland_layout_calc_scroll_plan(&area, &params, &plan);
    assert(ok);
    assert(plan.focus_column == 0);
    (void)ok;
}

int main(void)
{
    test_split_rows();
    test_row_edges();
    test_master_zones();
    test_scrolling();
    return 0;
}
