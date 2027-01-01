// SPDX-License-Identifier: GPL-2.0-only
#include "config.h"

#include <math.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/log.h>

#include "cursor.h"
#include "effect.h"
#include "output.h"
#include "scene.h"
#include "ssd.h"
#include "view.h"
#include "shell.h"
#include "view_anim.h"
#include "view_fade.h"
#include "window_switcher.h"
#include "woodland.h"
#include "woodland_config.h"
#if WOODLAND_HAVE_XWAYLAND
#include "xwayland_scale.h"
#endif

struct opacity_ctx {
    float alpha; /* 动画系数，已 clamp 到 [0,1] */
};

/*
 * 客户端经 wp_alpha_modifier_v1 给的倍数。wlroots 在 scene surface 重配置时
 * 会把它写进 buffer opacity（缺省 1），所以动画写入必须在它之上相乘，
 * 否则会把客户端 alpha 抹掉，动画结束后下一次提交又被改回。
 */
static float client_alpha(struct wlr_scene_buffer *buffer)
{
    struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
    if (!scene_surface || !scene_surface->surface) {
        return 1.0f;
    }
    const struct wlr_alpha_modifier_surface_v1_state *st =
        wlr_alpha_modifier_v1_get_surface_state(scene_surface->surface);
    return st ? (float)woodland_anim_clamp(st->multiplier, 0.0, 1.0) : 1.0f;
}

static void set_buffer_opacity(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
    const struct opacity_ctx *ctx = data;
    wlr_scene_buffer_set_opacity(buffer, ctx->alpha * client_alpha(buffer));
    (void)sx;
    (void)sy;
}

static void view_apply_opacity(struct woodland_view *view)
{
    if (!view->scene_tree) {
        return;
    }
    /* 缓动曲线允许过冲，但 wlr_scene_buffer_set_opacity 断言 [0,1]：在场景边界 clamp */
    float alpha = (float)woodland_anim_clamp(view->anim.opacity.current, 0.0, 1.0);
    struct opacity_ctx ctx = {
        .alpha = alpha,
    };
    wlr_scene_node_for_each_buffer(&view->scene_tree->node, set_buffer_opacity, &ctx);
    woodland_ssd_set_opacity(view, alpha);
    woodland_effect_set_opacity(view, alpha);
}

struct geo_size_ctx {
    struct woodland_view *view;
    struct wlr_surface *main_surface;
    double scale_x;
    double scale_y;
    bool restore;
};

static bool surface_is_wl_subsurface_of(struct wlr_surface *surface, struct wlr_surface *root)
{
    if (!surface || !root || surface == root) {
        return false;
    }
    struct wlr_surface *cur = surface;
    for (int depth = 0; cur && depth < 8; depth++) {
        struct wlr_subsurface *sub = wlr_subsurface_try_from_wlr_surface(cur);
        if (!sub || !sub->parent) {
            return false;
        }
        if (sub->parent == root) {
            return true;
        }
        cur = sub->parent;
    }
    return false;
}

static void view_main_surface_normal_size(struct woodland_view *view,
                                          struct wlr_surface *main_surface,
                                          int *out_w, int *out_h)
{
    int w = main_surface->current.width;
    int h = main_surface->current.height;
#if WOODLAND_HAVE_XWAYLAND
    if (view->type == WOODLAND_VIEW_XWAYLAND && w > 0 && h > 0) {
        struct woodland_xwl_region region;
        if (woodland_xwl_view_region(view, &region)) {
            w = woodland_xwl_to_layout_width(&region, w);
            h = woodland_xwl_to_layout_height(&region, h);
            if (w < 1) {
                w = 1;
            }
            if (h < 1) {
                h = 1;
            }
        }
    }
#else
    (void)view;
#endif
    *out_w = w;
    *out_h = h;
}

