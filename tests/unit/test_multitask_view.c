// SPDX-License-Identifier: GPL-2.0-only
#include "multitask_view.h"
#include "output.h"
#include "scene.h"
#include "ssd.h"
#include "util/json.h"
#include "view.h"
#include "view_card.h"
#include "woodland.h"
#include "workspace.h"

#include "harness.h"

#include <assert.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <xkbcommon/xkbcommon.h>

static void test_compute_grid(void)
{
    struct wlr_box area = {.x = 40, .y = 88, .width = 1200, .height = 600};
    int cols = -1, rows = -1;
    struct wlr_box boxes[16];

    woodland_multitask_compute_grid(&area, 0, &cols, &rows, boxes);
    assert(cols == 0 && rows == 0);

    woodland_multitask_compute_grid(&area, 1, &cols, &rows, boxes);
    assert(cols == 1 && rows == 1);
    assert(boxes[0].width > 0 && boxes[0].height > 0);
    assert(boxes[0].x >= area.x && boxes[0].y >= area.y);
    assert(boxes[0].x + boxes[0].width <= area.x + area.width);
    assert(boxes[0].y + boxes[0].height <= area.y + area.height);

    woodland_multitask_compute_grid(&area, 2, &cols, &rows, boxes);
    assert(cols == 2 && rows == 1);
    assert(boxes[0].x + boxes[0].width < boxes[1].x);

    woodland_multitask_compute_grid(&area, 4, &cols, &rows, boxes);
    assert(cols == 2 && rows == 2);
    assert(boxes[0].y == boxes[1].y);
    assert(boxes[2].y > boxes[0].y + boxes[0].height);

    woodland_multitask_compute_grid(&area, 5, &cols, &rows, boxes);
    assert(cols == 3 && rows == 2);
    /* 最后一行只有 2 张卡片，应当水平居中（第 4 张的 x 大于第一行第 1 张的 x） */
    assert(boxes[3].x > boxes[0].x);
}

