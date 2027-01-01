// SPDX-License-Identifier: GPL-2.0-only
/*
 * Xwayland 原生分辨率坐标映射：见 include/xwayland_scale.h。
 *
 * 做法参考 Umbriel（src/xwayland/outputs.cpp）：每个输出在 X 坐标下按物理
 * 尺寸摆放，位置按所有输出里最大的缩放放大——这样输出之间保持原有排布，
 * 且无论各自缩放多少都不会重叠。
 */
#include "config.h"
#include "xwayland_scale.h"

#include <limits.h>
#include <math.h>
#include <string.h>

#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "output.h"
#include "placement.h"
#include "woodland.h"

static int scaled(int value, double factor)
{
    return (int)lround((double)value * factor);
}

static int max_int(int a, int b)
{
    return a > b ? a : b;
}

/* 点到矩形的距离平方；点在矩形内为 0 */
static long long distance_squared(const struct wlr_box *box, int x, int y)
{
    long long dx = max_int(max_int(box->x - x, 0), x - (box->x + box->width - 1));
    long long dy = max_int(max_int(box->y - y, 0), y - (box->y + box->height - 1));
    return dx * dx + dy * dy;
}

static bool region_equal(const struct woodland_xwl_region *a, const struct woodland_xwl_region *b)
{
    return wlr_box_equal(&a->layout, &b->layout) && wlr_box_equal(&a->x, &b->x) &&
           a->scale == b->scale;
}

static double region_scale(const struct woodland_xwl_region *r)
{
    return r->scale > 0.0 ? r->scale : 1.0;
}

int woodland_xwl_to_x(const struct woodland_xwl_region *r, int layout_x)
{
    return r->x.x + scaled(layout_x - r->layout.x, region_scale(r));
}

int woodland_xwl_to_y(const struct woodland_xwl_region *r, int layout_y)
{
    return r->x.y + scaled(layout_y - r->layout.y, region_scale(r));
}

int woodland_xwl_to_layout_x(const struct woodland_xwl_region *r, int x)
{
    return r->layout.x + scaled(x - r->x.x, 1.0 / region_scale(r));
}

int woodland_xwl_to_layout_y(const struct woodland_xwl_region *r, int y)
{
    return r->layout.y + scaled(y - r->x.y, 1.0 / region_scale(r));
}

int woodland_xwl_to_x_width(const struct woodland_xwl_region *r, int width)
{
    return width == r->layout.width ? r->x.width : scaled(width, region_scale(r));
}

int woodland_xwl_to_x_height(const struct woodland_xwl_region *r, int height)
{
    return height == r->layout.height ? r->x.height : scaled(height, region_scale(r));
}

int woodland_xwl_to_layout_width(const struct woodland_xwl_region *r, int width)
{
    return width == r->x.width ? r->layout.width : scaled(width, 1.0 / region_scale(r));
}

int woodland_xwl_to_layout_height(const struct woodland_xwl_region *r, int height)
{
    return height == r->x.height ? r->layout.height : scaled(height, 1.0 / region_scale(r));
}

bool woodland_xwl_map_update(struct woodland_xwl_map *map, struct wlr_output_layout *layout)
{
    struct woodland_xwl_map next;
    memset(&next, 0, sizeof(next));
    next.enabled = map->enabled;
    next.scale = 1.0;

    struct wlr_box extents = {0};
    if (layout) {
        wlr_output_layout_get_box(layout, NULL, &extents);
    }

    double position_scale = 0;
    struct wlr_output_layout_output *lo;
    if (layout) {
        wl_list_for_each(lo, &layout->outputs, link)
        {
            if (next.count >= WOODLAND_XWL_MAX_OUTPUTS) {
                break;
            }
            struct wlr_output *output = lo->output;
            struct wlr_box box = {0};
            wlr_output_layout_get_box(layout, output, &box);
            if (wlr_box_empty(&box)) {
                continue;
            }
            struct woodland_xwl_region region = {
                .layout = box,
                .x = {.x = 0, .y = 0, .width = box.width, .height = box.height},
                .scale = 1.0,
            };
            if (map->enabled && output->scale > 0.0f) {
                region.scale = output->scale;
                wlr_output_transformed_resolution(output, &region.x.width, &region.x.height);
            }
            if (region.scale > position_scale) {
                position_scale = region.scale;
            }
            next.outputs[next.count] = output;
            next.regions[next.count] = region;
            next.count++;
        }
    }
    /* 最大缩放把输出之间拉开得至少和任何一个输出放大得一样多 */
    for (int i = 0; i < next.count; i++) {
        next.regions[i].x.x = scaled(next.regions[i].layout.x - extents.x, position_scale);
        next.regions[i].x.y = scaled(next.regions[i].layout.y - extents.y, position_scale);
    }
    next.fallback = (struct woodland_xwl_region){
        .layout = {.x = extents.x, .y = extents.y, .width = 0, .height = 0},
        .scale = 1.0,
    };
    next.scale = next.count > 0 ? position_scale : 1.0;

    bool changed = next.count != map->count || next.scale != map->scale ||
                   !region_equal(&next.fallback, &map->fallback);
    for (int i = 0; !changed && i < next.count; i++) {
        changed = next.outputs[i] != map->outputs[i] ||
                  !region_equal(&next.regions[i], &map->regions[i]);
    }
    *map = next;
    return changed;
}

