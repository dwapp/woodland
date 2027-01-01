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
#include "protocol_core.h"
#include "placement.h"
#include "seat.h"
#include "session_lock.h"
#include "ssd.h"
#include "view.h"
#include "shell.h"
#include "window_switcher.h"
#include "woodland.h"
#include "woodland_config.h"
#include "workspace.h"

#include "test-xdg-shell-client-protocol.h"
#include "test-xdg-deco-client-protocol.h"
#include "test-xdg-layer-shell-client-protocol.h"
#include "test-xdg-system-bell-client-protocol.h"

struct client_state {
    struct wl_registry *registry;
    struct wl_compositor *compositor;
    uint32_t compositor_version;
    struct wl_shm *shm;
    struct wl_seat *seat;
    struct {
        struct wl_output *output;
        int32_t x, y;
        int32_t mode_w, mode_h;
    } outputs[4];
    int output_count;
    struct xdg_wm_base *wm_base;
    uint32_t wm_base_version;
    /* xdg_wm_base bind 版本上限（0 表示取广播版本，低版本门控用例用 3/4） */
    uint32_t wm_base_bind_cap;
    struct zxdg_decoration_manager_v1 *deco_mgr;
    uint32_t deco_mgr_version;
    struct zwlr_layer_shell_v1 *layer_shell;
    uint32_t layer_shell_version;
    struct xdg_system_bell_v1 *system_bell;
    uint32_t system_bell_version;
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
    int32_t width;
    int32_t height;
    bool suspended;
    uint32_t constrained;
    uint32_t tiled;
    bool configured;

    int preferred_scale_events;
    int32_t preferred_scale;
    int preferred_transform_events;
    uint32_t preferred_transform;
};

struct deco_record {
    bool configured;
    uint32_t mode;
};

struct layer_record {
    bool configured;
    uint32_t width;
    uint32_t height;
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps)
{
    (void)data;
    (void)seat;
    (void)caps;
}

static void seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel, const char *make,
                            const char *model, int32_t transform)
{
    (void)output;
    (void)pw;
    (void)ph;
    (void)subpixel;
    (void)make;
    (void)model;
    (void)transform;
    struct client_state *st = data;
    /* data 是 client_state，靠 output 指针找槽位 */
    for (int i = 0; i < st->output_count; i++) {
        if (st->outputs[i].output == output) {
            st->outputs[i].x = x;
            st->outputs[i].y = y;
        }
    }
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags, int32_t w, int32_t h,
                        int32_t refresh)
{
    (void)flags;
    (void)refresh;
    struct client_state *st = data;
    for (int i = 0; i < st->output_count; i++) {
        if (st->outputs[i].output == output) {
            st->outputs[i].mode_w = w;
            st->outputs[i].mode_h = h;
        }
    }
}

static void output_done(void *data, struct wl_output *output)
{
    (void)data;
    (void)output;
}

static void output_scale(void *data, struct wl_output *output, int32_t factor)
{
    (void)data;
    (void)output;
    (void)factor;
}

static void output_name(void *data, struct wl_output *output, const char *name)
{
    (void)data;
    (void)output;
    (void)name;
}

static void output_description(void *data, struct wl_output *output, const char *description)
{
    (void)data;
    (void)output;
    (void)description;
}

static const struct wl_output_listener output_listener = {
    .geometry = output_geometry,
    .mode = output_mode,
    .done = output_done,
    .scale = output_scale,
    .name = output_name,
    .description = output_description,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *interface, uint32_t version)
{
    struct client_state *st = data;
    if (strcmp(interface, "wl_compositor") == 0) {
        st->compositor_version = version;
        uint32_t bind_ver = version < 6 ? version : 6;
        st->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, bind_ver);
    } else if (strcmp(interface, "wl_shm") == 0) {
        st->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, "wl_output") == 0) {
        if (st->output_count < 4) {
            uint32_t bind_ver = version < 4 ? version : 4;
            int idx = st->output_count++;
            st->outputs[idx].output = wl_registry_bind(reg, name, &wl_output_interface, bind_ver);
            wl_output_add_listener(st->outputs[idx].output, &output_listener, st);
        }
    } else if (strcmp(interface, "wl_seat") == 0) {
        uint32_t bind_ver = version < 5 ? version : 5;
        st->seat = wl_registry_bind(reg, name, &wl_seat_interface, bind_ver);
        wl_seat_add_listener(st->seat, &seat_listener, NULL);
    } else if (strcmp(interface, "xdg_wm_base") == 0) {
        st->wm_base_version = version;
        uint32_t cap = st->wm_base_bind_cap ? st->wm_base_bind_cap : 7;
        uint32_t bind_ver = version < cap ? version : cap;
        st->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, bind_ver);
    } else if (strcmp(interface, "zxdg_decoration_manager_v1") == 0) {
        st->deco_mgr_version = version;
        uint32_t bind_ver = version < 2 ? version : 2;
        st->deco_mgr =
            wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, bind_ver);
    } else if (strcmp(interface, "xdg_system_bell_v1") == 0) {
        st->system_bell_version = version;
        uint32_t bind_ver = version < 1 ? version : 1;
        st->system_bell = wl_registry_bind(reg, name, &xdg_system_bell_v1_interface, bind_ver);
    } else if (strcmp(interface, "zwlr_layer_shell_v1") == 0) {
        st->layer_shell_version = version;
        uint32_t bind_ver = version < 5 ? version : 5;
        st->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, bind_ver);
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
    struct toplevel_record *rec = data;
    rec->configure_count++;
    rec->width = width;
    rec->height = height;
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

static void wl_surface_enter(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)data;
    (void)surface;
    (void)output;
}

static void wl_surface_leave(void *data, struct wl_surface *surface, struct wl_output *output)
{
    (void)data;
    (void)surface;
    (void)output;
}

static void wl_surface_preferred_buffer_scale(void *data, struct wl_surface *surface,
                                              int32_t factor)
{
    (void)surface;
    struct toplevel_record *rec = data;
    if (rec) {
        rec->preferred_scale_events++;
        rec->preferred_scale = factor;
    }
}

static void wl_surface_preferred_buffer_transform(void *data, struct wl_surface *surface,
                                                  uint32_t transform)
{
    (void)surface;
    struct toplevel_record *rec = data;
    if (rec) {
        rec->preferred_transform_events++;
        rec->preferred_transform = transform;
    }
}

static const struct wl_surface_listener wl_surface_listener = {
    .enter = wl_surface_enter,
    .leave = wl_surface_leave,
    .preferred_buffer_scale = wl_surface_preferred_buffer_scale,
    .preferred_buffer_transform = wl_surface_preferred_buffer_transform,
};

static void deco_configure(void *data, struct zxdg_toplevel_decoration_v1 *deco, uint32_t mode)
{
    (void)deco;
    struct deco_record *rec = data;
    rec->configured = true;
    rec->mode = mode;
}

static const struct zxdg_toplevel_decoration_v1_listener deco_listener = {
    .configure = deco_configure,
};

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls, uint32_t serial,
                            uint32_t width, uint32_t height)
{
    struct layer_record *rec = data;
    rec->configured = true;
    rec->width = width;
    rec->height = height;
    zwlr_layer_surface_v1_ack_configure(ls, serial);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls)
{
    (void)data;
    (void)ls;
}

static const struct zwlr_layer_surface_v1_listener layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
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

/* ==================== popup reposition 测试辅助 ==================== */

struct popup_record {
    int seq;
    int configure_count;
    int configure_seq;
    int32_t x, y, width, height;
    int repositioned_count;
    int repositioned_seq;
    uint32_t last_token;
    bool done;
};

static void popup_surface_configure(void *data, struct xdg_surface *surface, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(surface, serial);
}

static const struct xdg_surface_listener popup_surface_listener = {
    .configure = popup_surface_configure,
};

