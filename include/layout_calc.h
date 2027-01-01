// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_LAYOUT_CALC_H
#define WOODLAND_LAYOUT_CALC_H

/*
 * 布局纯算术叶子模块：加权行切分、master 两区切分、scrolling 列定位。
 *
 * 与 rules_lib / geometry_lib / output_config_core_lib 同一模式：零运行时
 * 依赖（只吃 wlr_box 与标量，不链任何 wlroots 运行库），单测不需要起 display。
 * 成员表遍历、尺寸 clamp、apply 与 ops 调度仍留在 src/layout/。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <wlr/util/box.h>

/* master 与 stack 之间的间隙，以及区内行间隙（px）。 */
#define WOODLAND_LAYOUT_MASTER_GAP 8

/* master_fraction 的安全范围：太窄主区没法用，太宽 stack 会被挤没。 */
#define WOODLAND_LAYOUT_MASTER_FRACTION_MIN 0.1
#define WOODLAND_LAYOUT_MASTER_FRACTION_MAX 0.9

/* scrolling 列与列之间的间隙（px）。 */
#define WOODLAND_LAYOUT_SCROLL_GAP 8

/* scrolling 列宽占比的安全范围。 */
#define WOODLAND_LAYOUT_SCROLL_WIDTH_MIN 0.1
#define WOODLAND_LAYOUT_SCROLL_WIDTH_MAX 1.0

/**
 * 把 area 纵向切成 n 个行框，按 weights 分摊高度，行间留 gap。
 *
 * weights 可为 NULL（全部等分）。<= 0 的项表示"用户未调整比例"，按正权重的
 * 平均值参与分摊（若全部 <= 0 则等分），不修改输入数组。整数除法的余数
 * 全给最后一行，且每行高度至少 1px。gap < 0 按 0 处理。
 * n == 0 直接返回 true；n > 0 时 area / out 为 NULL 返回 false。
 */
bool woodland_layout_calc_split_rows(const struct wlr_box *area, const double *weights,
                                     size_t n, int gap, struct wlr_box *out);

/** 纵向堆叠中第 index 行（共 count 行）的上下 tiled 边掩码（WLR_EDGE_*）。 */
uint32_t woodland_layout_calc_row_edges(size_t index, size_t count);

/** 把 master 宽度占比夹取到 [MIN, MAX]。 */
double woodland_layout_calc_clamp_master_fraction(double fraction);

struct woodland_layout_master_params {
    double fraction;
    size_t master_count;
    size_t stack_count;
    int gap;
};

struct woodland_layout_master_zones {
    struct wlr_box master;
    struct wlr_box stack;
    int gap; /* 应用 smartgaps 后的实际间隙 */
};

/**
 * 计算 master / stack 两区外框（含 smartgaps：总数 <= 1 时 gap 为 0）。
 * 只有一区时该区占满整个 area；两区并存时 stack 至少占 area->width / 4。
 */
bool woodland_layout_calc_master_zones(const struct wlr_box *area,
                                       const struct woodland_layout_master_params *params,
                                       struct woodland_layout_master_zones *out);

/** 把 scrolling 列宽占比夹取到 [MIN, MAX]。 */
double woodland_layout_calc_clamp_column_width(double fraction);

struct woodland_layout_scroll_params {
    double column_width;
    double scroll_offset;
    bool scroll_to_focus;
    int columns;
    int focus_column;
    int gap;
};

struct woodland_layout_scroll_plan {
    int gap;          /* 应用 smartgaps 后的实际间隙（单列为 0） */
    int col_width;    /* 每列宽度（至少 1px） */
    int focus_column; /* 夹取后的焦点列下标 */
    int focus_x;      /* 焦点列左缘（布局坐标） */
    double scroll_offset;
};

/**
 * 计算 scrolling 布局的列宽、焦点列位置与回写视口偏移。
 * 单列时按占比缩放后居中且 gap 为 0；scroll_to_focus 为 false 时按
 * scroll_offset 从 area->x 推导焦点列左缘。
 */
bool woodland_layout_calc_scroll_plan(const struct wlr_box *area,
                                      const struct woodland_layout_scroll_params *params,
                                      struct woodland_layout_scroll_plan *out);

/** 相对焦点列推导第 column 列的外框；参数为 NULL 时返回零矩形。 */
struct wlr_box woodland_layout_calc_scroll_column_box(
    const struct wlr_box *area, const struct woodland_layout_scroll_plan *plan, int column);

#endif /* WOODLAND_LAYOUT_CALC_H */
