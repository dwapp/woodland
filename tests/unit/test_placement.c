// SPDX-License-Identifier: GPL-2.0-only
/*
 * 位置管理单测：输出查找、浮动判定、工作区变化目标、尺寸限制。
 * 纯几何（摆位/约束/贴边）的断言在 test_geometry.c，不需要起 display。
 */
#include <assert.h>
#include <stdbool.h>
#include <string.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_xdg_shell.h>
#include "scene.h"
#include <wlr/util/edges.h>

#include "layer.h"
#include "output.h"
#include "placement.h"
#include "ssd.h"
#include "view.h"
#include "woodland.h"

static struct woodland_output *add_output(struct woodland_server *server,
                                          int w, int h, int x, int y) {
    struct wlr_output *wlr_output = wlr_headless_add_output(server->backend, w, h);
    assert(wlr_output != NULL);
    wl_signal_emit_mutable(&server->backend->events.new_output, wlr_output);
    wlr_output_layout_add(server->output_layout, wlr_output, x, y);
    /* 找到刚加进来的 woodland_output（链表头是最后一个走完 init 的） */
    struct woodland_output *wo;
    wl_list_for_each(wo, &server->outputs, link) {
        if (wo->wlr_output == wlr_output) {
            return wo;
        }
    }
    assert(false);
    return NULL;
}

