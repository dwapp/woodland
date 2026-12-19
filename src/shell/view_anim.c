// SPDX-License-Identifier: GPL-2.0-only
#include <wayland-server-core.h>
#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#include "cursor.h"
#include "effect.h"
#include "output.h"
#include "scene.h"
#include "ssd.h"
#include "view.h"
#include "view_anim.h"
#include "view_fade.h"
#include "window_switcher.h"
#include "woodland.h"
#include "woodland_config.h"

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
    int w, h; /* 目标渲染尺寸（像素） */
};

/*
 * 把 surface 当前的 buffer（不管是不是客户端已提交的新尺寸）拉伸进动画插值出的
 * 目标框。不等客户端重绘，不需要快照：客户端提交新 buffer 后，下一帧这里重新
 * 调用 set_dest_size 时会用新 buffer 的尺寸去配同一个目标框，自然顿替旧内容
 * （docs/animation.md §3 P1 二期草案第 2 点）。
 */
static void set_buffer_dest_size(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
    const struct geo_size_ctx *ctx = data;
    wlr_scene_buffer_set_dest_size(buffer, ctx->w, ctx->h);
    (void)sx;
    (void)sy;
}

static void view_apply_geo_size(struct woodland_view *view)
{
    if (!view->scene_tree || view->anim.geo_w <= 0 || view->anim.geo_h <= 0) {
        return;
    }
    struct geo_size_ctx ctx = {
        .w = view->anim.geo_w,
        .h = view->anim.geo_h,
    };
    wlr_scene_node_for_each_buffer(&view->scene_tree->node, set_buffer_dest_size, &ctx);
    /* 装饰跟着尺寸时间线自己的插值结果走，不是笼统的“同一个 factor”
     * （docs/animation.md §3 P1 二期草案第 3 点） */
    woodland_ssd_update_geometry(view, view->anim.geo_w, view->anim.geo_h);
}

void woodland_view_anim_sync_opacity(struct woodland_view *view)
{
    if (!view || !view->anim.opacity.running) {
        return;
    }
    view_apply_opacity(view);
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
 * woodland_view_anim_begin_geometry() 的尺寸半边：外框尺寸从 from 变到 to。
 * 与位置补间独立：两者可以其中一个关闭而另一个照跑（docs/animation.md §3 二期草案第 1 点）。
 */
void woodland_view_anim_begin_resize(struct woodland_view *view, const struct wlr_box *from,
                                     const struct wlr_box *to)
{
    if (!view || !from || !to || !view->server || !view->server->config || !view->scene_tree) {
        return;
    }
    const struct woodland_config_animation *a = &view->server->config->animation;
    bool want = a->enabled && a->geometry_resize.enabled && a->geometry_resize.duration_ms > 0 &&
                view->mapped && !woodland_view_is_fullscreen(view) &&
                /* 交互缩放进行中要求瞬时显示真实提交内容，只有松手提交才补间 */
                (view->server->grabbed_view != view || view->anim.grab_commit) &&
                from->width > 0 && from->height > 0 && to->width > 0 && to->height > 0 &&
                woodland_view_root_node(view)->enabled;
    if (!want || (from->width == to->width && from->height == to->height)) {
        if (view->anim.geometry_resize.running || view->anim.geo_w > 0 || view->anim.geo_h > 0) {
            view->anim.geometry_resize.running = false;
            view_set_geo_size(view, 0, 0);
        }
        return;
    }
    /* 起点是“当前看到的尺寸”：若上一轮补间还在跑就从其当前值接着走，不跳变 */
    view->anim.geo_w0 = (view->anim.geo_w > 0) ? view->anim.geo_w : from->width;
    view->anim.geo_h0 = (view->anim.geo_h > 0) ? view->anim.geo_h : from->height;
    woodland_anim_tween_init(&view->anim.geometry_resize, 0.0);
    woodland_anim_tween_begin(&view->anim.geometry_resize, 1.0, a->geometry_resize.duration_ms,
                              woodland_anim_now_ms());
    view->anim.driver = NULL;
    view_set_geo_size(view, view->anim.geo_w0, view->anim.geo_h0);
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
        view_set_geo_size(view, 0, 0);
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
            /* 目标尺寸是当前内容尺寸本身：逻辑尺寸早已落到位，这里只补足展示尺寸 */
            struct wlr_box content;
            woodland_view_content_box(view, &content);
            double t = woodland_anim_clamp(view->anim.geometry_resize.current, 0.0, 1.0);
            int w = view->anim.geo_w0 + (int)((content.width - view->anim.geo_w0) * t);
            int h = view->anim.geo_h0 + (int)((content.height - view->anim.geo_h0) * t);
            if (!view->anim.geometry_resize.running) {
                /* 补间结束：不再拉伸，按真实内容尺寸显示 */
                view_set_geo_size(view, 0, 0);
            } else {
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
        /* 整屏 damage：局部化列入二期（见 docs/animation.md §4.5） */
        wlr_damage_ring_add_whole(&output->scene_output->damage_ring);
        wlr_output_schedule_frame(output->wlr_output);
    }
    return any;
}
