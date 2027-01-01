// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PLACEMENT_H
#define WOODLAND_PLACEMENT_H

#include <stdbool.h>
#include <stdint.h>

#include <wayland-server-core.h>
#include <wlr/util/box.h>

#include "geometry.h"
#include "ssd.h"

struct woodland_server;
struct woodland_view;
struct woodland_output;
struct wlr_output;
struct wlr_output_layout;

/* ==================== 输出与工作区 ==================== */

/**
 * 点 (lx,ly) 所在的输出；不在任何输出上时返回 NULL。
 */
struct woodland_output *woodland_output_at(struct woodland_server *server,
                                           double lx, double ly);

/** 输出链表的第一个（单输出场景与"主输出"一致）。 */
struct woodland_output *woodland_output_first(struct woodland_server *server);

/**
 * 离 (lx,ly) 最近的输出（点不在任何输出上时用：输出之间的空隙、
 * 窗口被拖到输出之外）。没有输出时返回 NULL。
 */
struct woodland_output *woodland_output_nearest(struct woodland_server *server,
                                                double lx, double ly);

/**
 * 视图所在的输出。
 *
 * 先按外框中心命中；窗口被拖到输出之间的空隙时退化为"最近的输出"，
 * 都不行再退回首输出——保证永远有可用的工作区，不会出现零尺寸。
 */
struct woodland_output *woodland_output_for_view(struct woodland_view *view);

/** 输出的可用区域（布局坐标）：layout box 叠加 layer-shell 让出的 exclusive zone。 */
void woodland_output_workarea(struct woodland_output *output, struct wlr_box *out);

/** 布局坐标处的输出可用区域；没有输出时填零矩形。 */
void woodland_workarea_at(struct woodland_server *server, double lx, double ly,
                          struct wlr_box *out);

/** 最大化几何（布局坐标，可指定输出；output 为 NULL 时取首输出）。 */
struct wlr_box woodland_view_maximized_geometry_on(struct woodland_server *server,
                                              struct woodland_output *output);

/** 最大化几何（首输出，兼容旧接口与单测）。 */
struct wlr_box woodland_view_maximized_geometry(struct woodland_server *server);

/** 全屏几何（指定输出的完整 box，布局坐标；不吃 usable_area）。 */
struct wlr_box woodland_view_fullscreen_geometry(struct woodland_server *server,
                                                 struct wlr_output *output);

/* ==================== 外框与约束 ==================== */

/** 视图外框（内容 + SSD 边距），布局坐标。 */
void woodland_view_outer_box(const struct woodland_view *view, struct wlr_box *out);



enum woodland_workarea_action {
    WOODLAND_WORKAREA_NONE = 0,
    WOODLAND_WORKAREA_RESIZE, /* 全屏 / 最大化 / 贴边：应用外框几何并请求新尺寸 */
    WOODLAND_WORKAREA_MOVE,   /* 浮动窗口：仅调整位置以保持标题栏可抓 */
};

/**
 * 计算输出工作区变化后视图的目标外框（纯函数，无场景树/客户端副作用）。
 *
 * area 为输出可用工作区（布局坐标），full_area 为输出完整区域（供全屏使用），
 * outer 为视图当前外框。返回需要执行的动作与目标外框 out。
 */
enum woodland_workarea_action
woodland_view_workarea_target(struct woodland_view *view, const struct wlr_box *area,
                              const struct wlr_box *full_area, const struct wlr_box *outer,
                              struct wlr_box *out);

/**
 * 输出工作区（可用区域、分辨率或布局位置）变化后同步该输出上的窗口：
 * 1. 更新最大化/全屏/贴边窗口的大小与位置；
 * 2. 检查普通浮动窗口，确保其标题栏区域不完全超出工作区之外。
 */
void woodland_shell_handle_output_workarea_change(struct woodland_server *server,
                                                  struct woodland_output *output);

/**
 * 把视图拉回所在输出的工作区（拖动/输出变更/布局切换后调用）。
 *
 * 只摆位置不改尺寸：尺寸由客户端决定，硬改会让窗口在拖动中不断
 * 触发 configure 抖动。
 */
void woodland_view_constrain(struct woodland_view *view);

/* ==================== 放置几何（纯函数） ==================== */





/* ==================== 贴边铺满 ==================== */


/**
 * 该输出边是否落在外**输出布局**的外边界上（纯函数）。
 *
 * 输出之间的接缝在几何上也是一条边，但它外面还有别的显示器：贴到那儿
 * 只是"路过"，预览要防抖；布局外沿才是真的贴边，可以立刻显示。
 * layout 或 output 为空（拿不到布局/输出）时返回 true：按外边界处理。
 */
bool woodland_snap_edge_is_layout_edge(struct wlr_output_layout *layout,
                                       struct wlr_output *output, uint32_t edge);




/* ==================== 首次放置与尺寸限制 ==================== */

/** 判断视图是否处于浮动状态（非最大化、非全屏、非贴边平铺）。 */
bool woodland_view_is_floating(const struct woodland_view *view);

/** 首次放置：按策略摆位置（transient 恒为相对父窗口居中）。 */
void woodland_view_place_initial(struct woodland_view *view);

/**
 * 按"外框"应用几何：内容 = 外框减去 SSD 边距，内容尺寸下发给客户端。
 *
 * 最大化/全屏/贴边给的都是外框，装饰占用外框顶部，内容必须让位，
 * 否则标题栏会被推到输出边界外面。
 */
void woodland_view_apply_outer_geometry(struct woodland_view *view,
                                        const struct wlr_box *box);

/** 贴边铺满预览状态序列化（供 wctl get_tree）。 */
struct woodland_json;
void woodland_snap_preview_status(struct woodland_server *server, struct woodland_json *out);
void woodland_snap_preview_init(struct woodland_server *server);
void woodland_snap_preview_finish(struct woodland_server *server);
void woodland_snap_preview_show(struct woodland_server *server, struct woodland_view *view,
                                struct woodland_output *output, uint32_t edges);
void woodland_snap_preview_hide(struct woodland_server *server);
void woodland_snap_preview_destroy(struct woodland_server *server);
void woodland_snap_preview_update(struct woodland_server *server, struct woodland_view *view);
void shell_view_apply_snap(struct woodland_view *view);

/**
 * "松手会铺满哪条边"的判定（纯函数，入参是几何量而非 server）。
 *
 * **只看光标**：光标落进工作区边的阈值内才算，跟窗口外框贴不贴边无关——
 * 窗口被拖到贴边、光标还在标题栏中间时不算，那只是挪窗口。
 * 全屏、尺寸被客户端钉死这两种情况返回 0。
 */
uint32_t woodland_snap_determine_edges(struct woodland_view *view,
                                       const struct wlr_box *area,
                                       double cursor_x, double cursor_y,
                                       int threshold);


/** 告诉客户端"当前被 tiled"（xdg 专用，X11 无对应语义）。 */
void woodland_view_set_tiled(struct woodland_view *view, uint32_t edges);

/** 告诉客户端"哪些边被约束、不应从该边触发 resize"（xdg v7 专用，X11 无对应语义）。 */
void woodland_view_set_constrained(struct woodland_view *view, uint32_t edges);

/**
 * 视图的尺寸上下限（客户端 hint）。
 *
 * xdg 取 current min/max size，X11 取 WM_NORMAL_HINTS（base size 视作最小）。
 * 0 表示该方向无限制；max 不会小于 min。
 */
void woodland_view_size_limits(const struct woodland_view *view,
                               int *min_w, int *min_h,
                               int *max_w, int *max_h);

#endif
