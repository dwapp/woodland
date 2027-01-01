// SPDX-License-Identifier: GPL-2.0-only
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cairo.h>
#include <drm_fourcc.h>
#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>

#include "capture.h"
#include "config.h"
#include "cursor.h"
#include "icon.h"
#include "ime.h"
#include "layer.h"
#include "output.h"
#include "protocol_core.h"
#include "scene.h"
#include "seat.h"
#include "session_lock.h"
#include "ssd.h"
#include "ui.h"
#include "view.h"
#include "shell.h"
#include "woodland.h"
#include "workspace.h"

#ifdef TEST_HAS_TOPLEVEL_ICON_CLIENT
#include <wayland-client.h>
#include "test-toplevel-icon-xdg-shell-client-protocol.h"
#include "xdg-toplevel-icon-v1-client-protocol.h"
#endif

/* ==================== 测试用内存 wlr_buffer ==================== */

struct mem_test_buffer {
    struct wlr_buffer base;
    uint32_t *pixels;
    uint32_t format;
    size_t stride;
};

static void mem_buf_destroy(struct wlr_buffer *wlr_buf)
{
    struct mem_test_buffer *b = wl_container_of(wlr_buf, b, base);
    free(b->pixels);
    wlr_buffer_finish(&b->base);
    free(b);
}

static bool mem_buf_begin_data_ptr_access(struct wlr_buffer *wlr_buf, uint32_t flags,
                                          void **data, uint32_t *format, size_t *stride)
{
    (void)flags;
    struct mem_test_buffer *b = wl_container_of(wlr_buf, b, base);
    *data = b->pixels;
    *format = b->format;
    *stride = b->stride;
    return true;
}

static void mem_buf_end_data_ptr_access(struct wlr_buffer *wlr_buf)
{
    (void)wlr_buf;
}

static const struct wlr_buffer_impl mem_buf_impl = {
    .destroy = mem_buf_destroy,
    .begin_data_ptr_access = mem_buf_begin_data_ptr_access,
    .end_data_ptr_access = mem_buf_end_data_ptr_access,
};

static struct wlr_buffer *make_solid_buffer(int w, int h, uint32_t format, uint32_t pixel)
{
    struct mem_test_buffer *b = calloc(1, sizeof(*b));
    assert(b != NULL);
    b->format = format;
    b->stride = (size_t)w * 4;
    b->pixels = calloc((size_t)(w * h), sizeof(uint32_t));
    assert(b->pixels != NULL);
    for (int i = 0; i < w * h; i++) {
        b->pixels[i] = pixel;
    }
    wlr_buffer_init(&b->base, &mem_buf_impl, w, h);
    return &b->base;
}

static uint32_t read_center_pixel(struct wlr_buffer *buf)
{
    assert(buf != NULL);
    void *data = NULL;
    uint32_t format = 0;
    size_t stride = 0;
    assert(wlr_buffer_begin_data_ptr_access(buf, WLR_BUFFER_DATA_PTR_ACCESS_READ,
                                            &data, &format, &stride));
    assert(format == DRM_FORMAT_ARGB8888);
    int cx = buf->width / 2;
    int cy = buf->height / 2;
    uint32_t px = *(const uint32_t *)((const uint8_t *)data + (size_t)cy * stride +
                                      (size_t)cx * 4);
    wlr_buffer_end_data_ptr_access(buf);
    return px;
}

static void write_solid_png(const char *path, int size, double r, double g, double b)
{
    cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
    assert(cairo_surface_status(s) == CAIRO_STATUS_SUCCESS);
    cairo_t *cr = cairo_create(s);
    cairo_set_source_rgba(cr, r, g, b, 1.0);
    cairo_paint(cr);
    cairo_destroy(cr);
    assert(cairo_surface_write_to_png(s, path) == CAIRO_STATUS_SUCCESS);
    cairo_surface_destroy(s);
}

static void mkdir_p(const char *path)
{
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "%s", path);
    assert(n > 0 && (size_t)n < sizeof(buf));
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
                assert(0 && "mkdir failed");
            }
            *p = '/';
        }
    }
    if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
        assert(0 && "mkdir failed");
    }
}

/* ==================== 纯逻辑测试 ==================== */

