// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <linux/input-event-codes.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include "scene.h"
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/edges.h>
#include <xkbcommon/xkbcommon.h>

#include "cursor.h"
#include "input_config.h"
#include "output.h"
#include "protocol_core.h"
#include "seat.h"
#include "touch.h"
#include "ssd.h"
#include "view.h"
#include "shell.h"
#include "window_switcher.h"
#include "woodland.h"
#include "workspace.h"

#ifdef TEST_SEAT_HAS_SHORTCUT_CLIENT
#include <wayland-client.h>
#include "test-seat-treeland-shortcut-manager-unstable-v3-client-protocol.h"
#endif

/*
 * VT 切换键识别（XF86Switch_VT_1..12 → 1..12）。
 *
 * 这是唯一的回归点：段内等差映射必须一格不差，段外一律 0——
 * 多认一格就会把普通功能键当 VT 键吞掉，少认一格就是按了没反应。
 */
/*
 * 三态布尔的重配动作。
 *
 * 回归点：曾用一个 bool 兼表“要不要写”与“写开还是写关”，于是显式 false
 * 与“删掉这个键”走了同一分支。在默认开启 dwt 的触摸板上写 dwt = false，
 * 实现会去读默认值（开启）写回去，用户的显式关闭被吞掉。
 */
static void test_touchpad_tri_action(void)
{
    /* 显式写：写的就是用户要的值，不能被当成回落默认 */
    assert(woodland_touchpad_tri_action(WOODLAND_TRI_TRUE, WOODLAND_TRI_UNSET) ==
           TOUCHPAD_WRITE_ON);
    assert(woodland_touchpad_tri_action(WOODLAND_TRI_FALSE, WOODLAND_TRI_UNSET) ==
           TOUCHPAD_WRITE_OFF);
    /* 已配置为 true 再改成 false：仍是显式关闭 */
    assert(woodland_touchpad_tri_action(WOODLAND_TRI_FALSE, WOODLAND_TRI_TRUE) ==
           TOUCHPAD_WRITE_OFF);
    assert(woodland_touchpad_tri_action(WOODLAND_TRI_TRUE, WOODLAND_TRI_FALSE) ==
           TOUCHPAD_WRITE_ON);

    /* 删掉键（UNSET）：只有上次写过才回落默认 */
    assert(woodland_touchpad_tri_action(WOODLAND_TRI_UNSET, WOODLAND_TRI_TRUE) ==
           TOUCHPAD_RESET_DEFAULT);
    assert(woodland_touchpad_tri_action(WOODLAND_TRI_UNSET, WOODLAND_TRI_FALSE) ==
           TOUCHPAD_RESET_DEFAULT);
    /* 从没写过：不碰设备 */
    assert(woodland_touchpad_tri_action(WOODLAND_TRI_UNSET, WOODLAND_TRI_UNSET) ==
           TOUCHPAD_WRITE_SKIP);
}

static void test_vt_from_keysym(void)
{
    for (unsigned vt = 1; vt <= 12; vt++) {
        xkb_keysym_t sym = XKB_KEY_XF86Switch_VT_1 + (vt - 1);
        assert(woodland_seat_vt_from_keysym(sym) == vt);
    }
    /* 段前一格 / 段后一格 / 普通功能键 / 零值都不是 VT 键 */
    assert(woodland_seat_vt_from_keysym(XKB_KEY_XF86Switch_VT_1 - 1) == 0);
    assert(woodland_seat_vt_from_keysym(XKB_KEY_XF86Switch_VT_12 + 1) == 0);
    assert(woodland_seat_vt_from_keysym(XKB_KEY_F1) == 0);
    assert(woodland_seat_vt_from_keysym(XKB_KEY_Escape) == 0);
    assert(woodland_seat_vt_from_keysym(0) == 0);
}

/*
 * SSD 边框 resize 抓取区与下层窗口 Z 序裁决：
 *   1. 上层视图 A 的外扩 resize 抓取区落在下层视图 B 的客户端 surface 上时，
 *      即使 surface_view == B，也必须命中 A 的 SSD；
 *   2. 若 B 位于 A 之上（surface_view == B），A 的 SSD 不得抢走 B 的命中；
 *   3. 最小化或非活动工作区的上层视图 C 不应拦截命中。
 */
