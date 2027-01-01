// SPDX-License-Identifier: GPL-2.0-only
#include "util/listener.h"
#include "util/surface.h"
#include <stdlib.h>
#include <string.h>

#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include "scene.h"
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/log.h>
#include "effect.h"
#include "layer.h"
#include "output.h"
#include "placement.h"
#include "session_lock.h"
#include "trace.h"
#include "view.h"
#include "popup.h"
#include "woodland.h"
#include "workspace.h"

#define WOODLAND_LAYER_SHELL_VERSION 5

/* ==================== scope ==================== */

enum woodland_layer_scope woodland_layer_scope_from_namespace(const char *ns)
{
    if (!ns) {
        return WOODLAND_LAYER_SCOPE_NONE;
    }
    /*
     * 只认三个固定字符串，其余一律 NONE —— 与 treeland 的"不匹配就走默认
     * 路径"一致。这里不做前缀/通配匹配：namespace 是客户端完全可控的字段，
     * 放宽匹配等于放宽一个将来可能引入行为的入口。
     */
    if (strcmp(ns, "dde-shell/desktop") == 0) {
        return WOODLAND_LAYER_SCOPE_DESKTOP;
    }
    if (strcmp(ns, "dde-shell/launchpad") == 0) {
        return WOODLAND_LAYER_SCOPE_LAUNCHPAD;
    }
    if (strcmp(ns, "dde-shell/quick-launchpad") == 0) {
        return WOODLAND_LAYER_SCOPE_QUICK_LAUNCHPAD;
    }
    return WOODLAND_LAYER_SCOPE_NONE;
}

enum woodland_layer_scope woodland_layer_scope(const struct wlr_layer_surface_v1 *ls)
{
    if (!ls) {
        return WOODLAND_LAYER_SCOPE_NONE;
    }
    return woodland_layer_scope_from_namespace(ls->namespace);
}

static bool layer_scope_is_launchpad(enum woodland_layer_scope scope)
{
    return scope == WOODLAND_LAYER_SCOPE_LAUNCHPAD ||
           scope == WOODLAND_LAYER_SCOPE_QUICK_LAUNCHPAD;
}

static bool layer_scope_is_desktop(enum woodland_layer_scope scope)
{
    return scope == WOODLAND_LAYER_SCOPE_DESKTOP;
}

/*
 * 把某一层内带 scope 的节点移到该层的"一端"，其余节点保持原有相对顺序。
 *
 * 为什么要整层重排而不是只动自己：treeland 的语义是"desktop 永远压过第三方
 * 壁纸、launchpad 永远位于其他 Top 面板之下"。这是层内的**位置不变量**，
 * 不是一次性的移动——新兄弟 map 进来会插到末尾，把不变量打破，所以每次
 * 有节点进出这一层都按同一规则收敛。
 *
 * 实现用"稳定分区 + 重挂"：先按原顺序收集两类节点（命中 scope 的 / 其余），
 * 再依次 reinsert 到树尾。相对顺序由收集顺序保证，天然幂等。
 *
 * 幂等不等于免费：本函数被每次 arrange 调用（每个输出每次布局），而重挂
 * 每次都走一遍 O(n) 快照 + O(n) raise/lower。wlroots 侧对"位置没变"有短路
 * （place_above 判 link.prev == sibling 就直接返回），所以顺序正确时不会产生
 * damage，但快照与链表遍历照跑不误。这里先扫一遍判"已经就绪"就早退，
 * 把稳态开销降到一次纯读遍历——也让"本函数不会改顺序"在代码里显式化，
 * 而不是依赖库内的短路实现。
 */
static bool layer_scope_z_is_settled(const struct wlr_scene_tree *tree)
{
    /*
     * 就绪的形态（自底向上）：
     *   launchpad* other* desktop*
     *
     * 这正是 reorder_layer_by_scope() 的不动点：它先把 desktop 逐个
     * raise_to_top（desktop 群落到最上、内部保持收集顺序），再把 launchpad 群
     * 逆序 lower_to_bottom（沉到最底、内部同样保持收集顺序），中间的 other
     * 节点相对顺序完全不动。
     *
     * 所以判据只需要"类别序列单调不减"——各类别**内部**的顺序由重排函数自己
     * 保证不变，任何内部排列都是不动点，不需要（也无法）在这里复述。
     *
     * 注意 launchpad 与 quick-launchpad 属于同一类：它们是一起被收集、一起
     * 逆序压底的，彼此的相对顺序由收集顺序决定，test_layer 钉住的
     * `launchpad < quick` 就是这么来的。
     */
    int phase = 0; /* 0 launchpad / 1 other / 2 desktop */
    const struct wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link)
    {
        const struct woodland_layer_surface *layer = node->data;
        if (!layer) {
            continue;
        }
        int want;
        if (layer_scope_is_launchpad(layer->scope)) {
            want = 0;
        } else if (layer_scope_is_desktop(layer->scope)) {
            want = 2;
        } else {
            want = 1;
        }
        if (want < phase) {
            return false; /* 类别顺序回退 = 还没整理好 */
        }
        phase = want;
    }
    return true;
}

