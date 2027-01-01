// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_XWAYLAND_SCALE_H
#define WOODLAND_XWAYLAND_SCALE_H

/*
 * Xwayland 原生分辨率（native resolution）坐标映射。
 *
 * X11 客户端没有"每输出缩放"的概念。默认情况下 Xwayland 按输出的**逻辑**
 * 尺寸（物理 ÷ scale）建 X 屏幕，再由合成器把窗口放大 scale 倍：1.25 这类
 * 分数缩放下画面发糊，全屏游戏也只能选到比真实分辨率低的模式。
 *
 * 开启 [xwayland] native_resolution 后，Xwayland 经专用 xdg-output global
 * 看到每个输出的**物理**尺寸，窗口按 1 像素 = 1 物理像素渲染，合成器再把
 * 它缩回逻辑尺寸显示。此后 X 坐标 / 尺寸与合成器布局坐标 / 尺寸之间差一个
 * 缩放系数，所有交给 X11 或从 X11 收到的几何都要过这里的换算。
 *
 * 本文件只含纯几何换算（不依赖 Xwayland 协议），shell 与 xwayland 两侧共用。
 * 关闭 native_resolution 时 map->enabled == false，尺寸换算恒等（scale == 1），
 * 但只要 Xwayland 输出映射已激活，位置仍按输出布局 extents 平移到非负 X 坐标。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wlr/util/box.h>

struct wlr_output;
struct wlr_output_layout;
struct woodland_view;

#define WOODLAND_XWL_MAX_OUTPUTS 16

/** 一个输出的那一块布局，如何映射到 X 坐标。 */
struct woodland_xwl_region {
    struct wlr_box layout; // 布局（逻辑）坐标下的输出矩形
    struct wlr_box x;      // X 坐标下的输出矩形（原生分辨率时为物理尺寸）
    double scale;          // X 像素 / 布局单位：1，或该输出的缩放
};

struct woodland_xwl_map {
    bool enabled;  // native_resolution 是否启用；false 时 scale == 1（尺寸恒等，位置仍按 extents 平移）
    double scale;  // 所有输出里最大的缩放；输出间距按它放大，保证不重叠
    int count;
    const struct wlr_output *outputs[WOODLAND_XWL_MAX_OUTPUTS];
    struct woodland_xwl_region regions[WOODLAND_XWL_MAX_OUTPUTS];
    struct woodland_xwl_region fallback; // 没有任何输出时：平移到 X 原点
};

/**
 * 按输出布局重算 X 屏幕。X 根窗口只覆盖非负坐标，所以布局左上角当 X 原点。
 * 返回布局到 X 坐标的映射是否变了。
 */
bool woodland_xwl_map_update(struct woodland_xwl_map *map, struct wlr_output_layout *layout);

/** output 对应的区域；output 为空或不在布局里时取离 (lx,ly) 最近的输出。 */
void woodland_xwl_map_region(const struct woodland_xwl_map *map, const struct wlr_output *output,
                             int lx, int ly, struct woodland_xwl_region *out);

/** X 点 (x,y) 所在、或离它最近的输出区域。 */
void woodland_xwl_map_region_at_x(const struct woodland_xwl_map *map, int x, int y,
                                  struct woodland_xwl_region *out);

/** 某输出在 X 坐标下的矩形；不在布局里时为空矩形。 */
struct wlr_box woodland_xwl_map_x_box(const struct woodland_xwl_map *map,
                                      const struct wlr_output *output);

int woodland_xwl_to_x(const struct woodland_xwl_region *r, int layout_x);
int woodland_xwl_to_y(const struct woodland_xwl_region *r, int layout_y);
int woodland_xwl_to_layout_x(const struct woodland_xwl_region *r, int x);
int woodland_xwl_to_layout_y(const struct woodland_xwl_region *r, int y);
/* 长度换算：恰好等于整块输出时精确映射到另一侧的整块，不受取整影响 */
int woodland_xwl_to_x_width(const struct woodland_xwl_region *r, int width);
int woodland_xwl_to_x_height(const struct woodland_xwl_region *r, int height);
int woodland_xwl_to_layout_width(const struct woodland_xwl_region *r, int width);
int woodland_xwl_to_layout_height(const struct woodland_xwl_region *r, int height);

/**
 * view 当前所在输出的区域。Xwayland 输出映射未激活（xwl_outputs/enabled/count
 * 全空）、或不是 X11 视图时返回 false（调用方此时不做任何换算）。
 * native_resolution 关闭但输出映射激活时仍返回 true（scale == 1，仅做位置平移）。
 */
