// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_output.h>
#include "scene.h"
#include "layer.h"
#include "output.h"
#include "woodland.h"
#include "workspace.h"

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
    assert(woodland_layer_init(&server));

    /* layer_shell 已创建 */
    assert(server.layer_shell != NULL);

    /* 添加 800x600 headless output，触发 new_output */
    struct wlr_output *out = wlr_headless_add_output(server.backend, 800, 600);
    assert(out != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out);

    /* 找到该输出，断言 4 棵 layer_tree 与全局 popup_tree 非空 */
    struct woodland_output *wo =
        wl_container_of(server.outputs.next, wo, link);
    for (int i = 0; i < 4; i++) {
        assert(wo->layer_tree[i] != NULL);
    }
    assert(server.popup_tree != NULL);

    /* z-order：background(layer_tree[0]) 是场景最底，popup_tree 最顶，
     * 统一高于全部 layer-shell 图层（包括 overlay(layer_tree[3])）。 */
    struct wl_list *children = &server.scene->tree.children;
    struct wlr_scene_node *first_node =
        wl_container_of(children->next, first_node, link);
    struct wlr_scene_node *last_node =
        wl_container_of(children->prev, last_node, link);
    assert(first_node == &wo->layer_tree[0]->node);
    assert(last_node == &server.popup_tree->node);

    /* 验证 server.popup_tree 的 Z 序高于 background(0)、bottom(1)、top(2)、overlay(3) */
    bool found_top = false, found_overlay = false, found_popup = false;
    struct wlr_scene_node *node;
    wl_list_for_each(node, children, link) {
        if (node == &wo->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP]->node) {
            found_top = true;
        } else if (node == &wo->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY]->node) {
            assert(found_top); // overlay 必须在 top 之后
            found_overlay = true;
        } else if (node == &server.popup_tree->node) {
            assert(found_overlay); // popup_tree 必须在 overlay 之后
            found_popup = true;
        }
    }
    assert(found_top && found_overlay && found_popup);

    /* 测试全屏时的 TOP layer 动态可见性（对齐 labwc） */
    uint32_t top = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
    assert(wo->layer_tree[top]->node.enabled == true);

    /* 初始化 views 链表 */
    wl_list_init(&server.views);

    /*
     * TOP layer 的可见性按“窗口是否在活动工作区”判定。这里不建完整的工作区组，
     * 只给 server 一个活动工作区：没有组归属的对象按全局活动工作区判定
     * （见 woodland_workspace_is_active）。
     */
    struct woodland_workspace ws = { .server = &server, .name = "1" };
    server.active_workspace = &ws;

    /* 创建测试 view 并加入 views 链表 */
    struct wlr_xdg_surface fs_base = {0};
    fs_base.geometry = (struct wlr_box){.width = 800, .height = 600};
    struct wlr_xdg_toplevel fs_toplevel = {.base = &fs_base};
    struct woodland_view fs_view = {0};
    fs_view.server = &server;
    fs_view.xdg_toplevel = &fs_toplevel;
    fs_view.mapped = true;
    fs_view.workspace = &ws;
    fs_view.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;
    fs_view.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    wl_list_insert(&server.views, &fs_view.link);

    /* 全屏窗口可见且未被遮挡：TOP layer 应被隐藏 */
    woodland_layer_update_top_layer_visibility(&server);
    assert(wo->layer_tree[top]->node.enabled == false);

    /* 窗口退出全屏：TOP layer 应恢复可见 */
    fs_view.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    woodland_layer_update_top_layer_visibility(&server);
    assert(wo->layer_tree[top]->node.enabled == true);

    /* 窗口重新全屏，但上面有另一个可见普通窗口遮挡：TOP layer 应恢复可见 */
    fs_view.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;
    struct wlr_xdg_surface top_base = {0};
    top_base.geometry = (struct wlr_box){.width = 400, .height = 300};
    struct wlr_xdg_toplevel top_toplevel = {.base = &top_base};
    struct woodland_view top_view = {0};
    top_view.server = &server;
    top_view.xdg_toplevel = &top_toplevel;
    top_view.mapped = true;
    top_view.workspace = &ws;
    top_view.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    top_view.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    /* 插入到表头（即 Z 序在全屏窗口上方） */
    wl_list_insert(&server.views, &top_view.link);

    woodland_layer_update_top_layer_visibility(&server);
    assert(wo->layer_tree[top]->node.enabled == true);

    /* 清理测试 view */
    wl_list_remove(&top_view.link);
    wlr_scene_node_destroy(&top_view.scene_tree->node);
    wl_list_remove(&fs_view.link);
    wlr_scene_node_destroy(&fs_view.scene_tree->node);

    /* ---------- 测试 layer-shell 优先级与独占焦点回退 ---------- */
    struct wlr_surface surf_top = { .mapped = true };
    struct wlr_layer_surface_v1 ls_top = {
        .surface = &surf_top,
        .current = {
            .layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
            .keyboard_interactive = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE,
        },
    };
    struct wlr_scene_layer_surface_v1 scene_top = { .layer_surface = &ls_top };
    struct woodland_layer_surface layer_top = {
        .server = &server,
        .layer_surface = &ls_top,
        .scene_layer_surface = &scene_top,
        .mapped = true,
    };
    struct wlr_scene_tree tree_top = {0};
    tree_top.node.data = &layer_top;
    wl_list_init(&tree_top.children);
    wl_list_insert(&wo->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP]->children, &tree_top.node.link);

    struct wlr_surface surf_overlay = { .mapped = true };
    struct wlr_layer_surface_v1 ls_overlay = {
        .surface = &surf_overlay,
        .current = {
            .layer = ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
            .keyboard_interactive = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE,
        },
    };
    struct wlr_scene_layer_surface_v1 scene_overlay = { .layer_surface = &ls_overlay };
    struct woodland_layer_surface layer_overlay = {
        .server = &server,
        .layer_surface = &ls_overlay,
        .scene_layer_surface = &scene_overlay,
        .mapped = true,
    };
    struct wlr_scene_tree tree_overlay = {0};
    tree_overlay.node.data = &layer_overlay;
    wl_list_init(&tree_overlay.children);
    wl_list_insert(&wo->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY]->children, &tree_overlay.node.link);

    struct wlr_surface surf_bottom = { .mapped = true };
    struct wlr_layer_surface_v1 ls_bottom = {
        .surface = &surf_bottom,
        .current = {
            .layer = ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
            .keyboard_interactive = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE,
        },
    };

    struct wlr_surface surf_demand = { .mapped = true };
    struct wlr_layer_surface_v1 ls_demand = {
        .surface = &surf_demand,
        .current = {
            .layer = ZWLR_LAYER_SHELL_V1_LAYER_TOP,
            .keyboard_interactive = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND,
        },
    };

    /* 1. ls_top 独占获焦 */
    woodland_layer_try_focus(&server, &ls_top);
    assert(server.focused_layer == &ls_top);

    /* 2. ls_bottom 层级低于 top，无法抢占 exclusive 焦点 */
    woodland_layer_try_focus(&server, &ls_bottom);
    assert(server.focused_layer == &ls_top);

    /* 3. ls_demand 无法抢占 exclusive 焦点 */
    woodland_layer_try_focus(&server, &ls_demand);
    assert(server.focused_layer == &ls_top);

    /* 4. ls_overlay 层级高于 top，成功抢占 exclusive 焦点 */
    woodland_layer_try_focus(&server, &ls_overlay);
    assert(server.focused_layer == &ls_overlay);

    /* 5. ls_overlay 变为 NONE，焦点应自动回退到次高独占层 ls_top */
    ls_overlay.current.keyboard_interactive = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
    woodland_layer_try_focus(&server, &ls_overlay);
    assert(server.focused_layer == &ls_top);

    /* 6. ls_top 也变为 NONE，没有其它独占层，focused_layer 清空 */
    ls_top.current.keyboard_interactive = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE;
    woodland_layer_try_focus(&server, &ls_top);
    assert(server.focused_layer == NULL);
    /* 7. 测试 commit 路径：ON_DEMAND 层在普通重绘提交（committed 无 INTERACTIVITY）时绝不丢焦点 */
    ls_top.output = wo->wlr_output;
    ls_top.current.keyboard_interactive = ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND;
    server.focused_layer = &ls_top;
    ls_top.current.committed = 0;
    woodland_layer_handle_surface_commit(&layer_top);
    assert(server.focused_layer == &ls_top);

    /* 8. 测试 commit 路径：从 EXCLUSIVE 降级到 ON_DEMAND（带 INTERACTIVITY 变更）时释放独占焦点 */
    ls_top.current.committed = WLR_LAYER_SURFACE_V1_STATE_KEYBOARD_INTERACTIVITY;
    woodland_layer_handle_surface_commit(&layer_top);
    assert(server.focused_layer == NULL);


    /* 清除测试节点 */
    wl_list_remove(&tree_top.node.link);
    wl_list_remove(&tree_overlay.node.link);

    woodland_layer_finish(&server);
    woodland_output_finish(&server);

    /* 逆序释放 wlr 资源 */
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
