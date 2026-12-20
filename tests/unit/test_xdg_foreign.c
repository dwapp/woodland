// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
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

#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>

#include "config.h"
#if WOODLAND_HAVE_EFFECTS
#include <scenefx/render/fx_renderer/fx_renderer.h>
#endif
#include "capture.h"
#include "cursor.h"
#include "focus.h"
#include "ime.h"
#include "layer.h"
#include "output.h"
#include "placement.h"
#include "protocol.h"
#include "scene.h"
#include "seat.h"
#include "session_lock.h"
#include "ssd.h"
#include "view.h"
#include "woodland.h"
#include "workspace.h"

#ifdef TEST_HAS_XDG_FOREIGN_CLIENT
#include <wayland-client.h>
#include "test-xdg-foreign-v2-client-protocol.h"
#include "test-xdg-foreign-xdg-shell-client-protocol.h"
#endif

/* ==================== 纯逻辑测试 ==================== */

static void test_parent_cycle_and_destroy_cleanup(void)
{
    struct woodland_server server = {0};
    wl_list_init(&server.views);
    wl_list_init(&server.workspaces);
    wl_signal_init(&server.view_mapped);
    wl_signal_init(&server.view_unmapped);
    wl_signal_init(&server.view_changed);
    wl_signal_init(&server.workspace_changed);

    struct woodland_view *a = calloc(1, sizeof(*a));
    struct woodland_view *b = calloc(1, sizeof(*b));
    assert(a && b);
    a->server = &server;
    b->server = &server;
    a->id = 1;
    b->id = 2;
    a->mapped = true;
    b->mapped = true;
    wl_list_insert(&server.views, &a->link);
    wl_list_insert(&server.views, &b->link);

    /* 自引用必须被拒绝 */
    woodland_view_set_parent(a, a);
    assert(a->parent == NULL);

    /* 正常建立 b -> a，再尝试制造环 a -> b 必须被拒绝 */
    woodland_view_set_parent(b, a);
    assert(b->parent == a);

    woodland_view_set_parent(a, b);
    assert(a->parent == NULL);
    assert(b->parent == a);

    /* 销毁父窗口必须清空子窗口的 parent 指针 */
    woodland_view_destroy(a);
    assert(b->parent == NULL);

    woodland_view_destroy(b);
}

/* ==================== 双客户端 xdg-foreign-v2 集成测试 ==================== */

#ifdef TEST_HAS_XDG_FOREIGN_CLIENT
struct client_ctx {
    struct wl_display *disp;
    struct wl_registry *reg;
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct zxdg_exporter_v2 *exporter;
    struct zxdg_importer_v2 *importer;
};

struct window_ctx {
    struct client_ctx *cli;
    struct wl_surface *surface;
    struct xdg_surface *xdg_surface;
    struct xdg_toplevel *toplevel;
    struct wl_buffer *buffer;
    bool configured;
};

struct exported_ctx {
    struct zxdg_exported_v2 *obj;
    char handle[128];
    bool got_handle;
};

struct imported_ctx {
    struct zxdg_imported_v2 *obj;
    bool destroyed;
};

static void sync_cb_done(void *data, struct wl_callback *cb, uint32_t serial)
{
    bool *done = data;
    *done = true;
    wl_callback_destroy(cb);
    (void)serial;
}

static const struct wl_callback_listener sync_cb_listener = {
    .done = sync_cb_done,
};

static void pump_roundtrip(struct wl_event_loop *loop, struct wl_display *server_disp,
                           struct wl_display *client_disp)
{
    bool done = false;
    struct wl_callback *cb = wl_display_sync(client_disp);
    assert(cb != NULL);
    wl_callback_add_listener(cb, &sync_cb_listener, &done);
    while (!done) {
        assert(wl_display_get_error(client_disp) == 0);
        wl_display_flush(client_disp);
        wl_event_loop_dispatch(loop, 0);
        wl_display_flush_clients(server_disp);
        wl_display_dispatch(client_disp);
    }
}

static void cli_wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener cli_wm_listener = {
    .ping = cli_wm_ping,
};

