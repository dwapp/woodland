// SPDX-License-Identifier: GPL-2.0-only
#include <stdlib.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#include "anim.h"
#include "config.h"
#include "output.h"
#include "scene.h"
#include "view.h"
#include "view_fade.h"
#include "woodland.h"
#include "woodland_config.h"

struct woodland_fade {
    struct wl_list link; /* server->fadeouts */
    struct wlr_scene_tree *tree;
    struct wl_listener destroy;
    struct woodland_anim_tween opacity;
    float *bases; /* 每个复制 buffer 快照时的 opacity，与遍历顺序一一对应 */
    int nbases;
    struct woodland_output *driver;
};

static bool fade_point_accepts_input(struct wlr_scene_buffer *buffer, double *sx, double *sy)
{
    (void)buffer;
    (void)sx;
    (void)sy;
    return false;
}

static void fade_handle_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct woodland_fade *fade = wl_container_of(listener, fade, destroy);
    wl_list_remove(&fade->destroy.link);
    wl_list_remove(&fade->link);
    free(fade->bases);
    free(fade);
}

static bool node_effectively_enabled(const struct wlr_scene_node *node)
{
    for (const struct wlr_scene_node *n = node; n; n = n->parent ? &n->parent->node : NULL) {
        if (!n->enabled) {
            return false;
        }
    }
    return true;
}

/* 递归复制 buffer 节点；tree 节点保留层级与相对偏移。返回复制的 buffer 数。 */
struct snap_ctx {
    float *bases;
    int n, cap;
};

static int snapshot_node(struct wlr_scene_node *src, struct wlr_scene_tree *dst_parent,
                         struct snap_ctx *ctx)
{
    if (!src->enabled) {
        return 0;
    }
    if (src->type == WLR_SCENE_NODE_TREE) {
        struct wlr_scene_tree *dst = wlr_scene_tree_create(dst_parent);
        if (!dst) {
            return 0;
        }
        wlr_scene_node_set_position(&dst->node, src->x, src->y);
        int n = 0;
        struct wlr_scene_node *child;
        wl_list_for_each(child, &wlr_scene_tree_from_node(src)->children, link)
        {
            n += snapshot_node(child, dst, ctx);
        }
        if (n == 0) {
            wlr_scene_node_destroy(&dst->node);
        }
        return n;
    }
    if (src->type != WLR_SCENE_NODE_BUFFER) {
        return 0;
    }
    struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(src);
    if (sb->opacity <= 0.0f) {
        return 0;
    }
    struct wlr_buffer *buf = sb->buffer;
    if (!buf) {
        struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(sb);
        if (ss && ss->surface && ss->surface->buffer) {
            buf = &ss->surface->buffer->base;
        }
    }
    if (!buf) {
        return 0;
    }
    struct wlr_scene_buffer *copy = wlr_scene_buffer_create(dst_parent, buf);
    if (!copy) {
        return 0;
    }
    wlr_scene_node_set_position(&copy->node, src->x, src->y);
    wlr_scene_buffer_set_dest_size(copy, sb->dst_width, sb->dst_height);
    wlr_scene_buffer_set_source_box(copy, &sb->src_box);
    wlr_scene_buffer_set_transform(copy, sb->transform);
    wlr_scene_buffer_set_filter_mode(copy, sb->filter_mode);
#if WOODLAND_HAVE_EFFECTS
    wlr_scene_buffer_set_corner_radii(copy, sb->corners);
#endif
    copy->point_accepts_input = fade_point_accepts_input;
    /* 记下此刻实际显示的 opacity（含客户端 alpha-modifier 与进行中的淡入），淡出从它起步 */
    if (ctx->n == ctx->cap) {
        int cap = ctx->cap ? ctx->cap * 2 : 16;
        float *nb = realloc(ctx->bases, (size_t)cap * sizeof(*nb));
        if (!nb) {
            wlr_scene_node_destroy(&copy->node);
            return 0;
        }
        ctx->bases = nb;
        ctx->cap = cap;
    }
    ctx->bases[ctx->n++] = sb->opacity;
    wlr_scene_buffer_set_opacity(copy, sb->opacity);
    return 1;
}

struct fade_opacity_ctx {
    const struct woodland_fade *fade;
    float factor;
    int i;
};

static void fade_set_opacity(struct wlr_scene_buffer *buffer, int sx, int sy, void *data)
{
    (void)sx;
    (void)sy;
    struct fade_opacity_ctx *ctx = data;
    float base = ctx->i < ctx->fade->nbases ? ctx->fade->bases[ctx->i] : 1.0f;
    ctx->i++;
    wlr_scene_buffer_set_opacity(buffer, base * ctx->factor);
}

