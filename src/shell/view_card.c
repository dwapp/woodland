// SPDX-License-Identifier: GPL-2.0-only
/*
 * 单个窗口预览卡片：场景子树、缩略图采集与重绘。
 *
 * 布局（网格、拖拽、选中索引）留在 multitask_view.c；这里只处理“一张卡片
 * 自己长什么样、缩略图怎么来”。卡片不依赖多任务视图，后续 Alt+Tab 或
 * 任务栏预览可以按同样的接口复用。
 */
#include "config.h"

#include <cairo.h>
#include <drm_fourcc.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/render/allocator.h>
#include <wlr/render/drm_format_set.h>
#include <wlr/render/pass.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/box.h>

#include "icon.h"
#include "output.h"
#include "scene.h"
#include "ui.h"
#include "view.h"
#include "view_card.h"
#include "woodland.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define CARD_HEADER_H 36
#define CARD_PADDING 8
#define CARD_CLOSE_SIZE 22
#define CARD_ICON_SIZE 20
#define CARD_RADIUS 10.0
#define CARD_THUMB_RADIUS 6.0

struct card_surface_watch {
    struct wl_list link; /* card->surface_watches */
    struct woodland_view_card *card;
    struct wlr_surface *surface;
    struct wl_listener commit;
    struct wl_listener new_subsurface;
    struct wl_listener destroy;
};

struct woodland_view_card {
    struct woodland_server *server;
    struct woodland_view *view;
    /* 只用于挑缩略图渲染格式；可为 NULL，创建后不再变 */
    struct woodland_output *output;
    struct wlr_scene_tree *tree;
    struct wlr_scene_buffer *frame_buffer;
    struct wlr_scene_buffer *thumb_buffer;
    struct wlr_scene_buffer *icon_buffer;
    struct wl_list surface_watches; /* struct card_surface_watch.link */

    struct wlr_box box;       /* 相对 parent（卡片外框） */
    struct wlr_box thumb_box; /* 相对 card->tree */
    struct wlr_box close_box; /* 相对 card->tree */
    float scale;

    bool selected;
    bool hovered;
    bool close_hovered;
    bool dirty;
    float opacity;

    void (*on_dirty)(struct woodland_view_card *card, void *data);
    void *on_dirty_data;
};

/* ==================== 离屏缩略图渲染 ==================== */

struct card_temp_tex {
    struct wlr_texture *textures[32];
    int count;
};

static bool card_tree_has_client_buffer(struct wlr_scene_node *node)
{
    if (!node) {
        return false;
    }
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
        return sb && sb->buffer != NULL && wlr_scene_surface_try_from_buffer(sb) != NULL;
    }
    if (node->type == WLR_SCENE_NODE_TREE) {
        struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
        struct wlr_scene_node *child;
        wl_list_for_each(child, &tree->children, link) {
            if (card_tree_has_client_buffer(child)) {
                return true;
            }
        }
    }
    return false;
}

