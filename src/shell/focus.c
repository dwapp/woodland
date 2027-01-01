// SPDX-License-Identifier: GPL-2.0-only
/*
 * 焦点管理：统一聚焦入口、焦点回退、z 序循环、layer 让位、模态对话框接管。
 *
 * 模型对齐 labwc：
 *   - server->views 是 z 序链表（最上在前），聚焦时 raise 到表头；
 *   - 焦点回退 = 取 z 序最上的可聚焦视图（labwc desktop_focus_topmost_view）；
 *   - 焦点循环沿 z 序前进/后退（labwc cycle 的简化版，不做 OSD 预览）。
 * 把"z 序"和"焦点"放在同一条链表上是有意为之：两者在平铺/层叠桌面里
 * 本来就强相关，分开维护反而要处理两份顺序不同步的问题。
 */
#include "config.h"

#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include "scene.h"
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_dialog_v1.h>
#include <wlr/util/log.h>
#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "cursor.h"
#include "focus.h"
#include "layer.h"
#include "layout.h"
#include "multitask_view.h"
#include "selfcheck.h"
#include "session_lock.h"
#include "trace.h"
#include "view.h"
#include "view_fade.h"
#include "woodland.h"
#include "workspace.h"

/* 父链/子链遍历的深度上限：防御环状 parent 关系导致死循环 */
#define FOCUS_CHAIN_MAX 8
/* 循环切换的候选上限 */
#define FOCUS_CYCLE_MAX 64

/* ==================== 基础判断 ==================== */

enum woodland_view_wants_focus woodland_view_wants_focus(const struct woodland_view *view)
{
    if (!view) {
        return WOODLAND_VIEW_WANTS_FOCUS_NEVER;
    }
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND && view->xwayland_surface) {
        if (!view->xwayland_surface->xwm) {
            return WOODLAND_VIEW_WANTS_FOCUS_ALWAYS;
        }
        switch (wlr_xwayland_surface_icccm_input_model(view->xwayland_surface)) {
        case WLR_ICCCM_INPUT_MODEL_PASSIVE:
        case WLR_ICCCM_INPUT_MODEL_LOCAL:
            return WOODLAND_VIEW_WANTS_FOCUS_ALWAYS;
        case WLR_ICCCM_INPUT_MODEL_GLOBAL:
            if (view->xwayland_surface->window_type_len == 0 ||
                wlr_xwayland_surface_has_window_type(view->xwayland_surface,
                                                     WLR_XWAYLAND_NET_WM_WINDOW_TYPE_NORMAL) ||
                wlr_xwayland_surface_has_window_type(view->xwayland_surface,
                                                     WLR_XWAYLAND_NET_WM_WINDOW_TYPE_DIALOG)) {
                return WOODLAND_VIEW_WANTS_FOCUS_LIKELY;
            }
            return WOODLAND_VIEW_WANTS_FOCUS_UNLIKELY;
        case WLR_ICCCM_INPUT_MODEL_NONE:
            return WOODLAND_VIEW_WANTS_FOCUS_NEVER;
        }
    }
#endif
    return WOODLAND_VIEW_WANTS_FOCUS_ALWAYS;
}

/*
 * 可聚焦判定的唯一实现。ignore_minimized=true 时只放宽最小化这一条，
 * 给 woodland_view_restorable() 用（"恢复之后能不能聚焦"）。
 */
static bool view_focusable_ex(const struct woodland_view *view, bool ignore_minimized)
{
    if (!view || !view->server || view->destroying) {
        return false;
    }
    if (view->dde_shell.active && !view->dde_shell.accept_keyboard_focus) {
        return false;
    }
    /*
     * tag 特判窗口不接受键盘焦点：这些是壳体的一部分（贴边遮罩、输入法候选
     * 面板、特权覆盖层），焦点落上去会让用户"键盘失灵"却看不出原因。
     * privileged-overlay 尤其如此——它只是渲染在锁屏之上，锁屏的焦点早退
     * （woodland_focus_view / woodland_seat_focus_surface）仍然照常生效。
     */
    if (view->tag_kind == WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY ||
        view->tag_kind == WOODLAND_VIEW_TAG_SNAP_MASK ||
        view->tag_kind == WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL) {
        return false;
    }
    if (!view->mapped || (!ignore_minimized && woodland_view_is_minimized(view)) ||
        view->override_redirect || !woodland_workspace_is_active(view->workspace)) {
        return false;
    }
    enum woodland_view_wants_focus wants = woodland_view_wants_focus(view);
    return wants == WOODLAND_VIEW_WANTS_FOCUS_ALWAYS ||
           wants == WOODLAND_VIEW_WANTS_FOCUS_LIKELY;
}

bool woodland_view_focusable(const struct woodland_view *view)
{
    return view_focusable_ex(view, false);
}

bool woodland_view_restorable(const struct woodland_view *view)
{
    return view_focusable_ex(view, true);
}

