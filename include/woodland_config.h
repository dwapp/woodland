// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_WOODLAND_CONFIG_H
#define WOODLAND_WOODLAND_CONFIG_H

#include "config.h"
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wlr/util/box.h>

#include "anim.h"
#include "magnifier.h"
#include "placement.h"
#include "window_rules.h"

struct woodland_server;
struct woodland_json;

/*
 * general.workspace_count 的取值范围。
 *
 * 上限不是随手定的：treeland-compositor-action 的工作区动作把“切到第 N 个
 * 工作区”编码成 1..12，超过 12 就没有协议动作能到达那个工作区；下限是 1，
 * 一个工作区都没有的会话没有意义。workspace.c 建组时按同一个范围夹取。
 */
#define WOODLAND_WORKSPACE_COUNT_DEFAULT 10
#define WOODLAND_WORKSPACE_COUNT_MAX 12

struct woodland_config_general {
    enum woodland_placement_policy placement_policy;
    bool placement_specified;
    uint32_t workspace_count;
    /*
     * 新建工作区的默认布局（enum woodland_layout_mode 的数值）。
     *
     * **每工作区独立**：这个值只在建工作区时用一次，之后各工作区可以各自改成
     * 别的布局（见 woodland_workspace_layout_set_mode）。默认 stacking =
     * 不排几何，保持现有浮动行为，所以引入布局层不改变任何已有行为。
     */
    uint32_t default_layout;
    bool focus_follows_mouse;
    int32_t snap_distance;
    bool snap_preview;
    /*
     * 贴边预览的样式。color 是 0xAARRGGBB：RGB 是色调，A 是**边框**不透明度；
     * 填充另给 opacity（同一个 RGB、更低的不透明度），边框宽度单独给。
     *
     * color_specified 和 ssd.colors_specified 同一个用途：默认色固定写死，
     * 光看数值分不出"用户要这个色"和"没写所以拿默认"。没写时跟随
     * treeland-appearance 的强调色（accent），写了就以文件为准。
     */
    uint32_t snap_preview_color;
    bool snap_preview_color_specified;
    double snap_preview_opacity;
    int32_t snap_preview_border_width;
    bool allow_tearing;
};

struct woodland_config_decorations {
    bool enabled;
    int32_t titlebar_height;
    int32_t border_width;
    int32_t button_width;
    int32_t resize_grab_width;
    char *font;
    uint32_t active_title_color; /* 0xAARRGGBB */
    uint32_t inactive_title_color;
    uint32_t active_border_color;
    uint32_t inactive_border_color;
    /*
     * 文件里显式给过颜色。默认色与内置浅色调色板同值，光看数值分不出
     * "用户要这个颜色"和"没写所以拿默认"——而 treeland-appearance 的
     * 深色方案要不要盖掉它们，取决于这个区分。
     */
    bool colors_specified;
};

struct woodland_config_keyboard {
    char *layout;
    char *variant;
    char *options;
    char *model;
    int32_t repeat_rate;
    int32_t repeat_delay;
};

/*
 * [input.touchpad] 枚举项。零值一律是 UNSET（calloc/默认初始化天然未配置），
 * 未配置的设备保持 libinput 默认值不被覆盖；与 window_rules 的三态布尔同一
 * 思路："没写"和"明确要求关闭"必须能区分。
 */
enum woodland_touchpad_tap_map {
    WOODLAND_TOUCHPAD_TAP_MAP_UNSET = 0,
    WOODLAND_TOUCHPAD_TAP_MAP_LRM,
    WOODLAND_TOUCHPAD_TAP_MAP_LMR,
};

enum woodland_touchpad_click_method {
    WOODLAND_TOUCHPAD_CLICK_METHOD_UNSET = 0,
    WOODLAND_TOUCHPAD_CLICK_METHOD_NONE,
    WOODLAND_TOUCHPAD_CLICK_METHOD_BUTTON_AREAS,
    WOODLAND_TOUCHPAD_CLICK_METHOD_CLICKFINGER,
};

enum woodland_touchpad_clickfinger_map {
    WOODLAND_TOUCHPAD_CLICKFINGER_MAP_UNSET = 0,
    WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LRM,
    WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LMR,
};

enum woodland_touchpad_scroll_method {
    WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET = 0,
    WOODLAND_TOUCHPAD_SCROLL_METHOD_NONE,
    WOODLAND_TOUCHPAD_SCROLL_METHOD_2FG,
    WOODLAND_TOUCHPAD_SCROLL_METHOD_EDGE,
};

enum woodland_touchpad_send_events {
    WOODLAND_TOUCHPAD_SEND_EVENTS_UNSET = 0,
    WOODLAND_TOUCHPAD_SEND_EVENTS_ENABLED,
    WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED,
    WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE,
};

