// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_FOCUS_H
#define WOODLAND_FOCUS_H

#include <stdbool.h>

struct woodland_server;
struct woodland_view;
struct woodland_workspace_group;
struct wlr_surface;

/**
 * 视图是否"可聚焦"：已映射、未最小化、不是 override-redirect、
 * 且属于当前工作区。
 *
 * 焦点回退、循环切换、命中测试都走这一个判断，避免各处条件漂移
 * （之前 layer.c 和 shell.c 各写了一份几乎一样的过滤）。
 */
bool woodland_view_focusable(const struct woodland_view *view);

/**
 * 视图"恢复之后能不能聚焦"——即 `woodland_view_focusable()` 忽略最小化那一条。
 *
 * 给"最小化窗口也要出现在列表里"的场景用（Alt+Tab 切换器）：最小化的窗口
 * 现在拿不到焦点，但它仍然是个合法的切换目标，提交时先恢复再聚焦。其余
 * 条件（已映射 / 非 override-redirect / 当前工作区 / X11 焦点模型）与
 * `woodland_view_focusable()` 完全一致——判定只写在这里一份，不要在调用方
 * 复述，否则两边条件迟早漂移。
 */
bool woodland_view_restorable(const struct woodland_view *view);

enum woodland_view_wants_focus {
    WOODLAND_VIEW_WANTS_FOCUS_ALWAYS,
    WOODLAND_VIEW_WANTS_FOCUS_LIKELY,
    WOODLAND_VIEW_WANTS_FOCUS_UNLIKELY,
    WOODLAND_VIEW_WANTS_FOCUS_NEVER,
};

/** 检查视图对焦点的期望模型（Wayland 恒为 ALWAYS；XWayland 按 ICCCM 区分）。 */
enum woodland_view_wants_focus woodland_view_wants_focus(const struct woodland_view *view);

/** 向指定的 surface 下发键盘焦点（若锁屏则忽略；surface 为 NULL 则清空键盘焦点）。 */
void woodland_seat_focus_surface(struct woodland_server *server, struct wlr_surface *surface);


/** 当前持有键盘焦点的视图；焦点在 layer surface 或没有焦点时返回 NULL。 */
struct woodland_view *woodland_focus_current(struct woodland_server *server);

/**
 * 聚焦视图（统一入口，替代旧的 woodland_view_focus）。
 *
 * 依次处理：最小化则先恢复、不在当前工作区则切过去、
 * 有模态子对话框则改为聚焦对话框、必要时置顶（z 序 + views 链表头）、
 * 同步 activated / SSD 激活色 / foreign-toplevel 状态、下发键盘 enter。
 * 所以对最小化的窗口调本函数 = "恢复 + 聚焦"，一步到位。
 *
 * raise=false 用于"只给焦点不改层叠"（如从 layer 退回、焦点回退）。
 */
void woodland_focus_view(struct woodland_view *view, bool raise);
/**
 * 强制激活视图（供 foreign-toplevel activate 等显式激活入口使用）。
 *
 * 与 woodland_focus_view 的区别：会退出多任务视图、穿透最小化状态找到模态
 * 对话框、将模态窗口与父窗口一并恢复并对齐工作区、必要时切换当前工作区，
 * 最后置顶并聚焦。锁屏或目标不可聚焦时返回 false 且不做任何状态变更。
 */
bool woodland_focus_force_activate(struct woodland_view *view);
void woodland_view_raise(struct woodland_view *view);

/**
 * 焦点回退：挑当前工作区 z 序最上的可聚焦视图；没有就清焦点。
 *
 * 窗口关闭/最小化/unmap、工作区切换、layer 放弃键盘时都调这个，
 * 避免"焦点悬空导致键盘输入丢失"。
 */
void woodland_focus_fallback(struct woodland_server *server);

/**
 * 限定在指定工作区组内的焦点回退，供跨输出切换使用。
 *
 * 全局 fallback 会扫全局视图链表；多输出下每个绑定输出的活动工作区都算
 * "活动"，如果另一输出的视图 z 序更高，会被挑中并把 active_group 又切回
 * 旧输出，抵消这次切换。按组过滤可保证回退目标留在请求的输出上。
 * group 为 NULL 时退回全局 fallback。
 */
void woodland_focus_fallback_in_group(struct woodland_server *server,
                                      struct woodland_workspace_group *group);

/** 清掉 toplevel 焦点（不挑新目标），layer 焦点同时放弃。 */
void woodland_focus_none(struct woodland_server *server);

/**
 * 焦点回退目标：当前工作区 z 序最上的可聚焦视图（无则 NULL）。
 *
 * 抽出来是为了可测：woodland_focus_fallback() 会真的下发键盘 enter，
 * 单测里没有 surface 就观测不到，选择逻辑单独成一个纯查询。
 */
struct woodland_view *woodland_focus_topmost(struct woodland_server *server);

/**
 * 组内 topmost：只从指定组的工作区里挑 z 序最上的可聚焦视图（无则 NULL）。
 *
 * 抽成纯查询是为了可测：跨输出切换的 focus fallback 必须用这个而不是全局
 * topmost，否则会把焦点带回另一个输出活动工作区里的高 z 视图。
 */
struct woodland_view *woodland_focus_topmost_in_group(
    struct woodland_server *server, struct woodland_workspace_group *group);

/**
 * 循环切换的目标：沿 z 序取 from 的下一个（forward）或上一个视图。
 *
 * from 不在候选集里时取第一个（forward）或最后一个（backward）。
 * 没有其它可聚焦视图时返回 NULL。
 */
struct woodland_view *woodland_focus_pick(struct woodland_server *server,
                                          struct woodland_view *from,
                                          bool forward);

/**
 * toplevel 把键盘让给 layer surface 时调用：清 activated、SSD 激活色、
 * foreign-toplevel 激活态。
 */
void woodland_focus_yield_to_layer(struct woodland_server *server);

/** 沿 parent 关系找该视图所属的模态对话框（含自己）；没有则返回 view。 */
struct woodland_view *woodland_focus_modal_dialog(struct woodland_view *view);

#endif
