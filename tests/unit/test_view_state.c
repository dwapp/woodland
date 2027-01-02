// SPDX-License-Identifier: GPL-2.0-only
#include "config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/addon.h>
#include <wlr/util/edges.h>

#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "focus.h"
#include "layer.h"
#include "layout.h"
#include "output.h"
#include "placement.h"
#include "rule_apply.h"
#include "scene.h"
#include "selfcheck.h"
#include "session_lock.h"
#include "ssd.h"
#include "trace.h"
#include "view.h"
#include "shell.h"
#include "window_switcher.h"
#include "woodland.h"
#include "woodland_config.h"
#include "workspace.h"

#include "harness.h"

struct test_xdg_view {
    struct woodland_view view;
    struct wlr_xdg_toplevel toplevel;
    struct wlr_xdg_surface xdg_surface;
    struct wlr_surface surface;
};

static int view_changed_count = 0;

static void on_view_changed(struct wl_listener *listener, void *data)
{
    (void)listener;
    (void)data;
    view_changed_count++;
}

static void on_dde_role_notify(struct woodland_view *view, void *user_data)
{
    (void)view;
    int *cnt = user_data;
    (*cnt)++;
}

static struct woodland_output *find_output(struct woodland_server *server,
                                           struct wlr_output *wlr_output)
{
    struct woodland_output *wo;
    wl_list_for_each(wo, &server->outputs, link)
    {
        if (wo->wlr_output == wlr_output) {
            return wo;
        }
    }
    return NULL;
}

static void assert_box_eq(struct wlr_box box, int x, int y, int width, int height)
{
    assert(box.x == x);
    assert(box.y == y);
    assert(box.width == width);
    assert(box.height == height);
}

/* 贴边写入沿用 view_set_mode 的转换结果约定，用例只关心"这条路走通了没有" */
static bool view_snap_ok(struct woodland_view *view, uint32_t edges,
                         struct woodland_output *output)
{
    return woodland_view_transition_ok(woodland_view_set_snap(view, edges, output));
}

static void assert_selfcheck_all_ok(struct woodland_server *server, const char *stage)
{
    struct woodland_check checks[WOODLAND_SELFCHECK_MAX];
    int n = woodland_selfcheck_collect(server, checks, WOODLAND_SELFCHECK_MAX);
    assert(n > 0);
    for (int i = 0; i < n; i++) {
        if (!checks[i].ok) {
            fprintf(stderr, "self-check %s failed at %s: expected %s, got %s\n",
                    checks[i].name, stage, checks[i].expected, checks[i].actual);
            assert(0);
        }
    }
}

static void init_xdg_view(struct test_xdg_view *tv, struct woodland_server *server,
                          struct woodland_workspace *ws, uint32_t id,
                          int x, int y, int w, int h, bool deco_csd)
{
    memset(tv, 0, sizeof(*tv));
    tv->view.id = id;
    tv->view.server = server;
    tv->view.type = WOODLAND_VIEW_XDG;
    tv->view.xdg_toplevel = &tv->toplevel;
    tv->view.workspace = ws;
    tv->view.mapped = true;
    tv->view.placed = true;
    tv->view.deco_csd = deco_csd;

    tv->toplevel.base = &tv->xdg_surface;
    tv->xdg_surface.surface = &tv->surface;
    tv->xdg_surface.role = WLR_XDG_SURFACE_ROLE_TOPLEVEL;
    tv->xdg_surface.toplevel = &tv->toplevel;
    tv->xdg_surface.geometry = (struct wlr_box){.x = 0, .y = 0, .width = w, .height = h};
    wl_list_init(&tv->xdg_surface.popups);

    wlr_addon_set_init(&tv->surface.addons);
    wl_list_init(&tv->surface.current.subsurfaces_below);
    wl_list_init(&tv->surface.current.subsurfaces_above);

    tv->view.scene_tree = wlr_scene_tree_create(ws->tree);
    assert(tv->view.scene_tree != NULL);
    tv->view.scene_tree->node.data = &tv->view;
    tv->xdg_surface.data = tv->view.scene_tree;
    wlr_scene_node_set_position(&tv->view.scene_tree->node, x, y);

    wl_list_insert(&server->views, &tv->view.link);
    woodland_view_init_handles(&tv->view);
    assert(tv->view.toplevel_handle != NULL);
}

static void fini_xdg_view(struct test_xdg_view *tv)
{
    if (tv->view.server && tv->view.server->focused_view == &tv->view) {
        woodland_focus_none(tv->view.server);
    }
    if (tv->view.ssd) {
        woodland_ssd_destroy(&tv->view);
    }
    woodland_view_finish_handles(&tv->view);
    if (tv->view.link.prev && tv->view.link.next) {
        wl_list_remove(&tv->view.link);
    }
    if (tv->view.scene_tree) {
        wlr_scene_node_destroy(&tv->view.scene_tree->node);
        tv->view.scene_tree = NULL;
    }
    wlr_addon_set_finish(&tv->surface.addons);
}

    /*
     * 25. P1：woodland_view_move_to_output() 统一入口（消除跨输出工作区迁移旁路）
     *     覆盖：参数/输出守卫、幂等 UNCHANGED、STACKING↔STACKING 居中与越界约束、
     *           目标工作区 OVERLAY 层级 Z 序保持、贴边迁入 MASTER、平铺迁回 STACKING、
     *           FULLSCREEN / MAXIMIZED 跨屏迁移与 TOP layer 隐藏切换。
     */
static void test_move_to_output(struct woodland_server *server,
                                struct woodland_output *wo1, struct woodland_output *wo2,
                                struct wlr_output *out1, struct wlr_output *out2)
{
    uint32_t top = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
    int prev_changes = view_changed_count;
    struct woodland_workspace_group mg1 = {0};
    struct woodland_workspace_group mg2 = {0};
    test_workspace_group_init(server, &mg1);
    mg1.output = wo1;
    mg1.wlr_output = out1;
    wl_list_insert(server->workspace_groups.prev, &mg1.link);

    test_workspace_group_init(server, &mg2);
    mg2.output = wo2;
    mg2.wlr_output = out2;
    wl_list_insert(server->workspace_groups.prev, &mg2.link);

    struct woodland_workspace mws1 = {
        .server = server,
        .name = "m1",
        .tree = wlr_scene_tree_create(mg1.tree),
    };
    struct woodland_workspace mws2 = {
        .server = server,
        .name = "m2",
        .tree = wlr_scene_tree_create(mg2.tree),
    };
    assert(mws1.tree != NULL && mws2.tree != NULL);
    woodland_layout_init(&mws1.layout, &mws1);
    woodland_layout_init(&mws2.layout, &mws2);
    wl_list_insert(server->workspaces.prev, &mws1.link);
    wl_list_insert(server->workspaces.prev, &mws2.link);
    test_workspace_attach(&mg1, &mws1);
    test_workspace_attach(&mg2, &mws2);
    woodland_workspace_switch_focus(server, &mws1, false);
    assert(server->active_group == &mg1 && server->active_workspace == &mws1);

    struct test_xdg_view mv1, mv2, ov;
    init_xdg_view(&mv1, server, &mws1, 14, 100, 100, 600, 400, false);
    init_xdg_view(&mv2, server, &mws1, 15, 200, 140, 1400, 900, false);
    init_xdg_view(&ov, server, &mws2, 16, 1960, 40, 300, 200, false);
    woodland_ssd_create(&mv1.view);
    woodland_ssd_create(&mv2.view);
    woodland_ssd_create(&ov.view);
    ov.view.dde_shell.active = true;
    woodland_view_sync_dde_role(&ov.view, WOODLAND_DDE_SHELL_ROLE_OVERLAY);

    woodland_focus_view(&mv1.view, true);
    assert(server->focused_view == &mv1.view);
    assert(mv1.view.activated);

    /* 25a. 拒绝与无输出守卫：不得提前改掉 workspace 或焦点 */
    assert(woodland_view_move_to_output(NULL, wo2) == WOODLAND_VIEW_TRANSITION_REJECTED);
    mv1.view.mapped = false;
    assert(woodland_view_move_to_output(&mv1.view, wo2) == WOODLAND_VIEW_TRANSITION_REJECTED);
    assert(mv1.view.workspace == &mws1);
    mv1.view.mapped = true;
    mv1.view.destroying = true;
    assert(woodland_view_move_to_output(&mv1.view, wo2) == WOODLAND_VIEW_TRANSITION_REJECTED);
    assert(mv1.view.workspace == &mws1);
    mv1.view.destroying = false;

    /* target 必填：NULL 是调用方错误，按参数非法处理（输出不可用才是 NO_OUTPUT） */
    assert(woodland_view_move_to_output(&mv1.view, NULL) == WOODLAND_VIEW_TRANSITION_REJECTED);
    wo2->destroying = true;
    assert(woodland_view_move_to_output(&mv1.view, wo2) == WOODLAND_VIEW_TRANSITION_NO_OUTPUT);
    wo2->destroying = false;
    out2->enabled = false;
    assert(woodland_view_move_to_output(&mv1.view, wo2) == WOODLAND_VIEW_TRANSITION_NO_OUTPUT);
    out2->enabled = true;
    assert(mv1.view.workspace == &mws1);
    assert(server->active_workspace == &mws1);

    /* 25b. 已在目标输出与工作区：返回 UNCHANGED 且不扰动位置、view_changed 与焦点
     *      （焦点刻意先放到另一个窗口上：旧实现结尾无条件 focus，会把它抢回来） */
    woodland_focus_view(&mv2.view, true);
    assert(server->focused_view == &mv2.view);
    prev_changes = view_changed_count;
    assert(woodland_view_move_to_output(&mv1.view, wo1) == WOODLAND_VIEW_TRANSITION_UNCHANGED);
    /* 先断焦点：焦点若被抢走会顺带 emit，计数断言会掩盖真正的原因 */
    assert(server->focused_view == &mv2.view);
    assert(mv1.view.scene_tree->node.x == 100 && mv1.view.scene_tree->node.y == 100);
    assert(view_changed_count == prev_changes);

    /* 25c. 浮动窗口跨屏迁移：切组/切工作区/聚焦/反激活旧窗口/居中/发信号/自检 */
    struct woodland_ssd_margins mv1_m = {0};
    woodland_ssd_get_margins(&mv1.view, &mv1_m);
    int mv1_outer_w = 600 + mv1_m.left + mv1_m.right;
    int mv1_outer_h = 400 + mv1_m.top + mv1_m.bottom;
    struct wlr_box wo2_area = {0};
    woodland_output_workarea(wo2, &wo2_area);
    assert(wo2_area.x == 1920 && wo2_area.y == 0 && wo2_area.width == 1280 &&
           wo2_area.height == 680);

    prev_changes = view_changed_count;
    assert(woodland_view_move_to_output(&mv1.view, wo2) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv1.view.workspace == &mws2);
    assert(mv1.view.scene_tree->node.parent == mws2.tree);
    assert(server->active_group == &mg2 && server->active_workspace == &mws2);
    assert(server->focused_view == &mv1.view && mv1.view.activated);
    assert(mv1.view.scene_tree->node.x ==
           wo2_area.x + (wo2_area.width - mv1_outer_w) / 2 + mv1_m.left);
    assert(mv1.view.scene_tree->node.y ==
           wo2_area.y + (wo2_area.height - mv1_outer_h) / 2 + mv1_m.top);
    assert(view_changed_count >= prev_changes + 1);
    assert_selfcheck_all_ok(server, "move_to_output floating wo1 -> wo2");

    /* 25d. 大窗口迁到较小副屏：外框约束保证标题栏不跑出屏幕顶边，且不压过 OVERLAY 节点 */
    assert(woodland_view_move_to_output(&mv2.view, wo2) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv2.view.workspace == &mws2);
    assert(server->focused_view == &mv2.view && mv2.view.activated && !mv1.view.activated);
    struct wlr_box mv2_outer = {0};
    woodland_view_outer_box(&mv2.view, &mv2_outer);
    assert(mv2_outer.x >= wo2_area.x && mv2_outer.y >= wo2_area.y);
    /* OVERLAY 在 mws2 场景树里必须始终高于刚迁移过来的 NORMAL 窗口 */
    assert(mws2.tree->children.prev == &ov.view.scene_tree->node.link);
    assert_selfcheck_all_ok(server, "move_to_output oversized constrained below overlay");
    ov.view.dde_shell.active = false;
    fini_xdg_view(&ov);

    /* 25e. 贴边窗口从 STACKING 迁往 MASTER 工作区：清理 snap，纳入布局并撤掉 SSD */
    assert(woodland_view_move_to_output(&mv1.view, wo1) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv1.view.workspace == &mws1);
    assert(view_snap_ok(&mv1.view, WLR_EDGE_LEFT, wo1));
    assert(mv1.view.snapped_edges == WLR_EDGE_LEFT);
    mv1.xdg_surface.geometry = (struct wlr_box){
        .width = 960 - mv1_m.left - mv1_m.right,
        .height = 1040 - mv1_m.top - mv1_m.bottom,
    };

    /* 先迁回 mv2 离开 mws2，让 mws2 只有后续迁入的 mv1 一个主窗口 */
    assert(woodland_view_move_to_output(&mv2.view, wo1) == WOODLAND_VIEW_TRANSITION_CHANGED);
    woodland_layout_set_mode(&mws2.layout, WOODLAND_LAYOUT_MASTER);