void woodland_xwl_map_region(const struct woodland_xwl_map *map, const struct wlr_output *output,
                             int lx, int ly, struct woodland_xwl_region *out)
{
    const struct woodland_xwl_region *nearest = NULL;
    long long nearest_distance = LLONG_MAX;
    for (int i = 0; i < map->count; i++) {
        if (output && map->outputs[i] == output) {
            *out = map->regions[i];
            return;
        }
        long long d = distance_squared(&map->regions[i].layout, lx, ly);
        if (d < nearest_distance) {
            nearest = &map->regions[i];
            nearest_distance = d;
        }
    }
    *out = nearest ? *nearest : map->fallback;
}

void woodland_xwl_map_region_at_x(const struct woodland_xwl_map *map, int x, int y,
                                  struct woodland_xwl_region *out)
{
    const struct woodland_xwl_region *nearest = NULL;
    long long nearest_distance = LLONG_MAX;
    for (int i = 0; i < map->count; i++) {
        long long d = distance_squared(&map->regions[i].x, x, y);
        if (d < nearest_distance) {
            nearest = &map->regions[i];
            nearest_distance = d;
        }
    }
    *out = nearest ? *nearest : map->fallback;
}

struct wlr_box woodland_xwl_map_x_box(const struct woodland_xwl_map *map,
                                      const struct wlr_output *output)
{
    for (int i = 0; i < map->count; i++) {
        if (map->outputs[i] == output) {
            return map->regions[i].x;
        }
    }
    return (struct wlr_box){0};
}

bool woodland_xwl_view_region(struct woodland_view *view, struct woodland_xwl_region *out)
{
    if (!view || !view->server || view->type != WOODLAND_VIEW_XWAYLAND ||
        !(view->server->xwl_outputs || view->server->xwl_map.enabled ||
          view->server->xwl_map.count > 0) ||
        !view->scene_tree) {
        return false;
    }
    struct woodland_server *server = view->server;
    /* 绝不调 woodland_output_for_view / woodland_view_outer_box / woodland_view_content_box：
     * content_box 会反过来调本函数，形成无限递归。 */
    if (!view->placed) {
        struct woodland_output *wo = NULL;
        int lx = 0;
        int ly = 0;
        if (view->parent && view->parent->mapped && view->parent->scene_tree) {
            lx = view->parent->scene_tree->node.x;
            ly = view->parent->scene_tree->node.y;
            wo = woodland_output_at(server, lx, ly);
        } else if (server->cursor) {
            lx = (int)server->cursor->x;
            ly = (int)server->cursor->y;
            wo = woodland_output_at(server, server->cursor->x, server->cursor->y);
        }
        if (!wo) {
            wo = woodland_output_first(server);
        }
        woodland_xwl_map_region(&server->xwl_map, wo ? wo->wlr_output : NULL, lx, ly, out);
        return true;
    }

    int w = 0;
    int h = 0;
    if (view->scene_surface && view->scene_surface->buffer &&
        view->scene_surface->buffer->dst_width > 0 &&
        view->scene_surface->buffer->dst_height > 0) {
        w = view->scene_surface->buffer->dst_width;
        h = view->scene_surface->buffer->dst_height;
    }
#if WOODLAND_HAVE_XWAYLAND
    else if (view->xwayland_surface) {
        struct woodland_xwl_region origin_reg;
        woodland_xwl_map_region(&server->xwl_map, NULL, view->scene_tree->node.x,
                                view->scene_tree->node.y, &origin_reg);
        w = woodland_xwl_to_layout_width(&origin_reg, view->xwayland_surface->width);
        h = woodland_xwl_to_layout_height(&origin_reg, view->xwayland_surface->height);
    }
#endif

    int cx = view->scene_tree->node.x + w / 2;
    int cy = view->scene_tree->node.y + h / 2;
    struct woodland_output *wo = woodland_output_at(server, cx, cy);
    woodland_xwl_map_region(&server->xwl_map, wo ? wo->wlr_output : NULL, cx, cy, out);
    return true;
}

