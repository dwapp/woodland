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

    /*
     * 两棵 tag 特判专用树由 woodland_server_init 创建，本测试只手动跑
     * output/layer init，所以这里自己建一遍，验证它们在 scene 根上的落位与
     * 抬升语义（session_lock 用输出级锁屏树时同样依赖这两棵树压在 popup 之上）。
     */
    server.snap_mask_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.snap_mask_tree != NULL);
    server.privileged_overlay_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.privileged_overlay_tree != NULL);
    woodland_server_raise_special_trees(&server, false);

    /* z-order：background(layer_tree[0]) 是场景最底，privileged_overlay 最顶，
     * popup_tree 统一高于全部 layer-shell 图层（包括 overlay(layer_tree[3])）。
     * 末尾两棵树的不变量是 popup_tree < snap_mask_tree < privileged_overlay_tree。 */
    struct wl_list *children = &server.scene->tree.children;
    struct wlr_scene_node *first_node =
        wl_container_of(children->next, first_node, link);
    struct wlr_scene_node *last_node =
        wl_container_of(children->prev, last_node, link);
    assert(first_node == &wo->layer_tree[0]->node);
    assert(last_node == &server.privileged_overlay_tree->node);

    /* 逐节点走一遍，确认 popup → snap_mask → privileged_overlay 的严格先后 */
    bool found_top = false, found_overlay = false, found_popup = false;
    bool found_snap = false, found_priv = false;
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
        } else if (node == &server.snap_mask_tree->node) {
            assert(found_popup); // snap_mask 必须在 popup 之后
            found_snap = true;
        } else if (node == &server.privileged_overlay_tree->node) {
            assert(found_snap); // privileged_overlay 必须在 snap_mask 之后
            found_priv = true;
        }
    }
    assert(found_top && found_overlay && found_popup && found_snap && found_priv);

    /* 抬升必须幂等：重复调用不改变顺序 */
    woodland_server_raise_special_trees(&server, false);
    woodland_server_raise_special_trees(&server, false);
    last_node = wl_container_of(children->prev, last_node, link);
    assert(last_node == &server.privileged_overlay_tree->node);
    assert(wl_container_of(children->prev->prev, node, link) ==
           &server.snap_mask_tree->node);

    /*
     * 临时树（切换器、多任务视图、窗口菜单、DnD 图标、输入法候选框）合法地压在
     * 专用树之上。输出热插拔后的重新收敛（above_all=false）只能把专用树接回
     * popup_tree 之上，不能 raise_to_top 把临时树盖住；锁屏（above_all=true）
     * 才需要专用树压过一切。
     */
    struct wlr_scene_tree *transient = wlr_scene_tree_create(&server.scene->tree);
    assert(transient != NULL);
    /* 模拟热插拔：新 layer tree 把 popup/专用树压到了下面，临时树仍在最上 */
    wlr_scene_node_place_below(&server.snap_mask_tree->node, &server.popup_tree->node);
    wlr_scene_node_place_below(&server.privileged_overlay_tree->node, &server.popup_tree->node);
    woodland_server_raise_special_trees(&server, false);
    last_node = wl_container_of(children->prev, last_node, link);
    assert(last_node == &transient->node);
    assert(wl_container_of(children->prev->prev, node, link) ==
           &server.privileged_overlay_tree->node);
    assert(wl_container_of(children->prev->prev->prev, node, link) ==
           &server.snap_mask_tree->node);
    assert(wl_container_of(children->prev->prev->prev->prev, node, link) ==
           &server.popup_tree->node);
    /* 锁屏路径：专用树必须压过包括临时树在内的一切 */
    woodland_server_raise_special_trees(&server, true);
    last_node = wl_container_of(children->prev, last_node, link);
    assert(last_node == &server.privileged_overlay_tree->node);
    assert(wl_container_of(children->prev->prev, node, link) ==
           &server.snap_mask_tree->node);
    wlr_scene_node_destroy(&transient->node);

    /* 判空安全：两棵树被销毁（置 NULL）后不应崩 */
    wlr_scene_node_destroy(&server.snap_mask_tree->node);
    server.snap_mask_tree = NULL;
    wlr_scene_node_destroy(&server.privileged_overlay_tree->node);
    server.privileged_overlay_tree = NULL;
    woodland_server_raise_special_trees(&server, false);
    woodland_server_raise_special_trees(NULL, false);

    /* ---- layer scope 解析：精确匹配命名空间，其余一律 NONE ---- */
    assert(woodland_layer_scope_from_namespace("dde-shell/desktop") ==
           WOODLAND_LAYER_SCOPE_DESKTOP);
    assert(woodland_layer_scope_from_namespace("dde-shell/launchpad") ==
           WOODLAND_LAYER_SCOPE_LAUNCHPAD);
    assert(woodland_layer_scope_from_namespace("dde-shell/quick-launchpad") ==
           WOODLAND_LAYER_SCOPE_QUICK_LAUNCHPAD);
    /* 前缀相同但不是同一个组件：不能被误吞 */
    assert(woodland_layer_scope_from_namespace("dde-shell/desktop-widget") ==
           WOODLAND_LAYER_SCOPE_NONE);
    assert(woodland_layer_scope_from_namespace("dde-shell/launchpadx") ==
           WOODLAND_LAYER_SCOPE_NONE);
    /* 大小写敏感：namespace 是协议里的字面量，不做模糊匹配 */
    assert(woodland_layer_scope_from_namespace("dde-shell/Desktop") ==
           WOODLAND_LAYER_SCOPE_NONE);
    assert(woodland_layer_scope_from_namespace("") == WOODLAND_LAYER_SCOPE_NONE);
    assert(woodland_layer_scope_from_namespace("treeland-wallpaper") ==
           WOODLAND_LAYER_SCOPE_NONE);
    assert(woodland_layer_scope_from_namespace(NULL) == WOODLAND_LAYER_SCOPE_NONE);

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

    /* ---------- layer scope 的层内 z 序重排 ---------- */
    /*
     * 造 Background 层：普通壁纸 + desktop + 后 map 的普通壁纸，
     * 期望 desktop 被抬到该层最上（treeland setZ(+1)）。
     * 再造 Top 层：dock + launchpad + quick-launchpad，
     * 期望后两者被压到该层最下，且彼此相对顺序保持不变（setZ(-1)）。
     */
    struct wlr_scene_tree *bg_tree =
        wo->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND];
    struct wlr_scene_tree *top_tree = wo->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP];

    /* 清空这两层的既有子节点（前面用例留下的），本节只按自己的顺序验证 */
    for (int i = 0; i < 2; i++) {
        struct wlr_scene_tree *t = i == 0 ? bg_tree : top_tree;
        while (!wl_list_empty(&t->children)) {
            struct wl_list *l = t->children.next;
            wl_list_remove(l);
        }
    }

