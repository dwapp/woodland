// SPDX-License-Identifier: GPL-2.0-only
/*
 * 策略应用器：把规则引擎算出的 woodland_view_policy 翻译成窗口状态。
 *
 * 分工死线（改这里前先读）：
 *   - 匹配与合并**只**在 src/rules/ 里发生，本文件一次都不重跑匹配；
 *   - 本文件只调用 view 的写入口（woodland_view_set_*），不直接摸 scene 节点
 *     或协议对象，这样"为什么窗口变成这样"永远只有一条因果链；
 *   - 求值时机严格由 shell.c 的 map/元数据变化决定（INITIAL 模型），
 *     这里不做任何定时或逐帧的事情。
 *
 * 为什么填充 info 的函数在这里：只有 shell 层能同时看到 view、
 * xwayland_surface、workspace 与布局判据；rules_lib 只看得到纯数据。
 */
#include "rule_apply.h"

#include <string.h>

#include "config.h"
#include "focus.h"
#include "layout.h"
#include "placement.h"
#include "ssd.h"
#include "trace.h"
#include "view.h"
#include "woodland.h"
#include "workspace.h"

#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

/* ==================== 快照填充 ==================== */

void woodland_rule_info_from_view(struct woodland_rule_view_info *info,
                                  const struct woodland_view *view)
{
    if (!info) {
        return;
    }
    memset(info, 0, sizeof(*info));
    if (!view) {
        return;
    }

    info->is_xwayland = (view->type == WOODLAND_VIEW_XWAYLAND);
    info->app_id = view->app_id;
    info->title = view->title;
    info->tag = view->tag;

#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND && view->xwayland_surface) {
        const struct wlr_xwayland_surface *xs = view->xwayland_surface;
        info->x11_class = xs->class;
        info->x11_instance = xs->instance;
        info->x11_role = xs->role; /* WM_WINDOW_ROLE，wlroots 已读取缓存在 xsurface 上 */
    }
#endif

    info->has_parent = (view->parent != NULL);
    info->parent_app_id = view->parent ? view->parent->app_id : NULL;

    /*
     * floating 语义取"用户看到的：这个窗口是不是自由浮动的"，即是否被布局
     * 接管的反面。
     *
     * 自指风险：wants_tiling() 内部会读 view->policy.floating。若规则同时写了
     * `floating = true` 条件与 `floating = true` 效果，第一次求值时读到的还是旧
     * policy（通常 UNSET），条件可能不成立；效果生效后**再次求值**就会读到
     * TRI_TRUE，条件变成立 —— 结论随求值次数振荡。
     *
     * 当前是 INITIAL 模型（只在 first_map 求值一次），所以不会触发；但 reload /
     * 元数据变化回到这里重求值时就会。这里改用"看不见 policy"的判据，
     * floating 条件只反映规则之外的事实，与求值次数无关。
     */
    info->floating = !woodland_layout_view_wants_tiling_ignoring_policy(view,
                                                                       view->workspace);

    info->maximized = view->presentation.mode == WOODLAND_VIEW_MODE_MAXIMIZED;
    info->fullscreen = view->presentation.mode == WOODLAND_VIEW_MODE_FULLSCREEN;
    info->minimized = view->presentation.minimized;
    info->workspace_name = (view->workspace && view->workspace->name) ? view->workspace->name
                                                                     : NULL;
}

/* ==================== 求值 ==================== */

/*
 * 只求值、写 view->policy，不应用。prev_out 非 NULL 时带回求值前的快照，
 * 供调用方决定是否 apply。
 */
