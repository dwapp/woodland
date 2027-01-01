// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xwayland managed 顶层窗口状态机：把 wlr_xwayland_surface 封装成
 * woodland_view，走与 xdg 相同的 SSD 装饰 / 放置 / 聚焦 / 最大化 / 贴边
 * 吸附逻辑。
 *
 * 时序（与 labwc 一致）：new_surface → map_request（拿得到尺寸，可放置并
 * configure）→ associate（wlr_surface 可用，挂 surface 事件）→ map（真正上屏）。
 * 实际由 xwayland.c 的 xwl_new_surface 分发进来。
 */
#include "util/listener.h"
#include <stdint.h>
#include <stdlib.h>

#include <wlr/util/log.h>
#include <wlr/xwayland.h>

#include "capture.h"
#include "effect.h"
#include "focus.h"
#include "layout.h"
#include "placement.h"
#include "rule_apply.h"
#include "ssd.h"
#include "trace.h"
#include "cursor.h"
#include "output.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"
#include "workspace.h"
#include "xwayland.h"
#include "xwayland_scale.h"
#include "xwayland_internal.h"

bool woodland_xwayland_initial_position_hint(const struct wlr_xwayland_surface *xsurface,
                                            int16_t *x, int16_t *y) {
    if (!xsurface || !xsurface->size_hints) {
        return false;
    }
    if (!(xsurface->size_hints->flags & (XCB_ICCCM_SIZE_HINT_US_POSITION | XCB_ICCCM_SIZE_HINT_P_POSITION))) {
        return false;
    }
    if (x) *x = xsurface->x;
    if (y) *y = xsurface->y;
    return true;
}

/* ==================== managed 顶层窗口 ==================== */

/*
 * 确定初始正常位置并标记 placed（在 EWMH 全屏/最大化之前执行，确保
 * restore 几何保存的是实际正常位置、且模式切换按正确输出选屏）。
 */
static void xwl_place_initial(struct woodland_view *view) {
    if (view->placed) {
        return;
    }
    int16_t x, y;
    if (woodland_xwayland_initial_position_hint(view->xwayland_surface, &x, &y)) {
        int lx = x, ly = y;
        struct wlr_box content = {0};
        bool mapped = xwl_has_map(view->server);
        if (mapped) {
            /* 位置提示是 X 坐标：用提示点所在输出的 region 同时换算位置和尺寸，
             * 避免 unplaced 状态下 content_box() 用光标/父窗输出的缩放算错外框。 */
            struct woodland_xwl_region region;
            woodland_xwl_map_region_at_x(&view->server->xwl_map, x, y, &region);
            lx = woodland_xwl_to_layout_x(&region, x);
            ly = woodland_xwl_to_layout_y(&region, y);
            if (view->xwayland_surface &&
                view->xwayland_surface->width > 0 &&
                view->xwayland_surface->height > 0) {
                content.width = woodland_xwl_to_layout_width(
                    &region, view->xwayland_surface->width);
                content.height = woodland_xwl_to_layout_height(
                    &region, view->xwayland_surface->height);
            } else {
                woodland_view_content_box(view, &content);
            }
        } else {
            woodland_view_content_box(view, &content);
        }
        struct woodland_ssd_margins m = {0};
        woodland_ssd_get_margins(view, &m);
        struct wlr_box outer = {
            .x = lx - m.left,
            .y = ly - m.top,
            .width = content.width + m.left + m.right,
            .height = content.height + m.top + m.bottom,
        };
        struct wlr_box area = {0};
        woodland_workarea_at(view->server, lx, ly, &area);
        if (area.width > 0 && area.height > 0) {
            woodland_box_constrain(&outer, &area);
        }
        wlr_scene_node_set_position(&view->scene_tree->node,
                                    outer.x + m.left, outer.y + m.top);
        woodland_view_mark_placed(view);
        woodland_view_update_outputs(view);
    } else {
        woodland_view_place_initial(view);
        woodland_view_mark_placed(view);
    }
}