static void card_render_scene_node(struct wlr_renderer *renderer, struct wlr_render_pass *pass,
                                   struct wlr_scene_node *node, int x, int y,
                                   double sx, double sy, struct card_temp_tex *temps)
{
    if (!node) {
        return;
    }
    switch (node->type) {
    case WLR_SCENE_NODE_TREE: {
        struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
        struct wlr_scene_node *child;
        wl_list_for_each(child, &tree->children, link) {
            if (!child->enabled) {
                continue;
            }
            card_render_scene_node(renderer, pass, child, x + child->x, y + child->y, sx, sy,
                                   temps);
        }
        break;
    }
    case WLR_SCENE_NODE_BUFFER: {
        struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
        if (!scene_buffer || !scene_buffer->buffer ||
            !wlr_scene_surface_try_from_buffer(scene_buffer)) {
            break;
        }
        struct wlr_texture *texture = NULL;
        struct wlr_client_buffer *client_buffer = wlr_client_buffer_get(scene_buffer->buffer);
        if (client_buffer) {
            texture = client_buffer->texture;
        }
        if (!texture && renderer && temps && temps->count < 32) {
            texture = wlr_texture_from_buffer(renderer, scene_buffer->buffer);
            if (texture) {
                temps->textures[temps->count++] = texture;
            }
        }
        if (!texture) {
            break;
        }
        int dst_w = scene_buffer->dst_width > 0 ? scene_buffer->dst_width : (int)texture->width;
        int dst_h = scene_buffer->dst_height > 0 ? scene_buffer->dst_height : (int)texture->height;
        if (dst_w <= 0 || dst_h <= 0) {
            break;
        }
        int bx = (int)lround((double)x * sx);
        int by = (int)lround((double)y * sy);
        int bw = (int)ceil((double)(x + dst_w) * sx) - bx;
        int bh = (int)ceil((double)(y + dst_h) * sy) - by;
        if (bw <= 0 || bh <= 0) {
            break;
        }
        wlr_render_pass_add_texture(pass, &(struct wlr_render_texture_options){
            .texture = texture,
            .src_box = scene_buffer->src_box,
            .dst_box = {
                .x = bx,
                .y = by,
                .width = bw,
                .height = bh,
            },
            .transform = scene_buffer->transform,
            .filter_mode = WLR_SCALE_FILTER_BILINEAR,
        });
        break;
    }
    default:
        break;
    }
}

static const struct wlr_drm_format *card_pick_render_format(struct woodland_server *server,
                                                            struct woodland_output *output)
{
    if (server && server->renderer) {
        const struct wlr_drm_format_set *formats = wlr_renderer_get_texture_formats(
            server->renderer, server->renderer->render_buffer_caps);
        if (formats) {
            static const uint32_t candidates[] = {
                DRM_FORMAT_ARGB8888,
                DRM_FORMAT_XRGB8888,
                DRM_FORMAT_ABGR8888,
                DRM_FORMAT_XBGR8888,
            };
            for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
                const struct wlr_drm_format *fmt = wlr_drm_format_set_get(formats, candidates[i]);
                if (fmt) {
                    return fmt;
                }
            }
        }
    }
    if (output && output->wlr_output && output->wlr_output->swapchain) {
        return &output->wlr_output->swapchain->format;
    }
    return NULL;
}

static void card_fit_box_within(int src_w, int src_h, const struct wlr_box *bounds,
                                struct wlr_box *out)
{
    if (!bounds || !out || src_w <= 0 || src_h <= 0 || bounds->width <= 0 ||
        bounds->height <= 0) {
        if (out) {
            *out = (struct wlr_box){0};
        }
        return;
    }
    double scale_x = (double)bounds->width / (double)src_w;
    double scale_y = (double)bounds->height / (double)src_h;
    double scale = scale_x < scale_y ? scale_x : scale_y;
    if (scale > 1.0) {
        scale = 1.0;
    }
    int w = (int)round((double)src_w * scale);
    int h = (int)round((double)src_h * scale);
    if (w < 1) {
        w = 1;
    }
    if (h < 1) {
        h = 1;
    }
    out->width = w;
    out->height = h;
    out->x = bounds->x + (bounds->width - w) / 2;
    out->y = bounds->y + (bounds->height - h) / 2;
}

/* 把 view 的实时表面树渲染成缩略图；失败返回 NULL。fitted 是卡片内坐标。 */
static struct wlr_buffer *card_render_thumbnail(struct woodland_view_card *card,
                                                struct wlr_box *fitted)
{
    if (!card || !card->server || !card->view || !card->view->scene_tree) {
        return NULL;
    }
    struct woodland_server *server = card->server;
    if (!server->renderer || !server->allocator) {
        return NULL;
    }
    if (!card_tree_has_client_buffer(&card->view->scene_tree->node)) {
        return NULL;
    }

    struct wlr_box content = {0};
    woodland_view_content_box(card->view, &content);
    if (content.width <= 0 || content.height <= 0) {
        return NULL;
    }

    struct wlr_box box = {0};
    card_fit_box_within(content.width, content.height, &card->thumb_box, &box);
    if (box.width <= 0 || box.height <= 0) {
        return NULL;
    }
    if (fitted) {
        *fitted = box;
    }