static void reorder_layer_by_scope(struct wlr_scene_tree *tree)
{
    if (!tree) {
        return;
    }
    if (layer_scope_z_is_settled(tree)) {
        return; /* 稳态：不改顺序，也不做 O(n) 重挂 */
    }

    /* 1. 快照：把命中 desktop / launchpad 的节点按原顺序收集起来 */
    struct wl_array desktop;
    struct wl_array launchpad;
    wl_array_init(&desktop);
    wl_array_init(&launchpad);

    struct wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link)
    {
        struct woodland_layer_surface *layer = node->data;
        if (!layer) {
            continue;
        }
        struct wl_array *bucket = NULL;
        if (layer_scope_is_desktop(layer->scope)) {
            bucket = &desktop;
        } else if (layer_scope_is_launchpad(layer->scope)) {
            bucket = &launchpad;
        }
        if (bucket) {
            struct wlr_scene_node **e = wl_array_add(bucket, sizeof(*e));
            if (e) {
                *e = node;
            }
        }
    }

    /*
     * 2. 先抬 desktop 到顶层（保持收集顺序），再把 launchpad 群压到底层
     *    （逆序压，才能让收集顺序 1..n 在最终链表里仍是 1..n）。
     *    launchpad 与 quick-launchpad 在同一个数组里，所以两者之间的相对
     *    顺序也是收集顺序（test_layer 钉住 launchpad < quick）。
     */
    struct wlr_scene_node **it;
    wl_array_for_each(it, &desktop) {
        wlr_scene_node_raise_to_top(*it);
    }
    for (size_t i = launchpad.size / sizeof(struct wlr_scene_node *); i > 0; i--) {
        struct wlr_scene_node **slot = (struct wlr_scene_node **)launchpad.data +
                                       (i - 1);
        wlr_scene_node_lower_to_bottom(*slot);
    }

    wl_array_release(&desktop);
    wl_array_release(&launchpad);
}

void woodland_layer_apply_scope_z(struct woodland_server *server,
                                  struct woodland_output *output)
{
    (void)server;
    if (!output || !output->wlr_output || !output->wlr_output->enabled) {
        return;
    }
    /*
     * 只动 Background 与 Top 两层：scope 的语义就是"在这两层内部换个位置"，
     * 其余层的节点顺序由 arrange / 客户端自己决定。
     *
     * 幂等性来自 lower_to_bottom / raise_to_top 的相对顺序保持：已经排好的
     * 树再排一次得到同样的顺序，不会反复触发 scene 重排。
     */
    reorder_layer_by_scope(output->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND]);
    reorder_layer_by_scope(output->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP]);
}

void woodland_server_raise_special_trees(struct woodland_server *server, bool above_all)
{
    if (!server) {
        return;
    }
    /*
     * 目标不变量（自下而上）：
     *   ... < popup_tree < snap_mask_tree < privileged_overlay_tree
     *
     * above_all = true：raise_to_top，专用树压过根上的一切。只有锁屏需要——
     * privileged-overlay 的意义就是"锁屏期间仍然可见"。顺序必须是 snap_mask 先、
     * privileged_overlay 后：raise_to_top 总是插到兄弟链表末尾，先抬的反而在下面。
     *
     * above_all = false：只做精确定位，不抬到根末尾。输出热插拔时根上可能有合法的
     * 临时树（切换器、多任务视图、窗口菜单、DnD 图标、输入法候选框），无脑
     * raise_to_top 会让专用树盖住它们；这里只把两棵专用树接回 popup_tree 之上。
     * 没有 popup_tree（单测、早期启动）时没有可依附的锚点，退化为 raise_to_top。
     */
    struct wlr_scene_node *anchor = (!above_all && server->popup_tree) ? &server->popup_tree->node : NULL;
    if (server->snap_mask_tree) {
        if (anchor) {
            wlr_scene_node_place_above(&server->snap_mask_tree->node, anchor);
        } else {
            wlr_scene_node_raise_to_top(&server->snap_mask_tree->node);
        }
        anchor = anchor ? &server->snap_mask_tree->node : NULL;
    }
    if (server->privileged_overlay_tree) {
        if (anchor) {
            wlr_scene_node_place_above(&server->privileged_overlay_tree->node, anchor);
        } else {
            wlr_scene_node_raise_to_top(&server->privileged_overlay_tree->node);
        }
    }
}

