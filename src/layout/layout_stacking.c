// SPDX-License-Identifier: GPL-2.0-only
/*
 * Stacking：什么都不排。
 *
 * woodland 现有的浮动行为（层叠放置、贴边、最大化、用户拖出来的位置）全部归
 * 这一档。它的 arrange 是 no-op，成员表恒空——几何只由 placement / snap /
 * 交互式拖动决定。
 *
 * 把它做成一个真正的 layout 而不是"没有布局"，是为了让"这个工作区要不要
 * 重排"在所有模式下走同一条路径：调用方永远调 woodland_layout_arrange()，
 * 不需要先问"是不是 stacking"。切换到 stacking 时 layout.c 会顺手撤掉成员
 * 的 tiled 状态（见 woodland_layout_set_mode），这里不需要重复做。
 */
#include "config.h"

#include "layout_internal.h"
#include "view.h"

static void stacking_arrange(struct woodland_layout *layout, const struct wlr_box *area)
{
    /* 有意为空：stacking 的窗口几何归 placement / snap / 用户拖动。 */
    (void)layout;
    (void)area;
}

const struct woodland_layout_ops woodland_layout_stacking_ops = {
    .name = "stacking",
    .mode = WOODLAND_LAYOUT_STACKING,
    .arrange = stacking_arrange,
    .attach = NULL,
    .detach = NULL,
    .neighbor = NULL,
    .resize_primary = NULL,
};
