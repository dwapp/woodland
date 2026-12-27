// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口效果：圆角、背景模糊与窗口阴影。
 *
 * 像素级渲染交给 scenefx：
 *   - 圆角：buffer / rect / shadow 的 corner radius；
 *   - 模糊：内容下层的 blur 节点，按配置可走每输出预渲染的 optimized blur；
 *   - 阴影：最底层的 wlr_scene_shadow 节点，带外框挖空。
 *
 * 本文件负责意图翻译与几何计算，纯函数与渲染节点分离，易于单元测试。
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/addon.h>
#include <wlr/util/box.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>

#include "effect.h"
#include "layer.h"
#include "output.h"
#include "scene.h"
#include "ssd.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"
#include "util/surface.h"

/* ==================== 运行期开关 ==================== */

bool woodland_effect_server_enabled(const struct woodland_server *server)
{
    return server && server->config && server->config->effects.enabled;
}

bool woodland_effect_server_blur_enabled(const struct woodland_server *server)
{
    return woodland_effect_server_enabled(server) && server->config->effects.blur;
}

/* ==================== 状态与换算（纯函数 / 不碰节点） ==================== */

static bool view_has_csd_margins(const struct woodland_view *view)
{
    if (!view || view->ssd) {
        return false;
    }
    struct wlr_surface *surf = woodland_view_surface(view);
    if (!surf) {
        return false;
    }
    struct wlr_box content;
    woodland_view_content_box(view, &content);
    return content.width > 0 && content.height > 0 &&
           (content.width < surf->current.width || content.height < surf->current.height ||
            content.x > 0 || content.y > 0);
}

/*
 * 客户端的圆角/阴影覆盖只对服务端装饰（SSD）窗口生效（协议：未协商 SSD 的
 * surface 上 set_* 被忽略；同 treeland 的 noDecoration）。值仍记在 view 上，
 * 之后协商到 SSD 时自然生效，这里只管"现在画不画"。
 */
static bool deco_corner_active(const struct woodland_view *view)
{
    return view->ssd_overrides.corner_radius_set && !woodland_view_uses_csd(view);
}

int woodland_effect_corner_radius(const struct woodland_view *view)
{
    if (!view || !woodland_effect_server_enabled(view->server)) {
        return 0;
    }
    int radius = 0;
    if (deco_corner_active(view)) {
        radius = view->ssd_overrides.corner_radius;
    } else if (view->server && view->server->config) {
        radius = view->server->config->effects.corner_radius;
    }
    if (radius < 0) {
        radius = 0;
    }
    if (radius > WOODLAND_SSD_MAX_SIZE) {
        radius = WOODLAND_SSD_MAX_SIZE;
    }
    return radius;
}

void woodland_effect_frame_corners(const struct woodland_view *view,
                                   struct woodland_effect_corners *out)
{
    if (!out) {
        return;
    }
    int radius = woodland_effect_corner_radius(view);
    if (!view || view->presentation.mode != WOODLAND_VIEW_MODE_NORMAL ||
        view->snapped_edges != 0) {
        radius = 0;
    }

    out->top_left = radius;
    out->top_right = radius;
    out->bottom_right = radius;
    out->bottom_left = radius;
}

void woodland_effect_corners(const struct woodland_view *view, struct woodland_effect_corners *out)
{
    if (!out) {
        return;
    }
    woodland_effect_frame_corners(view, out);
    if (woodland_ssd_titlebar_visible(view)) {
        out->top_left = 0;
        out->top_right = 0;
    }
}

void woodland_effect_buffer_corners(const struct woodland_effect_corners *window_corners, int x,
                                    int y, int width, int height, int window_width,
                                    int window_height, struct woodland_effect_corners *out)
{
    if (!out) {
        return;
    }
    struct woodland_effect_corners none = {0};
    if (!window_corners || width <= 0 || height <= 0) {
        *out = none;
        return;
    }
    bool at_left = x <= 0;
    bool at_top = y <= 0;
    bool at_right = x + width >= window_width;
    bool at_bottom = y + height >= window_height;

    out->top_left = (at_left && at_top) ? window_corners->top_left : 0;
    out->top_right = (at_right && at_top) ? window_corners->top_right : 0;
    out->bottom_right = (at_right && at_bottom) ? window_corners->bottom_right : 0;
    out->bottom_left = (at_left && at_bottom) ? window_corners->bottom_left : 0;
}

bool woodland_effect_blur_box(const pixman_region32_t *region, int width, int height,
                              struct wlr_box *out)
{
    if (!region || !out || width <= 0 || height <= 0) {
        return false;
    }
    if (pixman_region32_empty((pixman_region32_t *)region)) {
        return false;
    }
    pixman_box32_t *extents = pixman_region32_extents((pixman_region32_t *)region);
    struct wlr_box box = {
        .x = extents->x1,
        .y = extents->y1,
        .width = extents->x2 - extents->x1,
        .height = extents->y2 - extents->y1,
    };
    struct wlr_box surface_box = {.x = 0, .y = 0, .width = width, .height = height};
    if (!wlr_box_intersection(&box, &box, &surface_box)) {
        return false;
    }
    *out = box;
    return true;
}

bool woodland_effect_blur_visible(const struct woodland_view *view)
{
    return view && view->effect.blur;
}

void woodland_effect_set_blur_region(struct woodland_view *view, const pixman_region32_t *region,
                                     int width, int height)
{
    if (!view) {
        return;
    }
    struct wlr_box box = {0};
    if (region && woodland_effect_blur_box(region, width, height, &box)) {
        view->effect.blur = true;
        view->effect.blur_region = box;
    } else {
        view->effect.blur = false;
        view->effect.blur_region = (struct wlr_box){0};
    }
    woodland_effect_update(view);
}

bool woodland_effect_shadow_params(const struct woodland_view *view,
                                   struct woodland_effect_shadow *out)
{
    if (!out || !view || !woodland_effect_server_enabled(view->server)) {
        return false;
    }
    if (view->presentation.mode != WOODLAND_VIEW_MODE_NORMAL || view->snapped_edges != 0) {
        return false;
    }