    assert(woodland_view_move_to_output(&mv1.view, wo2) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv1.view.workspace == &mws2);
    assert(mv1.view.snapped_edges == 0);
    assert_box_eq(mv1.view.snap_saved_geometry, 0, 0, 0, 0);
    assert(woodland_layout_view_is_tiled(&mv1.view));
    assert(woodland_layout_member_count(&mws2.layout) == 1);
    assert(mv1.view.ssd == NULL);
    struct wlr_box tiled_outer = {0};
    woodland_view_outer_box(&mv1.view, &tiled_outer);
    assert(tiled_outer.x == wo2_area.x && tiled_outer.y == wo2_area.y);
    assert(mv1.toplevel.scheduled.width == wo2_area.width);
    assert(mv1.toplevel.scheduled.height == wo2_area.height);
    mv1.xdg_surface.geometry = (struct wlr_box){
        .width = mv1.toplevel.scheduled.width,
        .height = mv1.toplevel.scheduled.height,
    };
    assert_selfcheck_all_ok(server, "move_to_output snapped -> master");

    /* 25f. 从 MASTER 迁回 STACKING：脱离成员表、清 tiled、恢复 SSD 并按新边距居中 */
    assert(woodland_view_move_to_output(&mv1.view, wo1) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv1.view.workspace == &mws1);
    assert(!woodland_layout_view_is_tiled(&mv1.view));
    assert(woodland_layout_member_count(&mws2.layout) == 0);
    assert(mv1.view.ssd != NULL);
    assert(mv1.toplevel.scheduled.tiled == 0);
    mv1.xdg_surface.geometry = (struct wlr_box){
        .width = mv1.toplevel.scheduled.width,
        .height = mv1.toplevel.scheduled.height,
    };
    woodland_ssd_update(&mv1.view);
    assert_selfcheck_all_ok(server, "move_to_output master -> stacking");

    /*
     * 25f2. 贴边窗口迁往 STACKING 工作区：清 snap 后按「当前半屏尺寸」居中，
     * 不会恢复 snap_saved_geometry 里的浮动尺寸（旧实现同样如此，这里钉住，
     * 避免以后悄悄改成"恢复原尺寸"）。25e 只覆盖了 贴边 -> MASTER。
     */
    assert(view_snap_ok(&mv1.view, WLR_EDGE_RIGHT, wo1));
    assert(mv1.view.snapped_edges == WLR_EDGE_RIGHT);
    mv1.xdg_surface.geometry = (struct wlr_box){
        .width = 1920 / 2 - mv1_m.left - mv1_m.right,
        .height = 1040 - mv1_m.top - mv1_m.bottom,
    };
    woodland_ssd_update(&mv1.view);
    int snapped_outer_w = 1920 / 2;
    struct wlr_box snapped_outer = {0};
    woodland_view_outer_box(&mv1.view, &snapped_outer);
    assert(snapped_outer.width == snapped_outer_w);
    assert_selfcheck_all_ok(server, "snapped on wo1 before stacking move");

    woodland_layout_set_mode(&mws2.layout, WOODLAND_LAYOUT_STACKING);
    assert(woodland_view_move_to_output(&mv1.view, wo2) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv1.view.workspace == &mws2);
    assert(mv1.view.snapped_edges == 0);
    assert_box_eq(mv1.view.snap_saved_geometry, 0, 0, 0, 0);
    assert(!woodland_layout_view_is_tiled(&mv1.view));
    struct wlr_box stacked_outer = {0};
    woodland_view_outer_box(&mv1.view, &stacked_outer);
    assert(stacked_outer.width == snapped_outer_w);
    assert(stacked_outer.x == wo2_area.x + (wo2_area.width - snapped_outer_w) / 2);
    mv1.xdg_surface.geometry = (struct wlr_box){
        .width = mv1.toplevel.scheduled.width,
        .height = mv1.toplevel.scheduled.height,
    };
    woodland_ssd_update(&mv1.view);
    assert_selfcheck_all_ok(server, "move_to_output snapped -> stacking");

    /* 回到 wo1，让 25g 的 fullscreen 场景保持原假设 */
    assert(woodland_view_move_to_output(&mv1.view, wo1) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv1.view.workspace == &mws1);
    assert(!woodland_layout_view_is_tiled(&mv1.view));
    mv1.xdg_surface.geometry = (struct wlr_box){
        .width = mv1.toplevel.scheduled.width,
        .height = mv1.toplevel.scheduled.height,
    };
    woodland_ssd_update(&mv1.view);
    assert_selfcheck_all_ok(server, "move_to_output snapped -> stacking -> back");

    /* 25g. FULLSCREEN 与 MAXIMIZED 跨屏迁移：更新几何、restore_geometry 与 TOP layer 可见性 */
    assert(woodland_view_transition_ok(
        woodland_view_set_fullscreen(&mv1.view, true, out1)));
    mv1.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};
    woodland_ssd_update(&mv1.view);
    assert(woodland_view_is_fullscreen(&mv1.view));
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert(wo2->layer_tree[top]->node.enabled == true);

    assert(woodland_view_move_to_output(&mv1.view, wo2) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv1.view.workspace == &mws2);
    assert(server->active_workspace == &mws2);
    assert(mv1.view.scene_tree->node.x == 1920 && mv1.view.scene_tree->node.y == 0);
    assert(mv1.toplevel.scheduled.width == 1280 && mv1.toplevel.scheduled.height == 720);
    assert(mv1.view.presentation.restore_geometry_valid);
    assert(mv1.view.presentation.restore_geometry.x == wo2_area.x + 50);
    assert(mv1.view.presentation.restore_geometry.y == wo2_area.y + 50);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert(wo2->layer_tree[top]->node.enabled == false);
    mv1.xdg_surface.geometry = (struct wlr_box){.width = 1280, .height = 720};
    woodland_ssd_update(&mv1.view);
    assert_selfcheck_all_ok(server, "move_to_output fullscreen wo1 -> wo2");

    assert(woodland_view_transition_ok(
        woodland_view_set_mode(&mv1.view, WOODLAND_VIEW_MODE_MAXIMIZED, out2)));
    mv1.xdg_surface.geometry =
        (struct wlr_box){.width = 1280, .height = 680 - WOODLAND_SSD_TITLEBAR_H};
    woodland_ssd_update(&mv1.view);
    assert(woodland_view_move_to_output(&mv1.view, wo1) == WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(mv1.view.workspace == &mws1);
    assert(server->active_workspace == &mws1);
    assert(mv1.view.scene_tree->node.x == 0 && mv1.view.scene_tree->node.y == WOODLAND_SSD_TITLEBAR_H);
    assert(mv1.toplevel.scheduled.width == 1920);
    assert(mv1.toplevel.scheduled.height == 1040 - WOODLAND_SSD_TITLEBAR_H);
    assert(mv1.view.presentation.restore_geometry.x == 50);
    assert(mv1.view.presentation.restore_geometry.y == 50);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert(wo2->layer_tree[top]->node.enabled == true);
    mv1.xdg_surface.geometry =
        (struct wlr_box){.width = 1920, .height = 1040 - WOODLAND_SSD_TITLEBAR_H};
    woodland_ssd_update(&mv1.view);
    assert_selfcheck_all_ok(server, "move_to_output maximized wo2 -> wo1");

    fini_xdg_view(&mv2);
    fini_xdg_view(&mv1);
    woodland_layout_finish(&mws2.layout);
    woodland_layout_finish(&mws1.layout);
    wl_list_remove(&mws2.group_link);
    wl_list_remove(&mws2.link);
    wl_list_remove(&mws1.group_link);
    wl_list_remove(&mws1.link);
    wl_list_remove(&mg2.link);
    wl_list_remove(&mg1.link);
    wlr_scene_node_destroy(&mws2.tree->node);
    wlr_scene_node_destroy(&mws1.tree->node);
    wlr_scene_node_destroy(&mg2.tree->node);
    wlr_scene_node_destroy(&mg1.tree->node);
}

static void init_unmapped_xdg_view(struct test_xdg_view *tv, struct woodland_server *server,
                                   uint32_t id, int w, int h, bool deco_csd, const char *app_id)
{
    memset(tv, 0, sizeof(*tv));
    tv->view.id = id;
    tv->view.server = server;
    tv->view.type = WOODLAND_VIEW_XDG;
    tv->view.xdg_toplevel = &tv->toplevel;
    tv->view.deco_csd = deco_csd;
    if (app_id) {
        tv->view.app_id = strdup(app_id);
        assert(tv->view.app_id != NULL);
    }

    tv->toplevel.base = &tv->xdg_surface;
    tv->xdg_surface.surface = &tv->surface;
    tv->xdg_surface.role = WLR_XDG_SURFACE_ROLE_TOPLEVEL;
    tv->xdg_surface.toplevel = &tv->toplevel;
    tv->xdg_surface.geometry = (struct wlr_box){.x = 0, .y = 0, .width = w, .height = h};
    wl_list_init(&tv->xdg_surface.popups);

    wlr_addon_set_init(&tv->surface.addons);
    wl_list_init(&tv->surface.current.subsurfaces_below);
    wl_list_init(&tv->surface.current.subsurfaces_above);

    tv->view.scene_tree = wlr_scene_tree_create(&server->scene->tree);
    assert(tv->view.scene_tree != NULL);
    tv->view.scene_tree->node.data = &tv->view;
    tv->xdg_surface.data = tv->view.scene_tree;
}

static void fini_rule_test_view(struct test_xdg_view *tv)
{
    fini_xdg_view(tv);
    free(tv->view.app_id);
    tv->view.app_id = NULL;
}

/*
 * 26. PR #148 回归：窗口规则应用时机与装饰仲裁。
 *     覆盖：
 *       a) map 期 effect_minimized = true 不被自动聚焦原地复活，显式聚焦仍可恢复；
 *       b) 未放置窗口（!placed）map 期 fullscreen/maximized 使用目标 workspace 的输出；
 *       c) 已放置窗口（placed）跨屏拖动未切工作区时，重载 rules 按当前几何选输出；
 *       d) effect_decoration = none/server/client 与 deco_csd/view->deco 的仲裁与回收。
 */
static void test_rule_application(struct woodland_server *server,
                                  struct woodland_output *wo1, struct woodland_output *wo2,
                                  struct wlr_output *out1, struct wlr_output *out2)
{
    struct woodland_workspace_group rg1 = {0};
    struct woodland_workspace_group rg2 = {0};
    test_workspace_group_init(server, &rg1);
    rg1.output = wo1;
    rg1.wlr_output = out1;
    wl_list_insert(server->workspace_groups.prev, &rg1.link);

    test_workspace_group_init(server, &rg2);
    rg2.output = wo2;
    rg2.wlr_output = out2;
    wl_list_insert(server->workspace_groups.prev, &rg2.link);

    struct woodland_workspace rws1 = {
        .server = server,
        .name = "r1",
        .tree = wlr_scene_tree_create(rg1.tree),
    };
    struct woodland_workspace rws2 = {
        .server = server,
        .name = "r2",
        .tree = wlr_scene_tree_create(rg2.tree),
    };
    assert(rws1.tree != NULL && rws2.tree != NULL);
    woodland_layout_init(&rws1.layout, &rws1);
    woodland_layout_init(&rws2.layout, &rws2);
    wl_list_insert(server->workspaces.prev, &rws1.link);
    wl_list_insert(server->workspaces.prev, &rws2.link);
    test_workspace_attach(&rg1, &rws1);
    test_workspace_attach(&rg2, &rws2);
    woodland_workspace_switch_focus(server, &rws1, false);
    assert(server->active_group == &rg1 && server->active_workspace == &rws1);

    /* 26a. map 期 effect_minimized = true：不得被 map 自动聚焦恢复 */
    struct test_xdg_view keeper;
    init_xdg_view(&keeper, server, &rws1, 30, 80, 80, 400, 300, true);
    woodland_focus_view(&keeper.view, true);
    assert(server->focused_view == &keeper.view);