static void test_choose_buffer(void)
{
    assert(woodland_icon_choose_buffer(NULL, 20) == NULL);

    struct woodland_view_icon icon = {0};
    assert(woodland_icon_choose_buffer(&icon, 20) == NULL);

    /* 构造 16 / 24 / 48 三档 buffer */
    struct wlr_buffer *b16 = make_solid_buffer(16, 16, DRM_FORMAT_ARGB8888, 0xFF111111u);
    struct wlr_buffer *b24 = make_solid_buffer(24, 24, DRM_FORMAT_ARGB8888, 0xFF222222u);
    struct wlr_buffer *b48 = make_solid_buffer(48, 48, DRM_FORMAT_ARGB8888, 0xFF444444u);
    struct woodland_icon_buffer_input inputs[3] = {
        {.buffer = b16, .scale = 1},
        {.buffer = b24, .scale = 1},
        {.buffer = b48, .scale = 2},
    };
    woodland_view_icon_set(&icon, NULL, inputs, 3);
    wlr_buffer_drop(b16);
    wlr_buffer_drop(b24);
    wlr_buffer_drop(b48);
    assert(icon.buffer_count == 3);

    /* 精确匹配 */
    assert(woodland_icon_choose_buffer(&icon, 24)->width == 24);
    assert(woodland_icon_choose_buffer(&icon, 16)->width == 16);
    /* 目标 20：宁选更大的 24，不选更小的 16 */
    assert(woodland_icon_choose_buffer(&icon, 20)->width == 24);
    /* HiDPI 目标 40：选 48 */
    assert(woodland_icon_choose_buffer(&icon, 40)->width == 48);
    /* 全部都更小（目标 64）：选最大的 48 */
    assert(woodland_icon_choose_buffer(&icon, 64)->width == 48);

    woodland_view_icon_finish(&icon);
    assert(icon.buffer_count == 0);
}

static void test_format_conversion_and_scale(void)
{
    struct woodland_view view = {0};

    /* 1. ARGB8888 */
    struct wlr_buffer *argb = make_solid_buffer(20, 20, DRM_FORMAT_ARGB8888, 0xFF123456u);
    struct woodland_icon_buffer_input in_argb = {.buffer = argb, .scale = 1};
    woodland_view_icon_set(&view.icon, NULL, &in_argb, 1);
    wlr_buffer_drop(argb);
    struct wlr_buffer *out = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(out != NULL && out->width == 20 && out->height == 20);
    assert(read_center_pixel(out) == 0xFF123456u);
    assert(view.icon.last_source == WOODLAND_ICON_SOURCE_CLIENT_BUFFER);

    /* 2. XRGB8888（alpha 字节补 0xFF） */
    struct wlr_buffer *xrgb = make_solid_buffer(20, 20, DRM_FORMAT_XRGB8888, 0x00ABCDEFu);
    struct woodland_icon_buffer_input in_xrgb = {.buffer = xrgb, .scale = 1};
    woodland_view_icon_set(&view.icon, NULL, &in_xrgb, 1);
    wlr_buffer_drop(xrgb);
    out = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(read_center_pixel(out) == 0xFFABCDEFu);

    /* 3. ABGR8888（R/B 互换） */
    struct wlr_buffer *abgr = make_solid_buffer(20, 20, DRM_FORMAT_ABGR8888, 0x80332211u);
    struct woodland_icon_buffer_input in_abgr = {.buffer = abgr, .scale = 1};
    woodland_view_icon_set(&view.icon, NULL, &in_abgr, 1);
    wlr_buffer_drop(abgr);
    out = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(read_center_pixel(out) == 0x80112233u);

    /* 4. XBGR8888（R/B 互换 + alpha 补 0xFF） */
    struct wlr_buffer *xbgr = make_solid_buffer(20, 20, DRM_FORMAT_XBGR8888, 0x00445566u);
    struct woodland_icon_buffer_input in_xbgr = {.buffer = xbgr, .scale = 1};
    woodland_view_icon_set(&view.icon, NULL, &in_xbgr, 1);
    wlr_buffer_drop(xbgr);
    out = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(read_center_pixel(out) == 0xFF665544u);

    /* 5. 32x32 缩放到 20x20 */
    struct wlr_buffer *big = make_solid_buffer(32, 32, DRM_FORMAT_ARGB8888, 0xFFFF00AAu);
    struct woodland_icon_buffer_input in_big = {.buffer = big, .scale = 1};
    woodland_view_icon_set(&view.icon, NULL, &in_big, 1);
    wlr_buffer_drop(big);
    out = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(out != NULL && out->width == 20 && out->height == 20);
    assert(read_center_pixel(out) == 0xFFFF00AAu);
    assert(view.icon.last_source == WOODLAND_ICON_SOURCE_CLIENT_BUFFER);

    woodland_view_icon_finish(&view.icon);
}