static void rule_evaluate_only(struct woodland_view *view, struct woodland_view_policy *prev_out)
{
    const struct woodland_rule_set *set = &view->server->rule_set;
    if (prev_out) {
        *prev_out = view->policy;
    }
    if (!set->rules || set->count == 0) {
        /* 没有配置任何规则：policy 回到"全部默认"，别留下上一次的残渣 */
        woodland_view_policy_reset(&view->policy);
        return;
    }

    struct woodland_rule_view_info info;
    woodland_rule_info_from_view(&info, view);
    woodland_rule_evaluate(set, &info, &view->policy);

    if (woodland_trace_enabled()) {
        woodland_trace_add("rule", view->id, "eval matched=%zu first=%d",
                           view->policy.matched_count,
                           view->policy.matched_count ? view->policy.matched[0] : -1);
    }
}

void woodland_rule_evaluate_view(struct woodland_view *view)
{
    if (!view || !view->server) {
        return;
    }
    struct woodland_view_policy prev;
    rule_evaluate_only(view, &prev);
    if ((!view->server->rule_set.rules || view->server->rule_set.count == 0) &&
        prev.matched_count == 0) {
        return;
    }
    /* 应用：只写"意图与事实不一致"的那些属性，避免无谓 configure / configure 风暴 */
    woodland_rule_apply_view(view, &prev);
}

static bool margins_differ(const struct woodland_ssd_margins *a,
                           const struct woodland_ssd_margins *b)
{
    return a->top != b->top || a->bottom != b->bottom || a->left != b->left ||
           a->right != b->right;
}

void woodland_view_rules_reeval(struct woodland_view *view)
{
    if (!view || !view->server) {
        return;
    }
    if (!view->mapped) {
        /*
         * 客户端在 initial commit 之前就设 tag / class 很常见。此时只更新 policy：
         * apply 会在 map 前提前发 configure，arrange 会作用到还没入成员表的窗口。
         * first_map 路径本身会再求值并 apply，这里不需要替它做。
         */
        rule_evaluate_only(view, NULL);
        return;
    }

    bool was_maximized = woodland_view_is_maximized(view);
    bool was_snapped = woodland_view_is_snapped(view) &&
                       woodland_view_mode(view) == WOODLAND_VIEW_MODE_NORMAL;
    struct woodland_ssd_margins old_margins = {0};
    struct woodland_output *prev_output = NULL;
    if (was_maximized || was_snapped) {
        woodland_ssd_get_margins(view, &old_margins);
        prev_output = woodland_output_for_view(view);
    }

    woodland_rule_evaluate_view(view);

    /*
     * 求值可能改了窗口：
     *   - 变得不可聚焦且持有焦点 → 回落，否则键盘输入全部丢失；
     *     判据用 server->focused_view，woodland_focus_current() 对不可聚焦窗口
     *     恒返回 NULL，恰好看不到要处理的对象；
     *   - 从平铺变浮动（或反之）→ 成员表与几何变了，要重排。
     */
    if (view->server->focused_view == view && !woodland_view_focusable(view)) {
        woodland_focus_fallback(view->server);
    }
    if (view->workspace && view->workspace->layout.ops) {
        woodland_workspace_layout_arrange(view->workspace);
    } else {
        woodland_view_sync_layout_decoration(view);
    }

    /*
     * 装饰规则变化会改变最大化/贴边窗口的 SSD 边距；若不按新边距重新贴合当前
     * 输出的可用区域，CSD → SSD 会把新建标题栏顶到屏幕上方之外，反向切换则会
     * 在顶部留下空白带。这里只重算外框落位与内容尺寸，不触碰 restore_geometry。
     */
    if (was_maximized && woodland_view_is_maximized(view)) {
        struct woodland_ssd_margins new_margins = {0};
        woodland_ssd_get_margins(view, &new_margins);
        if (margins_differ(&old_margins, &new_margins)) {
            struct woodland_output *wo = prev_output ? prev_output : woodland_output_for_view(view);
            struct wlr_box target = woodland_view_maximized_geometry_on(view->server, wo);
            if (target.width > 0 && target.height > 0) {
                woodland_view_apply_outer_geometry(view, &target);
                woodland_view_sync_visuals(view);
            }
        }
    } else if (was_snapped && woodland_view_is_snapped(view) &&
               woodland_view_mode(view) == WOODLAND_VIEW_MODE_NORMAL &&
               !woodland_layout_view_is_tiled(view)) {
        struct woodland_ssd_margins new_margins = {0};
        woodland_ssd_get_margins(view, &new_margins);
        if (margins_differ(&old_margins, &new_margins)) {
            struct woodland_output *wo = prev_output ? prev_output : woodland_output_for_view(view);
            struct wlr_box area = {0}, target = {0};
            if (wo) {
                woodland_output_workarea(wo, &area);
            }
            if (area.width > 0 && area.height > 0 &&
                woodland_snap_tile_box(&area, view->snapped_edges, &target)) {
                woodland_view_apply_outer_geometry(view, &target);
                woodland_view_sync_visuals(view);
            }
        }
    }
}