    struct woodland_window_rule min_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "min-app"}},
        .effects = {.minimized = WOODLAND_TRI_TRUE},
    };
    woodland_rule_set_init(&server->rule_set, &min_rule, 1);

    struct test_xdg_view mv;
    init_unmapped_xdg_view(&mv, server, 31, 400, 300, true, "min-app");
    woodland_view_move_to_workspace(&mv.view, &rws1, false);
    woodland_view_map(&mv.view);
    assert(woodland_view_is_minimized(&mv.view));
    assert(server->focused_view == &keeper.view);
    assert(!mv.view.activated);
    assert_selfcheck_all_ok(server, "rule map minimized keeps focus on keeper");

    /* 显式聚焦（模拟 Alt+Tab / activation）仍须恢复最小化 */
    woodland_focus_view(&mv.view, true);
    assert(!woodland_view_is_minimized(&mv.view));
    assert(server->focused_view == &mv.view);
    assert(mv.view.activated);
    assert_selfcheck_all_ok(server, "explicit focus restores rule-minimized view");

    woodland_view_unmap(&mv.view);
    fini_rule_test_view(&mv);
    woodland_focus_view(&keeper.view, true);

    /* 26b. 未放置窗口 map 期 fullscreen/maximized：用目标 workspace 所属输出 out2 */
    struct woodland_window_rule fs_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "fs-out2"}},
        .effects = {.fullscreen = WOODLAND_TRI_TRUE},
    };
    woodland_rule_set_init(&server->rule_set, &fs_rule, 1);

    struct test_xdg_view fsv;
    init_unmapped_xdg_view(&fsv, server, 32, 320, 240, true, "fs-out2");
    woodland_view_move_to_workspace(&fsv.view, &rws2, false);
    /* 刻意停在 (0, 0)（位于 out1 上），验证没有误按未放置几何选 out1 */
    assert(!fsv.view.placed);
    assert(fsv.view.scene_tree->node.x == 0 && fsv.view.scene_tree->node.y == 0);
    woodland_view_map(&fsv.view);
    assert(woodland_view_is_fullscreen(&fsv.view));
    assert(fsv.view.scene_tree->node.x == 1920 && fsv.view.scene_tree->node.y == 0);
    assert(fsv.toplevel.scheduled.width == 1280 && fsv.toplevel.scheduled.height == 720);
    woodland_view_unmap(&fsv.view);
    fini_rule_test_view(&fsv);

    struct woodland_window_rule max_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "max-out2"}},
        .effects = {.maximized = WOODLAND_TRI_TRUE},
    };
    woodland_rule_set_init(&server->rule_set, &max_rule, 1);

    struct test_xdg_view mxv;
    init_unmapped_xdg_view(&mxv, server, 33, 320, 240, true, "max-out2");
    woodland_view_move_to_workspace(&mxv.view, &rws2, false);
    assert(!mxv.view.placed);
    woodland_view_map(&mxv.view);
    assert(woodland_view_is_maximized(&mxv.view));
    struct wlr_box wo2_area = {0};
    woodland_output_workarea(wo2, &wo2_area);
    assert(mxv.view.scene_tree->node.x == wo2_area.x && mxv.view.scene_tree->node.y == wo2_area.y);
    assert(mxv.toplevel.scheduled.width == wo2_area.width &&
           mxv.toplevel.scheduled.height == wo2_area.height);
    woodland_view_unmap(&mxv.view);
    fini_rule_test_view(&mxv);

    /* 26b'. 规则同时要求 maximized + fullscreen：全屏生效，退出全屏回到最大化 */
    struct woodland_window_rule both_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "both-out2"}},
        .effects = {.maximized = WOODLAND_TRI_TRUE, .fullscreen = WOODLAND_TRI_TRUE},
    };
    woodland_rule_set_init(&server->rule_set, &both_rule, 1);

    struct test_xdg_view bothv;
    init_unmapped_xdg_view(&bothv, server, 39, 320, 240, true, "both-out2");
    woodland_view_move_to_workspace(&bothv.view, &rws2, false);
    woodland_view_map(&bothv.view);
    assert(woodland_view_is_fullscreen(&bothv.view));
    assert(bothv.view.presentation.restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(bothv.view.scene_tree->node.x == 1920 && bothv.view.scene_tree->node.y == 0);
    assert(bothv.toplevel.scheduled.width == 1280 && bothv.toplevel.scheduled.height == 720);
    assert(woodland_view_transition_ok(woodland_view_set_fullscreen(&bothv.view, false, NULL)));
    assert(woodland_view_is_maximized(&bothv.view));
    assert(bothv.view.scene_tree->node.x == wo2_area.x &&
           bothv.view.scene_tree->node.y == wo2_area.y);
    assert(bothv.toplevel.scheduled.width == wo2_area.width &&
           bothv.toplevel.scheduled.height == wo2_area.height);
    assert(bothv.toplevel.scheduled.maximized && !bothv.toplevel.scheduled.fullscreen);
    woodland_view_unmap(&bothv.view);
    fini_rule_test_view(&bothv);

    /* 26b''. 组合规则应用时工作区暂时为空：最大化会 NO_OUTPUT，但全屏仍须成功，
     *        且还原目标必须保持在 MAXIMIZED（不能依赖中间最大化成功）。 */
    struct wlr_box wo2_saved_usable = wo2->usable_area;
    bool wo2_saved_usable_valid = wo2->usable_area_valid;
    wo2->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 0, .height = 0};
    wo2->usable_area_valid = true;

    struct test_xdg_view emptv;
    init_unmapped_xdg_view(&emptv, server, 41, 320, 240, true, "both-out2");
    woodland_view_move_to_workspace(&emptv.view, &rws2, false);
    woodland_view_map(&emptv.view);
    assert(woodland_view_is_fullscreen(&emptv.view));
    assert(emptv.view.presentation.restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(emptv.view.scene_tree->node.x == 1920 && emptv.view.scene_tree->node.y == 0);
    assert(emptv.toplevel.scheduled.width == 1280 && emptv.toplevel.scheduled.height == 720);

    wo2->usable_area = wo2_saved_usable;
    wo2->usable_area_valid = wo2_saved_usable_valid;
    assert(woodland_view_transition_ok(woodland_view_set_fullscreen(&emptv.view, false, NULL)));
    assert(woodland_view_is_maximized(&emptv.view));
    assert(emptv.view.scene_tree->node.x == wo2_area.x &&
           emptv.view.scene_tree->node.y == wo2_area.y);
    assert(emptv.toplevel.scheduled.width == wo2_area.width &&
           emptv.toplevel.scheduled.height == wo2_area.height);
    assert(emptv.toplevel.scheduled.maximized && !emptv.toplevel.scheduled.fullscreen);
    woodland_view_unmap(&emptv.view);
    fini_rule_test_view(&emptv);

    /* 26c. 已放置窗口跨屏拖动未切工作区：重载 rules 须按当前几何选 out2，不拉回 rws1 的 out1 */
    struct test_xdg_view dragv;
    init_xdg_view(&dragv, server, &rws1, 34, 100, 100, 400, 300, true);
    dragv.view.app_id = strdup("drag-reload");
    assert(dragv.view.app_id != NULL);
    wlr_scene_node_set_position(&dragv.view.scene_tree->node, 2000, 100);

    struct woodland_window_rule drag_fs_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "drag-reload"}},
        .effects = {.fullscreen = WOODLAND_TRI_TRUE},
    };
    woodland_rule_set_init(&server->rule_set, &drag_fs_rule, 1);
    woodland_view_rules_reeval(&dragv.view);
    assert(woodland_view_is_fullscreen(&dragv.view));
    assert(dragv.view.scene_tree->node.x == 1920 && dragv.view.scene_tree->node.y == 0);
    assert(dragv.toplevel.scheduled.width == 1280 && dragv.toplevel.scheduled.height == 720);

    assert(woodland_view_transition_ok(
        woodland_view_set_fullscreen(&dragv.view, false, NULL)));
    wlr_scene_node_set_position(&dragv.view.scene_tree->node, 2000, 100);
    struct woodland_window_rule drag_max_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "drag-reload"}},
        .effects = {.maximized = WOODLAND_TRI_TRUE},
    };
    woodland_rule_set_init(&server->rule_set, &drag_max_rule, 1);
    woodland_view_rules_reeval(&dragv.view);
    assert(woodland_view_is_maximized(&dragv.view));
    assert(dragv.view.scene_tree->node.x == wo2_area.x &&
           dragv.view.scene_tree->node.y == wo2_area.y);
    assert(dragv.toplevel.scheduled.width == wo2_area.width &&
           dragv.toplevel.scheduled.height == wo2_area.height);
    fini_rule_test_view(&dragv);

    /* 26c'. 已放置窗口横跨两屏且规则同时要求 maximized+fullscreen：只解析一次输出，
     *       不因先做中间最大化移动窗口后按"新位置 + 旧已提交尺寸"二次选屏。 */
    wlr_output_layout_add(server->output_layout, out2, -1280, 0);
    struct test_xdg_view spanv;
    init_xdg_view(&spanv, server, &rws1, 40, -2700, 300, 3000, 600, true);
    spanv.view.app_id = strdup("span-reload");
    assert(spanv.view.app_id != NULL);
    struct woodland_window_rule span_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "span-reload"}},
        .effects = {.maximized = WOODLAND_TRI_TRUE, .fullscreen = WOODLAND_TRI_TRUE},
    };
    woodland_rule_set_init(&server->rule_set, &span_rule, 1);
    woodland_view_rules_reeval(&spanv.view);
    assert(woodland_view_is_fullscreen(&spanv.view));
    assert(spanv.view.presentation.restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(spanv.view.presentation.fullscreen_output == out2);
    assert(spanv.view.scene_tree->node.x == -1280 && spanv.view.scene_tree->node.y == 0);
    assert(spanv.toplevel.scheduled.width == 1280 && spanv.toplevel.scheduled.height == 720);
    /* 规则重载（已全屏且还原目标已是 MAXIMIZED）：不重入全屏切换 */
    woodland_view_rules_reeval(&spanv.view);
    assert(woodland_view_is_fullscreen(&spanv.view));
    assert(spanv.view.scene_tree->node.x == -1280);

    /* 恢复布局并退出全屏：仍按记录的全屏目标 out2 还原最大化 */
    wlr_output_layout_add(server->output_layout, out2, 1920, 0);
    assert(woodland_view_transition_ok(woodland_view_set_fullscreen(&spanv.view, false, NULL)));
    assert(woodland_view_is_maximized(&spanv.view));
    assert(spanv.view.scene_tree->node.x == wo2_area.x &&
           spanv.view.scene_tree->node.y == wo2_area.y);
    assert(spanv.toplevel.scheduled.width == wo2_area.width &&
           spanv.toplevel.scheduled.height == wo2_area.height);
    fini_rule_test_view(&spanv);

    /* 26d. effect_decoration 与 deco_csd/view->deco 仲裁（不改写客户端请求 deco_csd） */
    struct wlr_xdg_toplevel_decoration_v1 fake_deco = {0};
    struct woodland_window_rule deco_none_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "deco-neg"}},
        .effects = {.decoration = WOODLAND_RULE_DECO_NONE},
    };
    woodland_rule_set_init(&server->rule_set, &deco_none_rule, 1);

    struct test_xdg_view dv;
    init_unmapped_xdg_view(&dv, server, 35, 400, 300, true, "deco-neg");
    dv.view.deco = &fake_deco;
    woodland_view_move_to_workspace(&dv.view, &rws1, false);
    woodland_view_map(&dv.view);
    assert(dv.view.deco_csd == true);
    assert(woodland_view_decoration_mode(&dv.view) ==
           WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    assert(dv.view.ssd != NULL);
    struct woodland_ssd_margins dm = {0};
    woodland_ssd_get_margins(&dv.view, &dm);
    assert(dm.left == 0 && dm.top == 0 && dm.right == 0 && dm.bottom == 0);
    assert(!woodland_ssd_titlebar_visible(&dv.view));
    uint32_t edges = 0;
    assert(woodland_ssd_at(&dv.view, dv.view.scene_tree->node.x - 3,
                           dv.view.scene_tree->node.y + 100, &edges) == WOODLAND_SSD_BORDER_LEFT);
    assert(woodland_ssd_at(&dv.view, dv.view.scene_tree->node.x + 100,
                           dv.view.scene_tree->node.y - 12, &edges) == WOODLAND_SSD_NONE);
    assert_selfcheck_all_ok(server, "rule decoration=none with csd+deco");

    /* 清空规则后回收：应回到客户端请求的 CSD，且销毁 SSD */
    woodland_rule_set_init(&server->rule_set, NULL, 0);
    woodland_view_rules_reeval(&dv.view);
    assert(dv.view.ssd == NULL);
    assert(woodland_view_decoration_mode(&dv.view) ==
           WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);

    /* 已聚焦窗口因规则变为 server：新建 SSD 的 active 状态须与 view->activated 一致 */
    assert(dv.view.activated);
    struct woodland_window_rule deco_server_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "deco-neg"}},
        .effects = {.decoration = WOODLAND_RULE_DECO_SERVER},
    };
    woodland_rule_set_init(&server->rule_set, &deco_server_rule, 1);
    woodland_view_rules_reeval(&dv.view);
    assert(dv.view.ssd != NULL);
    assert(woodland_view_decoration_mode(&dv.view) ==
           WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    woodland_ssd_get_margins(&dv.view, &dm);
    assert(dm.top == WOODLAND_SSD_TITLEBAR_H + WOODLAND_SSD_BORDER_W);
    assert(woodland_ssd_titlebar_visible(&dv.view));
    assert(woodland_ssd_is_active(&dv.view) == dv.view.activated);
    assert_selfcheck_all_ok(server, "rule decoration=server on focused csd+deco");
    woodland_view_unmap(&dv.view);
    fini_rule_test_view(&dv);

    /* 纯 CSD 客户端（无 view->deco）遇 decoration = none：仍保持 CSD，避免双标题栏 */
    struct woodland_window_rule deco_none_pure = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "pure-csd"}},
        .effects = {.decoration = WOODLAND_RULE_DECO_NONE},
    };
    woodland_rule_set_init(&server->rule_set, &deco_none_pure, 1);
    struct test_xdg_view pcv;
    init_unmapped_xdg_view(&pcv, server, 36, 400, 300, true, "pure-csd");
    woodland_view_move_to_workspace(&pcv.view, &rws1, false);
    woodland_view_map(&pcv.view);
    assert(pcv.view.ssd == NULL);
    assert(woodland_view_decoration_mode(&pcv.view) ==
           WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    woodland_view_unmap(&pcv.view);
    fini_rule_test_view(&pcv);

    /* SSD 客户端遇 decoration = client：不建 SSD，回 CLIENT_SIDE */
    struct woodland_window_rule deco_client_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "ssd-to-csd"}},
        .effects = {.decoration = WOODLAND_RULE_DECO_CLIENT},
    };
    woodland_rule_set_init(&server->rule_set, &deco_client_rule, 1);
    struct test_xdg_view scv;
    init_unmapped_xdg_view(&scv, server, 37, 400, 300, false, "ssd-to-csd");
    scv.view.deco = &fake_deco;
    woodland_view_move_to_workspace(&scv.view, &rws1, false);
    woodland_view_map(&scv.view);
    assert(scv.view.ssd == NULL);
    assert(woodland_view_decoration_mode(&scv.view) ==
           WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    woodland_ssd_get_margins(&scv.view, &dm);
    assert(dm.left == 0 && dm.top == 0 && dm.right == 0 && dm.bottom == 0);
    assert(!woodland_ssd_titlebar_visible(&scv.view));
    woodland_view_unmap(&scv.view);
    fini_rule_test_view(&scv);

    /* 26e. 已最大化窗口在热重载切换 decoration 规则时按新边距重新贴合可用区域，保留 restore_geometry */
    woodland_rule_set_init(&server->rule_set, NULL, 0);
    struct wlr_box wo1_area = {0};
    woodland_output_workarea(wo1, &wo1_area);
    struct test_xdg_view mdeco;
    init_xdg_view(&mdeco, server, &rws1, 38, 100, 100, 500, 400, true);
    mdeco.view.app_id = strdup("max-deco-reload");
    assert(mdeco.view.app_id != NULL);
    mdeco.view.deco = &fake_deco;

    assert(woodland_view_transition_ok(woodland_view_set_maximized(&mdeco.view, true)));
    mdeco.xdg_surface.geometry =
        (struct wlr_box){.x = 0, .y = 0, .width = wo1_area.width, .height = wo1_area.height};
    assert(mdeco.view.scene_tree->node.x == wo1_area.x &&
           mdeco.view.scene_tree->node.y == wo1_area.y);
    struct wlr_box mdeco_outer = {0};
    woodland_view_outer_box(&mdeco.view, &mdeco_outer);
    assert_box_eq(mdeco_outer, wo1_area.x, wo1_area.y, wo1_area.width, wo1_area.height);
    assert(mdeco.view.presentation.restore_geometry_valid);
    assert_box_eq(mdeco.view.presentation.restore_geometry, 100, 100, 500, 400);

    /* CSD → SSD：内容下移/缩矮以腾出标题栏，外框与 restore_geometry 不变 */
    struct woodland_window_rule max_ssd_rule = {
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .match = {.app_id = {.op = WOODLAND_MATCH_IS, .value = "max-deco-reload"}},
        .effects = {.decoration = WOODLAND_RULE_DECO_SERVER},
    };
    woodland_rule_set_init(&server->rule_set, &max_ssd_rule, 1);
    woodland_view_rules_reeval(&mdeco.view);
    assert(mdeco.view.ssd != NULL);
    assert(mdeco.view.scene_tree->node.x == wo1_area.x &&
           mdeco.view.scene_tree->node.y == wo1_area.y + WOODLAND_SSD_TITLEBAR_H);
    assert(mdeco.toplevel.scheduled.width == wo1_area.width &&
           mdeco.toplevel.scheduled.height == wo1_area.height - WOODLAND_SSD_TITLEBAR_H);
    assert(mdeco.view.presentation.restore_geometry_valid);
    assert_box_eq(mdeco.view.presentation.restore_geometry, 100, 100, 500, 400);
    mdeco.xdg_surface.geometry = (struct wlr_box){
        .x = 0,
        .y = 0,
        .width = mdeco.toplevel.scheduled.width,
        .height = mdeco.toplevel.scheduled.height,
    };
    woodland_ssd_update(&mdeco.view);
    woodland_view_outer_box(&mdeco.view, &mdeco_outer);
    assert_box_eq(mdeco_outer, wo1_area.x, wo1_area.y, wo1_area.width, wo1_area.height);
    assert_selfcheck_all_ok(server, "maximized rule csd->ssd refit");

    /* 清空规则 SSD → CSD：销毁 SSD，内容回到顶部并铺满可用区域，restore_geometry 仍保留 */
    woodland_rule_set_init(&server->rule_set, NULL, 0);
    woodland_view_rules_reeval(&mdeco.view);
    assert(mdeco.view.ssd == NULL);
    assert(mdeco.view.scene_tree->node.x == wo1_area.x &&
           mdeco.view.scene_tree->node.y == wo1_area.y);
    assert(mdeco.toplevel.scheduled.width == wo1_area.width &&
           mdeco.toplevel.scheduled.height == wo1_area.height);
    assert(mdeco.view.presentation.restore_geometry_valid);
    assert_box_eq(mdeco.view.presentation.restore_geometry, 100, 100, 500, 400);
    mdeco.xdg_surface.geometry = (struct wlr_box){
        .x = 0,
        .y = 0,
        .width = mdeco.toplevel.scheduled.width,
        .height = mdeco.toplevel.scheduled.height,
    };
    woodland_view_outer_box(&mdeco.view, &mdeco_outer);
    assert_box_eq(mdeco_outer, wo1_area.x, wo1_area.y, wo1_area.width, wo1_area.height);
    assert_selfcheck_all_ok(server, "maximized rule ssd->csd refit");
    fini_rule_test_view(&mdeco);

    woodland_rule_set_init(&server->rule_set, NULL, 0);
    fini_xdg_view(&keeper);
    woodland_layout_finish(&rws2.layout);
    woodland_layout_finish(&rws1.layout);
    wl_list_remove(&rws2.group_link);
    wl_list_remove(&rws2.link);
    wl_list_remove(&rws1.group_link);
    wl_list_remove(&rws1.link);
    wl_list_remove(&rg2.link);
    wl_list_remove(&rg1.link);
    wlr_scene_node_destroy(&rws2.tree->node);
    wlr_scene_node_destroy(&rws1.tree->node);
    wlr_scene_node_destroy(&rg2.tree->node);
    wlr_scene_node_destroy(&rg1.tree->node);
}