struct woodland_config_touchpad {
    bool tap_to_click;
    bool natural_scroll;
    double accel_speed;
    char *accel_profile; /* "flat" | "adaptive" */
    /* 以下为扩展项（对齐 labwc <libinput><device>），UNSET 表示不覆盖设备默认 */
    enum woodland_touchpad_tap_map tap_button_map;
    enum woodland_tri tap_and_drag;
    enum woodland_tri drag_lock;
    enum woodland_tri dwt; /* disable-while-typing */
    enum woodland_touchpad_click_method click_method;
    enum woodland_touchpad_clickfinger_map clickfinger_button_map;
    enum woodland_tri middle_emulation;
    enum woodland_tri left_handed;
    enum woodland_touchpad_scroll_method scroll_method;
    enum woodland_touchpad_send_events send_events_mode;
};

struct woodland_config_output_rule {
    struct wl_list link; /* struct woodland_config.output_rules */
    char *name;          /* 匹配显示器名称，"*" 代表默认规则 */
    char *mode;          /* "1920x1080@60Hz" 或 "preferred" */
    int32_t width;
    int32_t height;
    int32_t refresh_mhz; /* 毫赫兹，如 60000 = 60Hz */
    double scale;
    int32_t x;
    int32_t y;
    bool auto_position;
    enum wl_output_transform transform;
    bool adaptive_sync;
    bool enabled;
};

struct woodland_config_cursor {
    char *theme;
    int32_t size;
    bool theme_core; /* Xcursor.theme_core，默认 true */
};

/*
 * [effects]：圆角、模糊与窗口阴影。
 *
 * 编译期由 -Deffects 决定 scenefx 是否参与链接，启用时以下字段是运行期配置：
 *
 *   enabled         总开关。false 时圆角按 0 算、不建 blur/shadow 节点、capability 报 0，
 *                   等价于"这台机器不画任何特效"，但协议状态照常记录。
 *   blur            模糊开关（默认 true）。只有在客户端经 ext-background-effect-v1
 *                   主动声明区域时才真糊——开关是"允许不允许"，不是"无条件糊"。
 *   blur_optimized  优化模糊开关（默认 false）。开启后顶层窗口与上层 layer 的模糊只采样
 *                   每输出预渲染好的壁纸/背景层缓存，不再每帧重糊底下移动的窗口；
 *                   bottom 层（如贴在壁纸上的 Dock）无论此开关如何都使用预渲染缓存。
 *   blur_passes / blur_radius / blur_noise / blur_brightness / blur_contrast / blur_saturation
 *                   scenefx 全局模糊参数（默认 3 / 5 / 0.0 / 1.0 / 1.0 / 1.0）。
 *   corner_radius   唯一的圆角半径来源；窗口经 treeland-decoration 覆盖时以窗口为准。
 *   shadow          全局默认窗口阴影开关（默认 false）；窗口经 treeland-decoration
 *                   覆盖时以窗口为准。
 *   shadow_radius / shadow_offset_x / shadow_offset_y / shadow_color
 *                   默认阴影参数（0xAARRGGBB，与 ssd.*_color 同格式）。
 */
struct woodland_config_effects {
    bool enabled;
    bool blur;
    bool blur_optimized;
    int32_t blur_passes;
    int32_t blur_radius;
    double blur_noise;
    double blur_brightness;
    double blur_contrast;
    double blur_saturation;
    int32_t corner_radius;
    bool shadow;
    int32_t shadow_radius;
    int32_t shadow_offset_x;
    int32_t shadow_offset_y;
    uint32_t shadow_color;
};

/*
 * [animation]:窗口动画(见 docs/animation.md)。
 *
 * enabled=false 或某事件 duration_ms=0 都等价于"该事件瞬间完成",
 * 行为与未引入动画系统时逐字节一致。时长范围 [0, 1000]。
 * curve 字符串在配置加载时解析成 woodland_anim_curve。
 */
struct woodland_config_animation_event {
    bool enabled;
    uint32_t duration_ms;
};

struct woodland_config_animation {
    bool enabled;
    uint32_t duration_ms;
    struct woodland_anim_curve curve;
    struct woodland_config_animation_event open;     /* P0:淡入 */
    struct woodland_config_animation_event close;    /* P0:淡出 */
    struct woodland_config_animation_event minimize; /* P2:最小化/还原淡出淡入 */
    /*
     * P1 几何补间：位置与尺寸是两条独立时间线（见 docs/animation.md §3 P1 二期草案
     * 第 1 点），各自 enabled/duration_ms/curve，互不依赖——resize 关闭时 move 仍可
     * 补间，尺寸直接跳变；反之也成立。两者共享的旧字段名 geometry/geometry_curve
     * 保留给 move（兼容旧配置与现有 [animation.geometry] 表），resize 是新增表。
     */
    struct woodland_config_animation_event geometry;        /* P1:位置补间（移动/重排/贴边） */
    struct woodland_config_animation_event geometry_resize; /* P1:尺寸补间（最大化/还原/重排） */
    struct woodland_config_animation_event workspace;       /* P3:默认关 */
    struct woodland_anim_curve geometry_curve;
    struct woodland_anim_curve geometry_resize_curve;
};