void woodland_server_place_xwayland_unmanaged_tree(struct woodland_server *server)
{
    if (!server || !server->scene || !server->xwayland_unmanaged_tree) {
        return;
    }
    struct wlr_scene_node *unmanaged = &server->xwayland_unmanaged_tree->node;
    struct wlr_scene_node *topmost_top = NULL;
    struct wlr_scene_node *lowest_overlay = NULL;

    if (server->outputs.next) {
        struct wlr_scene_node *node;
        wl_list_for_each(node, &server->scene->tree.children, link) {
            struct woodland_output *output;
            wl_list_for_each(output, &server->outputs, link) {
                if (output->layer_tree[2] && node == &output->layer_tree[2]->node) {
                    topmost_top = node;
                }
                if (!lowest_overlay && output->layer_tree[3] &&
                    node == &output->layer_tree[3]->node) {
                    lowest_overlay = node;
                }
            }
        }
    }

    if (topmost_top) {
        wlr_scene_node_place_above(unmanaged, topmost_top);
        struct wlr_scene_node *topmost_overlay = unmanaged;
        bool overlay_moved = false;
        struct woodland_output *output;
        wl_list_for_each(output, &server->outputs, link) {
            if (output->layer_tree[3]) {
                wlr_scene_node_place_above(&output->layer_tree[3]->node, topmost_overlay);
                topmost_overlay = &output->layer_tree[3]->node;
                overlay_moved = true;
            }
        }
        if (overlay_moved && server->popup_tree) {
            wlr_scene_node_place_above(&server->popup_tree->node, topmost_overlay);
            woodland_server_raise_special_trees(server, false);
        }
    } else if (lowest_overlay) {
        wlr_scene_node_place_below(unmanaged, lowest_overlay);
    } else if (server->popup_tree) {
        wlr_scene_node_place_below(unmanaged, &server->popup_tree->node);
    } else if (server->snap_mask_tree) {
        wlr_scene_node_place_below(unmanaged, &server->snap_mask_tree->node);
    }
}

/* ==================== arrange ==================== */

static void sync_layer_surface_popups(struct woodland_layer_surface *surface)
{
    if (!surface || !surface->scene_layer_surface || !surface->scene_layer_surface->tree) {
        return;
    }
    struct woodland_layer_popup *popup;
    wl_list_for_each(popup, &surface->popups, link) {
        if (popup->container) {
            /* container 挂在全局 popup_tree 下，须用全局坐标而非 tree 的相对坐标 */
            int lx = 0, ly = 0;
            wlr_scene_node_coords(&surface->scene_layer_surface->tree->node, &lx, &ly);
            wlr_scene_node_set_position(&popup->container->node, lx, ly);
        }
        /* arrange 改变了 layer 几何/输出盒：reactive popup 重新约束（差量下发） */
        woodland_popup_reconstrain_reactive(popup->xdg_popup);
        woodland_popup_reconstrain_reactive_tree(popup->xdg_popup->base);
    }
}

static void arrange_one_layer(const struct wlr_box *full_area, struct wlr_box *usable_area,
                              struct wlr_scene_tree *tree, bool exclusive)
{
    struct wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link)
    {
        struct woodland_layer_surface *surface = node->data;
        struct wlr_scene_layer_surface_v1 *scene = surface->scene_layer_surface;
        if (!scene->layer_surface->initialized) {
            continue;
        }
        if (!!scene->layer_surface->current.exclusive_zone != exclusive) {
            continue;
        }
        wlr_scene_layer_surface_v1_configure(scene, full_area, usable_area);
        sync_layer_surface_popups(surface);
    }
}