    /*
     * 颜色编码注意（提醒后来人）：
     * 1. 协议覆盖路径（view->ssd_overrides.shadow_rgba）为 0xRRGGBBAA（Wayland wire 格式）；
     * 2. 配置文件路径（cfg->effects.shadow_color）为 0xAARRGGBB（与 ssd.*_color 同格式）。
     * 两处分别按自身定义拆包并转为非预乘 RGBA float [0..1]。
     */
    if (view->ssd_overrides.shadow_set && !woodland_view_uses_csd(view)) {
        int r = view->ssd_overrides.shadow_radius;
        uint32_t rgba = view->ssd_overrides.shadow_rgba;
        uint8_t a = (uint8_t)(rgba & 0xFF);
        if (r <= 0 || a == 0) {
            return false;
        }
        out->radius = r > WOODLAND_SSD_MAX_SIZE ? WOODLAND_SSD_MAX_SIZE : r;
        out->offset_x = view->ssd_overrides.shadow_dx;
        out->offset_y = view->ssd_overrides.shadow_dy;
        out->color[0] = ((rgba >> 24) & 0xFF) / 255.0f;
        out->color[1] = ((rgba >> 16) & 0xFF) / 255.0f;
        out->color[2] = ((rgba >> 8) & 0xFF) / 255.0f;
        out->color[3] = a / 255.0f;
        return true;
    }

    const struct woodland_config *cfg = view->server ? view->server->config : NULL;
    if (!cfg || !cfg->effects.shadow) {
        return false;
    }
    if (view_has_csd_margins(view)) {
        return false;
    }
    int r = cfg->effects.shadow_radius;
    uint32_t c = cfg->effects.shadow_color;
    uint8_t a = (uint8_t)((c >> 24) & 0xFF);
    if (r <= 0 || a == 0) {
        return false;
    }
    out->radius = r > WOODLAND_SSD_MAX_SIZE ? WOODLAND_SSD_MAX_SIZE : r;
    out->offset_x = cfg->effects.shadow_offset_x;
    out->offset_y = cfg->effects.shadow_offset_y;

    float alpha = a / 255.0f;
    if (!view->activated) {
        alpha *= 0.6f;
    }
    out->color[0] = ((c >> 16) & 0xFF) / 255.0f;
    out->color[1] = ((c >> 8) & 0xFF) / 255.0f;
    out->color[2] = (c & 0xFF) / 255.0f;
    out->color[3] = alpha;
    return true;
}

/* ==================== scenefx 落地 ==================== */
#if WOODLAND_HAVE_EFFECTS

static bool surface_belongs_to(struct wlr_surface *surface, struct wlr_surface *root)
{
    for (int depth = 0; surface && depth < 4; depth++) {
        if (surface == root) {
            return true;
        }
        struct wlr_subsurface *sub = wlr_subsurface_try_from_wlr_surface(surface);
        if (!sub) {
            return false;
        }
        surface = sub->parent;
    }
    return false;
}

static struct wlr_scene_buffer *find_surface_buffer_at(struct wlr_scene_node *node,
                                                       struct wlr_surface *surface, int base_x,
                                                       int base_y, int *out_x, int *out_y)
{
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
        struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
        if (scene_surface && scene_surface->surface == surface) {
            if (out_x) {
                *out_x = base_x + node->x;
            }
            if (out_y) {
                *out_y = base_y + node->y;
            }
            return buffer;
        }
        return NULL;
    }
    if (node->type != WLR_SCENE_NODE_TREE) {
        return NULL;
    }
    struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
    struct wlr_scene_node *child;
    wl_list_for_each(child, &tree->children, link)
    {
        struct wlr_scene_buffer *found = find_surface_buffer_at(
            child, surface, base_x + node->x, base_y + node->y, out_x, out_y);
        if (found) {
            return found;
        }
    }
    return NULL;
}

static struct wlr_scene_buffer *find_surface_buffer(struct wlr_scene_tree *tree,
                                                    struct wlr_surface *surface, int *out_x,
                                                    int *out_y)
{
    if (!tree) {
        return NULL;
    }
    struct wlr_scene_node *child;
    wl_list_for_each(child, &tree->children, link)
    {
        struct wlr_scene_buffer *found =
            find_surface_buffer_at(child, surface, 0, 0, out_x, out_y);
        if (found) {
            return found;
        }
    }
    return NULL;
}

static struct wlr_scene_blur *find_blur_node(struct wlr_scene_tree *tree)
{
    if (!tree) {
        return NULL;
    }
    struct wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link)
    {
        if (node->type == WLR_SCENE_NODE_BLUR) {
            return wlr_scene_blur_from_node(node);
        }
    }
    return NULL;
}

static struct wlr_scene_shadow *find_shadow_node(struct wlr_scene_tree *tree)
{
    if (!tree) {
        return NULL;
    }
    struct wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link)
    {
        if (node->type == WLR_SCENE_NODE_SHADOW) {
            return wlr_scene_shadow_from_node(node);
        }
    }
    return NULL;
}

static const char surface_deco_tree_tag = 0;

static struct wlr_scene_tree *find_deco_tree(struct wlr_scene_tree *parent)
{
    if (!parent) {
        return NULL;
    }
    struct wlr_scene_node *node;
    wl_list_for_each(node, &parent->children, link)
    {
        if (node->type == WLR_SCENE_NODE_TREE && node->data == &surface_deco_tree_tag) {
            return wlr_scene_tree_from_node(node);
        }
    }
    return NULL;
}

static struct fx_corner_radii to_fx(const struct woodland_effect_corners *corners)
{
    return corner_radii_new(corners->top_left, corners->top_right, corners->bottom_right,
                            corners->bottom_left);
}

static void apply_corners_at(struct wlr_scene_node *node, struct wlr_surface *root, int base_x,
                             int base_y, int width, int height,
                             const struct woodland_effect_corners *corners)
{
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_buffer *buffer = wlr_scene_buffer_from_node(node);
        struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(buffer);
        if (!scene_surface || !surface_belongs_to(scene_surface->surface, root)) {
            return;
        }
        struct woodland_effect_corners per_buffer;
        woodland_effect_buffer_corners(corners, base_x + node->x, base_y + node->y,
                                       scene_surface->surface->current.width,
                                       scene_surface->surface->current.height, width, height,
                                       &per_buffer);
        wlr_scene_buffer_set_corner_radii(buffer, to_fx(&per_buffer));
        return;
    }
    if (node->type != WLR_SCENE_NODE_TREE) {
        return;
    }
    struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
    struct wlr_scene_node *child;
    wl_list_for_each(child, &tree->children, link)
    {
        apply_corners_at(child, root, base_x + node->x, base_y + node->y, width, height, corners);
    }
}

static void apply_corners_in_tree(struct wlr_scene_tree *tree, struct wlr_surface *root, int width,
                                  int height, const struct woodland_effect_corners *corners)
{
    if (!tree || !root) {
        return;
    }
    struct wlr_scene_node *child;
    wl_list_for_each(child, &tree->children, link)
    {
        apply_corners_at(child, root, 0, 0, width, height, corners);
    }
}