static void xwl_map_request(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, map_request);
    /* 首次映射的属性（size_hints/decorations/transient/state/class）要到
     * xwl_associate() 才由 wlroots 读完；此处仅在已放置窗口重新映射时补发 configure。 */
    if (view->placed && woodland_view_is_floating(view)) {
        struct wlr_box content;
        woodland_view_content_box(view, &content);
        woodland_view_request_size(view, content.width, content.height);
    }
    (void)data;
}

static void xwl_map(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, map);
    if (view->mapped) {
        return;
    }
    bool take_focus = view->focused_before_map;
    view->focused_before_map = false;
    woodland_view_map(view);
    if (take_focus) {
        struct woodland_server *server = view->server;
        struct wlr_surface *surface = woodland_view_surface(view);
        if (server && server->seat && surface && server->focused_view == view) {
            if (server->seat->keyboard_state.focused_surface != surface) {
                woodland_seat_focus_surface(server, surface);
            }
        }
    }
    (void)data;
}

static void xwl_unmap(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, unmap);
    view->xwl_scale_pending = false;
    woodland_view_unmap(view);
    (void)data;
}

static void xwl_commit(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, commit);
    /* 注册在 wlr_scene_surface 的 commit 监听之后：它刚把显示尺寸重置成像素尺寸 */
    xwl_rescale_view(view);
    woodland_capture_view_sync_xwayland(view);
    woodland_view_sync_visuals(view);
    (void)data;
}
static void xwl_update_deco(struct woodland_view *view);


static void xwl_associate(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, associate);
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    if (!xsurface || !xsurface->surface) {
        return;
    }

    if (!view->scene_surface) {
        view->scene_surface = wlr_scene_surface_create(view->scene_tree,
                                                       xsurface->surface);
        woodland_xwayland_view_update_scale_filter(view);
    }

    woodland_listener_connect(&view->map, &xsurface->surface->events.map,
                          xwl_map, "xwayland.map");
    woodland_listener_connect(&view->unmap, &xsurface->surface->events.unmap,
                          xwl_unmap, "xwayland.unmap");
    woodland_listener_connect(&view->commit, &xsurface->surface->events.commit,
                          xwl_commit, "xwayland.commit");

    /*
     * wlroots 在 emit associate 之前才读完窗口属性：先同步元数据、父子关系、
     * 装饰策略与规则策略，再处理 EWMH 初始全屏/最大化与首次放置/configure
     * （同时也覆盖 unmanaged -> managed 切换这类没有经过 map_request 的路径）。
     */
    if (xsurface->title && !view->title) {
        woodland_view_set_title(view, xsurface->title);
    }
    if (!view->app_id && (xsurface->instance || xsurface->class)) {
        woodland_view_set_app_id(view, xsurface->instance ? xsurface->instance
                                                          : xsurface->class);
    }
    if (!view->parent && xsurface->parent && xsurface->parent->data) {
        woodland_view_set_parent(view, xsurface->parent->data);
    }
    xwl_update_deco(view);
    woodland_view_rules_reeval(view);
    xwl_place_initial(view);

    if (xsurface->fullscreen) {
        woodland_view_set_fullscreen(view, true, NULL);
    } else if (xsurface->maximized_horz || xsurface->maximized_vert) {
        woodland_view_set_maximized(view, true);
    }

    if (woodland_view_is_floating(view)) {
        struct wlr_box content;
        woodland_view_content_box(view, &content);
        woodland_view_request_size(view, content.width, content.height);
    }

    /* 若 surface 挂接监听器前已由 wlroots 完成 map，补调 xwl_map 确保视图上屏 */
    if (xsurface->surface->mapped) {
        xwl_map(&view->map, NULL);
    }

    (void)data;
}

