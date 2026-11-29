// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_VIEW_STATE_H
#define WOODLAND_VIEW_STATE_H

#include <stdbool.h>
#include <wlr/util/box.h>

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