static void popup_configure(void *data, struct xdg_popup *popup, int32_t x, int32_t y,
                            int32_t width, int32_t height)
{
    (void)popup;
    struct popup_record *rec = data;
    rec->seq++;
    rec->configure_count++;
    rec->configure_seq = rec->seq;
    rec->x = x;
    rec->y = y;
    rec->width = width;
    rec->height = height;
}

static void popup_done(void *data, struct xdg_popup *popup)
{
    (void)popup;
    struct popup_record *rec = data;
    rec->done = true;
}

static void popup_repositioned(void *data, struct xdg_popup *popup, uint32_t token)
{
    (void)popup;
    struct popup_record *rec = data;
    rec->seq++;
    rec->repositioned_count++;
    rec->repositioned_seq = rec->seq;
    rec->last_token = token;
}

static const struct xdg_popup_listener popup_listener = {
    .configure = popup_configure,
    .popup_done = popup_done,
    .repositioned = popup_repositioned,
};

struct client_popup {
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_popup *popup;
    struct wl_buffer *buffer;
    struct popup_record rec;
};

static struct xdg_positioner *make_positioner(struct client_state *state, int32_t w, int32_t h,
                                              int32_t ax, int32_t ay, int32_t aw, int32_t ah,
                                              uint32_t anchor, uint32_t gravity,
                                              uint32_t adjustment, bool reactive)
{
    struct xdg_positioner *pos = xdg_wm_base_create_positioner(state->wm_base);
    assert(pos != NULL);
    xdg_positioner_set_size(pos, w, h);
    xdg_positioner_set_anchor_rect(pos, ax, ay, aw, ah);
    xdg_positioner_set_anchor(pos, anchor);
    xdg_positioner_set_gravity(pos, gravity);
    xdg_positioner_set_constraint_adjustment(pos, adjustment);
    if (reactive) {
        xdg_positioner_set_reactive(pos);
    }
    return pos;
}

static void create_mapped_popup(struct woodland_server *server, struct wl_display *disp,
                                struct client_state *state, struct xdg_surface *parent,
                                struct xdg_positioner *pos, int32_t w, int32_t h, bool grab,
                                struct client_popup *pop)
{
    memset(pop, 0, sizeof(*pop));
    pop->surface = wl_compositor_create_surface(state->compositor);
    wl_surface_add_listener(pop->surface, &wl_surface_listener, NULL);
    pop->xdg_surface = xdg_wm_base_get_xdg_surface(state->wm_base, pop->surface);
    xdg_surface_add_listener(pop->xdg_surface, &popup_surface_listener, &pop->rec);
    pop->popup = xdg_surface_get_popup(pop->xdg_surface, parent, pos);
    assert(pop->popup != NULL);
    xdg_popup_add_listener(pop->popup, &popup_listener, &pop->rec);
    if (grab) {
        assert(state->seat != NULL);
        xdg_popup_grab(pop->popup, state->seat, 1);
    }
    wl_surface_commit(pop->surface);
    pump_roundtrip(server, disp);
    assert(pop->rec.configure_count >= 1);

    pop->buffer = create_shm_buffer(state->shm, w, h);
    wl_surface_attach(pop->surface, pop->buffer, 0, 0);
    wl_surface_commit(pop->surface);
    pump_roundtrip(server, disp);
    assert(wl_display_get_error(disp) == 0);
}

static void reposition_popup(struct woodland_server *server, struct wl_display *disp,
                             struct client_popup *pop, struct xdg_positioner *pos, uint32_t token)
{
    xdg_popup_reposition(pop->popup, pos, token);
    pump_roundtrip(server, disp);
    /* ack 已在 configure 监听里完成，commit 使新几何生效 */
    wl_surface_commit(pop->surface);
    pump_roundtrip(server, disp);
    assert(wl_display_get_error(disp) == 0);
}

struct client_layer {
    struct wl_surface *surface;
    struct zwlr_layer_surface_v1 *ls;
    struct wl_buffer *buffer;
    struct layer_record rec;
};

