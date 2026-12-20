// SPDX-License-Identifier: GPL-2.0-only
/*
 * xdg-toplevel-icon-v1 客户端探针。
 *
 * 用法：
 *   icon_probe [选项]
 *   --app-id <id>          窗口 app_id（默认 org.woodland.icon-probe）
 *   --title <text>         窗口标题（默认 icon-probe）
 *   --color <RRGGBB>       设置纯色 ARGB8888 图标 buffer
 *   --icon-size <N>        图标边长（默认 24）
 *   --icon-name <name>     设置 XDG 图标名
 *   --clear-after-ms <ms>  map 后延迟清空图标（set_icon(NULL)）
 *   --hold <ms>            总停留时长（默认 5000）
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>

#include "icon-probe-xdg-decoration-unstable-v1-client-protocol.h"
#include "icon-probe-xdg-shell-client-protocol.h"
#include "icon-probe-xdg-toplevel-icon-v1-client-protocol.h"

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct zxdg_decoration_manager_v1 *deco_mgr;
static struct xdg_toplevel_icon_manager_v1 *icon_mgr;

static struct wl_surface *surface;
static struct xdg_surface *xdg_surface;
static struct xdg_toplevel *toplevel;
static struct zxdg_toplevel_decoration_v1 *toplevel_deco;

static bool configured;
static bool sizes_done;
static int preferred_sizes[32];
static size_t preferred_count;

static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(surf, serial);
    configured = true;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                               struct wl_array *states)
{
    (void)data;
    (void)tl;
    (void)w;
    (void)h;
    (void)states;
}

static void toplevel_close(void *data, struct xdg_toplevel *tl)
{
    (void)data;
    (void)tl;
    exit(0);
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

static void deco_configure(void *data, struct zxdg_toplevel_decoration_v1 *deco, uint32_t mode)
{
    (void)data;
    (void)deco;
    (void)mode;
}

static const struct zxdg_toplevel_decoration_v1_listener deco_listener = {
    .configure = deco_configure,
};

static void icon_mgr_size(void *data, struct xdg_toplevel_icon_manager_v1 *mgr, int32_t size)
{
    (void)data;
    (void)mgr;
    if (preferred_count < sizeof(preferred_sizes) / sizeof(preferred_sizes[0])) {
        preferred_sizes[preferred_count++] = size;
    }
}

static void icon_mgr_done(void *data, struct xdg_toplevel_icon_manager_v1 *mgr)
{
    (void)data;
    (void)mgr;
    sizes_done = true;
}

static const struct xdg_toplevel_icon_manager_v1_listener icon_mgr_listener = {
    .icon_size = icon_mgr_size,
    .done = icon_mgr_done,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *interface, uint32_t version)
{
    (void)data;
    (void)version;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    } else if (strcmp(interface, zxdg_decoration_manager_v1_interface.name) == 0) {
        deco_mgr = wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1);
    } else if (strcmp(interface, xdg_toplevel_icon_manager_v1_interface.name) == 0) {
        icon_mgr = wl_registry_bind(reg, name, &xdg_toplevel_icon_manager_v1_interface, 1);
        xdg_toplevel_icon_manager_v1_add_listener(icon_mgr, &icon_mgr_listener, NULL);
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

static struct wl_buffer *create_buffer(int width, int height, uint32_t fmt, uint32_t argb)
{
    int stride = width * 4;
    int size = stride * height;
    int fd = memfd_create("icon-probe", MFD_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    if (ftruncate(fd, size) < 0) {
        close(fd);
        return NULL;
    }
    uint32_t *pixels = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) {
        close(fd);
        return NULL;
    }
    for (int i = 0; i < width * height; i++) {
        pixels[i] = argb;
    }
    munmap(pixels, (size_t)size);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, width, height, stride, fmt);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buf;
}

static long elapsed_ms(const struct timespec *start)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - start->tv_sec) * 1000 + (now.tv_nsec - start->tv_nsec) / 1000000;
}

int main(int argc, char *argv[])
{
    const char *app_id = "org.woodland.icon-probe";
    const char *title = "icon-probe";
    const char *icon_name = NULL;
    bool has_color = false;
    uint32_t icon_color = 0;
    int icon_size = 24;
    int clear_after_ms = -1;
    int hold_ms = 5000;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--app-id") == 0 && i + 1 < argc) {
            app_id = argv[++i];
        } else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            title = argv[++i];
        } else if (strcmp(argv[i], "--color") == 0 && i + 1 < argc) {
            unsigned int rgb = 0;
            if (sscanf(argv[++i], "%x", &rgb) != 1) {
                fprintf(stderr, "icon_probe: invalid --color\n");
                return 2;
            }
            icon_color = 0xFF000000u | (rgb & 0x00FFFFFFu);
            has_color = true;
        } else if (strcmp(argv[i], "--icon-size") == 0 && i + 1 < argc) {
            icon_size = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--icon-name") == 0 && i + 1 < argc) {
            icon_name = argv[++i];
        } else if (strcmp(argv[i], "--clear-after-ms") == 0 && i + 1 < argc) {
            clear_after_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--hold") == 0 && i + 1 < argc) {
            hold_ms = atoi(argv[++i]);
        } else {
            fprintf(stderr, "icon_probe: unknown option %s\n", argv[i]);
            return 2;
        }
    }

    display = wl_display_connect(NULL);
    if (!display) {
        fprintf(stderr, "icon_probe: cannot connect to display\n");
        return 1;
    }

    struct wl_registry *reg = wl_display_get_registry(display);
    wl_registry_add_listener(reg, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);

    if (!compositor || !shm || !wm_base || !icon_mgr) {
        fprintf(stderr, "icon_probe: missing required globals\n");
        return 1;
    }

    surface = wl_compositor_create_surface(compositor);
    xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, NULL);
    toplevel = xdg_surface_get_toplevel(xdg_surface);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_app_id(toplevel, app_id);
    xdg_toplevel_set_title(toplevel, title);

    if (deco_mgr) {
        toplevel_deco = zxdg_decoration_manager_v1_get_toplevel_decoration(deco_mgr, toplevel);
        zxdg_toplevel_decoration_v1_add_listener(toplevel_deco, &deco_listener, NULL);
        zxdg_toplevel_decoration_v1_set_mode(toplevel_deco,
                                             ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    }

    wl_surface_commit(surface);
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (!configured && elapsed_ms(&start) < 3000) {
        if (wl_display_dispatch(display) < 0) {
            return 1;
        }
    }
    if (!configured) {
        fprintf(stderr, "icon_probe: timeout waiting for configure\n");
        return 1;
    }

    struct wl_buffer *win_buf = create_buffer(250, 200, WL_SHM_FORMAT_XRGB8888, 0xFF333333u);
    if (!win_buf) {
        return 1;
    }
    wl_surface_attach(surface, win_buf, 0, 0);
    wl_surface_commit(surface);
    wl_display_roundtrip(display);

    if (icon_name || has_color) {
        struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(icon_mgr);
        struct wl_buffer *icon_buf = NULL;
        if (icon_name) {
            xdg_toplevel_icon_v1_set_name(icon, icon_name);
        }
        if (has_color) {
            icon_buf = create_buffer(icon_size, icon_size, WL_SHM_FORMAT_ARGB8888, icon_color);
            if (!icon_buf) {
                return 1;
            }
            xdg_toplevel_icon_v1_add_buffer(icon, icon_buf, 1);
        }
        xdg_toplevel_icon_manager_v1_set_icon(icon_mgr, toplevel, icon);
        xdg_toplevel_icon_v1_destroy(icon);
        if (icon_buf) {
            wl_buffer_destroy(icon_buf);
        }
        wl_surface_commit(surface);
        wl_display_roundtrip(display);
    }

    printf("READY sizes=");
    for (size_t i = 0; i < preferred_count; i++) {
        printf("%s%d", i == 0 ? "" : ",", preferred_sizes[i]);
    }
    printf(" done=%d\n", sizes_done ? 1 : 0);
    fflush(stdout);

    bool cleared = false;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (elapsed_ms(&start) < hold_ms) {
        if (!cleared && clear_after_ms >= 0 && elapsed_ms(&start) >= clear_after_ms) {
            xdg_toplevel_icon_manager_v1_set_icon(icon_mgr, toplevel, NULL);
            wl_surface_commit(surface);
            wl_display_roundtrip(display);
            printf("CLEARED\n");
            fflush(stdout);
            cleared = true;
        }
        struct pollfd pfd = {.fd = wl_display_get_fd(display), .events = POLLIN};
        if (poll(&pfd, 1, 50) > 0) {
            if (wl_display_dispatch(display) < 0) {
                break;
            }
        }
    }

    wl_buffer_destroy(win_buf);
    if (toplevel_deco) {
        zxdg_toplevel_decoration_v1_destroy(toplevel_deco);
    }
    xdg_toplevel_destroy(toplevel);
    xdg_surface_destroy(xdg_surface);
    wl_surface_destroy(surface);
    xdg_toplevel_icon_manager_v1_destroy(icon_mgr);
    if (deco_mgr) {
        zxdg_decoration_manager_v1_destroy(deco_mgr);
    }
    wl_display_disconnect(display);
    return 0;
}
