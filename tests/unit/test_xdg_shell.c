// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/edges.h>

#include "config.h"
#if WOODLAND_HAVE_EFFECTS
#include <scenefx/render/fx_renderer/fx_renderer.h>
#endif
#include "scene.h"

#include "cursor.h"
#include "layer.h"
#include "layout.h"
#include "multitask_view.h"
#include "output.h"
#include "placement.h"
#include "seat.h"
#include "session_lock.h"
#include "ssd.h"
#include "view.h"
#include "window_switcher.h"
#include "woodland.h"
#include "woodland_config.h"
#include "workspace.h"

#include "test-xdg-shell-client-protocol.h"

struct client_state {
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    uint32_t wm_base_version;
};

struct toplevel_record {
    int event_seq;
    int first_surface_configure_seq;
    int wm_caps_seq;
    uint32_t wm_caps_mask;

    int bounds_count;
    int32_t bounds_w;
    int32_t bounds_h;

    int configure_count;
    bool suspended;
    uint32_t constrained;
    uint32_t tiled;
    bool configured;
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *interface, uint32_t version)
{
    struct client_state *st = data;
    if (strcmp(interface, "wl_compositor") == 0) {
        uint32_t bind_ver = version < 4 ? version : 4;
        st->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, bind_ver);
    } else if (strcmp(interface, "wl_shm") == 0) {
        st->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, "xdg_wm_base") == 0) {
        st->wm_base_version = version;
        uint32_t bind_ver = version < 7 ? version : 7;
        st->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, bind_ver);
    }
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    struct toplevel_record *rec = data;
    rec->event_seq++;
    if (rec->first_surface_configure_seq == 0) {
        rec->first_surface_configure_seq = rec->event_seq;
    }
    xdg_surface_ack_configure(surface, serial);
}

static const struct xdg_surface_listener surface_listener = {
    .configure = xdg_surface_configure,
};

static void xdg_toplevel_configure(void *data, struct xdg_toplevel *toplevel, int32_t width,
                                   int32_t height, struct wl_array *states)
{
    (void)toplevel;
    (void)width;
    (void)height;
    struct toplevel_record *rec = data;
    rec->configure_count++;
    rec->configured = true;
    rec->suspended = false;
    rec->constrained = 0;
    rec->tiled = 0;

    uint32_t *state;
    wl_array_for_each(state, states)
    {
        switch (*state) {
        case XDG_TOPLEVEL_STATE_SUSPENDED:
            rec->suspended = true;
            break;
        case XDG_TOPLEVEL_STATE_CONSTRAINED_LEFT:
            rec->constrained |= WLR_EDGE_LEFT;
            break;
        case XDG_TOPLEVEL_STATE_CONSTRAINED_RIGHT:
            rec->constrained |= WLR_EDGE_RIGHT;
            break;
        case XDG_TOPLEVEL_STATE_CONSTRAINED_TOP:
            rec->constrained |= WLR_EDGE_TOP;
            break;
        case XDG_TOPLEVEL_STATE_CONSTRAINED_BOTTOM:
            rec->constrained |= WLR_EDGE_BOTTOM;
            break;
        case XDG_TOPLEVEL_STATE_TILED_LEFT:
            rec->tiled |= WLR_EDGE_LEFT;
            break;
        case XDG_TOPLEVEL_STATE_TILED_RIGHT:
            rec->tiled |= WLR_EDGE_RIGHT;
            break;
        case XDG_TOPLEVEL_STATE_TILED_TOP:
            rec->tiled |= WLR_EDGE_TOP;
            break;
        case XDG_TOPLEVEL_STATE_TILED_BOTTOM:
            rec->tiled |= WLR_EDGE_BOTTOM;
            break;
        default:
            break;
        }
    }
}

static void xdg_toplevel_close(void *data, struct xdg_toplevel *toplevel)
{
    (void)data;
    (void)toplevel;
}

static void xdg_toplevel_configure_bounds(void *data, struct xdg_toplevel *toplevel, int32_t width,
                                          int32_t height)
{
    (void)toplevel;
    struct toplevel_record *rec = data;
    rec->bounds_count++;
    rec->bounds_w = width;
    rec->bounds_h = height;
}

