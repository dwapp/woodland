// SPDX-License-Identifier: GPL-2.0-only
/*
 * 显示桌面（show-desktop）状态机单测：
 *   1. 候选窗口过滤（空工作区、已最小化、DDE overlay、skip_flags、置顶窗口）；
 *   2. 批量隐藏不引发 N 次焦点多米诺级联，还原后焦点回到原窗口；
 *   3. 手动最小化窗口隔离：显示桌面不纳管、还原时不顺手拉起；
 *   4. 外部单独恢复某个被藏窗口：立刻退出模式并维持其余窗口最小化；
 *   5. 新窗口映射：非候选窗口不打断；当前工作区普通窗口出现时退出并保焦点；
 *   6. 隐藏期间销毁（清理失效 restore_focus_id、最后一个销毁时自动退出）；
 *   7. 隐藏期间跨工作区迁出（摘标记并在目标工作区恢复可见、迁空时自动退出）；
 *   8. 切工作区还原旧工作区窗口且不误抢/重复触发目标工作区焦点；
 *   9. 锁屏守卫与交互模态（窗口菜单、切换器、多任务视图、抓取状态）清理；
 *  10. 幂等初始化、JSON 状态导出与激活态析构。
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/addon.h>

#include "focus.h"
#include "icon.h"
#include "layer.h"
#include "multitask_view.h"
#include "output.h"
#include "scene.h"
#include "selfcheck.h"
#include "session_lock.h"
#include "show_desktop.h"
#include "trace.h"
#include "util/json.h"
#include "view.h"
#include "window_menu.h"
#include "window_switcher.h"
#include "woodland.h"
#include "workspace.h"

#include "harness.h"

struct test_xdg_view {
    struct woodland_view view;
    struct wlr_xdg_toplevel toplevel;
    struct wlr_xdg_surface xdg_surface;
    struct wlr_surface surface;
};

static void assert_selfcheck_ok(struct woodland_server *server, const char *stage)
{
    struct woodland_check checks[WOODLAND_SELFCHECK_MAX];
    int n = woodland_selfcheck_collect(server, checks, WOODLAND_SELFCHECK_MAX);
    assert(n > 0);
    for (int i = 0; i < n; i++) {
        if (!checks[i].ok) {
            fprintf(stderr, "self-check %s failed at %s: expected %s, got %s\n",
                    checks[i].name, stage, checks[i].expected, checks[i].actual);
            assert(0);
        }
    }
}

static void init_fake_view(struct test_xdg_view *tv, struct woodland_server *server,
                           struct woodland_workspace *ws, uint32_t id,
                           int x, int y, int w, int h, const char *title)
{
    memset(tv, 0, sizeof(*tv));
    tv->view.id = id;
    tv->view.server = server;
    tv->view.type = WOODLAND_VIEW_XDG;
    tv->view.xdg_toplevel = &tv->toplevel;
    tv->view.workspace = ws;
    tv->view.mapped = true;
    tv->view.placed = true;
    tv->view.deco_csd = true;
    tv->view.title = title ? strdup(title) : NULL;

    tv->toplevel.base = &tv->xdg_surface;
    tv->xdg_surface.surface = &tv->surface;
    tv->xdg_surface.role = WLR_XDG_SURFACE_ROLE_TOPLEVEL;
    tv->xdg_surface.toplevel = &tv->toplevel;
    tv->xdg_surface.geometry = (struct wlr_box){.x = 0, .y = 0, .width = w, .height = h};
    wl_list_init(&tv->xdg_surface.popups);

    wlr_addon_set_init(&tv->surface.addons);
    wl_signal_init(&tv->surface.events.commit);
    wl_signal_init(&tv->surface.events.new_subsurface);
    wl_signal_init(&tv->surface.events.destroy);
    wl_list_init(&tv->surface.current.subsurfaces_below);
    wl_list_init(&tv->surface.current.subsurfaces_above);

    tv->view.scene_tree = wlr_scene_tree_create(ws->tree);
    assert(tv->view.scene_tree != NULL);
    tv->view.scene_tree->node.data = &tv->view;
    tv->xdg_surface.data = tv->view.scene_tree;
    wlr_scene_node_set_position(&tv->view.scene_tree->node, x, y);

    wl_list_insert(&server->views, &tv->view.link);
}

static void fini_fake_view(struct test_xdg_view *tv)
{
    if (tv->view.link.prev && tv->view.link.next) {
        wl_list_remove(&tv->view.link);
    }
    if (tv->view.scene_tree) {
        wlr_scene_node_destroy(&tv->view.scene_tree->node);
        tv->view.scene_tree = NULL;
    }
    free(tv->view.title);
    tv->view.title = NULL;
    wlr_addon_set_finish(&tv->surface.addons);
}

static void simulate_unmap(struct woodland_server *server, struct test_xdg_view *tv)
{
    wl_signal_emit_mutable(&server->view_unmapped, &tv->view);
    bool was_focused = (server->focused_view == &tv->view);
    if (was_focused) {
        woodland_focus_none(server);
    }
    tv->view.mapped = false;
    wl_list_remove(&tv->view.link);
    if (was_focused) {
        woodland_focus_fallback(server);
    }
}

static void expect_status_substr(struct woodland_server *server, const char *substr)
{
    struct woodland_json json;
    woodland_json_init(&json);
    woodland_show_desktop_status(server, &json);
    const char *s = woodland_json_data(&json);
    assert(s != NULL);
    if (strstr(s, substr) == NULL) {
        fprintf(stderr, "status %s missing expected %s\n", s, substr);
        assert(0);
    }
    woodland_json_finish(&json);
}

int main(void)
{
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

    wl_list_init(&server.views);
    wl_list_init(&server.workspaces);
    wl_signal_init(&server.view_mapped);
    wl_signal_init(&server.view_unmapped);
    wl_signal_init(&server.view_changed);
    wl_signal_init(&server.workspace_changed);

    assert(woodland_output_init(&server));
    struct wlr_output *out = wlr_headless_add_output(server.backend, 1280, 720);
    assert(out != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out);

    assert(woodland_layer_init(&server));
    server.seat = wlr_seat_create(server.display, "seat0");
    assert(server.seat);
    server.cursor = wlr_cursor_create();
    assert(server.cursor);
    wlr_cursor_attach_output_layout(server.cursor, server.output_layout);

    struct woodland_session_lock fake_lock = {0};
    fake_lock.server = &server;
    wl_signal_init(&fake_lock.lock_changed);
    server.session_lock = &fake_lock;

    struct woodland_workspace ws1 = {
        .server = &server,
        .name = "1",
        .tree = wlr_scene_tree_create(&server.scene->tree),
    };
    struct woodland_workspace ws2 = {
        .server = &server,
        .name = "2",
        .tree = wlr_scene_tree_create(&server.scene->tree),
    };
    assert(ws1.tree && ws2.tree);
    wlr_scene_node_set_enabled(&ws2.tree->node, false);
    wl_list_insert(server.workspaces.prev, &ws1.link);
    wl_list_insert(server.workspaces.prev, &ws2.link);

    /* 显示桌面会按组隐藏活动工作区里的窗口，两个工作区挂进同一个组 */
    struct woodland_workspace_group wsg = {0};
    test_workspace_group_init(&server, &wsg);
    test_workspace_attach(&wsg, &ws1);
    test_workspace_attach(&wsg, &ws2);
    assert(server.active_workspace == &ws1);

    assert(woodland_window_menu_init(&server));
    assert(woodland_multitask_view_init(&server));
    assert(woodland_window_switcher_init(&server));
    assert(woodland_show_desktop_init(&server));
    /* 重复 init 幂等 */
    assert(woodland_show_desktop_init(&server));
    expect_status_substr(&server, "\"available\":true");
    expect_status_substr(&server, "\"active\":false");
    expect_status_substr(&server, "\"hidden_count\":0");

    /* ---------- 1. 空工作区与非候选窗口过滤 ---------- */
    assert(!woodland_show_desktop_show(&server));
    assert(!woodland_show_desktop_hide(&server));
    assert(!woodland_show_desktop_toggle(&server));

    struct test_xdg_view v_overlay, v_skip, v_manual, v_ws2;
    init_fake_view(&v_overlay, &server, &ws1, 10, 10, 10, 200, 100, "overlay");
    v_overlay.view.dde_shell.active = true;
    v_overlay.view.dde_shell.role = WOODLAND_DDE_SHELL_ROLE_OVERLAY;
    v_overlay.view.dde_shell.accept_keyboard_focus = false;

    init_fake_view(&v_skip, &server, &ws1, 11, 20, 20, 200, 100, "skip");
    v_skip.view.dde_shell.active = true;
    v_skip.view.dde_shell.role = WOODLAND_DDE_SHELL_ROLE_NORMAL;
    v_skip.view.dde_shell.skip_flags = WOODLAND_DDE_SHELL_SKIP_FLAG_DOCK_PREVIEW;

    init_fake_view(&v_manual, &server, &ws1, 12, 30, 30, 200, 100, "manual-min");
    woodland_view_set_minimized(&v_manual.view, true);

    init_fake_view(&v_ws2, &server, &ws2, 13, 40, 40, 200, 100, "other-ws");

    /* 只有 overlay / skip_flags / 手动最小化 / 他工作区视图：仍算无窗口可藏 */
    assert(!woodland_show_desktop_show(&server));
    assert(!woodland_show_desktop_is_active(&server));

    /* ---------- 2. 正常 3 窗口（含置顶）：无焦点级联、精准还原 ---------- */
    struct test_xdg_view v1, v2, v_aot;
    init_fake_view(&v1, &server, &ws1, 1, 50, 50, 400, 300, "win-one");
    init_fake_view(&v2, &server, &ws1, 2, 120, 90, 400, 300, "win-two");
    init_fake_view(&v_aot, &server, &ws1, 3, 200, 120, 300, 200, "dde-aot");
    v_aot.view.dde_shell.active = true;
    v_aot.view.dde_shell.role = WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP;
    v_aot.view.dde_shell.accept_keyboard_focus = true;
    v_aot.view.always_on_top = true;

    woodland_focus_view(&v2.view, true);
    assert(server.focused_view == &v2.view);
    assert_selfcheck_ok(&server, "before show");

    /* 清除并开启轨迹，确认隐藏过程没有给非焦点候选发过一次 focus */
    woodland_trace_init(true);
    assert(woodland_show_desktop_show(&server));
    assert(woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 3);
    assert(woodland_show_desktop_restore_focus_id(&server) == v2.view.id);
    assert(!woodland_trace_has_match("focus", v1.view.id, true, NULL));
    assert(!woodland_trace_has_match("focus", v_aot.view.id, true, NULL));
    assert(woodland_view_is_minimized(&v1.view) && v1.view.show_desktop_hidden);
    assert(woodland_view_is_minimized(&v2.view) && v2.view.show_desktop_hidden);
    assert(woodland_view_is_minimized(&v_aot.view) && v_aot.view.show_desktop_hidden);
    /* 非候选保持原样 */
    assert(!woodland_view_is_minimized(&v_overlay.view) && !v_overlay.view.show_desktop_hidden);
    assert(!woodland_view_is_minimized(&v_skip.view) && !v_skip.view.show_desktop_hidden);
    assert(woodland_view_is_minimized(&v_manual.view) && !v_manual.view.show_desktop_hidden);
    assert(!woodland_view_is_minimized(&v_ws2.view) && !v_ws2.view.show_desktop_hidden);
    assert(server.focused_view == NULL);
    expect_status_substr(&server, "\"active\":true");
    expect_status_substr(&server, "\"hidden_count\":3");
    expect_status_substr(&server, "\"restore_focus\":2");
    assert_selfcheck_ok(&server, "during show");
    woodland_trace_finish();

    /* 重复 show 拒绝 */
    assert(!woodland_show_desktop_show(&server));

    /* 还原：全部恢复、手动最小化保持最小化、焦点归位 v2 */
    assert(woodland_show_desktop_hide(&server));
    assert(!woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 0);
    assert(woodland_show_desktop_restore_focus_id(&server) == 0);
    assert(!woodland_view_is_minimized(&v1.view) && !v1.view.show_desktop_hidden);
    assert(!woodland_view_is_minimized(&v2.view) && !v2.view.show_desktop_hidden);
    assert(!woodland_view_is_minimized(&v_aot.view) && !v_aot.view.show_desktop_hidden);
    assert(woodland_view_is_minimized(&v_manual.view));
    assert(server.focused_view == &v2.view);
    assert_selfcheck_ok(&server, "after hide");

    /* 重复 hide 拒绝 */
    assert(!woodland_show_desktop_hide(&server));

    /* ---------- 3. 外部单独恢复其中一扇：立刻退出并维持其余最小化 ---------- */
    assert(woodland_show_desktop_toggle(&server));
    assert(woodland_show_desktop_is_active(&server));
    woodland_view_set_minimized(&v1.view, false);
    assert(!woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 0);
    assert(woodland_show_desktop_restore_focus_id(&server) == 0);
    assert(!v1.view.show_desktop_hidden);
    assert(!v2.view.show_desktop_hidden && woodland_view_is_minimized(&v2.view));
    assert(!v_aot.view.show_desktop_hidden && woodland_view_is_minimized(&v_aot.view));
    assert_selfcheck_ok(&server, "after single restore");

    /* 下一次 toggle 应重新隐藏桌面上的 v1，而不是反过来拉起 v2 */
    assert(woodland_show_desktop_toggle(&server));
    assert(woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 1);
    assert(v1.view.show_desktop_hidden && woodland_view_is_minimized(&v1.view));
    assert(!v2.view.show_desktop_hidden && woodland_view_is_minimized(&v2.view));
    assert(woodland_show_desktop_hide(&server));
    woodland_view_set_minimized(&v2.view, false);
    woodland_view_set_minimized(&v_aot.view, false);
    assert_selfcheck_ok(&server, "after toggle after single restore");

    /* ---------- 4. 新窗口映射：非候选不打断，普通窗口退出并保留焦点 ---------- */
    woodland_focus_view(&v2.view, true);
    assert(woodland_show_desktop_show(&server));
    assert(woodland_show_desktop_is_active(&server));

    /* 非候选（DDE overlay / skip_flags / 他工作区）发 view_mapped 不打断 */
    wl_signal_emit_mutable(&server.view_mapped, &v_overlay.view);
    wl_signal_emit_mutable(&server.view_mapped, &v_skip.view);
    wl_signal_emit_mutable(&server.view_mapped, &v_ws2.view);
    assert(woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 3);

    /* 当前工作区映射新普通窗口：退出模式，旧窗口维持最小化，新窗口保持焦点 */
    struct test_xdg_view v_new;
    init_fake_view(&v_new, &server, &ws1, 4, 80, 80, 320, 240, "new-win");
    woodland_focus_view(&v_new.view, true);
    wl_signal_emit_mutable(&server.view_mapped, &v_new.view);
    assert(!woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 0);
    assert(server.focused_view == &v_new.view);
    assert(woodland_view_is_minimized(&v1.view) && !v1.view.show_desktop_hidden);
    assert(woodland_view_is_minimized(&v2.view) && !v2.view.show_desktop_hidden);
    assert_selfcheck_ok(&server, "after new view mapped");

    woodland_focus_none(&server);
    fini_fake_view(&v_new);
    woodland_view_set_minimized(&v1.view, false);
    woodland_view_set_minimized(&v2.view, false);
    woodland_view_set_minimized(&v_aot.view, false);

    /* ---------- 5. 隐藏期间视图被销毁 / unmap ---------- */
    woodland_focus_view(&v2.view, true);
    assert(woodland_show_desktop_show(&server));
    assert(woodland_show_desktop_restore_focus_id(&server) == v2.view.id);

    /* 原焦点窗口销毁：restore_focus_id 清零，其余仍藏着 */
    simulate_unmap(&server, &v2);
    assert(woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_restore_focus_id(&server) == 0);
    assert(woodland_show_desktop_hidden_count(&server) == 2);
    assert_selfcheck_ok(&server, "after focus view unmapped while hidden");

    /* 再还原：焦点应回退到剩余恢复窗口（而不是崩溃） */
    assert(woodland_show_desktop_hide(&server));
    assert(server.focused_view == &v1.view || server.focused_view == &v_aot.view);
    assert_selfcheck_ok(&server, "after hide with fallback");

    /* 最后一个被藏窗口销毁：自动退出 */
    simulate_unmap(&server, &v_aot);
    assert(woodland_show_desktop_show(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 1);
    simulate_unmap(&server, &v1);
    assert(!woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 0);
    assert(woodland_show_desktop_restore_focus_id(&server) == 0);
    assert_selfcheck_ok(&server, "after last hidden view unmapped");

    /* 恢复 v1 / v2 / v_aot 参与后续测试 */
    v1.view.mapped = true;
    v2.view.mapped = true;
    v_aot.view.mapped = true;
    wl_list_insert(&server.views, &v1.view.link);
    wl_list_insert(&server.views, &v2.view.link);
    wl_list_insert(&server.views, &v_aot.view.link);
    woodland_view_set_minimized(&v1.view, false);
    woodland_view_set_minimized(&v2.view, false);
    woodland_view_set_minimized(&v_aot.view, false);

    /* ---------- 6. 隐藏期间窗口跨工作区迁出 ---------- */
    woodland_focus_view(&v1.view, true);
    assert(woodland_show_desktop_show(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 3);

    woodland_workspace_move_view(&v1.view, &ws2);
    wl_signal_emit_mutable(&server.view_changed, &v1.view);
    assert(!v1.view.show_desktop_hidden);
    assert(!woodland_view_is_minimized(&v1.view));
    assert(woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 2);
    assert(woodland_show_desktop_restore_focus_id(&server) == 0);
    assert_selfcheck_ok(&server, "after moving one hidden view to ws2");

    /* 把剩下的也迁走：自动退出 */
    woodland_workspace_move_view(&v2.view, &ws2);
    wl_signal_emit_mutable(&server.view_changed, &v2.view);
    woodland_workspace_move_view(&v_aot.view, &ws2);
    wl_signal_emit_mutable(&server.view_changed, &v_aot.view);
    assert(!woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 0);
    assert_selfcheck_ok(&server, "after moving all hidden views away");

    /* 搬回 ws1 */
    woodland_workspace_move_view(&v1.view, &ws1);
    woodland_workspace_move_view(&v2.view, &ws1);
    woodland_workspace_move_view(&v_aot.view, &ws1);

    /* ---------- 7. 切工作区自动退出：不误抢或重复回退焦点 ---------- */
    woodland_focus_view(&v2.view, true);
    assert(woodland_show_desktop_show(&server));
    /* restore_focus=false 切换（如 focus_view 跨区）：workspace_changed 不应调用 focus_fallback */
    woodland_workspace_switch_focus(&server, &ws2, false);
    assert(!woodland_show_desktop_is_active(&server));
    assert(!woodland_view_is_minimized(&v1.view));
    assert(!woodland_view_is_minimized(&v2.view));
    assert(server.focused_view == NULL);
    assert_selfcheck_ok(&server, "after switch_focus(false)");

    /* 切回 ws1（restore_focus=true），再试 normal switch -> ws2 焦点落到 ws2 的 v_ws2 */
    woodland_workspace_switch(&server, &ws1);
    woodland_focus_view(&v2.view, true);
    assert(woodland_show_desktop_show(&server));
    woodland_workspace_switch(&server, &ws2);
    assert(!woodland_show_desktop_is_active(&server));
    assert(!woodland_view_is_minimized(&v1.view));
    assert(!woodland_view_is_minimized(&v2.view));
    assert(server.focused_view == &v_ws2.view);
    assert_selfcheck_ok(&server, "after normal workspace switch");
    woodland_workspace_switch(&server, &ws1);

    /* ---------- 8. 锁屏守卫与交互模态清理 ---------- */
    woodland_focus_view(&v2.view, true);
    fake_lock.locked = true;
    assert(!woodland_show_desktop_show(&server));
    assert(!woodland_show_desktop_is_active(&server));
    fake_lock.locked = false;

    assert(woodland_show_desktop_show(&server));
    fake_lock.locked = true;
    assert(!woodland_show_desktop_hide(&server));
    assert(woodland_show_desktop_is_active(&server));
    fake_lock.locked = false;
    assert(woodland_show_desktop_hide(&server));

    /* 激活窗口菜单、切换器、多任务视图与拖拽模式：空工作区不误关，有候选时统一收起 */
    woodland_window_menu_show(&v2.view, 150, 80);
    assert(woodland_window_menu_is_active(&server));
    assert(woodland_show_desktop_show(&server));
    assert(!woodland_window_menu_is_active(&server));
    assert(woodland_show_desktop_hide(&server));

    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_is_active(&server));
    assert(woodland_show_desktop_show(&server));
    assert(!woodland_window_switcher_is_active(&server));
    assert(woodland_show_desktop_hide(&server));

    woodland_multitask_view_open(&server);
    assert(woodland_multitask_view_is_active(&server));
    assert(woodland_show_desktop_show(&server));
    assert(!woodland_multitask_view_is_active(&server));
    assert(woodland_show_desktop_hide(&server));

    server.cursor_mode = WOODLAND_CURSOR_MOVE;
    server.grabbed_view = &v2.view;
    assert(woodland_show_desktop_show(&server));
    assert(server.cursor_mode == WOODLAND_CURSOR_PASSTHROUGH);
    assert(server.grabbed_view == NULL);
    assert_selfcheck_ok(&server, "after modal & grab cleanup");

    /* 切到一个只有手动最小化/空候选的工作区，确认无候选时不会误关菜单 */
    assert(woodland_show_desktop_hide(&server));
    woodland_workspace_switch(&server, &ws2);
    woodland_window_menu_show(&v_ws2.view, 60, 60);
    assert(woodland_window_menu_is_active(&server));
    woodland_view_set_minimized(&v_ws2.view, true);
    assert(!woodland_show_desktop_show(&server));
    assert(woodland_window_menu_is_active(&server));
    woodland_window_menu_hide(&server);
    woodland_view_set_minimized(&v_ws2.view, false);
    woodland_workspace_switch(&server, &ws1);

    /* ---------- 9. 激活状态下销毁模块不崩溃且清理干净 ---------- */
    assert(woodland_show_desktop_show(&server));
    assert(woodland_show_desktop_is_active(&server));
    woodland_show_desktop_finish(&server);
    assert(server.show_desktop == NULL);
    assert(!woodland_show_desktop_is_active(&server));
    assert(woodland_show_desktop_hidden_count(&server) == 0);
    assert(woodland_show_desktop_restore_focus_id(&server) == 0);

    woodland_focus_none(&server);
    fini_fake_view(&v_aot);
    fini_fake_view(&v2);
    fini_fake_view(&v1);
    fini_fake_view(&v_ws2);
    fini_fake_view(&v_manual);
    fini_fake_view(&v_skip);
    fini_fake_view(&v_overlay);

    woodland_window_switcher_finish(&server);
    woodland_icon_cache_finish();
    woodland_multitask_view_finish(&server);
    woodland_window_menu_finish(&server);
    server.session_lock = NULL;

    wlr_cursor_destroy(server.cursor);
    woodland_layer_finish(&server);
    woodland_output_finish(&server);
    wlr_scene_node_destroy(&server.scene->tree.node);
    wlr_allocator_destroy(server.allocator);
    wlr_renderer_destroy(server.renderer);
    wlr_backend_destroy(server.backend);
    wl_display_destroy(server.display);
    return 0;
}
