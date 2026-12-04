// SPDX-License-Identifier: GPL-2.0-only
/*
 * 显示桌面（show-desktop）：把当前工作区的普通窗口临时最小化，再按"本次藏
 * 了哪些"逐一还原，并交回藏之前的焦点。
 *
 * 三条边界，决定了这个文件里几乎所有判断：
 *   1. 复用 presentation.minimized，不另开第二份"不可见"真值。任务栏、
 *      切换器、自检不变量因此自动一致，代价是任务栏期间显示"已最小化"。
 *   2. 只认当前工作区。切工作区即退出并还原——否则"藏起来的窗口"会挂在
 *      一个已经不可见的工作区上，状态与画面永远对不上。
 *   3. 只还原自己藏的。用户先前手动最小化的窗口不参与，避免"点一下显示
 *      桌面，回来后所有旧窗口都被拉起"。
 */
#include <stdlib.h>

#include <wlr/util/log.h>

#include "focus.h"
#include "layer.h"
#include "selfcheck.h"
#include "show_desktop.h"
#include "trace.h"
#include "util/json.h"
#include "util/listener.h"
#include "view.h"
#include "woodland.h"
#include "workspace.h"

struct woodland_show_desktop {
    struct woodland_server *server;
    bool active;
    /*
     * 藏之前的焦点窗口 id（不是指针）：窗口可能在隐藏期间被客户端销毁，
     * id 单调递增且不复用，还原时查不到就老实回退。
     */
    uint32_t restore_focus_id;
    struct wl_listener view_mapped;
    struct wl_listener view_unmapped;
    struct wl_listener workspace_changed;
};

/* ==================== 候选视图 ==================== */

/*
 * 会被"显示桌面"藏起来的窗口：当前工作区里真正的应用窗口。
 *
 * 排除 DDE 壳体：dock / 桌面图标这类 surface 声明为 overlay 或置顶角色，
 * 或者带 skip_flags（不进任务栏预览），它们本身就是"桌面的一部分"，
 * 藏掉会让用户既看不到桌面也无处可点。
 */
static bool show_desktop_candidate(const struct woodland_view *view,
                                   const struct woodland_workspace *workspace)
{
    if (!view || !workspace || !view->mapped || view->override_redirect) {
        return false;
    }
    if (view->workspace != workspace) {
        return false;
    }
    /* 已经最小化的窗口不归本功能管，还原时也不能替用户恢复 */
    if (woodland_view_is_minimized(view)) {
        return false;
    }
    if (view->dde_shell.active && view->dde_shell.role != WOODLAND_DDE_SHELL_ROLE_NORMAL) {
        return false;
    }
    return woodland_view_wants_foreign_toplevel(view);
}

static int count_flagged(struct woodland_server *server)
{
    int n = 0;
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (view->show_desktop_hidden) {
            n++;
        }
    }
    return n;
}

static struct woodland_view *view_by_id(struct woodland_server *server, uint32_t id)
{
    if (id == 0) {
        return NULL;
    }
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (view->id == id) {
            return view;
        }
    }
    return NULL;
}

/* ==================== 状态查询 ==================== */

bool woodland_show_desktop_is_active(const struct woodland_server *server)
{
    return server && server->show_desktop && server->show_desktop->active;
}

int woodland_show_desktop_hidden_count(const struct woodland_server *server)
{
    if (!server || !server->show_desktop) {
        return 0;
    }
    return count_flagged((struct woodland_server *)server);
}

void woodland_show_desktop_note_restored(struct woodland_view *view)
{
    if (!view || !view->show_desktop_hidden) {
        return;
    }
    view->show_desktop_hidden = false;

    struct woodland_server *server = view->server;
    struct woodland_show_desktop *sd = server ? server->show_desktop : NULL;
    /* 全部还原完了就退出显示桌面态：切换器/任务栏逐个恢复时不留下假状态 */
    if (sd && sd->active && count_flagged(server) == 0) {
        sd->active = false;
        sd->restore_focus_id = 0;
        woodland_trace_add("show_desktop", 0, "auto-exit: no hidden view left");
        woodland_selfcheck_schedule(server, "show_desktop");
    }
}

/* ==================== 还原 / 隐藏 ==================== */

