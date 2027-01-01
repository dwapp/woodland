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
 *      桌面，回来后所有旧窗口都被拉起"。一旦期间有新窗口出现或用户单独
 *      恢复了某个窗口，显示桌面模式立刻收尾（剩余最小化窗口维持最小化）。
 */
#include <stdlib.h>

#include <wlr/util/log.h>

#include "cursor.h"
#include "focus.h"
#include "multitask_view.h"
#include "selfcheck.h"
#include "session_lock.h"
#include "show_desktop.h"
#include "trace.h"
#include "util/json.h"
#include "util/listener.h"
#include "view.h"
#include "shell.h"
#include "window_menu.h"
#include "window_switcher.h"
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
    struct wl_listener view_changed;
    struct wl_listener workspace_changed;
};

/* ==================== 候选视图 ==================== */

/*
 * 会被"显示桌面"藏起来的窗口：当前工作区里真正的应用窗口。
 *
 * 排除 DDE overlay 壳体（通知、OSD、桌面组件等本身属于桌面一部分，
 * 藏掉会让用户既看不到桌面也无处可点）以及 skip_flags 窗口；用户主动
 * 置顶的应用窗口（含 DDE_SHELL_ROLE_ALWAYS_ON_TOP 与 always_on_top）
 * 仍照常隐藏。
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
    if (view->dde_shell.active && view->dde_shell.role == WOODLAND_DDE_SHELL_ROLE_OVERLAY) {
        return false;
    }
    return woodland_view_wants_foreign_toplevel(view);
}

static int count_flagged(struct woodland_server *server)
{
    if (!server || !server->views.next) {
        return 0;
    }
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
    if (!server || !server->views.next || id == 0) {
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

uint32_t woodland_show_desktop_restore_focus_id(const struct woodland_server *server)
{
    return (server && server->show_desktop) ? server->show_desktop->restore_focus_id : 0;
}

int woodland_show_desktop_hidden_count(const struct woodland_server *server)
{
    if (!server || !server->show_desktop) {
        return 0;
    }
    return count_flagged((struct woodland_server *)server);
}

/*
 * 退出 show-desktop 态但保留窗口当前的最小化状态，只摘掉归属标记。
 * 用于"新窗口出现"和"外部单独恢复某一个窗口"：之后再次触发 show-desktop
 * 会直接藏起当前桌面上的可见窗口，而不会反过来把旧窗口弹起抢焦点。
 */
static void show_desktop_abandon(struct woodland_server *server, const char *reason)
{
    struct woodland_show_desktop *sd = server ? server->show_desktop : NULL;
    if (!sd || !sd->active) {
        return;
    }
    sd->active = false;
    sd->restore_focus_id = 0;
    if (server->views.next) {
        struct woodland_view *view;
        wl_list_for_each(view, &server->views, link)
        {
            view->show_desktop_hidden = false;
        }
    }
    woodland_trace_add("show_desktop", 0, "%s", reason ? reason : "abandon");
    woodland_selfcheck_schedule(server, "show_desktop");
}

void woodland_show_desktop_note_restored(struct woodland_view *view)
{
    if (!view || !view->show_desktop_hidden) {
        return;
    }
    view->show_desktop_hidden = false;

    struct woodland_server *server = view->server;
    struct woodland_show_desktop *sd = server ? server->show_desktop : NULL;
    if (sd && sd->active) {
        show_desktop_abandon(server, "auto-exit: view restored");
    }
}

/* ==================== 还原 / 隐藏 ==================== */

/*
 * restore_focus=false 用于"切工作区"路径：还原旧工作区窗口，但目标工作区
 * 的焦点交由 woodland_workspace_switch_focus() 及其调用方决定。
 */
static bool show_desktop_restore(struct woodland_server *server, bool restore_focus)
{
    struct woodland_show_desktop *sd = server ? server->show_desktop : NULL;
    if (!sd || !sd->active || !server->views.next) {
        return false;
    }

    /*
     * 先把要还原的窗口收进快照再动手：还原会触发焦点切换与 z 序变化，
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

    if (server->cursor && server->seat && server->scene) {
        woodland_cursor_process_motion(server, 0);
    }

    woodland_trace_add("show_desktop", 0, "restore n=%d focus=%u%s", n, focus_id,
                       restore_focus ? "" : " (keep-focus)");
    woodland_selfcheck_schedule(server, "show_desktop");
    return true;
}

bool woodland_show_desktop_show(struct woodland_server *server)
{
    struct woodland_show_desktop *sd = server ? server->show_desktop : NULL;
    if (!sd || sd->active || woodland_session_lock_is_locked(server)) {
        return false;
    }
    struct woodland_workspace *workspace = server->active_workspace;
    if (!workspace || !server->views.next) {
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

    /* 收起与桌面展示冲突的交互模态/抓取状态（确认有窗口可藏再收，无操作时不打断） */
    woodland_window_menu_hide(server);
    woodland_window_switcher_cancel(server);
    if (woodland_multitask_view_is_active(server)) {
        woodland_multitask_view_close(server, false);
    }
    if (server->cursor_mode != WOODLAND_CURSOR_PASSTHROUGH) {
        woodland_cursor_reset_mode(server);
    }

    struct woodland_view *focus = woodland_focus_current(server);
    struct woodland_view *focus_candidate = NULL;
    for (i = 0; i < n; i++) {
        if (list[i] == focus) {
            focus_candidate = list[i];
            break;
        }
    }
    sd->restore_focus_id = focus_candidate ? focus_candidate->id : 0;
    sd->active = true;

    /*
     * 先藏非焦点窗口，最后再藏当前焦点窗口：避免按 z 序从顶到底依次把
     * 焦点推给下一扇待藏窗口、引发 N 次多余焦点切换与 SSD 重绘。
     */
    for (i = 0; i < n; i++) {
        if (list[i] == focus_candidate) {
            continue;
        }
        list[i]->show_desktop_hidden = true;
        woodland_view_set_minimized(list[i], true);
    }
    if (focus_candidate) {
        focus_candidate->show_desktop_hidden = true;
        woodland_view_set_minimized(focus_candidate, true);
    }
    free(list);

    /* 静止光标下原窗口已消失，重算一次指针焦点与 SSD hover，避免点击透给已藏窗口 */
    if (server->cursor && server->seat && server->scene) {
        woodland_cursor_process_motion(server, 0);
    }

    woodland_trace_add("show_desktop", 0, "show n=%d focus=%u workspace=%s", n,
                       sd->restore_focus_id, workspace->name);
    woodland_selfcheck_schedule(server, "show_desktop");
    return true;
}