static void update_corners(struct woodland_view *view)
{
    if (!view->scene_tree) {
        return;
    }
    struct woodland_effect_corners corners;
    woodland_effect_corners(view, &corners);

    struct wlr_surface *surface = woodland_view_surface(view);
    if (surface) {
        if (view_has_csd_margins(view) && !deco_corner_active(view)) {
            struct woodland_effect_corners none = {0};
            apply_corners_in_tree(view->scene_tree, surface, surface->current.width,
                                  surface->current.height, &none);
        } else {
            apply_corners_in_tree(view->scene_tree, surface, surface->current.width,
                                  surface->current.height, &corners);
        }
    }

    struct woodland_effect_corners frame_corners;
    woodland_effect_frame_corners(view, &frame_corners);
    woodland_ssd_set_corners(view, frame_corners.top_left, frame_corners.top_right,
                             frame_corners.bottom_right, frame_corners.bottom_left);
}

static bool blur_apply_internal(struct wlr_scene_tree *tree,
                                struct wlr_scene_buffer *buf, int buf_x, int buf_y,
                                int surf_w, int surf_h, const struct wlr_box *region,
                                const struct woodland_effect_corners *corners,
                                bool should_only_blur_bottom)
{
    if (!tree) {
        return false;
    }
    struct wlr_scene_blur *blur = find_blur_node(tree);
    if (!region || surf_w <= 0 || surf_h <= 0) {
        if (blur) {
            wlr_scene_node_set_enabled(&blur->node, false);
        }
        return false;
    }

    struct wlr_box full = {.x = 0, .y = 0, .width = surf_w, .height = surf_h};
    struct wlr_box clamped = *region;
    if (!wlr_box_intersection(&clamped, &clamped, &full)) {
        if (blur) {
            wlr_scene_node_set_enabled(&blur->node, false);
        }
        return false;
    }

    bool is_full = wlr_box_equal(&clamped, &full);
    int node_x = is_full ? buf_x : (buf_x + clamped.x);
    int node_y = is_full ? buf_y : (buf_y + clamped.y);
    int node_w = is_full ? surf_w : clamped.width;
    int node_h = is_full ? surf_h : clamped.height;

    bool created = false;
    if (!blur) {
        blur = wlr_scene_blur_create(tree, node_w, node_h);
        if (!blur) {
            wlr_log(WLR_ERROR, "failed to create blur node");
            return false;
        }
        wlr_scene_node_lower_to_bottom(&blur->node);
        created = true;
    }
    if (created) {
        struct wlr_scene_shadow *shadow = find_shadow_node(tree);
        if (shadow) {
            wlr_scene_node_lower_to_bottom(&shadow->node);
        }
        struct wlr_scene_tree *deco = find_deco_tree(tree);
        if (deco) {
            wlr_scene_node_lower_to_bottom(&deco->node);
        }
    }
    wlr_scene_node_set_position(&blur->node, node_x, node_y);
    wlr_scene_blur_set_size(blur, node_w, node_h);

    if (corners) {
        struct woodland_effect_corners blur_corners;
        woodland_effect_buffer_corners(corners, clamped.x, clamped.y, clamped.width,
                                       clamped.height, surf_w, surf_h, &blur_corners);
        wlr_scene_blur_set_corner_radii(blur, to_fx(&blur_corners));
    } else {
        wlr_scene_blur_set_corner_radii(blur, corner_radii_none());
    }

    wlr_scene_blur_set_transparency_mask_source(blur, is_full ? buf : NULL);
    wlr_scene_blur_set_should_only_blur_bottom_layer(blur, should_only_blur_bottom);
    wlr_scene_node_set_enabled(&blur->node, true);
    return true;
}

static float effect_view_opacity(const struct woodland_view *view)
{
    return (view && view->effect.opacity_set) ? view->effect.opacity : 1.0f;
}

static void update_blur(struct woodland_view *view)
{
    if (!view->scene_tree) {
        return;
    }
    if (!view->effect.blur || !woodland_effect_server_blur_enabled(view->server)) {
        woodland_effect_blur_clear(view->scene_tree);
        return;
    }

    struct wlr_surface *surface = woodland_view_surface(view);
    if (!surface || surface->current.width <= 0 || surface->current.height <= 0) {
        woodland_effect_blur_clear(view->scene_tree);
        return;
    }

    int origin_x = 0;
    int origin_y = 0;
    struct wlr_scene_buffer *buf =
        find_surface_buffer(view->scene_tree, surface, &origin_x, &origin_y);

    struct woodland_effect_corners corners;
    woodland_effect_corners(view, &corners);

    if (view_has_csd_margins(view) && !deco_corner_active(view)) {
        corners = (struct woodland_effect_corners){0};
    }

    bool opt = view->server && view->server->config &&
               view->server->config->effects.blur_optimized;

    int surf_w = surface->current.width;
    int surf_h = surface->current.height;
    struct wlr_box region = view->effect.blur_region;
    if (view->anim.geo_w > 0 && view->anim.geo_h > 0 && surf_w > 0 && surf_h > 0) {
        double sx = (double)view->anim.geo_w / (double)surf_w;
        double sy = (double)view->anim.geo_h / (double)surf_h;
        region.x = (int)lround(region.x * sx);
        region.y = (int)lround(region.y * sy);
        if (region.width > 0) {
            int rw = (int)lround(region.width * sx);
            region.width = rw > 0 ? rw : 1;
        }
        if (region.height > 0) {
            int rh = (int)lround(region.height * sy);
            region.height = rh > 0 ? rh : 1;
        }
        surf_w = view->anim.geo_w;
        surf_h = view->anim.geo_h;
    }

    if (blur_apply_internal(view->scene_tree, buf, origin_x, origin_y,
                            surf_w, surf_h, &region, &corners, opt)) {
        struct wlr_scene_blur *blur = find_blur_node(view->scene_tree);
        if (blur) {
            wlr_scene_blur_set_alpha(blur, effect_view_opacity(view));
        }
    }
}