static void xwl_dissociate(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, dissociate);
    view->xwl_scale_pending = false;
    /* surface 正在销毁或解绑：先拆掉引用旧 wlr_surface 的捕获场景与源 */
    woodland_capture_view_finish(view);
    /* surface 正在销毁或解绑：先摘监听（幂等保护） */
    if (view->scene_surface) {
        wl_list_remove(&view->map.link);
        wl_list_remove(&view->unmap.link);
        wl_list_remove(&view->commit.link);
        view->scene_surface = NULL;
    }
    if (view->mapped) {
        woodland_view_unmap(view);
    }
    (void)data;
}

static void xwl_update_deco(struct woodland_view *view) {
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    if (!xsurface) {
        return;
    }
    bool borderless =
        xsurface->decorations != WLR_XWAYLAND_SURFACE_DECORATIONS_ALL;
    if (borderless == view->deco_csd) {
        return;
    }

    struct woodland_ssd_margins old_m, new_m;
    woodland_ssd_get_margins(view, &old_m);

    view->deco_csd = borderless;
    if (!view->placed && !view->mapped) {
        return;
    }
    if (view->mapped) {
        /*
         * 建/拆交给 sync_layout_decoration：平铺成员即使 X 侧声明要装饰也不画
         * （margins 两边都是 0，下面的位置补偿自然为 0）。
         */
        woodland_view_sync_layout_decoration(view);
    }

    woodland_ssd_get_margins(view, &new_m);

    /* 外框左上角不动：平移内容原点补偿边距变化 */
    wlr_scene_node_set_position(&view->scene_tree->node,
                                view->scene_tree->node.x + (old_m.left - new_m.left),
                                view->scene_tree->node.y + (old_m.top - new_m.top));

    struct wlr_box content;
    woodland_view_content_box(view, &content);
    woodland_view_request_size(view, content.width, content.height);
}

static void xwl_destroy(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, destroy);
    wl_list_remove(&view->associate.link);
    xwl_dissociate(&view->dissociate, NULL);
    wl_list_remove(&view->dissociate.link);
    wl_list_remove(&view->destroy.link);
    wl_list_remove(&view->map_request.link);
    wl_list_remove(&view->request_configure.link);
    wl_list_remove(&view->request_move.link);
    wl_list_remove(&view->request_resize.link);
    wl_list_remove(&view->request_maximize.link);
    wl_list_remove(&view->request_fullscreen.link);
    wl_list_remove(&view->request_minimize.link);
    wl_list_remove(&view->request_activate.link);
    wl_list_remove(&view->request_close.link);
    wl_list_remove(&view->set_title.link);
    wl_list_remove(&view->set_class.link);
    wl_list_remove(&view->set_role.link);
    wl_list_remove(&view->set_parent.link);
    wl_list_remove(&view->set_geometry.link);
    wl_list_remove(&view->set_override_redirect.link);
    wl_list_remove(&view->set_window_type.link);
    wl_list_remove(&view->request_skip_taskbar.link);
    wl_list_remove(&view->set_decorations.link);
    wl_list_remove(&view->focus_in.link);
    wl_list_remove(&view->grab_focus.link);
    if (view->xwayland_surface) {
        view->xwayland_surface->data = NULL;
    }
    woodland_view_destroy(view);
    (void)data;
}

