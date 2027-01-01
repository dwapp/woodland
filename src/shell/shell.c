// SPDX-License-Identifier: GPL-2.0-only
/*
 * shell 主文件：xdg toplevel 的生命周期、popup、装饰协商，以及双后端
 * （xdg / X11）访问器。
 *
 * 这里只回答"视图什么时候出现、什么时候消失、内容怎么跟客户端对齐"。
 * 窗口状态（最大化/全屏/标题）、交互拖动、光标事件都不在这里：
 *
 *   toplevel_state.c  状态标志与 foreign-toplevel 同步
 *   interactive.c     move/resize 与贴边铺满
 *   cursor.c          光标事件分发与 SSD 按钮状态
 *   focus.c           焦点计算与切换
 *   placement.c       放置与最大化/全屏几何
 *   selfcheck.c       不变量断言
 *
 * 分工的边界是"谁拥有状态、谁只读它"，不是按行数切。
 */
#include "util/listener.h"
#include "util/surface.h"
#include <stdlib.h>

#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_pointer.h>
#include "scene.h"
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/util/log.h>

#include "config.h"
#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "capture.h"
#include "cursor.h"
#include "effect.h"
#include "focus.h"
#include "layer.h"
#include "output.h"
#include "placement.h"
#include "rule_apply.h"
#include "selfcheck.h"
#include "session_lock.h"
#include "shell_internal.h"
#include "show_desktop.h"
#include "ssd.h"
#include "trace.h"
#include "view.h"
#include "shell.h"
#include "popup.h"
#include "view_fade.h"
#include "woodland.h"
#include "layout.h"
#include "woodland_config.h"
#include "multitask_view.h"
#include "window_menu.h"
#include "window_switcher.h"
#include "workspace.h"

#define WOODLAND_XDG_SHELL_VERSION 7
#define WOODLAND_XDG_WM_CAPABILITIES                                                               \
    (WLR_XDG_TOPLEVEL_WM_CAPABILITIES_WINDOW_MENU | WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MAXIMIZE |    \
     WLR_XDG_TOPLEVEL_WM_CAPABILITIES_FULLSCREEN | WLR_XDG_TOPLEVEL_WM_CAPABILITIES_MINIMIZE)

/* ==================== 双后端访问器 ==================== */

struct wlr_surface *woodland_view_surface(const struct woodland_view *view)
{
    if (!view) {
        return NULL;
    }
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
        return xsurface ? xsurface->surface : NULL;
    }
#endif
    return view->xdg_toplevel ? view->xdg_toplevel->base->surface : NULL;
}

void woodland_view_content_box(const struct woodland_view *view, struct wlr_box *box)
{
    *box = (struct wlr_box){0};
    if (!view) {
        return;
    }
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        /* X11 窗口的 surface 就是窗口本身，几何原点恒为 0,0；
         * 全屏且使用了 RandR 低分辨率模式时，Xwayland 会用 wp_viewport 把
         * surface 拉伸到屏幕尺寸，取 surface->current 才是有效外框。 */
        struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
        if (xsurface) {
            if (woodland_view_is_fullscreen(view) && xsurface->surface &&
                xsurface->surface->current.width > 0 &&
                xsurface->surface->current.height > 0) {
                box->width = xsurface->surface->current.width;
                box->height = xsurface->surface->current.height;
            } else {
                box->width = xsurface->width;
                box->height = xsurface->height;
            }
            /* native_resolution：X 尺寸是物理像素，布局里用的是逻辑尺寸 */
            struct woodland_xwl_region region;
            if (woodland_xwl_view_region((struct woodland_view *)view, &region)) {
                box->width = woodland_xwl_to_layout_width(&region, box->width);
                box->height = woodland_xwl_to_layout_height(&region, box->height);
            }
        }
        return;
    }
#endif
    /* xdg_toplevel 可能为空：X11 分支走到这里说明 type 标错了，
     * 而单测里也常拿 {0} 的假 view 调这个接口 */
    if (!view->xdg_toplevel) {
        return;
    }
    *box = view->xdg_toplevel->base->geometry;
}

void woodland_view_request_size(struct woodland_view *view, int width, int height)
{
    if (!view) {
        return;
    }
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
        if (!xsurface) {
            return;
        }
        view->xwl_scale_pending = false;
        /* X11 没有"尺寸由客户端决定"的语义，必须给出具体值。
         * 位置用布局坐标直接当 root 坐标发出去：单输出（布局原点 0,0）下等价，
         * 多输出时 X11 客户端看到的是同一坐标系，暂不做输出内部偏移换算。 */
        if (width < 1) {
            width = 1;
        }
        if (height < 1) {
            height = 1;
        }
        int x = view->scene_tree ? view->scene_tree->node.x : 0;
        int y = view->scene_tree ? view->scene_tree->node.y : 0;
        /* native_resolution：逻辑位置 / 尺寸换成 X 像素再发出去 */
        struct woodland_xwl_region region;
        if (woodland_xwl_view_region(view, &region)) {
            x = woodland_xwl_to_x(&region, x);
            y = woodland_xwl_to_y(&region, y);
            width = woodland_xwl_to_x_width(&region, width);
            height = woodland_xwl_to_x_height(&region, height);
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
        if (xsurface->xwm) {
            wlr_xwayland_surface_configure(xsurface, (int16_t)x, (int16_t)y,
                                           (uint16_t)width, (uint16_t)height);
        } else {
            xsurface->x = (int16_t)x;
            xsurface->y = (int16_t)y;
            xsurface->width = (uint16_t)width;
            xsurface->height = (uint16_t)height;
        }
        return;
    }
#endif
    if (view->xdg_toplevel && view->xdg_toplevel->base) {
        int req_w = width < 0 ? 0 : width;
        int req_h = height < 0 ? 0 : height;
        /* initialized 与 shell_view_schedule_configure() 同款守卫：
         * wlr_xdg_toplevel_set_size() 会走到 wlr_xdg_surface_schedule_configure()，
         * 那里有 assert(surface->initialized)。未 initialized 时只能直写 scheduled。 */
        if (view->xdg_toplevel->base->client && view->xdg_toplevel->base->initialized) {
            wlr_xdg_toplevel_set_size(view->xdg_toplevel, req_w, req_h);
        } else {
            view->xdg_toplevel->scheduled.width = (uint32_t)req_w;
            view->xdg_toplevel->scheduled.height = (uint32_t)req_h;
        }
    }
}

void woodland_view_close(struct woodland_view *view)
{
    if (!view) {
        return;
    }
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        if (view->xwayland_surface && view->xwayland_surface->xwm) {
            wlr_xwayland_surface_close(view->xwayland_surface);
        }
        return;
    }
#endif
    wlr_xdg_toplevel_send_close(view->xdg_toplevel);
}

struct woodland_view *woodland_view_from_surface(struct wlr_surface *surface)
{
    if (!surface) {
        return NULL;
    }
    struct wlr_surface *root = woodland_surface_get_root_surface(surface);
    struct wlr_xdg_surface *xdg_surface = wlr_xdg_surface_try_from_wlr_surface(root);
    while (xdg_surface && xdg_surface->role == WLR_XDG_SURFACE_ROLE_POPUP && xdg_surface->popup) {
        if (!xdg_surface->popup->parent) {
            break;
        }
        root = woodland_surface_get_root_surface(xdg_surface->popup->parent);
        xdg_surface = wlr_xdg_surface_try_from_wlr_surface(root);
    }
    if (xdg_surface && xdg_surface->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL && xdg_surface->toplevel) {
        struct wlr_scene_tree *tree = xdg_surface->data;
        return tree ? tree->node.data : NULL;
    }
#if WOODLAND_HAVE_XWAYLAND
    struct wlr_xwayland_surface *xsurface = wlr_xwayland_surface_try_from_wlr_surface(root);
    return xsurface ? xsurface->data : NULL;
#else
    return NULL;
#endif
}

/* ==================== view 聚焦与命中 ==================== */

