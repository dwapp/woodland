// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_WOODLAND_H
#define WOODLAND_WOODLAND_H

#include <linux/input-event-codes.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_workspace_v1.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output_layout.h>
#include "scene.h"
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_dialog_v1.h>
#include <wlr/types/wlr_xdg_shell.h>

#include "dnd.h"
#include "ssd.h"
#include "view.h"
#include "window_rules.h"
#include "xwayland_scale.h"

struct wlr_xwayland;
struct wlr_xdg_output_manager_v1;
struct woodland_xwl_outputs;
struct woodland_xwl_xsettings;
struct wlr_compositor;
struct wlr_keyboard;
/* wlr_session 只在 server 里存指针，模块要用它的字段时再各自 include */
struct wlr_session;
struct woodland_workspace;
struct woodland_workspace_group;
/* 上游协议（src/protocol）：整体不透明，外部只经 protocol_*.h 的接口访问 */
struct woodland_proto;
struct woodland_config;
struct woodland_ime_relay;
struct woodland_session_lock;
struct wlr_pointer_constraints_v1;
struct wlr_pointer_constraint_v1;
struct wlr_virtual_pointer_manager_v1;
struct woodland_window_menu;
struct woodland_multitask_view;

struct woodland_window_switcher;
/* 显示桌面：不透明状态，接口见 show_desktop.h */
struct woodland_show_desktop;
/* 调试接口状态：不透明，接口见 ipc.h */
struct woodland_ipc_state;
/* 不变量自检运行期状态：不透明，接口见 selfcheck.h */
struct woodland_selfcheck_state;
/* 截图/录屏运行期状态：不透明，接口见 capture.h */
struct woodland_capture_state;

/**
 * treeland-appearance 的持久化写入口（由 server 层实现，协议层经
 * server->hooks.config->appearance_save 调用；见 woodland_config_ops）。
 */
bool woodland_server_appearance_save(struct woodland_server *server);
/* 贴边铺满预览（拖动窗口靠近屏幕边缘时显示的半透明目标区域预览） */
struct woodland_snap_preview {
    struct woodland_server *server;
    struct wlr_scene_tree *tree;
    struct wlr_scene_rect *fill;
    /*
     * 边框走两条路：effects 构建用**一个**覆盖整个外框的 rect + clipped_region
     * 挖空内框（圆角描边只有这条路画得对），非 effects 构建没有 clip，只能用
     * 四条细条拼。两种节点**始终都声明**：公开头不该依赖 build config 宏
     * （别人直接 include woodland.h 时未必先包含 config.h），代价是没有边框
     * 路径上多 4 个空指针。
     */
    struct wlr_scene_rect *border;
    struct wlr_scene_rect *border_edges[4];
    struct woodland_output *output;
    uint32_t edges;
    struct wlr_box box;
    /*
     * 上一次真正写进节点的样式指纹（边框宽度 + 配色）。show() 用"边/输出/
     * box 都没变就跳过"省掉每帧重设，但样式可能在拖动中途变（SIGHUP 重载、
     * treeland-appearance 改强调色），所以指纹也得进这个判据，否则要等到
     * 位置变了才刷新。
     */
    uint32_t style_key;

    /* 延迟计时器（多屏之间跨屏移动时防抖） */
    struct wl_event_source *filter_timer;
    bool filter_pending;
    uint32_t pending_edges;
    struct woodland_output *pending_output;
    struct woodland_view *pending_view;
};

/*
 * 窗口菜单要展示的「这个动作当前绑了什么键」。
 *
 * 全屏没有对应动作：treeland-shortcut-manager-v3 的 action 枚举到
 * shutdown_menu(45) 为止，没有 fullscreen，因此窗口菜单不显示全屏快捷键。
 */
enum woodland_shortcut_hint {
    WOODLAND_SC_HINT_MAXIMIZE = 0,
    WOODLAND_SC_HINT_RESTORE,
    WOODLAND_SC_HINT_MINIMIZE,
    WOODLAND_SC_HINT_CLOSE,
};

/*
 * 跨层钩子按“提供方/能力域”分组，server 上每域一个指针。
 *
 * 这些域存在的唯一原因是静态库不能互相反向链接（否则只链单一模块的单元测试
 * 会缺符号）。用 const ops 表而不是散落的函数指针：
 *   - 谁提供哪组能力一眼可见；
 *   - init/finish 只需挂/摘一个指针，不会漏清其中一两个；
 *   - NULL 统一表示“该能力不存在”（如 -Dxwayland=disabled、协议层没起来）。
 */

