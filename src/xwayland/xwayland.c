// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xwayland 基础支持：模块入口、Xwayland 进程生命周期与跨状态机协调。
 *
 * 具体职责已按"状态机 / 渲染"分文件（见 xwayland_internal.h）：
 *   - xwayland_managed.c    managed（普通顶层窗口）
 *   - xwayland_unmanaged.c  unmanaged（override-redirect：菜单、提示、拖拽影子）
 *   - xwayland_xsettings.c  XSETTINGS / Xft.dpi / RESOURCE_MANAGER
 *   - xwayland_render.c     native_resolution 缩放 / 滤波共享适配
 *   - xwayland_placement.c  按 window id 摆位与 X11 Z 序同步
 * 这里只保留：new_surface 分发、init/finish/ready、xinitrc、以及同时跨
 * managed / unmanaged / XSETTINGS 的刷新协调器与光标。
 */
#include "util/listener.h"
#include "util/global_filter.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/types.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/log.h>
#include <wlr/xwayland.h>

#include "layer.h"
#include "woodland.h"
#include "woodland_config.h"
#include "xwayland.h"
#include "xwayland_outputs.h"
#include "xwayland_scale.h"
#include "xwayland_internal.h"

static void xwl_new_surface(struct wl_listener *listener, void *data) {
    struct woodland_server *server =
        wl_container_of(listener, server, new_xwayland_surface);
    struct wlr_xwayland_surface *xsurface = data;

    if (xwl_xsettings_owns_window(server, xsurface->window_id)) {
        return;
    }
    if (xsurface->override_redirect) {
        xwl_new_unmanaged(server, xsurface);
        return;
    }

    xwl_new_view(server, xsurface);
}

void woodland_xwayland_refresh_unmanaged_filters(struct woodland_server *server) {
    if (!server) {
        return;
    }
    if (server->xwl_outputs && woodland_xwl_outputs_update(server) && server->views.next) {
        xwl_remap_windows(server);
    }
    if (server->xwayland) {
        if (server->config && !server->config->xwayland.xsettings) {
            xwl_stop_xsettings(server, true);
        } else {
            xwl_xsettings_refresh(server);
        }
    }
    if (!server->xwayland_unmanaged.next) {
        return;
    }
    struct woodland_unmanaged *u;
    wl_list_for_each(u, &server->xwayland_unmanaged, link) {
        if (xwl_has_map(server)) {
            unmanaged_set_geometry(u);
        } else {
            unmanaged_update_filter_mode(u);
        }
    }
}

void woodland_xwayland_update_cursor(struct woodland_server *server) {
    if (!server || !server->xwayland || !server->xcursor_manager) {
        return;
    }
    struct wlr_xcursor *xcursor =
        wlr_xcursor_manager_get_xcursor(server->xcursor_manager, "default", 1);
    if (!xcursor) {
        xcursor = wlr_xcursor_manager_get_xcursor(server->xcursor_manager, "left_ptr", 1);
    }
    if (xcursor && xcursor->images && xcursor->images[0]) {
        struct wlr_xcursor_image *image = xcursor->images[0];
        struct wlr_buffer *cursor_buffer = wlr_xcursor_image_get_buffer(image);
        if (cursor_buffer) {
            wlr_xwayland_set_cursor(server->xwayland, cursor_buffer,
                                    image->hotspot_x, image->hotspot_y);
        }
    }
    xwl_publish_xsettings(server);
}

