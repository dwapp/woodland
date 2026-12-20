// SPDX-License-Identifier: GPL-2.0-only
#include "icon.h"
#include "config.h"
#include "view.h"
#include "woodland.h"
#include "ui.h"
#include "woodland_config.h"

#include <cairo.h>
#include <ctype.h>
#include <drm_fourcc.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/util/log.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#if WOODLAND_HAVE_LIBRSVG
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wexpansion-to-defined"
#include <librsvg/rsvg.h>
#pragma GCC diagnostic pop
#endif

/* ==================== 默认回退应用图标绘制 ==================== */

static cairo_surface_t *create_fallback_icon(int size, float scale)
{
    int px = (int)(size * scale);
    if (px <= 0)
        px = 1;

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
    cairo_surface_set_device_scale(surf, scale, scale);
    cairo_t *c = cairo_create(surf);

    /* 绘制现代风格的小窗口轮廓：外框带圆角与顶部标题条 */
    double pad = size * 0.15;
    double w = size - 2 * pad;
    double h = size - 2 * pad;
    double r = size * 0.18;

    /* 窗口底色半透明柔和色 */
    cairo_set_source_rgba(c, 0.25, 0.55, 0.90, 0.18);
    cairo_new_sub_path(c);
    cairo_arc(c, pad + w - r, pad + r, r, -M_PI / 2, 0);
    cairo_arc(c, pad + w - r, pad + h - r, r, 0, M_PI / 2);
    cairo_arc(c, pad + r, pad + h - r, r, M_PI / 2, M_PI);
    cairo_arc(c, pad + r, pad + r, r, M_PI, 3 * M_PI / 2);
    cairo_close_path(c);
    cairo_fill_preserve(c);

    /* 窗口外框 */
    cairo_set_source_rgba(c, 0.25, 0.55, 0.90, 0.85);
    cairo_set_line_width(c, 1.25);
    cairo_stroke(c);

    /* 顶部小标题栏分隔线 */
    double th = h * 0.35;
    cairo_move_to(c, pad, pad + th);
    cairo_line_to(c, pad + w, pad + th);
    cairo_stroke(c);

    /* 标题栏 3 个小装饰点 */
    double dot_r = size * 0.05;
    double dot_y = pad + th * 0.5;
    cairo_set_source_rgba(c, 0.25, 0.55, 0.90, 0.90);
    for (int i = 0; i < 3; i++) {
        cairo_arc(c, pad + (i + 1) * (w * 0.22), dot_y, dot_r, 0, 2 * M_PI);
        cairo_fill(c);
    }

    cairo_surface_flush(surf);
    cairo_destroy(c);
    return surf;
}

/* ==================== .desktop 文件与 XDG 查找 ==================== */

char *woodland_icon_from_desktop_file(const char *desktop_path)
{
    if (!desktop_path) {
        return NULL;
    }
    FILE *f = fopen(desktop_path, "r");
    if (!f) {
        return NULL;
    }

    char line[512];
    bool in_desktop_entry = false;
    char *found_icon = NULL;

    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '#' || !*p)
            continue;

        if (*p == '[') {
            in_desktop_entry = (strncmp(p, "[Desktop Entry]", 15) == 0);
            continue;
        }

        if (in_desktop_entry && strncmp(p, "Icon=", 5) == 0) {
            char *val = p + 5;
            while (*val == ' ' || *val == '\t')
                val++;
            size_t len = strlen(val);
            while (len > 0 && (val[len - 1] == '\r' || val[len - 1] == '\n' ||
                               val[len - 1] == ' ' || val[len - 1] == '\t')) {
                val[--len] = '\0';
            }
            if (*val) {
                found_icon = strdup(val);
                break;
            }
        }
    }

    fclose(f);
    return found_icon;
}

