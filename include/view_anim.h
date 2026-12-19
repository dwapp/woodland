// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_VIEW_ANIM_H
#define WOODLAND_VIEW_ANIM_H

#include <stdbool.h>

#include "anim.h"

struct woodland_server;
struct woodland_output;
struct woodland_view;

/*
 * 视图动画状态（按值内嵌在 woodland_view）。
 *
 * opacity.current 是动画系数 [0,1]，直接写入场景（静息态恒为 1.0）。
 * [appearance] window_opacity 对齐上游 treeland 语义，仅记录并广播给客户端，
 * 不由合成器强行叠乘到窗口内容/装饰上。
 * driver 是推进 tween 的那个输出：一个 tween 只能被一个 output 的
 * frame 推进（照放大镜的多输出守卫）。
 */
struct woodland_view_anim {
    struct woodland_anim_tween opacity;
    /*
     * P1 几何补间：位置与尺寸是两条独立时间线（见 docs/animation.md §3 二期草案），
     * 各自有自己的 tween，互不依赖——resize 可以关闭而 move 继续跑，反之也成立。
     *
     * 位置：逻辑位置（scene_tree）立即到位，root_tree 带一个渲染偏移，
     * 从 (geo_dx0, geo_dy0) 按曲线收敛到 0。geometry.current 是进度 [0,1]。
     *
     * 尺寸：逻辑尺寸同样立即到位（wlroots 的客户端 surface size/commit 不受影响），
     * geo_w0/h0、geo_w_target/h_target 与 geo_w/h 统一为**内容宽高**（不含 SSD 边距），
     * 从 (geo_w0, geo_h0) 按曲线收敛到目标内容尺寸 (geo_w_target, geo_h_target)。
     * 每帧按当前比例缩放主客户端 surface 与其 Wayland subsurface（不碰 SSD buffer 与
     * remote subsurface），并同步 SSD 展示尺寸与阴影/模糊；结束/收尾时统一复位。
     */
    struct woodland_anim_tween geometry;
    int geo_dx0, geo_dy0;
    int geo_dx, geo_dy; /* 当前已写入 root_tree 的偏移 */
    struct woodland_anim_tween geometry_resize;
    int geo_w0, geo_h0;             /* 补间起点的渲染内容宽高 */
    int geo_w_target, geo_h_target; /* 补间终点的目标内容宽高（异步 configure 期间不读旧尺寸） */
    int geo_w, geo_h;               /* 当前渲染内容宽高；<=0 表示未在补间（按真实尺寸显示） */
    /* 松手贴边是“提交”而非拖动中的实时更新：此时 grabbed_view 仍是它，但要补间 */
    bool grab_commit;
    /* 最小化淡出进行中：淡出结束后才真正 disable root 节点 */
    bool hide_pending;
    struct woodland_output *driver;
};

/*
 * 窗口首次/再次 map 之后调用：开始 0→1 淡入。
 * [animation] enabled=false、open.enabled=false 或 open.duration_ms=0 时
 * 什么都不改（行为与今天逐字节一致）。
 */
void woodland_view_anim_begin_open(struct woodland_view *view);

struct wlr_box;
/*
 * 外框从 from 落到 to 之后调用（逻辑几何已应用）：开始位置补间。
 * 动画关闭、全屏、交互拖动中、窗口未 map 或位置没变时什么都不做。
 */
void woodland_view_anim_begin_geometry(struct woodland_view *view, const struct wlr_box *from,
                                       const struct wlr_box *to);

/*
 * woodland_view_anim_begin_geometry() 的尺寸半边：内容宽高从 (from_w, from_h)
 * 变到 (to_w, to_h) 时单独启动（单位统一为内容尺寸，不含 SSD 边距）。
 * 动画关闭、全屏、交互式拖动缩放中（而非松手提交）或尺寸没变时直接收尾。
 */
void woodland_view_anim_begin_resize(struct woodland_view *view, int from_w, int from_h,
                                     int to_w, int to_h);

/*
 * 直接写逻辑位置的路径（IPC move、交互拖动）调用：几何补间立即落到终点（偏移清零）。
 * 否则残留的渲染偏移会让命中测试与逻辑位置错开。
 */
void woodland_view_anim_settle_geometry(struct woodland_view *view);

/* 尺寸补间的收尾半边：立即落到真实内容尺寸（见 woodland_view_anim_settle_geometry）。 */
void woodland_view_anim_settle_resize(struct woodland_view *view);

/*
 * 最小化：开始 1→0 淡出，结束后才隐藏 root 节点。返回 true 表示已接管
 * （调用方不要立刻 disable）；动画关闭/节点本就不可见时返回 false。
 */
bool woodland_view_anim_begin_hide(struct woodland_view *view);

/*
 * 还原：调用方已 enable root 节点，was_enabled 是 enable 之前的状态。
 * 从不可见还原则 0→1 淡入；淡出中途还原则从当前值接着淡入（不跳变）。
 */
void woodland_view_anim_begin_show(struct woodland_view *view, bool was_enabled);

/* 视图销毁/卸载时清状态（driver 置 NULL，tween 停止）。 */
void woodland_view_anim_cancel(struct woodland_view *view);

/*
 * 客户端 commit 后调用：若透明度动画仍在运行，把当前补间系数重新写回场景
 * （wlroots surface_reconfigure 每次 commit 会把 buffer 覆写回客户端 alpha）。
 */
void woodland_view_anim_sync_opacity(struct woodland_view *view);

/*
 * 客户端 commit 后调用：若尺寸补间仍在运行，重刷当前插值尺寸避免 1 帧闪烁
 * （wlroots surface_reconfigure 每次 commit 会重置 dest_size）。
 */
void woodland_view_anim_sync_resize(struct woodland_view *view);

/* output frame 入口（经 server->hooks.animation 调用）：推进该输出认领的 tween。 */
bool woodland_animation_tick(struct woodland_server *server, struct woodland_output *output);

/* output 释放前调用：清掉指向它的 driver，有残留 tween 时给存活输出排一帧。 */
void woodland_animation_output_destroyed(struct woodland_server *server,
                                         struct woodland_output *output);

/* 当前是否有动画在跑（commit 期据此抑制 direct scanout）。 */
bool woodland_animation_active(const struct woodland_server *server);

#endif /* WOODLAND_VIEW_ANIM_H */
