// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xwayland native_resolution 的共享渲染适配：surface 逻辑尺寸缩放、
 * opaque region 同步、缩放滤波模式，以及输出布局/缩放变化后的窗口重排。
 *
 * 纯几何换算在 src/shell/xwayland_scale.c（include/xwayland_scale.h）；
 * 这里只碰 wlroots scene 节点，不拥有状态机状态，被 managed / unmanaged /
 * placement 共用。commit 监听器注册顺序不变：缩放必须在 wlr_scene_surface
 * 自己处理完 commit 之后调用。
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>

#include <pixman.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>
#include <wlr/util/region.h>
#include <wlr/xwayland.h>

#include "capture.h"
#include "output.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"
#include "xwayland.h"
#include "xwayland_scale.h"
#include "xwayland_internal.h"

/* ==================== native_resolution：X 坐标 <-> 布局坐标 ==================== */

/*
 * 命中测试回调：native_resolution 下 surface 被缩回逻辑尺寸显示，scene 给的
 * 节点内坐标是逻辑单位，而 surface 本地坐标是 X 像素。按"surface 尺寸 / 显示
 * 尺寸"把它放大回去；返回的 sx/sy 会原样交给 wlr_seat 做指针进入/移动，
 * 所以 X11 客户端收到的是它自己的像素坐标。
 */
static bool xwl_point_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy) {
    struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
    if (!scene_surface || !scene_surface->surface) {
        return false;
    }
    struct wlr_surface *surface = scene_surface->surface;
    if (buffer->dst_width > 0 && buffer->dst_height > 0) {
        *sx *= (double)surface->current.width / buffer->dst_width;
        *sy *= (double)surface->current.height / buffer->dst_height;
    }
    struct wlr_xwayland_surface *xsurface = wlr_xwayland_surface_try_from_wlr_surface(surface);
    if (xsurface != NULL) {
        return wlr_xwayland_surface_point_accepts_input(xsurface, *sx, *sy);
    }
    return wlr_surface_point_accepts_input(surface, *sx, *sy);
}

/*
 * 把 surface 缩回 region 对应的逻辑尺寸。必须在 wlr_scene_surface 自己处理完
 * commit 之后调用（它每次 commit 都会把显示尺寸重置成 surface 的像素尺寸）。
 * region 为 NULL（未启用映射）或 scale == 1 且显示尺寸未变时什么也不做。
 * 返回显示尺寸（dst_width / dst_height）是否发生了变化。
 */
static bool xwl_apply_dest_size(struct wlr_scene_surface *scene_surface,
                                int dst_w, int dst_h) {
    if (!scene_surface || !scene_surface->buffer || !scene_surface->surface) {
        return false;
    }
    struct wlr_surface *surface = scene_surface->surface;
    int width = surface->current.width;
    int height = surface->current.height;
    if (width <= 0 || height <= 0 || dst_w < 1 || dst_h < 1) {
        return false;
    }
    bool changed = (scene_surface->buffer->dst_width != dst_w ||
                    scene_surface->buffer->dst_height != dst_h);

    pixman_region32_t opaque;
    pixman_region32_init(&opaque);
    if (dst_w != width || dst_h != height) {
        wlr_region_scale(&opaque, &surface->opaque_region, (float)dst_w / (float)width);
    } else {
        pixman_region32_copy(&opaque, &surface->opaque_region);
    }
    wlr_scene_buffer_set_opaque_region(scene_surface->buffer, &opaque);
    pixman_region32_fini(&opaque);

    wlr_scene_buffer_set_dest_size(scene_surface->buffer, dst_w, dst_h);
    scene_surface->buffer->point_accepts_input = xwl_point_accepts_input;
    return changed;
}

bool xwl_rescale_surface(struct wlr_scene_surface *scene_surface,
                                const struct woodland_xwl_region *region) {
    if (!region || !scene_surface || !scene_surface->buffer || !scene_surface->surface) {
        return false;
    }
    struct wlr_surface *surface = scene_surface->surface;
    int width = surface->current.width;
    int height = surface->current.height;
    if (width <= 0 || height <= 0) {
        return false;
    }
    int dst_w = woodland_xwl_to_layout_width(region, width);
    int dst_h = woodland_xwl_to_layout_height(region, height);
    if (dst_w < 1) {
        dst_w = 1;
    }
    if (dst_h < 1) {
        dst_h = 1;
    }
    bool changed = (scene_surface->buffer->dst_width != dst_w ||
                    scene_surface->buffer->dst_height != dst_h);
    if (region->scale == 1.0 && !changed) {
        return false;
    }
    return xwl_apply_dest_size(scene_surface, dst_w, dst_h);
}

bool xwl_has_map(const struct woodland_server *server) {
    return server && (server->xwl_outputs != NULL || server->xwl_map.enabled ||
                      server->xwl_map.count > 0);
}

/* 受管理视图：按它所在输出把 surface 缩回逻辑尺寸（未启用时空操作） */
bool xwl_rescale_view(struct woodland_view *view) {
    struct woodland_xwl_region region;
    if (!view->scene_surface || !woodland_xwl_view_region(view, &region)) {
        return false;
    }
    if (woodland_view_is_fullscreen(view)) {
        view->xwl_scale_pending = false;
        return xwl_rescale_surface(view->scene_surface, &region);
    }
    /* 缩放变更刚发完 configure、客户端尚未提交新尺寸 buffer 时，即使中途再次提交
     * 了旧尺寸 buffer（wlr_scene_surface 会先把 dst_width/height 重置成像素尺寸），
     * 也继续保持切前逻辑尺寸，避免闪缩。 */
    struct wlr_surface *surface = view->scene_surface->surface;
    if (view->xwl_scale_pending && surface && view->scene_surface->buffer) {
        if (surface->current.width == view->xwl_scale_old_x_w &&
            surface->current.height == view->xwl_scale_old_x_h &&
            view->xwl_scale_hold_dst_w > 0 && view->xwl_scale_hold_dst_h > 0) {
            return xwl_apply_dest_size(view->scene_surface,
                                       view->xwl_scale_hold_dst_w,
                                       view->xwl_scale_hold_dst_h);
        }
        view->xwl_scale_pending = false;
    }
    return xwl_rescale_surface(view->scene_surface, &region);
}