/*
 * [appearance]：treeland-appearance-manager 的运行期写入。
 *
 * 为什么不把这些值留在协议族里：消费方是 ssd / icon / effect 三个模块，而
 * 项目规定依赖只能单向（协议层可以调它们，它们不能反向依赖协议层）。放在
 * 配置对象里，三者都只是"读 server->config"，协议层负责写——和
 * view->ssd_overrides 同一套思路，只是粒度是用户级而不是窗口级。
 *
 * 语义边界：这些字段由 treeland-appearance-manager 的 set_* 写入，并持久化
 * 到 $XDG_CONFIG_HOME/woodland/appearance.json（见 src/config/appearance_persist.c）。
 * config.toml 不再包含与它们重叠的同名字段（[cursor] theme/size、
 * [decorations] font/titlebar_height、[effects] corner_radius 已移除），
 * appearance.json 是这些字段重启后恢复的唯一权威来源。
 *
 * 渲染消费方（ssd / icon / effect）只读 server->config，协议层负责写——
 * 和 view->ssd_overrides 同一套思路，只是粒度是用户级而不是窗口级。
 *
 * monospace_font / window_opacity 仍没有合成器渲染消费方（wctl 标 recorded_only；
 * window_opacity 对齐上游 treeland 语义，仅记录并通过 treeland-appearance-v1
 * 广播给客户端，不由合成器强行叠乘到所有窗口）。两者同样落盘，保证重启后能恢复。
 */
struct woodland_config_appearance {
    bool color_scheme_set; /* 协议设过配色方案；false 时按浅色渲染 */
    bool dark;             /* color_scheme_set && 方案是 dark */
    bool accent_set;       /* 协议设过强调色 */
    uint32_t accent_rgb;   /* 0xRRGGBB，只影响激活窗口的边框 */
    char *icon_theme;      /* NULL = 未设，按 icon.c 的内置主题表找图标 */
    char *monospace_font;  /* NULL = 未设，无消费方（recorded_only） */
    bool opacity_set;      /* 协议设过窗口不透明度 */
    double window_opacity; /* opacity_set 时有效，范围 [0,1]；无消费方 */
    /* 字体渲染（xresources Xft.* 桥接用）：只读配置，无协议 setter，
     * 仅由 appearance.json 持久化、xsettings 发布 RESOURCE_MANAGER 时读出。 */
    bool antialias;     /* Xft.antialias，默认 true */
    int32_t hinting;    /* Xft.hinting，默认 1 */
    char *hintstyle;    /* Xft.hintstyle，默认 "hintslight" */
    char *rgba;         /* Xft.rgba，默认 "rgb" */
    char *lcdfilter;    /* Xft.lcdfilter，默认 "lcddefault" */
};

enum woodland_scale_filter {
    WOODLAND_SCALE_FILTER_SMART = 0,
    WOODLAND_SCALE_FILTER_NEAREST,
    WOODLAND_SCALE_FILTER_BILINEAR,
};

struct woodland_config_xwayland {
    enum woodland_scale_filter scale_filter;
    /* X11 客户端看到输出的物理分辨率（而非逻辑分辨率），缩放输出上画面不再被
     * 放大发糊，游戏也能选到真实分辨率。 */
    bool native_resolution;
    /* 通过 XSETTINGS（Gdk/WindowScalingFactor、Xft/DPI 等）与 Xft.dpi 通知 X11 应用缩放。 */
    bool xsettings;
};

/*
 * [a11y]：无障碍缩放（放大镜）。
 *
 * magnifier_step 是每次 Win+Plus/Minus 的缩放步进，单位 %；取值
 * 25..400，默认 100（即一倍）。magnifier_animate 控制缩放是否带平滑
 * tween（独立于 [effects].enabled，关特效不影响放大镜）。
 */
struct woodland_config_a11y {
    int32_t magnifier_step;      /* [a11y] magnifier_step，25..400，默认 100（%） */
    bool magnifier_animate;      /* [a11y] magnifier_animate，默认 true */
};

/*
 * 一条从 TOML 解析出来的窗口规则，连同它引用的字符串。
 *
 * woodland_window_rule 里的 const char * 全部指向 strings[]，销毁时只需要一个循环；
 * 逐字段 free 有 20 多个可空指针，漏一个就是泄漏。规则体本身只读，从不深拷贝。
 */