/* ==================== XSETTINGS 编码（参考 Umbriel xsettings.cpp） ==================== */

#define XSETTINGS_BASE_DPI (96.0 * 1024.0)
#define XSETTINGS_LSB_FIRST 0
#define XSETTINGS_TYPE_INTEGER 0
#define XSETTINGS_TYPE_STRING 1

struct xsettings_buf {
    uint8_t *data;
    size_t len;
    size_t cap;
    bool overflow;
};

static void xs_put_u8(struct xsettings_buf *b, uint8_t v)
{
    if (b->len + 1 > b->cap) {
        b->overflow = true;
        return;
    }
    b->data[b->len++] = v;
}

static void xs_put_u16(struct xsettings_buf *b, uint16_t v)
{
    xs_put_u8(b, (uint8_t)(v & 0xFFU));
    xs_put_u8(b, (uint8_t)(v >> 8U));
}

static void xs_put_u32(struct xsettings_buf *b, uint32_t v)
{
    xs_put_u8(b, (uint8_t)(v & 0xFFU));
    xs_put_u8(b, (uint8_t)((v >> 8U) & 0xFFU));
    xs_put_u8(b, (uint8_t)((v >> 16U) & 0xFFU));
    xs_put_u8(b, (uint8_t)((v >> 24U) & 0xFFU));
}

static void xs_put_padded(struct xsettings_buf *b, const char *s, size_t slen)
{
    size_t pad = (4 - (slen % 4)) % 4;
    if (b->len + slen + pad > b->cap) {
        b->overflow = true;
        return;
    }
    if (slen > 0) {
        memcpy(b->data + b->len, s, slen);
        b->len += slen;
    }
    for (size_t i = 0; i < pad; i++) {
        b->data[b->len++] = 0;
    }
}

static void xs_put_header(struct xsettings_buf *b, uint8_t type, const char *name, uint32_t serial)
{
    size_t nlen = strlen(name);
    xs_put_u8(b, type);
    xs_put_u8(b, 0);
    xs_put_u16(b, (uint16_t)nlen);
    xs_put_padded(b, name, nlen);
    xs_put_u32(b, serial);
}

static void xs_put_integer(struct xsettings_buf *b, const char *name, int32_t value, uint32_t serial)
{
    xs_put_header(b, XSETTINGS_TYPE_INTEGER, name, serial);
    xs_put_u32(b, (uint32_t)value);
}

static void xs_put_string(struct xsettings_buf *b, const char *name, const char *value,
                          uint32_t serial)
{
    size_t vlen = strlen(value);
    xs_put_header(b, XSETTINGS_TYPE_STRING, name, serial);
    xs_put_u32(b, (uint32_t)vlen);
    xs_put_padded(b, value, vlen);
}

void woodland_xsettings_for(double scale, const char *cursor_theme, int cursor_size,
                            struct woodland_xsettings_values *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    double effective = scale > 1.0 ? scale : 1.0;
    int32_t integer = (int32_t)floor(effective);
    if (integer < 1) {
        integer = 1;
    }
    int32_t xft_dpi = (int32_t)lround(XSETTINGS_BASE_DPI * effective);
    int base_cursor = cursor_size > 0 ? cursor_size : 24;

    out->window_scaling_factor = integer;
    out->unscaled_dpi = (int32_t)lround((double)xft_dpi / (double)integer);
    out->xft_dpi = xft_dpi;
    out->cursor_size = (int32_t)lround((double)base_cursor * effective);
    if (cursor_theme && cursor_theme[0]) {
        strncpy(out->cursor_theme, cursor_theme, sizeof(out->cursor_theme) - 1);
        out->cursor_theme[sizeof(out->cursor_theme) - 1] = '\0';
    }
}

