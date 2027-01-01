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
 * 协议（shortcut / compositor-action / foreign-toplevel）、窗口菜单
 * 只负责把请求翻译成 `struct woodland_action_request`，执行统一落在这里。
 * 依赖方向是 protocol/ipc/seat/menu → action → shell 状态 API；action 不认识
 * 任何协议枚举，shell 也不 include 协议公共头（protocol_*.h）。
 *
 * 目前窗口菜单、shortcut、compositor-action、foreign-toplevel、wine
 * window management/state、xdg activation、dde-shell 的窗口/工作区/浮层动作，
 * 以及 IPC ctl 的窗口状态、工作区、显示桌面与放大镜命令都已接入；shortcut 的 taskswitch
 * （`Alt+Tab` 系，落到窗口切换器）也在这条链上。协议状态同步（attention、
 * tag、dde role、taskbar presence、z-order）和调试层的 move/resize 几何原语
 * 仍走各自原有路径。
 */

/*
 * 动作来源：调用方自报“谁发起的”，纯诊断元数据 —— 执行路径不读它。
 *
 * 合成器已经没有内置键位表了（`Alt+Tab` 那批全由 shortcut 协议注册进来），
 * 所以这里没有 BUILTIN：键位来源只剩 SHORTCUT，别再加回去。
 */
enum woodland_action_source {
    WOODLAND_ACTION_SOURCE_SHORTCUT,
    WOODLAND_ACTION_SOURCE_MENU,
    WOODLAND_ACTION_SOURCE_COMPOSITOR_ACTION,
    WOODLAND_ACTION_SOURCE_FOREIGN_TOPLEVEL,
    WOODLAND_ACTION_SOURCE_DEBUG,
    WOODLAND_ACTION_SOURCE_XDG_ACTIVATION,
    WOODLAND_ACTION_SOURCE_WINE,
    WOODLAND_ACTION_SOURCE_DDE_SHELL,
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

    /*
     * 布局（每工作区独立，见 include/layout.h）。
     *
     * LAYOUT_SET：把 workspace（NULL = 当前活动工作区）切成 layout_mode。
     * LAYOUT_FOCUS_DIR：沿布局的邻居移动焦点，horizontal / forward 表达方向。
     *
     * LAYOUT_SET 允许切到 stacking（那是"退回浮动"的正常出口）；
     * LAYOUT_FOCUS_DIR 在 stacking 工作区上返回 UNSUPPORTED —— stacking 不排
     * 几何，没有"布局邻居"可言。调用方（快捷键适配器）据此决定不吞掉这一下
     * 按键，与 WINDOW_SWITCHER 没有候选时返回 NO_VIEW 同一个约定。
     */
    WOODLAND_ACTION_LAYOUT_SET,
    WOODLAND_ACTION_LAYOUT_FOCUS_DIR,

    /* 桌面级 */
    WOODLAND_ACTION_MULTITASK_OPEN,
    WOODLAND_ACTION_MULTITASK_CLOSE,
    WOODLAND_ACTION_MULTITASK_TOGGLE,
    WOODLAND_ACTION_SHOW_DESKTOP_TOGGLE,
    /* 显式显示/还原桌面（调试 ctl 的 show_desktop on|off）；无可藏/可还原窗口返回 NO_VIEW */
    WOODLAND_ACTION_SHOW_DESKTOP_SHOW,
    WOODLAND_ACTION_SHOW_DESKTOP_HIDE,
    WOODLAND_ACTION_FOCUS,
    WOODLAND_ACTION_FOCUS_NONE,
    /*
     * 打开窗口切换器（“按住 Alt 连按 Tab、松开才提交”那个模型）。
     * enable 是方向：true 沿 z 序往后选（Alt+Tab），false 往前（Alt+Shift+Tab）。
     * same_app 只对这一个动作有效：候选只留 app_id 与当前窗口相同的那批
     * （treeland 的 taskswitch_sameapp_next/prev，习惯键 Alt+`）。
     * 没有可切候选时返回 NO_VIEW —— 调用方据此决定不要吞掉这一下按键；
     * 同 app 只剩自己一个时也算没有候选（不弹“只有一行”的面板）。
     */
    WOODLAND_ACTION_WINDOW_SWITCHER,

    /* 无障碍放大镜（magnifier）：zoom in/out 与 reset（关闭） */
    WOODLAND_ACTION_MAGNIFIER_ZOOM_IN,
    WOODLAND_ACTION_MAGNIFIER_ZOOM_OUT,
    WOODLAND_ACTION_MAGNIFIER_RESET,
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
    bool same_app;       /* WINDOW_SWITCHER：只切 app_id 相同的窗口 */

    /* LAYOUT_SET 的目标模式（enum woodland_layout_mode 的数值）。 */
    uint32_t layout_mode;
    /* LAYOUT_FOCUS_DIR 的方向：横向还是纵向、往前还是往后。 */
    bool horizontal;
    bool forward;

    /*
     * FOCUS 的两种语义：
     * - false：普通聚焦（调试 ctl 的 focus_view，调用方已保证可聚焦）；
     * - true：强制激活（foreign-toplevel activate，需要处理锁屏/最小化）。
     */
    bool force_focus;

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

/**
 * 显示桌面当前是否处于“已隐藏”态。
 *
 * 只给协议适配器写 trace/结果文案用：执行仍然必须走
 * WOODLAND_ACTION_SHOW_DESKTOP_TOGGLE，不要拿这个查询去绕过 action 层。
 */
bool woodland_action_show_desktop_is_active(const struct woodland_server *server);

#endif /* WOODLAND_ACTION_H */