static void xdg_toplevel_wm_capabilities(void *data, struct xdg_toplevel *toplevel,
                                         struct wl_array *capabilities)
{
    (void)toplevel;
    struct toplevel_record *rec = data;
    rec->event_seq++;
    if (rec->wm_caps_seq == 0) {
        rec->wm_caps_seq = rec->event_seq;
    }
    rec->wm_caps_mask = 0;
    uint32_t *cap;
    wl_array_for_each(cap, capabilities)
    {
        rec->wm_caps_mask |= (1u << *cap);
    }
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = xdg_toplevel_configure,
    .close = xdg_toplevel_close,
    .configure_bounds = xdg_toplevel_configure_bounds,
    .wm_capabilities = xdg_toplevel_wm_capabilities,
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

static struct wl_buffer *create_shm_buffer(struct wl_shm *shm, int width, int height)
{
    int stride = width * 4;
    int size = stride * height;
    int fd = memfd_create("test-xdg-shm", MFD_CLOEXEC);
    assert(fd >= 0);
    assert(ftruncate(fd, size) == 0);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

struct client_window {
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_buffer *buffer;
    struct toplevel_record rec;
    struct woodland_view *view;
};

static struct woodland_view *find_newest_view(struct woodland_server *server)
{
    struct woodland_view *best = NULL;
    struct woodland_view *it;
    wl_list_for_each(it, &server->views, link)
    {
        if (!best || it->id > best->id) {
            best = it;
        }
    }
    return best;
}

static void create_mapped_window(struct woodland_server *server, struct wl_display *client_display,
                                 struct client_state *state, int w, int h,
                                 struct client_window *win)
{
    memset(win, 0, sizeof(*win));
    win->surface = wl_compositor_create_surface(state->compositor);
    win->xdg_surface = xdg_wm_base_get_xdg_surface(state->wm_base, win->surface);
    xdg_surface_add_listener(win->xdg_surface, &surface_listener, &win->rec);
    win->toplevel = xdg_surface_get_toplevel(win->xdg_surface);
    xdg_toplevel_add_listener(win->toplevel, &toplevel_listener, &win->rec);

    wl_surface_commit(win->surface);
    pump_roundtrip(server, client_display);

    win->buffer = create_shm_buffer(state->shm, w, h);
    wl_surface_attach(win->surface, win->buffer, 0, 0);
    wl_surface_commit(win->surface);
    pump_roundtrip(server, client_display);

