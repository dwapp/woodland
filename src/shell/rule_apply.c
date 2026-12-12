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
#include "layout.h"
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
    }
#endif

    info->has_parent = (view->parent != NULL);
    info->parent_app_id = view->parent ? view->parent->app_id : NULL;

    /*
     * floating 语义取"用户看到的：这个窗口是不是自由浮动的"，即是否被布局
     * 接管的反面。注意这里读的是**布局判据的当前结论**，而不是 policy 本身
     * ——policy 里若写了 floating，wants_tiling 会据此返回 false，于是 next
     * 次求值时 floating 条件自然为真。单向，无自指（见 docs/window-rules.md §4.3.1）。
     */
    info->floating = !woodland_layout_view_wants_tiling(view, view->workspace);

    info->maximized = view->presentation.mode == WOODLAND_VIEW_MODE_MAXIMIZED;
    info->fullscreen = view->presentation.mode == WOODLAND_VIEW_MODE_FULLSCREEN;
    info->minimized = view->presentation.minimized;
    info->workspace_name = (view->workspace && view->workspace->name) ? view->workspace->name
                                                                     : NULL;
}

/* ==================== 求值 ==================== */

void woodland_rule_evaluate_view(struct woodland_view *view)
{
    if (!view || !view->server) {
        return;
    }
    const struct woodland_rule_set *set = &view->server->rule_set;
    if (!set->rules || set->count == 0) {
        /* 没有配置任何规则：policy 保持全零（= 全部走默认），别留下上一次的残渣 */
        memset(&view->policy, 0, sizeof(view->policy));
        for (int i = 0; i < WOODLAND_POLICY_PROP_COUNT; i++) {
            view->policy.source[i].rule_index = -1;
        }
        return;
    }

    struct woodland_rule_view_info info;
    woodland_rule_info_from_view(&info, view);

    struct woodland_view_policy prev = view->policy;
    woodland_rule_evaluate(set, &info, &view->policy);

    if (woodland_trace_enabled()) {
        woodland_trace_add("rule", view->id, "eval matched=%zu first=%d",
                           view->policy.matched_count,
                           view->policy.matched_count ? view->policy.matched[0] : -1);
    }

    /* 应用：只写"意图与事实不一致"的那些属性，避免无谓 configure / configure 风暴 */
    woodland_rule_apply_view(view, &prev);
}

/* ==================== 应用 ==================== */

static void apply_always_on_top(struct woodland_view *view, enum woodland_tri want_prev,
                                enum woodland_tri want)
{
    struct woodland_tri_decode d_prev = woodland_tri_decode(want_prev);
    struct woodland_tri_decode d = woodland_tri_decode(want);
    if (d.set && view->always_on_top != d.value) {
        woodland_view_set_always_on_top(view, d.value);
        woodland_trace_add("rule", view->id, "always_on_top %d->%d", d_prev.set,
                           d.value);
    }
}

static void apply_skip_taskbar(struct woodland_view *view, enum woodland_tri want_prev,
                               enum woodland_tri want)
{
    (void)want_prev;
    (void)view;
    (void)want;
    /*
     * TODO(rules): 本版不实现。
     *
     * xdg-shell 没有"客户端可设的 skip_taskbar"请求（那是 X11 的
     * _NET_WM_STATE_SKIP_TASKBAR，由客户端自己设、合成器读到），所以规则
     * 驱动的"不进任务栏"没有协议写入口。可行的接缝是把结论写进
     * woodland_view_wants_foreign_toplevel()（那里已经有 dde_shell 的
     * skip_flags 判据），但这属于 P1，需要先把 policy 的"意图"和
     * "协议事实"分清。现在留空，policy 里的值仍然可被 wctl 观察。
     */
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
    if (woodland_view_transition_ok(woodland_view_set_maximized(view, true))) {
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
            woodland_view_set_fullscreen(view, true, NULL))) {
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

    apply_maximized(view, view->policy.maximized);
    apply_fullscreen(view, view->policy.fullscreen);
    apply_minimized(view, view->policy.minimized);
}