/*
 * restore_focus=false 用于"新窗口出现"这条路径：桌面要还原，但焦点属于刚
 * 映射的新窗口，不能抢回旧窗口。
 */
static bool show_desktop_restore(struct woodland_server *server, bool restore_focus)
{
    struct woodland_show_desktop *sd = server->show_desktop;
    if (!sd || !sd->active) {
        return false;
    }

    /*
     * 先把要还原的窗口收进快照再动手：还原会触发焦点回退与 z 序变化，
     * 不边遍历边改。分配失败就原样退出（状态不动），下次触发再试。
     */
    int n = count_flagged(server);
    struct woodland_view **list = n > 0 ? calloc((size_t)n, sizeof(*list)) : NULL;
    if (n > 0 && !list) {
        wlr_log(WLR_ERROR, "show-desktop: out of memory restoring %d views", n);
        return false;
    }
    int i = 0;
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (i < n && view->show_desktop_hidden) {
            list[i++] = view;
        }
    }
    n = i;

    uint32_t focus_id = sd->restore_focus_id;
    /*
     * 先落状态再逐个还原：还原走 woodland_view_set_minimized()，它内部会
     * 回调 note_restored()；提前清 active 是为了让那条路径老实空转。
     */
    sd->active = false;
    sd->restore_focus_id = 0;

    for (i = 0; i < n; i++) {
        list[i]->show_desktop_hidden = false;
        woodland_view_set_minimized(list[i], false);
    }
    free(list);

    if (restore_focus) {
        struct woodland_view *focus = view_by_id(server, focus_id);
        if (focus && woodland_view_focusable(focus)) {
            woodland_focus_view(focus, true);
        } else {
            woodland_focus_fallback(server);
        }
    }

    woodland_trace_add("show_desktop", 0, "restore n=%d focus=%u%s", n, focus_id,
                       restore_focus ? "" : " (keep-focus)");
    woodland_layer_update_top_layer_visibility(server);
    woodland_selfcheck_schedule(server, "show_desktop");
    return true;
}

bool woodland_show_desktop_show(struct woodland_server *server)
{
    struct woodland_show_desktop *sd = server ? server->show_desktop : NULL;
    if (!sd || sd->active) {
        return false;
    }
    struct woodland_workspace *workspace = server->active_workspace;
    if (!workspace) {
        return false;
    }

    /* 数一遍再收快照：没有可藏的窗口就什么都不改，保持"无操作"语义 */
    int n = 0;
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (show_desktop_candidate(view, workspace)) {
            n++;
        }
    }
    if (n == 0) {
        woodland_trace_add("show_desktop", 0, "show: workspace %s has no window", workspace->name);
        return false;
    }

    struct woodland_view **list = calloc((size_t)n, sizeof(*list));
    if (!list) {
        wlr_log(WLR_ERROR, "show-desktop: out of memory hiding %d views", n);
        return false;
    }
    int i = 0;
    wl_list_for_each(view, &server->views, link)
    {
        if (i < n && show_desktop_candidate(view, workspace)) {
            list[i++] = view;
        }
    }
    n = i;

    struct woodland_view *focus = woodland_focus_current(server);
    sd->restore_focus_id = (focus && focus->workspace == workspace) ? focus->id : 0;
    sd->active = true;

    for (i = 0; i < n; i++) {
        list[i]->show_desktop_hidden = true;
        woodland_view_set_minimized(list[i], true);
    }
    free(list);

    /* 最小化自身会触发焦点回退；藏完后再统一收敛一次顶层 layer 可见性 */
    woodland_layer_update_top_layer_visibility(server);
    woodland_trace_add("show_desktop", 0, "show n=%d focus=%u workspace=%s", n,
                       sd->restore_focus_id, workspace->name);
    woodland_selfcheck_schedule(server, "show_desktop");
    return true;
}

bool woodland_show_desktop_hide(struct woodland_server *server)
{
    if (!server || !woodland_show_desktop_is_active(server)) {
        return false;
    }
    return show_desktop_restore(server, true);
}

bool woodland_show_desktop_toggle(struct woodland_server *server)
{
    if (woodland_show_desktop_is_active(server)) {
        return woodland_show_desktop_hide(server);
    }
    return woodland_show_desktop_show(server);
}