static void xwl_request_configure(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view,
                                                 request_configure);
    struct wlr_xwayland_surface_configure_event *event = data;
    if (!view || !view->xwayland_surface) {
        return;
    }
    struct woodland_xwl_region region;
    bool native = woodland_xwl_view_region(view, &region);

    /*
     * 平铺成员：几何归布局管，客户端的移动/缩放请求一律驳回。
     *
     * 驳回不是"静默丢掉"——X11 客户端等不到 ConfigureNotify 会一直挂着重绘，
     * 所以要把当前几何原样回发一次。xwl_request_move / request_resize 已经在
     * woodland_view_begin_interactive 里挡住了，这里挡的是客户端**直接**改
     * 窗口几何的 ConfigureRequest（XMoveWindow / XResizeWindow）。
     */
    if (woodland_layout_view_is_tiled(view)) {
        if (event->mask & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                           XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT)) {
            int x = view->scene_tree ? view->scene_tree->node.x : 0;
            int y = view->scene_tree ? view->scene_tree->node.y : 0;
            if (native) {
                x = woodland_xwl_to_x(&region, x);
                y = woodland_xwl_to_y(&region, y);
            }
            x = x < INT16_MIN ? INT16_MIN : (x > INT16_MAX ? INT16_MAX : x);
            y = y < INT16_MIN ? INT16_MIN : (y > INT16_MAX ? INT16_MAX : y);
            if (view->xwayland_surface->xwm) {
                wlr_xwayland_surface_configure(view->xwayland_surface, (int16_t)x, (int16_t)y,
                                               view->xwayland_surface->width,
                                               view->xwayland_surface->height);
            }
            woodland_trace_add("layout", view->id, "ignore x11 configure mask=0x%x (tiled)",
                               event->mask);
        }
        return;
    }

    /* 最大化/全屏下由 WM 决定几何；仅当客户端请求了几何时才回发 ConfigureNotify 驳回请求。
     * 例外：全屏游戏切到较低的 RandR 模拟分辨率时允许缩到 <= 输出尺寸，好让
     * Xwayland 通过 wp_viewport 把它拉伸铺满屏幕。 */
    if (view->presentation.mode != WOODLAND_VIEW_MODE_NORMAL) {
        if (event->mask & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                           XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT)) {
            int x = view->scene_tree ? view->scene_tree->node.x : 0;
            int y = view->scene_tree ? view->scene_tree->node.y : 0;
            if (native) {
                x = woodland_xwl_to_x(&region, x);
                y = woodland_xwl_to_y(&region, y);
            }
            if (x < INT16_MIN) {
                x = INT16_MIN;
            } else if (x > INT16_MAX) {
                x = INT16_MAX;
            }
            if (y < INT16_MIN) {
                y = INT16_MIN;
            } else if (y > INT16_MAX) {
                y = INT16_MAX;
            }

            uint16_t cfg_w = view->xwayland_surface->width;
            uint16_t cfg_h = view->xwayland_surface->height;
            if (woodland_view_is_fullscreen(view) &&
                (event->mask & (XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT))) {
                int req_w = (event->mask & XCB_CONFIG_WINDOW_WIDTH)
                                ? event->width
                                : view->xwayland_surface->width;
                int req_h = (event->mask & XCB_CONFIG_WINDOW_HEIGHT)
                                ? event->height
                                : view->xwayland_surface->height;
                int full_w = native && region.x.width > 0
                                 ? region.x.width
                                 : view->xwayland_surface->width;
                int full_h = native && region.x.height > 0
                                 ? region.x.height
                                 : view->xwayland_surface->height;
                if (!native && view->server && view->server->output_layout) {
                    struct woodland_output *wo = woodland_output_for_view(view);
                    if (wo && wo->wlr_output) {
                        struct wlr_box obox = {0};
                        wlr_output_layout_get_box(view->server->output_layout, wo->wlr_output,
                                                  &obox);
                        if (obox.width > 0 && obox.height > 0) {
                            full_w = obox.width;
                            full_h = obox.height;
                        }
                    }
                }
                if (req_w > 0 && req_h > 0 && req_w <= full_w && req_h <= full_h) {
                    cfg_w = (uint16_t)req_w;
                    cfg_h = (uint16_t)req_h;
                }
            }
            if (view->xwayland_surface->xwm) {
                wlr_xwayland_surface_configure(view->xwayland_surface,
                                               (int16_t)x, (int16_t)y,
                                               cfg_w, cfg_h);
            } else {
                view->xwayland_surface->x = (int16_t)x;
                view->xwayland_surface->y = (int16_t)y;
                view->xwayland_surface->width = cfg_w;
                view->xwayland_surface->height = cfg_h;
            }
        }
        return;
    }

    /* 浮动状态：同步客户端的位置请求（native_resolution 下它给的是 X 坐标）。
     * 位置回发按最终 scene_tree 节点与重算后的 region 换算，避免跨缩放边界移动后
     * 用原始 event->x/y 覆盖已同步的 X11 原点；宽高直接按客户端 X 像素透传，
     * 避免分数缩放下 X -> logic -> X 往返产生 ±1px 抖动。 */
    if (view->scene_tree && (event->mask & (XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y))) {
        int x = view->scene_tree->node.x;
        int y = view->scene_tree->node.y;
        if (native) {
            struct woodland_xwl_region at;
            woodland_xwl_map_region_at_x(&view->server->xwl_map,
                (event->mask & XCB_CONFIG_WINDOW_X) ? event->x : woodland_xwl_to_x(&region, x),
                (event->mask & XCB_CONFIG_WINDOW_Y) ? event->y : woodland_xwl_to_y(&region, y),
                &at);
            if (event->mask & XCB_CONFIG_WINDOW_X) {
                x = woodland_xwl_to_layout_x(&at, event->x);
            }
            if (event->mask & XCB_CONFIG_WINDOW_Y) {
                y = woodland_xwl_to_layout_y(&at, event->y);
            }
        } else {
            if (event->mask & XCB_CONFIG_WINDOW_X) {
                x = event->x;
            }
            if (event->mask & XCB_CONFIG_WINDOW_Y) {
                y = event->y;
            }
        }
        wlr_scene_node_set_position(&view->scene_tree->node, (int16_t)x, (int16_t)y);
        woodland_view_mark_placed(view);
        woodland_view_update_outputs(view);
        native = woodland_xwl_view_region(view, &region);
    }

    int xx = view->scene_tree ? view->scene_tree->node.x : 0;
    int xy = view->scene_tree ? view->scene_tree->node.y : 0;
    if (native) {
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
    if (event->mask & (XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT)) {
        view->xwl_scale_pending = false;
    }
    int width = (event->mask & XCB_CONFIG_WINDOW_WIDTH) ? event->width : view->xwayland_surface->width;
    int height = (event->mask & XCB_CONFIG_WINDOW_HEIGHT) ? event->height : view->xwayland_surface->height;
    if (width < 1) {
        width = 1;
    } else if (width > UINT16_MAX) {
        width = UINT16_MAX;
    }
    if (height < 1) {
        height = 1;
    } else if (height > UINT16_MAX) {
        height = UINT16_MAX;
    }
    if (view->xwayland_surface->xwm) {
        wlr_xwayland_surface_configure(view->xwayland_surface,
                                       (int16_t)xx, (int16_t)xy,
                                       (uint16_t)width, (uint16_t)height);
    } else {
        view->xwayland_surface->x = (int16_t)xx;
        view->xwayland_surface->y = (int16_t)xy;
        view->xwayland_surface->width = (uint16_t)width;
        view->xwayland_surface->height = (uint16_t)height;
    }
    if (view->mapped) {
        woodland_view_sync_visuals(view);
    }
}
static void xwl_request_move(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, request_move);
    woodland_view_begin_interactive(view, WOODLAND_CURSOR_MOVE, 0);
    (void)data;
}

