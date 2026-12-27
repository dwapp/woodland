// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_EFFECT_H
#define WOODLAND_EFFECT_H

#include <pixman.h>
#include <stdbool.h>
#include <wlr/util/box.h>

struct woodland_layer_surface;
struct woodland_output;
struct woodland_server;
struct woodland_view;
struct wlr_scene_tree;
struct wlr_surface;
struct wlr_xdg_popup;

/*
 * 运行期开关。编译期由 -Deffects 决定 scenefx 是否参与链接（WOODLAND_HAVE_EFFECTS），
 * "画不画"再看配置：[effects] enabled 是总开关，blur 单独管模糊。关掉之后协议状态
 * 照记（get_tree 里看得见客户端要了什么），只是不建节点。
 */
bool woodland_effect_server_enabled(const struct woodland_server *server);
bool woodland_effect_server_blur_enabled(const struct woodland_server *server);

/*
 * 四角圆角半径。顺序与 scenefx 的 fx_corner_radii 一致（顺时针），
 * 但这里只依赖 pixman/wlr_box，单测不用起渲染器。
 */
struct woodland_effect_corners {
    int top_left;
    int top_right;
    int bottom_right;
    int bottom_left;
};

/*
 * 窗口阴影参数（纯函数换算结果，color 为非预乘 RGBA float [0..1]）。
 */
struct woodland_effect_shadow {
    int radius;
    int offset_x;
    int offset_y;
    float color[4];
};

/*
 * 每个视图的效果状态（按值内嵌在 struct woodland_view 里）。
 *
 * 和 ssd_overrides 同一个理由：客户端在 map 之前就能设 blur region，而
 * scenefx 节点要到 map 之后才存在。协议层写这里，渲染端读这里，谁都不需要
 * 反过来问对方要数据。
 */
struct woodland_effect_state {
    bool blur;               /* 已提交的 blur region 非空 */
    struct wlr_box blur_region; /* surface 局部坐标下的包围盒（已裁到 surface 尺寸） */
    bool opacity_set;        /* 是否由动画覆盖过透明度（false 等价于 1.0） */
    float opacity;           /* 动画透明度系数 [0, 1] */
};

/**
 * 当前生效的圆角半径（0 = 直角）。
 *
 * 优先级：客户端的 treeland-decoration 覆盖 > [effects] corner_radius；
 * [effects] enabled=false 时一律 0。
 */
int woodland_effect_corner_radius(const struct woodland_view *view);

/**
 * 单个 buffer 在这一块窗口里该用哪几个角（纯函数）。
 *
 * 一个窗口不止一块 buffer：客户端用 subsurface 放视频、放输入法、放菜单时，
 * 那些 buffer 画在内容之上，会把父 surface 的圆角重新盖成直角——右下角有
 * 一块全屏大小的 subsurface，窗口右下就露一个尖角。所以每个 buffer 单独算：
 * 只有它自己贴到窗口的那条边上的角才跟着圆，中间的 buffer 一律直角。
 *
 * x/y/width/height 是这个 buffer 在窗口坐标系里的位置与尺寸，
 * window_width/window_height 是窗口（surface）尺寸。越界按贴边算。
 */
void woodland_effect_buffer_corners(const struct woodland_effect_corners *window_corners, int x,
                                    int y, int width, int height, int window_width,
                                    int window_height, struct woodland_effect_corners *out);

/**
 * 给任意 scene tree 挂/更新一块模糊（view 与 layer surface 共用，见 effect.c）。
 *
 * x/y/width/height 是 blur 节点在 tree 里的位置与尺寸，region 是 surface 局部
 * 坐标的裁剪区（NULL = 关掉模糊），corners 为 NULL 表示直角；only_bottom_layer
 * 为 true 时对应 scenefx 的「只糊底层」(optimized_blur)，避免上层局部重绘时
 * 触发逐帧模糊重算。返回是否真的画了（配置关掉模糊时恒为 false）。
 */
bool woodland_effect_blur_apply(struct wlr_scene_tree *tree, int x, int y, int width,
                                int height, const struct wlr_box *region,
                                const struct woodland_effect_corners *corners,
                                bool only_bottom_layer);

/** 关掉 tree 上那块模糊（节点留着，下次不用重建）。 */
void woodland_effect_blur_clear(struct wlr_scene_tree *tree);

/**
 * layer surface 的模糊（面板、Dock、启动器这些没有装饰的 surface）。
 *
 * region 是 surface 局部坐标的包围盒，NULL = 撤掉。layer surface 没有标题栏，
 * 也不圆角，所以这里只处理"糊哪一块"。
 */
void woodland_effect_layer_blur(struct woodland_layer_surface *layer, const struct wlr_box *region);

/**
 * 为 xdg_popup 设置/清除客户端显式模糊区域（ext-background-effect-v1）。
 *
 * 区域以 surface addon 保存，随 surface 销毁自动释放；popup 强制走实时模糊（live blur）。
 * 返回裁剪到 popup surface 后的区域是否非空。
 */