struct woodland_view *woodland_view_at(struct woodland_server *server, double lx, double ly,
                                       struct wlr_surface **surface, double *sx, double *sy)
{
    struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
    if (node == NULL || node->type != WLR_SCENE_NODE_BUFFER) {
        return NULL;
    }
    struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
    struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);
    if (!scene_surface) {
        return NULL;
    }
    *surface = scene_surface->surface;
    return woodland_view_from_surface(scene_surface->surface);
}

/* ==================== toplevel 视图事件 ==================== */

/*
 * 窗口将要落在哪个工作区：map 之后用已定的归属，map 之前按光标所在输出猜
 * （与 woodland_view_map 的落位规则同源）。装饰协商在 initial commit 就要给
 * 出模式，那时 map 还没发生，不能只信 view->workspace。
 */
struct woodland_workspace *shell_view_target_workspace(const struct woodland_view *view)
{
    if (view->workspace) {
        return view->workspace;
    }
    struct woodland_server *server = view->server;
    if (!server) {
        return NULL;
    }
    struct woodland_output *output = NULL;
    if (server->cursor) {
        output = woodland_output_at(server, server->cursor->x, server->cursor->y);
    }
    if (!output) {
        output = woodland_output_first(server);
    }
    struct woodland_workspace *ws = woodland_workspace_active_for_output(server, output);
    return ws ? ws : server->active_workspace;
}

/*
 * 平铺布局下的装饰策略：**协议上按 SSD 协商，合成器自己一像素都不画**。
 *
 * 两件事必须同时成立，缺一个都不对：
 *   - 回 SERVER_SIDE：客户端据此撤掉自绘标题栏。平铺窗口的标题栏只会白占
 *     布局给的格子，而且 GTK/Qt 的 CSD 还会自己改窗口最小尺寸，和布局打架。
 *   - 不建 SSD、margins 归零：装饰位留着就是"协议说服务端画、实际没人画"，
 *     外框到内容框的换算却仍然减掉标题栏高度，窗口会缩在格子中间偏下。
 *
 * 用 would_tile 而不是 is_tiled：协商发生在 initial commit（早于 map、成员表
 * 里还没有它），只看成员表会把平铺窗口误判成浮动，回一个 CLIENT_SIDE。
 */
static bool view_is_tiling(const struct woodland_view *view)
{
    if (woodland_layout_view_is_tiled(view)) {
        return true;
    }
    if (view->mapped) {
        return false; /* 已 map 却不成员表：真的不归布局管 */
    }
    return woodland_layout_view_would_tile(view, shell_view_target_workspace(view));
}

/* 该窗口现在该不该有服务端装饰 */
static bool view_wants_ssd(const struct woodland_view *view)
{
    if (!view || woodland_view_uses_csd(view)) {
        return false;
    }
    /*
     * tag 特判窗口不带装饰：贴边遮罩/候选面板/覆盖层是壳体的一部分，
     * 画一条标题栏会把它们自己的布局挤歪，也让"按 tag 抬层级"这件事
     * 在视觉上不成立。
     */
    if (view->tag_kind != WOODLAND_VIEW_TAG_NONE) {
        return false;
    }
    /*
     * 规则与客户端请求的仲裁收口在 woodland_view_uses_csd()，不改写 deco_csd。
     * decoration = none 仍然要 SSD 对象：窗口四周的 resize 抓取区挂在它的命中测试上。
     * 可见部件（标题栏、边框）由 ssd.c 折成 0 / 关闭，协商仍回 SERVER_SIDE，
     * 让客户端也不画自己的装饰。
     */
    if (woodland_layout_view_is_tiled(view)) {
        return false;
    }
    return !(view->server && view->server->config && !view->server->config->ssd.enabled);
}

/*
 * 服务端最终采用的装饰模式。
 *
 * 只看策略位（deco_csd 与 policy.decoration，见 woodland_view_uses_csd()），
 * **不能**看 view->ssd 是否存在：SSD 对象在 map 时才创建，而 zxdg 协商发生在
 * initial commit（早于 map），那时 ssd 必为 NULL，拿它判断会给"请求 server-side"
 * 的客户端回一个 client-side configure，客户端于是自己再画一条标题栏 ——
 * 叠加我们的 SSD 就是双标题栏（foot 即此例）。
 *
 * 平铺窗口是例外：策略位是 CSD 也回 SERVER_SIDE（见 view_is_tiling）。
 */
static enum wlr_xdg_toplevel_decoration_v1_mode
view_decoration_mode(const struct woodland_view *view)
{
    if (view_is_tiling(view)) {
        return WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
    }
    return woodland_view_uses_csd(view) ? WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE
                                        : WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE;
}

enum wlr_xdg_toplevel_decoration_v1_mode
woodland_view_decoration_mode(const struct woodland_view *view)
{
    return view_decoration_mode(view);
}

void woodland_view_sync_layout_decoration(struct woodland_view *view)
{
    if (!view || view->destroying) {
        return;
    }
    bool want_ssd = view->mapped && view_wants_ssd(view);
    if (want_ssd && !view->ssd) {
        woodland_ssd_create(view);
    } else if (!want_ssd && view->ssd) {
        woodland_ssd_destroy(view);
    }
    /*
     * 重新协商：进出平铺都要通知客户端换模式。scheduled_mode 相同就不重复
     * schedule configure —— 每次 arrange 都走这里，无谓的 configure 会让
     * 客户端反复重绘。
     */
    if (view->deco && view->xdg_toplevel && view->xdg_toplevel->base &&
        view->xdg_toplevel->base->initialized) {
        enum wlr_xdg_toplevel_decoration_v1_mode want = view_decoration_mode(view);
        if (view->deco->scheduled_mode != want) {
            wlr_xdg_toplevel_decoration_v1_set_mode(view->deco, want);
        }
    }
    if (view->xdg_toplevel && view->xdg_toplevel->base && view->xdg_toplevel->base->initialized) {
        woodland_view_sync_bounds(view);
    }
    woodland_view_sync_visuals(view);
}

void woodland_view_mark_placed(struct woodland_view *view)
{
    if (!view || view->destroying) {
        return;
    }
    view->placed = true;
}