static char *check_desktop_in_dir(const char *dir, const char *app_id)
{
    char path[1024];

    /* 1. <dir>/<app_id>.desktop */
    snprintf(path, sizeof(path), "%s/%s.desktop", dir, app_id);
    if (access(path, R_OK) == 0) {
        return woodland_icon_from_desktop_file(path);
    }

    /* 2. <dir>/<lowercase_app_id>.desktop */
    char lower_id[256];
    size_t i = 0;
    while (app_id[i] && i < sizeof(lower_id) - 1) {
        lower_id[i] = tolower((unsigned char)app_id[i]);
        i++;
    }
    lower_id[i] = '\0';
    snprintf(path, sizeof(path), "%s/%s.desktop", dir, lower_id);
    if (access(path, R_OK) == 0) {
        return woodland_icon_from_desktop_file(path);
    }

    /* 3. 若为反向域名 (如 org.gnome.Terminal)，尝试末尾段 Terminal */
    const char *last_dot = strrchr(app_id, '.');
    if (last_dot && last_dot[1]) {
        snprintf(path, sizeof(path), "%s/%s.desktop", dir, last_dot + 1);
        if (access(path, R_OK) == 0) {
            return woodland_icon_from_desktop_file(path);
        }
        char lower_last[256];
        size_t j = 0;
        while (last_dot[1 + j] && j < sizeof(lower_last) - 1) {
            lower_last[j] = tolower((unsigned char)last_dot[1 + j]);
            j++;
        }
        lower_last[j] = '\0';
        snprintf(path, sizeof(path), "%s/%s.desktop", dir, lower_last);
        if (access(path, R_OK) == 0) {
            return woodland_icon_from_desktop_file(path);
        }
    }

    return NULL;
}

static bool is_safe_icon_name(const char *s)
{
    if (!s || !*s) {
        return false;
    }
    if (strcmp(s, ".") == 0 || strcmp(s, "..") == 0) {
        return false;
    }
    size_t len = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '/' || *p == '\\') {
            return false;
        }
        len++;
        if (len > 255) {
            return false;
        }
    }
    return true;
}

static char *resolve_icon_name_from_desktop(const char *app_id)
{
    if (!is_safe_icon_name(app_id)) {
        return NULL;
    }

    /* 检索路径列表 */
    const char *dirs[] = {
        "/usr/share/applications",
        "/usr/local/share/applications",
    };

    /* 用户本地应用目录 */
    const char *home = getenv("HOME");
    if (home && *home) {
        char user_apps[1024];
        snprintf(user_apps, sizeof(user_apps), "%s/.local/share/applications", home);
        char *icon = check_desktop_in_dir(user_apps, app_id);
        if (icon)
            return icon;
    }

    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        char *icon = check_desktop_in_dir(dirs[i], app_id);
        if (icon)
            return icon;
    }

    return NULL;
}

static bool check_path_exists(const char *path, char **out)
{
    if (access(path, R_OK) == 0) {
        *out = strdup(path);
        return true;
    }
    return false;
}

/*
 * 在某个图标主题目录里找 target。
 *
 * 先找用户目录再找系统目录（~/.local/share/icons 优先，和 XDG_DATA_DIRS 的
 * 语义一致）；主题名由 treeland-appearance-manager 设，空表示不指定。
 */
static bool find_in_theme(const char *theme, const char *target, char **out)
{
    if (!is_safe_icon_name(theme) || !is_safe_icon_name(target)) {
        return false;
    }
    static const char *const subdirs[] = {
        "scalable/apps", "48x48/apps", "32x32/apps", "24x24/apps", "16x16/apps",
    };
    char root[512];
    char path[2048];
    const char *home = getenv("HOME");
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 0) {
            if (!home || !*home) {
                continue;
            }
            snprintf(root, sizeof(root), "%s/.local/share/icons/%s", home, theme);
        } else if (pass == 1) {
            snprintf(root, sizeof(root), "/usr/share/icons/%s", theme);
        } else {
            snprintf(root, sizeof(root), "/usr/local/share/icons/%s", theme);
        }
        for (size_t s = 0; s < sizeof(subdirs) / sizeof(subdirs[0]); s++) {
            snprintf(path, sizeof(path), "%s/%s/%s.svg", root, subdirs[s], target);
            if (check_path_exists(path, out)) {
                return true;
            }
            snprintf(path, sizeof(path), "%s/%s/%s.png", root, subdirs[s], target);
            if (check_path_exists(path, out)) {
                return true;
            }
            snprintf(path, sizeof(path), "%s/%s/%s", root, subdirs[s], target);
            if (check_path_exists(path, out)) {
                return true;
            }
        }
    }
    return false;
}

