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

/* ---- 自绘浮层共用的绘制与主题辅助 ---- */

/*
 * 只吃 config 而不是整个 woodland_server：这一层是叶子库（ssd 与 shell 都链它），
 * 不该为了读两个配置项把聚合根拖进来。调用方传 server ? server->config : NULL。
 */
struct woodland_config;

/** cairo 圆角矩形路径（半径自动裁剪到短边一半）。 */
void woodland_ui_rounded_rect(cairo_t *cr, double x, double y, double w, double h,
                              double r);

/** 当前 appearance 强调色；未配置时回退到内置蓝色。分量范围 0~1。 */
void woodland_ui_accent_rgb(const struct woodland_config *config,
                            double *r, double *g, double *b);

/** 标题/菜单使用的字体描述串；未配置时回退到 "Sans 10"。 */
const char *woodland_ui_font_desc(const struct woodland_config *config);

#endif /* WOODLAND_UI_H */
