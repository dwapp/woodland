// SPDX-License-Identifier: GPL-2.0-only
/*
 * 纯几何单测（src/geometry）：摆位、约束、贴边、策略名。
 *
 * 只链 geometry_lib：不建 display / scene / server，毫秒级。这里的断言原先挤在
 * test_placement.c 里，要起 headless 合成器才能跑。
 */
#include <assert.h>
#include <stdbool.h>
#include <string.h>

#include <wlr/util/edges.h>

#include "geometry.h"

int main(void) {
    struct wlr_box area = {.x = 0, .y = 0, .width = 800, .height = 600};
    struct woodland_ssd_margins margins = {.left = 1, .top = 34, .right = 1, .bottom = 1};

    /* ---------- 贴边铺满 ---------- */
    struct wlr_box tile;
    /* 左边：半屏，内容原点让出左边距，外框左上贴工作区左上 */
    assert(woodland_snap_tile_box(&area, WLR_EDGE_LEFT, &tile));
    assert(tile.x == 0 && tile.y == 0);
    assert(tile.width == 400 && tile.height == 600);
    /* 右边：贴右半屏 */
    assert(woodland_snap_tile_box(&area, WLR_EDGE_RIGHT, &tile));
    assert(tile.x == 400 && tile.width == 400);
    /* 上边单独：整块工作区（最大化语义） */
    assert(woodland_snap_tile_box(&area, WLR_EDGE_TOP, &tile));
    assert(tile.x == 0 && tile.y == 0);
    assert(tile.width == 800 && tile.height == 600);
    /* 左上角：四分之一屏 */
    assert(woodland_snap_tile_box(&area, WLR_EDGE_LEFT | WLR_EDGE_TOP, &tile));
    assert(tile.width == 400 && tile.height == 300);
    /* 右下角：四分之一屏贴右下 */
    assert(woodland_snap_tile_box(&area, WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM, &tile));
    assert(tile.x == 400 && tile.y == 300);
    assert(tile.width == 400 && tile.height == 300);
    /* 左右同时贴住：没有半屏语义 */
    assert(!woodland_snap_tile_box(&area, WLR_EDGE_LEFT | WLR_EDGE_RIGHT, &tile));
    /* 没有边：不铺满 */
    assert(!woodland_snap_tile_box(&area, 0, &tile));

    /* ---------- 光标贴边触发判定（唯一触发条件，阈值 20） ---------- */
    /* 1. 左沿中间（height=600，角区域为 <150 和 >450，中间 150~450） */
    assert(woodland_snap_cursor_edges(&area, 5, 300, 20) == WLR_EDGE_LEFT);
    /* 2. 左沿上部（y=50 <= 150） -> 左上 1/4 屏 */
    assert(woodland_snap_cursor_edges(&area, 10, 50, 20) == (WLR_EDGE_LEFT | WLR_EDGE_TOP));
    /* 3. 左沿下部（y=550 >= 450） -> 左下 1/4 屏 */
    assert(woodland_snap_cursor_edges(&area, 15, 550, 20) == (WLR_EDGE_LEFT | WLR_EDGE_BOTTOM));
    /* 4. 右沿中间 -> 右半屏 */
    assert(woodland_snap_cursor_edges(&area, 795, 300, 20) == WLR_EDGE_RIGHT);
    /* 5. 右沿上部 -> 右上 1/4 屏 */
    assert(woodland_snap_cursor_edges(&area, 785, 100, 20) == (WLR_EDGE_RIGHT | WLR_EDGE_TOP));
    /* 6. 右沿下部 -> 右下 1/4 屏 */
    assert(woodland_snap_cursor_edges(&area, 790, 500, 20) == (WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM));
    /* 7. 上沿中间（不在左右边缘阈值内） -> 最大化 (TOP) */
    assert(woodland_snap_cursor_edges(&area, 400, 10, 20) == WLR_EDGE_TOP);
    /* 8. 屏幕中央 -> 不触发 */
    assert(woodland_snap_cursor_edges(&area, 400, 300, 20) == 0);
    /* 9. 略超出屏幕边缘（拖到边缘外面 5px） -> 依然触发 */
    assert(woodland_snap_cursor_edges(&area, -5, 300, 20) == WLR_EDGE_LEFT);
    assert(woodland_snap_cursor_edges(&area, 400, -5, 20) == WLR_EDGE_TOP);
    /* 10. 距离边缘超过阈值（x=30 > 20） -> 不触发 */
    assert(woodland_snap_cursor_edges(&area, 30, 300, 20) == 0);

    /* ---------- 约束 ---------- */
    struct wlr_box box = { .x = -50, .y = -80, .width = 300, .height = 200 };
    woodland_box_constrain(&box, &area);
    assert(box.x == 0 && box.y == 0);
    box = (struct wlr_box){ .x = 700, .y = 500, .width = 300, .height = 200 };
    woodland_box_constrain(&box, &area);
    assert(box.x == 500 && box.y == 400);
    /* 比工作区大：贴左上，不让左上角跑出去 */
    box = (struct wlr_box){ .x = 100, .y = 100, .width = 900, .height = 700 };
    woodland_box_constrain(&box, &area);
    assert(box.x == 0 && box.y == 0);

    /* ---------- 放置策略 ---------- */
    struct wlr_box place;
    /*
     * 居中：外框 (400+左+右) x (300+上+下) 居中 → 外框原点，
     * 内容原点再加左上边距 (margins.left, margins.top)
     */
    woodland_placement_center(&area, 400, 300, &margins, &place);
    assert(place.x == (800 - (400 + margins.left + margins.right)) / 2 + margins.left);
    assert(place.y == (600 - (300 + margins.top + margins.bottom)) / 2 + margins.top);
    assert(place.width == 400 && place.height == 300);

    /* 光标处：外框左上角贴光标 */
    woodland_placement_cursor(&area, 100, 120, 300, 200, &margins, &place);
    assert(place.x == 100 + margins.left && place.y == 120 + margins.top);
    /* 光标贴右下角：整体拉回工作区内 */
    woodland_placement_cursor(&area, 790, 590, 300, 200, &margins, &place);
    assert(place.x + place.width + margins.right <= 800);
    assert(place.y + place.height + margins.bottom <= 600);

    /*
     * 自动放置：已有窗口占满左上 400x300，候选里应当选不与它重叠的位置。
     * 期望结果在左侧之外（x >= 400）或下方（y >= 300）。
     */
    struct wlr_box obstacles[1] = {
        { .x = 0, .y = 0, .width = 400, .height = 300 },
    };
    woodland_placement_autoplace(&area, 300, 200, &margins, obstacles, 1, 0, &place);
    {
        struct wlr_box cand = {
            .x = place.x - margins.left,
            .y = place.y - margins.top,
            .width = place.width + margins.left + margins.right,
            .height = place.height + margins.top + margins.bottom,
        };
        bool no_overlap = (cand.x >= 400) || (cand.y >= 300);
        assert(no_overlap);
    }

    /* ---------- 策略名解析 ---------- */
    enum woodland_placement_policy policy;
    assert(woodland_placement_policy_parse("autoplace", &policy));
    assert(policy == WOODLAND_PLACE_AUTOPLACE);
    assert(woodland_placement_policy_parse("center", &policy));
    assert(policy == WOODLAND_PLACE_CENTER);
    assert(woodland_placement_policy_parse("cursor", &policy));
    assert(policy == WOODLAND_PLACE_CURSOR);
    assert(woodland_placement_policy_parse("cascade", &policy));
    assert(policy == WOODLAND_PLACE_CASCADE);
    assert(!woodland_placement_policy_parse("nonsense", &policy));
    assert(strcmp(woodland_placement_policy_name(WOODLAND_PLACE_AUTOPLACE),
                  "autoplace") == 0);

    /* ---------- 标题栏约束（纯函数） ---------- */
    struct wlr_box workarea = { .x = 0, .y = 40, .width = 800, .height = 520 };
    int tb_h = 33;
    /* 1. 完全在顶部之上（如顶部新出现 40px 面板）-> 拉回 workarea.y */
    struct wlr_box tb_box = { .x = 100, .y = 0, .width = 300, .height = 200 };
    woodland_box_constrain_titlebar(&tb_box, tb_h, &workarea);
    assert(tb_box.x == 100 && tb_box.y == 40);
    /* 2. 完全在底部之下（y >= 40 + 520 = 560）-> 拉回 560 - 33 = 527 */
    tb_box = (struct wlr_box){ .x = 100, .y = 570, .width = 300, .height = 200 };
    woodland_box_constrain_titlebar(&tb_box, tb_h, &workarea);
    assert(tb_box.x == 100 && tb_box.y == 527);
    /* 3. 完全在左侧之外 -> 拉回 workarea.x */
    tb_box = (struct wlr_box){ .x = -350, .y = 100, .width = 300, .height = 200 };
    woodland_box_constrain_titlebar(&tb_box, tb_h, &workarea);
    assert(tb_box.x == 0 && tb_box.y == 100);
    /* 4. 完全在右侧之外 -> 拉回 workarea.x + width - box.width */
    tb_box = (struct wlr_box){ .x = 850, .y = 100, .width = 300, .height = 200 };
    woodland_box_constrain_titlebar(&tb_box, tb_h, &workarea);
    assert(tb_box.x == 500 && tb_box.y == 100);
    /* 5. 仅部分超出底边与右边（未完全超出）-> 原地不动 */
    tb_box = (struct wlr_box){ .x = 700, .y = 545, .width = 300, .height = 200 };
    woodland_box_constrain_titlebar(&tb_box, tb_h, &workarea);
    assert(tb_box.x == 700 && tb_box.y == 545);

    /* ---------- 层叠摆位 ---------- */
    {
        struct wlr_box place;
        /* cascade=0：工作区居中 */
        woodland_view_placement(&area, 400, 300, &margins, 0, &place);
        assert(place.x == (800 - (400 + 2)) / 2 + margins.left);
        assert(place.y == (600 - (300 + 35)) / 2 + margins.top);
        /* 层叠按像素往右下偏移 */
        struct wlr_box p2;
        woodland_view_placement(&area, 400, 300, &margins, 32, &p2);
        assert(p2.x == place.x + 32 && p2.y == place.y + 32);
        /* 层叠远超可用空间：回绕后外框仍整体在工作区内 */
        woodland_view_placement(&area, 400, 300, &margins, 100000, &place);
        assert(place.x - margins.left >= 0 && place.y - margins.top >= 0);
        assert(place.x + place.width + margins.right <= 800);
        assert(place.y + place.height + margins.bottom <= 600);
        /* 窗口比工作区大：贴左上 */
        woodland_view_placement(&area, 1000, 800, &margins, 0, &place);
        assert(place.x == margins.left && place.y == margins.top);
    }

    /* ---------- 自动放置边界 ---------- */
    {
        struct wlr_box place;
        /* 没有障碍：取第一个候选（工作区左上） */
        woodland_placement_autoplace(&area, 300, 200, &margins, NULL, 0, 0, &place);
        assert(place.x == margins.left && place.y == margins.top);
        assert(place.width == 300 && place.height == 200);
    }

    /* ---------- 相对父窗口居中 ---------- */
    {
        struct wlr_box parent = {.x = 100, .y = 100, .width = 400, .height = 300};
        struct wlr_box place;
        woodland_view_center_on(&parent, 200, 100, &margins, &area, &place);
        assert(place.x == 100 + (400 - 202) / 2 + margins.left);
        assert(place.y == 100 + (300 - 135) / 2 + margins.top);
        /* 父窗口在工作区外：结果被拉回工作区 */
        struct wlr_box far = {.x = 5000, .y = 5000, .width = 400, .height = 300};
        woodland_view_center_on(&far, 200, 100, &margins, &area, &place);
        assert(place.x - margins.left >= 0 && place.x + place.width + margins.right <= 800);
        assert(place.y - margins.top >= 0 && place.y + place.height + margins.bottom <= 600);
    }

    /* ---------- 轴向吸附 ---------- */
    assert(woodland_snap_axis(300, 200, 10, 790, NULL, 0, 20) == 300);
    assert(woodland_snap_axis(15, 200, 10, 790, NULL, 0, 20) == 10);
    assert(woodland_snap_axis(575, 200, 10, 790, NULL, 0, 20) == 590);
    /* 贴其它窗口的边：起边或末边 */
    {
        int edges[] = {400};
        assert(woodland_snap_axis(395, 100, 0, 1000, edges, 1, 20) == 400);
        assert(woodland_snap_axis(295, 100, 0, 1000, edges, 1, 20) == 300);
        /* 窗口比区间还大：原样返回 */
        assert(woodland_snap_axis(5, 2000, 0, 1000, edges, 1, 20) == 5);
    }

    /* ---------- 空指针/空区域不崩 ---------- */
    {
        struct wlr_box b = {.x = 1, .y = 2, .width = 3, .height = 4};
        struct wlr_box empty = {0};
        woodland_box_constrain(&b, &empty);
        woodland_box_constrain(NULL, &area);
        woodland_box_constrain_titlebar(&b, 30, &empty);
        assert(b.x == 1 && b.y == 2);
        assert(!woodland_snap_tile_box(NULL, WLR_EDGE_LEFT, &b));
        assert(woodland_snap_cursor_edges(NULL, 0, 0, 20) == 0);
    }

    return 0;
}