size_t woodland_xsettings_encode(uint32_t serial,
                                 const struct woodland_xsettings_values *values,
                                 uint8_t *buf, size_t cap)
{
    if (!values || !buf || cap < 12) {
        return 0;
    }
    struct xsettings_buf b = {
        .data = buf,
        .len = 0,
        .cap = cap,
        .overflow = false,
    };
    bool has_theme = values->cursor_theme[0] != '\0';
    uint32_t count = has_theme ? 5U : 4U;

    xs_put_u8(&b, XSETTINGS_LSB_FIRST);
    xs_put_u8(&b, 0);
    xs_put_u8(&b, 0);
    xs_put_u8(&b, 0);
    xs_put_u32(&b, serial);
    xs_put_u32(&b, count);
    xs_put_integer(&b, "Gdk/WindowScalingFactor", values->window_scaling_factor, serial);
    xs_put_integer(&b, "Gdk/UnscaledDPI", values->unscaled_dpi, serial);
    xs_put_integer(&b, "Xft/DPI", values->xft_dpi, serial);
    xs_put_integer(&b, "Gtk/CursorThemeSize", values->cursor_size, serial);
    if (has_theme) {
        xs_put_string(&b, "Gtk/CursorThemeName", values->cursor_theme, serial);
    }
    return b.overflow ? 0 : b.len;
}

static bool xrm_line_is_xft_dpi(const char *line, size_t len)
{
    size_t i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
        i++;
    }
    if (len - i < 7 || strncmp(line + i, "Xft.dpi", 7) != 0) {
        return false;
    }
    i += 7;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
        i++;
    }
    return i < len && line[i] == ':';
}

static bool xrm_line_continues(const char *line, size_t len)
{
    size_t backslashes = 0;
    while (backslashes < len && line[len - 1 - backslashes] == '\\') {
        backslashes++;
    }
    return (backslashes % 2) == 1;
}

static size_t xrm_strip_trailing_nuls(const char *existing, size_t existing_len)
{
    while (existing_len > 0 && existing[existing_len - 1] == '\0') {
        existing_len--;
    }
    return existing_len;
}

static size_t xrm_next_entry(const char *existing, size_t existing_len, size_t start,
                             size_t *entry_end_out, bool *had_nl_out)
{
    size_t cursor = start;
    for (;;) {
        const char *nl = memchr(existing + cursor, '\n', existing_len - cursor);
        size_t line_end = nl ? (size_t)(nl - existing) : existing_len;
        bool cont = nl && xrm_line_continues(existing + cursor, line_end - cursor);
        size_t next = nl ? line_end + 1 : existing_len;
        if (!cont) {
            *entry_end_out = line_end;
            *had_nl_out = (nl != NULL);
            return next;
        }
        cursor = next;
    }
}

bool woodland_xrm_extract_dpi(const char *existing, size_t existing_len,
                              char *out, size_t out_cap, size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!existing || existing_len == 0) {
        return false;
    }
    existing_len = xrm_strip_trailing_nuls(existing, existing_len);
    bool found = false;
    size_t last_start = 0;
    size_t last_len = 0;
    size_t start = 0;
    while (start < existing_len) {
        size_t entry_end = 0;
        bool had_nl = false;
        size_t next = xrm_next_entry(existing, existing_len, start, &entry_end, &had_nl);
        size_t entry_len = entry_end - start;
        if (xrm_line_is_xft_dpi(existing + start, entry_len)) {
            found = true;
            last_start = start;
            last_len = entry_len;
        }
        start = next;
    }
    if (!found) {
        return false;
    }
    if (out_len) {
        *out_len = last_len;
    }
    if (!out || last_len >= out_cap) {
        return false;
    }
    if (last_len > 0) {
        memcpy(out, existing + last_start, last_len);
    }
    out[last_len] = '\0';
    return true;
}

bool woodland_xrm_replace_dpi(const char *existing, size_t existing_len,
                              const char *replacement, char *out,
                              size_t out_cap, size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!out || out_cap == 0) {
        return false;
    }
    size_t pos = 0;
    if (existing && existing_len > 0) {
        existing_len = xrm_strip_trailing_nuls(existing, existing_len);
        size_t start = 0;
        while (start < existing_len) {
            size_t entry_end = 0;
            bool had_nl = false;
            size_t next = xrm_next_entry(existing, existing_len, start, &entry_end, &had_nl);
            size_t entry_len = entry_end - start;
            if (!xrm_line_is_xft_dpi(existing + start, entry_len)) {
                size_t extra_nl =
                    (!had_nl && xrm_line_continues(existing + start, entry_len)) ? 2 : 1;
                if (pos + entry_len + extra_nl >= out_cap) {
                    return false;
                }
                if (entry_len > 0) {
                    memcpy(out + pos, existing + start, entry_len);
                    pos += entry_len;
                }
                for (size_t i = 0; i < extra_nl; i++) {
                    out[pos++] = '\n';
                }
            }
            start = next;
        }
    }

    if (replacement && replacement[0] != '\0') {
        size_t rlen = strlen(replacement);
        if (pos + rlen + 1 >= out_cap) {
            return false;
        }
        memcpy(out + pos, replacement, rlen);
        pos += rlen;
        out[pos++] = '\n';
    }

    out[pos] = '\0';
    if (out_len) {
        *out_len = pos;
    }
    return true;
}