/*
 * 仅缩放主客户端 surface 及其真正的 Wayland subsurface（跳过 SSD 标题/图标/按钮
 * 以及 remote_subsurface）。restore=true 时把目标尺寸与子表面偏移恢复回真实值，
 * 避免静态窗口在补间结束后仍停留在最后一帧的插值尺寸。
 */
static void apply_client_surface_scale(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
    (void)sx;
    (void)sy;
    const struct geo_size_ctx *ctx = data;
    struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(buffer);
    if (!ss || !ss->surface) {
        return;
    }
    if (ss->surface == ctx->main_surface) {
        int nw = 0, nh = 0;
        view_main_surface_normal_size(ctx->view, ctx->main_surface, &nw, &nh);
        if (nw <= 0 || nh <= 0) {
            return;
        }
        if (ctx->restore) {
            wlr_scene_buffer_set_dest_size(buffer, nw, nh);
        } else {
            int dw = (int)lround(nw * ctx->scale_x);
            int dh = (int)lround(nh * ctx->scale_y);
            wlr_scene_buffer_set_dest_size(buffer, dw > 0 ? dw : 1, dh > 0 ? dh : 1);
        }
    } else if (surface_is_wl_subsurface_of(ss->surface, ctx->main_surface)) {
        struct wlr_subsurface *sub = wlr_subsurface_try_from_wlr_surface(ss->surface);
        int nw = ss->surface->current.width;
        int nh = ss->surface->current.height;
        if (nw <= 0 || nh <= 0) {
            return;
        }
        if (ctx->restore) {
            wlr_scene_buffer_set_dest_size(buffer, nw, nh);
            if (sub && buffer->node.parent) {
                wlr_scene_node_set_position(&buffer->node.parent->node, sub->current.x,
                                            sub->current.y);
            }
        } else {
            int dw = (int)lround(nw * ctx->scale_x);
            int dh = (int)lround(nh * ctx->scale_y);
            wlr_scene_buffer_set_dest_size(buffer, dw > 0 ? dw : 1, dh > 0 ? dh : 1);
            if (sub && buffer->node.parent) {
                wlr_scene_node_set_position(&buffer->node.parent->node,
                                            (int)lround(sub->current.x * ctx->scale_x),
                                            (int)lround(sub->current.y * ctx->scale_y));
            }
        }
    }
}

static void view_apply_geo_size(struct woodland_view *view)
{
    if (!view || !view->scene_tree) {
        return;
    }
    struct wlr_surface *main_surface = woodland_view_surface(view);
    if (view->anim.geo_w <= 0 || view->anim.geo_h <= 0) {
        /* 结束/收尾/取消共享复位路径：恢复客户端 buffer、SSD 与阴影/模糊到真实尺寸 */
        if (main_surface) {
            struct geo_size_ctx restore_ctx = {
                .view = view,
                .main_surface = main_surface,
                .restore = true,
            };
            wlr_scene_node_for_each_buffer(&view->scene_tree->node, apply_client_surface_scale,
                                           &restore_ctx);
        }
        woodland_ssd_update_geometry(view, 0, 0);
        woodland_effect_update(view);
        return;
    }
    int base_w = 0, base_h = 0;
    if (main_surface) {
#if WOODLAND_HAVE_XWAYLAND
        if (view->type == WOODLAND_VIEW_XWAYLAND) {
            /*
             * X11 的 xwl_set_geometry 与 Wayland xwl_commit 异步到达：
             * woodland_view_content_box() 在非全屏时读 xsurface->width/height，
             * 而 apply_client_surface_scale() 缩放的是 main_surface->current。
             * 两者错拍期间用 content_box 作分母会把尚未重绘的旧 buffer 压扁，
             * 因此 XWayland 直接以已提交 surface 的布局尺寸作分母。
             */
            view_main_surface_normal_size(view, main_surface, &base_w, &base_h);
        } else
#endif
        {
            struct wlr_box content;
            woodland_view_content_box(view, &content);
            base_w = content.width;
            base_h = content.height;
        }
    }
    if (main_surface && base_w > 0 && base_h > 0) {
        struct geo_size_ctx ctx = {
            .view = view,
            .main_surface = main_surface,
            .scale_x = (double)view->anim.geo_w / (double)base_w,
            .scale_y = (double)view->anim.geo_h / (double)base_h,
            .restore = false,
        };
        wlr_scene_node_for_each_buffer(&view->scene_tree->node, apply_client_surface_scale, &ctx);
    }
    /* 装饰与特效跟着尺寸时间线自己的内容宽高走 */
    woodland_ssd_update_geometry(view, view->anim.geo_w, view->anim.geo_h);
    woodland_effect_update(view);
}

