// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_POPUP_H
#define WOODLAND_POPUP_H

#include <stdbool.h>

struct woodland_server;
struct woodland_view;
struct wlr_xdg_popup;
struct wlr_xdg_surface;

/**
 * 约束 / 解约束 xdg-popup，使其在屏幕可用区域（工作区）内合理摆位（避让屏幕边缘）。
 * 兼容嵌套 popup（子菜单）、layer-shell 派生 popup 及全屏状态。
 */
void woodland_popup_unconstrain(struct wlr_xdg_popup *popup);

/**
 * reactive popup 的重新约束：父几何/输出/工作区变化后，按当前约束盒重算
 * popup 几何；结果与已下发几何相同则不发 configure（避免无谓重绘）。
 * 非 reactive popup 直接跳过。
 */
void woodland_popup_reconstrain_reactive(struct wlr_xdg_popup *popup);

/** 对 parent 的全部直接子 popup 及其嵌套子 popup 做 reactive 重新约束。 */
void woodland_popup_reconstrain_reactive_tree(struct wlr_xdg_surface *parent);

/**
 * 同步视图全部 popup 的场景容器位置（跟随视图移动），并对 reactive
 * popup 做重新约束。视图几何/输出归属变化后调用。
 */
void woodland_view_sync_popups(struct woodland_view *view);

#endif
