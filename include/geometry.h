// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_GEOMETRY_H
#define WOODLAND_GEOMETRY_H

/*
 * 纯几何计算：窗口摆位、约束、贴边。
 *
 * 只吃 wlr_box 与标量，零运行时依赖（geometry_lib 不链任何库），单测不需要
 * 起 wlroots display / scene / server。与 rules_lib 同一模式：计算在这里，
 * 读 view/scene、写场景树的副作用留在 shell/placement.c。
 */

#include <stdbool.h>
#include <stdint.h>

#include <wlr/util/box.h>

/* SSD 占用的外边距（内容矩形之外的部分），语义同 labwc ssd_thickness() */
struct woodland_ssd_margins {
    int left;
    int top;
    int right;
    int bottom;
};

/* 贴边吸附阈值（px）：外框边缘距目标线不超过该值即吸附（labwc
 * screen_edge_strength 默认 20）。 */
#define WOODLAND_SNAP_DISTANCE 20
/* 层叠步进（labwc placement cascadeOffset 默认 40/30，这里沿用更紧的 32） */
#define WOODLAND_CASCADE_STEP 32
/* 层叠满一圈后回到起点，避免窗口被挤到屏幕角落 */
#define WOODLAND_CASCADE_WRAP 8

/**
 * 新窗口放置策略（对齐 labwc <placement><policy>）：
 *
 *   cascade   层叠递进（labwc 默认），逐个偏移避免完全遮挡
 *   center    工作区居中
 *   cursor    左上角跟在光标处（越界则拉回工作区）
 *   autoplace 扫描候选位置，选与其它窗口重叠面积最小的一处
 */
enum woodland_placement_policy {
    WOODLAND_PLACE_CASCADE = 0,
    WOODLAND_PLACE_CENTER,
    WOODLAND_PLACE_CURSOR,
    WOODLAND_PLACE_AUTOPLACE,
};



/* ==================== 放置几何与贴边（纯函数） ==================== */

const char *woodland_placement_policy_name(enum woodland_placement_policy policy);

bool woodland_placement_policy_parse(const char *name,
                                     enum woodland_placement_policy *out);

/**
 * 把外框整体约束进 area（纯函数）。
 *
 * 窗口比 area 还大时贴左上——与 labwc 一致：宁可右侧/底部被裁，
 * 也保证标题栏和左上角可见可抓。area 为空时原样返回。
 */
void woodland_box_constrain(struct wlr_box *box, const struct wlr_box *area);

/**
 * 约束窗口外框，确保标题栏区域不会完全超出 area 之外（纯函数）。
 *
 * 仅当标题栏（宽 box->width，高 titlebar_h）完全落在 area 外侧时
 * 才将其拉回 area 内；部分露出时保持原位不动。
 */
void woodland_box_constrain_titlebar(struct wlr_box *box, int titlebar_h,
                                     const struct wlr_box *area);

/**
 * 计算新窗口的内容原点（布局坐标）。
 *
 * 从工作区居中位置起按 cascade 像素向右下层叠偏移，右下放不下时从工作区
 * 左上继续层叠；area 为可用工作区，content_w/h 为客户端内容尺寸，margins
 * 为 SSD 外扩，cascade 为层叠偏移像素。外框（内容 + margins）整体落在 area 内，
 * 这样标题栏不会被输出边缘裁掉。
 */
void woodland_view_placement(const struct wlr_box *area,
                             int content_w, int content_h,
                             const struct woodland_ssd_margins *margins,
                             int cascade, struct wlr_box *out);

/** 工作区内居中（外框居中）。 */
void woodland_placement_center(const struct wlr_box *area,
                               int content_w, int content_h,
                               const struct woodland_ssd_margins *margins,
                               struct wlr_box *out);

/** 左上角跟随光标（外框左上角放在光标处，再整体约束进 area）。 */
void woodland_placement_cursor(const struct wlr_box *area,
                               double cursor_x, double cursor_y,
                               int content_w, int content_h,
                               const struct woodland_ssd_margins *margins,
                               struct wlr_box *out);

/**
 * 自动放置：在候选位置里选与 obstacles 重叠面积最小的一处（纯函数）。
 *
 * 候选集 = 工作区四角 + 层叠位 + 每个障碍窗口外框的四条外沿贴靠位。
 * 这是 labwc placement_find_best（重叠网格卷积）的轻量版：候选从 O(网格)
 * 降到 O(窗口数)，在常见的 1~4 个窗口场景下结论基本一致。
 *
 * obstacles/n 为其它窗口的外框（布局坐标），可为 NULL/0。
 */
void woodland_placement_autoplace(const struct wlr_box *area,
                                  int content_w, int content_h,
                                  const struct woodland_ssd_margins *margins,
                                  const struct wlr_box *obstacles, int n_obstacles,
                                  int cascade, struct wlr_box *out);

/**
 * 拖动中光标所处边缘触发的贴边模式（bitmask，WLR_EDGE_* 语义，纯函数）。
 *
 * 参照 gxde-wlcom 语义：
 *   光标靠近上沿（阈值内）       → 最大化 (WLR_EDGE_TOP)
 *   光标靠近左/右沿上 25% 区域   → 上角 1/4 屏 (LEFT|TOP 或 RIGHT|TOP)
 *   光标靠近左/右沿下 25% 区域   → 下角 1/4 屏 (LEFT|BOTTOM 或 RIGHT|BOTTOM)
 *   光标靠近左/右沿中间 50% 区域 → 半屏 (LEFT 或 RIGHT)
 */
uint32_t woodland_snap_cursor_edges(const struct wlr_box *area,
                                    double cursor_x, double cursor_y,
                                    int threshold);

/**
 * 贴边铺满的目标外框（布局坐标，写入 out_outer）。
 *
 *   LEFT / RIGHT        半屏（纵向占满工作区）
 *   TOP                 最大化（labwc snapToEdge 上边语义）
 *   LEFT|TOP 等两两组合  四分之一屏
 *
 * 返回 true 表示该边组合支持铺满。
 */
bool woodland_snap_tile_box(const struct wlr_box *area, uint32_t edges,
                            struct wlr_box *out_outer);

/**
 * transient 相对父窗口居中（纯函数，语义同 labwc view_compute_centered_position）。
 *
 * 外框（内容 + margins）以 parent_box 为中心；越出 area 时贴回 area 内侧，
 * 中心点也落不进 area 时贴左上。out 为内容原点。
 */
void woodland_view_center_on(const struct wlr_box *parent_box,
                             int content_w, int content_h,
                             const struct woodland_ssd_margins *margins,
                             const struct wlr_box *area, struct wlr_box *out);

/** 单轴贴边吸附（纯函数），见 view.h 历史语义。 */
int woodland_snap_axis(int desired, int size, int lo, int hi,
                       const int *edges, int n_edges, int threshold);

/**
 * 考虑移动方向的单轴吸附/阻尼（labwc resistance 同款原则：朝向边缘接近时吸附，离开时绝不拉扯）。
 */
int woodland_snap_axis_motion(int cur, int desired, int size, int lo, int hi,
                              const int *edges, int n_edges, int threshold);

#endif /* WOODLAND_GEOMETRY_H */