/* theme 为 NULL 时就是旧行为：只走 pixmaps + 内置主题表 */
static char *icon_find_path_by_name(const char *target, const char *theme, bool allow_abs_path)
{
    if (!target || !*target) {
        return NULL;
    }

    /* 1. 仅可信 .desktop 声明的 Icon= 允许绝对路径；客户端 icon_name / app_id 一律拒绝 */
    if (*target == '/') {
        if (allow_abs_path && access(target, R_OK) == 0) {
            return strdup(target);
        }
        return NULL;
    }

    if (!is_safe_icon_name(target)) {
        return NULL;
    }

    char *result = NULL;
    char path[1024];

    /* 2. 协议指定的图标主题：它排在通用主题表之前，这样 set_icon_theme
     * 才真的改变图标，而不是"没找到时才有区别" */
    if (find_in_theme(theme, target, &result)) {
        return result;
    }

    /* 3. 在 /usr/share/pixmaps/ 查找 */
    snprintf(path, sizeof(path), "/usr/share/pixmaps/%s.svg", target);
    if (check_path_exists(path, &result))
        return result;
    snprintf(path, sizeof(path), "/usr/share/pixmaps/%s.png", target);
    if (check_path_exists(path, &result))
        return result;
    snprintf(path, sizeof(path), "/usr/share/pixmaps/%s", target);
    if (check_path_exists(path, &result))
        return result;

    /* 4. 在标准主题目录检索 (hicolor / 系统常见主题；复用 find_in_theme 以
     * 先查 ~/.local/share/icons 再查系统目录，符合 XDG 规范) */
    static const char *const theme_names[] = {
        "hicolor",
        "Adwaita",
        "breeze",
        "bloom",
    };

    for (size_t t = 0; t < sizeof(theme_names) / sizeof(theme_names[0]); t++) {
        if (find_in_theme(theme_names[t], target, &result)) {
            return result;
        }
    }

    return NULL;
}

static char *icon_find_path(const char *app_id, const char *theme)
{
    if (!is_safe_icon_name(app_id)) {
        return NULL;
    }

    /* 先从 .desktop 获取实际 Icon 声明 */
    char *desktop_icon = resolve_icon_name_from_desktop(app_id);
    char *result = NULL;
    if (desktop_icon) {
        result = icon_find_path_by_name(desktop_icon, theme, true);
        free(desktop_icon);
    } else {
        result = icon_find_path_by_name(app_id, theme, false);
    }
    return result;
}

char *woodland_icon_find_path(const char *app_id)
{
    return icon_find_path(app_id, NULL);
}

/* ==================== 图像加载与渲染 ==================== */

static cairo_surface_t *load_image_surface(const char *filepath, int size, float scale)
{
    if (!filepath) {
        return NULL;
    }
    int px = (int)(size * scale);
    if (px <= 0)
        px = 1;

    size_t len = strlen(filepath);

    /* 1. PNG 文件加载 */
    if (len > 4 && strcasecmp(filepath + len - 4, ".png") == 0) {
        cairo_surface_t *source = cairo_image_surface_create_from_png(filepath);
        if (cairo_surface_status(source) == CAIRO_STATUS_SUCCESS) {
            int sw = cairo_image_surface_get_width(source);
            int sh = cairo_image_surface_get_height(source);
            if (sw > 0 && sh > 0) {
                cairo_surface_t *dest = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
                cairo_surface_set_device_scale(dest, scale, scale);
                cairo_t *cr = cairo_create(dest);
                cairo_scale(cr, (double)size / sw, (double)size / sh);
                cairo_set_source_surface(cr, source, 0, 0);
                cairo_paint(cr);
                cairo_destroy(cr);
                cairo_surface_destroy(source);
                cairo_surface_flush(dest);
                return dest;
            }
        }
        cairo_surface_destroy(source);
    }

    /* 2. SVG 矢量文件加载 */
#if WOODLAND_HAVE_LIBRSVG
    if (len > 4 && strcasecmp(filepath + len - 4, ".svg") == 0) {
        GError *err = NULL;
        RsvgHandle *handle = rsvg_handle_new_from_file(filepath, &err);
        if (handle) {
            cairo_surface_t *dest = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
            cairo_surface_set_device_scale(dest, scale, scale);
            cairo_t *cr = cairo_create(dest);
            RsvgRectangle viewport = {.x = 0, .y = 0, .width = size, .height = size};
            rsvg_handle_render_document(handle, cr, &viewport, NULL);
            cairo_destroy(cr);
            g_object_unref(handle);
            cairo_surface_flush(dest);
            return dest;
        }
        if (err) {
            g_error_free(err);
        }
    }
#endif

    return NULL;
}

/* ==================== 客户端图标拷贝与缩放 ==================== */