void woodland_view_anim_sync_opacity(struct woodland_view *view)
{
    if (!view || !view->anim.opacity.running) {
        return;
    }
    view_apply_opacity(view);
}

void woodland_view_anim_sync_resize(struct woodland_view *view)
{
    if (!view || !view->anim.geometry_resize.running) {
        return;
    }
    view_apply_geo_size(view);
}

void woodland_view_anim_begin_open(struct woodland_view *view)
{
    if (!view || !view->server || !view->server->config || !view->scene_tree) {
        return;
    }
    const struct woodland_config_animation *a = &view->server->config->animation;
    if (!a->enabled || !a->open.enabled || a->open.duration_ms == 0) {
        return;
    }
    /* 不可见的窗口（后台工作区预设窗、最小化）不淡入：看不见的动画是纯浪费 */
    if (!woodland_view_root_node(view)->enabled) {
        return;
    }
    woodland_anim_tween_init(&view->anim.opacity, 0.0);
    woodland_anim_tween_begin(&view->anim.opacity, 1.0, a->open.duration_ms,
                              woodland_anim_now_ms());
    view->anim.driver = NULL;
    view_apply_opacity(view);
    /* 立刻要一帧，否则静止的合成器不会来推进 */
    struct woodland_output *out;
    wl_list_for_each(out, &view->server->outputs, link)
    {
        if (out->wlr_output && out->wlr_output->enabled && !out->destroying) {
            wlr_output_schedule_frame(out->wlr_output);
        }
    }
}

static void schedule_all_outputs(struct woodland_server *server);

bool woodland_view_anim_begin_hide(struct woodland_view *view)
{
    if (!view || !view->server || !view->server->config || !view->scene_tree) {
        return false;
    }
    if (view->anim.hide_pending) {
        return true;
    }
    const struct woodland_config_animation *a = &view->server->config->animation;
    if (!a->enabled || !a->minimize.enabled || a->minimize.duration_ms == 0 || !view->mapped ||
        !woodland_view_root_node(view)->enabled) {
        return false;
    }
    if (!view->anim.opacity.running) {
        woodland_anim_tween_init(&view->anim.opacity, 1.0);
    }
    woodland_anim_tween_begin(&view->anim.opacity, 0.0, a->minimize.duration_ms,
                              woodland_anim_now_ms());
    if (!view->anim.opacity.running) {
        /* 起止同值（如 0→0）同步完成：不会有 tick 来收尾，交给调用方立即隐藏 */
        woodland_anim_tween_init(&view->anim.opacity, 1.0);
        view_apply_opacity(view);
        return false;
    }
    view->anim.hide_pending = true;
    view->anim.driver = NULL;
    schedule_all_outputs(view->server);
    return true;
}