bool woodland_show_desktop_hide(struct woodland_server *server)
{
    if (!server || !woodland_show_desktop_is_active(server) ||
        woodland_session_lock_is_locked(server)) {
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
    if (!sd->active || !view || !sd->server->active_workspace) {
        return;
    }
    /* 非当前工作区或非普通窗口（DDE overlay、skip_flags、通知弹窗等）不打断显示桌面 */
    if (!show_desktop_candidate(view, sd->server->active_workspace)) {
        return;
    }
    /* 用户开新窗口看它即可：退出显示桌面模式，旧窗口维持最小化、焦点留在新窗口 */
    show_desktop_abandon(sd->server, "auto-exit: new view mapped");
}

static void handle_view_unmapped(struct wl_listener *listener, void *data)
{
    struct woodland_show_desktop *sd = wl_container_of(listener, sd, view_unmapped);
    struct woodland_view *view = data;
    if (!sd->active || !view) {
        return;
    }
    if (sd->restore_focus_id == view->id) {
        sd->restore_focus_id = 0;
    }
    if (!view->show_desktop_hidden) {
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

static void handle_view_changed(struct wl_listener *listener, void *data)
{
    struct woodland_show_desktop *sd = wl_container_of(listener, sd, view_changed);
    struct woodland_view *view = data;
    if (!sd->active || !view || !view->show_desktop_hidden) {
        return;
    }
    if (view->workspace != sd->server->active_workspace) {
        /*
         * 隐藏期间窗口被挪到别的工作区（如多任务视图跨工作区拖拽）：
         * 脱离当前工作区显示桌面管辖，并在目标工作区取消最小化。
         * 先摘标记再调用 set_minimized，避免 note_restored 误退出本工作区模式。
         */
        view->show_desktop_hidden = false;
        if (sd->restore_focus_id == view->id) {
            sd->restore_focus_id = 0;
        }
        woodland_view_set_minimized(view, false);
        if (count_flagged(sd->server) == 0) {
            sd->active = false;
            sd->restore_focus_id = 0;
            woodland_trace_add("show_desktop", 0, "auto-exit: hidden view moved away");
            woodland_selfcheck_schedule(sd->server, "show_desktop");
        }
    }
}

static void handle_workspace_changed(struct wl_listener *listener, void *data)
{
    struct woodland_show_desktop *sd = wl_container_of(listener, sd, workspace_changed);
    (void)data;
    if (!sd->active) {
        return;
    }
    /* 换工作区：还原旧工作区窗口，但目标工作区的焦点由 switch_focus 及其调用方决定 */
    show_desktop_restore(sd->server, false);
}

/* ==================== 生命周期 ==================== */

bool woodland_show_desktop_init(struct woodland_server *server)
{
    if (!server) {
        return false;
    }
    if (server->show_desktop) {
        return true;
    }
    struct woodland_show_desktop *sd = calloc(1, sizeof(*sd));
    if (!sd) {
        return false;
    }
    sd->server = server;
    server->show_desktop = sd;

    /* 单测可能绕过 shell_init / workspace_init，缺省信号先按需初始化 */
    if (!server->view_mapped.listener_list.next) {
        wl_signal_init(&server->view_mapped);
    }
    if (!server->view_unmapped.listener_list.next) {
        wl_signal_init(&server->view_unmapped);
    }
    if (!server->view_changed.listener_list.next) {
        wl_signal_init(&server->view_changed);
    }
    /*
     * workspace_init 排在 shell_init 之后：信号还没初始化过就先建，后续
     * workspace_init 会保留这条监听链表（同 window_switcher 的做法）。
     */
    if (!server->workspace_changed.listener_list.next) {
        wl_signal_init(&server->workspace_changed);
    }

    /*
     * 四条信号维护模式退出与跨工作区迁出的一致性，交给本模块自己收尾，
     * 省得在 shell.c / workspace.c 的路径里到处插判断。
     */
    woodland_listener_connect(&sd->view_mapped, &server->view_mapped, handle_view_mapped,
                              "show_desktop.view_mapped");
    woodland_listener_connect(&sd->view_unmapped, &server->view_unmapped, handle_view_unmapped,
                              "show_desktop.view_unmapped");
    woodland_listener_connect(&sd->view_changed, &server->view_changed, handle_view_changed,
                              "show_desktop.view_changed");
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
    wl_list_remove(&sd->view_changed.link);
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