/** shortcut 协议族提供的输入钩子（consumers: shell/cursor, window_menu）。 */
struct woodland_shortcut_ops {
    /** 指针 button/wheel 是否能被一次性 capture 消费。 */
    bool (*pointer)(struct woodland_server *server);
    /** 查询某动作真实注册的按键，供窗口菜单显示。 */
    bool (*hint)(struct woodland_server *server, enum woodland_shortcut_hint hint,
                 char *buf, size_t len);
};

/** Xwayland 实例提供的跨层入口（NULL = 本构建没有 Xwayland）。 */
struct woodland_xwayland_ops {
    void (*update_cursor)(struct woodland_server *server);
    void (*update_scale_filter)(struct woodland_view *view);
    void (*refresh_unmanaged_filters)(struct woodland_server *server);
    void (*restack_view)(struct woodland_view *view);
    void (*flush)(struct woodland_server *server);
    enum woodland_xwl_move_result (*move_by_wid)(
        struct woodland_server *server, uint32_t wid, int x, int y,
        uint32_t *view_id, bool *unmanaged);
};

/** shell 提供给下层模块的查询/调度（cursor_lib、dnd_lib、capture_lib 不能反链 shell_lib）。 */
struct woodland_shell_ops {
    bool (*pointer_constraint_is_focused)(struct woodland_server *server,
                                          struct wlr_pointer_constraint_v1 *constraint);
    void (*schedule_selfcheck)(struct woodland_server *server, const char *reason);
    void (*sync_suspended)(struct woodland_view *view);
};

/** dde-shell 协议提供的视图初始化（shell 在 map 时调用）。 */
struct woodland_dde_shell_ops {
    void (*init_view)(struct woodland_view *view);
};

/** config_lib 提供的持久化入口与重载后置步骤（protocol_lib / ipc_lib 不能反链 config_lib）。 */
struct woodland_config_ops {
    bool (*appearance_save)(struct woodland_server *server);
    /*
     * 重载成功后的设备刷新（缩放、触摸板等“只在设备接入时读一次”的项）。
     * 由 server 层实现并同时给 SIGHUP 与 wctl reload 使用——两条入口必须
     * 走同一段代码，否则 wctl reload 会回 “ok:true” 却什么设备都没动。
     */
    void (*apply_side_effects)(struct woodland_server *server);
};

/** shell 提供的窗口动画入口（output_lib 不能反链 shell_lib）。 */
struct woodland_animation_ops {
    /** output frame 调用：推进该输出认领的 tween，有动画在跑返回 true。 */
    bool (*tick)(struct woodland_server *server, struct woodland_output *output);
    /** 是否有动画在跑（commit 期据此抑制 direct scanout）。 */
    bool (*active)(const struct woodland_server *server);
    /** output 释放前调用：清掉以它为 driver 的 tween，并让存活输出接着推进。 */
    void (*output_destroyed)(struct woodland_server *server, struct woodland_output *output);
};

/** server 主干提供的调试入口（ipc_lib 不能反链 server 本体）。 */
struct woodland_server_ops {
    /** 模拟 GPU reset：连发两次 renderer lost，返回是否已排上恢复。 */
    bool (*debug_renderer_lost)(struct woodland_server *server);
};

/** dock preview 协议提供的输入钩子（consumers: shell/cursor）。
 *
 * protocol_lib 不能反链 shell_lib（只链单一模块的单测会缺符号），所以
 * dock preview popover 的命中/悬停/点击由协议层实现、经这里暴露给光标层调用。
 * NULL = 协议层没起来，光标层照常走原路径。
 */
struct woodland_dock_preview_ops {
    /** 是否有 popover 正显示（列表或 tooltip）。 */
    bool (*active)(struct woodland_server *server);
    /** 指针移动：刷新 hover 高亮；指针在 popover 矩形内返回 true（消费），
     * 矩形外返回 false，调用方继续正常命中测试。 */
    bool (*handle_motion)(struct woodland_server *server, double lx, double ly);
    /** 隐藏 popover（锁屏时调用）。 */
    void (*hide)(struct woodland_server *server);
    /** 指针按下/释放：命中行/关闭按钮时返回 true 并消费事件。 */
    bool (*handle_button)(struct woodland_server *server, uint32_t button, uint32_t state,
                          double lx, double ly);
    /** 新的左键 press 到达：清掉上一对可能残留的被消费 press 记账，
     * 不消费事件（release 被快捷键捕获/设备拔掉时防误吞下一次 release）。 */
    void (*reset_press)(struct woodland_server *server);
};