void woodland_view_anim_begin_show(struct woodland_view *view, bool was_enabled)
{
    if (!view || !view->server || !view->server->config || !view->scene_tree) {
        return;
    }
    bool hiding = view->anim.hide_pending;
    view->anim.hide_pending = false;
    if (was_enabled && !hiding) {
        return;
    }
    const struct woodland_config_animation *a = &view->server->config->animation;
    if (!a->enabled || !a->minimize.enabled || a->minimize.duration_ms == 0 || !view->mapped) {
        /* 瞬间完成：只在撤销残留淡出时恢复满 alpha，否则不碰场景 */
        if (hiding) {
            view->anim.opacity.running = false;
            woodland_anim_tween_init(&view->anim.opacity, 1.0);
            view_apply_opacity(view);
        }
        return;
    }
    if (!was_enabled || !view->anim.opacity.running) {
        /* 从不可见还原：0 起步；淡出中途还原则沿用 current，不跳变 */
        if (!hiding) {
            woodland_anim_tween_init(&view->anim.opacity, 0.0);
        }
    }
    woodland_anim_tween_begin(&view->anim.opacity, 1.0, a->minimize.duration_ms,
                              woodland_anim_now_ms());
    view->anim.driver = NULL;
    view_apply_opacity(view);
    schedule_all_outputs(view->server);
}

static void view_set_geo_offset(struct woodland_view *view, int dx, int dy)
{
    view->anim.geo_dx = dx;
    view->anim.geo_dy = dy;
    if (view->root_tree) {
        wlr_scene_node_set_position(&view->root_tree->node, dx, dy);
    }
}

static void view_set_geo_size(struct woodland_view *view, int w, int h)
{
    view->anim.geo_w = w;
    view->anim.geo_h = h;
    view_apply_geo_size(view);
}

static void schedule_all_outputs(struct woodland_server *server)
{
    struct woodland_output *out;
    wl_list_for_each(out, &server->outputs, link)
    {
        if (out->wlr_output && out->wlr_output->enabled && !out->destroying) {
            wlr_output_schedule_frame(out->wlr_output);
        }
    }
}

void woodland_view_anim_begin_geometry(struct woodland_view *view, const struct wlr_box *from,
                                       const struct wlr_box *to)
{
    if (!view || !from || !to || !view->server || !view->server->config || !view->root_tree) {
        return;
    }
    const struct woodland_config_animation *a = &view->server->config->animation;
    bool want = a->enabled && a->geometry.enabled && a->geometry.duration_ms > 0 &&
                view->mapped && !woodland_view_is_fullscreen(view) &&
                (view->server->grabbed_view != view || view->anim.grab_commit) && from->width > 0 && from->height > 0 &&
                view->scene_tree && woodland_view_root_node(view)->enabled;
    /* 起点是“当前看到的位置”：旧逻辑位置 + 正在进行的偏移，中途再触发不跳变 */
    int dx0 = from->x + view->anim.geo_dx - to->x;
    int dy0 = from->y + view->anim.geo_dy - to->y;
    if (!want || (dx0 == 0 && dy0 == 0)) {
        if (view->anim.geometry.running || view->anim.geo_dx || view->anim.geo_dy) {
            view->anim.geometry.running = false;
            view_set_geo_offset(view, 0, 0);
        }
        return;
    }
    view->anim.geo_dx0 = dx0;
    view->anim.geo_dy0 = dy0;
    woodland_anim_tween_init(&view->anim.geometry, 0.0);
    woodland_anim_tween_begin(&view->anim.geometry, 1.0, a->geometry.duration_ms,
                              woodland_anim_now_ms());
    view->anim.driver = NULL;
    view_set_geo_offset(view, dx0, dy0);
    schedule_all_outputs(view->server);
}

void woodland_view_anim_settle_geometry(struct woodland_view *view)
{
    if (!view) {
        return;
    }
    view->anim.geometry.running = false;
    if (view->anim.geo_dx || view->anim.geo_dy) {
        view_set_geo_offset(view, 0, 0);
    }
}

/*
 * woodland_view_anim_begin_geometry() 的尺寸半边：内容尺寸从 (from_w, from_h)
 * 变到 (to_w, to_h)。与位置补间独立（docs/animation.md §3 二期草案第 1 点）。
 */