/*
 * 27a. 动画开启时 FULLSCREEN -> MAXIMIZED 必须直接跳变（docs/animation.md §P1
 *      「全屏不参与补间」）：不得启动位置/尺寸补间。
 */
static void test_fullscreen_exit_no_animation(struct woodland_server *server,
                                              struct wlr_output *out1)
{
    struct woodland_config anim_cfg = {0};
    anim_cfg.general.placement_policy = WOODLAND_PLACE_CASCADE;
    anim_cfg.general.workspace_count = 10;
    anim_cfg.animation.enabled = true;
    anim_cfg.animation.geometry.enabled = true;
    anim_cfg.animation.geometry.duration_ms = 200;
    anim_cfg.animation.geometry_resize.enabled = true;
    anim_cfg.animation.geometry_resize.duration_ms = 200;
    struct woodland_config *saved_cfg = server->config;
    server->config = &anim_cfg;

    struct test_xdg_view av;
    init_xdg_view(&av, server, server->active_workspace, 42, 100, 100, 800, 600, true);
    av.view.root_tree = wlr_scene_tree_create(av.view.workspace->tree);
    assert(av.view.root_tree != NULL);
    wlr_scene_node_reparent(&av.view.scene_tree->node, av.view.root_tree);
    assert(woodland_view_transition_ok(woodland_view_set_maximized(&av.view, true)));
    av.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    assert(woodland_view_transition_ok(woodland_view_set_fullscreen(&av.view, true, out1)));
    av.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};
    assert(av.view.presentation.restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(av.view.presentation.fullscreen_output == out1);
    assert(woodland_view_transition_ok(woodland_view_set_fullscreen(&av.view, false, NULL)));
    assert(woodland_view_is_maximized(&av.view));
    assert(!av.view.anim.geometry.running);
    assert(!av.view.anim.geometry_resize.running);
    assert(av.view.anim.geo_dx == 0 && av.view.anim.geo_dy == 0);
    assert(av.view.anim.geo_w == 0 && av.view.anim.geo_h == 0);
    assert_selfcheck_all_ok(server, "full->max stays immediate with animation enabled");
    fini_xdg_view(&av);
    wlr_scene_node_destroy(&av.view.root_tree->node);
    av.view.root_tree = NULL;
    server->config = saved_cfg;
}

/*
 * 27b. 退出全屏还原最大化使用全屏期间记录的目标输出，不按"新位置 + 旧已提交
 *      尺寸"的几何中心重新猜屏：窄屏 out2 放在宽屏 out1 左侧，全屏切到 out2 后
 *      客户端尚未提交新尺寸（旧宽 3000 → 中心落回 out1），退全屏仍须最大化在 out2。
 */
static void test_fullscreen_restore_output(struct woodland_server *server,
                                           struct woodland_output *wo2,
                                           struct wlr_output *out2)
{
    wlr_output_layout_add(server->output_layout, out2, -1280, 0);