static void xwl_request_resize(struct wl_listener *listener, void *data) {
    struct wlr_xwayland_resize_event *event = data;
    struct woodland_view *view = wl_container_of(listener, view, request_resize);
    woodland_view_begin_interactive(view, WOODLAND_CURSOR_RESIZE, event->edges);
}

static void xwl_request_maximize(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view,
                                                 request_maximize);
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    bool want = xsurface->maximized_horz || xsurface->maximized_vert;
    woodland_view_set_maximized(view, want);
    /* wlroots 在触发事件前已改写 _NET_WM_STATE：若模式未变（如仅取消单轴最大化），回刷为真值 */
    bool is_max = woodland_view_is_maximized(view);
    if (xsurface->maximized_horz != is_max || xsurface->maximized_vert != is_max) {
        woodland_view_sync_presentation(view);
    }
    (void)data;
}

static void xwl_request_fullscreen(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view,
                                                 request_fullscreen);
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    woodland_view_set_fullscreen(view, xsurface->fullscreen, NULL);
    if (xsurface->fullscreen != woodland_view_is_fullscreen(view)) {
        woodland_view_sync_presentation(view);
    }
    (void)data;
}

static void xwl_request_minimize(struct wl_listener *listener, void *data) {
    struct wlr_xwayland_minimize_event *event = data;
    struct woodland_view *view = wl_container_of(listener, view,
                                                 request_minimize);
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    woodland_view_set_minimized(view, event->minimize);
    /* 与 maximize / fullscreen 对称：WM_CHANGE_STATE 路径（xwm.c 的
     * xwm_handle_wm_change_state）不会先改写 surface->minimized，若合成器
     * 判定后状态与 X11 侧不一致就回刷为真值，避免自检的 xwl 不变量变红后无自愈路径。 */
    if (xsurface && xsurface->minimized != woodland_view_is_minimized(view)) {
        woodland_view_sync_presentation(view);
    }
}