void woodland_layer_arrange(struct woodland_server *server, struct woodland_output *output)
{
    struct woodland_server *srv = server ? server : output->server;
    struct wlr_box full_area = {0};
    wlr_output_effective_resolution(output->wlr_output, &full_area.width, &full_area.height);
    struct wlr_box usable_area = full_area;

    /*
     * layer tree 位置先同步到输出在 layout 中的坐标：arrange 遍用的是
     * 输出局部 full_area，与 tree 全局位置无关；但 popup 的 reactive
     * 重新约束经 wlr_scene_node_coords 读全局坐标，必须在位置同步之后
     * 执行，否则输出纯位移时会把旧面板原点与新 layout 盒混算。
     * 坐标取自 output_layout 而非 scene_output：layout change 信号的
     * 监听顺序不保证 scene 已更新 scene_output 位置。
     */
    struct wlr_box layout_box = {0};
    if (srv->output_layout) {
        wlr_output_layout_get_box(srv->output_layout, output->wlr_output, &layout_box);
    }
    for (int i = 0; i < 4; i++) {
        wlr_scene_node_set_position(&output->layer_tree[i]->node, layout_box.x, layout_box.y);
    }

    /* 先 exclusive（overlay → background），再非 exclusive（background → overlay） */
    for (int i = 3; i >= 0; i--) {
        arrange_one_layer(&full_area, &usable_area, output->layer_tree[i], true);
    }
    for (int i = 0; i < 4; i++) {
        arrange_one_layer(&full_area, &usable_area, output->layer_tree[i], false);
    }

    /*
     * 层内 z 序在 arrange 之后收敛：arrange 只改几何，不改兄弟顺序，但新
     * surface 是"最后一个子节点"，它会把 launchpad 之下的约定打破（新 dock
     * map 之后盖住 launchpad）。放在这里而不是只放 map/unmap，是为了让
     * "任何一次重排几何"都顺带把顺序收敛回来。
     */
    woodland_layer_apply_scope_z(srv, output);

    struct wlr_box old_usable = output->usable_area;
    bool was_valid = output->usable_area_valid;
    output->usable_area = usable_area;
    output->usable_area_valid = true;

    bool area_changed = !was_valid || old_usable.x != usable_area.x ||
                        old_usable.y != usable_area.y ||
                        old_usable.width != usable_area.width ||
                        old_usable.height != usable_area.height;
    if (area_changed) {
        woodland_shell_handle_output_workarea_change(srv, output);
    }
}

void woodland_layer_update_top_layer_visibility(struct woodland_server *server)
{
    if (!server || !server->outputs.next) {
        return;
    }

    uint32_t top = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
    struct woodland_output *output;

    /* 先启用所有有效输出的 TOP layer */
    wl_list_for_each(output, &server->outputs, link) {
        if (!output->wlr_output || !output->wlr_output->enabled || !output->layer_tree[top]) {
            continue;
        }
        wlr_scene_node_set_enabled(&output->layer_tree[top]->node, true);
    }

    if (!server->views.next) {
        return;
    }

    /*
     * 沿 Z 序链表从顶到底遍历（server->views 表头为最顶层）：
     * 若遇到当前工作区的可见全屏窗口，且该输出在更上层未被其他窗口覆盖，
     * 则将该输出对应的 TOP layer 隐藏（对齐 labwc desktop_update_top_layer_visibility）。
     */
    size_t num_outputs = wl_list_length(&server->outputs);
    if (num_outputs == 0) {
        return;
    }

    struct woodland_output **covered = calloc(num_outputs, sizeof(*covered));
    size_t num_covered = 0;

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (!view->mapped || woodland_view_is_minimized(view) || view->override_redirect) {
            continue;
        }
        if (!woodland_workspace_is_active(view->workspace)) {
            continue;
        }

        wl_list_for_each(output, &server->outputs, link) {
            if (!output->wlr_output || !output->wlr_output->enabled) {
                continue;
            }
            if (!woodland_view_on_output(view, output->wlr_output)) {
                continue;
            }

            bool already_covered = false;
            for (size_t i = 0; i < num_covered; i++) {
                if (covered[i] == output) {
                    already_covered = true;
                    break;
                }
            }

            if (woodland_view_is_fullscreen(view) && !already_covered) {
                if (output->layer_tree[top]) {
                    wlr_scene_node_set_enabled(&output->layer_tree[top]->node, false);
                }
            }

            if (!already_covered && num_covered < num_outputs) {
                covered[num_covered++] = output;
            }
        }
    }
    free(covered);
}

/* ==================== 焦点（任务 3 完整实现，本任务先提供供 commit 调用） ==================== */

static bool focused_layer_has_exclusive_interactivity(struct woodland_server *server)
{
    if (!server || !server->focused_layer) {
        return false;
    }
    return server->focused_layer->current.keyboard_interactive ==
           ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE;
}

static bool has_precedence(struct woodland_server *server,
                           enum zwlr_layer_shell_v1_layer layer)
{
    if (!server || !server->focused_layer) {
        return true;
    }
    if (!focused_layer_has_exclusive_interactivity(server)) {
        return true;
    }
    if (layer >= server->focused_layer->current.layer) {
        return true;
    }
    return false;
}

static void seat_set_focus_layer(struct woodland_server *server,
                                 struct wlr_layer_surface_v1 *layer_surface)
{
    if (!layer_surface) {
        server->focused_layer = NULL;
        woodland_focus_fallback(server);
        return;
    }
    server->focused_layer = layer_surface;
    /*
     * active_group 的语义是"键盘焦点所在输出的工作区组"。layer 可以在第二
     * 输出上拿焦点（点击、map 时的 on-demand），此时必须把记账切过去，
     * 否则工作区动作 / get_tree / show-desktop 仍指向旧输出。
     * 只同步记账，不切工作区树：layer 浮在所有工作区之上。
     */
    if (layer_surface->output) {
        struct woodland_output *output = layer_surface->output->data;
        woodland_workspace_set_focus_output(server, output);
    }
    woodland_focus_yield_to_layer(server);
    woodland_seat_focus_surface(server, layer_surface->surface);
}