void woodland_seat_focus_surface(struct woodland_server *server, struct wlr_surface *surface)
{
    if (!server || !server->seat || woodland_session_lock_is_locked(server)) {
        return;
    }
    if (!surface) {
        wlr_seat_keyboard_notify_clear_focus(server->seat);
        return;
    }
    struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
    /* 诊断：点击后键盘焦点没跟过去（recorded vs keyboard 分叉）。记录
     * enter 前后 seat 的 focused_surface 与 grab 状态，判断是被 grab 拦截
     * 还是键盘设备为 NULL。 */
    struct wlr_surface *before = server->seat->keyboard_state.focused_surface;
    bool has_grab = wlr_seat_keyboard_has_grab(server->seat);
    wlr_log(WLR_DEBUG, "[focus-diag] seat_focus_surface keyboard=%p grab=%d before=%p target=%p",
            (void *)keyboard, has_grab ? 1 : 0, (void *)before, (void *)surface);
    if (keyboard != NULL) {
        /*
         * 过滤掉 press 已被合成器吞掉、但物理上仍按着的键（如按住 Tab 期间松开
         * Alt 或按 Enter 触发切换焦点）：新焦点窗口没收过它们的 press，稍后它们
         * 的 release 也会被 seat 层按 vt_swallowed_keys 吞掉，不能写进 enter 的
         * 已按下键数组里，否则新窗口会以为那颗键一直按着。
         */
        uint32_t filtered[WLR_KEYBOARD_KEYS_CAP];
        size_t nfiltered = 0;
        for (size_t i = 0; i < keyboard->num_keycodes && nfiltered < WLR_KEYBOARD_KEYS_CAP; i++) {
            uint32_t kc = keyboard->keycodes[i];
            if (kc < sizeof(server->vt_swallowed_keys) * 8 &&
                (server->vt_swallowed_keys[kc / 8] & (uint8_t)(1u << (kc % 8))) != 0) {
                continue;
            }
            filtered[nfiltered++] = kc;
        }
        wlr_seat_keyboard_notify_enter(server->seat, surface, filtered,
                                       nfiltered, &keyboard->modifiers);
    } else {
        /*
         * 键盘设备暂时不存在（如物理键盘被拔出 / libinput 设备重置）。wlroots
         * 在键盘移除时故意保留 focused_surface，等键盘重建时重发 enter（见
         * wlr_seat.c 里 wlr_seat_set_capabilities 的注释）。合成器不能因为
         * 暂时没有键盘就把 enter 吞掉：那会让 focused_surface 永远残留在旧
         * 窗口上，recorded 焦点与键盘焦点就此分叉。
         *
         * 用 wlr_seat_keyboard_enter（绕过 grab）而不是 notify_enter：键盘都
         * 没了，xdg_popup 的键盘 grab 更不该拦截；且没有键盘就没有“当前按着
         * 的键”可报告，传空键表与空 modifiers（session_lock.c 里
         * focus_lock_surface 也是同样的调用形态）。
         *
         * surface->resource 为 NULL 时跳过：那不是真实客户端创建的 surface
         * （仅单测的栈上 fake surface），没有 resource 可发 enter，硬推进会
         * 在 wl_resource_get_client 里解引用 NULL。
         */
        if (surface->resource != NULL) {
            wlr_seat_keyboard_enter(server->seat, surface, NULL, 0, NULL);
        }
    }
    struct wlr_surface *after = server->seat->keyboard_state.focused_surface;
    wlr_log(WLR_DEBUG, "[focus-diag] seat_focus_surface after=%p (target=%p)",
            (void *)after, (void *)surface);
}

struct woodland_view *woodland_focus_current(struct woodland_server *server)
{
    if (!server) {
        return NULL;
    }
    /* 显式记录的焦点优先：没有键盘设备时 focused_surface 恒为 NULL，
     * 只靠它反查会丢掉"谁是焦点"这个状态 */
    if (server->focused_view && woodland_view_focusable(server->focused_view)) {
        return server->focused_view;
    }
    if (!server->seat) {
        return NULL;
    }
    return woodland_view_from_surface(server->seat->keyboard_state.focused_surface);
}

/*
 * 取"已记录的焦点视图"，即使它当前已经不可聚焦。
 *
 * 典型场景：工作区切换已经改了 active_workspace，旧焦点视图因为不在
 * 新工作区而 focusable 为假；headless 下又没有键盘设备，反查不到任何
 * surface，woodland_focus_current() 于是返回 NULL。这时候如果按它来清
 * 焦点，旧视图的 activated / SSD / foreign-toplevel 就永远留在激活态，
 * 下一次聚焦会同时出现两个激活窗口。
 *
 * 清外观要看"我们记着谁"，不是"谁现在还能聚焦"。
 */
static struct woodland_view *focus_recorded(struct woodland_server *server)
{
    struct woodland_view *view = woodland_focus_current(server);
    if (!view) {
        view = server->focused_view;
    }
    return view;
}

