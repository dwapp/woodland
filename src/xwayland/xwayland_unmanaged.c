// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xwayland override-redirect（unmanaged）状态机：菜单、提示、拖拽影子。
 *
 * 单独一棵 scene 树（server->xwayland_unmanaged_tree），按 X 侧坐标定位，
 * 无装饰、不参与焦点与窗口列表。和 managed 的唯一通道是 set_override_redirect
 * 的双向转换（xwl_new_view / xwl_new_unmanaged）。
 */
#include "util/listener.h"
#include <stdint.h>
#include <stdlib.h>

#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/util/log.h>
#include <wlr/xwayland.h>

#include "cursor.h"
#include "focus.h"
#include "layer.h"
#include "output.h"
#include "view.h"
#include "shell.h"
#include "woodland.h"
#include "xwayland.h"
#include "xwayland_scale.h"
#include "xwayland_internal.h"

static void unmanaged_map(struct wl_listener *listener, void *data);
static void unmanaged_unmap(struct wl_listener *listener, void *data);

static void unmanaged_place(struct woodland_unmanaged *unmanaged, int x, int y) {
    if (xwl_has_map(unmanaged->server)) {
        struct woodland_xwl_region region;
        woodland_xwl_map_region_at_x(&unmanaged->server->xwl_map, x, y, &region);
        wlr_scene_node_set_position(&unmanaged->scene_tree->node,
                                    woodland_xwl_to_layout_x(&region, x),
                                    woodland_xwl_to_layout_y(&region, y));
        xwl_rescale_surface(unmanaged->scene_surface, &region);
    } else {
        wlr_scene_node_set_position(&unmanaged->scene_tree->node, x, y);
    }
}

void unmanaged_set_geometry(struct woodland_unmanaged *unmanaged) {
    struct wlr_xwayland_surface *xsurface = unmanaged->xsurface;
    unmanaged_place(unmanaged, xsurface->x, xsurface->y);
    unmanaged_update_filter_mode(unmanaged);
}

void unmanaged_update_filter_mode(struct woodland_unmanaged *unmanaged) {
    if (!unmanaged || !unmanaged->scene_surface || !unmanaged->server) {
        return;
    }
    struct woodland_output *wo = woodland_output_at(unmanaged->server,
        unmanaged->scene_tree->node.x, unmanaged->scene_tree->node.y);
    float scale = (wo && wo->wlr_output && wo->wlr_output->scale > 0.0f) ? wo->wlr_output->scale : 1.0f;
    enum wlr_scale_filter_mode mode = xwl_get_scale_filter_mode(unmanaged->server, scale);
    if (unmanaged->scene_surface->buffer) {
        wlr_scene_buffer_set_filter_mode(unmanaged->scene_surface->buffer, mode);
    }
}

static void unmanaged_commit(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, commit);
    (void)data;
    if (!unmanaged->server || !unmanaged->server->xwl_map.enabled) {
        return;
    }
    /* 注册在 wlr_scene_surface 的 commit 监听之后，此时它已重置过显示尺寸 */
    struct woodland_xwl_region region;
    woodland_xwl_map_region_at_x(&unmanaged->server->xwl_map, unmanaged->xsurface->x,
                                 unmanaged->xsurface->y, &region);
    xwl_rescale_surface(unmanaged->scene_surface, &region);
}

/* 挂上 wlr_surface：建 scene surface + 接 map/unmap */
static void unmanaged_attach_surface(struct woodland_unmanaged *unmanaged,
                                     struct wlr_surface *surface) {
    if (!surface || unmanaged->scene_surface) {
        return;
    }
    unmanaged->scene_surface = wlr_scene_surface_create(unmanaged->scene_tree,
                                                        surface);
    woodland_listener_connect(&unmanaged->map, &surface->events.map,
                          unmanaged_map, "xwayland.map");
    woodland_listener_connect(&unmanaged->unmap, &surface->events.unmap,
                          unmanaged_unmap, "xwayland.unmap");
    woodland_listener_connect(&unmanaged->commit, &surface->events.commit,
                          unmanaged_commit, "xwayland.unmanaged_commit");
    /* set_geometry 里已经会刷一次滤波（buffer 这时通常还没有，是空操作），
     * 真正的第一次生效在 map 之后 */
    if (surface->mapped) {
        unmanaged_map(&unmanaged->map, NULL);
    }
}

static void unmanaged_associate(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, associate);
    unmanaged_attach_surface(unmanaged, unmanaged->xsurface->surface);
    (void)data;
}

static bool xwl_exclusive_layer_focused(const struct woodland_server *server) {
    return server && server->focused_layer &&
           server->focused_layer->surface &&
           server->focused_layer->surface->mapped &&
           server->focused_layer->current.keyboard_interactive ==
               ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE;
}