    float scale = card->scale > 0.0f ? card->scale : 1.0f;
    int buf_w = (int)ceil((double)box.width * scale);
    int buf_h = (int)ceil((double)box.height * scale);
    if (buf_w <= 0 || buf_h <= 0) {
        return NULL;
    }

    const struct wlr_drm_format *format = card_pick_render_format(server, card->output);
    if (!format) {
        return NULL;
    }

    struct wlr_buffer *buffer =
        wlr_allocator_create_buffer(server->allocator, buf_w, buf_h, format);
    if (!buffer) {
        return NULL;
    }

    struct wlr_render_pass *pass = wlr_renderer_begin_buffer_pass(server->renderer, buffer, NULL);
    if (!pass) {
        wlr_buffer_drop(buffer);
        return NULL;
    }

    wlr_render_pass_add_rect(pass, &(struct wlr_render_rect_options){
        .box = {0, 0, buf_w, buf_h},
        .color = {0.0f, 0.0f, 0.0f, 0.0f},
        .blend_mode = WLR_RENDER_BLEND_MODE_NONE,
    });

    struct card_temp_tex temps = {0};
    double sx = (double)buf_w / content.width;
    double sy = (double)buf_h / content.height;
    /* view->scene_tree 原点即内容原点，只累计子节点的相对偏移（见 AGENTS.md 约束 3） */
    card_render_scene_node(server->renderer, pass, &card->view->scene_tree->node,
                           -content.x, -content.y, sx, sy, &temps);

    bool ok = wlr_render_pass_submit(pass);
    for (int i = 0; i < temps.count; i++) {
        wlr_texture_destroy(temps.textures[i]);
    }
    if (!ok) {
        wlr_buffer_drop(buffer);
        return NULL;
    }
    return buffer;
}

/* ==================== 卡片绘制 ==================== */

static bool card_has_live_thumb(const struct woodland_view_card *card)
{
    return card->thumb_buffer && card->thumb_buffer->node.enabled;
}