static void xwl_request_activate(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view,
                                                 request_activate);
    if (woodland_view_is_minimized(view)) {
        woodland_view_set_minimized(view, false);
    }
    woodland_focus_view(view, true);
    (void)data;
}

static void xwl_request_close(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, request_close);
    woodland_view_close(view);
    (void)data;
}

static void xwl_set_title(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, set_title);
    woodland_view_set_title(view, view->xwayland_surface->title);
    (void)data;
}

static void xwl_set_class(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, set_class);
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    /* X11 的 app_id 近似取 WM_CLASS 的 instance（对齐 labwc 的 app_id 语义） */
    const char *app_id = xsurface->instance ? xsurface->instance
                                            : xsurface->class;
    woodland_view_set_app_id(view, app_id);
    /*
     * WM_CLASS 常常晚于 map 到达（X11 客户端先 MapWindow 再设属性，或者
     * xcb 的 flush 顺序如此），而规则在 map 时已经按"class 还是空"求过值。
     * 不在这里重求值，所有 x11_class / x11_instance 条件就永远不生效。
     *
     * 走统一入口：未映射只更新 policy；已映射才 apply，并收敛焦点与布局
     * （与 tag 变化同一条路径，行为一致）。
     */
    woodland_view_rules_reeval(view);
    (void)data;
}

/*
 * WM_WINDOW_ROLE 常常晚于 map 到达，与 WM_CLASS 同理（见 xwl_set_class）。
 * 这里不更新任何 view 字段——role 本身就在 xsurface->role 上，
 * woodland_rule_info_from_view() 直接读；只需要触发重求值。
 */
static void xwl_set_role(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, set_role);
    woodland_view_rules_reeval(view);
    (void)data;
}

static void xwl_set_parent(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, set_parent);
    struct wlr_xwayland_surface *parent = view->xwayland_surface->parent;
    woodland_view_set_parent(view, parent ? parent->data : NULL);
    (void)data;
}