/* ==================== 信号 ==================== */

static void handle_view_mapped(struct wl_listener *listener, void *data)
{
    struct woodland_show_desktop *sd = wl_container_of(listener, sd, view_mapped);
    struct woodland_view *view = data;
    if (!sd->active) {
        return;
    }
    /* 别的输出/工作区冒出来的窗口不影响"当前桌面已显示" */
    if (view && sd->server->active_workspace && view->workspace != sd->server->active_workspace) {
        return;
    }
    /* 用户要看新窗口：先还原桌面，但焦点留给刚映射的窗口 */
    show_desktop_restore(sd->server, false);
}

static void handle_view_unmapped(struct wl_listener *listener, void *data)
{
    struct woodland_show_desktop *sd = wl_container_of(listener, sd, view_unmapped);
    struct woodland_view *view = data;
    if (!sd->active || !view || !view->show_desktop_hidden) {
        return;
    }
    /* 这条信号在销毁前发出，此时标记还在，先摘掉再数剩下的 */
    view->show_desktop_hidden = false;
    if (count_flagged(sd->server) == 0) {
        sd->active = false;
        sd->restore_focus_id = 0;
        woodland_trace_add("show_desktop", 0, "auto-exit: hidden view gone");
        woodland_selfcheck_schedule(sd->server, "show_desktop");
    }
}

static void handle_workspace_changed(struct wl_listener *listener, void *data)
{
    struct woodland_show_desktop *sd = wl_container_of(listener, sd, workspace_changed);
    (void)data;
    if (!sd->active) {
        return;
    }
    /* 换工作区：还原旧工作区的窗口。焦点目标已不在新工作区，会走回退 */
    show_desktop_restore(sd->server, true);
}

/* ==================== 生命周期 ==================== */

bool woodland_show_desktop_init(struct woodland_server *server)
{
    if (!server) {
        return false;
    }
    struct woodland_show_desktop *sd = calloc(1, sizeof(*sd));
    if (!sd) {
        return false;
    }
    sd->server = server;
    server->show_desktop = sd;

    /*
     * workspace_init 排在 shell_init 之后：信号还没初始化过就先建，后续
     * workspace_init 会保留这条监听链表（同 window_switcher 的做法）。
     */
    if (!server->workspace_changed.listener_list.next) {
        wl_signal_init(&server->workspace_changed);
    }

    /*
     * 三条信号都是"显示桌面态不该继续成立"的外部事件，交给本模块自己收尾，
     * 省得在 shell.c 的映射路径里到处插判断。
     */
    woodland_listener_connect(&sd->view_mapped, &server->view_mapped, handle_view_mapped,
                              "show_desktop.view_mapped");
    woodland_listener_connect(&sd->view_unmapped, &server->view_unmapped, handle_view_unmapped,
                              "show_desktop.view_unmapped");
    woodland_listener_connect(&sd->workspace_changed, &server->workspace_changed,
                              handle_workspace_changed, "show_desktop.workspace_changed");
    return true;
}

void woodland_show_desktop_finish(struct woodland_server *server)
{
    if (!server || !server->show_desktop) {
        return;
    }
    struct woodland_show_desktop *sd = server->show_desktop;
    server->show_desktop = NULL;

    wl_list_remove(&sd->view_mapped.link);
    wl_list_remove(&sd->view_unmapped.link);
    wl_list_remove(&sd->workspace_changed.link);
    /* 退出路径不还原窗口：合成器正在销毁，改窗口状态只会制造额外事件 */
    free(sd);
}

/* ==================== 调试输出 ==================== */

void woodland_show_desktop_status(const struct woodland_server *server, struct woodland_json *out)
{
    struct woodland_show_desktop *sd = server ? server->show_desktop : NULL;
    struct woodland_json_obj obj;
    woodland_json_obj_open(&obj, out);
    woodland_json_obj_bool(&obj, "available", sd != NULL);
    woodland_json_obj_bool(&obj, "active", sd && sd->active);
    woodland_json_obj_int(&obj, "hidden_count",
                          sd ? count_flagged((struct woodland_server *)server) : 0);
    woodland_json_obj_int(&obj, "restore_focus", sd ? sd->restore_focus_id : 0);
    woodland_json_obj_close(&obj);
}