static void release_wlr_buffer(struct wlr_buffer *buf)
{
    if (!buf) {
        return;
    }
    if (!buf->dropped) {
        wlr_buffer_drop(buf);
    }
    wlr_buffer_unlock(buf);
}

static struct wlr_buffer *copy_client_icon_buffer(struct wlr_buffer *src)
{
    if (!src || src->width <= 0 || src->height <= 0 || src->width != src->height ||
        src->width > 1024) {
        return NULL;
    }

    int w = src->width;
    int h = src->height;

    void *data = NULL;
    uint32_t format = 0;
    size_t src_stride = 0;
    if (!wlr_buffer_begin_data_ptr_access(src, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format,
                                          &src_stride)) {
        wlr_log(WLR_DEBUG, "client icon: failed to map wlr_buffer %dx%d", w, h);
        return NULL;
    }

    if (!data || src_stride < (size_t)w * 4) {
        wlr_buffer_end_data_ptr_access(src);
        return NULL;
    }

    if (format != DRM_FORMAT_ARGB8888 && format != DRM_FORMAT_XRGB8888 &&
        format != DRM_FORMAT_ABGR8888 && format != DRM_FORMAT_XBGR8888) {
        wlr_buffer_end_data_ptr_access(src);
        wlr_log(WLR_DEBUG, "client icon: unsupported shm format 0x%x", format);
        return NULL;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        wlr_buffer_end_data_ptr_access(src);
        return NULL;
    }

    unsigned char *dst_base = cairo_image_surface_get_data(surf);
    int dst_stride = cairo_image_surface_get_stride(surf);
    const unsigned char *src_base = data;

    for (int y = 0; y < h; y++) {
        const uint8_t *src_row = src_base + (size_t)y * src_stride;
        uint8_t *dst_row = dst_base + (size_t)y * (size_t)dst_stride;
        if (format == DRM_FORMAT_ARGB8888) {
            memcpy(dst_row, src_row, (size_t)w * 4);
        } else {
            const uint32_t *sp = (const uint32_t *)src_row;
            uint32_t *dp = (uint32_t *)dst_row;
            for (int x = 0; x < w; x++) {
                uint32_t px = sp[x];
                switch (format) {
                case DRM_FORMAT_XRGB8888:
                    dp[x] = px | 0xFF000000u;
                    break;
                case DRM_FORMAT_ABGR8888:
                    dp[x] = (px & 0xFF00FF00u) | ((px & 0x00FF0000u) >> 16) |
                            ((px & 0x000000FFu) << 16);
                    break;
                case DRM_FORMAT_XBGR8888:
                    dp[x] = 0xFF000000u | (px & 0x0000FF00u) | ((px & 0x00FF0000u) >> 16) |
                            ((px & 0x000000FFu) << 16);
                    break;
                default:
                    dp[x] = px;
                    break;
                }
            }
        }
    }

    cairo_surface_mark_dirty(surf);
    wlr_buffer_end_data_ptr_access(src);

    struct wlr_buffer *buf = woodland_ui_wrap_cairo_surface(surf, w, h);
    if (!buf) {
        return NULL;
    }
    return wlr_buffer_lock(buf);
}

static cairo_surface_t *scale_wlr_buffer(struct wlr_buffer *src, int px)
{
    if (!src || px <= 0 || src->width <= 0 || src->height <= 0) {
        return NULL;
    }

    void *data = NULL;
    uint32_t format = 0;
    size_t src_stride = 0;
    if (!wlr_buffer_begin_data_ptr_access(src, WLR_BUFFER_DATA_PTR_ACCESS_READ, &data, &format,
                                          &src_stride)) {
        return NULL;
    }
    if (!data || format != DRM_FORMAT_ARGB8888 || src_stride < (size_t)src->width * 4 ||
        src_stride > (size_t)INT_MAX) {
        wlr_buffer_end_data_ptr_access(src);
        return NULL;
    }

    cairo_surface_t *tmp = cairo_image_surface_create_for_data(
        data, CAIRO_FORMAT_ARGB32, src->width, src->height, (int)src_stride);
    if (cairo_surface_status(tmp) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(tmp);
        wlr_buffer_end_data_ptr_access(src);
        return NULL;
    }

    cairo_surface_t *dest = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px, px);
    if (cairo_surface_status(dest) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(dest);
        cairo_surface_destroy(tmp);
        wlr_buffer_end_data_ptr_access(src);
        return NULL;
    }

    cairo_t *cr = cairo_create(dest);
    cairo_scale(cr, (double)px / src->width, (double)px / src->height);
    cairo_set_source_surface(cr, tmp, 0, 0);
    cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_GOOD);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_destroy(cr);
    cairo_surface_flush(dest);

    cairo_surface_destroy(tmp);
    wlr_buffer_end_data_ptr_access(src);
    return dest;
}

