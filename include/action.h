// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_ACTION_H
#define WOODLAND_ACTION_H

#include <stdbool.h>
#include <stdint.h>

struct woodland_server;
struct woodland_view;
struct woodland_workspace;
struct woodland_output;
struct wlr_output;

/*
 * 合成器动作层：把“做什么”从协议适配器里抽出来。
 *
 * 协议（shortcut / compositor-action / foreign-toplevel）、窗口菜单、内置键位
 * 只负责把请求翻译成 `struct woodland_action_request`，执行统一落在这里。
 * 依赖方向是 protocol/ipc/seat/menu → action → shell 状态 API；action 不认识
 * 任何协议枚举，shell 也不 include protocol.h。
 *
 * 目前只有窗口菜单和 shortcut 接入；compositor-action、IPC ctl、foreign-toplevel
 * 仍走原来的直接调用，后续按同一接口收敛。
 */

enum woodland_action_source {
    WOODLAND_ACTION_SOURCE_SHORTCUT,
    WOODLAND_ACTION_SOURCE_MENU,
    WOODLAND_ACTION_SOURCE_COMPOSITOR_ACTION,
    WOODLAND_ACTION_SOURCE_FOREIGN_TOPLEVEL,
    WOODLAND_ACTION_SOURCE_DEBUG,
    WOODLAND_ACTION_SOURCE_BUILTIN,
};

enum woodland_action {
    /* 窗口状态；enabled 表达 set/clear */
    WOODLAND_ACTION_MAXIMIZE,
    WOODLAND_ACTION_MINIMIZE,
    WOODLAND_ACTION_FULLSCREEN,
    WOODLAND_ACTION_ALWAYS_ON_TOP,
    WOODLAND_ACTION_CLOSE,

    /* 交互/浮层 */
    WOODLAND_ACTION_MOVE,
    WOODLAND_ACTION_RESIZE,
    WOODLAND_ACTION_SHOW_WINDOW_MENU,
    WOODLAND_ACTION_MOVE_TO_OUTPUT,

    /* 工作区与贴边 */
    WOODLAND_ACTION_WORKSPACE_SWITCH,
    WOODLAND_ACTION_WORKSPACE_PREV,
    WOODLAND_ACTION_WORKSPACE_NEXT,
    WOODLAND_ACTION_MOVE_TO_WORKSPACE,
    WOODLAND_ACTION_MOVE_TO_PREV_WORKSPACE,
    WOODLAND_ACTION_MOVE_TO_NEXT_WORKSPACE,
    WOODLAND_ACTION_TILE, /* tile_edges */

    /* 桌面级 */
    WOODLAND_ACTION_MULTITASK_OPEN,
    WOODLAND_ACTION_MULTITASK_CLOSE,
    WOODLAND_ACTION_MULTITASK_TOGGLE,
    WOODLAND_ACTION_SHOW_DESKTOP_TOGGLE,
    WOODLAND_ACTION_FOCUS,
};

struct woodland_action_request {
    enum woodland_action action;
    enum woodland_action_source source;

    /* NULL 表示使用当前焦点窗口（仅需要窗口的动作） */
    struct woodland_view *view;
    struct woodland_workspace *workspace; /* switch / move 目标 */
    struct woodland_output *output;       /* MOVE_TO_OUTPUT 目标 */

    /* FULLSCREEN 的输出 hint；NULL 表示由合成器挑 */
    struct wlr_output *fullscreen_output;

    uint32_t tile_edges; /* TILE */
    bool enable;         /* MAXIMIZE / MINIMIZE / FULLSCREEN / ALWAYS_ON_TOP */

    /*
     * MOVE / RESIZE 是否把光标 warp 到窗口标题栏/右下角。
     * 菜单触发的交互需要（没有按住鼠标）；快捷键触发保持原行为时传 false。
     */
    bool warp_cursor;
};

enum woodland_action_result {
    WOODLAND_ACTION_OK = 0,
    WOODLAND_ACTION_NO_VIEW,
    WOODLAND_ACTION_NO_WORKSPACE,
    WOODLAND_ACTION_UNSUPPORTED,
    WOODLAND_ACTION_REJECTED, /* 目标存在但不能执行（不可缩放、非浮动等） */
};

/**
 * 执行一个动作。
 *
 * 只做状态变更，不写协议结果字符串；调用方负责把 result 映射回自己的
 * outcome，并按原有节奏记录 trace。server 为 NULL 或 request 非法时返回
 * WOODLAND_ACTION_REJECTED。
 */
enum woodland_action_result woodland_action_run(struct woodland_server *server,
                                                const struct woodland_action_request *request);

#endif /* WOODLAND_ACTION_H */