bool woodland_effect_set_popup_blur_region(struct wlr_xdg_popup *popup,
                                           const pixman_region32_t *region);
void woodland_effect_clear_popup_blur_region(struct wlr_xdg_popup *popup);

/**
 * 更新 xdg_popup（及嵌套子 popup）的模糊节点。
 *
 * 优先使用客户端显式设定的区域；未显式设置且父链启用了模糊时，对半透明 popup 自动继承实时模糊。
 */
void woodland_effect_popup_update(struct wlr_xdg_popup *popup);

struct woodland_ssd_overrides;

/**
 * layer surface / xdg_popup 的 treeland-decoration 覆盖（圆角、边框、阴影；标题栏无意义被忽略）。
 *
 * 值挂在 wl_surface 的 addon 上，role 还没绑定时先存着，commit 后自动落地；ov 按值拷贝。
 * 没设置过的 layer/popup 一律直角、无边框、无阴影（不走 [effects] corner_radius 回退，
 * popup 也不继承父窗口）。clear 把覆盖整个撑掉回到这个默认（context 销毁时调用）。
 */
void woodland_effect_surface_deco_set(struct wlr_surface *surface,
                                      const struct woodland_ssd_overrides *ov);
void woodland_effect_surface_deco_clear(struct wlr_surface *surface);

/** layer commit 之后重算它的装饰覆盖与 blur（既没 blur 也没覆盖时是空操作）。 */
void woodland_effect_layer_update(struct woodland_layer_surface *layer);

/**
 * 窗口外框四角の内圆角半径（纯函数）。
 *
 * 最大化/全屏/贴边（snapped_edges）全部归 0。
 */
void woodland_effect_frame_corners(const struct woodland_view *view,
                                   struct woodland_effect_corners *out);

/**
 * 把半径摊到内容四个角上（纯函数，单测直接喂参数）。
 *
 * 在 woodland_effect_frame_corners 基础上：有标题栏时上沿被标题栏盖住，内容只露下沿，
 * 所以上角交给 SSD、内容只圆下角。
 */
void woodland_effect_corners(const struct woodland_view *view,
                             struct woodland_effect_corners *out);

/**
 * 计算一个视图当前应渲染的窗口阴影参数（纯函数）。
 *
 * 优先级：客户端 treeland-decoration 覆盖 > [effects] shadow*；
 * 最大化/全屏/贴边铺满、自带 CSD 阴影边距、或 [effects] enabled=false 时返回 false。
 */
bool woodland_effect_shadow_params(const struct woodland_view *view,
                                   struct woodland_effect_shadow *out);

/**
 * blur region → 可画的包围盒（纯函数）。
 *
 * 协议允许多个矩形，scenefx 的裁剪区只有一个盒子，所以取包围盒；区域整体
 * 在 surface 外或为空时返回 false。out 已裁剪到 [0,0,width,height]。
 */
bool woodland_effect_blur_box(const pixman_region32_t *region, int width, int height,
                              struct wlr_box *out);

/** 这个视图当前是不是真的有模糊（没有对象/区域为空都是 false）。 */
bool woodland_effect_blur_visible(const struct woodland_view *view);

/**
 * 协议提交了新的 blur region（region 为 NULL 或空 = 撤掉模糊）。
 *
 * 只写 view->effect，顺带刷新渲染节点；宽度/高度是 surface 当前尺寸，用来
 * 把区域裁到 surface 内。由 ext-background-effect 的 commit 回调调用。
 */
void woodland_effect_set_blur_region(struct woodland_view *view, const pixman_region32_t *region,
                                     int width, int height);

/**
 * 重算一个视图的圆角与模糊。幂等，随时可调：
 * commit / SSD 重排 / map / 装饰覆盖变化之后都走这里。
 *
 * 配置关掉特效时这里同时负责"擦干净"：半径按 0 算、已有 blur 节点禁用，
 * 值照样记录在 view 上，由 get_tree 如实暴露。
 */
void woodland_effect_update(struct woodland_view *view);

/**
 * 缩放视图阴影与模糊节点的透明度系数，opacity ∈ [0, 1]。
 *
 * 值保存在 view->effect 中（零初始化即 1.0），woodland_effect_update() 会保留它。
 */
void woodland_effect_set_opacity(struct woodland_view *view, float opacity);

/** 将配置中的模糊参数同步到 server->scene，并更新所有输出的预模糊缓存节点。 */
void woodland_effect_apply_scene_config(struct woodland_server *server);

/** 创建/更新单个输出的 optimized_blur 节点（置于 background 层之上、bottom 层之下）。 */
void woodland_effect_output_update(struct woodland_output *output);

/** 销毁单个输出上的 optimized_blur 节点。 */
void woodland_effect_output_destroy(struct woodland_output *output);
/** 对所有输出执行 woodland_effect_output_update。 */
void woodland_effect_outputs_update(struct woodland_server *server);

/** 壁纸或 background 层内容变化时，标记所有输出的预模糊缓存失效。 */
void woodland_effect_mark_blur_dirty(struct woodland_server *server);

#endif /* WOODLAND_EFFECT_H */