void woodland_view_map(struct woodland_view *view)
{
    if (!view || !view->server || view->mapped || view->destroying) {
        return;
    }
    struct woodland_server *server = view->server;
    view->mapped = true;
    /* 有已映射父视图则继承其工作区；其次保留首次 map 前预设的目标工作区；否则进活动工作区 */
    if (view->parent && view->parent->mapped && view->parent->workspace) {
        view->workspace = view->parent->workspace;
    } else if (!(!view->placed && view->workspace)) {
        /*
         * 新窗口落在光标所在输出的活动工作区；光标不在任何输出上时退回
         * 第一个输出。这样多屏下在副屏打开应用不会跑到主屏的工作区。
         */
        struct woodland_output *output = NULL;
        if (server->cursor) {
            output = woodland_output_at(server, server->cursor->x, server->cursor->y);
        }
        if (!output) {
            output = woodland_output_first(server);
        }
        view->workspace = woodland_workspace_active_for_output(server, output);
        if (!view->workspace) {
            view->workspace = server->active_workspace;
        }
    }
    if (view->scene_tree && view->workspace && view->workspace->tree) {
        wlr_scene_node_reparent(woodland_view_root_node(view), view->workspace->tree);
    }
    wl_list_insert(&server->views, &view->link);
    if (server->hooks.dde_shell && server->hooks.dde_shell->init_view) {
        server->hooks.dde_shell->init_view(view);
    }
    woodland_view_restack(view);
    woodland_trace_add("map", view->id, "ws=%s parent=%u",
                       view->workspace ? view->workspace->name : "-",
                       view->parent ? view->parent->id : 0);
    /*
     * 窗口规则求值必须排在 place_initial 之前：
     *
     * place_initial 会按默认策略摆完并 mark_placed；之后的 arrange 又会按默认
     * 判据重建成员表。规则若晚到，只能"事后纠正"，结果是两套 trace、两次
     * configure，而且用户看到窗口先跳到默认位置再被规则拽走。
     *
     * 这里出错也不影响窗口出现：求值只写 policy（+ 少量状态），真正的几何
     * 由紧随其后的 place_initial / arrange / SSD 创建消费。
     */
    woodland_rule_evaluate_view(view);
    /* 按（可能被规则改过的）tag_kind 把节点搬进专用场景树 */
    woodland_view_sync_special_state(view);
    /* 只在首次 map 放置；remap 保留用户摆好的位置 */
    if (!view->placed) {
        woodland_view_mark_placed(view);
        woodland_view_place_initial(view);
    }
    /*
     * 平铺布局接管几何：place_initial 只管浮动窗口，master/scrolling/monocle
     * 的成员由所在工作区的布局排布。stacking 工作区下这条是 no-op（成员表恒空）。
     *
     * 排在建 SSD **之前**：arrange 会重建成员表并对齐装饰状态，平铺成员在那里
     * 就已经把 SSD 摘掉了；先建后毁是白折腾一轮节点创建。
     */
    if (view->workspace) {
        if (woodland_layout_view_wants_tiling(view, view->workspace)) {
            woodland_layout_remember_natural_size(view);
        }
        woodland_workspace_layout_arrange(view->workspace);
    }
    /* 首次 map 时对齐装饰（未设 layout.ops 的最小夹具不会经过 arrange，这里补调一次） */
    if (!view->workspace || !view->workspace->layout.ops) {
        woodland_view_sync_layout_decoration(view);
    }
    /*
     * 仅当窗口落在活动工作区时才主动聚焦，避免后台工作区预设窗抢切桌面。
     * 多输出下每个绑定输出各有一个活动工作区：光标在副屏打开的窗口，其
     * workspace 是副屏的活动工作区，但通常不等于全局 active_workspace
     * （键盘焦点所在输出的活动工作区）。用组内判定才能让它正常拿到焦点；
     * 聚焦时 woodland_focus_view() 会再把 active_group 切到该输出。
     *
     * 跳过已被规则最小化的窗口：woodland_focus_view() 对最小化窗口的语义是
     * "用户/协议主动要求激活它 → 恢复可见再聚焦"（Alt+Tab、xdg-activation
     * 都靠这条），它不知道、也不该知道"最小化"在这里是上面 woodland_rule_evaluate_view()
     * 刚刚写下的意图。不跳过的话，`effect_minimized = true` 的窗口一 map 就被
     * 这行自动聚焦原地复活，规则形同虚设。
     */
    if (woodland_workspace_is_active(view->workspace) &&
        !woodland_view_is_minimized(view)) {
        woodland_focus_view(view, true);
    }
    /* 若尚未创建 handles 且属于 toplevel，按需初始化任务栏句柄（针对 Xwayland 视图） */
    if (!view->toplevel_handle && woodland_view_wants_foreign_toplevel(view)) {
        woodland_view_init_handles(view);
    }
    /* 将 map 前请求的全屏/最大化/最小化等呈现状态统一投影到各子系统 */
    woodland_view_sync_presentation(view);
    /* 投影之后再起淡入:此时才知道窗口是否真的可见(最小化/后台工作区不淡入) */
    woodland_view_anim_begin_open(view);
    woodland_selfcheck_schedule(server, "map");
    /* 协议层在这里拿"窗口出现了"的第一手通知（foreign-toplevel 类） */
    woodland_signal_emit(&server->view_mapped, view);
}

/*
 * unmap 与 destroy 共用的桌面卸载流程：清交互与悬停指针、失焦当前视图并摘除链表。
 * 返回调用前是否持有合成器焦点，供外层在句柄/SSD 收尾后执行焦点回退。
 */
static bool view_detach_from_desktop(struct woodland_view *view)
{
    struct woodland_server *server = view->server;
    /*
     * 先把窗口从布局里摘掉，再做后面的状态清理：布局成员持有 view 指针，
     * 晚一步摘就会在 arrange 里摸到已经卸载的窗口。
     */
    struct woodland_workspace *old_workspace = view->workspace;
    if (old_workspace) {
        woodland_workspace_layout_remove(old_workspace, view);
    }
    if (view == server->grabbed_view) {
        woodland_cursor_reset_mode(server);
    }
    woodland_window_menu_hide_for_view(view);
    if (view == server->grab_context.view) {
        server->grab_context.active = false;
        server->grab_context.view = NULL;
    }
    /* SSD 即将销毁：清掉指向它的指针状态，避免悬空 */
    if (server->hover_view == view) {
        server->hover_view = NULL;
        server->hover_part = WOODLAND_SSD_NONE;
    }
    if (server->pressed_view == view) {
        server->pressed_view = NULL;
        server->pressed_part = WOODLAND_SSD_NONE;
    }
    if (server->titlebar_click_view == view) {
        server->titlebar_click_view = NULL;
    }
    woodland_session_lock_handle_view_destroy(server, view);
    view->focused_before_map = false;
    shell_view_reset_detached_state(view);
    /* 焦点：先按正常卸载路径复位（改 activated / SSD 激活色 / foreign-toplevel，
     * 并清掉键盘焦点），再摘链表。只把 focused_view 置空会留下"句柄还是
     * 激活态"的残影——没有键盘设备时 focus_current() 反查不到旧视图，
     * 回退时就没人负责把它变暗。摘链表放在后面，回退会自然跳过它。 */
    bool was_focused = (server->focused_view == view);
    if (was_focused) {
        woodland_focus_none(server);
        if (server->focused_view == view) {
            /* 没有 seat 时 focus_none 会提前返回，指针得自己清 */
            server->focused_view = NULL;
        }
    }
    if (view->activated) {
        woodland_view_set_activated(view, false);
    }
    /* 只在确实在链表里时摘除：X11 窗口可能没 map 过就 unmap */
    if (view->mapped) {
        wl_list_remove(&view->link);
        view->mapped = false;
        view->workspace = NULL;
        woodland_view_update_outputs(view);
        woodland_layer_update_top_layer_visibility(server);
    } else {
        view->workspace = NULL;
    }
    /* 从 server->views 摘除且 mapped=false 后再排：sync_members 不会把正在
     * 销毁的窗口重新加回来，剩余成员立刻补上它让出的空间。 */
    if (old_workspace) {
        woodland_workspace_layout_arrange(old_workspace);
    }
    woodland_multitask_view_handle_view_unmap(view);
    return was_focused;
}

void woodland_view_unmap(struct woodland_view *view)
{
    if (!view || !view->server) {
        return;
    }
    struct woodland_server *server = view->server;
    /* 记在函数开头：后面的 focus_none / fallback 也会各写一条，
     * 顺序就是真实的因果顺序（先 unmap，再处理焦点） */
    woodland_trace_add("unmap", view->id, "mapped=%d", view->mapped ? 1 : 0);
    /* 先告诉协议层窗口要消失了：此时 view 还完整，属性都还读得到 */
    woodland_signal_emit(&server->view_unmapped, view);
    /*
     * xdg 的快照在 pre_unmap 里已拍；X11 的场景树 unmap 时仍完整，在这里拍。
     * 必须先于 anim_cancel：cancel 会把几何补间的渲染偏移清零，
     * 快照要从屏幕上此刻看到的位置起步。
     */
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        woodland_view_fade_close_begin(view);
    }
    woodland_view_anim_cancel(view);
    bool was_focused = view_detach_from_desktop(view);
    /* Xwayland 视图在 unmap 时销毁任务栏句柄，避免未映射时残留 */
    if (view->type == WOODLAND_VIEW_XWAYLAND) {
        woodland_view_finish_handles(view);
    }
    /* unmap 时销毁 SSD（避免残留空装饰）；remap 时按 deco_csd 重建 */
    if (view->ssd) {
        woodland_ssd_destroy(view);
    }
    /* remap 时重新经过 initial_commit，清缓存以保证再次下发最新 bounds */
    view->bounds_configured = false;
    view->bounds_w = 0;
    view->bounds_h = 0;
    view->last_committed_geometry = (struct wlr_box){0};
    /* 焦点回退：此时视图已不在链表里，回退不会再选中它 */
    if (was_focused) {
        woodland_focus_fallback(server);
    }
    woodland_selfcheck_schedule(server, "unmap");
}