static void cli_reg_global(void *data, struct wl_registry *reg, uint32_t name,
                           const char *iface, uint32_t ver)
{
    (void)ver;
    struct client_ctx *c = data;
    if (strcmp(iface, "wl_compositor") == 0) {
        c->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    } else if (strcmp(iface, "wl_shm") == 0) {
        c->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, "xdg_wm_base") == 0) {
        c->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(c->wm_base, &cli_wm_listener, c);
    } else if (strcmp(iface, "zxdg_exporter_v2") == 0) {
        c->exporter = wl_registry_bind(reg, name, &zxdg_exporter_v2_interface, 1);
    } else if (strcmp(iface, "zxdg_importer_v2") == 0) {
        c->importer = wl_registry_bind(reg, name, &zxdg_importer_v2_interface, 1);
    }
}

static void cli_reg_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener cli_reg_listener = {
    .global = cli_reg_global,
    .global_remove = cli_reg_remove,
};

static void win_xdg_configure(void *data, struct xdg_surface *xsurf, uint32_t serial)
{
    struct window_ctx *w = data;
    xdg_surface_ack_configure(xsurf, serial);
    w->configured = true;
}

static const struct xdg_surface_listener win_xdg_listener = {
    .configure = win_xdg_configure,
};

static void exported_handle(void *data, struct zxdg_exported_v2 *exported, const char *handle)
{
    (void)exported;
    struct exported_ctx *e = data;
    snprintf(e->handle, sizeof(e->handle), "%s", handle);
    e->got_handle = true;
}

static const struct zxdg_exported_v2_listener exported_listener = {
    .handle = exported_handle,
};

static void imported_destroyed(void *data, struct zxdg_imported_v2 *imported)
{
    (void)imported;
    struct imported_ctx *imp = data;
    imp->destroyed = true;
}

static const struct zxdg_imported_v2_listener imported_listener = {
    .destroyed = imported_destroyed,
};

static struct wl_buffer *create_shm_buffer(struct wl_shm *shm, int w, int h, uint32_t pixel)
{
    int stride = w * 4;
    int size = stride * h;
    int fd = memfd_create("test-xdg-foreign", MFD_CLOEXEC);
    assert(fd >= 0);
    assert(ftruncate(fd, size) == 0);
    uint32_t *px = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    assert(px != MAP_FAILED);
    for (int i = 0; i < w * h; i++) {
        px[i] = pixel;
    }
    munmap(px, (size_t)size);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    assert(pool != NULL);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                                      WL_SHM_FORMAT_XRGB8888);
    assert(buf != NULL);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

static void client_connect(struct woodland_server *server, struct client_ctx *c)
{
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
    assert(wl_client_create(server->display, fds[0]) != NULL);
    c->disp = wl_display_connect_to_fd(fds[1]);
    assert(c->disp != NULL);
    c->reg = wl_display_get_registry(c->disp);
    wl_registry_add_listener(c->reg, &cli_reg_listener, c);
    pump_roundtrip(server->event_loop, server->display, c->disp);
    pump_roundtrip(server->event_loop, server->display, c->disp);
    assert(c->compositor && c->shm && c->wm_base && c->exporter && c->importer);
}

static void client_disconnect(struct client_ctx *c)
{
    zxdg_importer_v2_destroy(c->importer);
    zxdg_exporter_v2_destroy(c->exporter);
    xdg_wm_base_destroy(c->wm_base);
    wl_shm_destroy(c->shm);
    wl_compositor_destroy(c->compositor);
    wl_registry_destroy(c->reg);
    wl_display_disconnect(c->disp);
}

static void window_create_unmapped(struct woodland_server *server, struct client_ctx *c,
                                   struct window_ctx *w, const char *app_id)
{
    memset(w, 0, sizeof(*w));
    w->cli = c;
    w->surface = wl_compositor_create_surface(c->compositor);
    w->xdg_surface = xdg_wm_base_get_xdg_surface(c->wm_base, w->surface);
    xdg_surface_add_listener(w->xdg_surface, &win_xdg_listener, w);
    w->toplevel = xdg_surface_get_toplevel(w->xdg_surface);
    xdg_toplevel_set_app_id(w->toplevel, app_id);
    wl_surface_commit(w->surface);
    pump_roundtrip(server->event_loop, server->display, c->disp);
    assert(w->configured);
}