static void test_priority_fallback_and_cache_isolation(void)
{
    char tmpl[] = "/tmp/woodland-icon-test-XXXXXX";
    char *tmp_home = mkdtemp(tmpl);
    assert(tmp_home != NULL);

    char *old_home = getenv("HOME") ? strdup(getenv("HOME")) : NULL;
    assert(setenv("HOME", tmp_home, 1) == 0);

    char apps_dir[512];
    char icon_dir[512];
    snprintf(apps_dir, sizeof(apps_dir), "%s/.local/share/applications", tmp_home);
    snprintf(icon_dir, sizeof(icon_dir), "%s/.local/share/icons/hicolor/32x32/apps", tmp_home);
    mkdir_p(apps_dir);
    mkdir_p(icon_dir);

    char client_png[600];
    char desktop_png[600];
    char secret_png[600];
    char desktop_file[600];
    snprintf(client_png, sizeof(client_png), "%s/wl-client-ic.png", icon_dir);
    snprintf(desktop_png, sizeof(desktop_png), "%s/wl-desktop-ic.png", icon_dir);
    snprintf(secret_png, sizeof(secret_png), "%s/secret.png", tmp_home);
    snprintf(desktop_file, sizeof(desktop_file), "%s/org.woodland.IconTest.desktop", apps_dir);

    /* client_name = 绿 (#00FF00), desktop = 蓝 (#0000FF), secret = 品红 (#FF00FF), client_buffer = 红 (#FF0000) */
    write_solid_png(client_png, 32, 0.0, 1.0, 0.0);
    write_solid_png(desktop_png, 32, 0.0, 0.0, 1.0);
    write_solid_png(secret_png, 32, 1.0, 0.0, 1.0);

    FILE *f = fopen(desktop_file, "w");
    assert(f != NULL);
    fprintf(f, "[Desktop Entry]\nName=IconTest\nIcon=wl-desktop-ic\n");
    fclose(f);

    woodland_icon_cache_finish();

    struct woodland_view view = {0};
    view.app_id = strdup("org.woodland.IconTest");

    struct wlr_buffer *red = make_solid_buffer(20, 20, DRM_FORMAT_ARGB8888, 0xFFFF0000u);
    struct woodland_icon_buffer_input in_red = {.buffer = red, .scale = 1};

    /* 1. client icon_name 可解析 -> 优先于 client_buffer 与 .desktop */
    woodland_view_icon_set(&view.icon, "wl-client-ic", &in_red, 1);
    struct wlr_buffer *got = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(got != NULL);
    assert(view.icon.last_source == WOODLAND_ICON_SOURCE_CLIENT_NAME);
    assert(strcmp(woodland_icon_source_name(view.icon.last_source), "client_name") == 0);
    assert(read_center_pixel(got) == 0xFF00FF00u);

    /* 2. client icon_name 不可解析 + 有 client buffer -> 回退到 client buffer */
    woodland_view_icon_set(&view.icon, "no-such-icon-xyz", &in_red, 1);
    got = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(got != NULL);
    assert(view.icon.last_source == WOODLAND_ICON_SOURCE_CLIENT_BUFFER);
    assert(read_center_pixel(got) == 0xFFFF0000u);

    /* 3. client icon_name 不可解析 + 无 client buffer -> 回退到 .desktop（不缓存 fallback） */
    woodland_view_icon_set(&view.icon, "no-such-icon-xyz", NULL, 0);
    got = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(got != NULL);
    assert(view.icon.last_source == WOODLAND_ICON_SOURCE_DESKTOP);
    assert(read_center_pixel(got) == 0xFF0000FFu);

    /* 3b. 安全校验：客户端 icon_name 禁止绝对路径与路径穿越 */
    woodland_view_icon_set(&view.icon, secret_png, &in_red, 1);
    got = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(view.icon.last_source == WOODLAND_ICON_SOURCE_CLIENT_BUFFER);
    assert(read_center_pixel(got) == 0xFFFF0000u);

    woodland_view_icon_set(&view.icon, "../../../../secret", NULL, 0);
    got = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(view.icon.last_source == WOODLAND_ICON_SOURCE_DESKTOP);
    assert(read_center_pixel(got) == 0xFF0000FFu);

    /* 3c. 安全校验：不可信 app_id 同样禁止绝对路径与路径穿越 */
    struct woodland_view view_sec = {0};
    view_sec.app_id = strdup(secret_png);
    got = woodland_ssd_get_icon_buffer(&view_sec, 20, 1.0f);
    assert(view_sec.icon.last_source == WOODLAND_ICON_SOURCE_FALLBACK);
    free(view_sec.app_id);
    view_sec.app_id = strdup("../../secret");
    got = woodland_ssd_get_icon_buffer(&view_sec, 20, 1.0f);
    assert(view_sec.icon.last_source == WOODLAND_ICON_SOURCE_FALLBACK);
    free(view_sec.app_id);
    woodland_view_icon_finish(&view_sec.icon);

    /* 4. 清空客户端图标 -> 恢复 .desktop */
    woodland_view_icon_set(&view.icon, NULL, NULL, 0);
    got = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    assert(got != NULL);
    assert(view.icon.last_source == WOODLAND_ICON_SOURCE_DESKTOP);
    assert(read_center_pixel(got) == 0xFF0000FFu);

    /* 5. 同 app_id 的两个视图各自设置不同客户端 buffer，互不串扰 */
    struct woodland_view view_b = {0};
    view_b.app_id = strdup("org.woodland.IconTest");
    struct wlr_buffer *yellow = make_solid_buffer(20, 20, DRM_FORMAT_ARGB8888, 0xFFFFFF00u);
    struct woodland_icon_buffer_input in_yellow = {.buffer = yellow, .scale = 1};
    woodland_view_icon_set(&view.icon, NULL, &in_red, 1);
    woodland_view_icon_set(&view_b.icon, NULL, &in_yellow, 1);
    struct wlr_buffer *got_a = woodland_ssd_get_icon_buffer(&view, 20, 1.0f);
    struct wlr_buffer *got_b = woodland_ssd_get_icon_buffer(&view_b, 20, 1.0f);
    assert(read_center_pixel(got_a) == 0xFFFF0000u);
    assert(read_center_pixel(got_b) == 0xFFFFFF00u);

    wlr_buffer_drop(red);
    wlr_buffer_drop(yellow);

    /* 6. 未知 app_id 且无客户端图标 -> 内置 fallback */
    struct woodland_view view_fb = {0};
    view_fb.app_id = strdup("nonexistent.app.icon.test.999");
    got = woodland_ssd_get_icon_buffer(&view_fb, 20, 1.0f);
    assert(got != NULL);
    assert(view_fb.icon.last_source == WOODLAND_ICON_SOURCE_FALLBACK);

    /* 7. SSD 原地更新：app_id 不变时 set_icon 仍会刷新 title_icon */
    struct woodland_server server = {0};
    server.display = wl_display_create();
    assert(server.display != NULL);
    server.scene = wlr_scene_create();
    assert(server.scene != NULL);
    struct wlr_xdg_surface fake_base = {0};
    fake_base.geometry = (struct wlr_box){.width = 300, .height = 200};
    struct wlr_xdg_toplevel fake_toplevel = {.base = &fake_base};
    struct woodland_view ssd_view = {0};
    ssd_view.server = &server;
    ssd_view.app_id = strdup("org.woodland.IconTest");
    ssd_view.xdg_toplevel = &fake_toplevel;
    ssd_view.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    woodland_ssd_create(&ssd_view);
    assert(ssd_view.ssd != NULL);
    assert(ssd_view.icon.last_source == WOODLAND_ICON_SOURCE_DESKTOP);

    struct wlr_buffer *cyan = make_solid_buffer(20, 20, DRM_FORMAT_ARGB8888, 0xFF00FFFFu);
    struct woodland_icon_buffer_input in_cyan = {.buffer = cyan, .scale = 1};
    woodland_view_set_icon(&ssd_view, NULL, &in_cyan, 1);
    wlr_buffer_drop(cyan);
    assert(ssd_view.icon.last_source == WOODLAND_ICON_SOURCE_CLIENT_BUFFER);

    woodland_ssd_destroy(&ssd_view);
    woodland_view_icon_finish(&ssd_view.icon);
    free(ssd_view.app_id);
    wlr_scene_node_destroy(&server.scene->tree.node);
    wl_display_destroy(server.display);

    woodland_view_icon_finish(&view.icon);
    woodland_view_icon_finish(&view_b.icon);
    woodland_view_icon_finish(&view_fb.icon);
    free(view.app_id);
    free(view_b.app_id);
    free(view_fb.app_id);
    woodland_icon_cache_finish();

    /* 恢复环境并清理临时目录 */
    if (old_home) {
        setenv("HOME", old_home, 1);
        free(old_home);
    } else {
        unsetenv("HOME");
    }
    unlink(client_png);
    unlink(desktop_png);
    unlink(secret_png);
    unlink(desktop_file);
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", tmp_home);
    int rc = system(cmd);
    (void)rc;
}