static void unmanaged_dissociate(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, dissociate);
    /* surface 正在销毁：若仍在显示态先走 unmap 恢复焦点并禁用节点 */
    if (unmanaged->scene_tree && unmanaged->scene_tree->node.enabled) {
        unmanaged_unmap(&unmanaged->unmap, NULL);
    }
    unmanaged->ever_grabbed_focus = false;
    /* 先摘监听，scene surface 随 surface 自动释放 */
    if (unmanaged->scene_surface) {
        wl_list_remove(&unmanaged->map.link);
        wl_list_remove(&unmanaged->unmap.link);
        wl_list_remove(&unmanaged->commit.link);
        unmanaged->scene_surface = NULL;
    }
    (void)data;
}

static void unmanaged_map(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, map);
    struct woodland_server *server = unmanaged->server;
    /* 移到链表尾部：unmanaged_unmap 逆序遍历时最先遇到最新映射的窗口 */
    wl_list_remove(&unmanaged->link);
    wl_list_insert(server->xwayland_unmanaged.prev, &unmanaged->link);
    unmanaged_set_geometry(unmanaged);
    wlr_scene_node_set_enabled(&unmanaged->scene_tree->node, true);
    wlr_scene_node_raise_to_top(&unmanaged->scene_tree->node);
    if (unmanaged->xsurface && !xwl_exclusive_layer_focused(server) &&
        (wlr_xwayland_surface_override_redirect_wants_focus(unmanaged->xsurface) ||
         unmanaged->ever_grabbed_focus)) {
        woodland_seat_focus_surface(server, unmanaged->xsurface->surface);
    }
    if (server && server->cursor && server->seat) {
        woodland_cursor_process_motion(server, 0);
    }
    (void)data;
}

static void unmanaged_unmap(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, unmap);
    wlr_scene_node_set_enabled(&unmanaged->scene_tree->node, false);
    unmanaged->ever_grabbed_focus = false;
    struct woodland_server *server = unmanaged->server;
    if (server && server->seat && unmanaged->xsurface &&
        server->seat->keyboard_state.focused_surface == unmanaged->xsurface->surface) {
        if (xwl_exclusive_layer_focused(server)) {
            woodland_seat_focus_surface(server, server->focused_layer->surface);
        } else {
            struct woodland_unmanaged *u;
            bool focused_next = false;
            wl_list_for_each_reverse(u, &server->xwayland_unmanaged, link) {
                if (u != unmanaged && u->xsurface && u->xsurface->surface &&
                    u->xsurface->surface->mapped &&
                    (wlr_xwayland_surface_override_redirect_wants_focus(u->xsurface) ||
                     u->ever_grabbed_focus)) {
                    woodland_seat_focus_surface(server, u->xsurface->surface);
                    focused_next = true;
                    break;
                }
            }
            if (!focused_next) {
                if (server->focused_view && server->focused_view->mapped) {
                    struct wlr_surface *vs = woodland_view_surface(server->focused_view);
                    if (vs) {
                        woodland_seat_focus_surface(server, vs);
                    } else {
                        woodland_focus_fallback(server);
                    }
                } else if (server->focused_layer && server->focused_layer->surface &&
                           server->focused_layer->surface->mapped) {
                    woodland_seat_focus_surface(server, server->focused_layer->surface);
                } else {
                    woodland_focus_fallback(server);
                }
            }
        }
    }
    if (server && server->cursor && server->seat) {
        woodland_cursor_process_motion(server, 0);
    }
    (void)data;
}

/* override-redirect 窗口自己决定几何，跟随 X 侧的 ConfigureNotify 即可 */
static void unmanaged_set_geometry_event(struct wl_listener *listener,
                                         void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, set_geometry);
    unmanaged_set_geometry(unmanaged);
    if (unmanaged->scene_tree && unmanaged->scene_tree->node.enabled &&
        unmanaged->server && unmanaged->server->cursor && unmanaged->server->seat) {
        woodland_cursor_process_motion(unmanaged->server, 0);
    }
    (void)data;
}

static void unmanaged_destroy(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, destroy);
    wl_list_remove(&unmanaged->associate.link);
    wl_list_remove(&unmanaged->dissociate.link);
    wl_list_remove(&unmanaged->destroy.link);
    wl_list_remove(&unmanaged->set_geometry.link);
    wl_list_remove(&unmanaged->request_configure.link);
    wl_list_remove(&unmanaged->request_activate.link);
    wl_list_remove(&unmanaged->grab_focus.link);
    if (unmanaged->scene_surface) {
        wl_list_remove(&unmanaged->map.link);
        wl_list_remove(&unmanaged->unmap.link);
        wl_list_remove(&unmanaged->commit.link);
    }
    wl_list_remove(&unmanaged->link);
    wl_list_remove(&unmanaged->set_override_redirect.link);
    wlr_scene_node_destroy(&unmanaged->scene_tree->node);
    free(unmanaged);
    (void)data;
}
static void unmanaged_request_activate(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, request_activate);
    (void)data;
    struct wlr_xwayland_surface *xsurface = unmanaged->xsurface;
    struct woodland_server *server = unmanaged->server;
    if (!xsurface || !xsurface->surface || !xsurface->surface->mapped || !server ||
        xsurface->pid <= 0 || xwl_exclusive_layer_focused(server)) {
        return;
    }
    bool same_client = false;
    if (server->focused_view &&
        server->focused_view->type == WOODLAND_VIEW_XWAYLAND &&
        server->focused_view->xwayland_surface &&
        server->focused_view->xwayland_surface->pid == xsurface->pid) {
        same_client = true;
    } else if (server->seat && server->seat->keyboard_state.focused_surface) {
        struct wlr_xwayland_surface *focused_xs =
            wlr_xwayland_surface_try_from_wlr_surface(
                server->seat->keyboard_state.focused_surface);
        if (focused_xs && focused_xs->pid == xsurface->pid) {
            same_client = true;
        }
    }
    if (!same_client) {
        return;
    }
    woodland_seat_focus_surface(server, xsurface->surface);
}

