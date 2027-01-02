// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_VIEW_STATE_H
#define WOODLAND_VIEW_STATE_H

#include <stdbool.h>
#include <wlr/util/box.h>

struct wlr_output;

/* 窗口生命周期状态（由 mapped / destroying 派生，不重复存储真值） */
enum woodland_view_lifecycle {
    WOODLAND_VIEW_UNMAPPED = 0,
    WOODLAND_VIEW_MAPPED,
    WOODLAND_VIEW_DESTROYING,
};

static inline const char *woodland_view_lifecycle_name(enum woodland_view_lifecycle state)
{
    switch (state) {
    case WOODLAND_VIEW_MAPPED:
        return "mapped";
    case WOODLAND_VIEW_DESTROYING:
        return "destroying";
    case WOODLAND_VIEW_UNMAPPED:
    default:
        return "unmapped";
    }
}

/* 互斥的窗口呈现模式 */
enum woodland_view_mode {
    WOODLAND_VIEW_MODE_NORMAL = 0,
    WOODLAND_VIEW_MODE_MAXIMIZED,
    WOODLAND_VIEW_MODE_FULLSCREEN,
};

/*
 * 窗口呈现状态
 *
 * mode 和 minimized 是两个独立维度。
 * 一个窗口可以是 FULLSCREEN + minimized。
 */
struct woodland_view_presentation {
    enum woodland_view_mode mode;
    bool minimized;
    /* 离开最大化/全屏后需要恢复的普通几何 */
    struct wlr_box restore_geometry;
    bool restore_geometry_valid;
    /*
     * 退出 FULLSCREEN 时要回到的模式（NORMAL 或 MAXIMIZED）。
     * 进入全屏时由来源决定并存在这里，全屏期间保持不变；只有
     * woodland_view_set_fullscreen(false) 消费它。显式 set_mode(NORMAL)
     * （拖动/缩放退出特殊模式）不经过它，仍直接回普通态。
     */
    enum woodland_view_mode restore_mode;
    /*
     * 全屏期间的目标输出（退出全屏还原最大化时直接用它，避免按
     * "新位置 + 旧已提交尺寸"的几何中心猜错屏）。仅 FULLSCREEN 期间非 NULL；
     * 输出销毁时由 output 层清空，离开全屏时清零。
     */
    struct wlr_output *fullscreen_output;
};

static inline const char *woodland_view_mode_name(enum woodland_view_mode mode)
{
    switch (mode) {
    case WOODLAND_VIEW_MODE_MAXIMIZED:
        return "maximized";
    case WOODLAND_VIEW_MODE_FULLSCREEN:
        return "fullscreen";
    case WOODLAND_VIEW_MODE_NORMAL:
    default:
        return "normal";
    }
}

#endif