struct woodland_rule_owned {
    struct wl_list link; /* struct woodland_config.window_rules */
    struct woodland_window_rule rule;
    char **strings;
    size_t nstrings;
};

struct woodland_config {
    char *loaded_path; /* 实际生效的文件路径，无文件或内置默认时为 NULL */
    struct woodland_config_general general;
    struct woodland_config_decorations ssd;
    struct woodland_config_keyboard keyboard;
    struct woodland_config_touchpad touchpad;
    struct woodland_config_cursor cursor;
    struct woodland_config_effects effects;
    struct woodland_config_animation animation;
    struct woodland_config_appearance appearance;
    struct wl_list output_rules; /* struct woodland_config_output_rule.link */
    struct woodland_config_xwayland xwayland;
    struct woodland_config_a11y a11y;
    /*
     * 窗口规则（来自 [[window_rule]]）。每条独立 calloc，生命周期随 config。
     * flat_rules 是摊平后的只读数组，server->rule_set 借用它；
     * 所以切换配置时必须先让 rule_set 指向新数组，再销毁旧 config。
     */
    struct wl_list window_rules; /* struct woodland_rule_owned.link */
    struct woodland_window_rule *flat_rules;
    size_t nwindow_rules;
};

struct toml_doc;

/**
 * 解析 [[window_rule]]，追加到 cfg->window_rules 并摊平。
 *
 * 每条规则整条校验：类型写错、枚举值不认识、数值越界都丢弃**整条**并报行号，
 * 因为半条规则（比如少了一个 match 条件）会命中不该命中的窗口，比没有规则更危险。
 * 未知键只打 INFO，不拒绝。返回被接受的规则条数。
 */
size_t woodland_config_parse_window_rules(const struct toml_doc *doc, struct woodland_config *cfg);

/** 释放规则及其字符串，并清空摊平数组。 */
void woodland_config_free_window_rules(struct woodland_config *cfg);

/**
 * 初始化配置对象为硬编码内置默认值。
 */
void woodland_config_default_init(struct woodland_config *config);

/**
 * 分配并初始化一个默认配置对象。
 */
struct woodland_config *woodland_config_create_default(void);

/**
 * 载入配置（若 path_override 为 NULL，按 XDG 规范查找 ~/.config/woodland/config.toml 等）。
 * 无论配置文件是否存在或损坏，恒返回有效的配置对象（绝不返回 NULL）。
 */
struct woodland_config *woodland_config_load(const char *path_override);

/**
 * 按 XDG 规范查找配置文件实际路径（由调用方 free，找不到返回 NULL）。
 */
char *woodland_config_resolve_path(const char *path_override);

/**
 * 解析内存中的 TOML 字符串内容（单测与外部注入用）。
 */
struct woodland_config *woodland_config_parse_string(const char *content, size_t len,
                                                     const char *source_name);

/**
 * 释放配置对象分配的所有内存。
 */
void woodland_config_destroy(struct woodland_config *config);

/**
 * 触发配置热重载（SIGHUP 或 wctl reload 驱动）。
 * Phase 1 读取新文件并解析，校验成功后执行 Phase 2 应用副作用并记入 trace。
 * 成功返回 true；若解析或校验失败返回 false（保持旧配置完全不变）。
 */
bool woodland_config_reload(struct woodland_server *server);

/**
 * 将新配置与当前配置对比并向各子系统应用变更副作用。
 */
void woodland_config_apply(struct woodland_server *server, struct woodland_config *new_config);

/**
 * 将配置对象导出为 JSON（供 IPC get_config 命令）。
 */
void woodland_config_dump_json(const struct woodland_config *config, struct woodland_json *out);

/**
 * 读 $XDG_CONFIG_HOME/woodland/appearance.json 并把 treeland-appearance 的
 * 11 项设置覆写到 config（文件不存在/损坏时保持 config 当前值不变）。
 *
 * 只覆写 appearance 相关的字段：cursor.theme/size、ssd.font/titlebar_height、
 * effects.corner_radius，以及 appearance.* 全部。其余字段不受影响。
 */
void woodland_config_appearance_overlay(struct woodland_config *config);

/**
 * 把 appearance 相关字段写回 appearance.json（临时文件 + rename 原子写）。
 * 失败只记日志，不影响运行期状态。
 */
/** 读 appearance.json 实际路径（/home/rewine/.config 或 /home/rewine 下的 woodland/ 目录）。 */
bool woodland_config_appearance_path(char *buf, size_t size);

bool woodland_config_appearance_save(const struct woodland_config *config);

#endif /* WOODLAND_CONFIG_H */