/* ==================== 真实 Wayland 客户端/服务端集成测试 ==================== */

#ifdef TEST_HAS_TOPLEVEL_ICON_CLIENT
struct client_icon_state {
    struct wl_compositor *compositor;
    struct wl_shm *shm;
    struct xdg_wm_base *wm_base;
    struct xdg_toplevel_icon_manager_v1 *icon_mgr;
    int sizes[16];
    size_t n_sizes;
    bool done;
    bool configured;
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

static void cli_icon_size(void *data, struct xdg_toplevel_icon_manager_v1 *mgr, int32_t size)
{
    (void)mgr;
    struct client_icon_state *s = data;
    if (s->n_sizes < sizeof(s->sizes) / sizeof(s->sizes[0])) {
        s->sizes[s->n_sizes++] = size;
    }
}

static void cli_icon_done(void *data, struct xdg_toplevel_icon_manager_v1 *mgr)
{
    (void)mgr;
    struct client_icon_state *s = data;
    s->done = true;
}

static const struct xdg_toplevel_icon_manager_v1_listener cli_icon_mgr_listener = {
    .icon_size = cli_icon_size,
    .done = cli_icon_done,
};

static void cli_wm_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener cli_wm_listener = {
    .ping = cli_wm_ping,
};

static void cli_xdg_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    struct client_icon_state *s = data;
    xdg_surface_ack_configure(surf, serial);
    s->configured = true;
}