int main(void) {
    struct woodland_server server = {0};
    server.display = wl_display_create();
    assert(server.display);
    server.event_loop = wl_display_get_event_loop(server.display);
    server.backend = wlr_headless_backend_create(server.event_loop);
    assert(server.backend);
    server.renderer = wlr_renderer_autocreate(server.backend);
    assert(server.renderer);
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    assert(server.allocator);
    server.scene = wlr_scene_create();
    assert(server.scene);
    assert(woodland_output_init(&server));

    struct woodland_output *o1 = add_output(&server, 800, 600, 0, 0);
    struct wlr_box area;
    woodland_output_workarea(o1, &area);
    assert(area.x == 0 && area.y == 0 && area.width == 800 && area.height == 600);

    /* 与真实 SSD 边距保持一致（边框 1 + 标题栏），避免测试里写死一个过期的高度 */
    struct woodland_ssd_margins margins = {
        .left = WOODLAND_SSD_BORDER_W,
        .top = WOODLAND_SSD_BORDER_W + WOODLAND_SSD_TITLEBAR_H,
        .right = WOODLAND_SSD_BORDER_W,
        .bottom = WOODLAND_SSD_BORDER_W,
    };

    /* ---------- 多输出 ---------- */
    struct woodland_output *o2 = add_output(&server, 800, 600, 800, 0);
    struct wlr_box area2;
    woodland_output_workarea(o2, &area2);
    assert(area2.x == 800 && area2.width == 800);

    struct wlr_box hit;
    woodland_workarea_at(&server, 900, 100, &hit);
    assert(hit.x == 800);
    woodland_workarea_at(&server, 100, 100, &hit);
    assert(hit.x == 0);
    /* 输出之间的空隙：退化为最近/首个输出，不会给出零矩形 */
    woodland_workarea_at(&server, 5000, 5000, &hit);
    assert(hit.width > 0 && hit.height > 0);

    assert(woodland_output_at(&server, 900, 100) == o2);
    assert(woodland_output_at(&server, 100, 100) == o1);
    assert(woodland_output_at(&server, 5000, 5000) == NULL);

    /* 右/下侧的副屏：closest_point 返回的最近点在框内距右边 1/256 处，
     * 拿它加点偏移反查输出会探到框外。以前这里会退回首输出，把右副屏上
     * 的窗口按主屏工作区摆放（最大化/全屏摆错屏） */
    struct woodland_output *o3 = add_output(&server, 800, 600, 2400, 0);
    assert(woodland_output_nearest(&server, 100, 300) == o1);
    /* 空隙里：离 o3 左边更近 */
    assert(woodland_output_nearest(&server, 2300, 300) == o3);
    /* 拖到最右输出的外面：仍应判给 o3，而不是首输出 */
    assert(woodland_output_nearest(&server, 3000, 300) == o3);
    woodland_workarea_at(&server, 3000, 300, &hit);
    assert(hit.x == 2400 && hit.width == 800);

    /* 最大化几何按输出算：副屏最大化不该跑到主屏 */
    struct wlr_box max2 = woodland_view_maximized_geometry_on(&server, o2);
    assert(max2.x == 800 && max2.width == 800);
    struct wlr_box max1 = woodland_view_maximized_geometry_on(&server, o1);
    assert(max1.x == 0 && max1.width == 800);

    /*
     * ---------- 输出边的"布局外沿 vs 显示器接缝" ----------
     * 布局 o1[0,800) o2[800,1600) 空隙 o3[2400,3200)。
     * 接缝（外面还有显示器）要防抖，外沿与空隙可以立刻给预览。
     */
    assert(woodland_snap_edge_is_layout_edge(server.output_layout, o1->wlr_output, WLR_EDGE_LEFT));
    /* o1 右边紧挨 o2：是接缝 */
    assert(!woodland_snap_edge_is_layout_edge(server.output_layout, o1->wlr_output,
                                              WLR_EDGE_RIGHT));
    /* 没有任何显示器在 o1 上下：外沿 */
    assert(woodland_snap_edge_is_layout_edge(server.output_layout, o1->wlr_output, WLR_EDGE_TOP));
    assert(woodland_snap_edge_is_layout_edge(server.output_layout, o1->wlr_output,
                                             WLR_EDGE_BOTTOM));
    /* o2 左边是 o1（接缝），右边是空隙（无输出 → 按外沿处理） */
    assert(!woodland_snap_edge_is_layout_edge(server.output_layout, o2->wlr_output,
                                              WLR_EDGE_LEFT));
    assert(woodland_snap_edge_is_layout_edge(server.output_layout, o2->wlr_output,
                                             WLR_EDGE_RIGHT));
    /* 最右输出：左邻近空隙、右边是墙 */
    assert(woodland_snap_edge_is_layout_edge(server.output_layout, o3->wlr_output, WLR_EDGE_LEFT));
    assert(woodland_snap_edge_is_layout_edge(server.output_layout, o3->wlr_output,
                                             WLR_EDGE_RIGHT));
    /* 拿不到布局/输出：按外沿处理（宁可少一次防抖，也不要永远不出预览） */
    assert(woodland_snap_edge_is_layout_edge(NULL, o1->wlr_output, WLR_EDGE_LEFT));
    assert(woodland_snap_edge_is_layout_edge(server.output_layout, NULL, WLR_EDGE_LEFT));
    /* 非单边（例如 LEFT|TOP 传进来）：不参与判定，直接按外沿 */
    assert(woodland_snap_edge_is_layout_edge(server.output_layout, o1->wlr_output,
                                              WLR_EDGE_LEFT | WLR_EDGE_TOP));

    /* ---------- 尺寸限制（无客户端时是 1/1/无上限） ---------- */
    struct woodland_view fake_view = {0};
    int min_w, min_h, max_w, max_h;
    woodland_view_size_limits(&fake_view, &min_w, &min_h, &max_w, &max_h);
    assert(min_w == 1 && min_h == 1 && max_w == 0 && max_h == 0);

    /* ---------- 浮动状态判定与非浮动窗口不重放 ---------- */
    struct woodland_view v = {0};
    assert(woodland_view_is_floating(&v));
    v.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;
    assert(!woodland_view_is_floating(&v));
    v.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    v.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    assert(!woodland_view_is_floating(&v));
    v.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    v.snapped_edges = 1;
    assert(!woodland_view_is_floating(&v));

    /* 全屏窗口调用 woodland_view_place_initial 绝不修改场景节点位置（避让 workarea 的 bug 修复） */
    v.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;
    v.server = &server;
    v.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    wlr_scene_node_set_position(&v.scene_tree->node, 0, 0);
    woodland_view_place_initial(&v);
    assert(v.scene_tree->node.x == 0);
    assert(v.scene_tree->node.y == 0);
    wlr_scene_node_destroy(&v.scene_tree->node);

    /* ---------- 可用区域变化决策纯函数（最大化 / 全屏 / 贴边 / 浮动） ---------- */
    struct wlr_box small_area = { .x = 0, .y = 40, .width = 800, .height = 520 };
    struct wlr_box full_800 = { .x = 0, .y = 0, .width = 800, .height = 600 };
    struct wlr_box target = {0};

    /* 1. 最大化：工作区变小与变大均触发 RESIZE，已匹配则 NONE */
    struct woodland_view tv = {
        .server = &server,
        .presentation = { .mode = WOODLAND_VIEW_MODE_MAXIMIZED },
    };
    struct wlr_box cur = { .x = 0, .y = 0, .width = 800, .height = 600 };
    assert(woodland_view_workarea_target(&tv, &small_area, &full_800, &cur, &target) ==
           WOODLAND_WORKAREA_RESIZE);
    assert(wlr_box_equal(&target, &small_area));
    assert(woodland_view_workarea_target(&tv, &small_area, &full_800, &small_area, &target) ==
           WOODLAND_WORKAREA_NONE);
    /* 面积变大（800x520 -> 800x600） */
    assert(woodland_view_workarea_target(&tv, &full_800, &full_800, &small_area, &target) ==
           WOODLAND_WORKAREA_RESIZE);
    assert(wlr_box_equal(&target, &full_800));

    /* 2. 全屏：有效 full_area 触发 RESIZE，无效全 0 矩形则返回 NONE（不会缩成 1x1） */
    tv = (struct woodland_view){
        .server = &server,
        .presentation = { .mode = WOODLAND_VIEW_MODE_FULLSCREEN },
    };
    cur = (struct wlr_box){ .x = 0, .y = 0, .width = 640, .height = 480 };
    assert(woodland_view_workarea_target(&tv, &small_area, &full_800, &cur, &target) ==
           WOODLAND_WORKAREA_RESIZE);
    assert(wlr_box_equal(&target, &full_800));
    struct wlr_box zero_box = {0};
    assert(woodland_view_workarea_target(&tv, &small_area, &zero_box, &cur, &target) ==
           WOODLAND_WORKAREA_NONE);

    /* 3. 贴边：合法边触发 RESIZE 到对应贴边框；非法边组合直接 NONE（不掉进浮动分支） */
    tv = (struct woodland_view){ .server = &server, .snapped_edges = WLR_EDGE_LEFT };
    cur = (struct wlr_box){ .x = 0, .y = 0, .width = 400, .height = 600 };
    assert(woodland_view_workarea_target(&tv, &small_area, &full_800, &cur, &target) ==
           WOODLAND_WORKAREA_RESIZE);
    assert(target.x == 0 && target.y == 40 && target.width == 400 && target.height == 520);
    tv.snapped_edges = WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
    assert(woodland_view_workarea_target(&tv, &small_area, &full_800, &cur, &target) ==
           WOODLAND_WORKAREA_NONE);

    /* 4. 浮动与 grabbed_view 跳过 */
    tv = (struct woodland_view){ .server = &server };
    cur = (struct wlr_box){ .x = 100, .y = 0, .width = 300, .height = 200 };
    assert(woodland_view_workarea_target(&tv, &small_area, &full_800, &cur, &target) ==
           WOODLAND_WORKAREA_MOVE);
    assert(target.x == 100 && target.y == 40);
    server.grabbed_view = &tv;
    assert(woodland_view_workarea_target(&tv, &small_area, &full_800, &cur, &target) ==
           WOODLAND_WORKAREA_NONE);
    server.grabbed_view = NULL;

    /* ---------- 可用区域变化后同步最大化窗口与浮动窗口位置 ---------- */
    wl_list_init(&server.views);
    o1->usable_area = (struct wlr_box){ .x = 0, .y = 40, .width = 800, .height = 520 };
    o1->usable_area_valid = true;

    /* 最大化窗口：同步新工作区尺寸与位置 */
    struct wlr_xdg_surface max_base = {0};
    max_base.geometry = (struct wlr_box){ .width = 800, .height = 600 - WOODLAND_SSD_TITLEBAR_H };
    struct wlr_xdg_toplevel max_tl = { .base = &max_base };
    struct woodland_view max_v = {0};
    max_v.server = &server;
    max_v.xdg_toplevel = &max_tl;
    max_v.mapped = true;
    max_v.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    max_v.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    wlr_scene_node_set_position(&max_v.scene_tree->node, 0, WOODLAND_SSD_TITLEBAR_H);
    wl_list_insert(&server.views, &max_v.link);

    /* SSD 浮动窗口：原本在 y=0 处，顶部新增 40px 面板后标题栏完全被盖住 -> 下移至 y=40 */
    struct wlr_xdg_surface ssd_base = {0};
    ssd_base.geometry = (struct wlr_box){ .width = 300, .height = 200 };
    struct wlr_xdg_toplevel ssd_tl = { .base = &ssd_base };
    struct woodland_view ssd_v = {0};
    ssd_v.server = &server;
    ssd_v.xdg_toplevel = &ssd_tl;
    ssd_v.mapped = true;
    ssd_v.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    wlr_scene_node_set_position(&ssd_v.scene_tree->node, 100 + margins.left, 0 + margins.top);
    wl_list_insert(&server.views, &ssd_v.link);

    /* CSD 浮动窗口：原本在 y=560 处，底部缩窄到 560 后标题栏完全在屏幕外 -> 上移露出近似 SSD 标题栏 */
    struct wlr_xdg_surface csd_base = {0};
    csd_base.geometry = (struct wlr_box){ .width = 300, .height = 200 };
    struct wlr_xdg_toplevel csd_tl = { .base = &csd_base };
    struct woodland_view csd_v = {0};
    csd_v.server = &server;
    csd_v.xdg_toplevel = &csd_tl;
    csd_v.mapped = true;
    csd_v.deco_csd = true;
    csd_v.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    wlr_scene_node_set_position(&csd_v.scene_tree->node, 100, 560);
    wl_list_insert(&server.views, &csd_v.link);

    /* 未 mapped 视图：即使标题栏在屏幕外也不应被移动 */
    struct wlr_xdg_surface unmapped_base = {0};
    unmapped_base.geometry = (struct wlr_box){ .width = 300, .height = 200 };
    struct wlr_xdg_toplevel unmapped_tl = { .base = &unmapped_base };
    struct woodland_view unmapped_v = {0};
    unmapped_v.server = &server;
    unmapped_v.xdg_toplevel = &unmapped_tl;
    unmapped_v.mapped = false;
    unmapped_v.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    wlr_scene_node_set_position(&unmapped_v.scene_tree->node, 100, -500);
    wl_list_insert(&server.views, &unmapped_v.link);

    /* 输出正在销毁时守卫：直接跳过，不动任何视图 */
    o1->destroying = true;
    woodland_shell_handle_output_workarea_change(&server, o1);
    assert(max_v.scene_tree->node.y == WOODLAND_SSD_TITLEBAR_H);
    o1->destroying = false;

    woodland_shell_handle_output_workarea_change(&server, o1);

    /* 最大化窗口位置已移到 y=40 + titlebar_h */
    assert(max_v.scene_tree->node.x == 0);
    assert(max_v.scene_tree->node.y == 40 + WOODLAND_SSD_TITLEBAR_H);
    /* SSD 浮动窗口外框 y 移到 40，内容 y = 40 + margins.top */
    assert(ssd_v.scene_tree->node.x == 100 + margins.left);
    assert(ssd_v.scene_tree->node.y == 40 + margins.top);
    /* CSD 浮动窗口按 WOODLAND_SSD_TITLEBAR_H 近似标题栏高度拉回到 560 - WOODLAND_SSD_TITLEBAR_H */
    assert(csd_v.scene_tree->node.x == 100);
    assert(csd_v.scene_tree->node.y == 40 + 520 - WOODLAND_SSD_TITLEBAR_H);
    /* 未 mapped 视图保持原位 */
    assert(unmapped_v.scene_tree->node.y == -500);

    /* 验证 layer.c 接线：woodland_layer_arrange 检测到 usable_area 恢复 800x600 后自动触发重排 */
    woodland_layer_arrange(&server, o1);
    assert(o1->usable_area.x == 0 && o1->usable_area.y == 0 &&
           o1->usable_area.width == 800 && o1->usable_area.height == 600);
    assert(max_v.scene_tree->node.x == 0);
    assert(max_v.scene_tree->node.y == WOODLAND_SSD_TITLEBAR_H);

    wl_list_remove(&unmapped_v.link);
    wl_list_remove(&csd_v.link);
    wl_list_remove(&ssd_v.link);
    wl_list_remove(&max_v.link);
    wlr_scene_node_destroy(&unmapped_v.scene_tree->node);
    wlr_scene_node_destroy(&csd_v.scene_tree->node);
    wlr_scene_node_destroy(&ssd_v.scene_tree->node);
    wlr_scene_node_destroy(&max_v.scene_tree->node);

    woodland_output_finish(&server);
    wlr_scene_node_destroy(&server.scene->tree.node);
    server.scene = NULL;
    wlr_allocator_destroy(server.allocator);
    server.allocator = NULL;
    wlr_renderer_destroy(server.renderer);
    server.renderer = NULL;
    wlr_backend_destroy(server.backend);
    server.backend = NULL;
    wl_display_destroy(server.display);
    server.display = NULL;
    return 0;
}