static void card_render_frame(struct woodland_view_card *card, bool has_live_thumb)
{
    if (!card || !card->tree) {
        return;
    }
    float scale = card->scale > 0.0f ? card->scale : 1.0f;
    int w = card->box.width;
    int h = card->box.height;
    int px_w = (int)ceil(w * scale);
    int px_h = (int)ceil(h * scale);
    if (px_w <= 0 || px_h <= 0) {
        return;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px_w, px_h);
    cairo_surface_set_device_scale(surf, scale, scale);
    cairo_t *cr = cairo_create(surf);

    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    bool is_selected = card->selected;
    bool is_hovered = card->hovered;
    bool close_hovered = card->close_hovered;
    double ar, ag, ab;
    woodland_ui_accent_rgb(card->server->config, &ar, &ag, &ab);

    /* 1. 卡片底板 */
    woodland_ui_rounded_rect(cr, 1.5, 1.5, w - 3.0, h - 3.0, CARD_RADIUS);
    if (is_selected) {
        cairo_set_source_rgba(cr, 0.18, 0.21, 0.27, 0.95);
    } else if (is_hovered) {
        cairo_set_source_rgba(cr, 0.16, 0.18, 0.24, 0.92);
    } else {
        cairo_set_source_rgba(cr, 0.13, 0.15, 0.20, 0.90);
    }
    cairo_fill(cr);

    /* 2. 缩略图内衬区域 */
    woodland_ui_rounded_rect(cr, card->thumb_box.x, card->thumb_box.y,
                             card->thumb_box.width, card->thumb_box.height,
                             CARD_THUMB_RADIUS);
    cairo_set_source_rgba(cr, 0.08, 0.09, 0.12, 0.85);
    cairo_fill(cr);

    /* 无实时表面缓冲（如单测或空 surface）时画一个简洁的窗口轮廓占位 */
    if (!has_live_thumb && card->thumb_box.width > 24 && card->thumb_box.height > 24) {
        double pw = card->thumb_box.width * 0.6;
        double ph = card->thumb_box.height * 0.6;
        double px = card->thumb_box.x + (card->thumb_box.width - pw) / 2.0;
        double py = card->thumb_box.y + (card->thumb_box.height - ph) / 2.0;
        woodland_ui_rounded_rect(cr, px, py, pw, ph, 5.0);
        cairo_set_source_rgba(cr, 0.22, 0.26, 0.34, 0.65);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.15);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
    }

    /* 3. 顶部标题文字 */
    const char *title =
        (card->view && card->view->title && card->view->title[0])
            ? card->view->title
            : ((card->view && card->view->app_id && card->view->app_id[0])
                   ? card->view->app_id
                   : (woodland_ui_is_zh_locale() ? "未命名窗口" : "Untitled"));

    int text_left = CARD_PADDING + CARD_ICON_SIZE + 8;
    int text_right = w - CARD_PADDING - CARD_CLOSE_SIZE - 8;
    int max_text_w = text_right - text_left;
    if (max_text_w > 10) {
        PangoLayout *layout = pango_cairo_create_layout(cr);
        PangoFontDescription *desc =
            pango_font_description_from_string(woodland_ui_font_desc(card->server->config));
        if (desc) {
            pango_layout_set_font_description(layout, desc);
            pango_font_description_free(desc);
        }
        pango_layout_set_width(layout, max_text_w * PANGO_SCALE);
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        pango_layout_set_single_paragraph_mode(layout, true);
        pango_layout_set_text(layout, title, -1);

        int tw = 0, th = 0;
        pango_layout_get_pixel_size(layout, &tw, &th);
        cairo_set_source_rgba(cr, 0.95, 0.96, 0.98, 0.96);
        cairo_move_to(cr, text_left, (CARD_HEADER_H - th) / 2.0);
        pango_cairo_show_layout(cr, layout);
        g_object_unref(layout);
    }

    /* 4. 右上角关闭按钮 */
    double cx = card->close_box.x + card->close_box.width / 2.0;
    double cy = card->close_box.y + card->close_box.height / 2.0;
    double cr_rad = card->close_box.width / 2.0;
    cairo_arc(cr, cx, cy, cr_rad, 0, 2.0 * M_PI);
    if (close_hovered) {
        cairo_set_source_rgba(cr, 0.90, 0.28, 0.28, 0.95);
    } else if (is_selected || is_hovered) {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.08);
    }
    cairo_fill(cr);

    double cross = 4.0;
    cairo_set_source_rgba(cr, 0.96, 0.97, 0.99,
                          (close_hovered || is_selected || is_hovered) ? 0.95 : 0.65);
    cairo_set_line_width(cr, 1.6);
    cairo_move_to(cr, cx - cross, cy - cross);
    cairo_line_to(cr, cx + cross, cy + cross);
    cairo_move_to(cr, cx + cross, cy - cross);
    cairo_line_to(cr, cx - cross, cy + cross);
    cairo_stroke(cr);

    /* 5. 外框高亮描边 */
    woodland_ui_rounded_rect(cr, 1.5, 1.5, w - 3.0, h - 3.0, CARD_RADIUS);
    if (is_selected) {
        cairo_set_source_rgba(cr, ar, ag, ab, 0.95);
        cairo_set_line_width(cr, 2.5);
    } else if (is_hovered) {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.38);
        cairo_set_line_width(cr, 1.5);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
        cairo_set_line_width(cr, 1.0);
    }
    cairo_stroke(cr);

    cairo_destroy(cr);

    struct wlr_buffer *buf = woodland_ui_wrap_cairo_surface(surf, px_w, px_h);
    if (!buf) {
        return;
    }
    if (!card->frame_buffer) {
        card->frame_buffer = wlr_scene_buffer_create(card->tree, buf);
    } else {
        wlr_scene_buffer_set_buffer(card->frame_buffer, buf);
    }
    if (card->frame_buffer) {
        wlr_scene_buffer_set_dest_size(card->frame_buffer, w, h);
        wlr_scene_node_set_position(&card->frame_buffer->node, 0, 0);
    }
    wlr_buffer_drop(buf);
}