/* 定义在 popup 段（struct woodland_popup 之后）；视图销毁时先摘除全部
 * 直接子 popup 的链表节点再 free(view) */
static void view_detach_popups(struct woodland_view *view);

void woodland_view_destroy(struct woodland_view *view)
{
    if (!view || view->destroying) {
        return;
    }
    struct woodland_server *server = view->server;
    /* 先标 destroying，阻止 view_unmapped 回调或焦点流转期间任意重入 */
    view->destroying = true;
    woodland_view_anim_cancel(view);
    bool was_focused = false;
    if (server) {
        woodland_trace_add("destroy", view->id, "type=%s mapped=%d",
                           view->type == WOODLAND_VIEW_XWAYLAND ? "x11" : "xdg",
                           view->mapped ? 1 : 0);
        /*
         * 这里也要发一次 view_unmapped：xdg 的销毁路径不经过 woodland_view_unmap，
         * 而客户端随时可能直接 destroy surface。协议层据此发 closed 并收掉句柄；
         * 重复发是幂等的（entry 已经没了就什么都不做）。
         * 顺序很关键——必须在 free(view) 之前，回调里 view 还是完整的。
         */
        woodland_signal_emit(&server->view_unmapped, view);
        was_focused = view_detach_from_desktop(view);
        /* 清理仍指向本视图的 transient 子窗口引用，防止悬空指针；
         * 先快照再修改，避免 set_parent 触发重排/重栈导致遍历期间链表变异。 */
        struct wl_array children;
        wl_array_init(&children);
        struct woodland_view *it;
        wl_list_for_each(it, &server->views, link)
        {
            if (it->parent == view && !it->destroying) {
                struct woodland_view **entry = wl_array_add(&children, sizeof(*entry));
                if (entry) {
                    *entry = it;
                }
            }
        }
        struct woodland_view **child;
        wl_array_for_each(child, &children)
        {
            woodland_view_set_parent(*child, NULL);
        }
        wl_array_release(&children);
    }
    /* foreign-toplevel 与 ext-foreign-toplevel-list 句柄 */
    woodland_view_finish_handles(view);
    /* 按窗口捕获源：源随 scene 节点释放，这里只摘监听 */
    woodland_capture_view_finish(view);
    /* SSD 在 scene 树销毁时级联释放，这里只清指针 */
    if (view->ssd) {
        woodland_ssd_destroy(view);
    }
    if (server && was_focused) {
        woodland_focus_fallback(server);
    }
    /* root_tree 级联销毁 scene_tree（X11）；xdg 的 scene_tree 若尚未随 surface
     * 释放也在这里一并收掉，wlroots 的 scene_xdg_surface 监听节点销毁自行清理 */
    if (view->root_tree) {
        wlr_scene_node_destroy(&view->root_tree->node);
        view->root_tree = NULL;
        view->scene_tree = NULL;
    } else if (view->type == WOODLAND_VIEW_XWAYLAND && view->scene_tree) {
        wlr_scene_node_destroy(&view->scene_tree->node);
        view->scene_tree = NULL;
    }
    if (view->dde_shell.active) {
        view->dde_shell.active = false;
        view->dde_shell.role_notify = NULL;
        view->dde_shell.user_data = NULL;
    }
    if (server) {
        woodland_selfcheck_schedule(server, "destroy");
    }
    /* wlroots 在 toplevel destroy 事件之后才销毁子 popup（reset_xdg_surface），
     * popup 的 destroy 回调会 wl_list_remove 自己的 link；先把全部直接子
     * popup 从 view->popups 摘下并重初始化各自的 link，否则回调会写穿
     * 已 free 的链表头（客户端带菜单断开即触发） */
    view_detach_popups(view);
    woodland_view_icon_finish(&view->icon);
    free(view->title);
    free(view->app_id);
    free(view->tag);
    free(view);
}

static void xdg_toplevel_map(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, map);
    /* 首帧 map 前先提交 pending 图标，避免 SSD 创建时漏掉 set_icon + attach + commit */
    woodland_view_commit_icon(view);
    woodland_view_map(view);
    (void)data;
}

static void xdg_toplevel_unmap(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, unmap);
    woodland_view_unmap(view);
    /* wlroots 在 unmap commit 里会调用 reset_xdg_toplevel() 清空 toplevel->parent
     * 且不发 events.set_parent；同步清空缓存，避免 remap 继承过期父窗口。 */
    woodland_view_set_parent(view, NULL);
    (void)data;
}

static void xdg_toplevel_commit(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, commit);
    struct wlr_xdg_surface *xdg = view->xdg_toplevel->base;
    if (view->deco_pending_reset) {
        view->deco_pending_reset = false;
        if (!view->deco) {
            struct woodland_ssd_margins old_margins = {0};
            struct woodland_output *prev_output = NULL;
            if (view->mapped) {
                woodland_ssd_get_margins(view, &old_margins);
                prev_output = woodland_output_for_view(view);
            }
            view->deco_csd = true;
            woodland_view_sync_layout_decoration(view);
            shell_view_refit_for_margin_change(view, prev_output, &old_margins);
        }
    }
    woodland_view_commit_icon(view);
    if (xdg->initial_commit) {
        /* xdg-shell v5 要求 wm_capabilities 必须在首个 xdg_surface.configure 之前发出 */
        wlr_xdg_toplevel_set_wm_capabilities(view->xdg_toplevel, WOODLAND_XDG_WM_CAPABILITIES);
        woodland_view_sync_bounds(view);
        wlr_xdg_toplevel_set_size(view->xdg_toplevel, 0, 0);
        /* initial commit：此时 surface 已 initialized，可以 set_mode 完成 zxdg 协商 */
        if (view->deco) {
            wlr_xdg_toplevel_decoration_v1_set_mode(view->deco, view_decoration_mode(view));
        }
        if (view->xdg_toplevel->requested.fullscreen) {
            woodland_view_set_fullscreen(view, true,
                                         view->xdg_toplevel->requested.fullscreen_output);
        } else if (view->xdg_toplevel->requested.maximized) {
            woodland_view_set_maximized(view, true);
        }
    }
    /* 内容尺寸/状态变化后同步视觉装饰（SSD / 圆角 / 模糊 / 阴影） */
    woodland_view_sync_visuals(view);
    if (view->capture_tree) {
        woodland_capture_view_sync_clip(view);
    }
    /* wlroots 已在 role_commit 更新 xdg->geometry；几何变化时刷新输出归属以清除过期跨屏成员 */
    if (view->mapped && !wlr_box_equal(&view->last_committed_geometry, &xdg->geometry)) {
        view->last_committed_geometry = xdg->geometry;
        woodland_view_update_outputs(view);
    }
    (void)data;
}

static void xdg_toplevel_pre_unmap(struct wl_listener *listener, void *data)
{
    (void)data;
    struct woodland_view *view = wl_container_of(listener, view, pre_unmap);
    woodland_view_fade_close_begin(view);
}

static void xdg_toplevel_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, destroy);
    wl_list_remove(&view->map.link);
    wl_list_remove(&view->pre_unmap.link);
    wl_list_remove(&view->unmap.link);
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->destroy.link);
    wl_list_remove(&view->request_move.link);
    wl_list_remove(&view->request_resize.link);
    wl_list_remove(&view->request_maximize.link);
    wl_list_remove(&view->request_fullscreen.link);
    wl_list_remove(&view->request_minimize.link);
    wl_list_remove(&view->request_show_window_menu.link);
    wl_list_remove(&view->set_title.link);
    wl_list_remove(&view->set_app_id.link);
    wl_list_remove(&view->set_parent.link);
    /* zxdg_decoration 监听器（协商过才注册） */
    if (view->deco_registered) {
        wl_list_remove(&view->deco_destroy.link);
        wl_list_remove(&view->deco_request_mode.link);
        view->deco_registered = false;
    }
    woodland_view_destroy(view);
    (void)data;
}

