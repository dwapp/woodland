// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_XWAYLAND_INTERNAL_H
#define WOODLAND_XWAYLAND_INTERNAL_H

/*
 * src/xwayland 模块内部共享声明（不安装、不跨模块 include）。
 *
 * 按关注点分了几个文件，全部编进同一个 woodland_xwayland_lib：
 *   xwayland.c              模块入口、进程生命周期、跨状态机协调器、xinitrc
 *   xwayland_managed.c      managed 顶层窗口状态机（xsurface <-> woodland_view）
 *   xwayland_unmanaged.c    override-redirect（unmanaged）状态机
 *   xwayland_xsettings.c    XSETTINGS / Xft.dpi / XRM 环境状态机
 *   xwayland_render.c       native_resolution 缩放 / 滤波共享渲染适配
 *   xwayland_placement.c    X11 摆位（move_by_wid）与堆叠顺序
 *   xwayland_outputs.c      只给 Xwayland 的 xdg-output global
 *
 * 对外的公共 API 仍是 include/xwayland.h、include/xwayland_outputs.h、
 * include/xwayland_scale.h；这里只放同库跨文件原型与共享结构定义。
 */

#include <stdbool.h>
#include <stdint.h>

#include <xcb/xcb.h>

#include "scene.h"

struct woodland_server;
struct woodland_view;
struct woodland_xwl_region;
struct wlr_xwayland;
struct wlr_xwayland_surface;

struct woodland_unmanaged {
    struct wl_list link;               // server->xwayland_unmanaged
    struct woodland_server *server;
    struct wlr_xwayland_surface *xsurface;
    struct wlr_scene_tree *scene_tree;
    struct wlr_scene_surface *scene_surface;
    bool ever_grabbed_focus;
    struct wl_listener associate;
    struct wl_listener dissociate;
    struct wl_listener map;
    struct wl_listener unmap;
    struct wl_listener commit;
    struct wl_listener destroy;
    struct wl_listener set_geometry;
    struct wl_listener set_override_redirect;
    struct wl_listener request_configure;
    struct wl_listener request_activate;
    struct wl_listener grab_focus;
};

/* managed / unmanaged 两个状态机的构造入口与双向转换 */
void xwl_new_view(struct woodland_server *server,
                  struct wlr_xwayland_surface *xsurface);
void xwl_new_unmanaged(struct woodland_server *server,
                       struct wlr_xwayland_surface *xsurface);

/* unmanaged 的两个原子刷新，供协调器 / 摆位调用 */
void unmanaged_set_geometry(struct woodland_unmanaged *unmanaged);
void unmanaged_update_filter_mode(struct woodland_unmanaged *unmanaged);

/* 渲染适配（xwayland_render.c） */
bool xwl_has_map(const struct woodland_server *server);
bool xwl_rescale_surface(struct wlr_scene_surface *scene_surface,
                         const struct woodland_xwl_region *region);
bool xwl_rescale_view(struct woodland_view *view);
enum wlr_scale_filter_mode xwl_get_scale_filter_mode(struct woodland_server *server,
                                                     float output_scale);
void xwl_remap_windows(struct woodland_server *server);

/* XSETTINGS（xwayland_xsettings.c） */
void xwl_start_xsettings(struct woodland_server *server);
void xwl_stop_xsettings(struct woodland_server *server, bool restore_xrm);
void xwl_free_xsettings(struct woodland_server *server);
void xwl_publish_xsettings(struct woodland_server *server);
void xwl_xsettings_refresh(struct woodland_server *server);
bool xwl_xsettings_owns_window(const struct woodland_server *server,
                               xcb_window_t window);
bool xwl_user_event_handler(struct wlr_xwayland *xwayland,
                            xcb_generic_event_t *event);

#endif /* WOODLAND_XWAYLAND_INTERNAL_H */