/* ==================== surface commit 监听 ==================== */

static void card_watch_remove(struct card_surface_watch *w)
{
    if (!w) {
        return;
    }
    if (w->commit.link.prev) {
        wl_list_remove(&w->commit.link);
    }
    if (w->new_subsurface.link.prev) {
        wl_list_remove(&w->new_subsurface.link);
    }
    if (w->destroy.link.prev) {
        wl_list_remove(&w->destroy.link);
    }
    wl_list_remove(&w->link);
    free(w);
}

static void card_mark_dirty(struct woodland_view_card *card)
{
    if (!card || card->dirty) {
        return;
    }
    card->dirty = true;
    if (card->on_dirty) {
        card->on_dirty(card, card->on_dirty_data);
    }
}

static void card_handle_surface_commit(struct wl_listener *listener, void *data)
{
    (void)data;
    struct card_surface_watch *w = wl_container_of(listener, w, commit);
    card_mark_dirty(w->card);
}

static void card_watch_surface(struct woodland_view_card *card, struct wlr_surface *surface);

static void card_handle_surface_destroy(struct wl_listener *listener, void *data);

static void card_handle_new_subsurface(struct wl_listener *listener, void *data)
{
    struct card_surface_watch *w = wl_container_of(listener, w, new_subsurface);
    struct wlr_subsurface *sub = data;
    if (w->card && sub && sub->surface) {
        card_watch_surface(w->card, sub->surface);
    }
}

static void card_handle_surface_destroy(struct wl_listener *listener, void *data)
{
    (void)data;
    struct card_surface_watch *w = wl_container_of(listener, w, destroy);
    card_watch_remove(w);
}

static void card_watch_surface(struct woodland_view_card *card, struct wlr_surface *surface)
{
    if (!card || !surface) {
        return;
    }
    struct card_surface_watch *existing;
    wl_list_for_each(existing, &card->surface_watches, link) {
        if (existing->surface == surface) {
            return;
        }
    }
    struct card_surface_watch *w = calloc(1, sizeof(*w));
    if (!w) {
        return;
    }
    w->card = card;
    w->surface = surface;
    w->commit.notify = card_handle_surface_commit;
    wl_signal_add(&surface->events.commit, &w->commit);
    w->new_subsurface.notify = card_handle_new_subsurface;
    wl_signal_add(&surface->events.new_subsurface, &w->new_subsurface);
    w->destroy.notify = card_handle_surface_destroy;
    wl_signal_add(&surface->events.destroy, &w->destroy);
    wl_list_insert(&card->surface_watches, &w->link);

    /* 递归监听已有 subsurface（含异步 desynchronized 视频子表面） */
    if (surface->current.subsurfaces_below.next) {
        struct wlr_subsurface *sub;
        wl_list_for_each(sub, &surface->current.subsurfaces_below, current.link) {
            card_watch_surface(card, sub->surface);
        }
    }
    if (surface->current.subsurfaces_above.next) {
        struct wlr_subsurface *sub;
        wl_list_for_each(sub, &surface->current.subsurfaces_above, current.link) {
            card_watch_surface(card, sub->surface);
        }
    }
}

/* ==================== 生命周期 ==================== */

static void card_update_geometry(struct woodland_view_card *card, const struct wlr_box *box)
{
    card->box = *box;
    card->thumb_box = (struct wlr_box){
        .x = CARD_PADDING,
        .y = CARD_HEADER_H,
        .width = box->width - 2 * CARD_PADDING,
        .height = box->height - CARD_HEADER_H - CARD_PADDING,
    };
    card->close_box = (struct wlr_box){
        .x = box->width - CARD_PADDING - CARD_CLOSE_SIZE,
        .y = (CARD_HEADER_H - CARD_CLOSE_SIZE) / 2,
        .width = CARD_CLOSE_SIZE,
        .height = CARD_CLOSE_SIZE,
    };
    if (card->tree) {
        wlr_scene_node_set_position(&card->tree->node, box->x, box->y);
    }
}