static void fade_apply(struct woodland_fade *fade)
{
    double f = woodland_anim_clamp(fade->opacity.current, 0.0, 1.0);
    struct fade_opacity_ctx ctx = {.fade = fade, .factor = (float)f};
    wlr_scene_node_for_each_buffer(&fade->tree->node, fade_set_opacity, &ctx);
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

void woodland_view_fade_close_begin(struct woodland_view *view)
{
    if (!view || !view->server || !view->server->config || !view->root_tree || !view->mapped ||
        view->destroying) {
        return;
    }
    struct woodland_server *server = view->server;
    const struct woodland_config_animation *a = &server->config->animation;
    if (!a->enabled || !a->close.enabled || a->close.duration_ms == 0 || !server->fadeouts.next) {
        return;
    }
    struct wlr_scene_node *root = woodland_view_root_node(view);
    /* 不可见（最小化/后台工作区）的窗口没有可淡出的画面 */
    if (woodland_view_is_minimized(view) || !node_effectively_enabled(root)) {
        return;
    }
    /* 快照紧挨在源 root_tree 旁边（同一父节点）：置顶窗口等层级关系自然保留 */
    struct wlr_scene_tree *layer = root->parent;
    if (!layer) {
        return;
    }
    struct woodland_fade *fade = calloc(1, sizeof(*fade));
    if (!fade) {
        return;
    }
    fade->tree = wlr_scene_tree_create(layer);
    if (!fade->tree) {
        free(fade);
        return;
    }
    /* 先关掉再建，建完一次性打开：避免半成品被渲染 */
    wlr_scene_node_set_enabled(&fade->tree->node, false);
    wlr_scene_node_place_above(&fade->tree->node, root);
    /* 父节点相对坐标，含此刻的动画渲染偏移 */
    wlr_scene_node_set_position(&fade->tree->node, root->x, root->y);
    struct snap_ctx ctx = {0};
    int copied = 0;
    struct wlr_scene_node *child;
    wl_list_for_each(child, &view->root_tree->children, link)
    {
        copied += snapshot_node(child, fade->tree, &ctx);
    }
    if (copied == 0) {
        wlr_scene_node_destroy(&fade->tree->node);
        free(ctx.bases);
        free(fade);
        return;
    }
    fade->bases = ctx.bases;
    fade->nbases = ctx.n;
    fade->destroy.notify = fade_handle_destroy;
    wl_signal_add(&fade->tree->node.events.destroy, &fade->destroy);
    wl_list_insert(&server->fadeouts, &fade->link);
    woodland_anim_tween_init(&fade->opacity, 1.0);
    woodland_anim_tween_begin(&fade->opacity, 0.0, a->close.duration_ms, woodland_anim_now_ms());
    /*
     * 节点仍 disabled，wlr_scene_node_for_each_buffer 会跳过它，无需调 fade_apply()；
     * snapshot_node 已把每个克隆 buffer 的 opacity 设为初始值 sb->opacity（= base * 1.0）。
     */
    wlr_scene_node_set_enabled(&fade->tree->node, true);
    schedule_all_outputs(server);
}

bool woodland_fade_tick(struct woodland_server *server, struct woodland_output *output)
{
    if (!server || !output || !server->fadeouts.next || !server->config) {
        return false;
    }
    const struct woodland_config_animation *a = &server->config->animation;
    bool any = false;
    int64_t now = woodland_anim_now_ms();
    struct woodland_fade *fade, *tmp;
    wl_list_for_each_safe(fade, tmp, &server->fadeouts, link)
    {
        if (fade->driver && (fade->driver->destroying || !fade->driver->wlr_output ||
                             !fade->driver->wlr_output->enabled)) {
            fade->driver = NULL;
        }
        if (!fade->driver) {
            fade->driver = output;
        } else if (fade->driver != output) {
            any = true;
            continue;
        }
        woodland_anim_tween_tick(&fade->opacity, &a->curve, now);
        if (!fade->opacity.running) {
            /* 销毁节点会触发 destroy 监听器，由它摘链并释放 */
            wlr_scene_node_destroy(&fade->tree->node);
            continue;
        }
        fade_apply(fade);
        any = true;
    }
    return any;
}

bool woodland_fade_active(const struct woodland_server *server)
{
    return server && server->fadeouts.next && !wl_list_empty(&server->fadeouts);
}

void woodland_fade_output_destroyed(struct woodland_server *server, struct woodland_output *output)
{
    if (!server || !output || !server->fadeouts.next) {
        return;
    }
    bool orphaned = false;
    struct woodland_fade *fade;
    wl_list_for_each(fade, &server->fadeouts, link)
    {
        if (fade->driver == output) {
            fade->driver = NULL;
            orphaned = true;
        }
    }
    if (orphaned) {
        schedule_all_outputs(server);
    }
}