size_t woodland_xrm_merge_dpi(const char *existing, size_t existing_len,
                              int dpi, char *out, size_t out_cap)
{
    char tail[64];
    int n = snprintf(tail, sizeof(tail), "Xft.dpi:\t%d", dpi);
    if (n <= 0 || (size_t)n >= sizeof(tail)) {
        return 0;
    }
    size_t written = 0;
    if (!woodland_xrm_replace_dpi(existing, existing_len, tail, out, out_cap, &written)) {
        return 0;
    }
    return written;
}

/* 泛化版 xrm_line_is_xft_dpi：按任意 key 判断该行是否匹配 */
static bool xrm_line_is_key(const char *line, size_t len, const char *key, size_t keylen)
{
    size_t i = 0;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
        i++;
    }
    if (len - i < keylen || strncmp(line + i, key, keylen) != 0) {
        return false;
    }
    i += keylen;
    while (i < len && (line[i] == ' ' || line[i] == '\t')) {
        i++;
    }
    return i < len && line[i] == ':';
}

/* 泛化版 woodland_xrm_extract_dpi：按任意 key 提取最后一个匹配的逻辑条目 */
bool woodland_xrm_extract_key(const char *existing, size_t existing_len,
                              const char *key, char *out, size_t out_cap, size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!existing || existing_len == 0 || !key) {
        return false;
    }
    size_t keylen = strlen(key);
    existing_len = xrm_strip_trailing_nuls(existing, existing_len);
    bool found = false;
    size_t last_start = 0;
    size_t last_len = 0;
    size_t start = 0;
    while (start < existing_len) {
        size_t entry_end = 0;
        bool had_nl = false;
        size_t next = xrm_next_entry(existing, existing_len, start, &entry_end, &had_nl);
        size_t entry_len = entry_end - start;
        if (xrm_line_is_key(existing + start, entry_len, key, keylen)) {
            found = true;
            last_start = start;
            last_len = entry_len;
        }
        start = next;
    }
    if (!found) {
        return false;
    }
    if (out_len) {
        *out_len = last_len;
    }
    if (!out || last_len >= out_cap) {
        return false;
    }
    if (last_len > 0) {
        memcpy(out, existing + last_start, last_len);
    }
    out[last_len] = '\0';
    return true;
}

/* 泛化版 woodland_xrm_replace_dpi：按任意 key 替换/移除/追加单行 */
static bool xrm_replace_key(const char *existing, size_t existing_len,
                            const char *key, const char *replacement,
                            char *out, size_t out_cap, size_t *out_len)
{
    if (out_len) {
        *out_len = 0;
    }
    if (!out || out_cap == 0 || !key) {
        return false;
    }
    size_t keylen = strlen(key);
    size_t pos = 0;
    if (existing && existing_len > 0) {
        existing_len = xrm_strip_trailing_nuls(existing, existing_len);
        size_t start = 0;
        while (start < existing_len) {
            size_t entry_end = 0;
            bool had_nl = false;
            size_t next = xrm_next_entry(existing, existing_len, start, &entry_end, &had_nl);
            size_t entry_len = entry_end - start;
            if (!xrm_line_is_key(existing + start, entry_len, key, keylen)) {
                size_t extra_nl =
                    (!had_nl && xrm_line_continues(existing + start, entry_len)) ? 2 : 1;
                if (pos + entry_len + extra_nl >= out_cap) {
                    return false;
                }
                if (entry_len > 0) {
                    memcpy(out + pos, existing + start, entry_len);
                    pos += entry_len;
                }
                for (size_t i = 0; i < extra_nl; i++) {
                    out[pos++] = '\n';
                }
            }
            start = next;
        }
    }

    if (replacement && replacement[0] != '\0') {
        size_t rlen = strlen(replacement);
        if (pos + rlen + 1 >= out_cap) {
            return false;
        }
        memcpy(out + pos, replacement, rlen);
        pos += rlen;
        out[pos++] = '\n';
    }

    out[pos] = '\0';
    if (out_len) {
        *out_len = pos;
    }
    return true;
}