static void test_cursor_ssd_at_z_order(struct woodland_server *server)
{
    struct wlr_xdg_surface base_a = {0};
    base_a.geometry = (struct wlr_box){.x = 0, .y = 0, .width = 200, .height = 150};
    struct wlr_xdg_toplevel top_a = {.base = &base_a};

    struct wlr_xdg_surface base_b = {0};
    base_b.geometry = (struct wlr_box){.x = 0, .y = 0, .width = 400, .height = 300};
    struct wlr_xdg_toplevel top_b = {.base = &base_b};

    struct woodland_view view_a = {0};
    view_a.server = server;
    view_a.xdg_toplevel = &top_a;
    view_a.mapped = true;
    view_a.workspace = server->active_workspace;
    view_a.scene_tree = wlr_scene_tree_create(&server->scene->tree);
    assert(view_a.scene_tree);
    wlr_scene_node_set_position(&view_a.scene_tree->node, 100, 100);
    woodland_ssd_create(&view_a);
    assert(view_a.ssd != NULL);

    struct woodland_view view_b = {0};
    view_b.server = server;
    view_b.xdg_toplevel = &top_b;
    view_b.mapped = true;
    view_b.workspace = server->active_workspace;
    view_b.scene_tree = wlr_scene_tree_create(&server->scene->tree);
    assert(view_b.scene_tree);
    wlr_scene_node_set_position(&view_b.scene_tree->node, 50, 50);
    woodland_ssd_create(&view_b);
    assert(view_b.ssd != NULL);

    /* server->views 链表按从顶到底排列：A 在 B 之上 */
    wl_list_insert(&server->views, &view_b.link);
    wl_list_insert(&server->views, &view_a.link);

    /* 坐标 (96, 150) 处于 A 左边框向外 4px 的 resize 抓取区，同时也在 B 内容区内 */
    enum woodland_ssd_part part = WOODLAND_SSD_NONE;
    uint32_t edges = 0;
    struct woodland_view *hit =
        woodland_cursor_ssd_at(server, &view_b, 96.0, 150.0, &part, &edges);
    assert(hit == &view_a);
    assert(part == WOODLAND_SSD_BORDER_LEFT);
    assert(edges == WLR_EDGE_LEFT);

    /* 调换 Z 序：B 在 A 之上时，B 的客户端 surface 必须优先于下层 A 的 SSD */
    wl_list_remove(&view_b.link);
    wl_list_insert(&server->views, &view_b.link);
    part = WOODLAND_SSD_NONE;
    edges = 0;
    hit = woodland_cursor_ssd_at(server, &view_b, 96.0, 150.0, &part, &edges);
    assert(hit == NULL);

    /* 把 A 放回最上层，但设为最小化：不应再拦截 B */
    wl_list_remove(&view_a.link);
    wl_list_insert(&server->views, &view_a.link);
    view_a.presentation.minimized = true;
    hit = woodland_cursor_ssd_at(server, &view_b, 96.0, 150.0, &part, &edges);
    assert(hit == NULL);

    /* 恢复链表与释放临时节点 */
    wl_list_remove(&view_a.link);
    wl_list_remove(&view_b.link);
    woodland_ssd_destroy(&view_a);
    woodland_ssd_destroy(&view_b);
    wlr_scene_node_destroy(&view_a.scene_tree->node);
    wlr_scene_node_destroy(&view_b.scene_tree->node);
}

static void test_surface_blocks_ssd(struct woodland_server *server)
{
    assert(!woodland_cursor_surface_blocks_ssd(server, NULL, 0, 0));
}

/*
 * 触摸模块的生命周期与 capabilities：
 *   - finish 对「只做过 wl_list_init、从没 init 过」的 server 必须安全（server_init
 *     早期失败后 main 仍会调 server_finish），且可重复调用；
 *   - capabilities 随 touch 设备有无切换，pointer 恒在。
 */
static void test_touch_lifecycle_and_caps(struct woodland_server *server)
{
    struct woodland_server bare = {0};
    wl_list_init(&bare.touch_devices);
    wl_list_init(&bare.touch_points);
    woodland_touch_finish(&bare);
    woodland_touch_finish(&bare);
    woodland_seat_update_capabilities(&bare); /* seat 为空：直接返回 */

    woodland_seat_update_capabilities(server);
    assert(server->seat->capabilities & WL_SEAT_CAPABILITY_POINTER);
    assert(!(server->seat->capabilities & WL_SEAT_CAPABILITY_TOUCH));

    struct wl_list fake;
    wl_list_insert(&server->touch_devices, &fake);
    woodland_seat_update_capabilities(server);
    assert(server->seat->capabilities & WL_SEAT_CAPABILITY_TOUCH);
    wl_list_remove(&fake);
    woodland_seat_update_capabilities(server);
    assert(!(server->seat->capabilities & WL_SEAT_CAPABILITY_TOUCH));

    /* init/finish 成对，finish 后再 finish 不炸 */
    woodland_touch_init(server);
    woodland_touch_finish(server);
    woodland_touch_finish(server);
}

#ifdef TEST_SEAT_HAS_SHORTCUT_CLIENT
struct seat_sc_client {
    struct treeland_shortcut_manager_v3 *mgr;
    int activated_count;
    int failure_count;
};

