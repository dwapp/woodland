// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_WINDOW_SWITCHER_H
#define WOODLAND_WINDOW_SWITCHER_H

#include <stdbool.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>

/*
 * Alt+Tab 窗口切换器（按住 Alt 期间显示的窗口列表）。
 *
 * 键位来源：treeland-shortcut-manager-v3 的 taskswitch_next/prev 动作
 * （shortcutd 默认表绑定 Alt+Tab / Alt+Shift+Tab / Alt+F1）与
 * taskswitch_sameapp_next/prev（默认表绑 Alt+` / Alt+Shift+`），合成器内置
 * 键位表已经没有了。action 层把动作翻译成 WINDOW_SWITCHER（同 app 变体带
 * same_app）再调本模块。
 *
 * 为什么不是"按一下直接切焦点"：那样没有"我在选谁"这一段，连按 Tab 会在
 * 两个窗口之间来回弹。本模块是"按住 Alt 连按 Tab"的交互：打开时把候选
 * 列表**拍成快照**，之后 Tab/Shift+Tab 只在快照里移动高亮，松开 Alt 才
 * 真正改焦点。
 *
 * 拍快照而不是每步重算 z 序，是因为每次聚焦都会把目标窗口提到表头
 * （focus.c 的 view_raise）：边遍历边改序会让列表在脚底下变形，
 * 连按 Tab 会在两个窗口之间来回弹。
 *
 * 候选集用 woodland_view_restorable()（= focusable 里放过"最小化"那一条）：
 * 当前工作区、已映射、非 override-redirect，**最小化的窗口也在内**——Alt+Tab
 * 是"把窗口叫回来"最自然的手势，提交时先恢复再聚焦。列表顺序就是 z 序
 * （最上在前），所以"松开 Alt"落到谁身上，和 Alt+Tab 一次聚焦到谁完全一致。
 */

struct woodland_server;
struct woodland_view;
struct woodland_json;
struct wlr_scene_tree;

/* 候选个数上限（面板最多画 WOODLAND_SWITCHER_MAX_ROWS 行，其余靠滚动） */
#define WOODLAND_SWITCHER_MAX_ITEMS 32
#define WOODLAND_SWITCHER_MAX_ROWS 9

/** 不透明状态；字段只对 window_switcher.c 可见。 */
struct woodland_window_switcher;

/**
 * 建立场景节点与监听器（由 woodland_shell_init 调用）。
 * 失败不致命：server->window_switcher 为 NULL 时下面所有接口都是空操作。
 */
bool woodland_window_switcher_init(struct woodland_server *server);

/** 释放（由 woodland_shell_finish 调用）；激活中也只是收起面板。 */
void woodland_window_switcher_finish(struct woodland_server *server);

/** 面板是否正开着（按住 Alt 期间为 true）。 */
bool woodland_window_switcher_is_active(const struct woodland_server *server);

/**
 * 打开切换器并预选下一个窗口（Alt+Tab 的 press 走这里）。
 *
 * forward=false 是 Alt+Shift+Tab 的语义：从 z 序尾部往前选。
 * 已经在切换中时退化为 step()——按住 Alt 连按 Tab 的第二次及以后由
 * seat 的按键钩子直接调 step，走不到这里，这个分支只是防御。
 * 没有候选（一个可恢复/可聚焦窗口都没有）时返回 false，不弹空面板。
 */
bool woodland_window_switcher_begin(struct woodland_server *server, bool forward);

/**
 * 同 app 变体（treeland 的 taskswitch_sameapp_next/prev，习惯键 Alt+`）。
 *
 * 语义取自 treeland 的 TaskSwitcher：过滤器设成"当前窗口的 app_id"，进入面板
 * 后 Tab/Shift+Tab 只在这批窗口里走。和普通变体的两点差别：
 *   - 候选先按 app_id 过滤（app_id 为空则视为没法判断同 app：不开面板）；
 *   - **只剩自己一个候选时返回 false**（treeland `prejudgment()` 在 count<=1
 *     时同样直接返回）——不弹"只有一行"的面板，也不吞掉这一下按键。
 * 已经在切换中时同样退化为 step()（快照已过滤，方向参数够用）。
 */
bool woodland_window_switcher_begin_same_app(struct woodland_server *server, bool forward);

