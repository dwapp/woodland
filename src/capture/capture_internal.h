// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_CAPTURE_INTERNAL_H
#define WOODLAND_CAPTURE_INTERNAL_H

#include <wayland-server-core.h>

struct woodland_server;
struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1;
struct wlr_ext_image_copy_capture_manager_v1;
struct wlr_ext_output_image_capture_source_manager_v1;
struct wlr_screencopy_manager_v1;

/*
 * 截图/录屏运行期状态：从 struct woodland_server 收拢到这里，外部只经
 * capture.h 的 init/finish/... 接口访问（不透明指针 server->capture）。
 */
struct woodland_capture_state {
    struct woodland_server *server;
    struct wlr_screencopy_manager_v1 *screencopy_manager;
    struct wlr_ext_image_copy_capture_manager_v1 *image_copy_capture_manager;
    struct wl_listener image_copy_new_session;
    struct wl_list capture_sessions; /* struct capture_session_watch.link */
    struct wl_list capture_views;    /* struct woodland_view.capture_link */
    struct wl_listener capture_lock_changed;
    struct wlr_ext_output_image_capture_source_manager_v1 *output_capture_source_manager;
    struct wl_listener output_capture_request;
    struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1 *toplevel_capture_manager;
    struct wl_listener toplevel_capture_request;
};

#endif