/* ==================== new_toplevel ==================== */

static void server_new_xdg_toplevel(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, new_xdg_toplevel);
    struct wlr_xdg_toplevel *xdg_toplevel = data;

    struct woodland_view *view = calloc(1, sizeof(*view));
    if (!view) {
        wlr_log(WLR_ERROR, "failed to allocate woodland_view");
        return;
    }
    view->server = server;
    view->id = ++server->next_view_id;
    view->type = WOODLAND_VIEW_XDG;
    view->xdg_toplevel = xdg_toplevel;
    wl_list_init(&view->popups);
    /* 默认 CSD：未协商 zxdg-decoration 的客户端（如大多数 GTK 应用）默认自己画标题栏，
     * 避免合成器默认叠加 SSD 导致双标题栏；若客户端通过 zxdg_decoration 请求了
     * SERVER_SIDE，会在 deco_apply_mode 中转为 SSD */
    view->deco_csd = true;
    view->root_tree = wlr_scene_tree_create(&server->scene->tree);
    view->root_tree->node.data = view;
    /*
     * 必须先于 wlr_scene_xdg_surface_create 注册：scene 的 subsurface_tree 在
     * surface unmap 时会把内容节点关掉，监听器按注册顺序调用，快照要赶在它前面。
     */
    woodland_listener_connect(&view->pre_unmap, &xdg_toplevel->base->surface->events.unmap,
                              xdg_toplevel_pre_unmap, "shell.pre_unmap");
    view->scene_tree = wlr_scene_xdg_surface_create(view->root_tree, xdg_toplevel->base);
    view->scene_tree->node.data = view;
    xdg_toplevel->base->data = view->scene_tree;
    /* 生命周期：出现/消失由本文件管 */
    woodland_listener_connect(&view->map, &xdg_toplevel->base->surface->events.map,
                              xdg_toplevel_map, "shell.map");
    woodland_listener_connect(&view->unmap, &xdg_toplevel->base->surface->events.unmap,
                              xdg_toplevel_unmap, "shell.unmap");
    woodland_listener_connect(&view->commit, &xdg_toplevel->base->surface->events.commit,
                              xdg_toplevel_commit, "shell.commit");
    woodland_listener_connect(&view->destroy, &xdg_toplevel->events.destroy, xdg_toplevel_destroy,
                              "shell.destroy");

    /* 状态与交互：各自的文件负责注册自己那几个监听器 */
    shell_interactive_attach(view);
    shell_toplevel_state_attach(view);

    woodland_view_init_handles(view);
}

/* ==================== popup ==================== */

struct woodland_popup {
    struct wlr_xdg_popup *xdg_popup;
    struct wlr_scene_tree *container;
    struct wl_list link; // woodland_view.popups（仅直接子 popup 入列）
    struct wlr_box last_geometry; // 上次 commit 生效的几何，嵌套 popup 重新约束判据
    bool geometry_valid;
    struct wl_listener commit;
    struct wl_listener destroy;
    struct wl_listener reposition;
};

/* popup 布局几何是否与父表面相交或共边相邻（协议要求至少部分相邻） */
static bool popup_box_attached(const struct wlr_box *popup_box, const struct wlr_box *parent_box)
{
    struct wlr_box inter;
    if (wlr_box_intersection(&inter, popup_box, parent_box)) {
        return true;
    }
    bool x_touch = popup_box->x + popup_box->width == parent_box->x ||
                   parent_box->x + parent_box->width == popup_box->x;
    bool y_overlap = popup_box->y < parent_box->y + parent_box->height &&
                     parent_box->y < popup_box->y + popup_box->height;
    bool y_touch = popup_box->y + popup_box->height == parent_box->y ||
                   parent_box->y + parent_box->height == popup_box->y;
    bool x_overlap = popup_box->x < parent_box->x + parent_box->width &&
                     parent_box->x < popup_box->x + popup_box->width;
    return (x_touch && y_overlap) || (y_touch && x_overlap);
}

/*
 * 计算 popup 的约束后候选几何：先按 positioner rules 算未约束几何
 * （而非已被上一轮约束改写的 scheduled.geometry），逐输出试约束
 * 选优：先比是否仍与直接父表面相交/相邻（协议要求），再比约束后
 * 几何与该输出约束盒的相交面积，面积相同取离未约束候选最近的
 * 输出。只取最近输出在错落排布（staggered）下会选错：候选离错落
 * 屏最近，但其允许的调整（如 flip_y）无法把 popup 带进该屏（相交
 * 面积为 0），而原屏 slide 后完全可见；只比面积则会把高菜单 slide
 * 到更高的邻屏上与父窗口脱离。无布局盒的输出（已禁用）先排除：
 * 其 workarea 仍回填缓存尺寸，会以满面积胜出。约束盒：普通视图
 * 取输出工作区，全屏视图与 layer 表面取输出完整盒（全屏时面板
 * 隐藏，layer 弹窗惯例约束到整屏）。找不到根表面/服务器/输出时
 * 返回 false。
 */