struct woodland_hooks {
    const struct woodland_server_ops *server;
    const struct woodland_shortcut_ops *shortcut;
    const struct woodland_xwayland_ops *xwayland;
    const struct woodland_shell_ops *shell;
    const struct woodland_dde_shell_ops *dde_shell;
    const struct woodland_config_ops *config;
    const struct woodland_animation_ops *animation;
    const struct woodland_dock_preview_ops *dock_preview;
};

struct woodland_server {
    struct wl_display *display;
    struct wl_event_loop *event_loop;
    struct wl_event_source *sigint_source;
    struct wl_event_source *sigterm_source;
    struct wl_event_source *sighup_source;
    struct wlr_backend *backend;
    /*
     * wlr_backend_autocreate 的回填：logind/direct 会话句柄，键盘上的
     * VT 切换键（Ctrl+Alt+F1..F12）与"session inactive 时跳过渲染"都靠它。
     * headless 后端没有 session，恒为 NULL——所有使用点都要判空。
     */
    struct wlr_session *session;
    struct wlr_renderer *renderer;
    struct wlr_allocator *allocator;
    /*
     * GPU reset 恢复（server.c）：renderer->events.lost 的监听器与
     * idle 合并状态。reset 持续期间 scenefx/wlroots 每次 begin pass
     * 都会重复 emit lost，pending 标志保证只排一次恢复；idle_source
     * 留句柄是为了 finish 时能取消还没跑的恢复（server 已在拆，
     * 回调再碰它就是 use-after-free）。
     */
    struct wl_listener renderer_lost;
    struct wl_event_source *renderer_recovery_idle;
    bool renderer_recovery_pending;
    /* 成功完成的恢复次数（wctl ping 暴露，冒烟测试据此断言合并生效） */
    uint64_t renderer_recoveries;
    /*
     * renderer 已更换的广播：参数是新的 struct wlr_renderer*，发出时
     * server->renderer/allocator 已指向新的一对、旧的还没销毁。
     * 持有 GPU 缓存的模块（预模糊缓存等）挂这条信号重建/失效缓存；
     * 和 view_mapped 同理，信号在 server_init 里 wl_signal_init。
     */
    struct wl_signal renderer_changed;
    struct wlr_scene *scene;
    struct wl_list outputs;        // struct woodland_output.link 链表头
    struct wl_listener new_output; // backend->events.new_output 监听器
    /*
     * 新输出的收尾广播：在 woodland_output 完全就位（含 commit）之后跑，
     * 因为 output 层不该反过来依赖协议层。注册顺序决定执行顺序，所以在
     * protocol init 之后才挂上去。
     */
    struct wl_listener new_output_broadcast;
    /*
     * 输出销毁通知：参数是即将消失的 wlr_output（struct woodland_output
     * 已经从 server->outputs 摘掉并释放）。给协议层留的钩子——output 层
     * 不能反向调用协议层，而输出销毁本身不一定触发 layout change（被
     * --off 禁用的输出早已不在布局里），靠 layout change 驱动的广播补不上。
     */
    struct wl_signal output_removed;
    /* 输出完成接入后的通知（参数是 struct woodland_output*），供 workspace 绑组。 */
    struct wl_signal output_added;
    /*
     * 输出 enabled 状态翻转后的通知（参数是 struct woodland_output*）。
     * 被 --off 禁用的输出仍在 server->outputs 里，但不能承载可见的工作区组；
     * output 层在 commit 里检测到翻转就发这条，workspace 层收到后重算绑定。
     */
    struct wl_signal output_enabled_changed;
    /*
     * 当前工作区切换完成后的通知（参数是被切到的 struct woodland_workspace）。
     *
     * 和 output_removed 同一个理由：workspace 层不该反向依赖协议层，而
     * "切工作区"对壁纸族不是记账而是**行为**——每个源一个 surface 全堆在
     * 同一位置，必须按新工作区重挑哪张可见、其余的暂停。
     */
    struct wl_signal workspace_changed;
    /*
     * 壁纸树的场景节点（没有协议层时为 NULL）。
     *
     * 挂在 server 上而不是让 self_check 反查协议层：shell 库不能反过来依赖
     * protocol 库，否则每个链接 shell 的单元测试都要连带链接协议族。
     * 壁纸族负责在建立/销毁时置上、置空。
     */
    struct wlr_scene_tree *wallpaper_tree;
    /*
     * 视图状态通知：data 都是 struct woodland_view *。
     *
     * 和 workspace_changed / output_removed 同一个理由——shell 层不能反向
     * 调用协议层（只链 shell_lib 的单元测试会缺符号）。协议族要跟窗口的
     * 出现/消失/属性变化，就在这三条信号上挂监听：
     *   view_mapped   视图完成 map（已放置、已聚焦、已建 SSD）
     *   view_unmapped 视图 unmap，或即将销毁（先发这条再 free，见 shell.c）
     *   view_changed  标题 / app_id / 状态位 / 父窗 / 所属输出发生变化
     * 没有监听者时 emit 是空操作，代价可以忽略。
     */
    struct wl_signal view_mapped;
    struct wl_signal view_unmapped;
    struct wl_signal view_changed;
    struct wlr_output_layout *output_layout;
    struct wlr_scene_output_layout *scene_layout;
    struct wl_listener output_layout_change;