    struct test_xdg_view mv;
    init_xdg_view(&mv, server, server->active_workspace, 43, 100, 100, 800, 600, true);
    assert(woodland_view_transition_ok(woodland_view_set_maximized(&mv.view, true)));
    mv.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    assert(woodland_view_transition_ok(woodland_view_set_fullscreen(&mv.view, true, out2)));
    assert(woodland_view_is_fullscreen(&mv.view));
    assert(mv.view.presentation.restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(mv.view.presentation.fullscreen_output == out2);
    assert(mv.view.scene_tree->node.x == -1280 && mv.view.scene_tree->node.y == 0);
    /* 模拟切到窄屏后客户端尚未提交新尺寸（仍是宽屏时期的旧宽度） */
    mv.xdg_surface.geometry = (struct wlr_box){.width = 3000, .height = 1080};

    struct wlr_box wo2_area = {0};
    woodland_output_workarea(wo2, &wo2_area);
    assert(wo2_area.x == -1280 && wo2_area.width == 1280);
    assert(woodland_view_transition_ok(woodland_view_set_fullscreen(&mv.view, false, NULL)));
    assert(woodland_view_is_maximized(&mv.view));
    assert(mv.view.presentation.fullscreen_output == NULL);
    assert(mv.view.scene_tree->node.x == wo2_area.x &&
           mv.view.scene_tree->node.y == wo2_area.y);
    assert(mv.toplevel.scheduled.width == wo2_area.width &&
           mv.toplevel.scheduled.height == wo2_area.height);
    assert(mv.toplevel.scheduled.maximized && !mv.toplevel.scheduled.fullscreen);
    fini_xdg_view(&mv);

    /* 恢复布局供后续用例使用 */
    wlr_output_layout_add(server->output_layout, out2, 1920, 0);
}

int main(void)
{
    struct woodland_server server = {0};
    server.display = wl_display_create();
    assert(server.display != NULL);
    server.event_loop = wl_display_get_event_loop(server.display);
    server.backend = wlr_headless_backend_create(server.event_loop);
    assert(server.backend != NULL);
    server.renderer = wlr_renderer_autocreate(server.backend);
    assert(server.renderer != NULL);
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    assert(server.allocator != NULL);
    server.scene = wlr_scene_create();
    assert(server.scene != NULL);

    wl_list_init(&server.views);
    wl_list_init(&server.workspaces);
    wl_list_init(&server.workspace_groups);
    wl_signal_init(&server.view_mapped);
    wl_signal_init(&server.view_unmapped);
    wl_signal_init(&server.view_changed);
    wl_signal_init(&server.workspace_changed);

    assert(woodland_output_init(&server));
    assert(woodland_layer_init(&server));
    server.seat = wlr_seat_create(server.display, "seat0");
    assert(server.seat != NULL);
    server.foreign_toplevel_manager = wlr_foreign_toplevel_manager_v1_create(server.display);
    assert(server.foreign_toplevel_manager != NULL);

    struct wl_listener view_changed_listener = {
        .notify = on_view_changed,
    };
    wl_signal_add(&server.view_changed, &view_changed_listener);

    struct woodland_workspace ws1 = {
        .server = &server,
        .name = "1",
        .tree = wlr_scene_tree_create(&server.scene->tree),
    };
    struct woodland_workspace ws2 = {
        .server = &server,
        .name = "2",
        .tree = wlr_scene_tree_create(&server.scene->tree),
    };
    assert(ws1.tree != NULL && ws2.tree != NULL);
    wlr_scene_node_set_enabled(&ws2.tree->node, false);
    wl_list_insert(&server.workspaces, &ws1.link);
    wl_list_insert(server.workspaces.prev, &ws2.link);

    /* 可见性与切换按组判定：两个工作区挂进同一个组 */
    struct woodland_workspace_group wsg = {0};
    test_workspace_group_init(&server, &wsg);
    test_workspace_attach(&wsg, &ws1);
    test_workspace_attach(&wsg, &ws2);
    assert(server.active_workspace == &ws1);

    /* 两个输出一起建好排好布局，再设工作区 usable_area（new_output 会重排清空手动值） */
    struct wlr_output *out1 = wlr_headless_add_output(server.backend, 1920, 1080);
    assert(out1 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out1);

    struct wlr_output *out2 = wlr_headless_add_output(server.backend, 1280, 720);
    assert(out2 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out2);

    wlr_output_layout_add(server.output_layout, out1, 0, 0);
    wlr_output_layout_add(server.output_layout, out2, 1920, 0);

    struct woodland_output *wo1 = find_output(&server, out1);
    struct woodland_output *wo2 = find_output(&server, out2);
    assert(wo1 != NULL && wo2 != NULL);
    wo1->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1920, .height = 1040};
    wo1->usable_area_valid = true;
    /* usable_area 是输出局部坐标，layout 偏移由 woodland_output_workarea 自动叠加 */
    wo2->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1280, .height = 680};
    wo2->usable_area_valid = true;

    uint32_t top = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert(wo2->layer_tree[top]->node.enabled == true);

    struct test_xdg_view v;
    init_xdg_view(&v, &server, &ws1, 1, 100, 100, 800, 600, true);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!woodland_view_is_maximized(&v.view));
    assert(!woodland_view_is_fullscreen(&v.view));
    assert(!woodland_view_is_minimized(&v.view));
    assert(!v.view.presentation.restore_geometry_valid);
    assert_selfcheck_all_ok(&server, "initial");

    /* 1. NORMAL -> MAX -> NORMAL */
    assert(woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL) ==
           WOODLAND_VIEW_TRANSITION_CHANGED);
    /* 再来一次：已在目标状态 -> UNCHANGED，状态不动 */
    assert(woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL) ==
           WOODLAND_VIEW_TRANSITION_UNCHANGED);
    /* 无效模式 -> REJECTED */
    assert(woodland_view_set_mode(&v.view, (enum woodland_view_mode)99, NULL) ==
           WOODLAND_VIEW_TRANSITION_REJECTED);
    /* 指定了合成器不认识的输出 -> NO_OUTPUT，且模式不变 */
    struct wlr_output bogus_output = {0};
    assert(woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, &bogus_output) ==
           WOODLAND_VIEW_TRANSITION_NO_OUTPUT);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(woodland_view_is_maximized(&v.view));
    assert(!woodland_view_is_fullscreen(&v.view));
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert(v.view.scene_tree->node.x == 0 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    assert(v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) != 0);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) == 0);
    assert_selfcheck_all_ok(&server, "normal->max");

    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    assert(woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL) ==
           WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(woodland_view_set_maximized(&v.view, false) == WOODLAND_VIEW_TRANSITION_UNCHANGED);
    assert(woodland_view_set_fullscreen(&v.view, false, NULL) ==
           WOODLAND_VIEW_TRANSITION_UNCHANGED);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(!v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert((v.view.toplevel_handle->state &
            (WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED |
             WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN)) == 0);
    assert_selfcheck_all_ok(&server, "max->normal");
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};

    /* 2. NORMAL -> FULL -> NORMAL */
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_FULLSCREEN);
    assert(woodland_view_is_fullscreen(&v.view));
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert(v.view.scene_tree->node.x == 0 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1080);
    assert(v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "normal->full");

    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "full->normal");
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};

    /* 3. 回归测试：MAX -> FULL -> 退出全屏应回到 MAX（而非普通态），
     *    再取消最大化才恢复最初普通几何 (100,100,800,600) */
    woodland_view_set_maximized(&v.view, true);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};

    woodland_view_set_fullscreen(&v.view, true, NULL);
    assert(woodland_view_is_fullscreen(&v.view));
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1080);
    assert(v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    assert(v.view.presentation.restore_geometry_valid);
    assert(v.view.presentation.restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "max->full");
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};

    woodland_view_set_fullscreen(&v.view, false, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(woodland_view_is_maximized(&v.view));
    assert(!woodland_view_is_fullscreen(&v.view));
    assert(v.view.presentation.restore_geometry_valid);
    assert(v.view.presentation.restore_mode == WOODLAND_VIEW_MODE_NORMAL);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert(v.view.scene_tree->node.x == 0 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    assert(v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "max->full->max");
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};

    /* 再取消最大化才回普通态并恢复最初几何 */
    woodland_view_set_maximized(&v.view, false);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(!v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "max->full->max->normal");
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};

    /* 3b. 退出全屏时目标工作区不可用（NO_OUTPUT）：不得卡在全屏，退回普通态并恢复最初几何 */
    woodland_view_set_maximized(&v.view, true);
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    woodland_view_set_fullscreen(&v.view, true, NULL);
    assert(woodland_view_is_fullscreen(&v.view));
    assert(v.view.presentation.restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(v.view.presentation.fullscreen_output == out1);
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};

    struct wlr_box saved_wo1_usable = wo1->usable_area;
    bool saved_wo1_usable_valid = wo1->usable_area_valid;
    wo1->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 0, .height = 0};
    wo1->usable_area_valid = true;
    assert(woodland_view_set_fullscreen(&v.view, false, NULL) ==
           WOODLAND_VIEW_TRANSITION_CHANGED);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!woodland_view_is_fullscreen(&v.view));
    assert(!woodland_view_is_maximized(&v.view));
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.presentation.fullscreen_output == NULL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(!v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    wo1->usable_area = saved_wo1_usable;
    wo1->usable_area_valid = saved_wo1_usable_valid;
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    assert_selfcheck_all_ok(&server, "full-exit fallback when workarea unavailable");

    /* 4. FULL -> MAX -> NORMAL 同样恢复原始普通几何 */
    wlr_scene_node_set_position(&v.view.scene_tree->node, 120, 80);
    v.xdg_surface.geometry = (struct wlr_box){.width = 640, .height = 480};

    woodland_view_set_fullscreen(&v.view, true, NULL);
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};
    assert(wo1->layer_tree[top]->node.enabled == false);

    woodland_view_set_maximized(&v.view, true);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 120, 80, 640, 480);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    assert(v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "full->max");
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};

    woodland_view_set_maximized(&v.view, false);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x == 120 && v.view.scene_tree->node.y == 80);
    assert(v.toplevel.scheduled.width == 640 && v.toplevel.scheduled.height == 480);
    assert_selfcheck_all_ok(&server, "full->max->normal");

    /* 5. FULL -> MINIMIZED -> RESTORE 保持 FULL 模式 */
    wlr_scene_node_set_position(&v.view.scene_tree->node, 100, 100);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    woodland_view_set_fullscreen(&v.view, true, NULL);
    assert(wo1->layer_tree[top]->node.enabled == false);

    woodland_view_set_minimized(&v.view, true);
    assert(woodland_view_is_minimized(&v.view));
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_FULLSCREEN);
    assert(!v.view.scene_tree->node.enabled);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) != 0);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "full->minimized");

    woodland_view_set_minimized(&v.view, false);
    assert(!woodland_view_is_minimized(&v.view));
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_FULLSCREEN);
    assert(v.view.scene_tree->node.enabled);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) == 0);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "full->minimized->restore");

    woodland_view_set_fullscreen(&v.view, false, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(wo1->layer_tree[top]->node.enabled == true);

    /* 6. 兼容包装函数保护与幂等性 */
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    int prev_changes = view_changed_count;
    woodland_view_set_maximized(&v.view, false);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_FULLSCREEN);
    assert(view_changed_count == prev_changes);

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    prev_changes = view_changed_count;
    woodland_view_set_fullscreen(&v.view, false, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(view_changed_count == prev_changes);

    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    prev_changes = view_changed_count;
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(view_changed_count == prev_changes);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};

    /* 7. 最小化当前焦点视图 -> 焦点正确回退 */
    struct test_xdg_view v2;
    init_xdg_view(&v2, &server, &ws1, 2, 200, 200, 300, 200, true);
    woodland_focus_view(&v.view, true);
    assert(server.focused_view == &v.view);
    assert(v.view.activated && !v2.view.activated);
    assert_selfcheck_all_ok(&server, "focused v");

    woodland_view_set_minimized(&v.view, true);
    assert(server.focused_view == &v2.view);
    assert(!v.view.activated && v2.view.activated);
    assert_selfcheck_all_ok(&server, "minimize focused v -> fallback v2");

    woodland_view_set_minimized(&v2.view, true);
    assert(server.focused_view == NULL);
    assert(!v2.view.activated);
    assert_selfcheck_all_ok(&server, "minimize v2 -> no focus");

    woodland_view_set_minimized(&v.view, false);
    fini_xdg_view(&v2);

    /* 8. 指定输出全屏 & SSD 视图标题栏保留 */
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out2);
    assert(v.view.scene_tree->node.x == 1920 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1280 && v.toplevel.scheduled.height == 720);
    assert(wo2->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "fullscreen on out2");

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(wo2->layer_tree[top]->node.enabled == true);

    struct test_xdg_view ssd_v;
    init_xdg_view(&ssd_v, &server, &ws1, 3, 150, 150, 500, 400, false);
    woodland_ssd_create(&ssd_v.view);
    assert(ssd_v.view.ssd != NULL);
    assert_selfcheck_all_ok(&server, "ssd initial");

    woodland_view_set_mode(&ssd_v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(ssd_v.view.scene_tree->node.x == 0);
    assert(ssd_v.view.scene_tree->node.y == WOODLAND_SSD_TITLEBAR_H);
    assert(ssd_v.toplevel.scheduled.width == 1920);
    assert(ssd_v.toplevel.scheduled.height == (uint32_t)(1040 - WOODLAND_SSD_TITLEBAR_H));
    assert(woodland_ssd_titlebar_visible(&ssd_v.view));
    ssd_v.xdg_surface.geometry =
        (struct wlr_box){.width = 1920, .height = 1040 - WOODLAND_SSD_TITLEBAR_H};
    woodland_ssd_update(&ssd_v.view);
    assert_selfcheck_all_ok(&server, "ssd maximized");

    woodland_view_set_mode(&ssd_v.view, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    assert(ssd_v.view.scene_tree->node.x == 0 && ssd_v.view.scene_tree->node.y == 0);
    assert(ssd_v.toplevel.scheduled.width == 1920 && ssd_v.toplevel.scheduled.height == 1080);
    assert_box_eq(ssd_v.view.presentation.restore_geometry, 150, 150, 500, 400);
    assert(!woodland_ssd_titlebar_visible(&ssd_v.view));
    ssd_v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};
    woodland_ssd_update(&ssd_v.view);
    assert_selfcheck_all_ok(&server, "ssd fullscreen");

    woodland_view_set_mode(&ssd_v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(ssd_v.view.scene_tree->node.x == 150 && ssd_v.view.scene_tree->node.y == 150);
    assert(ssd_v.toplevel.scheduled.width == 500 && ssd_v.toplevel.scheduled.height == 400);
    assert(woodland_ssd_titlebar_visible(&ssd_v.view));
    ssd_v.xdg_surface.geometry = (struct wlr_box){.width = 500, .height = 400};
    woodland_ssd_update(&ssd_v.view);
    assert_selfcheck_all_ok(&server, "ssd normal");
    fini_xdg_view(&ssd_v);

#if WOODLAND_HAVE_XWAYLAND
    /* 9. XWayland 视图模式转换与状态同步 */
    struct wlr_surface xs_surf = {0};
    wlr_addon_set_init(&xs_surf.addons);
    wl_list_init(&xs_surf.current.subsurfaces_below);
    wl_list_init(&xs_surf.current.subsurfaces_above);
    struct wlr_xwayland_surface xs = {
        .surface = &xs_surf,
        .x = 100,
        .y = 100,
        .width = 800,
        .height = 600,
    };
    struct woodland_view xv = {
        .id = 4,
        .server = &server,
        .type = WOODLAND_VIEW_XWAYLAND,
        .xwayland_surface = &xs,
        .workspace = &ws1,
        .mapped = true,
        .placed = true,
        .deco_csd = true,
        .scene_tree = wlr_scene_tree_create(ws1.tree),
    };
    assert(xv.scene_tree != NULL);
    xv.scene_tree->node.data = &xv;
    xs.data = &xv;
    wlr_scene_node_set_position(&xv.scene_tree->node, 100, 100);
    wl_list_insert(&server.views, &xv.link);
    woodland_view_init_handles(&xv);
    assert(xv.toplevel_handle != NULL);

    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(xs.maximized_horz && xs.maximized_vert && !xs.fullscreen);
    assert(xs.x == 0 && xs.y == 0 && xs.width == 1920 && xs.height == 1040);
    assert_box_eq(xv.presentation.restore_geometry, 100, 100, 800, 600);
    assert_selfcheck_all_ok(&server, "xwayland max");

    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    assert(!xs.maximized_horz && !xs.maximized_vert && xs.fullscreen);
    assert(xs.x == 0 && xs.y == 0 && xs.width == 1920 && xs.height == 1080);
    assert_box_eq(xv.presentation.restore_geometry, 100, 100, 800, 600);
    assert_selfcheck_all_ok(&server, "xwayland full");

    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(!xs.maximized_horz && !xs.maximized_vert && !xs.fullscreen);
    assert(xs.x == 100 && xs.y == 100 && xs.width == 800 && xs.height == 600);
    assert(xv.scene_tree->node.x == 100 && xv.scene_tree->node.y == 100);
    assert(!xv.presentation.restore_geometry_valid);
    assert_selfcheck_all_ok(&server, "xwayland normal");

    /* 9b. XWayland 最小化投影与自检漂移修复 */
    woodland_view_set_minimized(&xv, true);
    assert(xs.minimized);
    assert(!xv.scene_tree->node.enabled);
    assert_selfcheck_all_ok(&server, "xwayland minimized");

    xs.fullscreen = true;
    struct woodland_check xwl_checks[WOODLAND_SELFCHECK_MAX];
    int xwl_n = woodland_selfcheck_collect(&server, xwl_checks, WOODLAND_SELFCHECK_MAX);
    bool xwl_caught = false;
    for (int i = 0; i < xwl_n; i++) {
        if (strcmp(xwl_checks[i].name, "presentation_state_valid") == 0) {
            assert(!xwl_checks[i].ok);
            assert(strstr(xwl_checks[i].actual, "xwl mismatch"));
            xwl_caught = true;
            break;
        }
    }
    assert(xwl_caught);
    woodland_view_sync_presentation(&xv);
    assert(!xs.fullscreen && xs.minimized);
    assert_selfcheck_all_ok(&server, "xwayland projection healed");

    woodland_view_set_minimized(&xv, false);
    assert(!xs.minimized);
    assert_selfcheck_all_ok(&server, "xwayland unminimized");

    /* 9c. 单轴最大化回刷：wlroots 在 emit request_maximize 之前就已改写
     * _NET_WM_STATE（xwm.c 的 xsurface_update_net_wm_state），客户端只请求单轴时
     * 合成器仍判为「最大化」，此时 set_mode 幂等早退、不会投影，必须靠
     * xwl_request_maximize() 末尾那次回刷把两轴拉齐。
     * handler 是 static 没法直接调，这里逐行复刻它的判定与回刷。 */
    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(xs.maximized_horz && xs.maximized_vert);
    assert_selfcheck_all_ok(&server, "xwayland max before single-axis drift");

    xs.maximized_horz = true;
    xs.maximized_vert = false; /* 客户端只取消了竖轴 */

    struct woodland_check ax_checks[WOODLAND_SELFCHECK_MAX];
    int ax_n = woodland_selfcheck_collect(&server, ax_checks, WOODLAND_SELFCHECK_MAX);
    bool ax_caught = false;
    for (int i = 0; i < ax_n; i++) {
        if (strcmp(ax_checks[i].name, "presentation_state_valid") == 0) {
            assert(!ax_checks[i].ok);
            assert(strstr(ax_checks[i].actual, "xwl mismatch"));
            ax_caught = true;
            break;
        }
    }
    assert(ax_caught);

    bool want = xs.maximized_horz || xs.maximized_vert;
    woodland_view_set_maximized(&xv, want);
    assert(woodland_view_is_maximized(&xv));
    /* 模式没变 → set_mode 早退，字段仍是漂移态，只能靠回刷 */
    assert(xs.maximized_horz != woodland_view_is_maximized(&xv) ||
           xs.maximized_vert != woodland_view_is_maximized(&xv));
    woodland_view_sync_presentation(&xv);
    assert(xs.maximized_horz && xs.maximized_vert && !xs.fullscreen);
    assert_selfcheck_all_ok(&server, "xwayland single-axis maximize healed");

    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(!xs.maximized_horz && !xs.maximized_vert);
    assert_selfcheck_all_ok(&server, "xwayland back to normal");

    woodland_view_finish_handles(&xv);
    wl_list_remove(&xv.link);
    wlr_scene_node_destroy(&xv.scene_tree->node);
    wlr_addon_set_finish(&xs_surf.addons);
#endif

    /* 10. PR 2：统一投影自愈（协议 / FT / Scene 可见性 / 顶层可见性） */
    wlr_scene_node_set_position(&v.view.scene_tree->node, 100, 100);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out1);
    assert(wo1->layer_tree[top]->node.enabled == false);

    v.toplevel.scheduled.fullscreen = false;
    v.toplevel.scheduled.maximized = true;
    wlr_foreign_toplevel_handle_v1_set_fullscreen(v.view.toplevel_handle, false);
    wlr_foreign_toplevel_handle_v1_set_minimized(v.view.toplevel_handle, true);
    wlr_scene_node_set_enabled(&v.view.scene_tree->node, false);
    wlr_scene_node_set_enabled(&wo1->layer_tree[top]->node, true);

    struct woodland_check heal_checks[WOODLAND_SELFCHECK_MAX];
    int heal_n = woodland_selfcheck_collect(&server, heal_checks, WOODLAND_SELFCHECK_MAX);
    bool heal_caught = false;
    for (int i = 0; i < heal_n; i++) {
        if (strcmp(heal_checks[i].name, "presentation_state_valid") == 0) {
            assert(!heal_checks[i].ok);
            heal_caught = true;
            break;
        }
    }
    assert(heal_caught);

    woodland_view_sync_presentation(&v.view);
    assert(v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0);
    assert((v.view.toplevel_handle->state &
            (WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED |
             WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED)) == 0);
    assert(v.view.scene_tree->node.enabled);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "sync_presentation healing");

    /* 11. PR 2：同模式跨输出重投影（保留 restore_geometry，严格同输出幂等） */
    prev_changes = view_changed_count;
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out1);
    assert(view_changed_count == prev_changes);
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    assert(view_changed_count == prev_changes);

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out2);
    assert(v.view.scene_tree->node.x == 1920 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1280 && v.toplevel.scheduled.height == 720);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert(wo2->layer_tree[top]->node.enabled == false);
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert_selfcheck_all_ok(&server, "cross-output fullscreen out1->out2");

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert(wo2->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "cross-output fullscreen->normal");

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, out1);
    assert(v.view.scene_tree->node.x == 0 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, out2);
    assert(v.view.scene_tree->node.x == 1920 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1280 && v.toplevel.scheduled.height == 680);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert_selfcheck_all_ok(&server, "cross-output maximized out1->out2");

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert_selfcheck_all_ok(&server, "cross-output maximized->normal");

    /* 12. PR 2：map 前请求全屏，woodland_view_map() 时统一投影到各子系统 */
    struct test_xdg_view pre = {0};
    pre.view.id = 5;
    pre.view.server = &server;
    pre.view.type = WOODLAND_VIEW_XDG;
    pre.view.xdg_toplevel = &pre.toplevel;
    pre.view.deco_csd = true;
    pre.toplevel.base = &pre.xdg_surface;
    pre.xdg_surface.surface = &pre.surface;
    pre.xdg_surface.role = WLR_XDG_SURFACE_ROLE_TOPLEVEL;
    pre.xdg_surface.toplevel = &pre.toplevel;
    pre.xdg_surface.geometry = (struct wlr_box){.width = 640, .height = 480};
    wl_list_init(&pre.xdg_surface.popups);
    wlr_addon_set_init(&pre.surface.addons);
    wl_list_init(&pre.surface.current.subsurfaces_below);
    wl_list_init(&pre.surface.current.subsurfaces_above);
    pre.view.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(pre.view.scene_tree != NULL);
    pre.view.scene_tree->node.data = &pre.view;
    pre.xdg_surface.data = pre.view.scene_tree;

    woodland_view_set_fullscreen(&pre.view, true, out1);
    assert(woodland_view_is_fullscreen(&pre.view));
    assert(wo1->layer_tree[top]->node.enabled == true);

    woodland_view_map(&pre.view);
    assert(pre.view.mapped);
    assert(pre.view.toplevel_handle != NULL);
    assert(pre.view.scene_tree->node.enabled);
    assert(pre.toplevel.scheduled.fullscreen && !pre.toplevel.scheduled.maximized);
    assert((pre.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "pre-map fullscreen mapped");

    woodland_view_unmap(&pre.view);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "pre-map fullscreen unmapped");
    fini_xdg_view(&pre);

    /* 13. PR 2：拖动最大化窗口原子退回 NORMAL（无双次 configure，状态与自检一致） */
    struct woodland_config cfg = {
        .general = {
            .placement_policy = WOODLAND_PLACE_CASCADE,
            .workspace_count = 10,
            .snap_distance = 0,
        },
        .ssd = {
            .enabled = true,
            .titlebar_height = WOODLAND_SSD_TITLEBAR_H,
            .border_width = WOODLAND_SSD_BORDER_W,
            .button_width = WOODLAND_SSD_BUTTON_W,
        },
    };
    server.config = &cfg;

    wlr_scene_node_set_position(&v.view.scene_tree->node, 100, 100);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, out1);
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    server.grab_context.active = true;
    server.grab_context.view = &v.view;
    server.grab_context.cursor_x = 960;
    server.grab_context.cursor_y = 20;
    server.grab_context.node_x = 0;
    server.grab_context.node_y = 0;

    prev_changes = view_changed_count;
    woodland_view_begin_interactive(&v.view, WOODLAND_CURSOR_MOVE, 0);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x > 0 && v.view.scene_tree->node.x < 960);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(!v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) == 0);
    assert(view_changed_count >= prev_changes + 1);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    assert_selfcheck_all_ok(&server, "drag unmaximize atomic");
    woodland_cursor_reset_mode(&server);
    server.config = NULL;

    /* 14. PR 2：切换器临时预览最小化窗口时，sync_presentation 与自检不得隐藏它 */
    assert(woodland_window_switcher_init(&server));
    struct test_xdg_view v3;
    init_xdg_view(&v3, &server, &ws1, 6, 300, 200, 400, 300, true);
    woodland_focus_view(&v3.view, true);
    woodland_view_set_minimized(&v.view, true);
    assert(!v.view.scene_tree->node.enabled);

    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_preview_view(&server, NULL) == &v.view);
    assert(v.view.scene_tree->node.enabled);

    woodland_view_sync_presentation(&v.view);
    assert(v.view.scene_tree->node.enabled);
    assert_selfcheck_all_ok(&server, "switcher preview protected");

    woodland_window_switcher_cancel(&server);
    assert(!v.view.scene_tree->node.enabled);
    woodland_window_switcher_finish(&server);
    woodland_view_set_minimized(&v.view, false);
    fini_xdg_view(&v3);

