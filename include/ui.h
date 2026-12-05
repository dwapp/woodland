// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_UI_H
#define WOODLAND_UI_H

#include <stdbool.h>
#include <stddef.h>

#include <cairo.h>
#include <wlr/types/wlr_buffer.h>

/*
 * 合成器自绘 UI 的公共件。
 *
 * 窗口菜单 / 切换器 / 多任务视图都走同一条路：cairo 画到 image surface，
 * 再包成 wlr_buffer 交给 scene。包装层一旦各自复制，缓冲区格式、stride
 * 类型、失败时的 surface 归属就会慢慢分叉，所以统一放在这里。
 */

/**
 * 把 cairo image surface 包成 wlr_buffer。
 *
 * 成功与否都会接管 surf：失败时内部销毁，调用方不要再碰它。
 * width/height 只作为 surface 尺寸拿不到时的回退值。
 */
struct wlr_buffer *woodland_ui_wrap_cairo_surface(cairo_surface_t *surf, int width, int height);

/** LC_ALL / LC_MESSAGES / LANG 以 "zh" 开头即视为中文界面。 */
bool woodland_ui_is_zh_locale(void);

#endif /* WOODLAND_UI_H */