struct woodland_view_card *woodland_view_card_create(
    struct woodland_server *server, struct wlr_scene_tree *parent,
    struct woodland_view *view, const struct wlr_box *box, float scale,
    struct woodland_output *output,
    void (*on_dirty)(struct woodland_view_card *card, void *data), void *on_dirty_data)
{
    if (!server || !parent || !view || !box || box->width <= 0 || box->height <= 0) {
        return NULL;
    }
    struct woodland_view_card *card = calloc(1, sizeof(*card));
    if (!card) {
        return NULL;
    }
    card->server = server;
    card->view = view;
    card->scale = scale > 0.0f ? scale : 1.0f;
    card->output = output;
    card->opacity = 1.0f;
    card->on_dirty = on_dirty;
    card->on_dirty_data = on_dirty_data;
    wl_list_init(&card->surface_watches);

    card->tree = wlr_scene_tree_create(parent);
    if (!card->tree) {
        free(card);
        return NULL;
    }
    card_update_geometry(card, box);

    struct wlr_box fitted = {0};
    struct wlr_buffer *thumb = card_render_thumbnail(card, &fitted);
    card_render_frame(card, thumb != NULL);
    if (thumb) {
        card->thumb_buffer = wlr_scene_buffer_create(card->tree, thumb);
        if (card->thumb_buffer) {
            wlr_scene_buffer_set_dest_size(card->thumb_buffer, fitted.width, fitted.height);
            wlr_scene_node_set_position(&card->thumb_buffer->node, fitted.x, fitted.y);
            wlr_scene_buffer_set_opacity(card->thumb_buffer, card->opacity);
            if (card->frame_buffer) {
                wlr_scene_node_place_above(&card->thumb_buffer->node,
                                           &card->frame_buffer->node);
            }
        }
        wlr_buffer_drop(thumb);
    }

    struct wlr_buffer *icon =
        woodland_ssd_get_icon_buffer(card->view, CARD_ICON_SIZE, card->scale);
    if (icon) {
        card->icon_buffer = wlr_scene_buffer_create(card->tree, icon);
        if (card->icon_buffer) {
            wlr_scene_buffer_set_dest_size(card->icon_buffer, CARD_ICON_SIZE, CARD_ICON_SIZE);
            wlr_scene_node_set_position(&card->icon_buffer->node, CARD_PADDING,
                                        (CARD_HEADER_H - CARD_ICON_SIZE) / 2);
            wlr_scene_buffer_set_opacity(card->icon_buffer, card->opacity);
        }
    }

    struct wlr_surface *surface = woodland_view_surface(card->view);
    if (surface) {
        card_watch_surface(card, surface);
    }
    return card;
}

void woodland_view_card_destroy(struct woodland_view_card *card)
{
    if (!card) {
        return;
    }
    struct card_surface_watch *w, *tmp;
    wl_list_for_each_safe(w, tmp, &card->surface_watches, link) {
        card_watch_remove(w);
    }
    if (card->tree) {
        wlr_scene_node_destroy(&card->tree->node);
    }
    free(card);
}

struct woodland_view *woodland_view_card_view(const struct woodland_view_card *card)
{
    return card ? card->view : NULL;
}

void woodland_view_card_geometry(const struct woodland_view_card *card, struct wlr_box *out)
{
    if (!out) {
        return;
    }
    *out = card ? card->box : (struct wlr_box){0};
}

void woodland_view_card_close_box(const struct woodland_view_card *card, struct wlr_box *out)
{
    if (!out) {
        return;
    }
    if (!card) {
        *out = (struct wlr_box){0};
        return;
    }
    /* close_box 存在卡片局部坐标里，这里换回 geometry 的坐标系 */
    *out = card->close_box;
    out->x += card->box.x;
    out->y += card->box.y;
}

static bool card_body_contains(const struct woodland_view_card *card, double x, double y)
{
    if (!card) {
        return false;
    }
    const struct wlr_box *box = &card->box;
    return x >= box->x && x < box->x + box->width &&
           y >= box->y && y < box->y + box->height;
}

