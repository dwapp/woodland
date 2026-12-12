// SPDX-License-Identifier: GPL-2.0-only
/*
 * xdg-toplevel-tag-v1 的客户端探针。
 *
 * 它自己不做断言——断言交给 wctl（run_tag_smoke.sh 查 get_tree 的
 * tag / tag_kind / focus / scene 归属）。探针只负责把"一个真实客户端会做的
 * 什么"做出来：建窗口、map、设 tag、再撤销 tag，然后撑住让脚本有东西可查。
 *
 * 为什么需要它：tag 特判的行为（专用场景树归属、z 序、焦点回落）全挂在
 * "客户端主动设/清 tag"上，而 deco_probe / simple_ssd 都不碰这个协议。
 * 没有它，tag 那条链只能靠单测里手搓的 fake server 覆盖——那覆盖不到
 * "协议 → view → 场景树 → 焦点"这条真实路径。
 *
 * 用法：
 *   tag_probe [选项] [--hold 毫秒]
 *
 * 选项（按顺序执行，都在 map 之后——tag 协议允许 map 后再设，这正是
 * "WM_CLASS / tag 晚于 map 到达"要覆盖的路径）：
 *   --app-id <id>        xdg_toplevel.set_app_id（默认 tag-probe）
 *   --title <text>       xdg_toplevel.set_title（默认 "tag probe"）
 *   --tag <tag>          设一次 tag（可重复，按给定顺序依次生效）
 *   --clear-tag          撤销 tag（发送空串；协议没有独立的撤销请求）
 *   --size <w> <h>       窗口尺寸（默认 200x150）
 *   --hold <ms>          map 后撑多久（默认 3000）
 *   --print-tree         map 并设完 tag 后打印一行 READY，便于脚本同步
 *
 * 退出码：0 = 正常；1 = 环境/协议缺失；2 = 用法错误。
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>

#include "xdg-shell-client-protocol.h"
#include "xdg-toplevel-tag-v1-client-protocol.h"

#define DEFAULT_W 200
#define DEFAULT_H 150
#define DEFAULT_HOLD_MS 3000

static struct wl_display *display;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct xdg_wm_base *wm_base;
static struct xdg_toplevel_tag_manager_v1 *tag_manager;

static struct wl_surface *surface;
static struct xdg_surface *xdg_surface;
static struct xdg_toplevel *toplevel;
static int configured;

static int surf_w = DEFAULT_W;
static int surf_h = DEFAULT_H;

/* ==================== 事件 ==================== */

static void wm_base_ping(void *data, struct xdg_wm_base *base, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
    .ping = wm_base_ping,
};

static void xdg_surface_configure(void *data, struct xdg_surface *surface_, uint32_t serial)
{
    (void)data;
    xdg_surface_ack_configure(surface_, serial);
    configured = 1;
}

static const struct xdg_surface_listener xdg_surface_listener = {
    .configure = xdg_surface_configure,
};

static void toplevel_configure(void *data, struct xdg_toplevel *toplevel_, int32_t width,
                               int32_t height, struct wl_array *states)
{
    (void)data;
    (void)toplevel_;
    (void)width;
    (void)height;
    (void)states;
}

static void toplevel_close(void *data, struct xdg_toplevel *toplevel_)
{
    (void)data;
    (void)toplevel_;
    /* 合成器要求关闭：直接退出，让脚本看到窗口消失 */
    exit(0);
}

static const struct xdg_toplevel_listener toplevel_listener = {
    .configure = toplevel_configure,
    .close = toplevel_close,
};

/* ==================== registry ==================== */

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version)
{
    (void)data;
    if (strcmp(interface, wl_compositor_interface.name) == 0) {
        compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 4);
    } else if (strcmp(interface, wl_shm_interface.name) == 0) {
        shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
        wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
        xdg_wm_base_add_listener(wm_base, &wm_base_listener, NULL);
    } else if (strcmp(interface, xdg_toplevel_tag_manager_v1_interface.name) == 0) {
        tag_manager = wl_registry_bind(registry, name,
                                       &xdg_toplevel_tag_manager_v1_interface,
                                       version < 1 ? version : 1);
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

/* ==================== buffer ==================== */

static struct wl_buffer *create_buffer(int width, int height)
{
    int stride = width * 4;
    int size = stride * height;

    int fd = memfd_create("tag-probe", MFD_CLOEXEC);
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
    /* 纯色即可：tag 探针不看像素，只看场景树归属与焦点 */
    for (int i = 0; i < width * height; i++) {
        pixels[i] = 0xff40c0ffu;
    }
    munmap(pixels, (size_t)size);

    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, size);
    struct wl_buffer *buffer =
        wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    return buffer;
}

/* ==================== 主流程 ==================== */