const char *woodland_icon_source_name(enum woodland_icon_source source)
{
    switch (source) {
    case WOODLAND_ICON_SOURCE_CLIENT_NAME:
        return "client_name";
    case WOODLAND_ICON_SOURCE_CLIENT_BUFFER:
        return "client_buffer";
    case WOODLAND_ICON_SOURCE_DESKTOP:
        return "desktop";
    case WOODLAND_ICON_SOURCE_FALLBACK:
        return "fallback";
    case WOODLAND_ICON_SOURCE_NONE:
    default:
        return "none";
    }
}

const struct woodland_view_icon_buffer *
woodland_icon_choose_buffer(const struct woodland_view_icon *icon, int target_px)
{
    if (!icon || !icon->buffers || icon->buffer_count == 0) {
        return NULL;
    }
    if (target_px <= 0) {
        target_px = 1;
    }

    const struct woodland_view_icon_buffer *best = NULL;
    int best_dist = -INT_MAX;

    for (size_t i = 0; i < icon->buffer_count; i++) {
        const struct woodland_view_icon_buffer *cur = &icon->buffers[i];
        if (!cur->buffer || cur->width <= 0) {
            continue;
        }
        int curr_dist = cur->width - target_px;
        bool curr_is_better;
        if (!best) {
            curr_is_better = true;
        } else if ((curr_dist < 0 && best_dist >= 0) || (curr_dist >= 0 && best_dist < 0)) {
            /* 优先选 >= 目标像素的图（向下缩放比放大更清晰） */
            curr_is_better = curr_dist >= 0;
        } else {
            curr_is_better = abs(curr_dist) < abs(best_dist);
        }
        if (curr_is_better) {
            best_dist = curr_dist;
            best = cur;
        }
    }

    return best;
}

static void clear_view_icon_cache(struct woodland_view_icon *icon)
{
    if (icon->cached_buffer) {
        release_wlr_buffer(icon->cached_buffer);
        icon->cached_buffer = NULL;
    }
    icon->cached_size = 0;
    icon->cached_scale = 0.0f;
    icon->cached_serial = 0;
}

static void release_icon_buffers(struct woodland_view_icon_buffer *buffers, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        release_wlr_buffer(buffers[i].buffer);
    }
    free(buffers);
}

static void clear_pending_icon(struct woodland_view_icon *icon)
{
    release_icon_buffers(icon->pending_buffers, icon->pending_buffer_count);
    icon->pending_buffers = NULL;
    icon->pending_buffer_count = 0;
    free(icon->pending_name);
    icon->pending_name = NULL;
    icon->has_pending = false;
}

void woodland_view_icon_finish(struct woodland_view_icon *icon)
{
    if (!icon) {
        return;
    }
    clear_pending_icon(icon);
    clear_view_icon_cache(icon);
    release_icon_buffers(icon->buffers, icon->buffer_count);
    icon->buffers = NULL;
    icon->buffer_count = 0;
    free(icon->name);
    icon->name = NULL;
    icon->last_source = WOODLAND_ICON_SOURCE_NONE;
}

void woodland_view_icon_set_pending(struct woodland_view_icon *icon, const char *name,
                                    const struct woodland_icon_buffer_input *buffers,
                                    size_t buffer_count)
{
    if (!icon) {
        return;
    }

    const char *norm_name = (name && name[0] != '\0') ? name : NULL;
    char *new_name = norm_name ? strdup(norm_name) : NULL;
    if (norm_name && !new_name) {
        wlr_log(WLR_ERROR, "client icon: failed to copy icon name");
    }

    struct woodland_view_icon_buffer *new_buffers = NULL;
    size_t new_count = 0;
    if (buffers && buffer_count > 0) {
        new_buffers = calloc(buffer_count, sizeof(*new_buffers));
        if (new_buffers) {
            for (size_t i = 0; i < buffer_count; i++) {
                struct wlr_buffer *copy = copy_client_icon_buffer(buffers[i].buffer);
                if (!copy) {
                    continue;
                }
                new_buffers[new_count].buffer = copy;
                new_buffers[new_count].width = copy->width;
                new_buffers[new_count].height = copy->height;
                new_buffers[new_count].scale = buffers[i].scale > 0 ? buffers[i].scale : 1;
                new_count++;
            }
            if (new_count == 0) {
                free(new_buffers);
                new_buffers = NULL;
            }
        } else {
            wlr_log(WLR_ERROR, "client icon: failed to allocate buffer list");
        }
    }

    clear_pending_icon(icon);
    icon->pending_name = new_name;
    icon->pending_buffers = new_buffers;
    icon->pending_buffer_count = new_count;
    icon->has_pending = true;
}