/*
 * 让一个视图进入"激活"外观：由 view_state.c 的 woodland_view_set_activated()
 * 统一向客户端、SSD 激活色、foreign-toplevel 句柄与 view_changed 投影。
 */
static void view_set_focused_look(struct woodland_view *view, bool focused)
{
    woodland_view_set_activated(view, focused);
}

/* ==================== 模态对话框 ==================== */

static bool view_is_modal(const struct woodland_view *view)
{
    if (view->type == WOODLAND_VIEW_XDG && view->xdg_toplevel &&
        view->xdg_toplevel->base && view->xdg_toplevel->base->surface) {
        /* xdg-dialog-v1：GTK4/Qt 的模态对话框走这个扩展 */
        struct wlr_xdg_dialog_v1 *dialog =
            wlr_xdg_dialog_v1_try_from_wlr_xdg_toplevel(view->xdg_toplevel);
        return dialog != NULL && dialog->modal;
    }
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND && view->xwayland_surface) {
        return view->xwayland_surface->modal;
    }
#endif
    return false;
}

static struct woodland_view *focus_modal_dialog_ex(struct woodland_view *view,
                                                   bool include_minimized)
{
    if (!view || !view->server) {
        return view;
    }
    if (view_is_modal(view)) {
        return view;
    }

    /* 找到 transient 树的根：模态关系是同组窗口之间的 */
    struct woodland_view *root = view;
    for (int i = 0; i < FOCUS_CHAIN_MAX && root->parent; i++) {
        root = root->parent;
    }

    /*
     * 在 z 序里找 root 的子孙中第一个模态窗口（表头最上，先命中即最上层）。
     * 这样点父窗口任意位置，焦点都会落到它当前打开的模态对话框上。
     * 普通聚焦跳过已最小化的模态窗口（避免最小化对话框后焦点回退又把它弹回来），
     * 强制激活时则穿透最小化找到模态窗口一并恢复。
     */
    struct woodland_view *it;
    wl_list_for_each(it, &view->server->views, link)
    {
        if (it->destroying || !it->mapped ||
            (!include_minimized && woodland_view_is_minimized(it)) || !it->parent) {
            continue;
        }
        struct woodland_view *p = it->parent;
        for (int d = 0; d < FOCUS_CHAIN_MAX && p; d++) {
            if (p == root) {
                if (view_is_modal(it)) {
                    return it;
                }
                break;
            }
            p = p->parent;
        }
    }
    return view;
}

struct woodland_view *woodland_focus_modal_dialog(struct woodland_view *view)
{
    return focus_modal_dialog_ex(view, false);
}

/* ==================== 聚焦入口 ==================== */

static bool view_is_descendant_of(const struct woodland_view *view,
                                  const struct woodland_view *ancestor)
{
    if (!view || !ancestor) {
        return false;
    }
    const struct woodland_view *p = view->parent;
    for (int i = 0; i < FOCUS_CHAIN_MAX && p; i++) {
        if (p == ancestor) {
            return true;
        }
        p = p->parent;
    }
    return false;
}

static enum woodland_view_layer view_own_layer(const struct woodland_view *view)
{
    if (!view) {
        return WOODLAND_VIEW_LAYER_NORMAL;
    }
    /*
     * tag 分类优先于 dde-shell role 与 always_on_top：tag 是客户端自报的
     * "我是覆盖层/遮罩/候选面板"，比"置顶"这类用户态更强。数值上
     * SNAP_MASK / PRIVILEGED_OVERLAY 也大于 OVERLAY，所以既有所有
     * "层级比较"都自动把这两类当作最高层，不需要额外分支。
     *
     * im-candidate-panel 不在这里：它搬进 popup_tree（见 sync_special_state），
     * 靠场景树位置就能压过所有普通窗口，层级仍按普通窗口算。
     */
    switch (view->tag_kind) {
    case WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY:
        return WOODLAND_VIEW_LAYER_PRIVILEGED_OVERLAY;
    case WOODLAND_VIEW_TAG_SNAP_MASK:
        return WOODLAND_VIEW_LAYER_SNAP_MASK;
    case WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL:
        break; /* 交给下面普通判定：它在 popup_tree 里，z 序已由树保证 */
    case WOODLAND_VIEW_TAG_NONE:
        break;
    }
    if (view->dde_shell.active) {
        if (view->dde_shell.role == WOODLAND_DDE_SHELL_ROLE_OVERLAY) {
            return WOODLAND_VIEW_LAYER_OVERLAY;
        }
        if (view->dde_shell.role == WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP) {
            return WOODLAND_VIEW_LAYER_ALWAYS_ON_TOP;
        }
        return WOODLAND_VIEW_LAYER_NORMAL;
    }
    if (view->always_on_top) {
        return WOODLAND_VIEW_LAYER_ALWAYS_ON_TOP;
    }
    return WOODLAND_VIEW_LAYER_NORMAL;
}