static void try_to_focus_next_layer_or_toplevel(struct woodland_server *server)
{
    if (!server || woodland_session_lock_is_locked(server)) {
        return;
    }

    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (!output->wlr_output || !output->wlr_output->enabled) {
            continue;
        }
        for (int i = (int)ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY;
             i >= (int)ZWLR_LAYER_SHELL_V1_LAYER_TOP; i--) {
            struct wlr_scene_tree *tree = output->layer_tree[i];
            if (!tree) {
                continue;
            }
            struct wlr_scene_node *node;
            wl_list_for_each_reverse(node, &tree->children, link) {
                struct woodland_layer_surface *layer = node->data;
                if (!layer || !layer->scene_layer_surface) {
                    continue;
                }
                struct wlr_layer_surface_v1 *ls = layer->scene_layer_surface->layer_surface;
                if (!ls || !ls->surface || !ls->surface->mapped) {
                    continue;
                }
                if (ls->current.keyboard_interactive ==
                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
                    seat_set_focus_layer(server, ls);
                    return;
                }
            }
        }
    }

    if (server->focused_layer) {
        seat_set_focus_layer(server, NULL);
    } else {
        woodland_focus_fallback(server);
    }
}

void woodland_layer_try_focus(struct woodland_server *server,
                              struct wlr_layer_surface_v1 *layer_surface)
{
    if (!server || woodland_session_lock_is_locked(server)) {
        return;
    }

    enum zwlr_layer_surface_v1_keyboard_interactivity interactivity =
        layer_surface->current.keyboard_interactive;

    switch (interactivity) {
    case ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE:
        if (has_precedence(server, layer_surface->current.layer)) {
            seat_set_focus_layer(server, layer_surface);
        }
        break;
    case ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND:
        if (!focused_layer_has_exclusive_interactivity(server)) {
            seat_set_focus_layer(server, layer_surface);
        }
        break;
    case ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE:
        if (server->focused_layer == layer_surface) {
            try_to_focus_next_layer_or_toplevel(server);
        }
        break;
    }
}

struct wlr_layer_surface_v1 *woodland_layer_surface_at(struct woodland_server *server, double lx,
                                                       double ly, struct wlr_surface **surface,
                                                       double *sx, double *sy)
{
    struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
    if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER) {
        return NULL;
    }
    struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
    struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);
    if (!scene_surface) {
        return NULL;
    }
    *surface = scene_surface->surface;
    struct wlr_surface *root = woodland_surface_get_root_surface(scene_surface->surface);
    return wlr_layer_surface_v1_try_from_wlr_surface(root);
}

/*
 * surface → layer surface 对象。背景模糊要按 surface 找"该把 blur 节点挂在
 * 哪棵树上"，顶层窗口走 view，其余能挂的只有 layer surface。
 * 对象在 handle_node_destroy 里会先清 layer_surface->data，所以这里拿到
 * 非 NULL 就说明 scene 树还活着。
 */
struct woodland_layer_surface *woodland_layer_surface_from_wlr_surface(
    struct wlr_surface *surface)
{
    struct wlr_layer_surface_v1 *layer_surface =
        wlr_layer_surface_v1_try_from_wlr_surface(surface);
    if (!layer_surface) {
        return NULL;
    }
    return layer_surface->data;
}

/* ==================== layer surface 事件 ==================== */

static void handle_map(struct wl_listener *listener, void *data)
{
    struct woodland_layer_surface *layer = wl_container_of(listener, layer, map);
    layer->mapped = true;
    struct wlr_layer_surface_v1 *layer_surface = layer->layer_surface;
    if (layer_surface->output) {
        struct woodland_output *output = layer_surface->output->data;
        woodland_layer_arrange(layer->server, output);
        /* 本次 map 的 surface 是最后插入的子节点，需要按 scope 重新归位 */
        woodland_layer_apply_scope_z(layer->server, output);
        if (layer->scope != WOODLAND_LAYER_SCOPE_NONE) {
            /* layer surface 没有稳定 id，obj 传 0；detail 里带上 namespace */
            woodland_trace_add("scope", 0, "map scope=%d ns=%s", layer->scope,
                               layer_surface->namespace ? layer_surface->namespace : "(null)");
        }
        /*
         * 独占交互，或处于 top/overlay 层的 on_demand 交互在 map 时尝试获取焦点。
         * 位于 bottom/background 层的 on_demand（如桌面或面板组件重启）禁止偷取键盘焦点。
         */
        if (layer_surface->current.keyboard_interactive ==
                ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE ||
            (layer_surface->current.keyboard_interactive ==
                 ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
             layer_surface->current.layer >= ZWLR_LAYER_SHELL_V1_LAYER_TOP)) {
            woodland_layer_try_focus(layer->server, layer_surface);
        }
    }
    if (layer_surface->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) {
        woodland_effect_mark_blur_dirty(layer->server);
    }
    (void)data;
}