    assert(!wl_list_empty(&server->views));
    win->view = find_newest_view(server);
    assert(win->view != NULL && win->view->mapped);
}

static void destroy_client_window(struct client_window *win)
{
    if (win->toplevel) {
        xdg_toplevel_destroy(win->toplevel);
    }
    if (win->xdg_surface) {
        xdg_surface_destroy(win->xdg_surface);
    }
    if (win->surface) {
        wl_surface_destroy(win->surface);
    }
    if (win->buffer) {
        wl_buffer_destroy(win->buffer);
    }
}

int main(void)
{
    setenv("WLR_BACKENDS", "headless", 1);
#if !WOODLAND_HAVE_EFFECTS
    setenv("WLR_RENDERER", "pixman", 1);
#endif

    struct woodland_server server = {0};
    wl_list_init(&server.outputs);
    wl_list_init(&server.workspace_groups);
    wl_list_init(&server.workspaces);
    wl_list_init(&server.keyboards);
    wl_list_init(&server.touch_devices);
    wl_list_init(&server.touch_points);
    wl_list_init(&server.touchpads);

    server.display = wl_display_create();
    assert(server.display != NULL);

    server.event_loop = wl_display_get_event_loop(server.display);
    assert(server.event_loop != NULL);

    server.backend = wlr_headless_backend_create(server.event_loop);
    assert(server.backend != NULL);

#if WOODLAND_HAVE_EFFECTS
    server.renderer = fx_renderer_create(server.backend);
    if (server.renderer == NULL) {
        setenv("WLR_RENDERER_FORCE_SOFTWARE", "1", 1);
        server.renderer = fx_renderer_create(server.backend);
    }
#else
    server.renderer = wlr_renderer_autocreate(server.backend);
#endif
    assert(server.renderer != NULL);

    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
#if WOODLAND_HAVE_EFFECTS
    if (server.allocator == NULL) {
        fprintf(stderr, "no dmabuf allocator for fx_renderer, skip\n");
        wlr_renderer_destroy(server.renderer);
        wlr_backend_destroy(server.backend);
        wl_display_destroy(server.display);
        return 77;
    }
#endif
    assert(server.allocator != NULL);

    server.compositor = wlr_compositor_create(server.display, 5, server.renderer);
    assert(server.compositor != NULL);
    wlr_subcompositor_create(server.display);
    wlr_renderer_init_wl_shm(server.renderer, server.display);

    server.scene = wlr_scene_create();
    assert(server.scene != NULL);
    server.popup_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.popup_tree != NULL);
    server.workspace_root = wlr_scene_tree_create(&server.scene->tree);
    assert(server.workspace_root != NULL);
    server.snap_mask_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.snap_mask_tree != NULL);
    server.privileged_overlay_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.privileged_overlay_tree != NULL);

    server.config = woodland_config_create_default();
    assert(server.config != NULL);

    assert(woodland_output_init(&server));
    assert(woodland_cursor_init(&server));
    assert(woodland_seat_init(&server));
    assert(woodland_session_lock_init(&server));
    assert(woodland_shell_init(&server));
    assert(woodland_workspace_init(&server));

    struct wlr_output *out = wlr_headless_add_output(server.backend, 800, 600);
    assert(out != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out);
    wlr_output_layout_add(server.output_layout, out, 0, 0);

    struct woodland_output *wo = wl_container_of(server.outputs.next, wo, link);
    wo->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 800, .height = 600};
    wo->usable_area_valid = true;

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
    struct wl_client *client = wl_client_create(server.display, fds[0]);
    assert(client != NULL);
    struct wl_display *client_display = wl_display_connect_to_fd(fds[1]);
    assert(client_display != NULL);

    struct client_state state = {0};
    struct wl_registry *registry = wl_display_get_registry(client_display);
    wl_registry_add_listener(registry, &registry_listener, &state);
    pump_roundtrip(&server, client_display);

    /* 1. 导出版本必须为 7 */
    assert(state.compositor != NULL);
    assert(state.shm != NULL);
    assert(state.wm_base != NULL);
    assert(state.wm_base_version == 7);
    xdg_wm_base_add_listener(state.wm_base, &wm_base_listener, NULL);

    /* 创建第一个顶层窗口 */
    struct client_window win1;
    create_mapped_window(&server, client_display, &state, 300, 200, &win1);

    /* 2. v5 wm_capabilities：必须在首个 xdg_surface.configure 之前发出，含全部 4 项能力 */
    assert(win1.rec.wm_caps_seq > 0);
    assert(win1.rec.first_surface_configure_seq > 0);
    assert(win1.rec.wm_caps_seq < win1.rec.first_surface_configure_seq);
    const uint32_t expected_caps =
        (1u << XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU) |
        (1u << XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE) |
        (1u << XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN) |
        (1u << XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE);
    assert(win1.rec.wm_caps_mask == expected_caps);

    /* 3. v4 configure_bounds：初始 800x600，workarea 变更后刷新，未变不重复发，SSD 扣边距 */
    assert(win1.rec.bounds_count >= 1);
    assert(win1.rec.bounds_w == 800);
    assert(win1.rec.bounds_h == 600);

    int prev_bounds_count = win1.rec.bounds_count;
    wo->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 800, .height = 550};
    woodland_shell_handle_output_workarea_change(&server, wo);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.bounds_count == prev_bounds_count + 1);
    assert(win1.rec.bounds_w == 800);
    assert(win1.rec.bounds_h == 550);

    /* 重复调用相同 workarea 不应再下发 configure_bounds */
    prev_bounds_count = win1.rec.bounds_count;
    woodland_shell_handle_output_workarea_change(&server, wo);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.bounds_count == prev_bounds_count);

    /* 切到 SSD 模式后 bounds 应扣除边框与标题栏边距 */
    win1.view->deco_csd = false;
    struct woodland_ssd_margins margins = {0};
    woodland_ssd_get_margins_for_mode(win1.view, WOODLAND_VIEW_MODE_NORMAL, &margins);
    assert(margins.top > 0);
    woodland_view_sync_layout_decoration(win1.view);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.bounds_w == 800 - margins.left - margins.right);
    assert(win1.rec.bounds_h == 550 - margins.top - margins.bottom);

    /* 切回 CSD 恢复整块 workarea */
    win1.view->deco_csd = true;
    woodland_view_sync_layout_decoration(win1.view);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.bounds_w == 800);
    assert(win1.rec.bounds_h == 550);

    /* 4. v6 suspended */
    assert(!win1.rec.suspended);

    /* 最小化 -> suspended，恢复 -> 清除 */
    woodland_view_set_minimized(win1.view, true);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.suspended);

    /* Alt+Tab 预览最小化窗口 -> 解除 suspended，取消预览 -> 恢复 suspended */
    assert(woodland_window_switcher_begin(&server, true));
    pump_roundtrip(&server, client_display);
    assert(!win1.rec.suspended);
    woodland_window_switcher_cancel(&server);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.suspended);

    /* 多任务总览打开 -> 解除 suspended，关闭 -> 恢复 suspended */
    woodland_multitask_view_open(&server);
    pump_roundtrip(&server, client_display);
    assert(!win1.rec.suspended);
    woodland_multitask_view_close(&server, false);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.suspended);

    woodland_view_set_minimized(win1.view, false);
    pump_roundtrip(&server, client_display);
    assert(!win1.rec.suspended);

    /* 切工作区 -> 后台窗口 suspended，切回 -> 解除 */
    struct woodland_workspace *ws1 = server.active_workspace;
    struct woodland_workspace *ws2 = woodland_workspace_by_name(&server, "2");
    assert(ws1 != NULL && ws2 != NULL);
    woodland_workspace_switch(&server, ws2);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.suspended);

    /* 多任务总览对后台工作区窗口同样解除 suspended */
    woodland_multitask_view_open(&server);
    pump_roundtrip(&server, client_display);
    assert(!win1.rec.suspended);
    woodland_multitask_view_close(&server, false);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.suspended);

    woodland_workspace_switch(&server, ws1);
    pump_roundtrip(&server, client_display);
    assert(!win1.rec.suspended);

    /* 锁屏：普通窗口 suspended，privileged-overlay 标签窗口保持不挂起 */
    struct client_window priv_win;
    create_mapped_window(&server, client_display, &state, 100, 100, &priv_win);
    assert(priv_win.view != win1.view);
    woodland_view_set_tag(priv_win.view, WOODLAND_TAG_PRIVILEGED_OVERLAY);
    pump_roundtrip(&server, client_display);
    assert(!priv_win.rec.suspended);

    server.session_lock->locked = true;
    wl_signal_emit_mutable(&server.session_lock->lock_changed, NULL);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.suspended);
    assert(!priv_win.rec.suspended);

    server.session_lock->locked = false;
    wl_signal_emit_mutable(&server.session_lock->lock_changed, NULL);
    pump_roundtrip(&server, client_display);
    assert(!win1.rec.suspended);
    assert(!priv_win.rec.suspended);

    /* 5. v7 constrained_* */
    assert(win1.rec.constrained == 0);

    assert(woodland_view_transition_ok(woodland_view_set_snap(win1.view, WLR_EDGE_LEFT, NULL)));
    pump_roundtrip(&server, client_display);
    assert(win1.rec.constrained == (WLR_EDGE_LEFT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM));

    assert(woodland_view_transition_ok(
        woodland_view_set_snap(win1.view, WLR_EDGE_LEFT | WLR_EDGE_TOP, NULL)));
    pump_roundtrip(&server, client_display);
    assert(win1.rec.constrained == (WLR_EDGE_LEFT | WLR_EDGE_TOP));

    woodland_view_clear_snap(win1.view);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.constrained == 0);

    /* 平铺布局四边全约束，切回 stacking 清空 */
    woodland_layout_set_mode(&ws1->layout, WOODLAND_LAYOUT_MASTER);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.constrained ==
           (WLR_EDGE_LEFT | WLR_EDGE_RIGHT | WLR_EDGE_TOP | WLR_EDGE_BOTTOM));

    woodland_layout_set_mode(&ws1->layout, WOODLAND_LAYOUT_STACKING);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.constrained == 0);

    /* 清理客户端代理 */
    destroy_client_window(&priv_win);
    destroy_client_window(&win1);
    xdg_wm_base_destroy(state.wm_base);
    wl_shm_destroy(state.shm);
    wl_compositor_destroy(state.compositor);
    wl_registry_destroy(registry);
    pump_roundtrip(&server, client_display);
    wl_display_disconnect(client_display);

    /* 清理服务端（严格逆序） */
    woodland_workspace_finish(&server);
    woodland_shell_finish(&server);
    woodland_session_lock_finish(&server);
    woodland_seat_finish(&server);
    woodland_cursor_finish(&server);
    woodland_output_finish(&server);
    wlr_scene_node_destroy(&server.privileged_overlay_tree->node);
    wlr_scene_node_destroy(&server.snap_mask_tree->node);
    wlr_scene_node_destroy(&server.workspace_root->node);
    wlr_scene_node_destroy(&server.popup_tree->node);
    wlr_scene_node_destroy(&server.scene->tree.node);
    woodland_config_destroy(server.config);
    wlr_allocator_destroy(server.allocator);
    wlr_renderer_destroy(server.renderer);
    wlr_backend_destroy(server.backend);
    wl_display_destroy(server.display);

    return 0;
}