#if WOODLAND_HAVE_XWAYLAND
    /* 15. 工作区变化触发 RESIZE 时必须补一次视觉同步
     * （placement.c 的 woodland_shell_handle_output_workarea_change）。
     * 选 XWayland 视图来验：它的 woodland_view_request_size() 会**就地**改写
     * xsurface->width/height，而 SSD 缓存的 ssd->width/height 来自
     * woodland_view_content_box()（X11 分支直接读这两个字段）。所以少调那一次
     * sync_visuals，SSD 缓存就会停在旧尺寸 —— 标题栏按钮留在旧位置，
     * 正是 woodland_ssd_content_size() 注释里说的那种漏 update。
     * XDG 视图验不了：它的 content_box 读的是客户端已 commit 的 geometry，
     * apply_outer_geometry 只写 scheduled，两者之间天然不一致。 */
    struct wlr_surface ws_surf = {0};
    wlr_addon_set_init(&ws_surf.addons);
    wl_list_init(&ws_surf.current.subsurfaces_below);
    wl_list_init(&ws_surf.current.subsurfaces_above);
    struct wlr_xwayland_surface wxs = {
        .surface = &ws_surf,
        .x = 0,
        .y = 0,
        .width = 800,
        .height = 600,
    };
    struct woodland_view wv = {
        .id = 7,
        .server = &server,
        .type = WOODLAND_VIEW_XWAYLAND,
        .xwayland_surface = &wxs,
        .workspace = &ws1,
        .mapped = true,
        .placed = true,
        .deco_csd = false,
        .scene_tree = wlr_scene_tree_create(ws1.tree),
    };
    assert(wv.scene_tree != NULL);
    wv.scene_tree->node.data = &wv;
    wxs.data = &wv;
    wl_list_insert(&server.views, &wv.link);
    woodland_view_init_handles(&wv);
    assert(wv.toplevel_handle != NULL);
    woodland_ssd_create(&wv);
    assert(wv.ssd != NULL);

    woodland_view_set_mode(&wv, WOODLAND_VIEW_MODE_MAXIMIZED, out1);
    /* 最大化保留标题栏、去掉边框：内容高度 = 工作区高度 - 标题栏 */
    assert(wxs.width == 1920 && wxs.height == (uint16_t)(1040 - WOODLAND_SSD_TITLEBAR_H));
    int ssd_w = 0;
    int ssd_h = 0;
    assert(woodland_ssd_content_size(&wv, &ssd_w, &ssd_h));
    assert(ssd_w == 1920 && ssd_h == 1040 - WOODLAND_SSD_TITLEBAR_H);
    assert_selfcheck_all_ok(&server, "workarea xwayland maximized");

    struct wlr_box saved_area = wo1->usable_area;
    bool saved_area_valid = wo1->usable_area_valid;
    wo1->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1920, .height = 900};
    wo1->usable_area_valid = true;

    woodland_shell_handle_output_workarea_change(&server, wo1);

    assert(wxs.width == 1920 && wxs.height == (uint16_t)(900 - WOODLAND_SSD_TITLEBAR_H));
    assert(woodland_ssd_content_size(&wv, &ssd_w, &ssd_h));
    /* 关键断言：少了 placement.c 里那次 sync_visuals，ssd_h 会停在 1008 */
    assert(ssd_w == 1920 && ssd_h == 900 - WOODLAND_SSD_TITLEBAR_H);
    assert_selfcheck_all_ok(&server, "workarea resize synced visuals");

    wo1->usable_area = saved_area;
    wo1->usable_area_valid = saved_area_valid;

    if (wv.ssd) {
        woodland_ssd_destroy(&wv);
    }
    woodland_view_finish_handles(&wv);
    wl_list_remove(&wv.link);
    wlr_scene_node_destroy(&wv.scene_tree->node);
    wlr_addon_set_finish(&ws_surf.addons);