    /* seat 与输入 */
    struct wlr_seat *seat;
    struct wlr_virtual_pointer_manager_v1 *virtual_pointer_manager;
    struct wl_listener new_virtual_pointer;     // virtual_pointer_manager->events.new_virtual_pointer
    struct wl_list keyboards;                   // struct woodland_keyboard.link 链表头
    struct wlr_keyboard *debug_keyboard;        // --debug-ctl 虚拟键盘
    struct wl_listener new_input;               // backend->events.new_input 监听器
    /* 触摸（src/shell/touch.c） */
    struct wl_list touch_devices;               // struct woodland_touch_device.link
    struct wl_list touch_points;                // struct woodland_touch_point.link
    struct wl_list touchpads;                   // struct woodland_touchpad.link（SIGHUP 重配用）
    struct wl_listener touch_down;              // cursor->events.touch_*
    struct wl_listener touch_up;
    struct wl_listener touch_motion;
    struct wl_listener touch_cancel;
    struct wl_listener touch_frame;
    struct wl_listener touch_layout_change;     // output_layout->events.change：重映射触摸屏
    struct wl_listener request_cursor;          // seat->events.request_set_cursor
    struct wl_listener request_set_selection;   // seat->events.request_set_selection
    struct wl_listener pointer_focus_change;    // seat->pointer_state.events.focus_change
    struct wl_listener keyboard_focus_change;  // seat->keyboard_state.events.focus_change
    /*
     * 合成器吞键表：evdev keycode 位图（覆盖 Linux KEY_CNT 全键位范围）。
     * 当一颗键的 press 被合成器吃掉（VT 切换、Alt+Tab 切换器、快捷键绑定）而未
     * 下发给客户端时，对应的 release（含切回本 VT 或面板收起后才到的晚到
     * release）必须一并丢弃——没有 press 配对的孤儿 release 会让客户端按键状态
     * 错乱；反之，面板打开前已下发给客户端的 press（如先按住的 Shift 或 Alt），
     * 其 release 不在此表中，必须放行配对（labwc key-state 的同一套语义）。
     */
    uint8_t vt_swallowed_keys[(KEY_CNT + 7) / 8];
    struct woodland_ime_relay *ime;             // 输入法中继器与协议管理
    struct woodland_session_lock *session_lock; // 会话锁状态与锁屏管理

