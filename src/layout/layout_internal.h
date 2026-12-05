// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_LAYOUT_INTERNAL_H
#define WOODLAND_LAYOUT_INTERNAL_H

#include "layout.h"

struct woodland_view;

/*
 * 各布局共享的内部约定（不进 include/：只给 src/layout 里的实现文件用）。
 */

/* 各布局的 ops 实例，由 layout.c 按模式分发。 */
extern const struct woodland_layout_ops woodland_layout_stacking_ops;
extern const struct woodland_layout_ops woodland_layout_master_ops;
extern const struct woodland_layout_ops woodland_layout_scrolling_ops;
extern const struct woodland_layout_ops woodland_layout_monocle_ops;

/** 成员数；空表返回 0。已提升为公开 API（IPC 与诊断都要用）。 */
size_t woodland_layout_member_count(const struct woodland_layout *layout);

/**
 * 把成员按列分组所需的列数（scrolling 用；master 恒为 1）。
 * 没有成员时返回 0。
 */
int woodland_layout_max_column(const struct woodland_layout *layout);

/**
 * 应用一个外框：位置写场景树、尺寸下发客户端，并告知 tiled 状态。
 *
 * edges 是告诉客户端"哪几条边被邻居贴住"的位掩码（master 的中间行上下都
 * 有邻居，四角只有两条）。客户端据此决定圆角/阴影要不要收。
 */
void woodland_layout_apply(struct woodland_view *view, const struct wlr_box *outer,
                           uint32_t edges);

/**
 * 成员的外框尺寸约束（把客户端 min/max size 夹进目标尺寸）。
 *
 * 返回夹取后的外框宽高。目标尺寸小于客户端最小尺寸时以客户端为准——
 * 宁可窗口之间略有重叠，也不能给客户端一个它拒绝接受的尺寸（那样它会
 * 保持旧尺寸，窗口之间出现永久空洞）。
 */
void woodland_layout_clamp(struct woodland_view *view, int *width, int *height);

/** 成员的当前外框（布局坐标）；view 无场景树时返回 false。 */
bool woodland_layout_member_outer(const struct woodland_view *view, struct wlr_box *out);

#endif