enum woodland_view_layer woodland_view_get_layer(const struct woodland_view *view)
{
    /*
     * 下面所有"层级比较"（view_raise_node / 焦点回退 / 命中测试）都是裸的
     * `>` 比较，没有专门分支处理 tag 特判层。成立的前提是这两个枚举值确实
     * 大于 OVERLAY —— 一旦有人在 include/view.h 里调整顺序，比较语义就会
     * 悄悄失效，所以钉死在编译期。
     */
    _Static_assert(WOODLAND_VIEW_LAYER_SNAP_MASK > WOODLAND_VIEW_LAYER_OVERLAY,
                   "SNAP_MASK must outrank OVERLAY for the layer comparisons to work");
    _Static_assert(WOODLAND_VIEW_LAYER_PRIVILEGED_OVERLAY > WOODLAND_VIEW_LAYER_SNAP_MASK,
                   "PRIVILEGED_OVERLAY must outrank SNAP_MASK");

    enum woodland_view_layer layer = view_own_layer(view);
    if (!view || layer >= WOODLAND_VIEW_LAYER_ALWAYS_ON_TOP || woodland_view_tag_is_special(view)) {
        return layer;
    }
    /* 普通 transient 窗口在挂接期间继承祖先的置顶层（不改写 always_on_top，
     * 也不继承 OVERLAY / SNAP_MASK / PRIVILEGED_OVERLAY 等特权层）。 */
    const struct woodland_view *p = view->parent;
    for (int i = 0; i < FOCUS_CHAIN_MAX && p && p != view; i++, p = p->parent) {
        if (view_own_layer(p) == WOODLAND_VIEW_LAYER_ALWAYS_ON_TOP) {
            return WOODLAND_VIEW_LAYER_ALWAYS_ON_TOP;
        }
    }
    return layer;
}

/* ==================== tag 特判：场景树归属 ==================== */

/*
 * tag 对应的目标父树。NULL 表示"应该回到工作区树"。
 *
 * 为什么 privileged_overlay / snap_mask 用 server 级专用树而不是
 * workspace->tree：这两类窗口要跨工作区、跨输出存在，且要压过所有
 * layer-shell 图层；挂在 workspace 下会被 workspace_root 的 z 序限制住。
 */
static struct wlr_scene_tree *tag_target_tree(const struct woodland_view *view)
{
    struct woodland_server *server = view->server;
    if (!server) {
        return NULL;
    }
    switch (view->tag_kind) {
    case WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY:
        return server->privileged_overlay_tree;
    case WOODLAND_VIEW_TAG_SNAP_MASK:
        return server->snap_mask_tree;
    case WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL:
        return server->popup_tree;
    case WOODLAND_VIEW_TAG_NONE:
        break;
    }
    return NULL;
}

/* 场景节点的层内排位，定义见下方（只动场景节点，不碰 views 链表）。 */
static void view_place_in_layer(struct woodland_view *view);

void woodland_view_sync_special_state(struct woodland_view *view)
{
    if (!view || !view->server || view->destroying) {
        return;
    }
    /*
     * 未映射时不碰场景节点：map 路径会重新 reparent 到目标树，那时再做一次
     * 是多余的 configure。这里只保证"分类已更新"，其余等 map。
     */
    if (!view->mapped || !view->scene_tree) {
        return;
    }
    woodland_view_sync_suspended(view);

    struct wlr_scene_tree *target = tag_target_tree(view);
    bool restored = false; /* 目标树是工作区树 → 属于"撤销 tag"的分支 */
    if (!target) {
        /* 撤销：回到工作区树。workspace 为空时保持原状（尚无归属，交由 map 决定） */
        target = view->workspace ? view->workspace->tree : NULL;
        restored = true;
    }
    if (!target || !target->node.enabled || !woodland_view_root_node(view)->enabled) {
        /*
         * 目标树不存在或已被禁用（输出拔除、销毁中）：保守地不动节点。
         * 重排会由下一次 map / arrange 收敛。这里留 trace 是因为"什么都没
         * 发生"在现象上和一个 bug 无法区分，必须能从决策轨迹里看到原因。
         */
        woodland_trace_add("tag", view->id, "sync skipped kind=%d target=%s", view->tag_kind,
                           !target                                         ? "none"
                           : !target->node.enabled                         ? "disabled"
                           : !woodland_view_root_node(view)->enabled               ? "view-disabled"
                                                                           : "?");
        return;
    }
    if (woodland_view_root_node(view)->parent == target) {
        /*
         * 幂等：同一 tag 重复设置不重排。但"挽留 tag"（撤销后仍回到同一棵树）
         * 也要让 z 序按层收敛一次，否则撤销瞬间窗口会停在撤销前被抬到顶层的位置，
         * 压过同树的 always_on_top 窗口。
         */
        if (restored) {
            view_place_in_layer(view);
        }
        return;
    }

    wlr_scene_node_reparent(woodland_view_root_node(view), target);
    /*
     * reparent 会把节点插到目标树末尾（= 该树顶层）。这对专用树是对的——
     * 目标树本身就是 z 序的一段，抬到顶层即"该层内最上"。
     *
     * 但撤销 tag、回到工作区树时不对：工作区树里还有 always_on_top 窗口，
     * 无脑抬到顶层会让一个普通窗口压过它们。这种情况下改走 view_place_in_layer()，
     * 按层找到"同父树里比我高的第一个"再插到它下面，与正常运行期的堆叠一致。
     */
    if (restored) {
        view_place_in_layer(view);
    } else {
        wlr_scene_node_raise_to_top(woodland_view_root_node(view));
    }

    if (woodland_trace_enabled()) {
        woodland_trace_add("tag", view->id, "reparent kind=%d to=%s", view->tag_kind,
                           view->tag_kind == WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY ? "privileged"
                           : view->tag_kind == WOODLAND_VIEW_TAG_SNAP_MASK   ? "snap_mask"
                           : view->tag_kind == WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL
                               ? "popup"
                               : "workspace");
    }

    /*
     * 窗口变成不可聚焦（被归类为 tag 特判窗口）而它恰好是记录中的焦点：
     * 必须把焦点让出去，否则 server->focused_view 悬在一个不可聚焦的窗口上，
     * 键盘没有实际接收者，输入全部丢失。new 窗口 map 时先抢到焦点、tag 随后
     * 才到达是常态，所以这条路径不是边角。
     *
     * 判据用 server->focused_view 而不是 woodland_focus_current()：后者对
     * 不可聚焦的窗口返回 NULL，恰好看不到要处理的对象。
     */
    if (view->server->focused_view == view && !woodland_view_focusable(view)) {
        woodland_focus_fallback(view->server);
    }

    /* 换了父树，树的相对 z 序变了，焦点与外层可见性要重新收敛一次 */
    woodland_layer_update_top_layer_visibility(view->server);
}