int main(void)
{
    test_compute_grid();

    struct woodland_server server = {0};
    struct wlr_output *out = test_server_init(&server, 1280, 720);
    (void)out;

    /*
     * 多任务视图按 server->active_group 枚举工作区，所以这里要真的建一个组：
     * 只往扁平链表 server->workspaces 里塞节点的话，视图一个工作区都看不到。
     */
    struct woodland_workspace_group group = {0};
    group.server = &server;
    wl_list_init(&group.workspaces);
    group.tree = wlr_scene_tree_create(&server.scene->tree);
    struct woodland_output *test_output =
        wl_container_of(server.outputs.next, test_output, link);
    group.output = test_output;
    group.wlr_output = test_output->wlr_output;
    server.active_group = &group;

    struct woodland_workspace ws1 = {0};
    ws1.name = strdup("1");
    ws1.server = &server;
    ws1.group = &group;
    ws1.tree = wlr_scene_tree_create(&server.scene->tree);
    wl_list_insert(server.workspaces.prev, &ws1.link);
    wl_list_insert(group.workspaces.prev, &ws1.group_link);

    struct woodland_workspace ws2 = {0};
    ws2.name = strdup("2");
    ws2.server = &server;
    ws2.group = &group;
    ws2.tree = wlr_scene_tree_create(&server.scene->tree);
    wlr_scene_node_set_enabled(&ws2.tree->node, false);
    wl_list_insert(server.workspaces.prev, &ws2.link);
    wl_list_insert(group.workspaces.prev, &ws2.group_link);

    group.active = &ws1;
    server.active_workspace = &ws1;

    assert(woodland_multitask_view_init(&server));
    assert(!woodland_multitask_view_is_active(&server));

    struct wlr_xdg_surface fake_base1 = {0};
    fake_base1.geometry = (struct wlr_box){.x = 0, .y = 0, .width = 400, .height = 300};
    struct wlr_xdg_toplevel fake_tl1 = {.base = &fake_base1};

    struct woodland_view v1 = {0};
    v1.id = 1;
    v1.server = &server;
    v1.workspace = &ws1;
    v1.mapped = true;
    v1.type = WOODLAND_VIEW_XDG;
    v1.xdg_toplevel = &fake_tl1;
    v1.title = strdup("Window One");
    v1.scene_tree = wlr_scene_tree_create(ws1.tree);
    wl_list_insert(&server.views, &v1.link);

    struct wlr_xdg_surface fake_base2 = {0};
    fake_base2.geometry = (struct wlr_box){.x = 0, .y = 0, .width = 500, .height = 360};
    struct wlr_xdg_toplevel fake_tl2 = {.base = &fake_base2};

    struct woodland_view v2 = {0};
    v2.id = 2;
    v2.server = &server;
    v2.workspace = &ws1;
    v2.mapped = true;
    v2.presentation.minimized = true;
    v2.type = WOODLAND_VIEW_XDG;
    v2.xdg_toplevel = &fake_tl2;
    v2.title = strdup("Window Two");
    v2.scene_tree = wlr_scene_tree_create(ws1.tree);
    wlr_scene_node_set_enabled(&v2.scene_tree->node, false);
    wl_list_insert(server.views.prev, &v2.link);

    server.focused_view = &v1;

    /* 1. 打开多任务视图并验证 JSON 状态 */
    woodland_multitask_view_open(&server);
    assert(woodland_multitask_view_is_active(&server));
    assert(server.multitask_view->card_count == 2);
    assert(server.multitask_view->selected_index == 0);

    /* 1b. 卡片布局与命中区域：几何落在网格内，关闭热区落在标题栏内且优先于标题栏 */
    {
        struct woodland_multitask_view *mv = server.multitask_view;
        struct wlr_box prev = {0};
        for (int i = 0; i < mv->card_count; i++) {
            struct woodland_view_card *card = mv->cards[i];
            struct wlr_box box = {0};
            woodland_view_card_geometry(card, &box);
            assert(box.width > 0 && box.height > 0);

            /* 卡片必须整体落在输出框内，并按行从左到右排开（坐标空间搞错时这条会红） */
            assert(box.x >= mv->output_box.x && box.y >= mv->output_box.y);
            assert(box.x + box.width <= mv->output_box.x + mv->output_box.width);
            assert(box.y + box.height <= mv->output_box.y + mv->output_box.height);
            if (i > 0) {
                assert(box.y >= prev.y);
                if (box.y == prev.y) {
                    assert(box.x >= prev.x + prev.width);
                }
            }
            prev = box;

            struct wlr_box close_box = {0};
            woodland_view_card_close_box(card, &close_box);
            assert(close_box.width > 0 && close_box.height > 0);
            /* 关闭热区整个落在卡片内 */
            assert(close_box.x >= box.x);
            assert(close_box.x + close_box.width <= box.x + box.width);
            assert(close_box.y >= box.y);
            assert(close_box.y + close_box.height <= box.y + box.height);

            assert(woodland_view_card_hit_test(card, close_box.x + close_box.width / 2.0,
                                               close_box.y + close_box.height / 2.0) ==
                   WOODLAND_VIEW_CARD_HIT_CLOSE);
            /* 关闭热区正下方仍属标题栏——这条即「close_box 落在标题栏内、两者重叠」的不变量 */
            assert(woodland_view_card_hit_test(card, close_box.x + close_box.width / 2.0,
                                               close_box.y + close_box.height) ==
                   WOODLAND_VIEW_CARD_HIT_HEADER);
            /* 同一行、关闭热区左侧：同一 y 却必须判成 HEADER */
            double left_x = box.x + close_box.width / 2.0;
            assert(left_x + close_box.width < close_box.x);
            assert(woodland_view_card_hit_test(card, left_x,
                                               close_box.y + close_box.height / 2.0) ==
                   WOODLAND_VIEW_CARD_HIT_HEADER);

            /* 标题栏下方是卡片体；四条边外侧一律 NO HIT */
            assert(woodland_view_card_hit_test(card, box.x + 1, box.y + box.height - 1) ==
                   WOODLAND_VIEW_CARD_HIT_BODY);
            assert(woodland_view_card_hit_test(card, box.x - 1, box.y + 1) ==
                   WOODLAND_VIEW_CARD_HIT_NONE);
            assert(woodland_view_card_hit_test(card, box.x + 1, box.y - 1) ==
                   WOODLAND_VIEW_CARD_HIT_NONE);
            assert(woodland_view_card_hit_test(card, box.x + box.width, box.y + 1) ==
                   WOODLAND_VIEW_CARD_HIT_NONE);
            assert(woodland_view_card_hit_test(card, box.x + 1, box.y + box.height) ==
                   WOODLAND_VIEW_CARD_HIT_NONE);
        }
    }

    /* 1c. 悬停路由：关闭热区只点亮关闭按钮，标题栏左侧只点亮卡片本身（不再设关闭悬停） */
    {
        struct woodland_multitask_view *mv = server.multitask_view;
        struct woodland_view_card *card = mv->cards[0];
        struct wlr_box box = {0};
        struct wlr_box close_box = {0};
        woodland_view_card_geometry(card, &box);
        woodland_view_card_close_box(card, &close_box);
        double row_y = mv->output_box.y + close_box.y + close_box.height / 2.0;

        woodland_multitask_view_handle_motion(
            &server, mv->output_box.x + close_box.x + close_box.width / 2.0, row_y);
        assert(mv->hovered_card == 0);
        assert(mv->hovered_close == 0);

        woodland_multitask_view_handle_motion(&server, mv->output_box.x + box.x + 2.0, row_y);
        assert(mv->hovered_card == 0);
        assert(mv->hovered_close == -1);

        /* 移出所有卡片：卡片悬停清空；new_card < 0 不动选中项 */
        woodland_multitask_view_handle_motion(&server, mv->output_box.x + 1.0,
                                              mv->output_box.y + 1.0);
        assert(mv->hovered_card == -1);
        assert(mv->hovered_close == -1);
        assert(mv->selected_index == 0);
    }

    struct woodland_json json;
    woodland_json_init(&json);
    woodland_multitask_view_status(&server, &json);
    assert(strstr(woodland_json_data(&json), "\"active\":true") != NULL);
    assert(strstr(woodland_json_data(&json), "\"card_count\":2") != NULL);
    assert(strstr(woodland_json_data(&json), "\"selected_view\":1") != NULL);
    woodland_json_finish(&json);

    /* 2. 键盘导航切换选中项并按 Enter 激活（含自动恢复最小化窗口 v2） */
    assert(woodland_multitask_view_handle_key(&server, XKB_KEY_Right, 0));
    assert(server.multitask_view->selected_index == 1);
    assert(woodland_multitask_view_handle_key(&server, XKB_KEY_Return, 0));
    assert(!woodland_multitask_view_is_active(&server));
    assert(!woodland_view_is_minimized(&v2));
    assert(server.focused_view == &v2);

    /* 3. Toggle 打开 + 裸 s 不关闭 + Alt+S 关闭（修复内置 Alt+S toggle 语义） */
    woodland_multitask_view_toggle(&server);
    assert(woodland_multitask_view_is_active(&server));
    assert(!woodland_multitask_view_handle_key(&server, XKB_KEY_s, 0));
    assert(woodland_multitask_view_is_active(&server));
    assert(woodland_multitask_view_handle_key(&server, XKB_KEY_s, WLR_MODIFIER_ALT));
    assert(!woodland_multitask_view_is_active(&server));

    woodland_multitask_view_toggle(&server);
    assert(woodland_multitask_view_is_active(&server));
    assert(woodland_multitask_view_handle_key(&server, XKB_KEY_S, WLR_MODIFIER_ALT));
    assert(!woodland_multitask_view_is_active(&server));

    /* Toggle 打开 + Escape 取消关闭 */
    woodland_multitask_view_toggle(&server);
    assert(woodland_multitask_view_is_active(&server));
    assert(woodland_multitask_view_handle_key(&server, XKB_KEY_Escape, 0));
    assert(!woodland_multitask_view_is_active(&server));

    /* 4. 顶栏点击切换工作区 + 空白处点击关闭 */
    woodland_multitask_view_open(&server);
    assert(server.multitask_view->workspace_count == 2);
    struct wlr_box ws2_box = server.multitask_view->workspaces[1].box;
    woodland_multitask_view_handle_motion(&server, ws2_box.x + 5, ws2_box.y + 5);
    assert(server.multitask_view->hovered_workspace == 1);
    assert(woodland_multitask_view_handle_button(
        &server, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED, ws2_box.x + 5, ws2_box.y + 5));
    /* 点击工作区 2 后保持多任务视图打开，且切换到空工作区 2 */
    assert(woodland_multitask_view_is_active(&server));
    assert(server.active_workspace == &ws2);
    assert(server.multitask_view->card_count == 0);

    /* 数字键 '1' 切回工作区 1 */
    assert(woodland_multitask_view_handle_key(&server, XKB_KEY_1, 0));
    assert(server.active_workspace == &ws1);
    assert(server.multitask_view->card_count == 2);

    /* 视图在中途 unmap 时自动移除卡片 */
    wl_list_remove(&v2.link);
    v2.mapped = false;
    woodland_multitask_view_handle_view_unmap(&v2);
    assert(server.multitask_view->card_count == 1);
    assert(server.multitask_view->selected_index == 0);

    /* 点击空白处 (2, 2) 退出 */
    assert(woodland_multitask_view_handle_button(
        &server, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED, 2, 2));
    assert(!woodland_multitask_view_is_active(&server));

    /* 4b. 拖拽卡片标题栏将窗口移到其他工作区 */
    woodland_multitask_view_open(&server);
    assert(server.multitask_view->card_count == 1);
    {
        struct woodland_multitask_view *mv = server.multitask_view;
        struct wlr_box card_box = {0};
        woodland_view_card_geometry(mv->cards[0], &card_box);
        double start_x = mv->output_box.x + card_box.x + 12.0;
        double start_y = mv->output_box.y + card_box.y + 10.0;

        /* 按下标题栏 -> 移动超过阈值 -> Esc 取消拖拽（不关闭总览） */
        assert(woodland_multitask_view_handle_button(
            &server, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED, start_x, start_y));
        assert(woodland_multitask_view_is_active(&server));
        assert(mv->drag_card == 0 && !mv->dragging);
        woodland_multitask_view_handle_motion(&server, start_x + 20.0, start_y + 20.0);
        assert(mv->dragging);
        assert(woodland_multitask_view_handle_key(&server, XKB_KEY_Escape, 0));
        assert(woodland_multitask_view_is_active(&server));
        assert(!mv->dragging && mv->drag_card == -1);
        assert(v1.workspace == &ws1);
        assert(woodland_multitask_view_handle_button(
            &server, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED, start_x, start_y));

        /* 再次按下标题栏并拖放到工作区 2 胶囊上松手 -> 窗口迁移到 ws2，原焦点同步清理 */
        server.focused_view = &v1;
        double ws2_x = mv->output_box.x + mv->workspaces[1].box.x +
                       mv->workspaces[1].box.width / 2.0;
        double ws2_y = mv->output_box.y + mv->workspaces[1].box.y +
                       mv->workspaces[1].box.height / 2.0;
        assert(woodland_multitask_view_handle_button(
            &server, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED, start_x, start_y));
        woodland_multitask_view_handle_motion(&server, ws2_x, ws2_y);
        assert(mv->dragging);
        assert(mv->hovered_workspace == 1);
        assert(woodland_multitask_view_handle_button(
            &server, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED, ws2_x, ws2_y));
        assert(woodland_multitask_view_is_active(&server));
        assert(v1.workspace == &ws2);
        assert(v1.scene_tree->node.parent == ws2.tree);
        assert(server.focused_view == NULL);
        assert(mv->card_count == 0);
        assert(mv->workspaces[0].window_count == 0);
        assert(mv->workspaces[1].window_count == 1);
    }
    woodland_multitask_view_close(&server, false);
    v1.workspace = &ws1;
    wlr_scene_node_reparent(&v1.scene_tree->node, ws1.tree);

    /* 4c. 缩略图 commit（含异步 subsurface）标脏与 30fps 节流定时器 */
    {
        struct wlr_surface fake_surf = {0};
        wl_signal_init(&fake_surf.events.commit);
        wl_signal_init(&fake_surf.events.new_subsurface);
        wl_signal_init(&fake_surf.events.destroy);
        wl_list_init(&fake_surf.current.subsurfaces_below);
        wl_list_init(&fake_surf.current.subsurfaces_above);
        fake_base1.surface = &fake_surf;

        woodland_multitask_view_open(&server);
        struct woodland_multitask_view *mv = server.multitask_view;
        assert(mv->card_count == 1);
        assert(!woodland_view_card_is_dirty(mv->cards[0]));
        assert(!mv->thumb_timer_armed);

        /* 触发一次主 surface commit：卡片标脏并武装 33ms 节流定时器 */
        wl_signal_emit_mutable(&fake_surf.events.commit, &fake_surf);
        assert(woodland_view_card_is_dirty(mv->cards[0]));
        assert(mv->thumb_timer_armed);

        /* 刷新脏缩略图：消费脏标记并复位节流定时器 */
        woodland_multitask_view_flush_thumbnails(&server);
        assert(!woodland_view_card_is_dirty(mv->cards[0]));
        assert(!mv->thumb_timer_armed);

        /* 新增异步 subsurface 并由子表面单独 commit：同样应标脏卡片 */
        struct wlr_surface fake_sub_surf = {0};
        wl_signal_init(&fake_sub_surf.events.commit);
        wl_signal_init(&fake_sub_surf.events.new_subsurface);
        wl_signal_init(&fake_sub_surf.events.destroy);
        wl_list_init(&fake_sub_surf.current.subsurfaces_below);
        wl_list_init(&fake_sub_surf.current.subsurfaces_above);
        struct wlr_subsurface fake_sub = {.surface = &fake_sub_surf, .parent = &fake_surf};
        wl_signal_emit_mutable(&fake_surf.events.new_subsurface, &fake_sub);
        wl_signal_emit_mutable(&fake_sub_surf.events.commit, &fake_sub_surf);
        assert(woodland_view_card_is_dirty(mv->cards[0]));
        assert(mv->thumb_timer_armed);

        /* 关闭总览：应撤掉定时器与主/子表面全部监听器 */
        woodland_multitask_view_close(&server, false);
        assert(!mv->thumb_timer_armed);
        assert(wl_list_empty(&fake_surf.events.commit.listener_list));
        assert(wl_list_empty(&fake_surf.events.new_subsurface.listener_list));
        assert(wl_list_empty(&fake_surf.events.destroy.listener_list));
        assert(wl_list_empty(&fake_sub_surf.events.commit.listener_list));

        fake_base1.surface = NULL;
    }

    /* 5. 超出上限截断计数：65 张卡片与 14 个工作区应上报 dropped_cards / dropped_workspaces */
    struct woodland_workspace extra_ws[WOODLAND_MULTITASK_MAX_WORKSPACES];
    for (int i = 0; i < WOODLAND_MULTITASK_MAX_WORKSPACES; i++) {
        memset(&extra_ws[i], 0, sizeof(extra_ws[i]));
        char nm[8];
        snprintf(nm, sizeof(nm), "%d", i + 3);
        extra_ws[i].name = strdup(nm);
        extra_ws[i].server = &server;
        extra_ws[i].group = &group;
        extra_ws[i].tree = wlr_scene_tree_create(&server.scene->tree);
        wlr_scene_node_set_enabled(&extra_ws[i].tree->node, false);
        wl_list_insert(server.workspaces.prev, &extra_ws[i].link);
        wl_list_insert(group.workspaces.prev, &extra_ws[i].group_link);
    }
    struct woodland_view extra_views[WOODLAND_MULTITASK_MAX_CARDS + 1];
    for (int i = 0; i < WOODLAND_MULTITASK_MAX_CARDS + 1; i++) {
        memset(&extra_views[i], 0, sizeof(extra_views[i]));
        extra_views[i].id = (uint32_t)(100 + i);
        extra_views[i].server = &server;
        extra_views[i].workspace = &ws1;
        extra_views[i].mapped = true;
        extra_views[i].type = WOODLAND_VIEW_XDG;
        extra_views[i].xdg_toplevel = &fake_tl1;
        extra_views[i].scene_tree = wlr_scene_tree_create(ws1.tree);
        wl_list_insert(server.views.prev, &extra_views[i].link);
    }
    woodland_multitask_view_open(&server);
    assert(server.multitask_view->workspace_count == WOODLAND_MULTITASK_MAX_WORKSPACES);
    assert(server.multitask_view->dropped_workspaces == 2);
    assert(server.multitask_view->card_count == WOODLAND_MULTITASK_MAX_CARDS);
    /* ws1 原有 v1 (1) + 65 个 extra_views = 66，超出上限 64 共截断 2 张 */
    assert(server.multitask_view->dropped_cards == 2);
    woodland_json_init(&json);
    woodland_multitask_view_status(&server, &json);
    assert(strstr(woodland_json_data(&json), "\"dropped_cards\":2") != NULL);
    assert(strstr(woodland_json_data(&json), "\"dropped_workspaces\":2") != NULL);
    assert(strstr(woodland_json_data(&json), "\"thumb_count\":0") != NULL);
    woodland_json_finish(&json);
    woodland_multitask_view_close(&server, false);

    for (int i = 0; i < WOODLAND_MULTITASK_MAX_CARDS + 1; i++) {
        wl_list_remove(&extra_views[i].link);
    }
    for (int i = 0; i < WOODLAND_MULTITASK_MAX_WORKSPACES; i++) {
        wl_list_remove(&extra_ws[i].link);
        free(extra_ws[i].name);
    }

    woodland_multitask_view_finish(&server);
    assert(server.multitask_view == NULL);

    free(v1.title);
    free(v2.title);
    free(ws1.name);
    free(ws2.name);
    test_server_finish(&server);

    printf("multitask_view unit passed\n");
    return 0;
}