    /* 光标 */
    struct wlr_cursor *cursor;
    struct wlr_xcursor_manager *xcursor_manager;
    struct wlr_cursor_shape_manager_v1 *cursor_shape_manager;
    struct wl_listener request_set_shape;
    struct wl_listener cursor_motion;
    struct wl_listener cursor_motion_absolute;
    struct wl_listener cursor_button;
    struct wl_listener cursor_axis;
    struct wl_listener cursor_frame;
    enum woodland_cursor_mode cursor_mode;
    struct woodland_view *grabbed_view;
    double grab_x, grab_y;
    double drag_start_x, drag_start_y; // 本次拖动起点（判断是否真的拖动了）
    struct wlr_box grab_geobox;
    uint32_t resize_edges;
    bool interactive_click_to_finish;
    struct wlr_box interactive_initial_geo;
    struct woodland_snap_preview snap_preview;
    struct woodland_window_menu *window_menu;
    struct woodland_multitask_view *multitask_view;
    /*
     * Alt+Tab 切换器（按住 Alt 期间的面板）。
     *
     * 和 window_menu 同一个位置、同一个理由：它是"指针/键盘此刻在干什么"
     * 之外的一层覆盖 UI，生命周期跟 server 一致，挂在 server 上比藏进
     * shell 私有状态更好查（wctl get_tree 直接读，不用树外挂账）。
     */
    struct woodland_window_switcher *window_switcher;
    /*
     * 显示桌面（show-desktop）的会话级状态：是否处于该模式、藏起来之前的
     * 焦点 id。逐窗口的归属标记在 view->show_desktop_hidden 上，窗口销毁
     * 时随结构体消失，这里不另存窗口指针。
     */
    struct woodland_show_desktop *show_desktop;
    /* 前置抓取上下文（按下时记录，避免客户端 request_move 的 RPC 往返丢失初速度） */
    struct {
        struct woodland_view *view;
        double cursor_x, cursor_y;
        int node_x, node_y;
        bool active;
    } grab_context;

    /* 指针约束（zwp_pointer_constraints_v1） */
    struct wlr_pointer_constraints_v1 *pointer_constraints;
    struct wlr_pointer_constraint_v1 *current_constraint;
    struct wl_listener new_pointer_constraint;
    struct wl_listener constraint_destroy;
    struct wl_listener constraint_commit;

    /* SSD 按钮的指针状态：悬停高亮 / 按下（释放时执行动作） */
    struct woodland_view *hover_view;
    enum woodland_ssd_part hover_part;
    struct woodland_view *pressed_view;
    enum woodland_ssd_part pressed_part;

    /* SSD 标题栏双击最大化判定状态 */
    struct woodland_view *titlebar_click_view;
    uint32_t titlebar_click_time;
    double titlebar_click_x, titlebar_click_y;

    /*
     * 拖拽（DnD）。
     *
     * 内联而不是指针：它和 hover_view / pressed_view 同层，都是"指针此刻在
     * 干什么"的状态，生命周期跟 server 一致。光标层的 motion/button 与 wctl
     * 都要读它，指针会多一次判空和一次间接。
     */
    struct woodland_dnd dnd;

    /* shell 与视图 */
    struct wlr_xdg_shell *xdg_shell;
    struct wlr_scene_tree *popup_tree; // 统一承载所有 xdg_popup（高于所有 layer-shell 图层）
    /*
     * 两类 tag 特判窗口的专用容器（见 docs/layer-scope-and-tag-special-cases.md §4.5）：
     *
     *   snap_mask_tree          xdg-toplevel-tag == snap-mask 的窗口
     *   privileged_overlay_tree xdg-toplevel-tag == privileged-overlay 的窗口
     *
     * 都必须位于 popup_tree 之上：这两类窗口要压住 layer-shell overlay 层与
     * popup 容器；privileged-overlay 还要压住 session-lock 树（session_lock.c
     * 建树后会显式把本树再抬一次）。晚建只保证初始顺序，output.c 与
     * session_lock.c 的 raise_to_top 会打乱它，所以 server.c 末尾还会显式再抬。
     */
    struct wlr_scene_tree *snap_mask_tree;
    struct wlr_scene_tree *privileged_overlay_tree;
    /*
     * 窗口规则集（引擎输入）。第一版由 config.h 的静态数组填充，将来 TOML
     * 解析也只替换这个结构体的内容——匹配与合并代码一行不改。
     * 声明放在 woodland.h 而不是 config 里，是因为 shell 在 init 之前就要
     * 读它（零规则是合法状态，全零即"无约束"）。
     */
    struct woodland_rule_set rule_set;
    struct wl_list views;              // struct woodland_view.link 链表头（z 序，最上在前）
    struct wl_list fadeouts;           // 关闭淡出项（view_fade.c），与 views 无关联
    /*
     * 当前焦点视图。
     *
     * 不能只靠 seat->keyboard_state.focused_surface：没有键盘设备
     * （headless / 纯触摸）时键盘 enter 不会发出，那个字段永远是 NULL，
     * 焦点切换就只能靠猜。这里显式记一份，surface 字段仍用于下发输入。
     */
    struct woodland_view *focused_view;
    /* 新窗口放置策略（-p / woodland_placement_policy_parse） */
    enum woodland_placement_policy placement_policy;
    bool placement_specified;
    struct wl_listener new_xdg_toplevel;
    struct wl_listener new_xdg_popup;
    struct wl_listener shell_lock_changed;