static void window_map(struct woodland_server *server, struct window_ctx *w, int width, int height)
{
    w->buffer = create_shm_buffer(w->cli->shm, width, height, 0xFF335577u);
    wl_surface_attach(w->surface, w->buffer, 0, 0);
    wl_surface_commit(w->surface);
    pump_roundtrip(server->event_loop, server->display, w->cli->disp);
}

static void window_destroy(struct window_ctx *w)
{
    if (w->buffer) {
        wl_buffer_destroy(w->buffer);
        w->buffer = NULL;
    }
    if (w->toplevel) {
        xdg_toplevel_destroy(w->toplevel);
        w->toplevel = NULL;
    }
    if (w->xdg_surface) {
        xdg_surface_destroy(w->xdg_surface);
        w->xdg_surface = NULL;
    }
    if (w->surface) {
        wl_surface_destroy(w->surface);
        w->surface = NULL;
    }
}

static struct woodland_view *find_view_by_app_id(struct woodland_server *server, const char *app_id)
{
    struct woodland_view *v;
    wl_list_for_each(v, &server->views, link)
    {
        if (v->app_id && strcmp(v->app_id, app_id) == 0) {
            return v;
        }
    }
    return NULL;
}

static int view_z_index(struct woodland_server *server, const struct woodland_view *target)
{
    int idx = 0;
    struct woodland_view *v;
    wl_list_for_each(v, &server->views, link)
    {
        if (v == target) {
            return idx;
        }
        idx++;
    }
    return -1;
}