static void seat_sc_activated(void *data, struct treeland_shortcut_manager_v3 *mgr,
                              const char *name, uint32_t flags)
{
    struct seat_sc_client *st = data;
    (void)mgr;
    (void)name;
    (void)flags;
    st->activated_count++;
}

static void seat_sc_bind_failure(void *data, struct treeland_shortcut_manager_v3 *mgr,
                                 const char *name, uint32_t error)
{
    struct seat_sc_client *st = data;
    (void)mgr;
    (void)name;
    (void)error;
    st->failure_count++;
}

static const struct treeland_shortcut_manager_v3_listener seat_sc_listener = {
    .activated = seat_sc_activated,
    .bind_failure = seat_sc_bind_failure,
};

static void seat_sc_registry_global(void *data, struct wl_registry *registry, uint32_t name,
                                    const char *interface, uint32_t version)
{
    struct seat_sc_client *st = data;
    if (strcmp(interface, treeland_shortcut_manager_v3_interface.name) == 0) {
        st->mgr = wl_registry_bind(registry, name, &treeland_shortcut_manager_v3_interface, 1);
        treeland_shortcut_manager_v3_add_listener(st->mgr, &seat_sc_listener, st);
    }
    (void)version;
}

static void seat_sc_registry_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener seat_sc_registry_listener = {
    .global = seat_sc_registry_global,
    .global_remove = seat_sc_registry_remove,
};

static void seat_sc_sync_done(void *data, struct wl_callback *cb, uint32_t serial)
{
    *(bool *)data = true;
    wl_callback_destroy(cb);
    (void)serial;
}

static const struct wl_callback_listener seat_sc_sync_listener = {
    .done = seat_sc_sync_done,
};

static void seat_sc_roundtrip(struct woodland_server *server, struct wl_display *cdisp)
{
    bool done = false;
    struct wl_callback *cb = wl_display_sync(cdisp);
    assert(cb != NULL);
    wl_callback_add_listener(cb, &seat_sc_sync_listener, &done);
    while (!done) {
        assert(wl_display_get_error(cdisp) == 0);
        wl_display_flush(cdisp);
        wl_event_loop_dispatch(server->event_loop, 0);
        wl_display_flush_clients(server->display);
        wl_display_dispatch_pending(cdisp);
        if (!done) {
            wl_display_prepare_read(cdisp);
            wl_display_flush(cdisp);
            wl_event_loop_dispatch(server->event_loop, 0);
            wl_display_flush_clients(server->display);
            wl_display_read_events(cdisp);
            wl_display_dispatch_pending(cdisp);
        }
    }
}

static const struct wlr_keyboard_impl test_kb_impl = {
    .name = "test-seat-keyboard",
};

static void emit_kb_key(struct wlr_keyboard *kb, uint32_t keycode, bool pressed, uint32_t time_ms)
{
    struct wlr_keyboard_key_event ev = {
        .time_msec = time_ms,
        .keycode = keycode,
        .update_state = true,
        .state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED,
    };
    wlr_keyboard_notify_key(kb, &ev);
}

/*
 * 回归测试（Qodo PR #191 finding #2 & #3）：
 *   #2 第二块键盘按住无关 Ctrl 时，第一块键盘按 Alt+Tab 并松开 Alt 必须立刻提交，
 *      不得把另一块键盘的 Ctrl 并入 trigger_mods；
 *   #3 evdev keycode >= 256（如 KEY_SELECT -> XF86Select）连发两次 press 不带
 *      release 时，仅带 KEY_PRESS 的绑定只能触发一次（第二次识别为 repeat）。
 */
