// SPDX-License-Identifier: GPL-2.0-only
/*
 * X11 窗口摆位与堆叠顺序：treeland-xwindow-control-v1 的 move_by_wid 落点，
 * 以及把跨窗口 Z 序同步回 X11 侧（restack）。
 *
 * 几何有两份真相：wlr_scene 节点与 X server 里的窗口几何，两边必须一起写
 * 并 xcb_flush（见 docs/pitfalls/protocol-implementations.md）。
 */
#include <stdint.h>

#include <wlr/util/log.h>
#include <wlr/xwayland.h>

#include "output.h"
#include "view.h"
#include "woodland.h"
#include "xwayland.h"
#include "xwayland_scale.h"
#include "xwayland_internal.h"

/*
 * treeland-xwindow-control-v1 的摆位入口（挂在 server->hooks.xwayland->move_by_wid 上）。
 *
 * X11 窗口的坐标有两份真相：wlr_scene 节点（画在哪）和 X server 里的窗口
 * 几何（X11 客户端以为自己在哪）。只改前者，下一次 set_geometry 会把节点
 * 拉回旧坐标；只改后者，画面要等 X11 回 ConfigureNotify 才动。两边一起写，
 * 再 flush 一次 xcb 让 configure 立刻出栈。
 *
 * 受管理视图的内容原点就是 scene_tree 原点（SSD 画在负坐标上）；协议说的
 * "窗口左上角"取的是 X11 窗口自身的几何原点，与 X11 侧的 x/y 一致。
 */
enum woodland_xwl_move_result woodland_xwayland_move_by_wid(
    struct woodland_server *server, uint32_t wid, int x, int y,
    uint32_t *view_id, bool *unmanaged)
{
    if (view_id) {
        *view_id = 0;
    }
    if (unmanaged) {
        *unmanaged = false;
    }
    if (!server) {
        return WOODLAND_XWL_MOVE_NO_WINDOW;
    }
    if (x < INT16_MIN || x > INT16_MAX || y < INT16_MIN || y > INT16_MAX) {
        /* 协议族调用前已验过；这里是纵深防御，别让别的调用方截断成错坐标 */
        wlr_log(WLR_DEBUG, "xwindow-control: target (%d,%d) outside X11 int16 range", x, y);
        return WOODLAND_XWL_MOVE_OUT_OF_RANGE;
    }

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
        if (view->type != WOODLAND_VIEW_XWAYLAND || !xsurface ||
            xsurface->window_id != (xcb_window_t)wid) {
            continue;
        }
        if (!view->mapped || !view->scene_tree) {
            wlr_log(WLR_DEBUG, "xwindow-control: wid=%u exists but is not mapped", wid);
            return WOODLAND_XWL_MOVE_NO_WINDOW;
        }
        /* 协议只改位置：宽高用 X11 窗口自己的几何，别用 content_box——
         * 带 SSD / transform 时两者不等，会附带触发一次 resize。 */
        int xx = x, xy = y;
        if (xwl_has_map(server)) {
            struct woodland_output *wo = woodland_output_at(server, x, y);
            struct woodland_xwl_region region;
            woodland_xwl_map_region(&server->xwl_map, wo ? wo->wlr_output : NULL, x, y, &region);
            xx = woodland_xwl_to_x(&region, x);
            xy = woodland_xwl_to_y(&region, y);
        }
        if (xx < INT16_MIN || xx > INT16_MAX || xy < INT16_MIN || xy > INT16_MAX) {
            wlr_log(WLR_DEBUG, "xwindow-control: scaled target (%d,%d) outside X11 int16 range",
                    xx, xy);
            return WOODLAND_XWL_MOVE_OUT_OF_RANGE;
        }
        wlr_scene_node_set_position(&view->scene_tree->node, x, y);
        if (xsurface->xwm) {
            wlr_xwayland_surface_configure(xsurface, (int16_t)xx, (int16_t)xy,
                                           xsurface->width, xsurface->height);
        } else {
            xsurface->x = (int16_t)xx;
            xsurface->y = (int16_t)xy;
        }
        woodland_view_mark_placed(view);
        woodland_view_update_outputs(view);
        woodland_xwayland_flush(server);
        if (view_id) {
            *view_id = view->id;
        }
        return WOODLAND_XWL_MOVE_OK;
    }

    struct woodland_unmanaged *u;
    wl_list_for_each(u, &server->xwayland_unmanaged, link) {
        struct wlr_xwayland_surface *xsurface = u->xsurface;
        if (!xsurface || xsurface->window_id != (xcb_window_t)wid) {
            continue;
        }
        if (!u->scene_tree || !xsurface->surface || !xsurface->surface->mapped) {
            wlr_log(WLR_DEBUG, "xwindow-control: wid=%u exists but is not mapped", wid);
            return WOODLAND_XWL_MOVE_NO_WINDOW;
        }
        int xx = x, xy = y;
        struct woodland_xwl_region region;
        bool has_map = xwl_has_map(server);
        if (has_map) {
            struct woodland_output *wo = woodland_output_at(server, x, y);
            woodland_xwl_map_region(&server->xwl_map, wo ? wo->wlr_output : NULL, x, y, &region);
            xx = woodland_xwl_to_x(&region, x);
            xy = woodland_xwl_to_y(&region, y);
        }
        if (xx < INT16_MIN || xx > INT16_MAX || xy < INT16_MIN || xy > INT16_MAX) {
            wlr_log(WLR_DEBUG, "xwindow-control: scaled target (%d,%d) outside X11 int16 range",
                    xx, xy);
            return WOODLAND_XWL_MOVE_OUT_OF_RANGE;
        }
        wlr_scene_node_set_position(&u->scene_tree->node, x, y);
        if (has_map) {
            xwl_rescale_surface(u->scene_surface, &region);
        }
        if (xsurface->xwm) {
            wlr_xwayland_surface_configure(xsurface, (int16_t)xx, (int16_t)xy,
                                           xsurface->width, xsurface->height);
        } else {
            xsurface->x = (int16_t)xx;
            xsurface->y = (int16_t)xy;
        }
        woodland_xwayland_flush(server);
        if (unmanaged) {
            *unmanaged = true;
        }
        return WOODLAND_XWL_MOVE_OK;
    }
    return WOODLAND_XWL_MOVE_NO_WINDOW;
}