#endif

    /* 16. PR 3：WLR_EDGE_TOP 贴边进入 MAXIMIZED 且不残留 snapped_edges */
    wlr_scene_node_set_position(&v.view.scene_tree->node, 100, 100);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    prev_changes = view_changed_count;
    assert(view_snap_ok(&v.view, WLR_EDGE_TOP, wo1));
    assert(woodland_view_is_maximized(&v.view));
    assert(v.view.snapped_edges == 0);
    assert(!woodland_view_is_snapped(&v.view));
    assert(view_changed_count == prev_changes + 1);
    assert_selfcheck_all_ok(&server, "snap top -> maximized without snapped_edges");

    /* 拒绝路径：已处于 MAXIMIZED / FULLSCREEN、无效边、edges == 0、未映射 */
    assert(!view_snap_ok(&v.view, WLR_EDGE_LEFT, wo1));
    assert(v.view.snapped_edges == 0);

    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    woodland_view_set_maximized(&v.view, false);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(v.view.snapped_edges == 0);
    assert(woodland_view_is_floating(&v.view));
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    assert_selfcheck_all_ok(&server, "snap top unmaximized back to floating");

    assert(!view_snap_ok(&v.view, 0, wo1));
    assert(!view_snap_ok(&v.view, WLR_EDGE_BOTTOM, wo1));
    assert(v.view.snapped_edges == 0);
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out1);
    assert(!view_snap_ok(&v.view, WLR_EDGE_LEFT, wo1));
    assert(v.view.snapped_edges == 0);
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};

    /* 17. PR 3：连续贴边保留原始浮动外框 + 贴边进最大化/全屏清 snapped 并准确还原 */
    struct test_xdg_view sv;
    init_xdg_view(&sv, &server, &ws1, 8, 120, 90, 700, 500, false);
    woodland_ssd_create(&sv.view);
    assert(sv.view.ssd != NULL);
    assert_selfcheck_all_ok(&server, "snap ssd initial");

    struct woodland_ssd_margins sv_m = {0};
    woodland_ssd_get_margins(&sv.view, &sv_m);
    assert(sv_m.left == WOODLAND_SSD_BORDER_W && sv_m.right == WOODLAND_SSD_BORDER_W);
    assert(sv_m.bottom == WOODLAND_SSD_BORDER_W &&
           sv_m.top == WOODLAND_SSD_TITLEBAR_H + WOODLAND_SSD_BORDER_W);

    /* output == NULL 自动落到视图当前输出；触发 view_changed 并应用左半屏外框 */
    prev_changes = view_changed_count;
    assert(view_snap_ok(&sv.view, WLR_EDGE_LEFT, NULL));
    assert(view_changed_count == prev_changes + 1);
    assert(sv.view.snapped_edges == WLR_EDGE_LEFT);
    assert(sv.toplevel.scheduled.tiled == WLR_EDGE_LEFT);
    assert(sv.view.scene_tree->node.x == sv_m.left && sv.view.scene_tree->node.y == sv_m.top);
    assert(sv.toplevel.scheduled.width == 960 - sv_m.left - sv_m.right);
    assert(sv.toplevel.scheduled.height == 1040 - sv_m.top - sv_m.bottom);
    assert_box_eq(sv.view.snap_saved_geometry,
                  120 - sv_m.left, 90 - sv_m.top,
                  700 + sv_m.left + sv_m.right, 500 + sv_m.top + sv_m.bottom);
    assert_selfcheck_all_ok(&server, "snapped left");

    /* 左半屏再切右半屏：不能把左半屏写进 snap_saved_geometry */
    sv.xdg_surface.geometry = (struct wlr_box){
        .width = 960 - sv_m.left - sv_m.right,
        .height = 1040 - sv_m.top - sv_m.bottom,
    };
    prev_changes = view_changed_count;
    assert(view_snap_ok(&sv.view, WLR_EDGE_RIGHT, wo1));
    assert(view_changed_count == prev_changes + 1);
    assert(sv.view.snapped_edges == WLR_EDGE_RIGHT);
    assert(sv.toplevel.scheduled.tiled == WLR_EDGE_RIGHT);
    assert_box_eq(sv.view.snap_saved_geometry,
                  120 - sv_m.left, 90 - sv_m.top,
                  700 + sv_m.left + sv_m.right, 500 + sv_m.top + sv_m.bottom);
    assert_selfcheck_all_ok(&server, "snapped left -> right preserves floating");

    /* 右半屏进最大化：应清理 snapped_edges / tiled，并记住最初浮动几何 */
    woodland_view_set_mode(&sv.view, WOODLAND_VIEW_MODE_MAXIMIZED, out1);
    assert(woodland_view_is_maximized(&sv.view));
    assert(sv.view.snapped_edges == 0);
    assert(sv.toplevel.scheduled.tiled == 0);
    assert(sv.view.presentation.restore_geometry_valid);
    assert_box_eq(sv.view.presentation.restore_geometry, 120, 90, 700, 500);
    sv.xdg_surface.geometry =
        (struct wlr_box){.width = 1920, .height = 1040 - WOODLAND_SSD_TITLEBAR_H};
    woodland_ssd_update(&sv.view);
    assert_selfcheck_all_ok(&server, "snapped right -> maximized");

    /* 退出最大化：准确还原到 (120, 90, 700, 500) */
    woodland_view_set_mode(&sv.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(sv.view.scene_tree->node.x == 120 && sv.view.scene_tree->node.y == 90);
    assert(sv.toplevel.scheduled.width == 700 && sv.toplevel.scheduled.height == 500);
    assert(sv.view.snapped_edges == 0);
    assert(woodland_view_is_floating(&sv.view));
    sv.xdg_surface.geometry = (struct wlr_box){.width = 700, .height = 500};
    woodland_ssd_update(&sv.view);
    assert_selfcheck_all_ok(&server, "snapped -> max -> normal");

    /* 已贴边状态下再贴上边（WLR_EDGE_TOP）：直接转入 MAXIMIZED 并清零 snap 状态、保留原始浮动几何 */
    assert(view_snap_ok(&sv.view, WLR_EDGE_LEFT, wo1));
    assert(sv.view.snapped_edges == WLR_EDGE_LEFT);
    sv.xdg_surface.geometry = (struct wlr_box){
        .width = 960 - sv_m.left - sv_m.right,
        .height = 1040 - sv_m.top - sv_m.bottom,
    };
    assert(view_snap_ok(&sv.view, WLR_EDGE_TOP, wo1));
    assert(woodland_view_is_maximized(&sv.view));
    assert(sv.view.snapped_edges == 0);
    assert(sv.toplevel.scheduled.tiled == 0);
    assert_box_eq(sv.view.snap_saved_geometry, 0, 0, 0, 0);
    assert(sv.view.presentation.restore_geometry_valid);
    assert_box_eq(sv.view.presentation.restore_geometry, 120, 90, 700, 500);
    sv.xdg_surface.geometry =
        (struct wlr_box){.width = 1920, .height = 1040 - WOODLAND_SSD_TITLEBAR_H};
    woodland_ssd_update(&sv.view);
    assert_selfcheck_all_ok(&server, "snapped left -> snap top (maximized)");
    fini_xdg_view(&sv);

    /* 18. PR 3：Focus 维度统一投影与 Wine attention 共存语义 */
    woodland_focus_none(&server);
    struct test_xdg_view fv;
    init_xdg_view(&fv, &server, &ws1, 9, 140, 140, 420, 320, false);
    woodland_ssd_create(&fv.view);
    assert(fv.view.ssd != NULL);

    woodland_view_set_attention(&fv.view, true);
    assert(woodland_view_has_attention(&fv.view));
    prev_changes = view_changed_count;
    woodland_view_set_activated(&fv.view, true);
    assert(woodland_view_is_activated(&fv.view));
    assert(!woodland_view_has_attention(&fv.view));
    assert(woodland_ssd_is_active(&fv.view));
    assert((fv.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) != 0);
    assert(fv.toplevel.scheduled.activated);
    assert(view_changed_count == prev_changes + 1);

    /* Wine 语义：已激活窗口仍允许置位 attention，不得被拦截 */
    woodland_view_set_attention(&fv.view, true);
    assert(woodland_view_is_activated(&fv.view) && woodland_view_has_attention(&fv.view));

    woodland_view_set_activated(&fv.view, false);
    assert(!woodland_view_is_activated(&fv.view));
    assert(!woodland_ssd_is_active(&fv.view));
    assert((fv.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) == 0);
    assert(!fv.toplevel.scheduled.activated);
    fini_xdg_view(&fv);

    /* 19. PR 3：Lifecycle destroying 守卫（拦截新增状态写入，允许 activated=false 收尾） */
    struct test_xdg_view dv;
    init_xdg_view(&dv, &server, &ws1, 10, 80, 80, 320, 240, false);
    woodland_ssd_create(&dv.view);
    woodland_focus_view(&dv.view, true);
    assert(woodland_view_is_activated(&dv.view));

    dv.view.destroying = true;
    assert(woodland_view_lifecycle(&dv.view) == WOODLAND_VIEW_DESTROYING);
    assert(woodland_view_is_destroying(&dv.view));
    assert(!woodland_view_is_mapped(&dv.view));

    woodland_view_set_mode(&dv.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(woodland_view_mode(&dv.view) == WOODLAND_VIEW_MODE_NORMAL);
    woodland_view_set_minimized(&dv.view, true);
    assert(!woodland_view_is_minimized(&dv.view));
    woodland_view_set_attention(&dv.view, true);
    assert(!woodland_view_has_attention(&dv.view));
    woodland_view_set_always_on_top(&dv.view, true);
    assert(!woodland_view_is_always_on_top(&dv.view));
    woodland_view_sync_dde_role(&dv.view, WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP);
    assert(!woodland_view_is_always_on_top(&dv.view));
    woodland_view_move_to_workspace(&dv.view, &ws2, false);
    assert(dv.view.workspace == &ws1);
    assert(!view_snap_ok(&dv.view, WLR_EDGE_LEFT, wo1));
    assert(dv.view.snapped_edges == 0);

    /* destroying 阶段仍允许 activated=false 同步清空三态，再激活则被拦住 */
    woodland_view_set_activated(&dv.view, false);
    assert(!dv.view.activated && !woodland_ssd_is_active(&dv.view));
    assert((dv.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) == 0);
    assert(!dv.toplevel.scheduled.activated);
    woodland_view_set_activated(&dv.view, true);
    assert(!dv.view.activated);

    dv.view.mapped = false;
    woodland_view_map(&dv.view);
    assert(!dv.view.mapped);
    dv.view.destroying = false;
    server.focused_view = NULL;
    fini_xdg_view(&dv);
    assert_selfcheck_all_ok(&server, "after destroying guard test");

    /* 20. PR 3：Pre-map 预设工作区 + unmap/remap 生命周期清理与保留 placed */
    woodland_focus_view(&v.view, true);
    assert(server.focused_view == &v.view);

    struct test_xdg_view pre2 = {0};
    pre2.view.id = 11;
    pre2.view.server = &server;
    pre2.view.type = WOODLAND_VIEW_XDG;
    pre2.view.xdg_toplevel = &pre2.toplevel;
    pre2.view.deco_csd = true;
    pre2.toplevel.base = &pre2.xdg_surface;
    pre2.xdg_surface.surface = &pre2.surface;
    pre2.xdg_surface.role = WLR_XDG_SURFACE_ROLE_TOPLEVEL;
    pre2.xdg_surface.toplevel = &pre2.toplevel;
    pre2.xdg_surface.geometry = (struct wlr_box){.width = 500, .height = 360};
    wl_list_init(&pre2.xdg_surface.popups);
    wlr_addon_set_init(&pre2.surface.addons);
    wl_list_init(&pre2.surface.current.subsurfaces_below);
    wl_list_init(&pre2.surface.current.subsurfaces_above);
    pre2.view.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(pre2.view.scene_tree != NULL);
    pre2.view.scene_tree->node.data = &pre2.view;
    pre2.xdg_surface.data = pre2.view.scene_tree;

    assert(woodland_view_lifecycle(&pre2.view) == WOODLAND_VIEW_UNMAPPED);
    assert(!view_snap_ok(&pre2.view, WLR_EDGE_LEFT, wo1));
    assert(pre2.view.snapped_edges == 0);
    woodland_view_move_to_workspace(&pre2.view, &ws2, false);
    assert(pre2.view.workspace == &ws2);
    assert(!pre2.view.mapped);

    woodland_view_map(&pre2.view);
    assert(woodland_view_is_mapped(&pre2.view));
    assert(woodland_view_is_placed(&pre2.view));
    assert(pre2.view.workspace == &ws2);
    assert(pre2.view.scene_tree->node.parent == ws2.tree);
    /* 落在后台工作区 ws2 时，不得抢切当前工作区 ws1 或抢走 v 的焦点 */
    assert(server.active_workspace == &ws1);
    assert(server.focused_view == &v.view);
    assert(!pre2.view.activated);
    assert_selfcheck_all_ok(&server, "pre-map preset background ws2");

    woodland_view_set_attention(&pre2.view, true);
    pre2.view.pending_snap_edges = WLR_EDGE_LEFT;
    woodland_view_unmap(&pre2.view);
    assert(woodland_view_lifecycle(&pre2.view) == WOODLAND_VIEW_UNMAPPED);
    assert(pre2.view.workspace == NULL && pre2.view.placed);
    assert(!pre2.view.attention && pre2.view.pending_snap_edges == 0);
    assert_selfcheck_all_ok(&server, "pre2 unmapped cleanly");

    /* unmap 后再次 map（remap）：不再重摆位置，归入当前活动工作区 ws1 */
    wlr_scene_node_set_position(&pre2.view.scene_tree->node, 222, 111);
    woodland_view_map(&pre2.view);
    assert(pre2.view.workspace == &ws1);
    assert(pre2.view.scene_tree->node.x == 222 && pre2.view.scene_tree->node.y == 111);
    assert(server.focused_view == &pre2.view);
    assert_selfcheck_all_ok(&server, "pre2 remapped onto ws1");

    /* 21. PR 3：Placement 统一迁移（follow=false 焦点回退）与 always_on_top / dde_role 同步 */
    prev_changes = view_changed_count;
    woodland_view_move_to_workspace(&pre2.view, &ws2, false);
    assert(pre2.view.workspace == &ws2);
    assert(pre2.view.scene_tree->node.parent == ws2.tree);
    assert(server.active_workspace == &ws1);
    assert(server.focused_view == &v.view);
    assert(!pre2.view.activated && v.view.activated);
    assert(view_changed_count >= prev_changes + 1);
    assert_selfcheck_all_ok(&server, "move_to_workspace follow=false fallback");

    /* follow=true 切换工作区并聚焦目标窗 */
    woodland_view_move_to_workspace(&pre2.view, &ws2, true);
    assert(server.active_workspace == &ws2);
    assert(server.focused_view == &pre2.view);
    assert(pre2.view.activated && !v.view.activated);
    assert_selfcheck_all_ok(&server, "move_to_workspace same-ws follow=true");

    /* 无 seat 场景下 follow=false 移出当前唯一焦点窗 */
    struct wlr_seat *saved_seat = server.seat;
    server.seat = NULL;
    woodland_view_move_to_workspace(&pre2.view, &ws1, false);
    assert(pre2.view.workspace == &ws1);
    assert(server.focused_view == NULL);
    assert(!pre2.view.activated);
    assert_selfcheck_all_ok(&server, "move_to_workspace no-seat deactivation");
    server.seat = saved_seat;

    woodland_workspace_switch_focus(&server, &ws1, false);
    assert(server.active_workspace == &ws1);

    /* dde_shell OVERLAY 不得被 set_always_on_top(false) 意外覆盖；ALWAYS_ON_TOP 双向同步 */
    int role_notifies = 0;
    pre2.view.dde_shell.active = true;
    pre2.view.dde_shell.role = WOODLAND_DDE_SHELL_ROLE_NORMAL;
    pre2.view.dde_shell.role_notify = on_dde_role_notify;
    pre2.view.dde_shell.user_data = &role_notifies;

    woodland_view_sync_dde_role(&pre2.view, WOODLAND_DDE_SHELL_ROLE_OVERLAY);
    assert(pre2.view.dde_shell.role == WOODLAND_DDE_SHELL_ROLE_OVERLAY);
    assert(!woodland_view_is_always_on_top(&pre2.view));
    assert(woodland_view_get_layer(&pre2.view) == WOODLAND_VIEW_LAYER_OVERLAY);
    assert_selfcheck_all_ok(&server, "dde_role overlay synced");

    woodland_view_set_always_on_top(&pre2.view, false);
    assert(pre2.view.dde_shell.role == WOODLAND_DDE_SHELL_ROLE_OVERLAY);
    assert(role_notifies == 0);

    woodland_view_set_always_on_top(&pre2.view, true);
    assert(woodland_view_is_always_on_top(&pre2.view));
    assert(pre2.view.dde_shell.role == WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP);
    assert(role_notifies == 1);
    assert_selfcheck_all_ok(&server, "set_always_on_top true -> dde ALWAYS_ON_TOP");

    woodland_view_set_always_on_top(&pre2.view, false);
    assert(!woodland_view_is_always_on_top(&pre2.view));
    assert(pre2.view.dde_shell.role == WOODLAND_DDE_SHELL_ROLE_NORMAL);
    assert(role_notifies == 2);
    assert_selfcheck_all_ok(&server, "set_always_on_top false -> dde NORMAL");

    pre2.view.dde_shell.active = false;
    pre2.view.dde_shell.role_notify = NULL;
    pre2.view.dde_shell.user_data = NULL;
    woodland_view_unmap(&pre2.view);
    fini_xdg_view(&pre2);

    /* 22. P1：平铺布局工作区下 set_snap() 脱离成员表、恢复 SSD 并保留 tiled/外框 */
    struct woodland_workspace_group lwsg = {0};
    test_workspace_group_init(&server, &lwsg);
    lwsg.output = wo1;
    lwsg.wlr_output = out1;
    struct woodland_workspace lws = {
        .server = &server,
        .name = "layout",
        .tree = wlr_scene_tree_create(lwsg.tree),
    };
    assert(lws.tree != NULL);
    woodland_layout_init(&lws.layout, &lws);
    test_workspace_attach(&lwsg, &lws);

    struct test_xdg_view lv1, lv2;
    init_xdg_view(&lv1, &server, &lws, 12, 100, 100, 500, 400, false);
    init_xdg_view(&lv2, &server, &lws, 13, 200, 120, 500, 400, false);
    woodland_layout_set_mode(&lws.layout, WOODLAND_LAYOUT_MASTER);
    assert(woodland_layout_member_count(&lws.layout) == 2);
    assert(woodland_layout_view_is_tiled(&lv1.view));
    assert(woodland_layout_view_is_tiled(&lv2.view));
    assert(lv1.view.ssd == NULL);

    prev_changes = view_changed_count;
    assert(view_snap_ok(&lv1.view, WLR_EDGE_LEFT, wo1));
    assert(view_changed_count == prev_changes + 1);
    assert(!woodland_layout_view_is_tiled(&lv1.view));
    assert(woodland_layout_member_count(&lws.layout) == 1);
    assert(lv1.view.ssd != NULL);
    assert(lv1.view.snapped_edges == WLR_EDGE_LEFT);
    assert(lv1.toplevel.scheduled.tiled == WLR_EDGE_LEFT);
    struct woodland_ssd_margins lv_m = {0};
    woodland_ssd_get_margins(&lv1.view, &lv_m);
    assert(lv_m.top == WOODLAND_SSD_TITLEBAR_H + WOODLAND_SSD_BORDER_W);
    assert(lv1.view.scene_tree->node.x == lv_m.left && lv1.view.scene_tree->node.y == lv_m.top);
    assert(lv1.toplevel.scheduled.width == 960 - lv_m.left - lv_m.right);
    assert(lv1.toplevel.scheduled.height == 1040 - lv_m.top - lv_m.bottom);
    lv1.xdg_surface.geometry = (struct wlr_box){
        .width = lv1.toplevel.scheduled.width,
        .height = lv1.toplevel.scheduled.height,
    };
    woodland_ssd_update(&lv1.view);
    assert_selfcheck_all_ok(&server, "layout view snapped left");

    woodland_view_clear_snap(&lv1.view);
    assert(lv1.view.snapped_edges == 0);
    assert_box_eq(lv1.view.snap_saved_geometry, 0, 0, 0, 0);
    assert(woodland_layout_view_is_tiled(&lv1.view));
    assert(woodland_layout_member_count(&lws.layout) == 2);
    assert(lv1.view.ssd == NULL);
    assert_selfcheck_all_ok(&server, "layout view clear snap rejoins master");

    /*
     * 23. 布局工作区里把贴边窗口拖出来：clear_snap 会让 arrange 立刻把它收回成员表，
     * 布局随即接管几何。这时 dragging 路径**不能**再把「光标锚定的恢复框」盖上去——
     * 否则窗口先被安排到布局格子、又被恢复框覆盖，直到下一次 arrange 才弹回去
     * （interactive.c 的 view_unsnap_for_drag 里那条 layout_took_over_drag 闸门）。
     *
     * 期望几何用另一条路径取：先 clear_snap 让 arrange 算一遍格子，记下来再贴回左边，
     * 这样断言不依赖被验证的那段代码自己算出的数值。
     */
    struct woodland_view *lv = &lv1.view;
    struct wlr_box layout_cell;
    woodland_view_outer_box(lv, &layout_cell);
    assert(view_snap_ok(lv, WLR_EDGE_LEFT, wo1));
    assert(lv->snapped_edges == WLR_EDGE_LEFT);

    /* snap_distance = 0：抓取开始就触发 unsnap，不必等光标越过防抖阈值 */
    struct woodland_config drag_cfg = {.general = {.snap_distance = 0}};
    struct woodland_config *saved_cfg = server.config;
    server.config = &drag_cfg;
    woodland_view_begin_interactive(lv, WOODLAND_CURSOR_MOVE, 0);
    server.config = saved_cfg;

    assert(lv->snapped_edges == 0);
    assert(woodland_layout_view_is_tiled(lv));
    /* 布局接管后抓取必须就地结束，不能留下半拖动状态 */
    assert(server.grabbed_view == NULL);
    assert(server.cursor_mode == WOODLAND_CURSOR_PASSTHROUGH);
    struct wlr_box after_drag;
    woodland_view_outer_box(lv, &after_drag);
    assert_box_eq(after_drag, layout_cell.x, layout_cell.y, layout_cell.width, layout_cell.height);
    assert_selfcheck_all_ok(&server, "drag out of snap in layout workspace");

    /*
     * 24. 松手贴边被拒时要留一条轨迹。MAXIMIZED 不接受 snap，apply_snap 过去是
     * 完全静默的：几何没变、也没有 view_changed，事后没法区分「没走到 apply_snap」
     * 和「走到了但被 set_snap 拒掉」。trace 是唯一能看到这个分支的手段。
     */
    woodland_trace_init(true);
    assert(woodland_trace_enabled());
    assert(woodland_view_transition_ok(
        woodland_view_set_mode(&lv2.view, WOODLAND_VIEW_MODE_MAXIMIZED, out1)));
    uint32_t trace_before = woodland_trace_total();
    lv2.view.pending_snap_edges = WLR_EDGE_LEFT;
    shell_view_apply_snap(&lv2.view);
    assert(woodland_trace_total() == trace_before + 1);
    assert(woodland_trace_has_match("snap", lv2.view.id, true,
                                    "release ignored result=rejected"));
    assert(lv2.view.pending_snap_edges == 0);
    assert(lv2.view.snapped_edges == 0);
    assert_selfcheck_all_ok(&server, "rejected snap release leaves trace");
    woodland_trace_finish();

    /*
     * 25. 活跃录屏会话豁免 xdg_toplevel.suspended：最小化或位于非活动工作区时
     * 保持 unsuspended，结束录屏后恢复 suspended；会话锁屏优先级仍高于录屏。
     */
    woodland_view_set_minimized(&lv1.view, true);
    assert(woodland_view_should_suspend(&lv1.view));
    assert(lv1.toplevel.scheduled.suspended);

    lv1.view.active_capture_count = 1;
    woodland_view_sync_suspended(&lv1.view);
    assert(!woodland_view_should_suspend(&lv1.view));
    assert(!lv1.toplevel.scheduled.suspended);

    woodland_view_set_minimized(&lv1.view, false);
    lv1.view.workspace = &ws2;
    assert(!woodland_workspace_is_active(&ws2));
    woodland_view_sync_suspended(&lv1.view);
    assert(!woodland_view_should_suspend(&lv1.view));
    assert(!lv1.toplevel.scheduled.suspended);

    struct woodland_session_lock fake_lock = {.locked = true};
    struct woodland_session_lock *prev_lock = server.session_lock;
    server.session_lock = &fake_lock;
    assert(woodland_view_should_suspend(&lv1.view));
    server.session_lock = prev_lock;

    lv1.view.active_capture_count = 0;
    woodland_view_sync_suspended(&lv1.view);
    assert(woodland_view_should_suspend(&lv1.view));
    assert(lv1.toplevel.scheduled.suspended);

    lv1.view.workspace = &lws;
    woodland_view_sync_suspended(&lv1.view);
    assert(!lv1.toplevel.scheduled.suspended);

    fini_xdg_view(&lv2);
    fini_xdg_view(&lv1);
    woodland_layout_finish(&lws.layout);
    wl_list_remove(&lws.group_link);
    wlr_scene_node_destroy(&lws.tree->node);
    wlr_scene_node_destroy(&lwsg.tree->node);

    test_move_to_output(&server, wo1, wo2, out1, out2);
    server.active_group = &wsg;
    server.active_workspace = &ws1;
    wlr_scene_node_set_enabled(&ws1.tree->node, true);
    test_fullscreen_exit_no_animation(&server, out1);
    test_fullscreen_restore_output(&server, wo2, out2);
    test_rule_application(&server, wo1, wo2, out1, out2);
    server.active_group = &wsg;
    server.active_workspace = &ws1;
    wlr_scene_node_set_enabled(&ws1.tree->node, true);

    wl_list_remove(&view_changed_listener.link);
    fini_xdg_view(&v);

    woodland_layer_finish(&server);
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