static void handle_unmap(struct wl_listener *listener, void *data)
{
    struct woodland_layer_surface *layer = wl_container_of(listener, layer, unmap);
    layer->mapped = false;
    struct wlr_layer_surface_v1 *layer_surface = layer->layer_surface;
    if (layer_surface->output) {
        struct woodland_output *output = layer_surface->output->data;
        woodland_layer_arrange(layer->server, output);
    }
    if (layer->server && layer->server->focused_layer == layer_surface) {
        try_to_focus_next_layer_or_toplevel(layer->server);
    }
    if (layer_surface->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) {
        woodland_effect_mark_blur_dirty(layer->server);
    }
    (void)data;
}

void woodland_layer_handle_surface_commit(struct woodland_layer_surface *layer)
{
    if (!layer || !layer->layer_surface) {
        return;
    }
    struct wlr_layer_surface_v1 *layer_surface = layer->layer_surface;
    struct wlr_output *wlr_output = layer_surface->output;
    if (!wlr_output) {
        return;
    }
    struct woodland_output *output = wlr_output->data;
    uint32_t committed = layer_surface->current.committed;

    /* 处理 layer 变化：reparent 到新 layer tree */
    if (committed & WLR_LAYER_SURFACE_V1_STATE_LAYER) {
        wlr_scene_node_reparent(&layer->scene_layer_surface->tree->node,
                                output->layer_tree[layer_surface->current.layer]);
    }
    /* 处理 keyboard interactivity 变化 */
    if (committed & WLR_LAYER_SURFACE_V1_STATE_KEYBOARD_INTERACTIVITY) {
        if (layer_surface->current.keyboard_interactive ==
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_ON_DEMAND &&
            output->server->focused_layer == layer_surface) {
            /* 从 EXCLUSIVE 降级到 ON_DEMAND 时释放独占焦点 */
            try_to_focus_next_layer_or_toplevel(output->server);
        } else {
            woodland_layer_try_focus(output->server, layer_surface);
        }
    }

    bool arranged = false;
    if (committed || layer->mapped != layer_surface->surface->mapped) {
        layer->mapped = layer_surface->surface->mapped;
        woodland_layer_arrange(output->server, output);
        arranged = true;
    }
    /* buffer-only resize（无 layer-shell 状态变化）不触发 arrange，但已提交
     * 表面尺寸是 popup 贴附判定的父几何：尺寸变了须重新约束 reactive popup */
    int32_t surf_w = layer_surface->surface->current.width;
    int32_t surf_h = layer_surface->surface->current.height;
    if ((surf_w != layer->committed_width || surf_h != layer->committed_height) &&
        layer_surface->surface->mapped && !arranged) {
        sync_layer_surface_popups(layer);
    }
    layer->committed_width = surf_w;
    layer->committed_height = surf_h;
    if (layer_surface->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) {
        woodland_effect_mark_blur_dirty(output->server);
    }
    woodland_effect_layer_update(layer);
}

static void handle_surface_commit(struct wl_listener *listener, void *data)
{
    struct woodland_layer_surface *layer = wl_container_of(listener, layer, surface_commit);
    woodland_layer_handle_surface_commit(layer);
    (void)data;
}

static void handle_node_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_layer_surface *layer = wl_container_of(listener, layer, node_destroy);
    struct woodland_server *server = layer->server;

    /* 断开所有关联 popup 对 layer 的引用 */
    struct woodland_layer_popup *popup, *tmp_popup;
    wl_list_for_each_safe(popup, tmp_popup, &layer->popups, link) {
        popup->layer = NULL;
        wl_list_remove(&popup->link);
        wl_list_init(&popup->link);
    }

    /* 若持有键盘焦点，先把指针清掉再回退给 toplevel：
     * layer 被销毁会带走键盘焦点，不回退的话输入会直接丢失 */
    if (server->focused_layer == layer->layer_surface) {
        server->focused_layer = NULL;
        try_to_focus_next_layer_or_toplevel(server);
    }
    /* wlroots 可能已释放 scene_layer_surface，置 NULL 防误用 */
    layer->scene_layer_surface = NULL;
    if (layer->layer_surface) {
        layer->layer_surface->data = NULL;
    }
    wl_list_remove(&layer->map.link);
    wl_list_remove(&layer->unmap.link);
    wl_list_remove(&layer->surface_commit.link);
    wl_list_remove(&layer->output_destroy.link);
    wl_list_remove(&layer->node_destroy.link);
    wl_list_remove(&layer->new_popup.link);
    free(layer);
    (void)data;
}