static bool popup_constrain_candidate(struct wlr_xdg_popup *popup, struct wlr_box *out_candidate)
{
    struct wlr_surface *root_surface = NULL;
    struct wlr_xdg_popup *p = popup;
    int depth = 0;
    while (p && depth++ < 32) {
        if (!p->parent) {
            break;
        }
        struct wlr_xdg_surface *parent_xdg = wlr_xdg_surface_try_from_wlr_surface(p->parent);
        if (parent_xdg && parent_xdg->role == WLR_XDG_SURFACE_ROLE_POPUP && parent_xdg->popup) {
            p = parent_xdg->popup;
        } else {
            root_surface = p->parent;
            break;
        }
    }

    if (!root_surface) {
        return false;
    }

    struct woodland_server *server = NULL;
    int surface_lx = 0, surface_ly = 0;
    bool is_fullscreen = false;

    struct woodland_view *view = woodland_view_from_surface(root_surface);
    struct woodland_layer_surface *layer = NULL;
    if (view) {
        server = view->server;
        is_fullscreen = woodland_view_is_fullscreen(view);
        if (view->scene_tree) {
            wlr_scene_node_coords(&view->scene_tree->node, &surface_lx, &surface_ly);
        }
        if (view->type == WOODLAND_VIEW_XDG && view->xdg_toplevel && view->xdg_toplevel->base) {
            surface_lx -= view->xdg_toplevel->base->geometry.x;
            surface_ly -= view->xdg_toplevel->base->geometry.y;
        }
    } else {
        layer = woodland_layer_surface_from_wlr_surface(root_surface);
        if (layer) {
            server = layer->server;
            if (layer->scene_layer_surface && layer->scene_layer_surface->tree) {
                wlr_scene_node_coords(&layer->scene_layer_surface->tree->node, &surface_lx, &surface_ly);
            }
        }
    }

    if (!server) {
        return false;
    }

    struct wlr_box candidate = {0};
    wlr_xdg_positioner_rules_get_geometry(&popup->scheduled.rules, &candidate);

    int popup_sx = 0, popup_sy = 0;
    wlr_xdg_popup_get_toplevel_coords(popup, candidate.x, candidate.y, &popup_sx, &popup_sy);
    int popup_lx = surface_lx + popup_sx;
    int popup_ly = surface_ly + popup_sy;

    int toplevel_sx = 0, toplevel_sy = 0;
    wlr_xdg_popup_get_toplevel_coords(popup, 0, 0, &toplevel_sx, &toplevel_sy);

    /* 直接父表面的布局几何：协议要求 popup 与父表面相交或至少部分相邻，
     * 选优时贴附父表面的候选优先于脱离的候选（哪怕可见面积更小）。 */
    struct wlr_box parent_layout = {0};
    bool have_parent = false;
    struct wlr_xdg_surface *parent_xdg = wlr_xdg_surface_try_from_wlr_surface(popup->parent);
    if (parent_xdg && parent_xdg->role == WLR_XDG_SURFACE_ROLE_POPUP && parent_xdg->popup) {
        struct wlr_box *g = &parent_xdg->popup->current.geometry;
        int px = 0, py = 0;
        wlr_xdg_popup_get_toplevel_coords(parent_xdg->popup, g->x, g->y, &px, &py);
        parent_layout = (struct wlr_box){
            .x = surface_lx + px,
            .y = surface_ly + py,
            .width = g->width,
            .height = g->height,
        };
        have_parent = g->width > 0 && g->height > 0;
    } else if (view && view->xdg_toplevel && view->xdg_toplevel->base) {
        struct wlr_box *g = &view->xdg_toplevel->base->geometry;
        parent_layout = (struct wlr_box){
            .x = surface_lx + g->x,
            .y = surface_ly + g->y,
            .width = g->width,
            .height = g->height,
        };
        have_parent = g->width > 0 && g->height > 0;
    } else if (layer && layer->scene_layer_surface && layer->scene_layer_surface->layer_surface) {
        struct wlr_layer_surface_v1 *ls = layer->scene_layer_surface->layer_surface;
        /* actual_width/height 是已 ack 的 configure 尺寸，客户端可以 ack
         * 而不 resize；贴附判定须用已提交表面的实际尺寸，否则面板超出
         * configure 盒的可见悬垂部分会被误判为父表面之外。 */
        parent_layout = (struct wlr_box){
            .x = surface_lx,
            .y = surface_ly,
            .width = ls->surface->current.width,
            .height = ls->surface->current.height,
        };
        have_parent = ls->surface->current.width > 0 && ls->surface->current.height > 0;
    }

    struct wlr_box best_candidate = {0};
    int64_t best_area = -1;
    double best_dist = 0;
    bool best_attached = false;
    bool best_contained = false;
    bool have_best = false;

    struct woodland_output *wo;
    wl_list_for_each(wo, &server->outputs, link)
    {
        if (!wo->wlr_output) {
            continue;
        }

        struct wlr_box full_box = {0};
        if (server->output_layout) {
            wlr_output_layout_get_box(server->output_layout, wo->wlr_output, &full_box);
        }
        /* 已禁用/已摘除布局的输出没有布局盒，但 workarea 仍会回填缓存的
         * usable_area 尺寸（落在原点），必须先排除，否则其试约束会以
         * 满面积 + 零距离胜出，把菜单放到不存在的显示器上。 */
        if (full_box.width <= 0 || full_box.height <= 0) {
            continue;
        }

        struct wlr_box box_layout = {0};
        if (view && !is_fullscreen) {
            woodland_output_workarea(wo, &box_layout);
        }
        if (box_layout.width <= 0 || box_layout.height <= 0) {
            box_layout = full_box;
        }
        if (box_layout.width <= 0 || box_layout.height <= 0) {
            continue;
        }

        struct wlr_box popup_constraint = {
            .x = box_layout.x - surface_lx - toplevel_sx,
            .y = box_layout.y - surface_ly - toplevel_sy,
            .width = box_layout.width,
            .height = box_layout.height,
        };
        struct wlr_box trial = candidate;
        wlr_xdg_positioner_rules_unconstrain_box(&popup->scheduled.rules, &popup_constraint,
                                                 &trial);

        int trial_sx = 0, trial_sy = 0;
        wlr_xdg_popup_get_toplevel_coords(popup, trial.x, trial.y, &trial_sx, &trial_sy);
        struct wlr_box trial_layout = {
            .x = surface_lx + trial_sx,
            .y = surface_ly + trial_sy,
            .width = trial.width,
            .height = trial.height,
        };
        struct wlr_box inter;
        int64_t area = 0;
        if (wlr_box_intersection(&inter, &trial_layout, &box_layout)) {
            area = (int64_t)inter.width * inter.height;
        }

        double dist = 0;
        if (full_box.width > 0 && full_box.height > 0) {
            double px, py;
            wlr_box_closest_point(&full_box, popup_lx, popup_ly, &px, &py);
            double dx = popup_lx - px;
            double dy = popup_ly - py;
            dist = dx * dx + dy * dy;
        }

        bool attached = !have_parent || popup_box_attached(&trial_layout, &parent_layout);
        bool contained = area == (int64_t)trial.width * trial.height;

        /* 排名顺序：贴附 > 完整包含 > 可见面积 > 距离。完整包含必须排在
         * 面积之前，否则不等高输出上面积更大的被裁剪试约束会压过完整
         * 可见的 resize 结果，菜单内容仍落在屏外 */
        if (!have_best || (attached && !best_attached) ||
            (attached == best_attached &&
             ((contained && !best_contained) ||
              (contained == best_contained &&
               (area > best_area || (area == best_area && dist < best_dist)))))) {
            have_best = true;
            best_attached = attached;
            best_contained = contained;
            best_area = area;
            best_dist = dist;
            best_candidate = trial;
        }
    }

    /* 未调整几何作为兜底候选参与同一排名：错落排布下试约束可能把菜单
     * slide 进无显示器的空隙（贴附但面积为 0），而原位置贴附且部分
     * 可见。面积取与任一输出约束盒相交的最大值，与试约束同口径。 */
    {
        int raw_sx = 0, raw_sy = 0;
        wlr_xdg_popup_get_toplevel_coords(popup, candidate.x, candidate.y, &raw_sx, &raw_sy);
        struct wlr_box raw_layout = {
            .x = surface_lx + raw_sx,
            .y = surface_ly + raw_sy,
            .width = candidate.width,
            .height = candidate.height,
        };
        int64_t raw_area = 0;
        struct woodland_output *wo2;
        wl_list_for_each(wo2, &server->outputs, link)
        {
            if (!wo2->wlr_output) {
                continue;
            }
            struct wlr_box full_box = {0};
            if (server->output_layout) {
                wlr_output_layout_get_box(server->output_layout, wo2->wlr_output, &full_box);
            }
            if (full_box.width <= 0 || full_box.height <= 0) {
                continue;
            }
            struct wlr_box box_layout = {0};
            if (view && !is_fullscreen) {
                woodland_output_workarea(wo2, &box_layout);
            }
            if (box_layout.width <= 0 || box_layout.height <= 0) {
                box_layout = full_box;
            }
            struct wlr_box inter;
            if (wlr_box_intersection(&inter, &raw_layout, &box_layout)) {
                int64_t area = (int64_t)inter.width * inter.height;
                if (area > raw_area) {
                    raw_area = area;
                }
            }
        }
        bool raw_attached = !have_parent || popup_box_attached(&raw_layout, &parent_layout);
        /* 与试约束同一排名：贴附 > 完整包含 > 可见面积。完整包含的原位置
         * 优先于面积更大的被裁剪试约束；被裁剪的原位置不得压过完整
         * 可见的试约束（resize 后全可见时原位置像素再多也仍有内容落在
         * 显示器空隙里） */
        bool raw_contained = raw_area == (int64_t)candidate.width * candidate.height;
        if (!have_best || (raw_attached && !best_attached) ||
            (raw_attached == best_attached &&
             ((raw_contained && !best_contained) ||
              (raw_contained == best_contained && raw_area > best_area)))) {
            have_best = true;
            best_attached = raw_attached;
            best_contained = raw_contained;
            best_area = raw_area;
            best_candidate = candidate;
        }
    }

    if (!have_best) {
        return false;
    }

    *out_candidate = best_candidate;
    return true;
}

void woodland_popup_unconstrain(struct wlr_xdg_popup *popup)
{
    if (!popup || !popup->base) {
        return;
    }

    struct wlr_box candidate;
    if (!popup_constrain_candidate(popup, &candidate)) {
        wlr_xdg_surface_schedule_configure(popup->base);
        return;
    }

    popup->scheduled.geometry = candidate;
    wlr_xdg_surface_schedule_configure(popup->base);
}