static int wait_configured(int timeout_ms)
{
    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    while (!configured) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - start.tv_sec) * 1000 +
                       (now.tv_nsec - start.tv_nsec) / 1000000;
        if (elapsed >= timeout_ms) {
            return -1;
        }
        if (wl_display_dispatch(display) < 0) {
            return -1;
        }
    }
    return 0;
}

int main(int argc, char *argv[])
{
    int hold_ms = DEFAULT_HOLD_MS;
    const char *app_id = "tag-probe";
    const char *title = "tag probe";
    /* tag 操作序列：非空串 = 设该 tag，空串 = 撤销（--clear-tag） */
    const char *ops[16];
    int op_count = 0;
    int print_ready = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--app-id") == 0 && i + 1 < argc) {
            app_id = argv[++i];
        } else if (strcmp(argv[i], "--title") == 0 && i + 1 < argc) {
            title = argv[++i];
        } else if (strcmp(argv[i], "--tag") == 0 && i + 1 < argc) {
            if (op_count >= (int)(sizeof(ops) / sizeof(ops[0]))) {
                fprintf(stderr, "tag_probe: too many --tag\n");
                return 2;
            }
            ops[op_count++] = argv[++i];
        } else if (strcmp(argv[i], "--clear-tag") == 0) {
            if (op_count >= (int)(sizeof(ops) / sizeof(ops[0]))) {
                fprintf(stderr, "tag_probe: too many tag ops\n");
                return 2;
            }
            ops[op_count++] = ""; /* 协议的 tag 是必填字符串，撤销用空串 */
        } else if (strcmp(argv[i], "--size") == 0 && i + 2 < argc) {
            surf_w = atoi(argv[++i]);
            surf_h = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--hold") == 0 && i + 1 < argc) {
            hold_ms = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--print-tree") == 0) {
            print_ready = 1;
        } else {
            fprintf(stderr, "tag_probe: unknown option %s\n", argv[i]);
            return 2;
        }
    }

    display = wl_display_connect(NULL);
    if (!display) {
        fprintf(stderr, "tag_probe: cannot connect to wayland display\n");
        return 1;
    }

    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, NULL);
    wl_display_roundtrip(display);
    wl_display_roundtrip(display);

    if (!compositor || !shm || !wm_base) {
        fprintf(stderr, "tag_probe: missing compositor/shm/xdg_wm_base\n");
        return 1;
    }
    if (!tag_manager) {
        fprintf(stderr, "tag_probe: xdg_toplevel_tag_manager_v1 not advertised\n");
        return 1;
    }

    surface = wl_compositor_create_surface(compositor);
    xdg_surface = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xdg_surface, &xdg_surface_listener, NULL);
    toplevel = xdg_surface_get_toplevel(xdg_surface);
    xdg_toplevel_add_listener(toplevel, &toplevel_listener, NULL);
    xdg_toplevel_set_app_id(toplevel, app_id);
    xdg_toplevel_set_title(toplevel, title);

    wl_surface_commit(surface);
    if (wait_configured(3000) < 0) {
        fprintf(stderr, "tag_probe: no configure within 3s\n");
        return 1;
    }

    struct wl_buffer *buffer = create_buffer(surf_w, surf_h);
    if (!buffer) {
        fprintf(stderr, "tag_probe: cannot create buffer\n");
        return 1;
    }
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_commit(surface);
    wl_display_roundtrip(display);

    /*
     * tag 必须在 map 之后设：这正是被测路径——规则与专用树归属在 first_map
     * 时已经算过一轮，tag 晚到必须能重新收敛。
     */
    for (int i = 0; i < op_count; i++) {
        xdg_toplevel_tag_manager_v1_set_toplevel_tag(tag_manager, toplevel, ops[i]);
        wl_display_roundtrip(display);
    }

    if (print_ready) {
        printf("READY app_id=%s tag_ops=%d\n", app_id, op_count);
        fflush(stdout);
    }

    struct timespec start;
    clock_gettime(CLOCK_MONOTONIC, &start);
    for (;;) {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        long elapsed = (now.tv_sec - start.tv_sec) * 1000 +
                       (now.tv_nsec - start.tv_nsec) / 1000000;
        if (elapsed >= hold_ms) {
            break;
        }
        struct pollfd pfd = { .fd = wl_display_get_fd(display), .events = POLLIN };
        if (poll(&pfd, 1, 50) > 0) {
            if (wl_display_dispatch(display) < 0) {
                break;
            }
        }
    }

    wl_buffer_destroy(buffer);
    xdg_toplevel_destroy(toplevel);
    xdg_surface_destroy(xdg_surface);
    wl_surface_destroy(surface);
    wl_display_disconnect(display);
    return 0;
}
