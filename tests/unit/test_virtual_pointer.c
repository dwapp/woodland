// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include "scene.h"
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>

#include "cursor.h"
#include "seat.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "woodland.h"
#include "shell.h"

struct client_state {
    struct zwlr_virtual_pointer_manager_v1 *vp_mgr;
    struct wl_seat *seat;
    struct wl_output *output;
};

static void registry_handle_global(void *data, struct wl_registry *registry, uint32_t name,
                                   const char *interface, uint32_t version)
{
    struct client_state *state = data;
    if (strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
        uint32_t v = version < 2 ? version : 2;
        state->vp_mgr = wl_registry_bind(registry, name,
                                         &zwlr_virtual_pointer_manager_v1_interface, v);
    } else if (strcmp(interface, wl_seat_interface.name) == 0) {
        state->seat = wl_registry_bind(registry, name, &wl_seat_interface, 5);
    } else if (strcmp(interface, wl_output_interface.name) == 0 && !state->output) {
        state->output = wl_registry_bind(registry, name, &wl_output_interface, 1);
    }
}

static void registry_handle_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_handle_global,
    .global_remove = registry_handle_global_remove,
};

static void sync_callback(void *data, struct wl_callback *cb, uint32_t serial)
{
    bool *done = data;
    *done = true;
    wl_callback_destroy(cb);
    (void)serial;
}

static const struct wl_callback_listener sync_listener = {
    .done = sync_callback,
};

static void pump_roundtrip(struct woodland_server *server, struct wl_display *client_disp)
{
    bool done = false;
    struct wl_callback *cb = wl_display_sync(client_disp);
    assert(cb != NULL);
    wl_callback_add_listener(cb, &sync_listener, &done);
    while (!done) {
        assert(wl_display_get_error(client_disp) == 0);
        wl_display_flush(client_disp);
        wl_event_loop_dispatch(server->event_loop, 0);
        wl_display_flush_clients(server->display);
        wl_display_dispatch(client_disp);
    }
}