/*
 * 只做场景节点的层内排位，不碰 server->views 链表。
 *
 * 场景节点与 views 链表是两套 z 序（前者管渲染，后者管"谁是下一个焦点"），
 * 正常提窗时两者要一起动，所以 view_raise_node() 末尾会重排链表。但
 * "撤销 tag 后回到工作区树"这种情况里，窗口在链表中的相对位置并没有变
 * （tag 本身不改链表），只需要把场景节点插回"同树内、比我高的那些之下"。
 *
 * 必须在 reparent 之后调用：它拿"同父树兄弟"做比较。
 */
static void view_place_in_layer(struct woodland_view *view)
{
    enum woodland_view_layer target_layer = woodland_view_get_layer(view);
    struct woodland_view *lowest_higher = NULL;
    struct woodland_view *v;
    wl_list_for_each_reverse(v, &view->server->views, link) {
        if (v != view && v->workspace == view->workspace && v->mapped && v->scene_tree &&
            woodland_view_root_node(v)->parent == woodland_view_root_node(view)->parent &&
            woodland_view_get_layer(v) > target_layer) {
            lowest_higher = v;
            break;
        }
    }
    struct wlr_scene_node *root = woodland_view_root_node(view);
    struct wlr_scene_tree *parent = root->parent;
    struct wlr_scene_node *ceiling = lowest_higher ? woodland_view_root_node(lowest_higher) : NULL;
    struct wlr_scene_node *fade_ceiling =
        woodland_fade_ceiling_for(view->server, parent, root, target_layer);
    if (fade_ceiling != NULL) {
        if (!ceiling) {
            ceiling = fade_ceiling;
        } else if (parent) {
            struct wlr_scene_node *n;
            wl_list_for_each(n, &parent->children, link)
            {
                if (n == fade_ceiling) {
                    ceiling = fade_ceiling;
                    break;
                }
                if (n == ceiling) {
                    break;
                }
            }
        }
    }
    if (ceiling) {
        wlr_scene_node_place_below(root, ceiling);
    } else {
        wlr_scene_node_raise_to_top(root);
    }
}

static void view_raise_node(struct woodland_view *view)
{
    if (!view || !view->mapped) {
        return;
    }
    /*
     * 1. 场景节点：插回"同父树里层内最上"，但低于任何更高层级的窗口。
     *    跨工作区的窗口不参与比较（它们不在同一棵树/同一屏）。
     */
    if (view->scene_tree) {
        view_place_in_layer(view);
    }

    enum woodland_view_layer target_layer = woodland_view_get_layer(view);

    /* 2. views 链表提升：按从高层到低层、同层内先到先得的顺序，插入到首个 layer <= target_layer 之前 */
    wl_list_remove(&view->link);
    struct woodland_view *pos = NULL;
    struct woodland_view *v;
    wl_list_for_each(v, &view->server->views, link) {
        if (woodland_view_get_layer(v) <= target_layer) {
            pos = v;
            break;
        }
    }
    if (pos) {
        wl_list_insert(pos->link.prev, &view->link);
    } else {
        wl_list_insert(view->server->views.prev, &view->link);
    }

    if (view->server && view->server->hooks.xwayland &&
        view->server->hooks.xwayland->restack_view) {
        view->server->hooks.xwayland->restack_view(view);
    }
}