static int test_two_client_xdg_foreign_v2(void)
{
    setenv("WLR_BACKENDS", "headless", 1);
#if !WOODLAND_HAVE_EFFECTS
    setenv("WLR_RENDERER", "pixman", 1);
#endif

    struct woodland_server server = {0};
    server.display = wl_display_create();
    assert(server.display != NULL);
    server.event_loop = wl_display_get_event_loop(server.display);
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
    assert(wlr_renderer_init_wl_display(server.renderer, server.display));
    server.compositor = wlr_compositor_create(server.display, 5, server.renderer);
    assert(server.compositor != NULL);
    assert(wlr_subcompositor_create(server.display) != NULL);
    assert(wlr_data_device_manager_create(server.display) != NULL);
    server.scene = wlr_scene_create();
    assert(server.scene != NULL);

    assert(woodland_output_init(&server));
    assert(woodland_cursor_init(&server));
    assert(woodland_seat_init(&server));
    assert(woodland_ime_init(&server));
    assert(woodland_session_lock_init(&server));
    assert(woodland_workspace_init(&server));
    assert(woodland_layer_init(&server));
    assert(woodland_shell_init(&server));
    assert(woodland_protocol_init(&server));
    assert(woodland_capture_init(&server));

    struct wlr_output *out = wlr_headless_add_output(server.backend, 1280, 720);
    assert(out != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out);
    wlr_output_layout_add(server.output_layout, out, 0, 0);
    struct woodland_output *wo = wl_container_of(server.outputs.next, wo, link);
    wo->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1280, .height = 720};
    wo->usable_area_valid = true;

    struct woodland_workspace *ws1 = server.active_workspace;
    assert(ws1 != NULL);
    struct woodland_workspace *ws2 = woodland_workspace_by_name(&server, "2");
    assert(ws2 != NULL);

    struct client_ctx cli_a = {0};
    struct client_ctx cli_b = {0};
    client_connect(&server, &cli_a);
    client_connect(&server, &cli_b);

    /* 1. Client A 映射并导出父窗口 P */
    struct window_ctx win_p;
    window_create_unmapped(&server, &cli_a, &win_p, "foreign-parent");
    window_map(&server, &win_p, 400, 300);

    struct woodland_view *view_p = find_view_by_app_id(&server, "foreign-parent");
    assert(view_p != NULL && view_p->mapped);

    struct exported_ctx exp1 = {0};
    exp1.obj = zxdg_exporter_v2_export_toplevel(cli_a.exporter, win_p.surface);
    zxdg_exported_v2_add_listener(exp1.obj, &exported_listener, &exp1);
    pump_roundtrip(server.event_loop, server.display, cli_a.disp);
    assert(exp1.got_handle && exp1.handle[0] != '\0');

    /* 2. Client B 导入 handle，在 map 之前 set_parent_of(C1)，再 map C1 */
    struct imported_ctx imp1 = {0};
    imp1.obj = zxdg_importer_v2_import_toplevel(cli_b.importer, exp1.handle);
    zxdg_imported_v2_add_listener(imp1.obj, &imported_listener, &imp1);

    struct window_ctx win_c1;
    window_create_unmapped(&server, &cli_b, &win_c1, "foreign-child-1");
    zxdg_imported_v2_set_parent_of(imp1.obj, win_c1.surface);
    pump_roundtrip(server.event_loop, server.display, cli_b.disp);
    assert(!imp1.destroyed);

    window_map(&server, &win_c1, 200, 100);
    struct woodland_view *view_c1 = find_view_by_app_id(&server, "foreign-child-1");
    assert(view_c1 != NULL && view_c1->mapped);
    assert(view_c1->parent == view_p);
    assert(view_c1->workspace == view_p->workspace);

    /* Z 序：C1 在 P 之上（server.views 下标更小） */
    assert(view_z_index(&server, view_c1) >= 0);
    assert(view_z_index(&server, view_c1) < view_z_index(&server, view_p));

    /* transient 居中：C1 外框中心与 P 外框中心对齐 */
    struct wlr_box box_p = {0}, box_c1 = {0};
    woodland_view_outer_box(view_p, &box_p);
    woodland_view_outer_box(view_c1, &box_c1);
    int cx_p = box_p.x + box_p.width / 2;
    int cy_p = box_p.y + box_p.height / 2;
    int cx_c1 = box_c1.x + box_c1.width / 2;
    int cy_c1 = box_c1.y + box_c1.height / 2;
    assert(abs(cx_p - cx_c1) <= 1);
    assert(abs(cy_p - cy_c1) <= 1);

    /* 聚焦父窗口 P 时，子窗口 C1 仍保持在 P 之上 */
    woodland_focus_view(view_p, true);
    assert(view_z_index(&server, view_c1) < view_z_index(&server, view_p));

    /* 3. map 后再 set_parent_of(C2)：跨工作区跟随并抬到父窗口之上 */
    struct window_ctx win_c2;
    window_create_unmapped(&server, &cli_b, &win_c2, "foreign-child-2");
    window_map(&server, &win_c2, 180, 100);
    struct woodland_view *view_c2 = find_view_by_app_id(&server, "foreign-child-2");
    assert(view_c2 != NULL && view_c2->parent == NULL);

    woodland_view_move_to_workspace(view_c2, ws2, false);
    assert(view_c2->workspace == ws2);
    woodland_focus_view(view_p, true);

    zxdg_imported_v2_set_parent_of(imp1.obj, win_c2.surface);
    pump_roundtrip(server.event_loop, server.display, cli_b.disp);
    assert(view_c2->parent == view_p);
    assert(view_c2->workspace == view_p->workspace);
    assert(view_z_index(&server, view_c2) < view_z_index(&server, view_p));

    /* 4. 撤销导出（zxdg_exported_v2.destroy）：导入方收到 destroyed，父子解绑 */
    zxdg_exported_v2_destroy(exp1.obj);
    pump_roundtrip(server.event_loop, server.display, cli_a.disp);
    pump_roundtrip(server.event_loop, server.display, cli_b.disp);
    assert(imp1.destroyed);
    assert(view_c1->parent == NULL);
    assert(view_c2->parent == NULL);
    zxdg_imported_v2_destroy(imp1.obj);

    /* 5. 导入已失效/非法 handle 立即收到 destroyed */
    struct imported_ctx imp_bad = {0};
    imp_bad.obj = zxdg_importer_v2_import_toplevel(cli_b.importer, exp1.handle);
    zxdg_imported_v2_add_listener(imp_bad.obj, &imported_listener, &imp_bad);
    pump_roundtrip(server.event_loop, server.display, cli_b.disp);
    assert(imp_bad.destroyed);
    zxdg_imported_v2_destroy(imp_bad.obj);

    /* 6. 重新导出并建立关系后，导入方 destroy -> 解绑 */
    struct exported_ctx exp2 = {0};
    exp2.obj = zxdg_exporter_v2_export_toplevel(cli_a.exporter, win_p.surface);
    zxdg_exported_v2_add_listener(exp2.obj, &exported_listener, &exp2);
    pump_roundtrip(server.event_loop, server.display, cli_a.disp);
    assert(exp2.got_handle);

    struct imported_ctx imp2 = {0};
    imp2.obj = zxdg_importer_v2_import_toplevel(cli_b.importer, exp2.handle);
    zxdg_imported_v2_add_listener(imp2.obj, &imported_listener, &imp2);
    zxdg_imported_v2_set_parent_of(imp2.obj, win_c1.surface);
    pump_roundtrip(server.event_loop, server.display, cli_b.disp);
    assert(view_c1->parent == view_p);

    zxdg_imported_v2_destroy(imp2.obj);
    pump_roundtrip(server.event_loop, server.display, cli_b.disp);
    assert(view_c1->parent == NULL);
    zxdg_exported_v2_destroy(exp2.obj);

    /* 7. 销毁导出方父窗口 P -> 导入方收到 destroyed 且子窗口 parent 清空 */
    struct exported_ctx exp3 = {0};
    exp3.obj = zxdg_exporter_v2_export_toplevel(cli_a.exporter, win_p.surface);
    zxdg_exported_v2_add_listener(exp3.obj, &exported_listener, &exp3);
    pump_roundtrip(server.event_loop, server.display, cli_a.disp);
    assert(exp3.got_handle);

    struct imported_ctx imp3 = {0};
    imp3.obj = zxdg_importer_v2_import_toplevel(cli_b.importer, exp3.handle);
    zxdg_imported_v2_add_listener(imp3.obj, &imported_listener, &imp3);
    zxdg_imported_v2_set_parent_of(imp3.obj, win_c1.surface);
    pump_roundtrip(server.event_loop, server.display, cli_b.disp);
    assert(view_c1->parent == view_p);

    window_destroy(&win_p);
    pump_roundtrip(server.event_loop, server.display, cli_a.disp);
    pump_roundtrip(server.event_loop, server.display, cli_b.disp);
    assert(imp3.destroyed);
    assert(view_c1->parent == NULL);

    zxdg_imported_v2_destroy(imp3.obj);
    zxdg_exported_v2_destroy(exp3.obj);

    /* 8. 清理 */
    window_destroy(&win_c2);
    window_destroy(&win_c1);
    client_disconnect(&cli_b);
    client_disconnect(&cli_a);
    wl_display_destroy_clients(server.display);

    woodland_protocol_finish(&server);
    woodland_capture_finish(&server);
    woodland_shell_finish(&server);
    woodland_layer_finish(&server);
    woodland_workspace_finish(&server);
    woodland_session_lock_finish(&server);
    woodland_ime_finish(&server);
    woodland_seat_finish(&server);
    woodland_cursor_finish(&server);
    woodland_output_finish(&server);

    wlr_scene_node_destroy(&server.scene->tree.node);
    wlr_allocator_destroy(server.allocator);
    wlr_renderer_destroy(server.renderer);
    wlr_backend_destroy(server.backend);
    wl_display_destroy(server.display);
    return 0;
}
#endif

int main(void)
{
    test_parent_cycle_and_destroy_cleanup();
#ifdef TEST_HAS_XDG_FOREIGN_CLIENT
    return test_two_client_xdg_foreign_v2();
#else
    return 0;
#endif
}