static const struct xdg_surface_listener cli_xdg_listener = {
    .configure = cli_xdg_configure,
};

static void cli_reg_global(void *data, struct wl_registry *reg, uint32_t name,
                           const char *iface, uint32_t ver)
{
    (void)ver;
    struct client_icon_state *s = data;
    if (strcmp(iface, "wl_compositor") == 0) {
        s->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    } else if (strcmp(iface, "wl_shm") == 0) {
        s->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, "xdg_wm_base") == 0) {
        s->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(s->wm_base, &cli_wm_listener, s);
    } else if (strcmp(iface, "xdg_toplevel_icon_manager_v1") == 0) {
        s->icon_mgr = wl_registry_bind(reg, name, &xdg_toplevel_icon_manager_v1_interface, 1);
        xdg_toplevel_icon_manager_v1_add_listener(s->icon_mgr, &cli_icon_mgr_listener, s);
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

static struct wl_buffer *create_shm_buffer(struct wl_shm *shm, int w, int h,
                                           enum wl_shm_format fmt, uint32_t pixel)
{
    int stride = w * 4;
    int size = stride * h;
    int fd = memfd_create("test-toplevel-icon", MFD_CLOEXEC);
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
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, fmt);
    assert(buf != NULL);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

static void test_wayland_protocol_integration(void)
{
    setenv("WLR_BACKENDS", "headless", 1);
    setenv("WLR_RENDERER", "pixman", 1);

    struct woodland_server server = {0};
    server.display = wl_display_create();
    assert(server.display != NULL);
    server.event_loop = wl_display_get_event_loop(server.display);
    server.backend = wlr_headless_backend_create(server.event_loop);
    assert(server.backend != NULL);
    server.renderer = wlr_renderer_autocreate(server.backend);
    assert(server.renderer != NULL);
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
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
    assert(woodland_shell_init(&server));
    assert(woodland_workspace_init(&server));
    assert(woodland_layer_init(&server));
    assert(woodland_protocol_init(&server));
    assert(woodland_capture_init(&server));

    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
    assert(wl_client_create(server.display, fds[0]) != NULL);
    struct wl_display *cdisp = wl_display_connect_to_fd(fds[1]);
    assert(cdisp != NULL);

    struct client_icon_state cs = {0};
    struct wl_registry *reg = wl_display_get_registry(cdisp);
    wl_registry_add_listener(reg, &cli_reg_listener, &cs);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    pump_roundtrip(server.event_loop, server.display, cdisp);

    assert(cs.compositor && cs.shm && cs.wm_base && cs.icon_mgr);
    assert(cs.done);
    static const int expected_sizes[] = {16, 20, 24, 32, 48};
    assert(cs.n_sizes == sizeof(expected_sizes) / sizeof(expected_sizes[0]));
    for (size_t i = 0; i < cs.n_sizes; i++) {
        assert(cs.sizes[i] == expected_sizes[i]);
    }

    struct wl_surface *surf = wl_compositor_create_surface(cs.compositor);
    struct xdg_surface *xsurf = xdg_wm_base_get_xdg_surface(cs.wm_base, surf);
    xdg_surface_add_listener(xsurf, &cli_xdg_listener, &cs);
    struct xdg_toplevel *xt = xdg_surface_get_toplevel(xsurf);
    xdg_toplevel_set_app_id(xt, "test-icon-client");
    wl_surface_commit(surf);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(cs.configured);

    struct wl_buffer *win_buf = create_shm_buffer(cs.shm, 200, 150, WL_SHM_FORMAT_XRGB8888,
                                                  0xFF222222u);
    wl_surface_attach(surf, win_buf, 0, 0);
    wl_surface_commit(surf);
    pump_roundtrip(server.event_loop, server.display, cdisp);

    assert(!wl_list_empty(&server.views));
    struct woodland_view *view = wl_container_of(server.views.next, view, link);
    assert(view != NULL);

    /* 1. 设置 24x24 红色 ARGB8888 图标并立即销毁 icon/wl_buffer：commit 前不得生效 */
    struct wl_buffer *red_buf = create_shm_buffer(cs.shm, 24, 24, WL_SHM_FORMAT_ARGB8888,
                                                  0xFFFF0000u);
    struct xdg_toplevel_icon_v1 *ic1 = xdg_toplevel_icon_manager_v1_create_icon(cs.icon_mgr);
    xdg_toplevel_icon_v1_add_buffer(ic1, red_buf, 1);
    xdg_toplevel_icon_manager_v1_set_icon(cs.icon_mgr, xt, ic1);
    xdg_toplevel_icon_v1_destroy(ic1);
    wl_buffer_destroy(red_buf);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(view->icon.buffer_count == 0);
    assert(view->icon.has_pending);

    wl_surface_commit(surf);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(!view->icon.has_pending);
    assert(view->icon.buffer_count == 1);
    struct wlr_buffer *got = woodland_ssd_get_icon_buffer(view, 20, 1.0f);
    assert(got != NULL && got->width == 20 && got->height == 20);
    assert(view->icon.last_source == WOODLAND_ICON_SOURCE_CLIENT_BUFFER);
    assert(read_center_pixel(got) == 0xFFFF0000u);

    /* 2. commit 前连续设置两次图标（绿 -> 蓝）：commit 前仍为红，commit 后为最后一次（蓝） */
    struct wl_buffer *green_buf = create_shm_buffer(cs.shm, 20, 20, WL_SHM_FORMAT_ARGB8888,
                                                    0xFF00FF00u);
    struct xdg_toplevel_icon_v1 *ic_g = xdg_toplevel_icon_manager_v1_create_icon(cs.icon_mgr);
    xdg_toplevel_icon_v1_add_buffer(ic_g, green_buf, 1);
    xdg_toplevel_icon_manager_v1_set_icon(cs.icon_mgr, xt, ic_g);
    xdg_toplevel_icon_v1_destroy(ic_g);
    wl_buffer_destroy(green_buf);

    struct wl_buffer *blue_buf = create_shm_buffer(cs.shm, 20, 20, WL_SHM_FORMAT_XRGB8888,
                                                   0x000000FFu);
    struct xdg_toplevel_icon_v1 *ic2 = xdg_toplevel_icon_manager_v1_create_icon(cs.icon_mgr);
    xdg_toplevel_icon_v1_add_buffer(ic2, blue_buf, 1);
    xdg_toplevel_icon_manager_v1_set_icon(cs.icon_mgr, xt, ic2);
    xdg_toplevel_icon_v1_destroy(ic2);
    wl_buffer_destroy(blue_buf);
    pump_roundtrip(server.event_loop, server.display, cdisp);

    got = woodland_ssd_get_icon_buffer(view, 20, 1.0f);
    assert(read_center_pixel(got) == 0xFFFF0000u);

    wl_surface_commit(surf);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(view->icon.buffer_count == 1);
    got = woodland_ssd_get_icon_buffer(view, 20, 1.0f);
    assert(read_center_pixel(got) == 0xFF0000FFu);

    /* 3. 空 icon 视同清除（同样遵循双缓冲：commit 前仍为蓝，commit 后清空） */
    struct xdg_toplevel_icon_v1 *ic_empty = xdg_toplevel_icon_manager_v1_create_icon(cs.icon_mgr);
    xdg_toplevel_icon_manager_v1_set_icon(cs.icon_mgr, xt, ic_empty);
    xdg_toplevel_icon_v1_destroy(ic_empty);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(view->icon.buffer_count == 1);
    got = woodland_ssd_get_icon_buffer(view, 20, 1.0f);
    assert(read_center_pixel(got) == 0xFF0000FFu);

    wl_surface_commit(surf);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(view->icon.buffer_count == 0);
    assert(view->icon.name == NULL);

    /* 4. set_icon(NULL) 清除（commit 前保留，commit 后清空） */
    struct wl_buffer *yellow_buf = create_shm_buffer(cs.shm, 20, 20, WL_SHM_FORMAT_ARGB8888,
                                                     0xFFFFFF00u);
    struct xdg_toplevel_icon_v1 *ic3 = xdg_toplevel_icon_manager_v1_create_icon(cs.icon_mgr);
    xdg_toplevel_icon_v1_add_buffer(ic3, yellow_buf, 1);
    xdg_toplevel_icon_manager_v1_set_icon(cs.icon_mgr, xt, ic3);
    xdg_toplevel_icon_v1_destroy(ic3);
    wl_buffer_destroy(yellow_buf);
    wl_surface_commit(surf);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(view->icon.buffer_count == 1);

    xdg_toplevel_icon_manager_v1_set_icon(cs.icon_mgr, xt, NULL);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(view->icon.buffer_count == 1);

    wl_surface_commit(surf);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(view->icon.buffer_count == 0);
    assert(view->icon.name == NULL);

    /* 5. 留一个未提交的 pending icon 直接销毁窗口，确认无泄漏 */
    struct wl_buffer *leaked_buf = create_shm_buffer(cs.shm, 16, 16, WL_SHM_FORMAT_ARGB8888,
                                                     0xFF112233u);
    struct xdg_toplevel_icon_v1 *ic_pending = xdg_toplevel_icon_manager_v1_create_icon(cs.icon_mgr);
    xdg_toplevel_icon_v1_set_name(ic_pending, "pending-on-destroy");
    xdg_toplevel_icon_v1_add_buffer(ic_pending, leaked_buf, 1);
    xdg_toplevel_icon_manager_v1_set_icon(cs.icon_mgr, xt, ic_pending);
    xdg_toplevel_icon_v1_destroy(ic_pending);
    wl_buffer_destroy(leaked_buf);
    pump_roundtrip(server.event_loop, server.display, cdisp);
    assert(view->icon.has_pending);

    wl_buffer_destroy(win_buf);
    xdg_toplevel_destroy(xt);
    xdg_surface_destroy(xsurf);
    wl_surface_destroy(surf);
    xdg_toplevel_icon_manager_v1_destroy(cs.icon_mgr);
    xdg_wm_base_destroy(cs.wm_base);
    wl_shm_destroy(cs.shm);
    wl_compositor_destroy(cs.compositor);
    wl_registry_destroy(reg);
    wl_display_disconnect(cdisp);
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
    woodland_icon_cache_finish();

    wlr_scene_node_destroy(&server.scene->tree.node);
    wlr_allocator_destroy(server.allocator);
    wlr_renderer_destroy(server.renderer);
    wlr_backend_destroy(server.backend);
    wl_display_destroy(server.display);
}
#endif

int main(void)
{
    test_choose_buffer();
    test_format_conversion_and_scale();
    test_priority_fallback_and_cache_isolation();
#ifdef TEST_HAS_TOPLEVEL_ICON_CLIENT
    test_wayland_protocol_integration();
#endif
    return 0;
}