static void xwl_set_geometry(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, set_geometry);
    /* 位置由 WM 决定；尺寸变化后同步 SSD（客户端自己 resize 的情况） */
    xwl_rescale_view(view);
    if (view->mapped) {
        woodland_ssd_update(view);
    }
    (void)data;
}
static void xwl_set_override_redirect(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, set_override_redirect);
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    (void)data;
    if (!xsurface || !xsurface->override_redirect) {
        return;
    }
    struct woodland_server *server = view->server;
    bool mapped = xsurface->surface && xsurface->surface->mapped;
    if (mapped) {
        woodland_view_unmap(view);
    }
    /*
     * surface 还活着，之后不会再有 dissociate 事件：手动摘掉挂在 wlr_surface
     * 上的 map/unmap/commit，否则 free(view) 之后它们仍会被回调（UAF）。
     */
    xwl_dissociate(&view->dissociate, NULL);
    xwl_destroy(&view->destroy, xsurface);
    /* 转为 override-redirect 前清掉残留的 EWMH 最大化/全屏状态 */
    if (xsurface->xwm) {
        if (xsurface->maximized_horz || xsurface->maximized_vert) {
            wlr_xwayland_surface_set_maximized(xsurface, false, false);
        }
        if (xsurface->fullscreen) {
            wlr_xwayland_surface_set_fullscreen(xsurface, false);
        }
    }
    xwl_new_unmanaged(server, xsurface);
}

static void xwl_set_window_type(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, set_window_type);
    (void)data;
    xwl_update_deco(view);
    woodland_view_update_taskbar_presence(view);
}

static void xwl_set_decorations(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, set_decorations);
    (void)data;
    xwl_update_deco(view);
}

static void xwl_request_skip_taskbar(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, request_skip_taskbar);
    struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
    (void)data;
    if (!xsurface) {
        return;
    }
    woodland_view_update_taskbar_presence(view);
}

static void xwl_focus_in(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, focus_in);
    (void)data;
    struct wlr_surface *surface = woodland_view_surface(view);
    if (!surface) {
        view->focused_before_map = true;
        return;
    }
    struct woodland_server *server = view->server;
    if (!server || !server->seat) {
        return;
    }

    /* 后台工作区的 X11 窗口不得借 SetInputFocus 抢切当前工作区 */
    if (view->workspace && !woodland_workspace_is_active(view->workspace)) {
        return;
    }

    /* 先走完整聚焦链记账（工作区 / 模态重定向 / activated / trace） */
    woodland_focus_view(view, false);
    if (server->focused_view != view) {
        return; /* 被拒绝：模态重定向拦截、不可聚焦 */
    }

    /* GLOBAL 输入模型客户端自己 SetInputFocus 上来，在此认账并更新键盘表面 */
    if (server->seat->keyboard_state.focused_surface != surface) {
        woodland_seat_focus_surface(server, surface);
        woodland_pointer_constraint_update(server);
    }
}

static void xwl_grab_focus(struct wl_listener *listener, void *data) {
    struct woodland_view *view = wl_container_of(listener, view, grab_focus);
    (void)data;
    struct wlr_surface *surface = woodland_view_surface(view);
    if (!surface) {
        return;
    }
    struct woodland_server *server = view->server;
    if (!server || !server->seat) {
        return;
    }
    if (view->workspace && !woodland_workspace_is_active(view->workspace)) {
        return;
    }

    woodland_focus_view(view, false);
    if (server->focused_view != view) {
        return;
    }
    if (server->seat->keyboard_state.focused_surface != surface) {
        woodland_seat_focus_surface(server, surface);
        woodland_pointer_constraint_update(server);
    }
}