static void unmanaged_grab_focus(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, grab_focus);
    (void)data;
    if (xwl_exclusive_layer_focused(unmanaged->server)) {
        return;
    }
    unmanaged->ever_grabbed_focus = true;
    if (unmanaged->xsurface && unmanaged->xsurface->surface &&
        unmanaged->xsurface->surface->mapped) {
        woodland_seat_focus_surface(unmanaged->server, unmanaged->xsurface->surface);
    }
}

static void unmanaged_request_configure(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, request_configure);
    struct wlr_xwayland_surface *xsurface = unmanaged->xsurface;
    struct wlr_xwayland_surface_configure_event *ev = data;
    int16_t x = (ev->mask & XCB_CONFIG_WINDOW_X) ? ev->x : xsurface->x;
    int16_t y = (ev->mask & XCB_CONFIG_WINDOW_Y) ? ev->y : xsurface->y;
    uint16_t width = (ev->mask & XCB_CONFIG_WINDOW_WIDTH) ? ev->width : xsurface->width;
    uint16_t height = (ev->mask & XCB_CONFIG_WINDOW_HEIGHT) ? ev->height : xsurface->height;
    wlr_xwayland_surface_configure(xsurface, x, y, width, height);
    unmanaged_place(unmanaged, x, y);
    unmanaged_update_filter_mode(unmanaged);
}

static void unmanaged_set_override_redirect(struct wl_listener *listener, void *data) {
    struct woodland_unmanaged *unmanaged =
        wl_container_of(listener, unmanaged, set_override_redirect);
    struct wlr_xwayland_surface *xsurface = unmanaged->xsurface;
    (void)data;
    if (!xsurface || xsurface->override_redirect) {
        return;
    }
    struct woodland_server *server = unmanaged->server;
    bool mapped = xsurface->surface && xsurface->surface->mapped;
    if (mapped) {
        unmanaged_unmap(&unmanaged->unmap, NULL);
    }
    unmanaged_destroy(&unmanaged->destroy, NULL);
    xwl_new_view(server, xsurface);
}


void xwl_new_unmanaged(struct woodland_server *server,
                              struct wlr_xwayland_surface *xsurface) {
    struct woodland_unmanaged *unmanaged = calloc(1, sizeof(*unmanaged));
    if (!unmanaged) {
        wlr_log(WLR_ERROR, "failed to allocate unmanaged X11 window");
        return;
    }
    unmanaged->server = server;
    unmanaged->xsurface = xsurface;
    unmanaged->scene_tree =
        wlr_scene_tree_create(server->xwayland_unmanaged_tree);
    if (!unmanaged->scene_tree) {
        wlr_log(WLR_ERROR, "failed to create scene tree for unmanaged X11 window");
        free(unmanaged);
        return;
    }
    wlr_scene_node_set_enabled(&unmanaged->scene_tree->node, false);

    woodland_listener_connect(&unmanaged->associate, &xsurface->events.associate,
                          unmanaged_associate, "xwayland.associate");
    woodland_listener_connect(&unmanaged->dissociate, &xsurface->events.dissociate,
                          unmanaged_dissociate, "xwayland.dissociate");
    woodland_listener_connect(&unmanaged->destroy, &xsurface->events.destroy,
                          unmanaged_destroy, "xwayland.destroy");
    woodland_listener_connect(&unmanaged->set_geometry, &xsurface->events.set_geometry,
                          unmanaged_set_geometry_event, "xwayland.set_geometry");
    woodland_listener_connect(&unmanaged->set_override_redirect, &xsurface->events.set_override_redirect,
                          unmanaged_set_override_redirect, "xwayland.set_override_redirect");

    woodland_listener_connect(&unmanaged->request_configure, &xsurface->events.request_configure,
                          unmanaged_request_configure, "xwayland.unmanaged_request_configure");
    woodland_listener_connect(&unmanaged->request_activate, &xsurface->events.request_activate,
                          unmanaged_request_activate, "xwayland.unmanaged_request_activate");
    woodland_listener_connect(&unmanaged->grab_focus, &xsurface->events.grab_focus,
                          unmanaged_grab_focus, "xwayland.unmanaged_grab_focus");
    /* 尾插：最新映射在链表尾部，unmap 逆序遍历才能先退给上一级菜单 */
    wl_list_insert(server->xwayland_unmanaged.prev, &unmanaged->link);

    /* 多数情况下 surface 在 associate 里才出现；已存在时直接挂 */
    unmanaged_attach_surface(unmanaged, xsurface->surface);
}