static void create_mapped_layer(struct woodland_server *server, struct wl_display *disp,
                                struct client_state *state, struct wl_output *output, int32_t w,
                                int32_t h, uint32_t anchor, int32_t exclusive,
                                struct client_layer *layer)
{
    memset(layer, 0, sizeof(*layer));
    layer->surface = wl_compositor_create_surface(state->compositor);
    wl_surface_add_listener(layer->surface, &wl_surface_listener, NULL);
    layer->ls = zwlr_layer_shell_v1_get_layer_surface(state->layer_shell, layer->surface, output,
                                                      ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-xmon");
    assert(layer->ls != NULL);
    zwlr_layer_surface_v1_add_listener(layer->ls, &layer_listener, &layer->rec);
    zwlr_layer_surface_v1_set_size(layer->ls, w, h);
    zwlr_layer_surface_v1_set_anchor(layer->ls, anchor);
    zwlr_layer_surface_v1_set_exclusive_zone(layer->ls, exclusive);
    wl_surface_commit(layer->surface);
    pump_roundtrip(server, disp);
    assert(layer->rec.configured);
    layer->buffer = create_shm_buffer(state->shm, w, h);
    wl_surface_attach(layer->surface, layer->buffer, 0, 0);
    wl_surface_commit(layer->surface);
    pump_roundtrip(server, disp);
    assert(wl_display_get_error(disp) == 0);
}

static void destroy_client_layer(struct client_layer *layer)
{
    if (layer->ls) {
        zwlr_layer_surface_v1_destroy(layer->ls);
    }
    if (layer->surface) {
        wl_surface_destroy(layer->surface);
    }
    if (layer->buffer) {
        wl_buffer_destroy(layer->buffer);
    }
}

static void create_mapped_layer_popup(struct woodland_server *server, struct wl_display *disp,
                                      struct client_state *state, struct client_layer *layer,
                                      struct xdg_positioner *pos, int32_t w, int32_t h,
                                      struct client_popup *pop)
{
    memset(pop, 0, sizeof(*pop));
    pop->surface = wl_compositor_create_surface(state->compositor);
    wl_surface_add_listener(pop->surface, &wl_surface_listener, NULL);
    pop->xdg_surface = xdg_wm_base_get_xdg_surface(state->wm_base, pop->surface);
    xdg_surface_add_listener(pop->xdg_surface, &popup_surface_listener, &pop->rec);
    pop->popup = xdg_surface_get_popup(pop->xdg_surface, NULL, pos);
    assert(pop->popup != NULL);
    xdg_popup_add_listener(pop->popup, &popup_listener, &pop->rec);
    zwlr_layer_surface_v1_get_popup(layer->ls, pop->popup);
    wl_surface_commit(pop->surface);
    pump_roundtrip(server, disp);
    assert(pop->rec.configure_count >= 1);
    pop->buffer = create_shm_buffer(state->shm, w, h);
    wl_surface_attach(pop->surface, pop->buffer, 0, 0);
    wl_surface_commit(pop->surface);
    pump_roundtrip(server, disp);
    assert(wl_display_get_error(disp) == 0);
}

static void destroy_client_popup(struct client_popup *pop)
{
    if (pop->popup) {
        xdg_popup_destroy(pop->popup);
    }
    if (pop->xdg_surface) {
        xdg_surface_destroy(pop->xdg_surface);
    }
    if (pop->surface) {
        wl_surface_destroy(pop->surface);
    }
    if (pop->buffer) {
        wl_buffer_destroy(pop->buffer);
    }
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
    wl_surface_add_listener(win->surface, &wl_surface_listener, &win->rec);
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

/* 以指定 xdg_wm_base bind 版本上限再连一个客户端（低版本门控用例） */
static struct wl_display *connect_client(struct woodland_server *server, uint32_t wm_base_cap,
                                         struct client_state *state)
{
    memset(state, 0, sizeof(*state));
    state->wm_base_bind_cap = wm_base_cap;

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
    struct wl_client *client = wl_client_create(server->display, fds[0]);
    assert(client != NULL);
    struct wl_display *disp = wl_display_connect_to_fd(fds[1]);
    assert(disp != NULL);

    state->registry = wl_display_get_registry(disp);
    assert(state->registry != NULL);
    wl_registry_add_listener(state->registry, &registry_listener, state);
    pump_roundtrip(server, disp);
    assert(state->wm_base != NULL);
    xdg_wm_base_add_listener(state->wm_base, &wm_base_listener, NULL);
    return disp;
}

static void disconnect_client(struct woodland_server *server, struct client_state *state,
                              struct wl_display *disp)
{
    if (state->wm_base) {
        xdg_wm_base_destroy(state->wm_base);
    }
    if (state->shm) {
        wl_shm_destroy(state->shm);
    }
    if (state->compositor) {
        wl_compositor_destroy(state->compositor);
    }
    if (state->registry) {
        wl_registry_destroy(state->registry);
    }
    pump_roundtrip(server, disp);
    wl_display_disconnect(disp);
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

    server.compositor = wlr_compositor_create(server.display, 6, server.renderer);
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
    assert(woodland_layer_init(&server));
    assert(woodland_protocol_init(&server));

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

    /* 1. 导出版本校验 */
    assert(state.compositor != NULL);
    assert(state.compositor_version == 6);
    assert(state.shm != NULL);
    assert(state.wm_base != NULL);
    assert(state.wm_base_version == 7);
    assert(state.deco_mgr != NULL);
    assert(state.deco_mgr_version == 2);
    assert(state.layer_shell != NULL);
    assert(state.layer_shell_version == 5);
    assert(state.system_bell != NULL);
    assert(state.system_bell_version == 1);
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

    /* 6. zxdg_decoration_manager_v1 v2：允许在已 attach buffer / mapped 后再创建 decoration */
    struct deco_record deco_rec = {0};
    struct zxdg_toplevel_decoration_v1 *deco =
        zxdg_decoration_manager_v1_get_toplevel_decoration(state.deco_mgr, win1.toplevel);
    assert(deco != NULL);
    zxdg_toplevel_decoration_v1_add_listener(deco, &deco_listener, &deco_rec);
    zxdg_toplevel_decoration_v1_set_mode(deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    pump_roundtrip(&server, client_display);
    assert(wl_display_get_error(client_display) == 0);
    assert(deco_rec.configured);
    assert(deco_rec.mode == ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    assert(win1.view->ssd != NULL);
    struct woodland_ssd_margins deco_margins = {0};
    woodland_ssd_get_margins_for_mode(win1.view, WOODLAND_VIEW_MODE_NORMAL, &deco_margins);
    assert(win1.rec.bounds_w == 800 - deco_margins.left - deco_margins.right);
    assert(win1.rec.bounds_h == 550 - deco_margins.top - deco_margins.bottom);

    /* 6b. SSD 覆盖值变更（隐藏标题栏）刷新 bounds，纯改色不发多余 configure_bounds */
    win1.view->ssd_overrides.titlebar_set = true;
    win1.view->ssd_overrides.titlebar_hidden = true;
    struct woodland_ssd_margins hidden_margins = {0};
    woodland_ssd_get_margins_for_mode(win1.view, WOODLAND_VIEW_MODE_NORMAL, &hidden_margins);
    assert(hidden_margins.top < deco_margins.top);
    woodland_ssd_deco_changed(win1.view);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.bounds_w == 800 - hidden_margins.left - hidden_margins.right);
    assert(win1.rec.bounds_h == 550 - hidden_margins.top - hidden_margins.bottom);

    prev_bounds_count = win1.rec.bounds_count;
    win1.view->ssd_overrides.border_set = true;
    win1.view->ssd_overrides.border_width = hidden_margins.left;
    win1.view->ssd_overrides.border_rgba = 0x112233ff;
    woodland_ssd_deco_changed(win1.view);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.bounds_count == prev_bounds_count);

    win1.view->ssd_overrides = (struct woodland_ssd_overrides){0};
    woodland_ssd_deco_changed(win1.view);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.bounds_w == 800 - deco_margins.left - deco_margins.right);
    assert(win1.rec.bounds_h == 550 - deco_margins.top - deco_margins.bottom);

    /* 6c. 销毁 decoration 后等待下次 commit 才退回 CSD；若在 commit 前重建则保留 SSD */
    zxdg_toplevel_decoration_v1_destroy(deco);
    pump_roundtrip(&server, client_display);
    assert(win1.view->ssd != NULL);

    struct deco_record deco_rec2 = {0};
    struct zxdg_toplevel_decoration_v1 *deco2 =
        zxdg_decoration_manager_v1_get_toplevel_decoration(state.deco_mgr, win1.toplevel);
    assert(deco2 != NULL);
    zxdg_toplevel_decoration_v1_add_listener(deco2, &deco_listener, &deco_rec2);
    zxdg_toplevel_decoration_v1_set_mode(deco2, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    wl_surface_commit(win1.surface);
    pump_roundtrip(&server, client_display);
    assert(win1.view->ssd != NULL);
    assert(!win1.view->deco_csd);

    zxdg_toplevel_decoration_v1_destroy(deco2);
    pump_roundtrip(&server, client_display);
    assert(win1.view->ssd != NULL);
    wl_surface_commit(win1.surface);
    pump_roundtrip(&server, client_display);
    assert(win1.view->ssd == NULL);
    assert(win1.view->deco_csd);
    assert(win1.rec.bounds_w == 800);
    assert(win1.rec.bounds_h == 550);

    /* 6d. 最大化/贴边窗口在 CSD <-> SSD 动态切换与销毁重置后必须按新边距重贴合 */
    assert(woodland_view_transition_ok(woodland_view_set_maximized(win1.view, true)));
    pump_roundtrip(&server, client_display);
    struct wlr_box saved_restore = win1.view->presentation.restore_geometry;
    assert(win1.view->scene_tree->node.x == 0 && win1.view->scene_tree->node.y == 0);
    assert(win1.rec.width == 800 && win1.rec.height == 550);

    struct deco_record max_deco_rec = {0};
    struct zxdg_toplevel_decoration_v1 *max_deco =
        zxdg_decoration_manager_v1_get_toplevel_decoration(state.deco_mgr, win1.toplevel);
    assert(max_deco != NULL);
    zxdg_toplevel_decoration_v1_add_listener(max_deco, &deco_listener, &max_deco_rec);
    zxdg_toplevel_decoration_v1_set_mode(max_deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    pump_roundtrip(&server, client_display);
    struct woodland_ssd_margins max_margins = {0};
    woodland_ssd_get_margins(win1.view, &max_margins);
    assert(max_margins.top > 0);
    assert(win1.view->scene_tree->node.x == max_margins.left);
    assert(win1.view->scene_tree->node.y == max_margins.top);
    assert(win1.rec.width == 800 - max_margins.left - max_margins.right);
    assert(win1.rec.height == 550 - max_margins.top - max_margins.bottom);
    assert(wlr_box_equal(&win1.view->presentation.restore_geometry, &saved_restore));

    zxdg_toplevel_decoration_v1_destroy(max_deco);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(win1.surface);
    pump_roundtrip(&server, client_display);
    assert(win1.view->ssd == NULL);
    assert(win1.view->scene_tree->node.x == 0 && win1.view->scene_tree->node.y == 0);
    assert(win1.rec.width == 800 && win1.rec.height == 550);
    assert(wlr_box_equal(&win1.view->presentation.restore_geometry, &saved_restore));

    assert(woodland_view_transition_ok(woodland_view_set_maximized(win1.view, false)));
    pump_roundtrip(&server, client_display);

    assert(woodland_view_transition_ok(woodland_view_set_snap(win1.view, WLR_EDGE_LEFT, NULL)));
    pump_roundtrip(&server, client_display);
    struct wlr_box saved_snap = win1.view->snap_saved_geometry;
    assert(win1.view->scene_tree->node.x == 0 && win1.view->scene_tree->node.y == 0);
    assert(win1.rec.width == 400 && win1.rec.height == 550);

    struct deco_record snap_deco_rec = {0};
    struct zxdg_toplevel_decoration_v1 *snap_deco =
        zxdg_decoration_manager_v1_get_toplevel_decoration(state.deco_mgr, win1.toplevel);
    assert(snap_deco != NULL);
    zxdg_toplevel_decoration_v1_add_listener(snap_deco, &deco_listener, &snap_deco_rec);
    zxdg_toplevel_decoration_v1_set_mode(snap_deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    pump_roundtrip(&server, client_display);
    struct woodland_ssd_margins snap_margins = {0};
    woodland_ssd_get_margins(win1.view, &snap_margins);
    assert(snap_margins.top > 0);
    assert(win1.view->scene_tree->node.x == snap_margins.left);
    assert(win1.view->scene_tree->node.y == snap_margins.top);
    assert(win1.rec.width == 400 - snap_margins.left - snap_margins.right);
    assert(win1.rec.height == 550 - snap_margins.top - snap_margins.bottom);
    assert(wlr_box_equal(&win1.view->snap_saved_geometry, &saved_snap));

    zxdg_toplevel_decoration_v1_destroy(snap_deco);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(win1.surface);
    pump_roundtrip(&server, client_display);
    assert(win1.view->ssd == NULL);
    assert(win1.view->scene_tree->node.x == 0 && win1.view->scene_tree->node.y == 0);
    assert(win1.rec.width == 400 && win1.rec.height == 550);
    assert(wlr_box_equal(&win1.view->snap_saved_geometry, &saved_snap));

    woodland_view_clear_snap(win1.view);
    pump_roundtrip(&server, client_display);

    /* 7. zwlr_layer_shell_v1 v5：角落锚定表面 via set_exclusive_edge 消歧独占边 */
    struct wl_surface *layer_surf = wl_compositor_create_surface(state.compositor);
    wl_surface_add_listener(layer_surf, &wl_surface_listener, NULL);
    struct zwlr_layer_surface_v1 *ls = zwlr_layer_shell_v1_get_layer_surface(
        state.layer_shell, layer_surf, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-corner");
    assert(ls != NULL);
    struct layer_record layer_rec = {0};
    zwlr_layer_surface_v1_add_listener(ls, &layer_listener, &layer_rec);
    zwlr_layer_surface_v1_set_size(ls, 200, 40);
    zwlr_layer_surface_v1_set_anchor(
        ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(ls, 40);
    zwlr_layer_surface_v1_set_exclusive_edge(ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM);
    wl_surface_commit(layer_surf);
    pump_roundtrip(&server, client_display);
    assert(layer_rec.configured);
    struct wl_buffer *layer_buf = create_shm_buffer(state.shm, 200, 40);
    wl_surface_attach(layer_surf, layer_buf, 0, 0);
    wl_surface_commit(layer_surf);
    pump_roundtrip(&server, client_display);
    assert(wl_display_get_error(client_display) == 0);
    assert(wo->usable_area.height == 600 - 40);
    zwlr_layer_surface_v1_destroy(ls);
    wl_surface_destroy(layer_surf);
    wl_buffer_destroy(layer_buf);
    pump_roundtrip(&server, client_display);

    /* 8. 跨屏接缝拖动：相交输出集合不变但中心输出切换时，bounds 仍需更新 */
    struct wlr_output *out2 = wlr_headless_add_output(server.backend, 640, 480);
    assert(out2 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out2);
    wlr_output_layout_add(server.output_layout, out2, 800, 0);
    struct woodland_output *wo2 = NULL;
    struct woodland_output *wo_it;
    wl_list_for_each(wo_it, &server.outputs, link)
    {
        if (wo_it->wlr_output == out2) {
            wo2 = wo_it;
            break;
        }
    }
    assert(wo2 != NULL);
    wo->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 800, .height = 550};
    wo->usable_area_valid = true;
    wo2->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 640, .height = 480};
    wo2->usable_area_valid = true;

    struct wlr_box win1_content = {0};
    woodland_view_content_box(win1.view, &win1_content);
    assert(win1_content.width >= 100);
    wlr_scene_node_set_position(&win1.view->scene_tree->node, 800 - win1_content.width / 2 - 20,
                                100);
    woodland_view_update_outputs(win1.view);
    pump_roundtrip(&server, client_display);
    uint64_t straddle_outputs = win1.view->outputs;
    assert(woodland_output_for_view(win1.view) == wo);
    assert(win1.rec.bounds_w == 800);
    assert(win1.rec.bounds_h == 550);

    wlr_scene_node_set_position(&win1.view->scene_tree->node, 800 - win1_content.width / 2 + 20,
                                100);
    woodland_view_update_outputs(win1.view);
    pump_roundtrip(&server, client_display);
    assert(win1.view->outputs == straddle_outputs);
    assert(woodland_output_for_view(win1.view) == wo2);
    assert(win1.rec.bounds_w == 640);
    assert(win1.rec.bounds_h == 480);

    /* 11. popup reposition 与 reactive 重新约束（执行顺序在 9/10 之前：
     *     为避免与 #159 第 10 节的插入点冲突而前置；本节自带状态复位，
     *     且不触碰 win1，第 9/10 节的 setup 不受影响） */
    /* 第 8 节结束时 wo 的 usable_area 高度为 550，这里复位到 800x600 */
    wo->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 800, .height = 600};
    wo->usable_area_valid = true;
    struct client_window pwin;
    create_mapped_window(&server, client_display, &state, 800, 600, &pwin);
    /* 摆到输出原点并清掉入场动画偏移，使约束盒计算落在确定的位置 */
    wlr_scene_node_set_position(&pwin.view->scene_tree->node, 0, 0);
    wlr_scene_node_set_position(&pwin.view->root_tree->node, 0, 0);
    woodland_view_update_outputs(pwin.view);
    pump_roundtrip(&server, client_display);

    /* popup A：grab 后贴边弹出，初始几何应被 flip_y/slide_x 约束到 (600,450) */
    struct client_popup pop_a;
    struct xdg_positioner *pos_a = make_positioner(
        &state, 200, 100, 700, 550, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        false);
    create_mapped_popup(&server, client_display, &state, pwin.xdg_surface, pos_a, 200, 100, true,
                        &pop_a);
    xdg_positioner_destroy(pos_a);
    assert(pop_a.rec.x == 600 && pop_a.rec.y == 450 && pop_a.rec.width == 200 &&
           pop_a.rec.height == 100);
    assert(pop_a.rec.repositioned_count == 0);

    /* reposition 到不贴边位置：repositioned(token) 必须在对应 configure 之前 */
    struct xdg_positioner *pos_a2 = make_positioner(
        &state, 200, 100, 100, 100, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_NONE, false);
    reposition_popup(&server, client_display, &pop_a, pos_a2, 42);
    xdg_positioner_destroy(pos_a2);
    assert(pop_a.rec.repositioned_count == 1 && pop_a.rec.last_token == 42);
    assert(pop_a.rec.repositioned_seq < pop_a.rec.configure_seq);
    assert(pop_a.rec.x == 110 && pop_a.rec.y == 110);

    /* 连续两次 reposition（中间不往返）：最终几何与最后 token 对应 */
    struct xdg_positioner *pos_a3 = make_positioner(
        &state, 200, 100, 150, 150, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_NONE, false);
    struct xdg_positioner *pos_a4 = make_positioner(
        &state, 200, 100, 200, 200, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_NONE, false);
    xdg_popup_reposition(pop_a.popup, pos_a3, 44);
    xdg_popup_reposition(pop_a.popup, pos_a4, 45);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_a.surface);
    pump_roundtrip(&server, client_display);
    xdg_positioner_destroy(pos_a3);
    xdg_positioner_destroy(pos_a4);
    assert(pop_a.rec.last_token == 45);
    assert(pop_a.rec.x == 210 && pop_a.rec.y == 210);

    /* A 回到贴边位置，作为非 reactive 对照组 */
    struct xdg_positioner *pos_a5 = make_positioner(
        &state, 200, 100, 700, 550, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        false);
    reposition_popup(&server, client_display, &pop_a, pos_a5, 46);
    xdg_positioner_destroy(pos_a5);
    assert(pop_a.rec.x == 600 && pop_a.rec.y == 450);
    int pop_a_configures = pop_a.rec.configure_count;

    /* popup B：reactive，同样的贴边锚点 */
    struct client_popup pop_b;
    struct xdg_positioner *pos_b = make_positioner(
        &state, 200, 100, 700, 550, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        true);
    create_mapped_popup(&server, client_display, &state, pwin.xdg_surface, pos_b, 200, 100, false,
                        &pop_b);
    xdg_positioner_destroy(pos_b);
    assert(pop_b.rec.x == 600 && pop_b.rec.y == 450);
    int pop_b_configures = pop_b.rec.configure_count;

    /* 父窗口左移 100：reactive 的 B 应滑到 (700,450)，非 reactive 的 A 不动 */
    wlr_scene_node_set_position(&pwin.view->scene_tree->node, -100, 0);
    woodland_view_update_outputs(pwin.view);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_b.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_b.rec.configure_count > pop_b_configures);
    assert(pop_b.rec.x == 700 && pop_b.rec.y == 450);
    assert(pop_a.rec.configure_count == pop_a_configures);

    /* popup 场景容器应跟随父窗口：B 的布局坐标 = 父原点(-100,0) + 几何(700,450) */
    bool found_b_tree = false;
    struct wlr_xdg_popup *srv_popup;
    wl_list_for_each(srv_popup, &pwin.view->xdg_toplevel->base->popups, link)
    {
        if (srv_popup->current.geometry.x == 700 && srv_popup->base->data) {
            struct wlr_scene_tree *tree = srv_popup->base->data;
            int lx = 0, ly = 0;
            wlr_scene_node_coords(&tree->node, &lx, &ly);
            assert(lx == 600 && ly == 450);
            found_b_tree = true;
        }
    }
    assert(found_b_tree);

    /* 嵌套 popup C（B 的子菜单，reactive）：初始应 flip_x 到 (-50,60) */
    struct client_popup pop_c;
    struct xdg_positioner *pos_c = make_positioner(
        &state, 150, 80, 100, 50, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
            XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
            XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y,
        true);
    create_mapped_popup(&server, client_display, &state, pop_b.xdg_surface, pos_c, 150, 80, false,
                        &pop_c);
    xdg_positioner_destroy(pos_c);
    assert(pop_c.rec.x == -50 && pop_c.rec.y == 60);
    int pop_c_configures = pop_c.rec.configure_count;

    /* 父窗口左移到 -200：B 不再需要 slide 到 (710,450)，B 生效后 C 应展开到 (110,60) */
    wlr_scene_node_set_position(&pwin.view->scene_tree->node, -200, 0);
    woodland_view_update_outputs(pwin.view);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_b.surface);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_c.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_b.rec.x == 710 && pop_b.rec.y == 450);
    assert(pop_c.rec.configure_count > pop_c_configures);
    assert(pop_c.rec.x == 110 && pop_c.rec.y == 60);

    /* 销毁 A 后再移动父窗口：不崩，B 仍 reactive 回到 (600,450) */
    destroy_client_popup(&pop_a);
    pump_roundtrip(&server, client_display);
    wlr_scene_node_set_position(&pwin.view->scene_tree->node, 0, 0);
    woodland_view_update_outputs(pwin.view);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_b.surface);
    pump_roundtrip(&server, client_display);
    assert(wl_display_get_error(client_display) == 0);
    assert(pop_b.rec.x == 600 && pop_b.rec.y == 450);

    destroy_client_popup(&pop_c);
    destroy_client_popup(&pop_b);
    destroy_client_window(&pwin);
    pump_roundtrip(&server, client_display);

    /* 先销毁父 toplevel、再销毁仍打开的 popup（客户端带菜单退出时的
     * 资源销毁顺序）：wlroots 在 toplevel destroy 事件之后才销毁子
     * popup，视图销毁须先摘除 popup 链表节点，否则 popup 的 destroy
     * 回调会写穿已释放的链表头（ASan 下可检出） */
    struct client_window dwin;
    create_mapped_window(&server, client_display, &state, 300, 200, &dwin);
    struct client_popup pop_n;
    struct xdg_positioner *pos_n = make_positioner(
        &state, 120, 80, 10, 10, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y |
            XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X |
            XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_Y,
        true);
    create_mapped_popup(&server, client_display, &state, dwin.xdg_surface, pos_n, 120, 80, false,
                        &pop_n);
    xdg_positioner_destroy(pos_n);
    destroy_client_window(&dwin);
    pump_roundtrip(&server, client_display);
    assert(wl_display_get_error(client_display) == 0);
    destroy_client_popup(&pop_n);
    pump_roundtrip(&server, client_display);
    assert(wl_display_get_error(client_display) == 0);

    /* 父先销毁后服务器仍可正常建窗 */
    struct client_window dwin2;
    create_mapped_window(&server, client_display, &state, 200, 150, &dwin2);
    destroy_client_window(&dwin2);
    pump_roundtrip(&server, client_display);

    /* v3 客户端：popup 可正常弹出（不发送 since-4 的 reposition 请求） */
    struct client_state state_v3;
    struct wl_display *disp_v3 = connect_client(&server, 3, &state_v3);
    assert(wl_proxy_get_version((struct wl_proxy *)state_v3.wm_base) == 3);
    struct client_window win_v3;
    create_mapped_window(&server, disp_v3, &state_v3, 300, 200, &win_v3);
    struct client_popup pop_v3;
    struct xdg_positioner *pos_v3 = make_positioner(
        &state_v3, 200, 100, 700, 550, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        false);
    create_mapped_popup(&server, disp_v3, &state_v3, win_v3.xdg_surface, pos_v3, 200, 100, false,
                        &pop_v3);
    xdg_positioner_destroy(pos_v3);
    assert(pop_v3.rec.configure_count >= 1);
    assert(pop_v3.rec.repositioned_count == 0);
    assert(wl_display_get_error(disp_v3) == 0);
    destroy_client_popup(&pop_v3);
    destroy_client_window(&win_v3);
    disconnect_client(&server, &state_v3, disp_v3);

    /* 12. 跨屏 reactive：选屏吃未约束候选、邻屏 workarea 变化、layer 菜单随输出位移 */
    struct wl_output *client_wo2 = NULL;
    for (int i = 0; i < state.output_count; i++) {
        if (state.outputs[i].mode_w == 640 && state.outputs[i].mode_h == 480) {
            client_wo2 = state.outputs[i].output;
        }
    }
    assert(client_wo2 != NULL);

    struct client_window qwin;
    create_mapped_window(&server, client_display, &state, 800, 600, &qwin);
    wlr_scene_node_set_position(&qwin.view->scene_tree->node, 0, 0);
    wlr_scene_node_set_position(&qwin.view->root_tree->node, 0, 0);
    woodland_view_update_outputs(qwin.view);
    pump_roundtrip(&server, client_display);

    /* 菜单 D：左屏上被 slide 到 (600,310) */
    struct client_popup pop_d;
    struct xdg_positioner *pos_d = make_positioner(
        &state, 200, 100, 700, 300, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        true);
    create_mapped_popup(&server, client_display, &state, qwin.xdg_surface, pos_d, 200, 100, false,
                        &pop_d);
    xdg_positioner_destroy(pos_d);
    assert(pop_d.rec.x == 600 && pop_d.rec.y == 310);

    /* 窗口右移 100 跨过接缝：未约束候选 (810,310) 在右屏，应改用右屏盒子 (710,310)，
     * 而不是被旧屏盒子 slide 回 (500,310) */
    wlr_scene_node_set_position(&qwin.view->scene_tree->node, 100, 0);
    woodland_view_update_outputs(qwin.view);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_d.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_d.rec.x == 710 && pop_d.rec.y == 310);

    /* 右屏底部面板预留 100：窗口中心在左屏，菜单在右屏，仍应 flip 到 (710,200) */
    struct client_layer panel;
    create_mapped_layer(&server, client_display, &state, client_wo2, 640, 100,
                        ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                            ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                        100, &panel);
    wl_surface_commit(pop_d.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_d.rec.x == 710 && pop_d.rec.y == 200);

    destroy_client_layer(&panel);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_d.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_d.rec.x == 710 && pop_d.rec.y == 310);

    wlr_scene_node_set_position(&qwin.view->scene_tree->node, 0, 0);
    woodland_view_update_outputs(qwin.view);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_d.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_d.rec.x == 600 && pop_d.rec.y == 310);
    destroy_client_popup(&pop_d);

    /* 错落排布：右屏下移到 (800,100)。菜单 F 未约束原点 (790,60) 在左屏
     * slide 到 (700,60)；父窗口右移 70 后未约束原点 (860,60) 离右屏更近，
     * 但 flip_y 后仍在右屏上方不可见，应改用左屏盒子 slide 到布局
     * (700,60)，相对父窗口 (630,60) */
    wlr_output_layout_add(server.output_layout, wo2->wlr_output, 800, 100);
    pump_roundtrip(&server, client_display);

    struct client_popup pop_f;
    struct xdg_positioner *pos_f = make_positioner(
        &state, 100, 30, 780, 50, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        true);
    create_mapped_popup(&server, client_display, &state, qwin.xdg_surface, pos_f, 100, 30, false,
                        &pop_f);
    xdg_positioner_destroy(pos_f);
    assert(pop_f.rec.x == 700 && pop_f.rec.y == 60);

    wlr_scene_node_set_position(&qwin.view->scene_tree->node, 70, 0);
    woodland_view_update_outputs(qwin.view);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_f.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_f.rec.x == 630 && pop_f.rec.y == 60);

    destroy_client_popup(&pop_f);
    wlr_scene_node_set_position(&qwin.view->scene_tree->node, 0, 0);
    woodland_view_update_outputs(qwin.view);
    wlr_output_layout_add(server.output_layout, wo2->wlr_output, 800, 0);
    pump_roundtrip(&server, client_display);

    /* 禁用左屏（从 layout 摘除，usable_area 缓存仍在）：菜单应落在右屏，
     * 不得被已禁用输出的缓存 workarea 吸走 */
    wlr_output_layout_remove(server.output_layout, wo->wlr_output);
    wlr_scene_node_set_position(&qwin.view->scene_tree->node, 800, 0);
    woodland_view_update_outputs(qwin.view);
    pump_roundtrip(&server, client_display);

    struct client_popup pop_g;
    struct xdg_positioner *pos_g = make_positioner(
        &state, 150, 100, 20, 300, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
        XDG_POSITIONER_GRAVITY_BOTTOM_LEFT, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X, true);
    create_mapped_popup(&server, client_display, &state, qwin.xdg_surface, pos_g, 150, 100, false,
                        &pop_g);
    xdg_positioner_destroy(pos_g);
    /* 未约束原点布局 (670,310)：右屏 slide 到 800，相对父窗口 x=0 */
    assert(pop_g.rec.x == 0 && pop_g.rec.y == 310);

    destroy_client_popup(&pop_g);
    wlr_output_layout_add(server.output_layout, wo->wlr_output, 0, 0);
    wlr_scene_node_set_position(&qwin.view->scene_tree->node, 0, 0);
    woodland_view_update_outputs(qwin.view);
    pump_roundtrip(&server, client_display);

    /* 高菜单不得脱离父窗口：父窗口在较矮的右屏，菜单 260 高上下都放不下，
     * 左屏更高能整块放下但 slide 后与父窗口脱离，应优先贴附的右屏结果 */
    struct client_window qwin2;
    create_mapped_window(&server, client_display, &state, 400, 480, &qwin2);
    wlr_scene_node_set_position(&qwin2.view->scene_tree->node, 900, 0);
    wlr_scene_node_set_position(&qwin2.view->root_tree->node, 0, 0);
    woodland_view_update_outputs(qwin2.view);
    pump_roundtrip(&server, client_display);

    struct client_popup pop_h;
    struct xdg_positioner *pos_h = make_positioner(
        &state, 200, 260, 200, 235, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_Y | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        true);
    create_mapped_popup(&server, client_display, &state, qwin2.xdg_surface, pos_h, 200, 260, false,
                        &pop_h);
    xdg_positioner_destroy(pos_h);
    /* 右屏 flip 后仍溢出顶部故不翻转，菜单保持 (210,245) 贴附父窗口；
     * 左屏整块可见但 slide 到布局 600 脱离父窗口，不得胜出 */
    assert(pop_h.rec.x == 210 && pop_h.rec.y == 245);

    destroy_client_popup(&pop_h);
    destroy_client_window(&qwin2);
    pump_roundtrip(&server, client_display);

    /* 错落空隙：右屏下移到 (800,300)，窗口在右屏 (810,300)。菜单只允许
     * slide_x，未约束原点 (650,200) 贴附窗口且在左屏部分可见；左屏试
     * 约束 slide 到 600 脱离窗口，右屏试约束 slide 到 800 贴附但落在
     * 右屏上方空隙不可见——未调整几何应作为兜底胜出 */
    wlr_output_layout_add(server.output_layout, wo2->wlr_output, 800, 300);
    pump_roundtrip(&server, client_display);

    struct client_window qwin3;
    create_mapped_window(&server, client_display, &state, 400, 300, &qwin3);
    wlr_scene_node_set_position(&qwin3.view->scene_tree->node, 810, 300);
    woodland_view_update_outputs(qwin3.view);
    pump_roundtrip(&server, client_display);

    struct client_popup pop_i;
    struct xdg_positioner *pos_i = make_positioner(
        &state, 200, 100, 30, -10, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_TOP_LEFT, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X, true);
    create_mapped_popup(&server, client_display, &state, qwin3.xdg_surface, pos_i, 200, 100, false,
                        &pop_i);
    xdg_positioner_destroy(pos_i);
    assert(pop_i.rec.x == -160 && pop_i.rec.y == -100);

    destroy_client_popup(&pop_i);
    destroy_client_window(&qwin3);

    /* 被裁剪的原位置不得压过完整可见的 resize 试约束：右屏错落
     * (800,300)，窗口在 (810,500)，菜单在 (650,550) 允许 resize_x。
     * 左屏试约束裁到 150 宽且脱离窗口，右屏试约束裁到 50 宽贴附且
     * 完整可见（5000 像素）；原位置在左屏有 7500 像素但仍有内容
     * 落在空隙里——应选右屏的完整 resize 结果 */
    struct client_window qwin4;
    create_mapped_window(&server, client_display, &state, 400, 300, &qwin4);
    wlr_scene_node_set_position(&qwin4.view->scene_tree->node, 810, 500);
    woodland_view_update_outputs(qwin4.view);
    pump_roundtrip(&server, client_display);

    struct client_popup pop_k;
    struct xdg_positioner *pos_k = make_positioner(
        &state, 200, 100, 30, 140, 10, 10, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_TOP_LEFT, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X, true);
    create_mapped_popup(&server, client_display, &state, qwin4.xdg_surface, pos_k, 200, 100, false,
                        &pop_k);
    xdg_positioner_destroy(pos_k);
    assert(pop_k.rec.x == -10 && pop_k.rec.y == 50 && pop_k.rec.width == 50);

    destroy_client_popup(&pop_k);
    destroy_client_window(&qwin4);
    wlr_output_layout_add(server.output_layout, wo2->wlr_output, 800, 0);
    pump_roundtrip(&server, client_display);

    /* 不等高输出上完整包含优先于可见面积：左屏工作区 (0,0,800,550)、
     * 右屏 (800,0,640,480)，窗口在 (700,0) 大小 400x480，菜单
     * 200x200 原点 (750,300) 只允许 resize_x。左屏试约束裁到 50 宽
     * 完整可见（10000 像素）；右屏试约束裁到 150 宽但底部 20 像素
     * 落在屏外（可见 27000 像素）。两者都贴附——应选左屏完整结果 */
    struct client_window qwin5;
    create_mapped_window(&server, client_display, &state, 400, 480, &qwin5);
    wlr_scene_node_set_position(&qwin5.view->scene_tree->node, 700, 0);
    woodland_view_update_outputs(qwin5.view);
    pump_roundtrip(&server, client_display);

    struct client_popup pop_l;
    struct xdg_positioner *pos_l = make_positioner(
        &state, 200, 200, 50, 300, 10, 10, XDG_POSITIONER_ANCHOR_TOP_LEFT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_RESIZE_X, true);
    create_mapped_popup(&server, client_display, &state, qwin5.xdg_surface, pos_l, 200, 200, false,
                        &pop_l);
    xdg_positioner_destroy(pos_l);
    assert(pop_l.rec.x == 50 && pop_l.rec.y == 300 && pop_l.rec.width == 50 &&
           pop_l.rec.height == 200);

    destroy_client_popup(&pop_l);
    destroy_client_window(&qwin5);
    pump_roundtrip(&server, client_display);

    /* 面板 ack 窄 configure 但不 resize：左屏底栏期望 900 宽，configure
     * 被钳到 800，表面仍 900 宽，悬垂部分在错落的右屏上可见。菜单在
     * 悬垂处向下打开应贴附已提交面板落在右屏，不得被左屏的贴附但
     * 不可见试约束抢走 */
    wlr_output_layout_add(server.output_layout, wo2->wlr_output, 800, 300);
    pump_roundtrip(&server, client_display);

    struct wl_output *client_wo = NULL;
    for (int i = 0; i < state.output_count; i++) {
        if (state.outputs[i].mode_w == 800 && state.outputs[i].mode_h == 600) {
            client_wo = state.outputs[i].output;
        }
    }
    assert(client_wo != NULL);

    /* 期望宽度 0（拉伸）得到 800 的 configure，ack 后仍提交 900 宽表面 */
    struct client_layer panel2;
    memset(&panel2, 0, sizeof(panel2));
    panel2.surface = wl_compositor_create_surface(state.compositor);
    wl_surface_add_listener(panel2.surface, &wl_surface_listener, NULL);
    panel2.ls = zwlr_layer_shell_v1_get_layer_surface(state.layer_shell, panel2.surface, client_wo,
                                                      ZWLR_LAYER_SHELL_V1_LAYER_TOP, "test-panel2");
    assert(panel2.ls != NULL);
    zwlr_layer_surface_v1_add_listener(panel2.ls, &layer_listener, &panel2.rec);
    zwlr_layer_surface_v1_set_size(panel2.ls, 0, 40);
    zwlr_layer_surface_v1_set_anchor(panel2.ls, ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                                     ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(panel2.ls, 0);
    wl_surface_commit(panel2.surface);
    pump_roundtrip(&server, client_display);
    assert(panel2.rec.configured && panel2.rec.width == 800);
    panel2.buffer = create_shm_buffer(state.shm, 900, 40);
    wl_surface_attach(panel2.surface, panel2.buffer, 0, 0);
    wl_surface_commit(panel2.surface);
    pump_roundtrip(&server, client_display);
    assert(wl_display_get_error(client_display) == 0);

    struct client_popup pop_j;
    struct xdg_positioner *pos_j = make_positioner(
        &state, 100, 100, 820, 0, 10, 40, XDG_POSITIONER_ANCHOR_BOTTOM_LEFT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT, XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X, true);
    create_mapped_layer_popup(&server, client_display, &state, &panel2, pos_j, 100, 100, &pop_j);
    xdg_positioner_destroy(pos_j);
    assert(pop_j.rec.x == 820 && pop_j.rec.y == 40);

    /* 面板 buffer-only 缩到 800（无 layer-shell 状态变化）：悬垂消失，
     * 已打开的 reactive 菜单须重新约束到左屏贴附面板 */
    struct wl_buffer *panel2_buf2 = create_shm_buffer(state.shm, 800, 40);
    wl_surface_attach(panel2.surface, panel2_buf2, 0, 0);
    wl_surface_commit(panel2.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_j.rec.x == 700 && pop_j.rec.y == 40);
    wl_buffer_destroy(panel2.buffer);
    panel2.buffer = panel2_buf2;

    destroy_client_popup(&pop_j);
    destroy_client_layer(&panel2);
    wlr_output_layout_add(server.output_layout, wo2->wlr_output, 800, 0);
    pump_roundtrip(&server, client_display);

    destroy_client_window(&qwin);
    pump_roundtrip(&server, client_display);

    /* layer 菜单：右屏顶栏的 reactive 菜单，输出纯位移后偏移不变、容器跟随 */
    struct client_layer bar;
    create_mapped_layer(&server, client_display, &state, client_wo2, 640, 40,
                        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                            ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT,
                        0, &bar);
    struct client_popup pop_e;
    struct xdg_positioner *pos_e = make_positioner(
        &state, 200, 100, 500, 0, 10, 40, XDG_POSITIONER_ANCHOR_BOTTOM_RIGHT,
        XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT,
        XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_FLIP_X | XDG_POSITIONER_CONSTRAINT_ADJUSTMENT_SLIDE_X,
        true);
    create_mapped_layer_popup(&server, client_display, &state, &bar, pos_e, 200, 100, &pop_e);
    xdg_positioner_destroy(pos_e);
    assert(pop_e.rec.x == 300 && pop_e.rec.y == 40);
    int pop_e_configures = pop_e.rec.configure_count;

    /* 对已有输出再次 add 即移动其 layout 坐标（wlroots 语义） */
    wlr_output_layout_add(server.output_layout, wo2->wlr_output, 900, 0);
    pump_roundtrip(&server, client_display);
    wl_surface_commit(pop_e.surface);
    pump_roundtrip(&server, client_display);
    assert(pop_e.rec.x == 300 && pop_e.rec.y == 40);
    assert(pop_e.rec.configure_count == pop_e_configures);

    /* 容器全局坐标应随输出位移到 (900,0)，popup 场景坐标 (1200,40) */
    bool found_e = false;
    struct wlr_scene_node *lnode;
    wl_list_for_each(lnode, &wo2->layer_tree[ZWLR_LAYER_SHELL_V1_LAYER_TOP]->children, link)
    {
        struct woodland_layer_surface *lsurf = lnode->data;
        struct woodland_layer_popup *lpop;
        wl_list_for_each(lpop, &lsurf->popups, link)
        {
            int lx = 0, ly = 0;
            wlr_scene_node_coords(&lpop->container->node, &lx, &ly);
            assert(lx == 900 && ly == 0);
            wlr_scene_node_coords(&lpop->scene_tree->node, &lx, &ly);
            assert(lx == 1200 && ly == 40);
            found_e = true;
        }
    }
    assert(found_e);

    wlr_output_layout_add(server.output_layout, wo2->wlr_output, 800, 0);
    pump_roundtrip(&server, client_display);
    destroy_client_popup(&pop_e);
    destroy_client_layer(&bar);
    pump_roundtrip(&server, client_display);
    assert(wl_display_get_error(client_display) == 0);


    /* 9. 垂直堆叠双屏：CSD 最大化窗口加 SSD 时旧 buffer 临时压到下方屏，
     *    客户端提交缩小后的 buffer 后必须清除过期输出成员。 */
    struct wlr_output *out3 = wlr_headless_add_output(server.backend, 800, 600);
    assert(out3 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out3);
    wlr_output_layout_add(server.output_layout, out3, 0, 600);
    struct woodland_output *wo3 = NULL;
    wl_list_for_each(wo_it, &server.outputs, link)
    {
        if (wo_it->wlr_output == out3) {
            wo3 = wo_it;
            break;
        }
    }
    assert(wo3 != NULL);
    wo->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 800, .height = 600};
    wo->usable_area_valid = true;
    wo3->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 800, .height = 600};
    wo3->usable_area_valid = true;

    wlr_scene_node_set_position(&win1.view->scene_tree->node, 0, 0);
    woodland_view_update_outputs(win1.view);
    assert(woodland_view_transition_ok(woodland_view_set_maximized(win1.view, true)));
    pump_roundtrip(&server, client_display);
    assert(win1.rec.width == 800 && win1.rec.height == 600);

    struct wl_buffer *max_buf = create_shm_buffer(state.shm, 800, 600);
    wl_surface_attach(win1.surface, max_buf, 0, 0);
    wl_surface_commit(win1.surface);
    pump_roundtrip(&server, client_display);
    assert(win1.view->outputs == wo->id_bit);

    struct deco_record stack_deco_rec = {0};
    struct zxdg_toplevel_decoration_v1 *stack_deco =
        zxdg_decoration_manager_v1_get_toplevel_decoration(state.deco_mgr, win1.toplevel);
    assert(stack_deco != NULL);
    zxdg_toplevel_decoration_v1_add_listener(stack_deco, &deco_listener, &stack_deco_rec);
    zxdg_toplevel_decoration_v1_set_mode(stack_deco, ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    pump_roundtrip(&server, client_display);
    assert(win1.rec.height < 600);
    assert((win1.view->outputs & wo3->id_bit) != 0);

    struct wl_buffer *resized_buf = create_shm_buffer(state.shm, win1.rec.width, win1.rec.height);
    wl_surface_attach(win1.surface, resized_buf, 0, 0);
    wl_surface_commit(win1.surface);
    pump_roundtrip(&server, client_display);
    assert((win1.view->outputs & wo3->id_bit) == 0);
    assert(win1.view->outputs == wo->id_bit);

    zxdg_toplevel_decoration_v1_destroy(stack_deco);
    wl_buffer_destroy(resized_buf);
    wl_buffer_destroy(max_buf);

    /* 10. 低版本 bind 门控：v4 只收 configure_bounds，v3 两者都不收，
     *     且后续 bounds/suspended 同步不得让低版本客户端报错或崩溃。
     *     广播版本仍为 7，门控由 wlroots 按资源版本发送（wlr_xdg_toplevel.c）。 */
    struct client_state v4_state;
    struct wl_display *v4_disp = connect_client(&server, 4, &v4_state);
    assert(v4_state.wm_base_version == 7);
    assert(wl_proxy_get_version((struct wl_proxy *)v4_state.wm_base) == 4);

    struct client_window v4_win;
    create_mapped_window(&server, v4_disp, &v4_state, 200, 150, &v4_win);
    assert(v4_win.rec.configured);
    assert(v4_win.rec.bounds_count >= 1);
    assert(v4_win.rec.bounds_w > 0 && v4_win.rec.bounds_h > 0);
    assert(v4_win.rec.wm_caps_seq == 0);
    assert(wl_display_get_error(v4_disp) == 0);

    /* workarea 收缩后 v4 客户端收到刷新后的 bounds（高度同步减少） */
    int32_t v4_bounds_h = v4_win.rec.bounds_h;
    int v4_bounds_count = v4_win.rec.bounds_count;
    struct woodland_output *v4_wo = woodland_output_for_view(v4_win.view);
    assert(v4_wo != NULL);
    v4_wo->usable_area.height -= 50;
    woodland_shell_handle_output_workarea_change(&server, v4_wo);
    pump_roundtrip(&server, v4_disp);
    assert(v4_win.rec.bounds_count == v4_bounds_count + 1);
    assert(v4_win.rec.bounds_h == v4_bounds_h - 50);
    assert(v4_win.rec.wm_caps_seq == 0);

    /* v6 suspended 对 v4 客户端不可见 */
    woodland_view_set_minimized(v4_win.view, true);
    pump_roundtrip(&server, v4_disp);
    assert(!v4_win.rec.suspended);
    woodland_view_set_minimized(v4_win.view, false);
    pump_roundtrip(&server, v4_disp);
    assert(wl_display_get_error(v4_disp) == 0);

    destroy_client_window(&v4_win);
    disconnect_client(&server, &v4_state, v4_disp);

    struct client_state v3_state;
    struct wl_display *v3_disp = connect_client(&server, 3, &v3_state);
    assert(v3_state.wm_base_version == 7);
    assert(wl_proxy_get_version((struct wl_proxy *)v3_state.wm_base) == 3);

    struct client_window v3_win;
    create_mapped_window(&server, v3_disp, &v3_state, 200, 150, &v3_win);
    assert(v3_win.rec.configured);
    assert(v3_win.rec.bounds_count == 0);
    assert(v3_win.rec.wm_caps_seq == 0);
    assert(wl_display_get_error(v3_disp) == 0);

    /* 服务端后续 bounds/suspended 同步对 v3 客户端仍不发新事件、不报错 */
    woodland_view_sync_bounds(v3_win.view);
    woodland_view_set_minimized(v3_win.view, true);
    pump_roundtrip(&server, v3_disp);
    assert(v3_win.rec.bounds_count == 0);
    assert(v3_win.rec.wm_caps_seq == 0);
    assert(!v3_win.rec.suspended);
    woodland_view_set_minimized(v3_win.view, false);
    pump_roundtrip(&server, v3_disp);
    assert(wl_display_get_error(v3_disp) == 0);

    destroy_client_window(&v3_win);
    disconnect_client(&server, &v3_state, v3_disp);

    /* 11. xdg-system-bell：未激活窗口响铃置 attention，聚焦清除，
     *     已激活窗口与无关联响铃不置位，重复响铃幂等。 */
    woodland_view_set_activated(win1.view, false);
    assert(!win1.view->attention);
    xdg_system_bell_v1_ring(state.system_bell, win1.surface);
    pump_roundtrip(&server, client_display);
    assert(win1.view->attention);
    xdg_system_bell_v1_ring(state.system_bell, win1.surface);
    pump_roundtrip(&server, client_display);
    assert(win1.view->attention);
    woodland_view_set_activated(win1.view, true);
    assert(!win1.view->attention);
    xdg_system_bell_v1_ring(state.system_bell, win1.surface);
    pump_roundtrip(&server, client_display);
    assert(!win1.view->attention);
    woodland_view_set_activated(win1.view, false);
    xdg_system_bell_v1_ring(state.system_bell, NULL);
    pump_roundtrip(&server, client_display);
    assert(!win1.view->attention);
    assert(wl_display_get_error(client_display) == 0);
    xdg_system_bell_v1_destroy(state.system_bell);

    /* 清理客户端代理 */
    destroy_client_window(&priv_win);
    destroy_client_window(&win1);
    zwlr_layer_shell_v1_destroy(state.layer_shell);
    zxdg_decoration_manager_v1_destroy(state.deco_mgr);
    xdg_wm_base_destroy(state.wm_base);
    wl_shm_destroy(state.shm);
    wl_compositor_destroy(state.compositor);
    wl_registry_destroy(registry);
    pump_roundtrip(&server, client_display);
    wl_display_disconnect(client_display);

    /* 清理服务端（严格逆序） */
    woodland_protocol_finish(&server);
    woodland_layer_finish(&server);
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
