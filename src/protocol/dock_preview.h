// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PROTOCOL_DOCK_PREVIEW_H
#define WOODLAND_PROTOCOL_DOCK_PREVIEW_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct woodland_server;
struct woodland_view;
struct wlr_surface;

/*
 * dock preview 的合成器侧渲染（treeland-foreign-toplevel-manager-v3 的
 * show / show_list / show_tooltip_surface）。
 *
 * 与协议层（foreign_toplevel.c）解耦：协议层负责对象生命周期与校验，这里只
 * 负责"画什么、画在哪、点了哪一行"。全局单例挂在 woodland_proto_toplevel 上，
 * 一个时刻至多一个 popover（协议规定 preview 与 tooltip 共享一个 slot，后 show
 * 的替换前一个）。
 *
 * treeland 的 DockPreview 是一整套 QML（缩略图/列表/ tooltip 三种 presentation、
 * 收缩淡出动画），woodland 只做静态列表 + tooltip，无动效。show 与 show_list
 * 在本实现里呈现同一个垂直列表（见 foreign_toplevel.c 文件头取舍）。
 */

struct woodland_dock_preview;

/**
 * 创建全局单例 popover（挂 scene 根下的一棵懒建 tree）。
 *
 * 返回 NULL 仅当内存不足；调用方（协议族 init）要把它记下来，finish 时 destroy。
 */
struct woodland_dock_preview *woodland_dock_preview_create(struct woodland_server *server);

void woodland_dock_preview_destroy(struct woodland_dock_preview *dp);

/** 是否有 popover 正显示。 */
bool woodland_dock_preview_is_active(const struct woodland_dock_preview *dp);

/**
 * 登记 tooltip surface 被客户端销毁时的通知。
 *
 * 销毁后 popover 已不在屏上，协议层须据此同步释放 preview owner
 * （补 leave、清 inside），不能等下一次 motion 兜底。callback 可为
 * NULL（注销）。
 */
void woodland_dock_preview_set_tooltip_destroyed_callback(
    struct woodland_dock_preview *dp, void (*callback)(void *data), void *data);

/**
 * 显示一个垂直列表：views 里的窗口逐行显示应用图标 + 标题。
 *
 * anchor_x/anchor_y 是锚点 surface 的布局坐标（协议层负责解析），x/y 是
 * 客户端给的 anchor-surface 局部偏移，direction 取 XML 的 direction 枚举值。
 * views 可为 NULL/0（协议允许空列表，此时直接隐藏 popover）。
 */
void woodland_dock_preview_show_list(struct woodland_dock_preview *dp,
                                     struct woodland_view **views, size_t count,
                                     int anchor_x, int anchor_y, int x, int y,
                                     uint32_t direction);

/**
 * 显示一个客户端自绘的 tooltip surface（已提交内容）。
 *
 * surface 必须已经钉好 role（协议层在调用前用 wlr_surface_set_role 钉成
 * treeland_dock_tooltip），这里只管挂场景节点、设 dest 尺寸、按 direction 摆放。
 */
void woodland_dock_preview_show_tooltip(struct woodland_dock_preview *dp,
                                        struct wlr_surface *surface,
                                        int anchor_x, int anchor_y, int x, int y,
                                        uint32_t direction);

/** 隐藏 popover（列表或 tooltip 都隐藏）。 */
void woodland_dock_preview_hide(struct woodland_dock_preview *dp);

/**
 * 指针移动处理：更新行 hover 高亮。lx/ly 为布局坐标。
 *
 * 返回 true 表示指针在列表 popover 矩形内、motion 被消费；矩形外（含
 * tooltip 显示时）返回 false，调用方应继续正常命中测试——dock 客户端要
 * 靠观察指针离开来控制关闭时机（Treeland #1903），motion 不能全吞。
 */
bool woodland_dock_preview_handle_motion(struct woodland_dock_preview *dp, double lx,
                                         double ly);

/** 当前列表行数（诊断/测试用；tooltip 或未显示时为 0）。 */
int woodland_dock_preview_row_count(const struct woodland_dock_preview *dp);

/** popover 矩形（布局坐标）；未显示时返回 false。 */
bool woodland_dock_preview_rect(const struct woodland_dock_preview *dp, int *x, int *y,
                                int *width, int *height);

/**
 * 指针按下/释放：命中行则激活对应窗口，命中关闭按钮则发 close。
 * 返回 true 表示事件被 popover 消费。
 *
 * release 即使在 popover 已隐藏时也要路由到这里：press 被消费后
 * 列表替换/隐藏/摘行只失效动作目标，匹配的 release 仍须吞掉，
 * 否则下面客户端会收到无 press 的 release。
 */
bool woodland_dock_preview_handle_button(struct woodland_dock_preview *dp, uint32_t button,
                                         uint32_t state, double lx, double ly);

/**
 * 清掉被消费 press 的记账（不消费任何事件）。
 *
 * 光标层在每个 BTN_LEFT press 到达时先调它：新 press 开启新配对，
 * 上一对的 release 若被快捷键捕获吃掉、或设备拔掉而永远没到，
 * 残留的 press_consumed 会误吞这次点击的 release。不能只靠
 * handle_button 的 PRESSED 分支清——popover 隐藏时 press 根本
 * 不路由到 handle_button。
 */
void woodland_dock_preview_reset_press(struct woodland_dock_preview *dp);

/**
 * 窗口已 unmap：若在列表里，从 popover 中摘掉。
 *
 * 返回 true 表示摘行后列表已空、popover 已被收起——协议层须据此同步释放
 * preview owner（补 leave 并清 inside），不能等下一次 motion 兜底：客户端
 * 不再动鼠标时 owner 状态会残留，污染 wctl 诊断与下一次 show 的 inside 保持。
 */
bool woodland_dock_preview_view_unmapped(struct woodland_dock_preview *dp,
                                         struct woodland_view *view);

#endif /* WOODLAND_PROTOCOL_DOCK_PREVIEW_H */
