// SPDX-License-Identifier: GPL-2.0-only
/*
 * action 层回归：窗口/工作区/多任务动作都从同一入口执行，结果枚举可被协议
 * 适配器映射。这里不建真实客户端，只用 headless server + 假 xdg 视图验证
 * 状态落点和无视图/无工作区的边界。
 */
#include "action.h"
#include "harness.h"
#include "layout.h"
#include "multitask_view.h"
#include "output.h"
#include "scene.h"
#include "view.h"
#include "woodland.h"
#include "workspace.h"

#include <assert.h>
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <wlr/backend/headless.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/addon.h>
#include <wlr/util/edges.h>

int main(void)
{
    struct woodland_server server = {0};
    test_server_init(&server, 800, 600);
    wl_list_init(&server.views);
    wl_list_init(&server.workspace_groups);

    struct woodland_workspace ws1 = {0};
    ws1.name = strdup("1");
    ws1.server = &server;
    ws1.tree = wlr_scene_tree_create(&server.scene->tree);
    wl_list_insert(server.workspaces.prev, &ws1.link);

    struct woodland_workspace ws2 = {0};
    ws2.name = strdup("2");
    ws2.server = &server;
    ws2.tree = wlr_scene_tree_create(&server.scene->tree);
    wl_list_insert(server.workspaces.prev, &ws2.link);

    /* 工作区切换与窗口迁移都按组走，两个工作区要挂进同一个组 */
    struct woodland_workspace_group wsg = {0};
    test_workspace_group_init(&server, &wsg);
    test_workspace_attach(&wsg, &ws1);
    test_workspace_attach(&wsg, &ws2);
    assert(server.active_workspace == &ws1);

    struct wlr_surface fake_surface = {0};
    wlr_addon_set_init(&fake_surface.addons);
    wl_list_init(&fake_surface.current.subsurfaces_below);
    wl_list_init(&fake_surface.current.subsurfaces_above);
    wl_signal_init(&fake_surface.events.commit);
    wl_signal_init(&fake_surface.events.new_subsurface);
    wl_signal_init(&fake_surface.events.destroy);

    struct wlr_xdg_surface fake_base = {0};
    fake_base.surface = &fake_surface;
    fake_base.geometry = (struct wlr_box){.x = 0, .y = 0, .width = 400, .height = 300};
    struct wlr_xdg_toplevel fake_toplevel = {.base = &fake_base};

    struct woodland_view view = {0};
    view.id = 1;
    view.server = &server;
    view.workspace = &ws1;
    view.type = WOODLAND_VIEW_XDG;
    view.xdg_toplevel = &fake_toplevel;
    view.scene_tree = wlr_scene_tree_create(ws1.tree);
    assert(view.scene_tree);
    view.mapped = true;
    wl_list_insert(&server.views, &view.link);
    server.focused_view = &view;

    struct woodland_action_request req = {0};

    /* 参数守卫 */
    assert(woodland_action_run(NULL, &req) == WOODLAND_ACTION_REJECTED);

    /* 没有焦点窗口：需要 view 的动作返回 NO_VIEW */
    server.focused_view = NULL;
    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_MAXIMIZE,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .enable = true,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_NO_VIEW);

    /* view 为 NULL 时解析当前焦点窗口 */
    server.focused_view = &view;
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(woodland_view_is_maximized(&view));

    req.enable = false;
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(!woodland_view_is_maximized(&view));

    /* 最小化 / 全屏 / 置顶 */
    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_FULLSCREEN,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .view = &view,
        .enable = true,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(woodland_view_is_fullscreen(&view));
    req.enable = false;
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(!woodland_view_is_fullscreen(&view));

    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_MINIMIZE,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .view = &view,
        .enable = true,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(woodland_view_is_minimized(&view));
    req.enable = false;
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(!woodland_view_is_minimized(&view));

    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_ALWAYS_ON_TOP,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .enable = true,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(woodland_view_is_always_on_top(&view));
    req.enable = false;
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(!woodland_view_is_always_on_top(&view));

    /* 工作区切换：绝对目标 + 相邻边界 */
    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_WORKSPACE_SWITCH,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .workspace = &ws2,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(server.active_workspace == &ws2);

    req.action = WOODLAND_ACTION_WORKSPACE_PREV;
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(server.active_workspace == &ws1);

    req.action = WOODLAND_ACTION_WORKSPACE_PREV;
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_NO_WORKSPACE);

    assert(woodland_workspace_adjacent(&server, false) == NULL);
    assert(woodland_workspace_adjacent(&server, true) == &ws2);

    /* 把窗口移到工作区（跟随切换） */
    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_MOVE_TO_WORKSPACE,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .view = &view,
        .workspace = &ws2,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(view.workspace == &ws2);
    assert(server.active_workspace == &ws2);

    /* 复位到 ws1，便于后续多任务/贴边用例 */
    view.workspace = &ws1;
    wlr_scene_node_reparent(&view.scene_tree->node, ws1.tree);
    woodland_workspace_switch(&server, &ws1);

    /* 多任务视图开关 */
    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_MULTITASK_TOGGLE,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(woodland_multitask_view_is_active(&server));
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(!woodland_multitask_view_is_active(&server));

    /* 贴边：左半屏 */
    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_TILE,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .view = &view,
        .tile_edges = WLR_EDGE_LEFT,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(view.snapped_edges == WLR_EDGE_LEFT);

    /* 跨输出移动：非法输出拒绝，合法输出走统一迁移并切换焦点与工作区 */
    req = (struct woodland_action_request){
        .action = WOODLAND_ACTION_MOVE_TO_OUTPUT,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .view = &view,
        .output = NULL,
    };
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_REJECTED);

    struct wlr_output *out2 = wlr_headless_add_output(server.backend, 1024, 768);
    assert(out2 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out2);
    wlr_output_layout_add(server.output_layout, out2, 800, 0);

    struct woodland_output *wo2 = NULL;
    struct woodland_output *it_wo;
    wl_list_for_each(it_wo, &server.outputs, link) {
        if (it_wo->wlr_output == out2) {
            wo2 = it_wo;
            break;
        }
    }
    assert(wo2 != NULL);
    wo2->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1024, .height = 768};
    wo2->usable_area_valid = true;

    /* 组先建，工作区树挂在组树下，和真实拓扑（workspace.c 的 ws->tree =
     * wlr_scene_tree_create(group->tree)）一致，避免测试掩盖父节点相关的判断 */
    struct woodland_workspace_group wsg2 = {0};
    test_workspace_group_init(&server, &wsg2);
    wsg2.output = wo2;
    wsg2.wlr_output = out2;

    struct woodland_workspace ws_out2 = {0};
    ws_out2.name = strdup("out2-1");
    ws_out2.server = &server;
    ws_out2.tree = wlr_scene_tree_create(wsg2.tree);
    assert(ws_out2.tree != NULL);
    woodland_layout_init(&ws_out2.layout, &ws_out2);
    wl_list_insert(server.workspaces.prev, &ws_out2.link);
    test_workspace_attach(&wsg2, &ws_out2);
    wl_list_insert(server.workspace_groups.prev, &wsg.link);
    wl_list_insert(server.workspace_groups.prev, &wsg2.link);

    server.focused_view = NULL;
    req.output = wo2;
    assert(woodland_action_run(&server, &req) == WOODLAND_ACTION_OK);
    assert(view.workspace == &ws_out2);
    assert(view.scene_tree->node.parent == ws_out2.tree);
    assert(server.active_group == &wsg2);
    assert(server.active_workspace == &ws_out2);
    assert(server.focused_view == &view);
    assert(view.snapped_edges == 0);

    wl_list_remove(&ws_out2.group_link);
    wl_list_remove(&ws_out2.link);
    wl_list_remove(&wsg2.link);
    wl_list_remove(&wsg.link);
    /* 与生产路径一致拆掉视图：先摘布局成员，再销毁 SSD 和场景节点 */
    woodland_layout_remove(&ws_out2.layout, &view);
    woodland_layout_finish(&ws_out2.layout);
    free(ws_out2.name);

    if (view.ssd) {
        woodland_ssd_destroy(&view);
    }
    wl_list_remove(&view.link);
    if (view.scene_tree) {
        wlr_scene_node_destroy(&view.scene_tree->node);
    }
    wlr_addon_set_finish(&fake_surface.addons);
    free(ws1.name);
    free(ws2.name);

    /* 多任务视图 toggle 关闭只隐藏，对象与缩略图定时器需显式 finish */
    woodland_multitask_view_finish(&server);
    test_server_finish(&server);
    return 0;
}