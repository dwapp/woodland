// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_SHOW_DESKTOP_H
#define WOODLAND_SHOW_DESKTOP_H

#include <stdbool.h>
#include <stdint.h>

struct woodland_server;
struct woodland_view;
struct woodland_json;

/*
 * 显示桌面（show-desktop）：
 *
 * 把当前工作区"普通窗口"临时最小化，让壁纸/桌面图标露出来；再次触发时只
 * 还原**这一次藏起来的那些**窗口，并回到藏之前的焦点。用户自己先前最小化
 * 的窗口不会因为一次显示桌面而被拉起。
 *
 * 状态只借用 presentation.minimized 一份真值（不另开"不可见"维度），所以
 * 任务栏、切换器、自检不变量全部沿用既有的最小化语义；副作用是任务栏图标
 * 在此期间显示为"已最小化"。
 *
 * 逐窗口的归属标记是 view->show_desktop_hidden，窗口销毁时随结构体一起消失，
 * 不需要额外记账链表；只有"还原后聚焦谁"用 id 存，避免窗口在隐藏期间销毁后
 * 留下悬空指针。
 */

bool woodland_show_desktop_init(struct woodland_server *server);
void woodland_show_desktop_finish(struct woodland_server *server);

bool woodland_show_desktop_is_active(const struct woodland_server *server);
uint32_t woodland_show_desktop_restore_focus_id(const struct woodland_server *server);

/* 返回值表示状态是否真的发生了变化（没有可藏/可还原的窗口时返回 false）。 */
bool woodland_show_desktop_show(struct woodland_server *server);
bool woodland_show_desktop_hide(struct woodland_server *server);
bool woodland_show_desktop_toggle(struct woodland_server *server);

/* 当前被本功能藏起来的窗口数（窗口可能已被客户端关掉，所以要现数）。 */
int woodland_show_desktop_hidden_count(const struct woodland_server *server);

/*
 * 单个窗口被外部还原（任务栏恢复、xdg request_minimize(false)、切换器确认）
 * 时的收尾：清掉归属标记并退出 show-desktop 态（剩余仍最小化的窗口保持
 * 最小化，由任务栏/切换器继续接管，避免下次 toggle 误把它们弹起）。
 * 由 toplevel_state.c 在最小化状态翻转处调用，别在别处重复实现。
 */
void woodland_show_desktop_note_restored(struct woodland_view *view);

/* `wctl get_tree` 里的状态对象。 */
void woodland_show_desktop_status(const struct woodland_server *server, struct woodland_json *out);

#endif