static void update_shadow(struct woodland_view *view)
{
    if (!view->scene_tree) {
        return;
    }
    struct wlr_scene_shadow *shadow = find_shadow_node(view->scene_tree);
    struct woodland_effect_shadow params;
    if (!woodland_effect_shadow_params(view, &params)) {
        if (shadow) {
            wlr_scene_node_set_enabled(&shadow->node, false);
        }
        return;
    }
    /* shadow color 是非预乘 RGBA：只缩放 alpha 通道 */
    params.color[3] *= effect_view_opacity(view);

    struct woodland_ssd_margins m;
    woodland_ssd_get_margins(view, &m);
    struct wlr_box content;
    woodland_view_content_box(view, &content);
    if (view->anim.geo_w > 0 && view->anim.geo_h > 0) {
        content.width = view->anim.geo_w;
        content.height = view->anim.geo_h;
    }
    if (content.width <= 0 || content.height <= 0) {
        if (shadow) {
            wlr_scene_node_set_enabled(&shadow->node, false);
        }
        return;
    }

    struct wlr_box frame_box = {
        .x = -m.left,
        .y = -m.top,
        .width = content.width + m.left + m.right,
        .height = content.height + m.top + m.bottom,
    };

    struct woodland_effect_corners frame_corners;
    woodland_effect_frame_corners(view, &frame_corners);
    int b = m.left;
    int outer_radius = frame_corners.top_left > 0 ? frame_corners.top_left + b : 0;
    if (frame_corners.top_right > 0 && frame_corners.top_right + b > outer_radius) {
        outer_radius = frame_corners.top_right + b;
    }
    if (frame_corners.bottom_right > 0 && frame_corners.bottom_right + b > outer_radius) {
        outer_radius = frame_corners.bottom_right + b;
    }
    if (frame_corners.bottom_left > 0 && frame_corners.bottom_left + b > outer_radius) {
        outer_radius = frame_corners.bottom_left + b;
    }

    int r = params.radius;
    int sx = frame_box.x + params.offset_x - r;
    int sy = frame_box.y + params.offset_y - r;
    int sw = frame_box.width + 2 * r;
    int sh = frame_box.height + 2 * r;

    if (!shadow) {
        shadow = wlr_scene_shadow_create(view->scene_tree, sw, sh, outer_radius, (float)r,
                                         params.color);
        if (!shadow) {
            wlr_log(WLR_ERROR, "failed to create shadow scene node");
            return;
        }
        wlr_scene_node_lower_to_bottom(&shadow->node);
    } else {
        wlr_scene_shadow_set_size(shadow, sw, sh);
        wlr_scene_shadow_set_corner_radius(shadow, outer_radius);
        wlr_scene_shadow_set_blur_sigma(shadow, (float)r);
        wlr_scene_shadow_set_color(shadow, params.color);
    }

    wlr_scene_node_set_position(&shadow->node, sx, sy);

    struct clipped_region clip = clipped_region_get_default();
    clip.area = (struct wlr_box){
        .x = frame_box.x - sx,
        .y = frame_box.y - sy,
        .width = frame_box.width,
        .height = frame_box.height,
    };
    clip.corners = corner_radii_new(
        frame_corners.top_left > 0 ? frame_corners.top_left + b : 0,
        frame_corners.top_right > 0 ? frame_corners.top_right + b : 0,
        frame_corners.bottom_right > 0 ? frame_corners.bottom_right + b : 0,
        frame_corners.bottom_left > 0 ? frame_corners.bottom_left + b : 0);
    wlr_scene_shadow_set_clipped_region(shadow, clip);

    wlr_scene_node_set_enabled(&shadow->node, true);
}

void woodland_effect_blur_clear(struct wlr_scene_tree *tree)
{
    struct wlr_scene_blur *blur = find_blur_node(tree);
    if (blur) {
        wlr_scene_node_set_enabled(&blur->node, false);
    }
}

bool woodland_effect_blur_apply(struct wlr_scene_tree *tree, int x, int y, int width,
                                int height, const struct wlr_box *region,
                                const struct woodland_effect_corners *corners,
                                bool only_bottom_layer)
{
    return blur_apply_internal(tree, NULL, x, y, width, height, region, corners,
                               only_bottom_layer);
}

struct woodland_popup_effect {
    struct wlr_addon addon;
    pixman_region32_t region;
    bool explicit_set;
};

static void popup_effect_addon_destroy(struct wlr_addon *addon)
{
    struct woodland_popup_effect *pe = wl_container_of(addon, pe, addon);
    pixman_region32_fini(&pe->region);
    wlr_addon_finish(&pe->addon);
    free(pe);
}

static const struct wlr_addon_interface popup_effect_addon_impl = {
    .name = "woodland_popup_effect",
    .destroy = popup_effect_addon_destroy,
};

static struct woodland_popup_effect *popup_effect_find(struct wlr_surface *surface)
{
    if (!surface || !surface->addons.WLR_PRIVATE.addons.next) {
        return NULL;
    }
    struct wlr_addon *addon =
        wlr_addon_find(&surface->addons, NULL, &popup_effect_addon_impl);
    if (!addon) {
        return NULL;
    }
    struct woodland_popup_effect *pe = wl_container_of(addon, pe, addon);
    return pe;
}

static struct woodland_popup_effect *popup_effect_ensure(struct wlr_surface *surface)
{
    struct woodland_popup_effect *pe = popup_effect_find(surface);
    if (pe) {
        return pe;
    }
    pe = calloc(1, sizeof(*pe));
    if (!pe) {
        return NULL;
    }
    pixman_region32_init(&pe->region);
    wlr_addon_init(&pe->addon, &surface->addons, NULL, &popup_effect_addon_impl);
    return pe;
}

static struct woodland_server *popup_resolve_owner(struct wlr_xdg_popup *popup,
                                                   bool *out_parent_blur)
{
    if (out_parent_blur) {
        *out_parent_blur = false;
    }
    if (!popup) {
        return NULL;
    }

    bool parent_blur = false;
    struct wlr_surface *walk = popup->parent;
    for (int depth = 0; walk && depth < 32; depth++) {
        struct wlr_surface *root = woodland_surface_get_root_surface(walk);
        if (!root) {
            break;
        }
        struct wlr_xdg_popup *parent_popup = wlr_xdg_popup_try_from_wlr_surface(root);
        if (parent_popup) {
            if (parent_popup->base && parent_popup->base->surface) {
                struct woodland_popup_effect *pe =
                    popup_effect_find(parent_popup->base->surface);
                if (pe && pe->explicit_set) {
                    struct wlr_box tmp;
                    if (woodland_effect_blur_box(&pe->region,
                                                 parent_popup->base->surface->current.width,
                                                 parent_popup->base->surface->current.height,
                                                 &tmp)) {
                        parent_blur = true;
                    }
                }
            }
            walk = parent_popup->parent;
            continue;
        }
        struct woodland_view *view = woodland_view_from_surface(root);
        if (view) {
            if (out_parent_blur) {
                *out_parent_blur = parent_blur || view->effect.blur;
            }
            return view->server;
        }
        struct woodland_layer_surface *layer = woodland_layer_surface_from_wlr_surface(root);
        if (layer) {
            if (out_parent_blur) {
                *out_parent_blur = parent_blur || layer->effect.blur;
            }
            return layer->server;
        }
        break;
    }
    return NULL;
}

/* ==================== layer / popup 的装饰覆盖（treeland-decoration） ==================== */