bool woodland_view_icon_commit(struct woodland_view_icon *icon)
{
    if (!icon || !icon->has_pending) {
        return false;
    }

    clear_view_icon_cache(icon);
    release_icon_buffers(icon->buffers, icon->buffer_count);
    free(icon->name);

    icon->name = icon->pending_name;
    icon->buffers = icon->pending_buffers;
    icon->buffer_count = icon->pending_buffer_count;
    icon->pending_name = NULL;
    icon->pending_buffers = NULL;
    icon->pending_buffer_count = 0;
    icon->has_pending = false;
    icon->serial++;
    icon->last_source = WOODLAND_ICON_SOURCE_NONE;
    return true;
}

void woodland_view_icon_set(struct woodland_view_icon *icon, const char *name,
                            const struct woodland_icon_buffer_input *buffers,
                            size_t buffer_count)
{
    if (!icon) {
        return;
    }
    woodland_view_icon_set_pending(icon, name, buffers, buffer_count);
    (void)woodland_view_icon_commit(icon);
}

/* ==================== 简易 LRU 图标缓存 ==================== */

struct icon_cache_entry {
    struct wl_list link;
    char *app_id;
    /* 图标主题：同一个 app_id 在不同主题下是不同的图，缓存键必须带上它，
     * 否则切主题后老窗口还拿着旧图标（看着像只对了一部分窗口生效） */
    char *theme;
    bool direct_name;
    bool is_fallback;
    int size;
    float scale;
    struct wlr_buffer *buffer;
};

static struct wl_list icon_cache = {&icon_cache, &icon_cache};

static void free_cache_entry(struct icon_cache_entry *entry)
{
    wl_list_remove(&entry->link);
    free(entry->app_id);
    free(entry->theme);
    release_wlr_buffer(entry->buffer);
    free(entry);
}

void woodland_icon_cache_finish(void)
{
    struct icon_cache_entry *entry, *tmp;
    wl_list_for_each_safe(entry, tmp, &icon_cache, link)
    {
        free_cache_entry(entry);
    }
}

static struct wlr_buffer *cache_lookup(const char *key, const char *theme, bool direct_name,
                                       int size, float scale, bool *out_fallback)
{
    const char *want_theme = theme ? theme : "";
    struct icon_cache_entry *entry;
    wl_list_for_each(entry, &icon_cache, link)
    {
        const char *entry_theme = entry->theme ? entry->theme : "";
        if (entry->direct_name == direct_name && entry->size == size && entry->scale == scale &&
            strcmp(entry->app_id, key) == 0 && strcmp(entry_theme, want_theme) == 0) {
            if (out_fallback) {
                *out_fallback = entry->is_fallback;
            }
            return entry->buffer;
        }
    }
    return NULL;
}

static void cache_store(const char *key, const char *theme, bool direct_name, bool is_fallback,
                        int size, float scale, struct wlr_buffer *buf)
{
    if (wl_list_length(&icon_cache) >= 64) {
        struct icon_cache_entry *oldest = wl_container_of(icon_cache.prev, oldest, link);
        free_cache_entry(oldest);
    }

    struct icon_cache_entry *new_entry = calloc(1, sizeof(*new_entry));
    if (new_entry) {
        new_entry->app_id = strdup(key);
        new_entry->theme = theme ? strdup(theme) : NULL;
        if (!new_entry->app_id || (theme && !new_entry->theme)) {
            free(new_entry->app_id);
            free(new_entry->theme);
            free(new_entry);
            return;
        }
        new_entry->direct_name = direct_name;
        new_entry->is_fallback = is_fallback;
        new_entry->size = size;
        new_entry->scale = scale;
        new_entry->buffer = wlr_buffer_lock(buf);
        wl_list_insert(&icon_cache, &new_entry->link);
    }
}