/* ==================== 应用 ==================== */

static void apply_always_on_top(struct woodland_view *view, enum woodland_tri want_prev,
                                enum woodland_tri want)
{
    struct woodland_tri_decode d_prev = woodland_tri_decode(want_prev);
    struct woodland_tri_decode d = woodland_tri_decode(want);
    if (d.set && view->always_on_top != d.value) {
        woodland_view_set_always_on_top(view, d.value);
        woodland_trace_add("rule", view->id, "always_on_top %d->%d", d_prev.value,
                           d.value);
    }
}

static void apply_skip_taskbar(struct woodland_view *view, enum woodland_tri want_prev,
                               enum woodland_tri want)
{
    /*
     * 结论由 woodland_view_wants_foreign_toplevel() 读 policy 得出，这里只负责
     * 让任务栏句柄跟上：map 前 mapped == false，update 是空操作（句柄由
     * map 流程按同一判据创建）；map 后的晚到重求值会在这里创建/销毁句柄。
     */
    if (want_prev == want) {
        return;
    }
    woodland_view_update_taskbar_presence(view);
    woodland_trace_add("rule", view->id, "skip_taskbar %d->%d", want_prev, want);
}

static void apply_minimized(struct woodland_view *view, enum woodland_tri want)
{
    struct woodland_tri_decode d = woodland_tri_decode(want);
    if (!d.set) {
        return;
    }
    if (view->presentation.minimized == d.value) {
        return;
    }
    /*
     * 只有"要求最小化"才在 map 期执行；要求"不要最小化"时不要主动去拉起来
     * ——map 期窗口本来就没最小化，这条写下来只对 reload 有意义（P1）。
     */
    if (!d.value) {
        return;
    }
    woodland_view_set_minimized(view, true);
    woodland_trace_add("rule", view->id, "minimized ->1");
}

/*
 * 规则生效时未放置窗口（!view->placed，map 期排在 place_initial 之前）的当前几何
 * 还停在创建时的默认坐标，woodland_output_for_view() 在多屏下会答非所问；此时用
 * workspace 绑定的输出（woodland_view_map 选工作区排在规则求值之前）。
 *
 * 已放置窗口（view->placed，如热重载重求值）可能已被拖到另一台显示器而未切换
 * 工作区，传 NULL 让 set_mode / set_fullscreen 按窗口当前几何解析所在输出。
 */
static struct wlr_output *rule_target_output(const struct woodland_view *view)
{
    if (view->placed) {
        return NULL;
    }
    /* output 挂在 workspace 所属的 group 上，不是 workspace 自己；
     * group->wlr_output 是"绑定期间的 wlr 句柄"，正是这里要的类型，不必
     * 再经 group->output 转一道。group 为 NULL（极端情况）或未绑定输出
     * 时退回 NULL，交给 set_mode 走现有兜底。 */
    if (view->workspace && view->workspace->group) {
        return view->workspace->group->wlr_output;
    }
    return NULL;
}