/*
 * layer surface 与 xdg_popup 没有 SSD，也没有 woodland_view 可以挂 ssd_overrides。覆盖值
 * 挂在 wl_surface 的 addon 上（与 woodland_popup_effect 同构）：
 *   - 客户端先 set_* 再绑 role 不会丢请求，下一次 commit 自然回放；
 *   - 生命周期跟 wl_surface，不需要额外监听器。
 * 默认（没有 addon）完全不画：圆角 0、无边框、无阴影，不走 [effects] corner_radius
 * 回退，也不继承父窗口（同 treeland）。context 销毁后 addon 被整个撑掉。
 * 标题栏模式对这两类 role 无意义，直接忽略。
 */
struct woodland_surface_deco {
    struct wlr_addon addon;
    struct woodland_ssd_overrides ov;
};

static void surface_deco_addon_destroy(struct wlr_addon *addon)
{
    struct woodland_surface_deco *d = wl_container_of(addon, d, addon);
    /* deco 节点树是 surface 场景树的子节点，随其一起销毁，这里不持有指针 */
    wlr_addon_finish(&d->addon);
    free(d);
}

static const struct wlr_addon_interface surface_deco_addon_impl = {
    .name = "woodland_surface_deco",
    .destroy = surface_deco_addon_destroy,
};

static struct woodland_surface_deco *surface_deco_find(struct wlr_surface *surface)
{
    if (!surface || !surface->addons.WLR_PRIVATE.addons.next) {
        return NULL;
    }
    struct wlr_addon *addon = wlr_addon_find(&surface->addons, NULL, &surface_deco_addon_impl);
    if (!addon) {
        return NULL;
    }
    struct woodland_surface_deco *d = wl_container_of(addon, d, addon);
    return d;
}

struct deco_target {
    struct woodland_server *server;
    struct wlr_scene_tree *tree; /* 原点 = 几何框左上角 */
    struct wlr_box box;          /* 几何框（surface 局部坐标） */
};

static bool deco_target_resolve(struct wlr_surface *surface, struct deco_target *t)
{
    memset(t, 0, sizeof(*t));
    struct wlr_xdg_popup *popup = wlr_xdg_popup_try_from_wlr_surface(surface);
    if (popup) {
        /* layer popup 在关联到 layer 前 base->data 还是 NULL */
        if (!popup->base || !popup->base->data) {
            return false;
        }
        t->server = popup_resolve_owner(popup, NULL);
        t->tree = popup->base->data;
        t->box = popup->base->geometry;
    } else {
        struct woodland_layer_surface *layer = woodland_layer_surface_from_wlr_surface(surface);
        if (!layer || !layer->scene_layer_surface) {
            return false;
        }
        t->server = layer->server;
        t->tree = layer->scene_layer_surface->tree;
    }
    if (t->box.width <= 0 || t->box.height <= 0) {
        t->box = (struct wlr_box){0, 0, surface->current.width, surface->current.height};
    }
    return t->server && t->tree && t->box.width > 0 && t->box.height > 0;
}

struct deco_values {
    int radius;
    int border;
    float border_color[4]; /* 预乘 */
    bool shadow;
    struct woodland_effect_shadow sh; /* color 非预乘 */
};

static int deco_clamp(int v)
{
    return v < 0 ? 0 : (v > WOODLAND_SSD_MAX_SIZE ? WOODLAND_SSD_MAX_SIZE : v);
}

/* 特效总开关关掉时一律算成"什么都不画"（值照记在 addon 上） */
static void deco_values_get(const struct woodland_surface_deco *d, bool enabled,
                            struct deco_values *v)
{
    memset(v, 0, sizeof(*v));
    if (!enabled) {
        return;
    }
    const struct woodland_ssd_overrides *ov = &d->ov;
    if (ov->corner_radius_set) {
        v->radius = deco_clamp(ov->corner_radius);
    }
    if (ov->border_set) {
        uint32_t rgba = ov->border_rgba; /* 0xRRGGBBAA */
        float a = (rgba & 0xFF) / 255.0f;
        int w = deco_clamp(ov->border_width);
        if (w > 0 && a > 0.0f) {
            v->border = w;
            v->border_color[0] = (((rgba >> 24) & 0xFF) / 255.0f) * a;
            v->border_color[1] = (((rgba >> 16) & 0xFF) / 255.0f) * a;
            v->border_color[2] = (((rgba >> 8) & 0xFF) / 255.0f) * a;
            v->border_color[3] = a;
        }
    }
    if (ov->shadow_set) {
        uint32_t rgba = ov->shadow_rgba;
        int r = deco_clamp(ov->shadow_radius);
        float a = (rgba & 0xFF) / 255.0f;
        if (r > 0 && a > 0.0f) {
            v->shadow = true;
            v->sh.radius = r;
            v->sh.offset_x = ov->shadow_dx;
            v->sh.offset_y = ov->shadow_dy;
            v->sh.color[0] = ((rgba >> 24) & 0xFF) / 255.0f;
            v->sh.color[1] = ((rgba >> 16) & 0xFF) / 255.0f;
            v->sh.color[2] = ((rgba >> 8) & 0xFF) / 255.0f;
            v->sh.color[3] = a;
        }
    }
}

/* 对应 surface 的圆角（用于同步 blur 节点）；没有覆盖 / 半径 0 / 特效关闭时返回 false */
static bool surface_deco_corners(struct wlr_surface *surface, struct woodland_server *server,
                                 struct woodland_effect_corners *out)
{
    struct woodland_surface_deco *d = surface_deco_find(surface);
    if (!d || !d->ov.corner_radius_set || !woodland_effect_server_enabled(server)) {
        return false;
    }
    int r = deco_clamp(d->ov.corner_radius);
    if (r <= 0) {
        return false;
    }
    *out = (struct woodland_effect_corners){r, r, r, r};
    return true;
}

static struct wlr_scene_rect *deco_rect_find(struct wlr_scene_tree *tree)
{
    struct wlr_scene_node *node;
    wl_list_for_each(node, &tree->children, link)
    {
        if (node->type == WLR_SCENE_NODE_RECT) {
            return wlr_scene_rect_from_node(node);
        }
    }
    return NULL;
}

/*
 * 把覆盖值落到场景里：幂等。
 *   - 圆角：buffer 逐块裁角（包括 subsurface），与窗口同一套 apply_corners_at；
 *   - 边框/阴影：专用子树 deco_tree（node.data = addon 做身份），沉到最底层。
 *     边框是一个 frame rect + clipped_region 挖空（外圆角 R+b、内圆角 R），
 *     不在 1px 细条上设圆角；边框向外扩，不改 layer 的 exclusive zone / 锚点也没有缩放抓取区。
 */