void woodland_view_anim_begin_resize(struct woodland_view *view, int from_w, int from_h,
                                     int to_w, int to_h)
{
    if (!view || !view->server || !view->server->config || !view->scene_tree) {
        return;
    }
    const struct woodland_config_animation *a = &view->server->config->animation;
    /* 起点是“当前看到的内容尺寸”：若上一轮补间还在跑就从其当前值接着走，不跳变 */
    int start_w = (view->anim.geo_w > 0) ? view->anim.geo_w : from_w;
    int start_h = (view->anim.geo_h > 0) ? view->anim.geo_h : from_h;
    bool want = a->enabled && a->geometry_resize.enabled && a->geometry_resize.duration_ms > 0 &&
                view->mapped && !woodland_view_is_fullscreen(view) &&
                /* 交互缩放进行中要求瞬时显示真实提交内容，只有松手提交才补间 */
                (view->server->grabbed_view != view || view->anim.grab_commit) &&
                start_w > 0 && start_h > 0 && to_w > 0 && to_h > 0 &&
                woodland_view_root_node(view)->enabled;
    if (!want || (start_w == to_w && start_h == to_h)) {
        woodland_view_anim_settle_resize(view);
        return;
    }
    view->anim.geo_w0 = start_w;
    view->anim.geo_h0 = start_h;
    view->anim.geo_w_target = to_w;
    view->anim.geo_h_target = to_h;
    woodland_anim_tween_init(&view->anim.geometry_resize, 0.0);
    woodland_anim_tween_begin(&view->anim.geometry_resize, 1.0, a->geometry_resize.duration_ms,
                              woodland_anim_now_ms());
    view->anim.driver = NULL;
    view_set_geo_size(view, start_w, start_h);
    schedule_all_outputs(view->server);
}

/* 尺寸补间的收尾半边：立即落到真实内容尺寸（<=0 表示不再拉伸，按真实显示）。 */
void woodland_view_anim_settle_resize(struct woodland_view *view)
{
    if (!view) {
        return;
    }
    view->anim.geometry_resize.running = false;
    if (view->anim.geo_w > 0 || view->anim.geo_h > 0) {
        view_set_geo_size(view, 0, 0);
    }
}

void woodland_view_anim_cancel(struct woodland_view *view)
{
    if (!view) {
        return;
    }
    view->anim.opacity.running = false;
    view->anim.hide_pending = false;
    if (!view->destroying) {
        /* 防止被取消的淡出在随后 remap（如 X11）时残留暗淡的边框/阴影/模糊 */
        woodland_ssd_set_opacity(view, 1.0f);
        woodland_effect_set_opacity(view, 1.0f);
    }
    view->anim.geometry.running = false;
    if (view->anim.geo_dx || view->anim.geo_dy) {
        view_set_geo_offset(view, 0, 0);
    }
    view->anim.geometry_resize.running = false;
    if (view->anim.geo_w > 0 || view->anim.geo_h > 0) {
        if (!view->destroying) {
            view_set_geo_size(view, 0, 0);
        } else {
            view->anim.geo_w = 0;
            view->anim.geo_h = 0;
        }
    }
    view->anim.driver = NULL;
}

void woodland_animation_output_destroyed(struct woodland_server *server,
                                         struct woodland_output *output)
{
    woodland_fade_output_destroyed(server, output);
    if (!server || !output || !server->views.next) {
        return;
    }
    bool orphaned = false;
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (view->anim.driver == output) {
            view->anim.driver = NULL;
            orphaned = orphaned || view->anim.opacity.running ||
                       view->anim.geometry.running || view->anim.geometry_resize.running;
        }
    }
    /* output 已从 server->outputs 摘链，这里只会排到存活的输出 */
    if (orphaned) {
        schedule_all_outputs(server);
    }
}

bool woodland_animation_active(const struct woodland_server *server)
{
    if (woodland_fade_active(server)) {
        return true;
    }
    if (!server || !server->views.next) {
        return false;
    }
    const struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (view->anim.opacity.running || view->anim.geometry.running ||
            view->anim.geometry_resize.running) {
            return true;
        }
    }
    return false;
}