bool woodland_xwl_view_region(struct woodland_view *view, struct woodland_xwl_region *out);

/** XSETTINGS 缩放与 DPI 参数（供 GTK / Chromium / Electron / Steam 等读取）。 */
struct woodland_xsettings_values {
    int32_t window_scaling_factor;
    int32_t unscaled_dpi;
    int32_t xft_dpi;
    int32_t cursor_size;
    char cursor_theme[128];
};

/** 计算指定缩放、光标主题与基础尺寸对应的 XSETTINGS 参数。 */
void woodland_xsettings_for(double scale, const char *cursor_theme, int cursor_size,
                            struct woodland_xsettings_values *out);

/** 将 XSETTINGS 参数按 X11 _XSETTINGS_SETTINGS 二进制格式编码；返回字节数，失败返回 0。 */
size_t woodland_xsettings_encode(uint32_t serial,
                                 const struct woodland_xsettings_values *values,
                                 uint8_t *buf, size_t cap);

/** woodland_xwayland_move_by_wid() 返回码。 */
enum woodland_xwl_move_result {
    WOODLAND_XWL_MOVE_OK = 0,
    WOODLAND_XWL_MOVE_NO_WINDOW,
    WOODLAND_XWL_MOVE_OUT_OF_RANGE,
};

/**
 * 从已有 RESOURCE_MANAGER 字符串中提取最后一个 Xft.dpi 逻辑条目（识别 `\` 续行，
 * 不含结尾换行）。找到且缓冲区足够时写入 out 并返回 true；未找到返回 false 且
 * *out_len=0；找到但 out 为 NULL 或容量不足时返回 false 且 *out_len=实际长度。
 */
bool woodland_xrm_extract_dpi(const char *existing, size_t existing_len,
                              char *out, size_t out_cap, size_t *out_len);

/**
 * 将已有 RESOURCE_MANAGER 字符串中的 Xft.dpi 逻辑条目（识别 `\` 续行）替换为
 * replacement（不含结尾换行）；replacement 为 NULL 或空字符串时仅移除 Xft.dpi。
 * 成功写入返回 true 并更新 *out_len，缓冲区不足时返回 false。
 */
bool woodland_xrm_replace_dpi(const char *existing, size_t existing_len,
                              const char *replacement, char *out,
                              size_t out_cap, size_t *out_len);

/**
 * 将 Xft.dpi 合并进已有 RESOURCE_MANAGER 字符串：保留除 Xft.dpi 外的全部用户条目，
 * 并在末尾写入 "Xft.dpi:\t<dpi>\n"。返回写入字节数（不含结尾 NUL），缓冲区不足返回 0。
 */
size_t woodland_xrm_merge_dpi(const char *existing, size_t existing_len,
                              int dpi, char *out, size_t out_cap);

/**
 * 将任意多个 key 合并进已有 RESOURCE_MANAGER 字符串：保留未涉及的用户条目，
 * 按 keys[i]/values[i] 逐个替换或追加（values[i] 为 NULL 或空串时仅移除该
 * key，不追加）。values[i] 含换行/控制字符或以反斜杠结尾时拒绝合并（返回 0）。
 * keys/values 长度均为 n。返回写入字节数（不含结尾 NUL），
 * 缓冲区不足或任一中间步骤失败返回 0。
 */
size_t woodland_xrm_merge_keys(const char *existing, size_t existing_len,
                               const char *const *keys, const char *const *values,
                               size_t n, char *out, size_t out_cap);

/**
 * 与 woodland_xrm_merge_keys 相同，但 entries[i] 是完整逻辑条目
 * （如 "Xft.hintstyle:\thintslight"，可含 `\` 续行的多行原样条目），
 * 逐字替换/追加而不重新拼 key；NULL 或空串时移除该 key。
 * 用于把捕获到的用户原始条目原样恢复。
 */
size_t woodland_xrm_merge_entries(const char *existing, size_t existing_len,
                                  const char *const *keys,
                                  const char *const *entries, size_t n,
                                  char *out, size_t out_cap);

/**
 * 泛化版 woodland_xrm_extract_dpi：按任意 key 提取已有 RESOURCE_MANAGER
 * 字符串中最后一个匹配的逻辑条目（识别 `\` 续行，不含结尾换行）。语义与
 * woodland_xrm_extract_dpi 对 Xft.dpi 的行为一致，仅 key 名可变。
 */
bool woodland_xrm_extract_key(const char *existing, size_t existing_len,
                              const char *key, char *out, size_t out_cap, size_t *out_len);

#endif /* WOODLAND_XWAYLAND_SCALE_H */