/* 新写入的 bare value 不能带换行/控制字符，也不能以反斜杠结尾（续行符），
 * 否则会伪造出别的 RESOURCE_MANAGER 条目。 */
static bool xrm_value_is_safe(const char *value)
{
    if (!value || value[0] == '\0') {
        return false;
    }
    for (const unsigned char *p = (const unsigned char *)value; *p; p++) {
        if (*p < 0x20 || *p == 0x7f) {
            return false;
        }
    }
    size_t len = strlen(value);
    return value[len - 1] != '\\';
}

/* 滚动缓冲区合并：bare values 与 raw entries 二选一（raw_entries 优先）。 */
static size_t xrm_merge_impl(const char *existing, size_t existing_len,
                             const char *const *keys, const char *const *values,
                             const char *const *raw_entries, size_t n,
                             char *out, size_t out_cap)
{
    if (!out || out_cap == 0 || (n > 0 && (!keys || (!values && !raw_entries)))) {
        return 0;
    }
    if (n == 0) {
        /* 没有要合并的 key：原样拷贝（裁剪尾部 NUL） */
        size_t len = existing ? xrm_strip_trailing_nuls(existing, existing_len) : 0;
        if (len >= out_cap) {
            return 0;
        }
        if (len > 0) {
            memcpy(out, existing, len);
        }
        out[len] = '\0';
        return len;
    }

    /* 用一对缓冲区在 existing 与临时结果之间滚动：每个 key 一轮
     * xrm_replace_key，上一轮的输出作为下一轮的输入。 */
    char *cur = malloc(out_cap);
    char *scratch = malloc(out_cap);
    if (!cur || !scratch) {
        free(cur);
        free(scratch);
        return 0;
    }

    size_t cur_len = 0;
    if (existing && existing_len > 0) {
        size_t elen = xrm_strip_trailing_nuls(existing, existing_len);
        if (elen >= out_cap) {
            free(cur);
            free(scratch);
            return 0;
        }
        memcpy(cur, existing, elen);
        cur[elen] = '\0';
        cur_len = elen;
    } else {
        cur[0] = '\0';
    }

    bool ok = true;
    for (size_t i = 0; i < n && ok; i++) {
        char *formatted = NULL;
        const char *replacement = NULL;
        if (raw_entries) {
            replacement = (raw_entries[i] && raw_entries[i][0] != '\0') ? raw_entries[i] : NULL;
        } else if (values[i] && values[i][0] != '\0') {
            if (!xrm_value_is_safe(values[i])) {
                ok = false;
                break;
            }
            size_t need = strlen(keys[i]) + 2 + strlen(values[i]) + 1;
            formatted = malloc(need);
            if (!formatted) {
                ok = false;
                break;
            }
            snprintf(formatted, need, "%s:\t%s", keys[i], values[i]);
            replacement = formatted;
        }
        size_t written = 0;
        bool step_ok = xrm_replace_key(cur, cur_len, keys[i], replacement, scratch, out_cap,
                                       &written);
        free(formatted);
        if (!step_ok) {
            ok = false;
            break;
        }
        /* 交换 cur/scratch，避免每轮都 malloc */
        char *tmp = cur;
        cur = scratch;
        scratch = tmp;
        cur_len = written;
    }

    size_t result = 0;
    if (ok && cur_len < out_cap) {
        memcpy(out, cur, cur_len);
        out[cur_len] = '\0';
        result = cur_len;
    }
    free(cur);
    free(scratch);
    return result;
}

size_t woodland_xrm_merge_keys(const char *existing, size_t existing_len,
                               const char *const *keys, const char *const *values,
                               size_t n, char *out, size_t out_cap)
{
    return xrm_merge_impl(existing, existing_len, keys, values, NULL, n, out, out_cap);
}

size_t woodland_xrm_merge_entries(const char *existing, size_t existing_len,
                                  const char *const *keys,
                                  const char *const *entries, size_t n,
                                  char *out, size_t out_cap)
{
    return xrm_merge_impl(existing, existing_len, keys, NULL, entries, n, out, out_cap);
}