/** 在候选列表里前/后移动一格并重绘。没有激活或只有一个候选时是空操作。 */
bool woodland_window_switcher_step(struct woodland_server *server, bool forward);

/**
 * 键盘按键事件入口（激活期间 press 与 release 都会过这里）。
 *
 * 激活期间键盘归切换器：press 事件全部消费（Tab / ISO_Left_Tab / 方向键移动，
 * Enter / 空格确认，Escape 取消，其余键也吞掉不漏进焦点窗口）；release 事件不在
 * 这里提交（避免早于 xkb_state 更新导致 Alt 修饰位残留），统一返回 false，由
 * seat 层按吞键位图配对吞掉，并在 modifiers 事件里通过
 * woodland_window_switcher_handle_modifiers() 判定松开触发修饰键提交。
 */
bool woodland_window_switcher_handle_key(struct woodland_server *server, xkb_keysym_t sym,
                                         uint32_t state, uint32_t modifiers);

/**
 * 记下触发切换器时按住的修饰键掩码（取 Alt/Logo/Ctrl 的并集，全空时回退到 Shift）。
 * seat 在绑定命中打开切换器后用全键盘汇总（排除 IME 虚拟键盘）刷新此掩码。
 */
void woodland_window_switcher_set_trigger_mods(struct woodland_server *server,
                                               uint32_t active_mods);

/**
 * 修饰键状态变化入口（xkb_state 更新后调用）。
 * 若 trigger_mods 中的修饰键已全部松开，则提交当前高亮项并返回 true。
 */
bool woodland_window_switcher_handle_modifiers(struct woodland_server *server,
                                               uint32_t modifiers);

/** 收起面板且不改焦点（Escape、候选全部消失时用）。 */
void woodland_window_switcher_cancel(struct woodland_server *server);

/**
 * 自检用：把候选快照拷出来（只复制指针，不转移所有权）。
 *
 * out 至少 max 个槽位；返回实际拷出的个数，*selected 收到当前高亮下标
 * （未激活时为 -1，此时返回 0）。给 self_check 验证"快照里每一项都还在
 * server->views 里、且仍然是个合法目标"用——漏挂 view_unmapped 监听会在这里显形。
 */
int woodland_window_switcher_snapshot(const struct woodland_server *server,
                                      struct woodland_view *out[], int max, int *selected);

/** 导出状态（wctl get_tree 的 window_switcher 对象）。 */
void woodland_window_switcher_status(struct woodland_server *server, struct woodland_json *out);

/**
 * 返回当前正被切换器临时托管预览的视图（未激活或无预览时返回 NULL）。
 * 若 out_tree 非空，同时写入预览容器树指针，供 selfcheck 验证父节点归属。
 */
struct woodland_view *woodland_window_switcher_preview_view(
    const struct woodland_server *server, struct wlr_scene_tree **out_tree);

/* ==================== 纯逻辑（单测直接调，不建 display） ==================== */

/** 循环取下一个下标：from 越界时按方向取首/尾，count<=0 返回 -1。 */
int woodland_switcher_next_index(int count, int from, bool forward);

/** 计算切换器需要按住的触发修饰键掩码（纯函数：优先 Alt/Logo/Ctrl，全空时回退 Shift）。 */
uint32_t woodland_switcher_hold_modifiers(uint32_t active_mods);

/**
 * 打开时的预选下标：origin 在列表里就沿方向走一格，否则取首/尾。
 * 这就是"Alt+Tab 先切到上一个窗口、Alt+Shift+Tab 切到最后一个"的算法。
 */
int woodland_switcher_initial_index(struct woodland_view *const *views, int count,
                                    const struct woodland_view *origin, bool forward);

/**
 * 同 app 过滤：把 views[0..count) 就地压紧，只留 app_id 与 app_id 完全相同的项，
 * minimized 同步压紧（两个数组必须一一对应，漏一个会让"已最小化"标到别人头上）。
 * 返回过滤后的个数。
 *
 * app_id 为 NULL 或空串时返回 0：没有 app_id 就无法判断"同 app"，这时宁可
 * 当作没有候选（不开面板），也不要把整个列表当成同一个应用。
 */
int woodland_switcher_filter_same_app(struct woodland_view *views[], bool minimized[],
                                      int count, const char *app_id);

#endif /* WOODLAND_WINDOW_SWITCHER_H */