enum woodland_view_card_hit woodland_view_card_hit_test(
    const struct woodland_view_card *card, double x, double y)
{
    if (!card_body_contains(card, x, y)) {
        return WOODLAND_VIEW_CARD_HIT_NONE;
    }
    struct wlr_box close_box;
    woodland_view_card_close_box(card, &close_box);
    if (x >= close_box.x && x < close_box.x + close_box.width && y >= close_box.y &&
        y < close_box.y + close_box.height) {
        return WOODLAND_VIEW_CARD_HIT_CLOSE;
    }
    if (y < card->box.y + CARD_HEADER_H) {
        return WOODLAND_VIEW_CARD_HIT_HEADER;
    }
    return WOODLAND_VIEW_CARD_HIT_BODY;
}

void woodland_view_card_set_state(struct woodland_view_card *card, bool selected,
                                  bool hovered, bool close_hovered)
{
    if (!card) {
        return;
    }
    if (card->selected == selected && card->hovered == hovered &&
        card->close_hovered == close_hovered) {
        return;
    }
    card->selected = selected;
    card->hovered = hovered;
    card->close_hovered = close_hovered;
    card_render_frame(card, card_has_live_thumb(card));
}

void woodland_view_card_set_opacity(struct woodland_view_card *card, float opacity)
{
    if (!card) {
        return;
    }
    card->opacity = opacity;
    if (card->frame_buffer) {
        wlr_scene_buffer_set_opacity(card->frame_buffer, opacity);
    }
    if (card->thumb_buffer) {
        wlr_scene_buffer_set_opacity(card->thumb_buffer, opacity);
    }
    if (card->icon_buffer) {
        wlr_scene_buffer_set_opacity(card->icon_buffer, opacity);
    }
}

void woodland_view_card_set_position(struct woodland_view_card *card, int x, int y)
{
    if (card && card->tree) {
        wlr_scene_node_set_position(&card->tree->node, x, y);
    }
}

void woodland_view_card_raise(struct woodland_view_card *card)
{
    if (card && card->tree) {
        wlr_scene_node_raise_to_top(&card->tree->node);
    }
}

bool woodland_view_card_is_dirty(const struct woodland_view_card *card)
{
    return card && card->dirty;
}

void woodland_view_card_clear_dirty(struct woodland_view_card *card)
{
    if (card) {
        card->dirty = false;
    }
}

bool woodland_view_card_has_thumbnail(const struct woodland_view_card *card)
{
    return card && card->thumb_buffer && card->thumb_buffer->node.enabled;
}

void woodland_view_card_capture_thumbnail(struct woodland_view_card *card)
{
    if (!card || !card->tree) {
        return;
    }
    bool had = card_has_live_thumb(card);
    struct wlr_box fitted = {0};
    struct wlr_buffer *thumb = card_render_thumbnail(card, &fitted);
    if (thumb) {
        if (!card->thumb_buffer) {
            card->thumb_buffer = wlr_scene_buffer_create(card->tree, thumb);
            if (card->thumb_buffer && card->frame_buffer) {
                wlr_scene_node_place_above(&card->thumb_buffer->node,
                                           &card->frame_buffer->node);
            }
        } else {
            wlr_scene_buffer_set_buffer(card->thumb_buffer, thumb);
        }
        if (card->thumb_buffer) {
            wlr_scene_buffer_set_dest_size(card->thumb_buffer, fitted.width, fitted.height);
            wlr_scene_node_set_position(&card->thumb_buffer->node, fitted.x, fitted.y);
            wlr_scene_buffer_set_opacity(card->thumb_buffer, card->opacity);
            wlr_scene_node_set_enabled(&card->thumb_buffer->node, true);
        }
        wlr_buffer_drop(thumb);
    } else if (card->thumb_buffer) {
        wlr_scene_node_set_enabled(&card->thumb_buffer->node, false);
        wlr_scene_buffer_set_buffer(card->thumb_buffer, NULL);
    }
    bool has = card_has_live_thumb(card);
    if (had != has) {
        card_render_frame(card, has);
    }
}