static void handle_output_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_layer_surface *layer = wl_container_of(listener, layer, output_destroy);
    layer->layer_surface->output = NULL;
    wlr_layer_surface_v1_destroy(layer->layer_surface);
    (void)data;
}

/* ==================== popup ==================== */

static void handle_popup_commit(struct wl_listener *listener, void *data)
{
    struct woodland_layer_popup *popup = wl_container_of(listener, popup, commit);
    if (popup->xdg_popup->base->initial_commit) {
        woodland_popup_unconstrain(popup->xdg_popup);

        /* 客户端请求 grab 时（如面板应用菜单）赋予键盘焦点 */
        struct woodland_server *server = popup->layer ? popup->layer->server : NULL;
        struct wlr_seat *seat = server ? server->seat : NULL;
        bool requesting_grab = !!popup->xdg_popup->seat;
        if (requesting_grab && seat && !woodland_session_lock_is_locked(server)) {
            if (seat->keyboard_state.focused_surface == popup->xdg_popup->parent) {
                popup->parent_was_focused = true;
            }
            woodland_seat_focus_surface(server, popup->xdg_popup->base->surface);
        }
    }
    /* 本 popup 几何生效后，嵌套子 popup 的根坐标随之变化，reactive 的要重约束 */
    struct wlr_box geometry = popup->xdg_popup->current.geometry;
    if (!popup->geometry_valid || !wlr_box_equal(&geometry, &popup->last_geometry)) {
        popup->last_geometry = geometry;
        popup->geometry_valid = true;
        woodland_popup_reconstrain_reactive_tree(popup->xdg_popup->base);
    }
    woodland_effect_popup_update(popup->xdg_popup);
    (void)data;
}

static void handle_popup_reposition(struct wl_listener *listener, void *data)
{
    struct woodland_layer_popup *popup = wl_container_of(listener, popup, reposition);
    woodland_popup_unconstrain(popup->xdg_popup);
    (void)data;
}

static void handle_popup_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_layer_popup *popup = wl_container_of(listener, popup, destroy);
    struct woodland_server *server = popup->layer ? popup->layer->server : NULL;
    struct wlr_seat *seat = server ? server->seat : NULL;

    if (seat && seat->keyboard_state.focused_surface == popup->xdg_popup->base->surface) {
        if (popup->parent_was_focused && popup->xdg_popup->parent) {
            woodland_seat_focus_surface(server, popup->xdg_popup->parent);
        } else if (server) {
            woodland_focus_fallback(server);
        }
    }

    if (popup->container) {
        wlr_scene_node_destroy(&popup->container->node);
        popup->container = NULL;
    }

    wl_list_remove(&popup->link);
    wl_list_remove(&popup->commit.link);
    wl_list_remove(&popup->reposition.link);
    wl_list_remove(&popup->destroy.link);
    free(popup);
    (void)data;
}

static void handle_new_popup(struct wl_listener *listener, void *data)
{
    struct woodland_layer_surface *layer = wl_container_of(listener, layer, new_popup);
    struct wlr_xdg_popup *xdg_popup = data;

    struct woodland_layer_popup *popup = calloc(1, sizeof(*popup));
    if (!popup) {
        wlr_log(WLR_ERROR, "failed to allocate layer popup");
        return;
    }
    wl_list_init(&popup->link);
    popup->layer = layer;
    popup->xdg_popup = xdg_popup;

    struct wlr_scene_tree *parent_tree = NULL;

    /*
     * 所有 layer surface（background/bottom/top/overlay）的 popup 统一提升到
     * server->popup_tree（位于全部 layer-shell 图层之上），并在其下创建容器节点
     * 对齐父 layer surface 在全局布局中的坐标。
     */
    if (layer->server && layer->server->popup_tree &&
        layer->scene_layer_surface && layer->scene_layer_surface->tree) {
        popup->container = wlr_scene_tree_create(layer->server->popup_tree);
        if (popup->container) {
            int lx = 0, ly = 0;
            wlr_scene_node_coords(&layer->scene_layer_surface->tree->node, &lx, &ly);
            wlr_scene_node_set_position(&popup->container->node, lx, ly);
            parent_tree = popup->container;
        }
    }

    if (!parent_tree) {
        parent_tree = layer->scene_layer_surface->tree;
    }

    popup->scene_tree = wlr_scene_xdg_surface_create(parent_tree, xdg_popup->base);
    if (!popup->scene_tree) {
        if (popup->container) {
            wlr_scene_node_destroy(&popup->container->node);
        }
        free(popup);
        return;
    }
    /* 和 shell.c 里 toplevel/popup 一致：base->data 存这个 xdg surface 自己的
     * 场景树。嵌套 popup（父是 popup）走 shell.c 的 server_new_xdg_popup，
     * 靠读父 popup 的 base->data 找到挂载点；这里不设会留下 NULL 导致断言崩溃 */
    xdg_popup->base->data = popup->scene_tree;
    wl_list_insert(&layer->popups, &popup->link);

    woodland_listener_connect(&popup->commit, &xdg_popup->base->surface->events.commit,
                              handle_popup_commit, "layer.commit");
    woodland_listener_connect(&popup->reposition, &xdg_popup->events.reposition,
                              handle_popup_reposition, "layer.reposition");
    woodland_listener_connect(&popup->destroy, &xdg_popup->events.destroy, handle_popup_destroy,
                              "layer.destroy");
}