/* override-redirect 窗口：位置按 X 坐标换回布局坐标，并缩回逻辑尺寸 */

enum wlr_scale_filter_mode xwl_get_scale_filter_mode(struct woodland_server *server,
                                                            float output_scale)
{
    enum woodland_scale_filter sf = WOODLAND_SCALE_FILTER_SMART;
    if (server && server->config) {
        sf = server->config->xwayland.scale_filter;
    }

    switch (sf) {
    case WOODLAND_SCALE_FILTER_NEAREST:
        return (output_scale > 1.0f) ? WLR_SCALE_FILTER_NEAREST : WLR_SCALE_FILTER_BILINEAR;
    case WOODLAND_SCALE_FILTER_BILINEAR:
        return WLR_SCALE_FILTER_BILINEAR;
    case WOODLAND_SCALE_FILTER_SMART:
    default:
        if (output_scale > 1.0f && floorf(output_scale) == output_scale) {
            return WLR_SCALE_FILTER_NEAREST;
        }
        return WLR_SCALE_FILTER_BILINEAR;
    }
}

void woodland_xwayland_view_update_scale_filter(struct woodland_view *view) {
    if (!view || view->type != WOODLAND_VIEW_XWAYLAND || !view->scene_surface) {
        return;
    }
    struct woodland_output *wo = woodland_output_for_view(view);
    float scale = (wo && wo->wlr_output && wo->wlr_output->scale > 0.0f) ? wo->wlr_output->scale : 1.0f;
    enum wlr_scale_filter_mode mode = xwl_get_scale_filter_mode(view->server, scale);
    if (view->scene_surface->buffer && view->scene_surface->buffer->filter_mode != mode) {
        wlr_scene_buffer_set_filter_mode(view->scene_surface->buffer, mode);
    }
    /* 视图换了输出（缩放不同）时显示尺寸要跟着变，并同步 SSD / 特效外框 */
    if (xwl_rescale_view(view) && view->mapped) {
        woodland_view_sync_visuals(view);
    }
    woodland_capture_view_sync_xwayland(view);
    /* 拖动结束或 wctl move 挪动窗口后，把最终布局坐标同步给 X11 侧，
     * 防止应用内右键菜单 / 下拉列表仍按旧位置弹出。 */
    if (view->mapped && view->server && !view->server->grabbed_view &&
        view->xwayland_surface && view->xwayland_surface->xwm && view->scene_tree) {
        int xx = view->scene_tree->node.x;
        int xy = view->scene_tree->node.y;
        struct woodland_xwl_region region;
        if (woodland_xwl_view_region(view, &region)) {
            xx = woodland_xwl_to_x(&region, xx);
            xy = woodland_xwl_to_y(&region, xy);
        }
        if (xx < INT16_MIN) {
            xx = INT16_MIN;
        } else if (xx > INT16_MAX) {
            xx = INT16_MAX;
        }
        if (xy < INT16_MIN) {
            xy = INT16_MIN;
        } else if (xy > INT16_MAX) {
            xy = INT16_MAX;
        }
        if (xx != view->xwayland_surface->x || xy != view->xwayland_surface->y) {
            wlr_xwayland_surface_configure(view->xwayland_surface,
                                           (int16_t)xx, (int16_t)xy,
                                           view->xwayland_surface->width,
                                           view->xwayland_surface->height);
            woodland_xwayland_flush(view->server);
        }
    }
}

/*
 * 输出布局 / 缩放变了：重算 X 屏幕并告诉 Xwayland，再把窗口摆回对应位置。
 * 逻辑尺寸在这一刻是真值（用户眼里的窗口大小没变），X 尺寸才该跟着变，
 * 所以受管理视图用当前显示尺寸（上一次缩放后的逻辑尺寸）重新 configure。
 */
void xwl_remap_windows(struct woodland_server *server) {
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->type != WOODLAND_VIEW_XWAYLAND || !view->xwayland_surface ||
            !view->scene_surface || !view->scene_surface->buffer ||
            !view->scene_surface->surface) {
            continue;
        }
        int width = view->scene_surface->buffer->dst_width;
        int height = view->scene_surface->buffer->dst_height;
        if (width <= 0 || height <= 0) {
            continue;
        }
        int old_x_w = view->scene_surface->surface->current.width;
        int old_x_h = view->scene_surface->surface->current.height;
        woodland_view_request_size(view, width, height);
        struct woodland_xwl_region region;
        if (!woodland_view_is_fullscreen(view) && old_x_w > 0 && old_x_h > 0 &&
            woodland_xwl_view_region(view, &region)) {
            int target_x_w = woodland_xwl_to_x_width(&region, width);
            int target_x_h = woodland_xwl_to_x_height(&region, height);
            if (target_x_w > 0 && target_x_h > 0 &&
                (old_x_w != target_x_w || old_x_h != target_x_h)) {
                view->xwl_scale_pending = true;
                view->xwl_scale_old_x_w = old_x_w;
                view->xwl_scale_old_x_h = old_x_h;
                view->xwl_scale_hold_dst_w = width;
                view->xwl_scale_hold_dst_h = height;
            }
        }
    }
    woodland_xwayland_flush(server);
}