    /* xdg-dialog-v1：模态对话框标志（焦点分配要用） */
    struct wlr_xdg_wm_dialog_v1 *xdg_dialog_manager;

    /* zxdg 装饰 */
    struct wlr_xdg_decoration_manager_v1 *xdg_decoration_manager;
    struct wl_listener new_toplevel_decoration;

    /* 工作区 */
    struct wlr_scene_tree *workspace_root; // 所有工作区组的父节点，z 序在 bottom 与 top 之间
    struct wl_list workspace_groups;      // struct woodland_workspace_group.link
    struct woodland_workspace_group *active_group; // 当前键盘焦点所在输出的工作区组
    struct wl_list workspaces;            // 所有组工作区的扁平索引（兼容旧迭代）
    struct woodland_workspace *active_workspace;
    uint32_t workspace_group_serial;
    struct wlr_ext_workspace_manager_v1 *ext_workspace_manager;
    struct wl_listener ext_workspace_commit;
    struct wl_listener workspace_output_added;
    struct wl_listener workspace_output_removed;
    struct wl_listener workspace_output_enabled_changed;
    struct wlr_foreign_toplevel_manager_v1 *foreign_toplevel_manager;

    /* layer-shell */
    struct wlr_layer_shell_v1 *layer_shell;
    struct wl_listener new_layer_surface;
    struct wlr_layer_surface_v1 *focused_layer; // 当前持有键盘焦点的 layer surface

    /*
     * 上游协议（src/protocol）。
     *
     * 只有一个不透明指针：各协议族的状态、监听器与链表都在 protocol 模块
     * 内部持有（见 src/protocol/protocol_internal.h）。这里保持"知道它存在、不知道它
     * 里面有什么"，否则每接一个协议就要在全局结构里加两行。
     */
    struct woodland_proto *proto;

    /*
     * 跨层钩子：按提供方/能力域分组，见上方 struct woodland_hooks。
     * 每个域一个 const ops 指针；NULL = 该能力不存在（无 Xwayland、协议层/配置
     * 层没起来、单测环境等）。
     */
    struct woodland_hooks hooks;

    /*
     * 截图/录屏（src/capture）。
     *
     * 运行期状态收在不透明指针里，外部只经 capture.h 接口访问。
     * ext_toplevel_list 归 foreign-toplevel-list 协议用，由 shell 创建并
     * 被 toplevel_state 读取，暂留公开面。
     */
    struct woodland_capture_state *capture;
    struct wlr_ext_foreign_toplevel_list_v1 *ext_toplevel_list;

    /* Xwayland（src/xwayland） */
    struct wlr_compositor *compositor; // wlr_xwayland_create 需要
    struct wlr_xwayland *xwayland;
    /* Xwayland 原生分辨率（[xwayland] native_resolution）：X 坐标映射表，
     * 只给 Xwayland 看的 xdg-output global，以及 XSETTINGS 状态 */
    struct woodland_xwl_map xwl_map;
    struct woodland_xwl_outputs *xwl_outputs;
    struct woodland_xwl_xsettings *xwl_xsettings;
    struct wlr_xdg_output_manager_v1 *xdg_output_manager; // 其余客户端用的那个
    struct wl_list xwayland_unmanaged;              // override-redirect 窗口链表头
    struct wlr_scene_tree *xwayland_unmanaged_tree; // 浮在普通视图之上
    struct wl_listener new_xwayland_surface;
    struct wl_listener xwayland_server_start;
    struct wl_listener xwayland_ready;

    /*
     * 调试接口（src/ipc）：unix socket 上的行分隔 JSON。
     *
     * 路径在 start 阶段由 wayland socket 名推出，并导出到环境变量
     * WOODLAND_IPC，脚本/测试不必自己拼。状态收在不透明指针里，
     * 外部只能经 ipc.h 的 init/finish/path 接口访问。
     */
    struct woodland_ipc_state *ipc;