/* ==================== new_surface ==================== */

static void handle_new_layer_surface(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, new_layer_surface);
    struct wlr_layer_surface_v1 *layer_surface = data;

    /* 无输出时分配第一个输出 */
    if (!layer_surface->output) {
        struct woodland_output *wo;
        wl_list_for_each(wo, &server->outputs, link)
        {
            layer_surface->output = wo->wlr_output;
            break;
        }
        if (!layer_surface->output) {
            wlr_log(WLR_ERROR, "no output available for layer surface");
            wlr_layer_surface_v1_destroy(layer_surface);
            return;
        }
    }

    struct woodland_layer_surface *layer = calloc(1, sizeof(*layer));
    if (!layer) {
        wlr_log(WLR_ERROR, "failed to allocate layer surface");
        return;
    }
    layer->layer_surface = layer_surface;
    layer->server = server;
    /*
     * namespace 在 get_layer_surface 时就固定，协议上没有"改 namespace"的
     * 请求，所以解析一次写进 layer->scope 即可，不需要 commit listener。
     */
    layer->scope = woodland_layer_scope_from_namespace(layer_surface->namespace);
    layer_surface->data = layer;
    wl_list_init(&layer->popups);

    struct woodland_output *output = layer_surface->output->data;
    struct wlr_scene_tree *selected_layer = output->layer_tree[layer_surface->current.layer];

    layer->scene_layer_surface = wlr_scene_layer_surface_v1_create(selected_layer, layer_surface);
    if (!layer->scene_layer_surface) {
        wlr_log(WLR_ERROR, "failed to create scene layer surface");
        free(layer);
        return;
    }
    /* node data 存 layer surface，供 arrange_one_layer 反查 */
    layer->scene_layer_surface->tree->node.data = layer;

    woodland_listener_connect(&layer->surface_commit, &layer_surface->surface->events.commit,
                              handle_surface_commit, "layer.commit");
    woodland_listener_connect(&layer->map, &layer_surface->surface->events.map, handle_map,
                              "layer.map");
    woodland_listener_connect(&layer->unmap, &layer_surface->surface->events.unmap, handle_unmap,
                              "layer.unmap");
    woodland_listener_connect(&layer->new_popup, &layer_surface->events.new_popup, handle_new_popup,
                              "layer.new_popup");
    woodland_listener_connect(&layer->output_destroy, &layer_surface->output->events.destroy,
                              handle_output_destroy, "layer.destroy");
    woodland_listener_connect(&layer->node_destroy,
                              &layer->scene_layer_surface->tree->node.events.destroy,
                              handle_node_destroy, "layer.destroy");
}

/* ==================== init/finish ==================== */

bool woodland_layer_init(struct woodland_server *server)
{
    server->layer_shell = wlr_layer_shell_v1_create(server->display, WOODLAND_LAYER_SHELL_VERSION);
    if (!server->layer_shell) {
        wlr_log(WLR_ERROR, "failed to create layer shell");
        return false;
    }

    woodland_listener_connect(&server->new_layer_surface, &server->layer_shell->events.new_surface,
                              handle_new_layer_surface, "layer.new_surface");
    return true;
}

void woodland_layer_finish(struct woodland_server *server)
{
    if (server->layer_shell) {
        wl_list_remove(&server->new_layer_surface.link);
    }
    /* manager 随 display 销毁，不单独 destroy；此处仅置空 */
    server->layer_shell = NULL;
    server->focused_layer = NULL;
}
