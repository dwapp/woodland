// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_SSD_ICON_H
#define WOODLAND_SSD_ICON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wlr/types/wlr_buffer.h>

struct woodland_view;

enum woodland_icon_source {
    WOODLAND_ICON_SOURCE_NONE = 0,
    WOODLAND_ICON_SOURCE_CLIENT_NAME,
    WOODLAND_ICON_SOURCE_CLIENT_BUFFER,
    WOODLAND_ICON_SOURCE_DESKTOP,
    WOODLAND_ICON_SOURCE_FALLBACK,
};

struct woodland_icon_buffer_input {
    struct wlr_buffer *buffer;
    int scale;
};

struct woodland_view_icon_buffer {
    struct wlr_buffer *buffer;
    int width;
    int height;
    int scale;
};

struct woodland_view_icon {
    char *name;
    struct woodland_view_icon_buffer *buffers;
    size_t buffer_count;
    uint64_t serial;
    enum woodland_icon_source last_source;
    bool has_pending;
    char *pending_name;
    struct woodland_view_icon_buffer *pending_buffers;
    size_t pending_buffer_count;
    struct wlr_buffer *cached_buffer;
    int cached_size;
    float cached_scale;
    uint64_t cached_serial;
};

void woodland_view_icon_set_pending(struct woodland_view_icon *icon, const char *name,
                                    const struct woodland_icon_buffer_input *buffers,
                                    size_t buffer_count);

bool woodland_view_icon_commit(struct woodland_view_icon *icon);

void woodland_view_icon_set(struct woodland_view_icon *icon, const char *name,
                            const struct woodland_icon_buffer_input *buffers,
                            size_t buffer_count);

void woodland_view_icon_finish(struct woodland_view_icon *icon);

const struct woodland_view_icon_buffer *
woodland_icon_choose_buffer(const struct woodland_view_icon *icon, int target_px);

const char *woodland_icon_source_name(enum woodland_icon_source source);

/**
 * 为指定视图加载/创建标题栏应用图标 buffer。
 *
 * 返回的是**缓存持有**的那份引用，调用方按借用处理：不要 drop、也不要 unlock，
 * 直接传给 `wlr_scene_buffer_create()` / `wlr_scene_buffer_set_buffer()`（它们自己会 lock）。
 * 缓存命中时直接给出 entry 里那份，未命中时新建后 lock 进缓存——两条路径的 refcount
 * 都只算缓存这一份，`free_cache_entry()`（icon.c）再用
 * `if (!buffer->dropped) wlr_buffer_drop(); wlr_buffer_unlock();` 兜住
 * 「调用方 drop 过 / 没 drop 过」两种情形，所以怎么写都不会漏。
 * @param view 目标视图（从中读取 app_id 与 title）
 * @param size 图标像素尺寸（宽高相同，例如 16 或 24）
 * @param scale 输出设备缩放比例
 */
struct wlr_buffer *woodland_ssd_get_icon_buffer(struct woodland_view *view, int size, float scale);

/**
 * 根据应用 ID 或名称检索图标绝对路径（返回 malloc 字符串，由调用方 free；
 * 未找到返回 NULL）。
 */
char *woodland_icon_find_path(const char *app_id);

/**
 * 从 .desktop 文件中解析 [Desktop Entry] 下的 Icon= 字段（返回 malloc 字符串，
 * 由调用方 free；未找到返回 NULL）。
 */
char *woodland_icon_from_desktop_file(const char *desktop_path);

/**
 * 释放图标缓存与已分配资源。
 */
void woodland_icon_cache_finish(void);

#endif /* WOODLAND_SSD_ICON_H */