struct wlr_xwayland_surface *woodland_xwayland_restack_sibling(const struct woodland_view *view) {
    if (!view || !view->server || view->type != WOODLAND_VIEW_XWAYLAND ||
        !view->xwayland_surface || !view->link.prev || !view->link.next ||
        wl_list_empty(&view->link)) {
        return NULL;
    }
    for (struct wl_list *l = view->link.prev; l != &view->server->views; l = l->prev) {
        struct woodland_view *it = wl_container_of(l, it, link);
        if (it->type == WOODLAND_VIEW_XWAYLAND && it->mapped && it->xwayland_surface &&
            !it->xwayland_surface->override_redirect &&
            it->xwayland_surface->xwm == view->xwayland_surface->xwm &&
            it->xwayland_surface->stack_link.prev != NULL &&
            !wl_list_empty(&it->xwayland_surface->stack_link)) {
            return it->xwayland_surface;
        }
    }
    return NULL;
}

void woodland_xwayland_restack_view(struct woodland_view *view) {
    if (!view || !view->server || view->type != WOODLAND_VIEW_XWAYLAND ||
        !view->xwayland_surface) {
        return;
    }
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    if (xsurface->override_redirect || !xsurface->xwm) {
        return;
    }
    struct wlr_xwayland_surface *above = woodland_xwayland_restack_sibling(view);
    if (above) {
        wlr_xwayland_surface_restack(xsurface, above, XCB_STACK_MODE_BELOW);
    } else {
        wlr_xwayland_surface_restack(xsurface, NULL, XCB_STACK_MODE_ABOVE);
    }
}