#define MAKE_SCOPE_NODE(var, scope_kind)                                       \
    struct wlr_surface var##_surf = { .mapped = true };                        \
    struct wlr_layer_surface_v1 var##_ls = { .surface = &var##_surf };         \
    struct wlr_scene_layer_surface_v1 var##_sls = { .layer_surface = &var##_ls }; \
    struct woodland_layer_surface var = {                                      \
        .server = &server,                                                     \
        .layer_surface = &var##_ls,                                            \
        .scene_layer_surface = &var##_sls,                                     \
        .mapped = true,                                                        \
        .scope = (scope_kind),                                                 \
    };                                                                         \
    struct wlr_scene_tree var##_tree = {0};                                    \
    var##_tree.node.data = &var;                                               \
    wl_list_init(&var##_tree.children);                                        \
    var##_tree.node.parent = tree;                                             \
    /* 尾插，对齐 wlr_scene_tree 的 "新兄弟在末尾" 语义 */                     \
    wl_list_insert(tree->children.prev, &var##_tree.node.link)

    struct wlr_scene_tree *tree = bg_tree;
    MAKE_SCOPE_NODE(wall_below, WOODLAND_LAYER_SCOPE_NONE);
    MAKE_SCOPE_NODE(desk, WOODLAND_LAYER_SCOPE_DESKTOP);
    MAKE_SCOPE_NODE(wall_above, WOODLAND_LAYER_SCOPE_NONE);

    tree = top_tree;
    MAKE_SCOPE_NODE(dock, WOODLAND_LAYER_SCOPE_NONE);
    MAKE_SCOPE_NODE(launchpad, WOODLAND_LAYER_SCOPE_LAUNCHPAD);
    MAKE_SCOPE_NODE(quick, WOODLAND_LAYER_SCOPE_QUICK_LAUNCHPAD);
#undef MAKE_SCOPE_NODE

    /* 插入顺序：wall_below, desk, wall_above —— desk 还不是最上 */
    assert(bg_tree->children.prev == &wall_above_tree.node.link);
    /* Top 层插入顺序：dock, launchpad, quick —— launchpad 还不是最下 */
    assert(top_tree->children.next == &dock_tree.node.link);

    woodland_layer_apply_scope_z(&server, wo);

    /* Background：壁纸（非 scope 节点）保持相对顺序，desktop 被抬到最上 */
    assert(bg_tree->children.prev == &desk_tree.node.link);
    assert(bg_tree->children.next == &wall_below_tree.node.link);
    assert(wall_below_tree.node.link.next == &wall_above_tree.node.link);

    /* Top：launchpad / quick 被压到最下，且相对顺序仍是 launchpad < quick */
    assert(top_tree->children.next == &launchpad_tree.node.link);
    assert(launchpad_tree.node.link.next == &quick_tree.node.link);
    assert(quick_tree.node.link.next == &dock_tree.node.link);

    /* 幂等：再排一次顺序不变（lower_to_bottom 的相对顺序保持） */
    woodland_layer_apply_scope_z(&server, wo);
    assert(bg_tree->children.prev == &desk_tree.node.link);
    assert(top_tree->children.next == &launchpad_tree.node.link);
    assert(launchpad_tree.node.link.next == &quick_tree.node.link);
    assert(quick_tree.node.link.next == &dock_tree.node.link);

    /* 新 dock 在重排之后 map：必须自动回到 launchpad 之下，这是"整体重排"
     * 而不是"只动自己"的原因 */
    struct wlr_scene_tree dock2_tree = {0};
    wl_list_init(&dock2_tree.children);
    dock2_tree.node.parent = top_tree;
    wl_list_insert(top_tree->children.prev, &dock2_tree.node.link);
    woodland_layer_apply_scope_z(&server, wo);
    assert(top_tree->children.next == &launchpad_tree.node.link);
    assert(quick_tree.node.link.next == &dock_tree.node.link);
    assert(dock_tree.node.link.next == &dock2_tree.node.link);

    /* 禁用的输出：安全跳过，不触碰节点顺序 */
    struct woodland_output disabled = { .wlr_output = NULL };
    woodland_layer_apply_scope_z(&server, &disabled);
    woodland_layer_apply_scope_z(&server, NULL);

    wl_list_remove(&dock2_tree.node.link);
    wl_list_remove(&wall_below_tree.node.link);
    wl_list_remove(&desk_tree.node.link);
    wl_list_remove(&wall_above_tree.node.link);
    wl_list_remove(&dock_tree.node.link);
    wl_list_remove(&launchpad_tree.node.link);
    wl_list_remove(&quick_tree.node.link);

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
