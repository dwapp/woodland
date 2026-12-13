// SPDX-License-Identifier: GPL-2.0-only
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#include "output.h"
#include "scene.h"
#include "view.h"
#include "view_anim.h"
#include "woodland.h"
#include "woodland_config.h"

/* 基础 alpha：协议设过窗口不透明度就用它，否则 1（动画在其上相乘）。 */
static float view_base_alpha(const struct woodland_view *view)
{
    const struct woodland_config *cfg = view->server ? view->server->config : NULL;
    if (cfg && cfg->appearance.opacity_set) {
        return (float)woodland_anim_clamp(cfg->appearance.window_opacity, 0.0, 1.0);
    }
    return 1.0f;
}

struct opacity_ctx {
    float alpha;
};

static void set_buffer_opacity(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
    const struct opacity_ctx *ctx = data;
    wlr_scene_buffer_set_opacity(buffer, ctx->alpha);
    (void)sx;
    (void)sy;
}

static void view_apply_opacity(struct woodland_view *view)
{
    if (!view->scene_tree) {
        return;
    }
    struct opacity_ctx ctx = {.alpha = view_base_alpha(view) * (float)view->anim.opacity.current};
    wlr_scene_node_for_each_buffer(&view->scene_tree->node, set_buffer_opacity, &ctx);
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
    if (!view->scene_tree->node.enabled) {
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

void woodland_view_anim_cancel(struct woodland_view *view)
{
    if (!view) {
        return;
    }
    view->anim.opacity.running = false;
    view->anim.driver = NULL;
}

bool woodland_animation_active(const struct woodland_server *server)
{
    if (!server || !server->views.next) {
        return false;
    }
    const struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (view->anim.opacity.running) {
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
    bool any = false;
    int64_t now = woodland_anim_now_ms();
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        if (!view->anim.opacity.running) {
            continue;
        }
        /* 一个 tween 只由一个输出的 frame 推进：先到先认领，其余输出跳过 */
        if (!view->anim.driver) {
            view->anim.driver = output;
        } else if (view->anim.driver != output) {
            any = true;
            continue;
        }
        woodland_anim_tween_tick(&view->anim.opacity, &a->curve, now);
        view_apply_opacity(view);
        if (!view->anim.opacity.running) {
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