static struct woodland_view *view_mapped_parent(const struct woodland_view *view)
{
    if (!view) {
        return NULL;
    }
    struct woodland_view *p = view->parent;
    for (int i = 0; i < FOCUS_CHAIN_MAX && p && p != view; i++, p = p->parent) {
        if (p->mapped) {
            return p;
        }
    }
    return NULL;
}

static void view_raise_subtree(struct woodland_view *node,
                               const struct woodland_view *root,
                               const struct woodland_view *focus_target,
                               int depth)
{
    if (!node || depth > FOCUS_CHAIN_MAX) {
        return;
    }
    if (node->mapped &&
        (node == root || node == focus_target || !woodland_view_is_minimized(node))) {
        view_raise_node(node);
    }
    if (depth == FOCUS_CHAIN_MAX) {
        return;
    }

    /* 先快照直接 mapped 子节点，避免边逆序遍历 views 链表边修改链表。
     * 包含 focus_target 的分支放到最后抬升，既保持"父在子下"又让目标分支压过兄弟分支。 */
    struct wl_array others;
    wl_array_init(&others);
    struct woodland_view *active_branch = NULL;
    struct woodland_view *it;
    wl_list_for_each_reverse(it, &node->server->views, link) {
        if (it == node || !it->mapped || view_mapped_parent(it) != node) {
            continue;
        }
        if (focus_target && (it == focus_target || view_is_descendant_of(focus_target, it))) {
            active_branch = it;
            continue;
        }
        struct woodland_view **entry = wl_array_add(&others, sizeof(*entry));
        if (entry) {
            *entry = it;
        }
    }

    struct woodland_view **child;
    wl_array_for_each(child, &others) {
        view_raise_subtree(*child, root, focus_target, depth + 1);
    }
    wl_array_release(&others);

    if (active_branch) {
        view_raise_subtree(active_branch, root, focus_target, depth + 1);
    }
}

static void view_raise(struct woodland_view *view)
{
    if (!view || !view->server || !view->server->views.next) {
        return;
    }

    /* 寻找 transient/parent 祖先链上最顶层的 mapped root 窗口 */
    struct woodland_view *root = view;
    for (int i = 0; i < FOCUS_CHAIN_MAX; i++) {
        struct woodland_view *p = view_mapped_parent(root);
        if (!p || p == view) {
            break;
        }
        root = p;
    }

    view_raise_subtree(root, root, view, 0);
    woodland_layer_update_top_layer_visibility(view->server);

    if (view->server && view->server->hooks.xwayland &&
        view->server->hooks.xwayland->flush) {
        view->server->hooks.xwayland->flush(view->server);
    }
}

void woodland_view_raise(struct woodland_view *view)
{
    view_raise(view);
}

void woodland_view_restack(struct woodland_view *view)
{
    if (!view || !view->server) {
        return;
    }
    view_raise(view);
}