static void test_multi_keyboard_and_high_keycode_repeat(struct woodland_server *server)
{
    assert(woodland_protocol_init(server));

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    struct wl_client *sclient = wl_client_create(server->display, fds[0]);
    assert(sclient != NULL);
    struct wl_display *cdisp = wl_display_connect_to_fd(fds[1]);
    assert(cdisp != NULL);

    struct seat_sc_client st = {0};
    struct wl_registry *reg = wl_display_get_registry(cdisp);
    wl_registry_add_listener(reg, &seat_sc_registry_listener, &st);
    seat_sc_roundtrip(server, cdisp);
    assert(st.mgr != NULL);

    treeland_shortcut_manager_v3_acquire(st.mgr);
    treeland_shortcut_manager_v3_bind_key(
        st.mgr, "switch-next", "Alt+Tab",
        TREELAND_SHORTCUT_MANAGER_V3_KEYBIND_FLAG_KEY_PRESS,
        TREELAND_SHORTCUT_MANAGER_V3_ACTION_TASKSWITCH_NEXT);
    treeland_shortcut_manager_v3_bind_key(
        st.mgr, "media-select", "XF86Select",
        TREELAND_SHORTCUT_MANAGER_V3_KEYBIND_FLAG_KEY_PRESS,
        TREELAND_SHORTCUT_MANAGER_V3_ACTION_NOTIFY);
    seat_sc_roundtrip(server, cdisp);
    assert(st.failure_count == 0);

    /* 准备两块键盘 */
    struct wlr_keyboard *kb1 = calloc(1, sizeof(*kb1));
    struct wlr_keyboard *kb2 = calloc(1, sizeof(*kb2));
    assert(kb1 && kb2);
    wlr_keyboard_init(kb1, &test_kb_impl, "kb1");
    wlr_keyboard_init(kb2, &test_kb_impl, "kb2");
    woodland_seat_new_keyboard(server, &kb1->base);
    woodland_seat_new_keyboard(server, &kb2->base);

    /* 准备一个可恢复的候选视图让 Alt+Tab 能打开切换器 */
    struct woodland_view v1 = {0};
    v1.id = 1;
    v1.server = server;
    v1.mapped = true;
    v1.workspace = server->active_workspace;
    v1.scene_tree = wlr_scene_tree_create(&server->scene->tree);
    assert(v1.scene_tree != NULL);
    wl_list_insert(&server->views, &v1.link);

    /* #2：kb2 按住无关的 Ctrl，kb1 按 Alt+Tab 打开切换器后松开 Alt 应立刻提交 */
    emit_kb_key(kb2, KEY_LEFTCTRL, true, 1);
    emit_kb_key(kb1, KEY_LEFTALT, true, 2);
    emit_kb_key(kb1, KEY_TAB, true, 3);
    assert(woodland_window_switcher_is_active(server));
    emit_kb_key(kb1, KEY_TAB, false, 4);
    assert(woodland_window_switcher_is_active(server));
    emit_kb_key(kb1, KEY_LEFTALT, false, 5);
    assert(!woodland_window_switcher_is_active(server));
    emit_kb_key(kb2, KEY_LEFTCTRL, false, 6);

    /* #3：KEY_SELECT (353 >= 256) 连发两次 press 无 release，仅触发 1 次；release 后再按触发第 2 次 */
    emit_kb_key(kb1, KEY_SELECT, true, 10);
    seat_sc_roundtrip(server, cdisp);
    assert(st.activated_count == 1);
    emit_kb_key(kb1, KEY_SELECT, true, 11);
    seat_sc_roundtrip(server, cdisp);
    assert(st.activated_count == 1);
    emit_kb_key(kb1, KEY_SELECT, false, 12);
    emit_kb_key(kb1, KEY_SELECT, true, 13);
    seat_sc_roundtrip(server, cdisp);
    assert(st.activated_count == 2);
    emit_kb_key(kb1, KEY_SELECT, false, 14);

    wl_list_remove(&v1.link);
    wlr_scene_node_destroy(&v1.scene_tree->node);
    wlr_keyboard_finish(kb2);
    free(kb2);
    wlr_keyboard_finish(kb1);
    free(kb1);

    treeland_shortcut_manager_v3_destroy(st.mgr);
    wl_registry_destroy(reg);
    wl_display_flush(cdisp);
    wl_display_disconnect(cdisp);
    wl_event_loop_dispatch(server->event_loop, 0);
    wl_client_destroy(sclient);
    woodland_protocol_finish(server);
}
#endif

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

    /* 基础协议已在 server.c 创建，这里模拟 init 顺序测试各模块 */
    assert(woodland_output_init(&server));
    assert(woodland_cursor_init(&server));
    assert(woodland_seat_init(&server));
    assert(woodland_shell_init(&server));
    woodland_cursor_init_events(&server);

    /* seat 与 xdg_shell 已创建 */
    assert(server.seat != NULL);
    assert(server.xdg_shell != NULL);

    /* 视图链表空 */
    assert(server.views.next == &server.views);
    assert(server.views.prev == &server.views);

    /* 光标模式初始为 passthrough */
    assert(server.cursor_mode == WOODLAND_CURSOR_PASSTHROUGH);

    /*
     * SSD 命中测试按“视图是否在活动工作区”过滤。这里不建完整的工作区组，
     * 只给 server 一个活动工作区：没有组归属的对象按全局活动工作区判定
     * （见 woodland_workspace_is_active）。
     */
    struct woodland_workspace ws = { .server = &server, .name = "1" };
    server.active_workspace = &ws;

    test_vt_from_keysym();
    test_touchpad_tri_action();
    test_cursor_ssd_at_z_order(&server);
    test_surface_blocks_ssd(&server);
    test_touch_lifecycle_and_caps(&server);
#ifdef TEST_SEAT_HAS_SHORTCUT_CLIENT
    test_multi_keyboard_and_high_keycode_repeat(&server);
#endif

    /* 逆序释放（模拟 server finish） */
    woodland_cursor_finish_events(&server);
    woodland_shell_finish(&server);
    woodland_seat_finish(&server);
    woodland_cursor_finish(&server);
    woodland_output_finish(&server);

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