static void surface_deco_apply(struct wlr_surface *surface)
{
    struct woodland_surface_deco *d = surface_deco_find(surface);
    struct deco_target t;
    if (!d || !deco_target_resolve(surface, &t)) {
        return;
    }
    struct deco_values v;
    deco_values_get(d, woodland_effect_server_enabled(t.server), &v);

    struct woodland_effect_corners corners = {v.radius, v.radius, v.radius, v.radius};
    struct wlr_scene_node *child;
    wl_list_for_each(child, &t.tree->children, link)
    {
        /* t.tree 原点已是几何框左上角（surface_tree 自带 -geometry.xy 偏移），从 (0,0) 累加即可 */
        apply_corners_at(child, surface, 0, 0, t.box.width, t.box.height, &corners);
    }

    struct wlr_scene_tree *dt = find_deco_tree(t.tree);
    if (v.border <= 0 && !v.shadow) {
        if (dt) {
            wlr_scene_node_destroy(&dt->node);
        }
        return;
    }
    if (!dt) {
        dt = wlr_scene_tree_create(t.tree);
        if (!dt) {
            return;
        }
        dt->node.data = (void *)&surface_deco_tree_tag;
        wlr_scene_node_lower_to_bottom(&dt->node);
    }

    int b = v.border;
    int w = t.box.width;
    int h = t.box.height;
    int outer = v.radius > 0 ? v.radius + b : 0;
    struct wlr_box frame_box = {.x = -b, .y = -b, .width = w + 2 * b, .height = h + 2 * b};

    struct wlr_scene_rect *frame = deco_rect_find(dt);
    if (b > 0) {
        if (!frame) {
            frame = wlr_scene_rect_create(dt, frame_box.width, frame_box.height,
                                          v.border_color);
        }
        if (frame) {
            wlr_scene_node_set_position(&frame->node, frame_box.x, frame_box.y);
            wlr_scene_rect_set_size(frame, frame_box.width, frame_box.height);
            wlr_scene_rect_set_color(frame, v.border_color);
            wlr_scene_rect_set_corner_radii(frame,
                                            corner_radii_new(outer, outer, outer, outer));
            struct clipped_region clip = clipped_region_get_default();
            clip.area = (struct wlr_box){b, b, w, h};
            clip.corners = corner_radii_new(v.radius, v.radius, v.radius, v.radius);
            wlr_scene_rect_set_clipped_region(frame, clip);
            wlr_scene_node_raise_to_top(&frame->node);
            wlr_scene_node_set_enabled(&frame->node, true);
        }
    } else if (frame) {
        wlr_scene_node_set_enabled(&frame->node, false);
    }

    struct wlr_scene_shadow *shadow = find_shadow_node(dt);
    if (!v.shadow) {
        if (shadow) {
            wlr_scene_node_set_enabled(&shadow->node, false);
        }
        return;
    }
    int r = v.sh.radius;
    int sx = frame_box.x + v.sh.offset_x - r;
    int sy = frame_box.y + v.sh.offset_y - r;
    int sw = frame_box.width + 2 * r;
    int sh = frame_box.height + 2 * r;
    if (!shadow) {
        shadow = wlr_scene_shadow_create(dt, sw, sh, outer, (float)r, v.sh.color);
        if (!shadow) {
            wlr_log(WLR_ERROR, "failed to create decoration shadow node");
            return;
        }
    } else {
        wlr_scene_shadow_set_size(shadow, sw, sh);
        wlr_scene_shadow_set_corner_radius(shadow, outer);
        wlr_scene_shadow_set_blur_sigma(shadow, (float)r);
        wlr_scene_shadow_set_color(shadow, v.sh.color);
    }
    wlr_scene_node_lower_to_bottom(&shadow->node);
    wlr_scene_node_set_position(&shadow->node, sx, sy);
    struct clipped_region sclip = clipped_region_get_default();
    sclip.area = (struct wlr_box){frame_box.x - sx, frame_box.y - sy, frame_box.width,
                                  frame_box.height};
    sclip.corners = corner_radii_new(outer, outer, outer, outer);
    wlr_scene_shadow_set_clipped_region(shadow, sclip);
    wlr_scene_node_set_enabled(&shadow->node, true);
}

static void popup_update_recursive(struct wlr_xdg_popup *popup, int depth)
{
    if (!popup || !popup->base || depth >= 32) {
        return;
    }
    struct wlr_scene_tree *tree = popup->base->data;
    struct wlr_surface *surface = popup->base->surface;
    if (!tree || !surface) {
        return;
    }

    bool parent_has_blur = false;
    struct woodland_server *server = popup_resolve_owner(popup, &parent_has_blur);
    surface_deco_apply(surface);
    int surf_w = surface->current.width;
    int surf_h = surface->current.height;

    if (!server || !woodland_effect_server_blur_enabled(server) || surf_w <= 0 || surf_h <= 0) {
        woodland_effect_blur_clear(tree);
        goto recurse;
    }

    struct wlr_box box = {0};
    bool want_blur = false;
    struct woodland_popup_effect *pe = popup_effect_find(surface);
    if (pe && pe->explicit_set) {
        want_blur = woodland_effect_blur_box(&pe->region, surf_w, surf_h, &box);
    } else if (parent_has_blur) {
        struct wlr_box surf_box = {.x = 0, .y = 0, .width = surf_w, .height = surf_h};
        struct wlr_box content_box = popup->base->geometry;
        if (!wlr_box_intersection(&content_box, &content_box, &surf_box) ||
            content_box.width <= 0 || content_box.height <= 0) {
            content_box = surf_box;
        }
        pixman_box32_t rect = {
            content_box.x,
            content_box.y,
            content_box.x + content_box.width,
            content_box.y + content_box.height,
        };
        if (pixman_region32_contains_rectangle(&surface->opaque_region, &rect) !=
            PIXMAN_REGION_IN) {
            box = content_box;
            want_blur = true;
        }
    }

    if (!want_blur) {
        woodland_effect_blur_clear(tree);
        goto recurse;
    }

    int origin_x = 0;
    int origin_y = 0;
    struct wlr_scene_buffer *buf = find_surface_buffer(tree, surface, &origin_x, &origin_y);
    /*
     * Popup 悬浮在父窗口或普通窗口之上，不可采样壁纸预模糊缓存（optimized_blur），
     * 必须固定传 false 走实时模糊（live blur）。
     */
    bool blur_on =
        blur_apply_internal(tree, buf, origin_x, origin_y, surf_w, surf_h, &box, NULL, false);
    /*
     * 客户端给了圆角的 popup：模糊节点要跟着裁，否则模糊底片在四角露出尖角。
     * 角按**几何框**判定（popup 可以带透明阴影边距，surface 边缘不是窗口边缘）。
     */
    struct woodland_effect_corners deco_corners;
    if (blur_on && surface_deco_corners(surface, server, &deco_corners)) {
        struct wlr_scene_blur *blur_node = find_blur_node(tree);
        struct wlr_box geo = popup->base->geometry;
        if (geo.width <= 0 || geo.height <= 0) {
            geo = (struct wlr_box){0, 0, surf_w, surf_h};
        }
        struct woodland_effect_corners per_blur;
        woodland_effect_buffer_corners(&deco_corners, box.x - geo.x, box.y - geo.y, box.width,
                                       box.height, geo.width, geo.height, &per_blur);
        if (blur_node) {
            wlr_scene_blur_set_corner_radii(blur_node, to_fx(&per_blur));
        }
    }

recurse:
    if (popup->base->popups.next) {
        struct wlr_xdg_popup *child;
        wl_list_for_each(child, &popup->base->popups, link)
        {
            popup_update_recursive(child, depth + 1);
        }
    }
}