void woodland_focus_view(struct woodland_view *view, bool raise)
{
    if (!view || !view->server || view->destroying) {
        return;
    }
    struct woodland_server *server = view->server;
    if (woodland_session_lock_is_locked(server)) {
        return;
    }

    if (view->override_redirect || !view->mapped) {
        return;
    }

    /*
     * 最小化就先恢复，然后**继续往下走**照常聚焦。
     *
     * 这里曾经是"恢复完就 return"，理由是"恢复会重新 map，map 路径会再调
     * 一次本函数"。xdg 视图不是这样：woodland_view_set_minimized() 只关掉
     * scene 节点，surface 一直是 mapped 的，不存在第二次 map——那一下于是
     * 变成"窗口恢复了、但没拿到焦点"（xdg-activation 点通知栏、Alt+Tab 选中
     * 一个最小化的窗口，踩的都是这条）。恢复之后继续走，才和"激活"同义。
     */
    if (woodland_view_is_minimized(view)) {
        woodland_view_set_minimized(view, false);
    }

    /* 不在当前工作区：先切过去（清焦点，稍后由本次聚焦覆盖） */
    if (view->workspace && view->workspace != server->active_workspace) {
        woodland_workspace_switch_focus(server, view->workspace, false);
    }

    /* 模态子窗口优先 */
    view = woodland_focus_modal_dialog(view);
    if (!view || !woodland_view_focusable(view)) {
        return;
    }

    struct wlr_surface *surface = woodland_view_surface(view);
    if (!surface) {
        return;
    }

    struct wlr_seat *seat = server->seat;
    struct woodland_view *prev = focus_recorded(server);

    /* toplevel 拿到焦点即 layer 失焦 */
    server->focused_layer = NULL;

    if (prev && prev != view) {
        view_set_focused_look(prev, false);
    }
    /* 由 view_state.c 统一投影（含刚从 layer 焦点退回时校正 SSD/FT 外观） */
    view_set_focused_look(view, true);

    /*
     * monocle 的所有成员完全重叠：焦点窗口必须在 Z 序最上层，即使调用方
     * 传了 raise=false（layer 退焦、X11 激活、焦点回退等路径也会这样调）。
     * 否则键盘焦点和肉眼可见的窗口会是两个不同的窗口。
     */
    bool monocle_member = view->workspace &&
        woodland_layout_mode(&view->workspace->layout) == WOODLAND_LAYOUT_MONOCLE &&
        woodland_layout_view_is_tiled(view);
    if (raise || monocle_member) {
        view_raise(view);
    }
    server->focused_view = view;
    /*
     * scrolling 以焦点列定位视口；焦点变化必须重排，否则新焦点可能在屏外。
     * monocle 的几何对全部成员相同，只要上面的 view_raise() 把焦点窗口抬到
     * 最上层，不需要再发一轮 configure。
     */
    if (view->workspace && prev != view &&
        woodland_layout_mode(&view->workspace->layout) == WOODLAND_LAYOUT_SCROLLING &&
        woodland_layout_view_is_tiled(view)) {
        woodland_workspace_layout_arrange(view->workspace);
    }
    woodland_trace_add("focus", view->id, "prev=%u raise=%d", prev ? prev->id : 0, raise ? 1 : 0);

    enum woodland_view_wants_focus wants = woodland_view_wants_focus(view);
    if (wants != WOODLAND_VIEW_WANTS_FOCUS_NEVER) {
        woodland_seat_focus_surface(server, surface);
#if WOODLAND_HAVE_XWAYLAND
        if (wants == WOODLAND_VIEW_WANTS_FOCUS_LIKELY &&
            view->type == WOODLAND_VIEW_XWAYLAND && view->xwayland_surface) {
            wlr_xwayland_surface_offer_focus(view->xwayland_surface);
            if (server->hooks.xwayland && server->hooks.xwayland->flush) {
                server->hooks.xwayland->flush(server);
            }
        }
#endif
    } else {
        if (seat && seat->keyboard_state.focused_surface != NULL &&
            seat->keyboard_state.focused_surface != surface) {
            wlr_seat_keyboard_notify_clear_focus(seat);
        }
    }
    woodland_pointer_constraint_update(server);
    woodland_selfcheck_schedule(server, "focus");
}

bool woodland_focus_force_activate(struct woodland_view *view)
{
    if (!view || !view->server || view->destroying) {
        return false;
    }
    struct woodland_server *server = view->server;
    if (woodland_session_lock_is_locked(server)) {
        return false;
    }
    if (view->override_redirect || !view->mapped) {
        return false;
    }

    /*
     * 强制激活需要穿透模态与最小化状态：
     * - 若目标有模态子窗口（哪怕当前已最小化），改为激活该模态窗口，
     *   并与父窗口对齐到同一工作区后一并恢复；
     * - 若直接激活的是模态子窗口，也要恢复已最小化的祖先窗口，
     *   避免模态对话框孤立浮在空桌面上。
     */
    struct woodland_view *original = view;
    struct woodland_view *target = focus_modal_dialog_ex(view, true);
    if (!target || target->destroying || !target->mapped || target->override_redirect) {
        return false;
    }
    enum woodland_view_wants_focus wants = woodland_view_wants_focus(target);
    if ((target->dde_shell.active && !target->dde_shell.accept_keyboard_focus) ||
        (wants != WOODLAND_VIEW_WANTS_FOCUS_ALWAYS &&
         wants != WOODLAND_VIEW_WANTS_FOCUS_LIKELY)) {
        return false;
    }

    if (woodland_multitask_view_is_active(server)) {
        woodland_multitask_view_close(server, false);
    }

    if (target != original && original->workspace &&
        target->workspace != original->workspace) {
        woodland_view_move_to_workspace(target, original->workspace, false);
    }

    if (woodland_view_is_minimized(original)) {
        woodland_view_set_minimized(original, false);
    }
    struct woodland_view *p = target->parent;
    for (int i = 0; i < FOCUS_CHAIN_MAX && p; i++, p = p->parent) {
        if (p->mapped && woodland_view_is_minimized(p)) {
            woodland_view_set_minimized(p, false);
        }
        if (p == target) {
            break;
        }
    }
    if (woodland_view_is_minimized(target)) {
        woodland_view_set_minimized(target, false);
    }

    if (target->workspace && target->workspace != server->active_workspace) {
        woodland_workspace_switch_focus(server, target->workspace, false);
    }

    if (!woodland_view_focusable(target)) {
        return false;
    }

    woodland_focus_view(target, true);
    return true;
}