static void apply_maximized(struct woodland_view *view, enum woodland_tri want)
{
    struct woodland_tri_decode d = woodland_tri_decode(want);
    if (!d.set || !d.value) {
        /* TRI_FALSE 不主动"取消最大化"：map 期本来就是 NORMAL（见 minimized 的注释） */
        return;
    }
    if (view->presentation.mode == WOODLAND_VIEW_MODE_MAXIMIZED) {
        return;
    }
    /*
     * 不走 woodland_view_set_maximized()：它的公开签名不收 output，固定传 NULL，
     * 绕不开上面说的"用窗口当前几何猜屏幕"。直接调 set_mode 拿到目标屏幕。
     */
    if (woodland_view_transition_ok(woodland_view_set_mode(
            view, WOODLAND_VIEW_MODE_MAXIMIZED, rule_target_output(view)))) {
        woodland_trace_add("rule", view->id, "maximized ->1");
    }
}

static void apply_fullscreen(struct woodland_view *view, enum woodland_tri want)
{
    struct woodland_tri_decode d = woodland_tri_decode(want);
    if (!d.set || !d.value) {
        return;
    }
    if (view->presentation.mode == WOODLAND_VIEW_MODE_FULLSCREEN) {
        return;
    }
    if (woodland_view_transition_ok(
            woodland_view_set_fullscreen(view, true, rule_target_output(view)))) {
        woodland_trace_add("rule", view->id, "fullscreen ->1");
    }
}

void woodland_rule_apply_view(struct woodland_view *view, const struct woodland_view_policy *prev)
{
    if (!view) {
        return;
    }

    /*
     * 顺序有讲究：maximized/fullscreen 会走 set_mode → relayout_workspace，
     * 而 relayout 会读 policy.floating。前面的属性（always_on_top /
     * skip_taskbar / minimized）都不影响布局成员表，所以模式类动作用 default
     * 的 policy 值即可，不需要在循环里再排一遍。
     */
    apply_always_on_top(view, prev ? prev->always_on_top : WOODLAND_TRI_UNSET,
                        view->policy.always_on_top);
    apply_skip_taskbar(view, prev ? prev->skip_taskbar : WOODLAND_TRI_UNSET,
                       view->policy.skip_taskbar);

    /*
     * floating 不在这里"应用"：它没有独立的状态位，唯一消费者是
     * layout_view_wants_tiling()（读 policy.floating）。布置由随后的
     * woodland_workspace_layout_arrange() 天然完成。
     *
     * decoration 同理：consumers 是 view_wants_ssd() 与 decoration 协商，
     * 都在 SSD 创建时读 policy，不需要在这里主动触发回调。
     */

    /*
     * maximized 与 fullscreen 都走 woodland_view_set_mode()，后者是覆盖式赋值
     * （不是叠加），所以两条规则分别要求两者时，谁后调谁赢——结果取决于代码
     * 顺序，这不可接受。裁决规则：**fullscreen 覆盖 maximized**。
     *
     * 同时要求两者时保留更严格的那个（全屏）。已知局限：presentation.mode 只有
     * 一个字段，没有"还原模式"，规则这样进入全屏后，退出全屏会回到普通态而不是
     * 最大化——用户想要"既最大化又全屏"时，退出后的状态与意图有偏差。要修需要
     * presentation 先支持可单独设置的还原模式（见 docs/window-rules.md 待办）。
     */
    bool want_max = woodland_tri_decode(view->policy.maximized).set &&
                    woodland_tri_decode(view->policy.maximized).value;
    bool want_fs = woodland_tri_decode(view->policy.fullscreen).set &&
                   woodland_tri_decode(view->policy.fullscreen).value;
    if (want_max && want_fs) {
        woodland_trace_add("rule", view->id,
                           "maximized+fullscreen both true, fullscreen wins");
        apply_fullscreen(view, view->policy.fullscreen);
    } else {
        apply_maximized(view, view->policy.maximized);
        apply_fullscreen(view, view->policy.fullscreen);
    }
    apply_minimized(view, view->policy.minimized);
}