int main(void)
{
    setenv("WLR_RENDERER", "pixman", 1);
    struct woodland_server server = {0};
    server.display = wl_display_create();
    assert(server.display != NULL);

    server.event_loop = wl_display_get_event_loop(server.display);
    assert(server.event_loop != NULL);

    server.backend = wlr_headless_backend_create(server.event_loop);
    assert(server.backend != NULL);

    server.renderer = wlr_renderer_autocreate(server.backend);
    assert(server.renderer != NULL);

    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    assert(server.allocator != NULL);

    server.scene = wlr_scene_create();
    assert(server.scene != NULL);

    server.output_layout = wlr_output_layout_create(server.display);
    assert(server.output_layout != NULL);

    struct wlr_output *output = wlr_headless_add_output(server.backend, 800, 600);
    assert(output != NULL);
    assert(wlr_output_init_render(output, server.allocator, server.renderer));
    struct wlr_output_state out_state;
    wlr_output_state_init(&out_state);
    wlr_output_state_set_enabled(&out_state, true);
    assert(wlr_output_commit_state(output, &out_state));
    wlr_output_state_finish(&out_state);
    wlr_output_layout_add_auto(server.output_layout, output);

    struct wlr_output *output2 = wlr_headless_add_output(server.backend, 800, 600);
    assert(output2 != NULL);
    assert(wlr_output_init_render(output2, server.allocator, server.renderer));
    struct wlr_output_state out_state2;
    wlr_output_state_init(&out_state2);
    wlr_output_state_set_enabled(&out_state2, true);
    assert(wlr_output_commit_state(output2, &out_state2));
    wlr_output_state_finish(&out_state2);
    wlr_output_layout_add_auto(server.output_layout, output2);

    assert(woodland_seat_init(&server));
    assert(server.seat != NULL);
    assert(server.virtual_pointer_manager != NULL);
    assert(server.virtual_pointer_manager->global != NULL);

    assert(woodland_cursor_init(&server));
    assert(server.cursor != NULL);
    woodland_cursor_init_events(&server);

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    struct wl_client *server_client = wl_client_create(server.display, sv[0]);
    assert(server_client != NULL);

    struct wl_display *client_disp = wl_display_connect_to_fd(sv[1]);
    assert(client_disp != NULL);

    struct client_state state = {0};
    struct wl_registry *reg = wl_display_get_registry(client_disp);
    assert(reg != NULL);
    wl_registry_add_listener(reg, &registry_listener, &state);
    pump_roundtrip(&server, client_disp);

    assert(state.vp_mgr != NULL);
    assert(state.seat != NULL);
    assert(state.output != NULL);

    /* 1. 创建普通虚拟指针（无 suggested_output），发送绝对与相对移动 */
    struct zwlr_virtual_pointer_v1 *vp1 =
        zwlr_virtual_pointer_manager_v1_create_virtual_pointer(state.vp_mgr, state.seat);
    assert(vp1 != NULL);
    pump_roundtrip(&server, client_disp);

    zwlr_virtual_pointer_v1_motion_absolute(vp1, 1, 400, 300, 800, 600);
    zwlr_virtual_pointer_v1_frame(vp1);
    pump_roundtrip(&server, client_disp);
    assert(fabs(server.cursor->x - 800.0) < 1.0);
    assert(fabs(server.cursor->y - 300.0) < 1.0);

    zwlr_virtual_pointer_v1_motion(vp1, 2, wl_fixed_from_int(25), wl_fixed_from_int(-50));
    zwlr_virtual_pointer_v1_button(vp1, 3, BTN_LEFT, WL_POINTER_BUTTON_STATE_PRESSED);
    zwlr_virtual_pointer_v1_button(vp1, 4, BTN_LEFT, WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_axis(vp1, 5, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_int(15));
    zwlr_virtual_pointer_v1_frame(vp1);
    pump_roundtrip(&server, client_disp);
    assert(fabs(server.cursor->x - 825.0) < 1.0);
    assert(fabs(server.cursor->y - 250.0) < 1.0);

    /* 2. CONFINED 约束下，绝对坐标移动不得越出约束区域 */
    struct wlr_surface surface = {0};
    wl_signal_init(&surface.events.destroy);
    wl_signal_init(&surface.events.commit);
    wlr_cursor_warp(server.cursor, NULL, 100, 100);
    server.seat->pointer_state.focused_surface = &surface;
    server.seat->pointer_state.sx = 10;
    server.seat->pointer_state.sy = 10;
    server.seat->keyboard_state.focused_surface = &surface;

    struct wlr_pointer_constraint_v1 constraint = {0};
    constraint.type = WLR_POINTER_CONSTRAINT_V1_CONFINED;
    constraint.surface = &surface;
    constraint.seat = server.seat;
    wl_signal_init(&constraint.events.destroy);
    pixman_region32_init_rect(&constraint.region, 0, 0, 50, 50);
    woodland_pointer_constraint_set(&server, &constraint);

    zwlr_virtual_pointer_v1_motion_absolute(vp1, 6, 800, 600, 1600, 600);
    zwlr_virtual_pointer_v1_frame(vp1);
    pump_roundtrip(&server, client_disp);
    assert(server.cursor->x < 150.0);
    assert(server.cursor->y < 150.0);

    /* 创建绑定 output1 的 vp2，但将 output2 上的焦点表面设为 CONFINED，
     * 验证 output1 映射的虚拟指针在跨输出移动时也不会把光标拽出 output2 的约束区域 */
    struct zwlr_virtual_pointer_v1 *vp2 =
        zwlr_virtual_pointer_manager_v1_create_virtual_pointer_with_output(
            state.vp_mgr, state.seat, state.output);
    assert(vp2 != NULL);
    pump_roundtrip(&server, client_disp);

    wlr_cursor_warp(server.cursor, NULL, 900, 100);
    server.seat->pointer_state.focused_surface = &surface;
    server.seat->pointer_state.sx = 10;
    server.seat->pointer_state.sy = 10;
    woodland_pointer_constraint_set(&server, &constraint);
    zwlr_virtual_pointer_v1_motion_absolute(vp2, 7, 100, 200, 800, 600);
    zwlr_virtual_pointer_v1_frame(vp2);
    pump_roundtrip(&server, client_disp);
    assert(server.cursor->x >= 890.0 && server.cursor->x < 950.0);
    assert(server.cursor->y >= 90.0 && server.cursor->y < 150.0);

    wl_signal_emit_mutable(&constraint.events.destroy, NULL);
    pixman_region32_fini(&constraint.region);
    server.seat->pointer_state.focused_surface = NULL;
    server.seat->keyboard_state.focused_surface = NULL;

    /* 3. 解除约束后，验证绑定输出（suggested_output）的绝对移动，以及输出销毁后不悬空崩溃 */
    zwlr_virtual_pointer_v1_motion_absolute(vp2, 8, 100, 200, 800, 600);
    zwlr_virtual_pointer_v1_frame(vp2);
    pump_roundtrip(&server, client_disp);
    assert(fabs(server.cursor->x - 100.0) < 1.0);
    assert(fabs(server.cursor->y - 200.0) < 1.0);

    wlr_output_destroy(output);
    output = NULL;
    pump_roundtrip(&server, client_disp);

    zwlr_virtual_pointer_v1_motion_absolute(vp2, 9, 200, 150, 800, 600);
    zwlr_virtual_pointer_v1_frame(vp2);
    pump_roundtrip(&server, client_disp);
    assert(server.cursor->x >= 0.0);

    /* 4. 部分初始化场景下调用 finish 不崩溃（幂等保护） */
    struct woodland_server partial = {0};
    partial.cursor = server.cursor;
    woodland_cursor_finish_events(&partial);
    woodland_cursor_finish_events(&partial);
    partial.seat = server.seat;
    woodland_seat_finish(&partial);

    zwlr_virtual_pointer_v1_destroy(vp2);
    zwlr_virtual_pointer_v1_destroy(vp1);
    zwlr_virtual_pointer_manager_v1_destroy(state.vp_mgr);
    wl_output_destroy(state.output);
    wl_seat_destroy(state.seat);
    wl_registry_destroy(reg);
    pump_roundtrip(&server, client_disp);

    wl_display_disconnect(client_disp);
    wl_display_destroy_clients(server.display);

    woodland_cursor_finish_events(&server);
    woodland_cursor_finish(&server);
    woodland_seat_finish(&server);
    wlr_output_layout_destroy(server.output_layout);
    wlr_scene_node_destroy(&server.scene->tree.node);
    wlr_allocator_destroy(server.allocator);
    wlr_renderer_destroy(server.renderer);
    wlr_backend_destroy(server.backend);
    wl_display_destroy(server.display);
    return 0;
}