bool woodland_effect_set_popup_blur_region(struct wlr_xdg_popup *popup,
                                           const pixman_region32_t *region)
{
    if (!popup || !popup->base || !popup->base->surface) {
        return false;
    }
    struct wlr_surface *surface = popup->base->surface;
    struct woodland_popup_effect *pe = popup_effect_ensure(surface);
    if (!pe) {
        return false;
    }
    pe->explicit_set = true;
    if (region) {
        pixman_region32_copy(&pe->region, region);
    } else {
        pixman_region32_clear(&pe->region);
    }
    struct wlr_box box = {0};
    bool on = woodland_effect_blur_box(&pe->region, surface->current.width,
                                       surface->current.height, &box);
    woodland_effect_popup_update(popup);
    return on;
}

void woodland_effect_clear_popup_blur_region(struct wlr_xdg_popup *popup)
{
    if (!popup || !popup->base || !popup->base->surface) {
        return;
    }
    struct woodland_popup_effect *pe = popup_effect_find(popup->base->surface);
    if (pe) {
        popup_effect_addon_destroy(&pe->addon);
    }
    woodland_effect_popup_update(popup);
}

void woodland_effect_popup_update(struct wlr_xdg_popup *popup)
{
    popup_update_recursive(popup, 0);
}

void woodland_effect_layer_blur(struct woodland_layer_surface *layer, const struct wlr_box *region)
{
    if (!layer || !layer->scene_layer_surface || !layer->layer_surface) {
        return;
    }
    struct wlr_scene_tree *tree = layer->scene_layer_surface->tree;
    struct wlr_surface *surface = layer->layer_surface->surface;
    /* 先落装饰覆盖（圆角/边框/阴影），下面的 blur 再跟着圆角走 */
    surface_deco_apply(surface);
    if (!region || region->width <= 0 || region->height <= 0) {
        layer->effect.blur = false;
        layer->effect.blur_region = (struct wlr_box){0};
        woodland_effect_blur_clear(tree);
        goto update_popups;
    }

    struct wlr_box box = *region;
    layer->effect.blur = true;
    layer->effect.blur_region = box;

    if (!woodland_effect_server_blur_enabled(layer->server) || !surface ||
        surface->current.width <= 0 || surface->current.height <= 0) {
        woodland_effect_blur_clear(tree);
        goto update_popups;
    }

    int origin_x = 0;
    int origin_y = 0;
    struct wlr_scene_buffer *buf = find_surface_buffer(tree, surface, &origin_x, &origin_y);

    enum zwlr_layer_shell_v1_layer zlayer = layer->layer_surface->current.layer;
    bool opt = false;
    if (layer->server && layer->server->config) {
        if (zlayer == ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM) {
            opt = true;
        } else if (zlayer != ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND) {
            opt = layer->server->config->effects.blur_optimized;
        }
    }

    struct woodland_effect_corners layer_corners;
    bool layer_rounded = surface_deco_corners(surface, layer->server, &layer_corners);
    blur_apply_internal(tree, buf, origin_x, origin_y, surface->current.width,
                        surface->current.height, &box, layer_rounded ? &layer_corners : NULL,
                        opt);

update_popups:
    if (layer->layer_surface->popups.next) {
        struct wlr_xdg_popup *popup;
        wl_list_for_each(popup, &layer->layer_surface->popups, link)
        {
            woodland_effect_popup_update(popup);
        }
    }
}

void woodland_effect_layer_update(struct woodland_layer_surface *layer)
{
    if (!layer || !layer->layer_surface) {
        return;
    }
    /* 没有 blur、也没有装饰覆盖的 layer：什么都不用做（每次 commit 都会走这里） */
    if (!layer->effect.blur && !surface_deco_find(layer->layer_surface->surface)) {
        return;
    }
    woodland_effect_layer_blur(layer, layer->effect.blur ? &layer->effect.blur_region : NULL);
}

static void surface_deco_owner_update(struct wlr_surface *surface)
{
    struct wlr_xdg_popup *popup = wlr_xdg_popup_try_from_wlr_surface(surface);
    if (popup) {
        woodland_effect_popup_update(popup);
        return;
    }
    struct woodland_layer_surface *layer = woodland_layer_surface_from_wlr_surface(surface);
    if (layer) {
        woodland_effect_layer_blur(layer, layer->effect.blur ? &layer->effect.blur_region : NULL);
    }
}

void woodland_effect_surface_deco_set(struct wlr_surface *surface,
                                      const struct woodland_ssd_overrides *ov)
{
    if (!surface || !ov) {
        return;
    }
    struct woodland_surface_deco *d = surface_deco_find(surface);
    if (!d) {
        d = calloc(1, sizeof(*d));
        if (!d) {
            return;
        }
        wlr_addon_init(&d->addon, &surface->addons, NULL, &surface_deco_addon_impl);
    }
    d->ov = *ov;
    surface_deco_owner_update(surface);
}

void woodland_effect_surface_deco_clear(struct wlr_surface *surface)
{
    struct woodland_surface_deco *d = surface_deco_find(surface);
    if (!d) {
        return;
    }
    /* 先用空值把场景擦干净（圆角归零、deco 子树销毁），再删 addon，最后重算 blur */
    memset(&d->ov, 0, sizeof(d->ov));
    surface_deco_apply(surface);
    surface_deco_addon_destroy(&d->addon);
    surface_deco_owner_update(surface);
}

void woodland_effect_update(struct woodland_view *view)
{
    if (!view || !view->mapped) {
        return;
    }
    update_corners(view);
    update_blur(view);
    update_shadow(view);
    if (view->type == WOODLAND_VIEW_XDG && view->xdg_toplevel && view->xdg_toplevel->base &&
        view->xdg_toplevel->base->popups.next) {
        struct wlr_xdg_popup *popup;
        wl_list_for_each(popup, &view->xdg_toplevel->base->popups, link)
        {
            woodland_effect_popup_update(popup);
        }
    }
}