static void spawn_script_async(const char *path) {
    wlr_log(WLR_INFO, "running xinitrc script: %s", path);
    pid_t pid = fork();
    if (pid < 0) {
        wlr_log_errno(WLR_ERROR, "failed to fork for xinitrc");
        return;
    }
    if (pid == 0) {
        sigset_t set;
        sigemptyset(&set);
        sigprocmask(SIG_SETMASK, &set, NULL);
        signal(SIGPIPE, SIG_DFL);
        setsid();

        pid_t grand_pid = fork();
        if (grand_pid < 0) {
            _exit(1);
        }
        if (grand_pid == 0) {
            execl("/bin/sh", "sh", path, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}

static void run_xinitrc(void) {
    const char *config_home = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    char path[1024];

    /* 1. $XDG_CONFIG_HOME/woodland/xinitrc or ~/.config/woodland/xinitrc */
    if (config_home && config_home[0]) {
        snprintf(path, sizeof(path), "%s/woodland/xinitrc", config_home);
        if (access(path, R_OK) == 0) {
            spawn_script_async(path);
            return;
        }
    } else if (home && home[0]) {
        snprintf(path, sizeof(path), "%s/.config/woodland/xinitrc", home);
        if (access(path, R_OK) == 0) {
            spawn_script_async(path);
            return;
        }
    }

    /* 2. $XDG_CONFIG_DIRS/woodland/xinitrc or /etc/xdg/woodland/xinitrc */
    const char *config_dirs = getenv("XDG_CONFIG_DIRS");
    if (!config_dirs || !config_dirs[0]) {
        config_dirs = "/etc/xdg";
    }
    char dirs_copy[1024];
    strncpy(dirs_copy, config_dirs, sizeof(dirs_copy) - 1);
    dirs_copy[sizeof(dirs_copy) - 1] = '\0';
    char *saveptr = NULL;
    char *dir = strtok_r(dirs_copy, ":", &saveptr);
    while (dir) {
        snprintf(path, sizeof(path), "%s/woodland/xinitrc", dir);
        if (access(path, R_OK) == 0) {
            spawn_script_async(path);
            return;
        }
        dir = strtok_r(NULL, ":", &saveptr);
    }

    /* 3. Fallback: labwc xinitrc */
    if (config_home && config_home[0]) {
        snprintf(path, sizeof(path), "%s/labwc/xinitrc", config_home);
        if (access(path, R_OK) == 0) {
            spawn_script_async(path);
            return;
        }
    } else if (home && home[0]) {
        snprintf(path, sizeof(path), "%s/.config/labwc/xinitrc", home);
        if (access(path, R_OK) == 0) {
            spawn_script_async(path);
            return;
        }
    }
}

/* ==================== 模块入口 ==================== */
static void xwl_ready(struct wl_listener *listener, void *data) {
    struct woodland_server *server =
        wl_container_of(listener, server, xwayland_ready);
    wlr_log(WLR_INFO, "xwayland ready on DISPLAY=%s",
            server->xwayland ? server->xwayland->display_name : "(null)");
    /* 先于 xinitrc 发布 XSETTINGS / Xft.dpi，让用户 xinitrc 中的 xrdb 有机会覆盖 */
    xwl_start_xsettings(server);
    run_xinitrc();
    woodland_xwayland_update_cursor(server);
    (void)data;
}
static bool xwl_global_filter(const struct wl_client *client,
                              const struct wl_global *global,
                              void *data) {
    struct woodland_server *server = data;
    struct wl_client *xwayland_client = (server && server->xwayland && server->xwayland->server)
        ? server->xwayland->server->client
        : NULL;
    /* native_resolution：Xwayland 只看专用 xdg-output，其余客户端只看 wlroots 的 */
    if (!woodland_xwl_outputs_advertise(server, client, global, xwayland_client)) {
        return false;
    }
    const struct wl_interface *iface = wl_global_get_interface(global);
    if (!iface || !iface->name || strcmp(iface->name, "xwayland_shell_v1") != 0) {
        return true;
    }
    return client == xwayland_client;
}


static const struct woodland_xwayland_ops xwayland_ops = {
    .update_cursor = woodland_xwayland_update_cursor,
    .update_scale_filter = woodland_xwayland_view_update_scale_filter,
    .refresh_unmanaged_filters = woodland_xwayland_refresh_unmanaged_filters,
    .restack_view = woodland_xwayland_restack_view,
    .flush = woodland_xwayland_flush,
    .move_by_wid = woodland_xwayland_move_by_wid,
};

static void xwl_server_start(struct wl_listener *listener, void *data) {
    struct woodland_server *server =
        wl_container_of(listener, server, xwayland_server_start);
    (void)data;
    /* 旧 Xwayland 进程已退出，丢弃指向旧连接的 XSETTINGS 状态 */
    xwl_free_xsettings(server);
    if (server->xwayland && server->seat) {
        wlr_xwayland_set_seat(server->xwayland, server->seat);
    }
}

bool woodland_xwayland_init(struct woodland_server *server) {
    wl_list_init(&server->xwayland_unmanaged);
    wl_list_init(&server->xwayland_server_start.link);

    server->xwayland = wlr_xwayland_create(server->display, server->compositor,
                                           true);
    if (!server->xwayland) {
        wlr_log(WLR_ERROR, "failed to create xwayland");
        return false;
    }
    server->xwayland->data = server;
    server->xwayland->user_event_handler = xwl_user_event_handler;
    if (!woodland_global_filter_add(server->display, "xwayland_shell",
                                    xwl_global_filter, server)) {
        wlr_log(WLR_ERROR, "failed to register xwayland global filter");
        server->xwayland->user_event_handler = NULL;
        server->xwayland->data = NULL;
        wlr_xwayland_destroy(server->xwayland);
        server->xwayland = NULL;
        return false;
    }
    if (server->seat) {
        wlr_xwayland_set_seat(server->xwayland, server->seat);
    }

    /* 原生分辨率：无条件建专用 xdg-output global（server->config 在 server_init
     * 末尾才加载，这里若读不到配置先按默认 true 建好；稍后 cfg_apply 再同步开关）。 */
    memset(&server->xwl_map, 0, sizeof(server->xwl_map));
    server->xwl_map.scale = 1.0;
    server->xwl_map.enabled = !server->config || server->config->xwayland.native_resolution;
    server->xwl_outputs = woodland_xwl_outputs_create(server);
    if (!server->xwl_outputs) {
        wlr_log(WLR_ERROR, "xwayland: native_resolution unavailable, using logical size");
        server->xwl_map.enabled = false;
    } else if (server->xwl_map.enabled) {
        wlr_log(WLR_INFO, "xwayland: native_resolution enabled");
    }

    server->xwayland_unmanaged_tree =
        wlr_scene_tree_create(&server->scene->tree);
    if (!server->xwayland_unmanaged_tree) {
        wlr_log(WLR_ERROR, "failed to create xwayland unmanaged scene tree");
        woodland_xwl_outputs_destroy(server->xwl_outputs);
        server->xwl_outputs = NULL;
        server->xwl_map.enabled = false;
        woodland_global_filter_remove(server->display, "xwayland_shell");
        wlr_xwayland_destroy(server->xwayland);
        server->xwayland = NULL;
        return false;
    }
    woodland_server_place_xwayland_unmanaged_tree(server);

    woodland_listener_connect(&server->new_xwayland_surface, &server->xwayland->events.new_surface,
                          xwl_new_surface, "xwayland.new_surface");

    if (server->xwayland->server) {
        woodland_listener_connect(&server->xwayland_server_start,
                              &server->xwayland->server->events.start,
                              xwl_server_start, "xwayland.server_start");
    }

    woodland_listener_connect(&server->xwayland_ready, &server->xwayland->events.ready,
                          xwl_ready, "xwayland.ready");
    server->hooks.xwayland = &xwayland_ops;

    wlr_log(WLR_INFO, "xwayland initialised, DISPLAY=%s",
            server->xwayland->display_name);
    return true;
}

void woodland_xwayland_finish(struct woodland_server *server) {
    if (!server->xwayland) {
        return;
    }
    woodland_global_filter_remove(server->display, "xwayland_shell");
    xwl_stop_xsettings(server, false);
    wl_list_remove(&server->new_xwayland_surface.link);
    if (server->xwayland_server_start.link.prev != NULL) {
        wl_list_remove(&server->xwayland_server_start.link);
        wl_list_init(&server->xwayland_server_start.link);
    }
    wl_list_remove(&server->xwayland_ready.link);
    if (server->hooks.xwayland == &xwayland_ops) {
        server->hooks.xwayland = NULL;
    }
    struct wlr_xwayland *xwayland = server->xwayland;
    server->xwayland = NULL;
    xwayland->user_event_handler = NULL;
    xwayland->data = NULL;
    wlr_xwayland_destroy(xwayland);
    woodland_xwl_outputs_destroy(server->xwl_outputs);
    server->xwl_outputs = NULL;
    server->xwl_map.enabled = false;
    if (server->xwayland_unmanaged_tree) {
        wlr_scene_node_destroy(&server->xwayland_unmanaged_tree->node);
        server->xwayland_unmanaged_tree = NULL;
    }
}
void woodland_xwayland_flush(struct woodland_server *server) {
    if (!server || !server->xwayland) {
        return;
    }
    xcb_connection_t *conn = wlr_xwayland_get_xwm_connection(server->xwayland);
    if (conn) {
        xcb_flush(conn);
    }
}