void xwl_new_view(struct woodland_server *server,
                         struct wlr_xwayland_surface *xsurface) {
    struct woodland_view *view = calloc(1, sizeof(*view));
    if (!view) {
        wlr_log(WLR_ERROR, "failed to allocate woodland_view");
        return;
    }
    view->server = server;
    view->id = ++server->next_view_id;
    view->type = WOODLAND_VIEW_XWAYLAND;
    view->xwayland_surface = xsurface;
    wl_list_init(&view->popups);
    view->root_tree = wlr_scene_tree_create(&server->scene->tree);
    view->scene_tree = view->root_tree ? wlr_scene_tree_create(view->root_tree) : NULL;
    if (!view->scene_tree) {
        if (view->root_tree) {
            wlr_scene_node_destroy(&view->root_tree->node);
        }
        wlr_log(WLR_ERROR, "failed to create scene tree for X11 view");
        free(view);
        return;
    }
    view->scene_tree->node.data = view;
    view->root_tree->node.data = view;
    xsurface->data = view;

    woodland_listener_connect(&view->associate, &xsurface->events.associate,
                          xwl_associate, "xwayland.associate");
    woodland_listener_connect(&view->dissociate, &xsurface->events.dissociate,
                          xwl_dissociate, "xwayland.dissociate");
    woodland_listener_connect(&view->destroy, &xsurface->events.destroy,
                          xwl_destroy, "xwayland.destroy");

    woodland_listener_connect(&view->map_request, &xsurface->events.map_request,
                          xwl_map_request, "xwayland.map_request");
    woodland_listener_connect(&view->request_configure, &xsurface->events.request_configure,
                          xwl_request_configure, "xwayland.request_configure");
    woodland_listener_connect(&view->request_move, &xsurface->events.request_move,
                          xwl_request_move, "xwayland.request_move");
    woodland_listener_connect(&view->request_resize, &xsurface->events.request_resize,
                          xwl_request_resize, "xwayland.request_resize");
    woodland_listener_connect(&view->request_maximize, &xsurface->events.request_maximize,
                          xwl_request_maximize, "xwayland.request_maximize");
    woodland_listener_connect(&view->request_fullscreen, &xsurface->events.request_fullscreen,
                          xwl_request_fullscreen, "xwayland.request_fullscreen");
    woodland_listener_connect(&view->request_minimize, &xsurface->events.request_minimize,
                          xwl_request_minimize, "xwayland.request_minimize");
    woodland_listener_connect(&view->request_activate, &xsurface->events.request_activate,
                          xwl_request_activate, "xwayland.request_activate");
    woodland_listener_connect(&view->request_close, &xsurface->events.request_close,
                          xwl_request_close, "xwayland.request_close");
    woodland_listener_connect(&view->set_title, &xsurface->events.set_title,
                          xwl_set_title, "xwayland.set_title");
    woodland_listener_connect(&view->set_class, &xsurface->events.set_class,
                          xwl_set_class, "xwayland.set_class");
    woodland_listener_connect(&view->set_role, &xsurface->events.set_role,
                          xwl_set_role, "xwayland.set_role");
    woodland_listener_connect(&view->set_parent, &xsurface->events.set_parent,
                          xwl_set_parent, "xwayland.set_parent");
    woodland_listener_connect(&view->set_geometry, &xsurface->events.set_geometry,
                          xwl_set_geometry, "xwayland.set_geometry");
    woodland_listener_connect(&view->set_override_redirect, &xsurface->events.set_override_redirect,
                          xwl_set_override_redirect, "xwayland.set_override_redirect");
    woodland_listener_connect(&view->set_window_type, &xsurface->events.set_window_type,
                          xwl_set_window_type, "xwayland.set_window_type");
    woodland_listener_connect(&view->request_skip_taskbar, &xsurface->events.request_skip_taskbar,
                          xwl_request_skip_taskbar, "xwayland.request_skip_taskbar");
    woodland_listener_connect(&view->set_decorations, &xsurface->events.set_decorations,
                          xwl_set_decorations, "xwayland.set_decorations");
    woodland_listener_connect(&view->focus_in, &xsurface->events.focus_in,
                          xwl_focus_in, "xwayland.focus_in");
    woodland_listener_connect(&view->grab_focus, &xsurface->events.grab_focus,
                          xwl_grab_focus, "xwayland.grab_focus");

    woodland_view_set_title(view, xsurface->title);
    woodland_view_set_app_id(view, xsurface->instance
                                      ? xsurface->instance : xsurface->class);

    if (xsurface->surface) {
        xwl_associate(&view->associate, NULL);
    }
}