    /*
     * 不变量自检（src/selfcheck）。
     *
     * --self-check 打开后每次状态变化都会在 idle 阶段跑一遍断言，失败只记
     * 日志（不退出：调试期崩掉合成器比看到报警更糟）。运行期状态收在不透明
     * 指针里，外部经 selfcheck.h 的 enabled/set_enabled 接口读写。
     */
    struct woodland_selfcheck_state *selfcheck;

    /* 视图 id：调试接口里的稳定标识（指针每次运行都变，没法写断言） */
    uint32_t next_view_id;

    const char *startup_cmd;        // -s 启动命令
    /*
     * --socket 指定的固定 Wayland socket 名（相对 $XDG_RUNTIME_DIR）。
     * 非 NULL 时用 wl_display_add_socket 建这个固定名；NULL 且没有被
     * systemd socket activation 唤醒时退回 wl_display_add_socket_auto。
     * systemd socket activation 优先于它（fd 由 systemd 提供，名字按
     * socket unit 的 ListenStream 约定为 woodland.socket）。
     */
    const char *socket_name;
    const char *config_path;        // -c 配置文件路径
    struct woodland_config *config; // 运行时配置
    /*
     * 不自动启动 woodland-shortcutd（--no-shortcut-client）。
     * 非 DDE 会话默认启动、DDE 会话无论如何都不启动（判定见
     * src/server/server.c:shortcut_client_wanted），这个开关只是给测试和
     * "用户自己接管全局快捷键"留的出口。
     */
    bool no_shortcut_client;
    /*
     * --debug-ctl：打开 wctl 的写命令（focus/move/inject_key 等，见
     * src/ipc/ctl.c）。默认关闭——调试 socket 默认保持只读。
     */
    bool debug_ctl;
};

/**
 * 发一条挂在 server 上的通知（view_mapped / view_changed / workspace_changed…）。
 *
 * 为什么要包一层：单元测试会在**栈上伪造** struct woodland_server（见
 * tests/unit/test_view.c、test_workspace.c），那里不会跑 woodland_shell_init，
 * 于是这些 wl_signal 的 listener_list 全零。wl_signal_emit_mutable 直接遍历
 * 那条链表，全零就是空指针解引用——看起来像"改了一行通知把六个单测搞崩了"。
 *
 * 判 next 就够：wl_list_init() 把 next/prev 指回自己，初始化过的一律非空；
 * 只有 memset 出来的才是 NULL。零成本，且不需要每个测试自己补 wl_signal_init。
 */
static inline void woodland_signal_emit(struct wl_signal *signal, void *data)
{
    if (signal && signal->listener_list.next) {
        wl_signal_emit_mutable(signal, data);
    }
}

/**
 * 合成器吞键位图（server->vt_swallowed_keys）操作辅助：
 * 记录 press 被合成器内部消费、对应的 release 必须丢弃的 evdev keycode。
 */
static inline void woodland_swallowed_key_set(struct woodland_server *server, uint32_t keycode)
{
    if (server && keycode < sizeof(server->vt_swallowed_keys) * 8) {
        server->vt_swallowed_keys[keycode / 8] |= (uint8_t)(1u << (keycode % 8));
    }
}

static inline void woodland_swallowed_key_clear(struct woodland_server *server, uint32_t keycode)
{
    if (server && keycode < sizeof(server->vt_swallowed_keys) * 8) {
        server->vt_swallowed_keys[keycode / 8] &= (uint8_t)~(1u << (keycode % 8));
    }
}

static inline bool woodland_swallowed_key_test(const struct woodland_server *server,
                                               uint32_t keycode)
{
    return server && keycode < sizeof(server->vt_swallowed_keys) * 8 &&
           (server->vt_swallowed_keys[keycode / 8] & (uint8_t)(1u << (keycode % 8))) != 0;
}

static inline bool woodland_swallowed_key_consume(struct woodland_server *server,
                                                  uint32_t keycode)
{
    if (woodland_swallowed_key_test(server, keycode)) {
        server->vt_swallowed_keys[keycode / 8] &= (uint8_t)~(1u << (keycode % 8));
        return true;
    }
    return false;
}

#endif