void woodland_popup_reconstrain_reactive(struct wlr_xdg_popup *popup)
{
    if (!popup || !popup->base || !popup->base->initialized) {
        return;
    }
    /* reactive 以已提交状态为准；scheduled/pending 覆盖 ack 前的窗口期 */
    if (!popup->current.reactive && !popup->pending.reactive &&
        !popup->scheduled.rules.reactive) {
        return;
    }

    struct wlr_box candidate;
    if (!popup_constrain_candidate(popup, &candidate)) {
        return;
    }

    if (wlr_box_equal(&candidate, &popup->scheduled.geometry) &&
        wlr_box_equal(&candidate, &popup->current.geometry)) {
        return;
    }

    popup->scheduled.geometry = candidate;
    wlr_xdg_surface_schedule_configure(popup->base);
}

void woodland_popup_reconstrain_reactive_tree(struct wlr_xdg_surface *parent)
{
    if (!parent) {
        return;
    }
    struct wlr_xdg_popup *child, *tmp;
    wl_list_for_each_safe(child, tmp, &parent->popups, link)
    {
        woodland_popup_reconstrain_reactive(child);
        woodland_popup_reconstrain_reactive_tree(child->base);
    }
}

static void view_detach_popups(struct woodland_view *view)
{
    if (!view->popups.next) {
        return;
    }
    struct woodland_popup *popup, *tmp;
    wl_list_for_each_safe(popup, tmp, &view->popups, link)
    {
        wl_list_remove(&popup->link);
        wl_list_init(&popup->link);
    }
}

void woodland_view_sync_popups(struct woodland_view *view)
{
    if (!view || view->type != WOODLAND_VIEW_XDG || !view->xdg_toplevel ||
        !view->xdg_toplevel->base) {
        return;
    }
    /* 未初始化的链表（next 为 NULL）按空处理，兼容测试里栈上构造的 view */
    if (!view->popups.next) {
        return;
    }

    struct woodland_popup *popup, *tmp;
    wl_list_for_each_safe(popup, tmp, &view->popups, link)
    {
        /* 容器挂在 popup_tree 下，视图移动后须重新对齐父表面原点 */
        if (popup->container && view->xdg_toplevel->base->data) {
            struct wlr_scene_tree *parent_tree = view->xdg_toplevel->base->data;
            int lx = 0, ly = 0;
            wlr_scene_node_coords(&parent_tree->node, &lx, &ly);
            wlr_scene_node_set_position(&popup->container->node, lx, ly);
        }
        woodland_popup_reconstrain_reactive(popup->xdg_popup);
        woodland_popup_reconstrain_reactive_tree(popup->xdg_popup->base);
    }
}

static void xdg_popup_commit(struct wl_listener *listener, void *data)
{
    struct woodland_popup *popup = wl_container_of(listener, popup, commit);
    if (popup->xdg_popup->base->initial_commit) {
        woodland_popup_unconstrain(popup->xdg_popup);
    }
    /* 本 popup 几何生效后，嵌套子 popup 的根坐标随之变化，reactive 的要重约束 */
    struct wlr_box geometry = popup->xdg_popup->current.geometry;
    if (!popup->geometry_valid || !wlr_box_equal(&geometry, &popup->last_geometry)) {
        popup->last_geometry = geometry;
        popup->geometry_valid = true;
        woodland_popup_reconstrain_reactive_tree(popup->xdg_popup->base);
    }
    woodland_effect_popup_update(popup->xdg_popup);
    (void)data;
}

static void xdg_popup_reposition(struct wl_listener *listener, void *data)
{
    struct woodland_popup *popup = wl_container_of(listener, popup, reposition);
    woodland_popup_unconstrain(popup->xdg_popup);
    (void)data;
}

static void xdg_popup_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_popup *popup = wl_container_of(listener, popup, destroy);
    if (popup->container) {
        wlr_scene_node_destroy(&popup->container->node);
        popup->container = NULL;
    }
    wl_list_remove(&popup->link);
    wl_list_remove(&popup->commit.link);
    wl_list_remove(&popup->reposition.link);
    wl_list_remove(&popup->destroy.link);
    free(popup);
    (void)data;
}

static void server_new_xdg_popup(struct wl_listener *listener, void *data)
{
    (void)listener;
    struct wlr_xdg_popup *xdg_popup = data;

    /* layer-shell 的 popup 分两步：先经 xdg_wm_base.get_popup 创建
     * （此时 parent 尚未关联，为 NULL），再经 zwlr_layer_surface_v1.get_popup
     * 关联到 layer surface。父为 NULL 的 popup 交给 layer.c 的
     * layer_surface->events.new_popup 处理，这里跳过。 */
    if (xdg_popup->parent == NULL) {
        return;
    }

    struct woodland_popup *popup = calloc(1, sizeof(*popup));
    if (!popup) {
        wlr_log(WLR_ERROR, "failed to allocate woodland_popup");
        return;
    }
    wl_list_init(&popup->link);
    popup->xdg_popup = xdg_popup;

    struct wlr_xdg_surface *parent = wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent);
    if (parent == NULL) {
        free(popup);
        return;
    }
    struct wlr_scene_tree *parent_tree = parent->data;
    struct woodland_view *view = woodland_view_from_surface(xdg_popup->parent);
    if (parent->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL && view && view->server &&
        view->server->popup_tree && parent_tree) {
        popup->container = wlr_scene_tree_create(view->server->popup_tree);
        if (popup->container) {
            int lx = 0, ly = 0;
            wlr_scene_node_coords(&parent_tree->node, &lx, &ly);
            wlr_scene_node_set_position(&popup->container->node, lx, ly);
            parent_tree = popup->container;
        }
    }
    xdg_popup->base->data = wlr_scene_xdg_surface_create(parent_tree, xdg_popup->base);
    if (view && view->capture_scene) {
        woodland_capture_popup_attach(view, xdg_popup);
    }

    /* 直接子 popup 入视图链表，供视图移动/工作区变化时同步容器与重新约束 */
    if (parent->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL && view) {
        wl_list_insert(&view->popups, &popup->link);
    }

    /* 弹出 popup 时提升所属普通窗口至最顶层 */
    if (view) {
        woodland_view_raise(view);
    }

    woodland_listener_connect(&popup->commit, &xdg_popup->base->surface->events.commit,
                              xdg_popup_commit, "shell.commit");
    woodland_listener_connect(&popup->reposition, &xdg_popup->events.reposition,
                              xdg_popup_reposition, "shell.reposition");
    woodland_listener_connect(&popup->destroy, &xdg_popup->events.destroy, xdg_popup_destroy,
                              "shell.destroy");
}

/* ==================== zxdg_decoration ==================== */

/* 应用客户端请求的装饰模式（不直接 set_mode，避免未 initialized 时 assert） */
static void deco_apply_mode(struct woodland_view *view,
                            enum wlr_xdg_toplevel_decoration_v1_mode requested)
{
    struct woodland_ssd_margins old_margins = {0};
    struct woodland_output *prev_output = NULL;
    if (view->mapped) {
        woodland_ssd_get_margins(view, &old_margins);
        prev_output = woodland_output_for_view(view);
    }
    switch (requested) {
    case WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE:
        view->deco_csd = false;
        break;
    case WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE:
        view->deco_csd = true;
        break;
    case WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_NONE:
    default:
        /* 未指定：默认 SSD（见设计决策） */
        view->deco_csd = false;
        break;
    }
    /*
     * 只记策略位，SSD 的去留交给 woodland_view_sync_layout_decoration()：
     * 平铺成员即使策略位是 SSD 也不画装饰，判定必须收口在一处，否则这里
     * 建一个、arrange 里又拆一个。
     */
    woodland_view_sync_layout_decoration(view);
    shell_view_refit_for_margin_change(view, prev_output, &old_margins);
}

/* 客户端 set_mode/unset_mode 时触发：更新状态，set_mode 延迟到 initial commit */
static void deco_request_mode(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, deco_request_mode);
    struct wlr_xdg_toplevel_decoration_v1 *deco = view->deco;
    (void)data;
    if (!deco) {
        return;
    }

    deco_apply_mode(view, deco->requested_mode);

    /* 仅在 surface 已 initialized 时才能 schedule configure；回给客户端的模式
     * 必须是"我们实际会采用的模式"，否则客户端会重复画装饰 */
    if (deco->toplevel->base->initialized) {
        wlr_xdg_toplevel_decoration_v1_set_mode(deco, view_decoration_mode(view));
    }
}