struct wlr_buffer *woodland_ssd_get_icon_buffer(struct woodland_view *view, int size, float scale)
{
    if (!view || size <= 0) {
        return NULL;
    }

    if (!(scale > 0.0f)) {
        scale = 1.0f;
    }

    int px = (int)(size * scale);
    if (px <= 0) {
        px = 1;
    }

    /* 图标主题来自 treeland-appearance-manager（写进 config）；没设过就是 NULL，
     * 走内置主题表的老路径 */
    const char *theme = (view->server && view->server->config)
                            ? view->server->config->appearance.icon_theme
                            : NULL;

    /* 1a. 客户端 icon_name（直接按 XDG 图标名查找，不走 .desktop、禁止绝对路径；失败不缓存 fallback） */
    if (view->icon.name && view->icon.name[0]) {
        struct wlr_buffer *hit = cache_lookup(view->icon.name, theme, true, size, scale, NULL);
        if (hit) {
            view->icon.last_source = WOODLAND_ICON_SOURCE_CLIENT_NAME;
            return hit;
        }
        char *icon_path = icon_find_path_by_name(view->icon.name, theme, false);
        cairo_surface_t *surf = NULL;
        if (icon_path) {
            surf = load_image_surface(icon_path, size, scale);
            free(icon_path);
        }
        if (surf) {
            struct wlr_buffer *buf = woodland_ui_wrap_cairo_surface(surf, px, px);
            if (buf) {
                cache_store(view->icon.name, theme, true, false, size, scale, buf);
                view->icon.last_source = WOODLAND_ICON_SOURCE_CLIENT_NAME;
                return buf;
            }
        }
    }

    /* 1b. 客户端像素 buffer（按目标物理像素选最佳分辨率，必要时缩放并缓存在视图自身） */
    if (view->icon.buffer_count > 0) {
        if (view->icon.cached_buffer && view->icon.cached_size == size &&
            view->icon.cached_scale == scale && view->icon.cached_serial == view->icon.serial) {
            view->icon.last_source = WOODLAND_ICON_SOURCE_CLIENT_BUFFER;
            return view->icon.cached_buffer;
        }
        const struct woodland_view_icon_buffer *best =
            woodland_icon_choose_buffer(&view->icon, px);
        if (best) {
            if (best->width == px && best->height == px) {
                view->icon.last_source = WOODLAND_ICON_SOURCE_CLIENT_BUFFER;
                return best->buffer;
            }
            cairo_surface_t *scaled = scale_wlr_buffer(best->buffer, px);
            if (scaled) {
                struct wlr_buffer *buf = woodland_ui_wrap_cairo_surface(scaled, px, px);
                if (buf) {
                    clear_view_icon_cache(&view->icon);
                    view->icon.cached_buffer = wlr_buffer_lock(buf);
                    view->icon.cached_size = size;
                    view->icon.cached_scale = scale;
                    view->icon.cached_serial = view->icon.serial;
                    view->icon.last_source = WOODLAND_ICON_SOURCE_CLIENT_BUFFER;
                    return buf;
                }
            }
        }
    }

    /* 2. 服务端 .desktop / app_id 查找与内置回退 */
    const char *app_id = view->app_id ? view->app_id : view->title;
    if (!app_id) {
        app_id = "default";
    }

    bool is_fallback = false;
    struct wlr_buffer *hit = cache_lookup(app_id, theme, false, size, scale, &is_fallback);
    if (hit) {
        view->icon.last_source =
            is_fallback ? WOODLAND_ICON_SOURCE_FALLBACK : WOODLAND_ICON_SOURCE_DESKTOP;
        return hit;
    }

    char *icon_path = icon_find_path(app_id, theme);
    cairo_surface_t *surf = NULL;
    if (icon_path) {
        surf = load_image_surface(icon_path, size, scale);
        free(icon_path);
    }

    is_fallback = false;
    if (!surf) {
        surf = create_fallback_icon(size, scale);
        is_fallback = true;
    }

    struct wlr_buffer *buf = woodland_ui_wrap_cairo_surface(surf, px, px);
    if (!buf) {
        return NULL;
    }

    cache_store(app_id, theme, false, is_fallback, size, scale, buf);
    view->icon.last_source =
        is_fallback ? WOODLAND_ICON_SOURCE_FALLBACK : WOODLAND_ICON_SOURCE_DESKTOP;
    return buf;
}