void woodland_effect_apply_scene_config(struct woodland_server *server)
{
    if (!server || !server->scene) {
        return;
    }
    const struct woodland_config *cfg = server->config;
    if (cfg) {
        wlr_scene_set_blur_data(server->scene, cfg->effects.blur_passes,
                                cfg->effects.blur_radius, (float)cfg->effects.blur_noise,
                                (float)cfg->effects.blur_brightness,
                                (float)cfg->effects.blur_contrast,
                                (float)cfg->effects.blur_saturation);
    }
    woodland_effect_outputs_update(server);
}

void woodland_effect_output_update(struct woodland_output *output)
{
    if (!output || !output->server || !output->wlr_output) {
        return;
    }
    struct woodland_server *server = output->server;
    bool enable = woodland_effect_server_blur_enabled(server);

    struct wlr_box box = {0};
    wlr_output_layout_get_box(server->output_layout, output->wlr_output, &box);
    if (box.width <= 0 || box.height <= 0) {
        enable = false;
    }

    if (!enable) {
        if (output->optimized_blur) {
            wlr_scene_node_destroy(&output->optimized_blur->node);
            output->optimized_blur = NULL;
        }
        return;
    }

    if (!output->optimized_blur) {
        output->optimized_blur =
            wlr_scene_optimized_blur_create(&server->scene->tree, box.width, box.height);
        if (!output->optimized_blur) {
            wlr_log(WLR_ERROR, "failed to create optimized blur node for %s",
                    output->wlr_output->name);
            return;
        }
        if (output->layer_tree[0]) {
            wlr_scene_node_place_above(&output->optimized_blur->node,
                                       &output->layer_tree[0]->node);
        }
        wlr_scene_node_set_position(&output->optimized_blur->node, box.x, box.y);
        wlr_scene_optimized_blur_mark_dirty(output->optimized_blur);
    } else {
        if (output->optimized_blur->node.x != box.x || output->optimized_blur->node.y != box.y) {
            wlr_scene_node_set_position(&output->optimized_blur->node, box.x, box.y);
            wlr_scene_optimized_blur_mark_dirty(output->optimized_blur);
        }
        wlr_scene_optimized_blur_set_size(output->optimized_blur, box.width, box.height);
    }
    wlr_scene_node_set_enabled(&output->optimized_blur->node, true);
}

void woodland_effect_output_destroy(struct woodland_output *output)
{
    if (output && output->optimized_blur) {
        wlr_scene_node_destroy(&output->optimized_blur->node);
        output->optimized_blur = NULL;
    }
}
void woodland_effect_outputs_update(struct woodland_server *server)
{
    if (!server || !server->outputs.next) {
        return;
    }
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link)
    {
        woodland_effect_output_update(output);
        for (int i = 0; i < 4; i++) {
            if (!output->layer_tree[i]) {
                continue;
            }
            struct wlr_scene_node *node;
            wl_list_for_each(node, &output->layer_tree[i]->children, link)
            {
                struct woodland_layer_surface *layer = node->data;
                if (!layer) {
                    continue;
                }
                woodland_effect_layer_blur(layer,
                                           layer->effect.blur ? &layer->effect.blur_region : NULL);
            }
        }
    }
}

void woodland_effect_set_opacity(struct woodland_view *view, float opacity)
{
    if (!view) {
        return;
    }
    if (!(opacity > 0.0f)) {
        opacity = 0.0f;
    } else if (opacity > 1.0f) {
        opacity = 1.0f;
    }
    float prev = effect_view_opacity(view);
    view->effect.opacity = opacity;
    view->effect.opacity_set = (opacity < 1.0f);
    if (prev == opacity || !view->scene_tree) {
        return;
    }
    struct wlr_scene_shadow *shadow = find_shadow_node(view->scene_tree);
    if (shadow && shadow->node.enabled) {
        struct woodland_effect_shadow params;
        if (woodland_effect_shadow_params(view, &params)) {
            params.color[3] *= opacity;
            wlr_scene_shadow_set_color(shadow, params.color);
        }
    }
    struct wlr_scene_blur *blur = find_blur_node(view->scene_tree);
    if (blur && blur->node.enabled) {
        wlr_scene_blur_set_alpha(blur, opacity);
    }
}

void woodland_effect_mark_blur_dirty(struct woodland_server *server)
{
    if (!server || !server->outputs.next) {
        return;
    }
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link)
    {
        if (output->optimized_blur) {
            wlr_scene_optimized_blur_mark_dirty(output->optimized_blur);
        }
    }
}

#else /* !WOODLAND_HAVE_EFFECTS */

void woodland_effect_update(struct woodland_view *view)
{
    (void)view;
}

void woodland_effect_set_opacity(struct woodland_view *view, float opacity)
{
    (void)view;
    (void)opacity;
}

void woodland_effect_blur_clear(struct wlr_scene_tree *tree)
{
    (void)tree;
}

bool woodland_effect_blur_apply(struct wlr_scene_tree *tree, int x, int y, int width,
                                int height, const struct wlr_box *region,
                                const struct woodland_effect_corners *corners,
                                bool only_bottom_layer)
{
    (void)tree;
    (void)x;
    (void)y;
    (void)width;
    (void)height;
    (void)region;
    (void)corners;
    (void)only_bottom_layer;
    return false;
}

void woodland_effect_layer_blur(struct woodland_layer_surface *layer, const struct wlr_box *region)
{
    (void)layer;
    (void)region;
}

bool woodland_effect_set_popup_blur_region(struct wlr_xdg_popup *popup,
                                           const pixman_region32_t *region)
{
    (void)popup;
    (void)region;
    return false;
}

void woodland_effect_clear_popup_blur_region(struct wlr_xdg_popup *popup)
{
    (void)popup;
}

void woodland_effect_popup_update(struct wlr_xdg_popup *popup)
{
    (void)popup;
}

void woodland_effect_layer_update(struct woodland_layer_surface *layer)
{
    (void)layer;
}

void woodland_effect_surface_deco_set(struct wlr_surface *surface,
                                      const struct woodland_ssd_overrides *ov)
{
    (void)surface;
    (void)ov;
}

void woodland_effect_surface_deco_clear(struct wlr_surface *surface)
{
    (void)surface;
}

void woodland_effect_apply_scene_config(struct woodland_server *server)
{
    (void)server;
}

void woodland_effect_output_update(struct woodland_output *output)
{
    (void)output;
}

void woodland_effect_output_destroy(struct woodland_output *output)
{
    (void)output;
}

void woodland_effect_outputs_update(struct woodland_server *server)
{
    (void)server;
}

void woodland_effect_mark_blur_dirty(struct woodland_server *server)
{
    (void)server;
}

#endif