bool woodland_animation_tick(struct woodland_server *server, struct woodland_output *output)
{
    if (!server || !output || !server->views.next || !server->config) {
        return false;
    }
    const struct woodland_config_animation *a = &server->config->animation;
    bool any = woodland_fade_tick(server, output);
    int64_t now = woodland_anim_now_ms();
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (!view->anim.opacity.running && !view->anim.geometry.running &&
            !view->anim.geometry_resize.running) {
            continue;
        }
        /* 一个 tween 只由一个输出的 frame 推进：先到先认领，其余输出跳过 */
        /*
         * driver 可能已被拔掉/禁用：此时它不会再来 frame，其余输出若一直跳过，
         * 淡入就永远停在中间值。失效就让当前输出接管。
         */
        if (view->anim.driver && (view->anim.driver->destroying || !view->anim.driver->wlr_output ||
                                  !view->anim.driver->wlr_output->enabled)) {
            view->anim.driver = NULL;
        }
        if (!view->anim.driver) {
            view->anim.driver = output;
        } else if (view->anim.driver != output) {
            any = true;
            continue;
        }
        if (view->anim.opacity.running) {
            woodland_anim_tween_tick(&view->anim.opacity, &a->curve, now);
            view_apply_opacity(view);
            if (!view->anim.opacity.running && view->anim.hide_pending) {
                /* 淡出结束：真正隐藏，并把 alpha 复位，下次显示/关闭动画时不残留 */
                view->anim.hide_pending = false;
                if (woodland_window_switcher_preview_view(server, NULL) != view) {
                    wlr_scene_node_set_enabled(woodland_view_root_node(view), false);
                }
                woodland_anim_tween_init(&view->anim.opacity, 1.0);
                view_apply_opacity(view);
                /* 静止光标下窗口刚消失：重算指针焦点，避免点击透给已藏窗口 */
                if (server->cursor && server->seat && server->scene) {
                    woodland_cursor_process_motion(server, 0);
                }
            }
        }
        if (view->anim.geometry.running) {
            woodland_anim_tween_tick(&view->anim.geometry, &a->geometry_curve, now);
            /* 进度可能过冲：偏移允许越过目标一点（弹性曲线），这是期望的观感 */
            double rest = view->anim.geometry.running ? 1.0 - view->anim.geometry.current : 0.0;
            view_set_geo_offset(view, (int)(view->anim.geo_dx0 * rest),
                                (int)(view->anim.geo_dy0 * rest));
        }
        if (view->anim.geometry_resize.running) {
            woodland_anim_tween_tick(&view->anim.geometry_resize, &a->geometry_resize_curve, now);
            if (!view->anim.geometry_resize.running) {
                /* 补间结束：统一复位客户端 buffer、SSD 与阴影/模糊 */
                view_set_geo_size(view, 0, 0);
            } else {
                /* 目标使用显式记录的请求内容尺寸，而非异步滞后的 content_box() */
                double t = woodland_anim_clamp(view->anim.geometry_resize.current, 0.0, 1.0);
                int w = view->anim.geo_w0 +
                        (int)lround((view->anim.geo_w_target - view->anim.geo_w0) * t);
                int h = view->anim.geo_h0 +
                        (int)lround((view->anim.geo_h_target - view->anim.geo_h0) * t);
                view_set_geo_size(view, w > 0 ? w : 1, h > 0 ? h : 1);
            }
        }
        if (!view->anim.opacity.running && !view->anim.geometry.running &&
            !view->anim.geometry_resize.running) {
            view->anim.driver = NULL;
        }
        any = true;
    }
    if (any && output->scene_output) {
        /*
         * 节点变更（set_position、dest_size、opacity、SSD、阴影、模糊及 scenefx
         * 内置的 blur 外扩）都会由 scene 自动上报局部 damage；这里仅调度下一帧
         * （与 mango request_fresh_all_monitors() 一致）。
         */
        wlr_output_schedule_frame(output->wlr_output);
    }
    return any;
}