static void deco_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_view *view = wl_container_of(listener, view, deco_destroy);
    if (view->deco_registered) {
        wl_list_remove(&view->deco_destroy.link);
        wl_list_remove(&view->deco_request_mode.link);
        view->deco_registered = false;
    }
    view->deco = NULL;
    if (!view->destroying) {
        view->deco_pending_reset = true;
    }
    (void)data;
}

static void server_new_toplevel_decoration(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, new_toplevel_decoration);
    struct wlr_xdg_toplevel_decoration_v1 *deco = data;
    struct wlr_xdg_surface *xdg_surface = deco->toplevel->base;
    if (!xdg_surface || !xdg_surface->data) {
        return;
    }
    struct wlr_scene_tree *tree = xdg_surface->data;
    struct woodland_view *view = tree->node.data;
    if (!view) {
        return;
    }

    /* 注册 mode 请求与销毁监听 */
    view->deco = deco;
    view->deco_pending_reset = false;
    woodland_listener_connect(&view->deco_request_mode, &deco->events.request_mode,
                              deco_request_mode, "shell.request_mode");
    woodland_listener_connect(&view->deco_destroy, &deco->events.destroy, deco_destroy,
                              "shell.destroy");
    view->deco_registered = true;

    /* 立即按客户端当前请求模式调整（未 initialized 时 set_mode 延迟到 initial commit） */
    deco_apply_mode(view, deco->requested_mode);
    if (xdg_surface->initialized) {
        wlr_xdg_toplevel_decoration_v1_set_mode(deco, view_decoration_mode(view));
    }
}

static bool shell_pointer_constraint_is_focused(struct woodland_server *server,
                                                struct wlr_pointer_constraint_v1 *constraint)
{
    if (!server || !constraint || !constraint->surface) {
        return false;
    }
    if (woodland_session_lock_is_locked(server)) {
        return false;
    }

    struct wl_client *client = woodland_pointer_constraint_get_client(constraint);

    /* 1. 键盘焦点：同一 surface 用指针相等判（不依赖 resource 还在），
     *    否则比到 client 一级——popup / subsurface 拿焦点时约束仍该有效 */
    struct wlr_surface *kb_surface = server->seat ?
        server->seat->keyboard_state.focused_surface : NULL;
    if (kb_surface == constraint->surface) {
        return true;
    }
    if (woodland_pointer_constraint_matches_keyboard_focus(server, client)) {
        return true;
    }

    /* 2. 没有键盘焦点可用时（headless / 会话里没有键盘设备——此时
     *    woodland_seat_focus_surface() 什么都不发，focused_surface 恒为 NULL），
     *    只能看"谁是焦点视图"。有键盘焦点时上面两条已经覆盖了它的 popup /
     *    subsurface，这条只会重复判断。
     *    只用 woodland_focus_current()：它先看 focused_view 再反查键盘表面，
     *    再叠一层 focused_view 回退就是第三份真值了（见 focus.c 的 focus_recorded） */
    if (!kb_surface) {
        struct woodland_view *view = woodland_focus_current(server);
        if (view && woodland_view_from_surface(constraint->surface) == view) {
            return true;
        }
    }

    /* 3. 焦点 layer surface */
    struct wlr_layer_surface_v1 *layer = server->focused_layer;
    if (layer && layer->surface) {
        if (layer->surface == constraint->surface) {
            return true;
        }
        if (client && layer->surface->resource &&
            wl_resource_get_client(layer->surface->resource) == client) {
            return true;
        }
    }

    return false;
}

static void shell_handle_lock_changed(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, shell_lock_changed);
    woodland_shell_sync_suspended(server);
    (void)data;
}

/* ==================== init/finish ==================== */

static const struct woodland_shell_ops shell_ops = {
    .pointer_constraint_is_focused = shell_pointer_constraint_is_focused,
    .schedule_selfcheck = woodland_selfcheck_schedule,
    .sync_suspended = woodland_view_sync_suspended,
};

bool woodland_shell_init(struct woodland_server *server)
{
    wl_list_init(&server->views);
    wl_list_init(&server->fadeouts);
    if (!server->popup_tree && server->scene) {
        server->popup_tree = wlr_scene_tree_create(&server->scene->tree);
        if (!server->popup_tree) {
            return false;
        }
    }

    /* 视图通知（协议层挂监听）：没有监听者时 emit 是空操作 */
    wl_signal_init(&server->view_mapped);
    wl_signal_init(&server->view_unmapped);
    wl_signal_init(&server->view_changed);

    server->xdg_shell = wlr_xdg_shell_create(server->display, WOODLAND_XDG_SHELL_VERSION);
    if (!server->xdg_shell) {
        return false;
    }

    server->foreign_toplevel_manager = wlr_foreign_toplevel_manager_v1_create(server->display);

    /* ext-foreign-toplevel-list-v1：只读的窗口列表，配合
     * ext-foreign-toplevel-image-capture-source-v1 做按窗口截图 */
    server->ext_toplevel_list = wlr_ext_foreign_toplevel_list_v1_create(server->display, 1);

    server->xdg_decoration_manager = wlr_xdg_decoration_manager_v1_create(server->display, 2);

    /* xdg-dialog-v1：模态对话框标志。GTK4 / Qt 的模态对话框只通过这个
     * 扩展声明，没有它就只能按 parent 关系猜，焦点分配会不准 */
    server->xdg_dialog_manager = wlr_xdg_wm_dialog_v1_create(server->display, 1);

    woodland_listener_connect(&server->new_xdg_toplevel, &server->xdg_shell->events.new_toplevel,
                              server_new_xdg_toplevel, "shell.new_toplevel");
    woodland_listener_connect(&server->new_xdg_popup, &server->xdg_shell->events.new_popup,
                              server_new_xdg_popup, "shell.new_popup");
    wl_list_init(&server->shell_lock_changed.link);
    if (server->session_lock) {
        woodland_listener_connect(&server->shell_lock_changed,
                                  &server->session_lock->lock_changed,
                                  shell_handle_lock_changed, "shell.lock_changed");
    }
    if (server->xdg_decoration_manager) {
        woodland_listener_connect(&server->new_toplevel_decoration,
                                  &server->xdg_decoration_manager->events.new_toplevel_decoration,
                                  server_new_toplevel_decoration, "shell.new_toplevel_decoration");
    }
    woodland_snap_preview_init(server);
    woodland_window_menu_init(server);
    woodland_multitask_view_init(server);
    /* 失败不致命：切换器全空指针时 Alt+Tab 只是什么都不发生 */
    woodland_window_switcher_init(server);
    /* 显示桌面：失败只让动作退化为"无操作"，不影响其它窗口状态机 */
    woodland_show_desktop_init(server);
    server->hooks.shell = &shell_ops;

    return true;
}

void woodland_shell_finish(struct woodland_server *server)
{
    if (server->shell_lock_changed.link.next && server->shell_lock_changed.link.prev) {
        wl_list_remove(&server->shell_lock_changed.link);
        wl_list_init(&server->shell_lock_changed.link);
    }
    /* prev 判空使重复 finish 幂等：wl_list_remove 后 prev 置 NULL，二次调用跳过 */
    if (server->xdg_shell) {
        if (server->new_xdg_toplevel.link.prev) {
            wl_list_remove(&server->new_xdg_toplevel.link);
        }
        if (server->new_xdg_popup.link.prev) {
            wl_list_remove(&server->new_xdg_popup.link);
        }
    }
    if (server->xdg_decoration_manager && server->new_toplevel_decoration.link.prev) {
        wl_list_remove(&server->new_toplevel_decoration.link);
    }
    woodland_show_desktop_finish(server);
    woodland_window_switcher_finish(server);
    woodland_multitask_view_finish(server);
    woodland_window_menu_finish(server);
    woodland_snap_preview_finish(server);
    if (server->hooks.shell == &shell_ops) {
        server->hooks.shell = NULL;
    }
}