void woodland_focus_none(struct woodland_server *server)
{
    if (!server || !server->seat) {
        return;
    }
    struct woodland_view *prev = focus_recorded(server);
    if (prev) {
        view_set_focused_look(prev, false);
    }
    server->focused_view = NULL;
    server->focused_layer = NULL;
    /* prev 的 id 已经在 obj 里；没有额外的决策依据，别在 detail 里重复一遍 */
    woodland_trace_add("focus_none", prev ? prev->id : 0, NULL);
    wlr_seat_keyboard_notify_clear_focus(server->seat);
    woodland_pointer_constraint_update(server);
    woodland_selfcheck_schedule(server, "focus_none");
}

void woodland_focus_yield_to_layer(struct woodland_server *server)
{
    if (!server || woodland_session_lock_is_locked(server)) {
        return;
    }
    struct woodland_view *prev = focus_recorded(server);
    if (prev) {
        view_set_focused_look(prev, false);
    }
    /* 注意力已经交给 layer，toplevel 不再算"焦点视图" */
    server->focused_view = NULL;
    /* obj 已经记了被让出焦点的视图，没有别的依据可写 */
    woodland_trace_add("layer_focus", prev ? prev->id : 0, NULL);
    woodland_pointer_constraint_update(server);
}

struct woodland_view *woodland_focus_topmost(struct woodland_server *server)
{
    if (!server) {
        return NULL;
    }
    struct woodland_view *it;
    wl_list_for_each(it, &server->views, link)
    {
        if (woodland_view_focusable(it)) {
            return it;
        }
    }
    return NULL;
}

struct woodland_view *woodland_focus_topmost_in_group(
    struct woodland_server *server, struct woodland_workspace_group *group)
{
    if (!server || !group) {
        return NULL;
    }
    struct woodland_view *it;
    wl_list_for_each(it, &server->views, link) {
        if (it->workspace && it->workspace->group == group &&
            woodland_view_focusable(it)) {
            return it;
        }
    }
    return NULL;
}

struct woodland_view *woodland_focus_pick(struct woodland_server *server,
                                          struct woodland_view *from, bool forward)
{
    if (!server) {
        return NULL;
    }
    struct woodland_view *list[FOCUS_CYCLE_MAX];
    int n = 0;
    struct woodland_view *it;
    wl_list_for_each(it, &server->views, link)
    {
        if (n >= FOCUS_CYCLE_MAX) {
            break;
        }
        if (woodland_view_focusable(it)) {
            list[n++] = it;
        }
    }
    if (n == 0) {
        return NULL;
    }
    if (n == 1) {
        return list[0];
    }
    int idx = -1;
    for (int i = 0; i < n; i++) {
        if (list[i] == from) {
            idx = i;
            break;
        }
    }
    int next;
    if (idx < 0) {
        next = forward ? 0 : n - 1;
    } else {
        next = (idx + (forward ? 1 : n - 1)) % n;
    }
    return list[next];
}

/*
 * fallback 的共用实现。group 非空时只从该组的工作区里挑回退目标，避免
 * 跨输出切换后全局 topmost 把焦点带回旧输出（那会把 active_group 又切回去）。
 */
static void focus_fallback_impl(struct woodland_server *server,
                                struct woodland_workspace_group *group)
{
    if (!server || !server->seat || woodland_session_lock_is_locked(server)) {
        return;
    }

    /* layer 还活着且仍要键盘：把焦点重新交给它（别抢回 toplevel） */
    if (server->focused_layer) {
        struct wlr_surface *lsurface = server->focused_layer->surface;
        if (lsurface && lsurface->mapped) {
            struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(server->seat);
            if (keyboard != NULL) {
                wlr_seat_keyboard_notify_enter(server->seat, lsurface, keyboard->keycodes,
                                               keyboard->num_keycodes, &keyboard->modifiers);
            } else {
                /*
                 * 无键盘时也必须推进 seat 的 focused_surface（复用
                 * woodland_seat_focus_surface 的 wlr_seat_keyboard_enter 路径，
                 * 绕过 grab 且不要求有真实键盘）。否则 layer popup 关闭后走
                 * 到这里会静默跳过，popup surface 一销毁 wlroots 就把 seat
                 * 焦点清空，等键盘重新接上时无人重选 surface，这个还 mapped
                 * 的 layer 就拿不回输入了。
                 */
                woodland_seat_focus_surface(server, lsurface);
            }
            return;
        }
        server->focused_layer = NULL;
    }

    struct woodland_view *best = group ? woodland_focus_topmost_in_group(server, group)
                                       : woodland_focus_topmost(server);
    if (best) {
        woodland_focus_view(best, false);
    } else {
        woodland_focus_none(server);
    }
}

void woodland_focus_fallback(struct woodland_server *server)
{
    focus_fallback_impl(server, NULL);
}

void woodland_focus_fallback_in_group(struct woodland_server *server,
                                      struct woodland_workspace_group *group)
{
    focus_fallback_impl(server, group);
}
