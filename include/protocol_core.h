// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PROTOCOL_CORE_H
#define WOODLAND_PROTOCOL_CORE_H

#include <stdbool.h>

struct woodland_server;
struct wlr_input_device;
struct wlr_output;

/*
 * 上游协议接线（src/protocol）。
 *
 * 这一层的职责只有"把 wlroots 的 manager 挂上 display，并把事件接到
 * 已有的窗口管理逻辑上"——不实现协议本身，也不碰渲染与几何。
 *
 * 内部按关注点分了七个文件，各自的取舍写在文件头：
 *   idle.c    空闲与抑制：idle-notify / idle-inhibit / shortcuts-inhibit
 *   output.c  输出管理：output-management / output-power-management
 *   input.c   输入与选区：relative-pointer / pointer-gestures / primary-selection
 *   window.c  窗口：xdg-activation / xdg-toplevel-tag / xdg-toplevel-icon / xdg-foreign-v2 / xdg-system-bell
 *   decoration.c 窗口装饰：treeland-decoration（按窗口的 SSD 定制）
 *   background_effect.c 背景模糊：ext-background-effect-v1
 *   wallpaper.c 壁纸：treeland-wallpaper-shell / -manager / -notifier
 *   compositor_action.c shell 动作：treeland-compositor-action（工作区切换）
 *   appearance.c 用户级外观：treeland-appearance（观测）/ -manager（特权配置）
 *   shortcut.c 全局快捷键与一次性捕获：treeland-shortcut-manager-v3
 *   foreign_toplevel.c 窗口列表：treeland-foreign-toplevel-manager-v3
 *   security_context.c 沙箱隔离与特权过滤：wp-security-context-v1（对齐 labwc）
 *   xwindow_control.c X11 摆位：treeland-xwindow-control-v1（按 X11 wid 相对
 *                     anchor surface 定位 XWayland 窗口）
 *   protocol.c 只管按序建立、逆序回收，以及下面这几个转发入口。
 *
 * 按语义完备程度分档，档位决定了它是否真的改变行为：
 *
 *   语义完整：viewporter、presentation-time、primary-selection、
 *             idle-notify、idle-inhibit、keyboard-shortcuts-inhibit、
 *             output-power-management、output-management、gamma-control、
 *             drm-lease、relative-pointer、pointer-constraints、pointer-gestures、
 *             linux-drm-syncobj、tearing-control、xdg-activation、xdg-toplevel-icon、
 *             xdg-foreign-v2、
 *             treeland-decoration 的边框/标题栏/圆角、
 *             treeland-appearance（bind 即推送 + 变化广播，9 项真生效）、
 *             treeland-appearance-manager 的 9 条 set_*（同上一一对应）、
 *             ext-background-effect（capability 随 [effects] 运行期变化）、
 *             wp-security-context-v1（按 Wayland 连接隔离：白名单过滤特权协议、
 *             禁止嵌套沙箱；默认放行 zwp_keyboard_shortcuts_inhibit_manager_v1；
 *             仅对沙箱引擎通过 create_listener + commit 建立的私有 socket 连接生效，
 *             X11/Xwayland 应用与沙盒内直连主 WAYLAND_DISPLAY 的进程不受限；
 *             新增任何暴露给客户端的 global 时必须同步更新 security_context.c 的
 *             allowed_protocols / privileged_protocols 分类）、
 *             treeland-xwindow-control-v1（bind 限非沙箱；按 wid 找到
 *             已映射的 XWayland 窗口——受管理视图与 override-redirect 都算——
 *             摆到 anchor surface 左上角 + (dx,dy)，并同步 X11 侧 configure；
 *             目标超出 X11 int16 坐标范围时回 done(1) 且不动窗口；每条请求
 *             回一个 wl_callback.done(0/1)。编译期关闭 Xwayland 时**不广播**
 *             global（与上游一致，让 DDE Dock 判通道不可用后回退 X11 原生
 *             reparent）；运行期 Xwayland 层没建起来时请求回 1 并记 no_xwayland）
 *             —— 客户端请求会真的影响合成器行为。
 *   委派实现：treeland-wallpaper-shell / -manager / -notifier
 *             —— 配置、场景托管、播放控制都在合成器里，但**解码不在**：
 *             图片/视频由外部 treeland-wallpaper-factory 渲染（见设计规格）。
 *   部分实现：treeland-compositor-action 的 workspace_1..12 / prev / next
 *             —— 真接 woodland_workspace_switch()；show_desktop(15) 接
 *             显示桌面状态机；16..18 多任务视图；其余 19..30 号动作
 *             （缩放、FPS、锁屏、关机菜单、用户切换）
 *             置空但可观测（trace / wctl / 日志），不假装生效。bind 的
 *             "非特权客户端"判定只挡沙箱连接：用户 socket 本身限同 uid，
 *             特权边界统一交给 wp_security_context_manager_v1，woodland 不
 *             做 DDE 的按 app_id / 签名授权，取舍写在 compositor_action.c
 *             文件头。
 *   部分实现：treeland-foreign-toplevel-manager-v3 的 dock preview context——
 *             对象与请求照协议校验（invalid_surface / context_already_exists），
 *             但缩略图/tooltip popover 是 treeland 的 QML 特效，woodland 不实现，
 *             因此 show / show_tooltip_surface 只记账（trace + wctl），enter /
 *             leave 永不发送。窗口列表、状态、activate/close/maximize/minimize/
 *             fullscreen 这些**语义**部分是完整的。
 *   treeland-shortcut-manager-v3：acquire 独占、bind/unbind 的四种
 *             bind_failure、capture 的 busy/not_active/aborted/interrupted
 *             与 activated 事件语义完整；动作 0..27、32..39 真接
 *             窗口/工作区/贴边/显示桌面/多任务视图逻辑，28..31、40..45 置空但可观测。
 *             swipe/hold 绑定能注册、查重、unbind，但 woodland 没有触摸
 *             手势识别状态机，只登记不触发（trace 明写 gesture_unwired）。
 *             多用户 session 的延迟 bind 与真正的特权判定同样未做（bind 只
 *             挡沙箱连接，特权边界交给 wp_security_context_manager_v1），
 *             取舍写在 shortcut.c 文件头。
 *   仅记录：  xdg-toplevel-tag（存下来、经 wctl 可见，但暂不参与窗口规则）；
 *             treeland-decoration 的阴影（要一层模糊 buffer，还没做）；
 *             treeland-appearance-manager 的 monospace_font（没有等宽字体
 *             消费方）与 window_opacity（要逐窗口 alpha，属单独一版）；
 *             treeland-foreign-toplevel-manager-v3 的 set_icon_geometry
 *             （最小化动画的提示，woodland 没有动画）。
 *   暂不接线：content-type（scene 不消费）、session-lock
 *             （各自需要一套独立状态机，见里程碑文档）。
 */
bool woodland_protocol_init(struct woodland_server *server);
void woodland_protocol_finish(struct woodland_server *server);

/**
 * 把新出现的输入设备交给协议层：手势协议要按设备挂监听。
 *
 * 由 seat 在设备接入时调用（协议层不该自己去抢 backend 的 new_input）。
 */
void woodland_protocol_attach_input(struct woodland_server *server,
                                    struct wlr_input_device *device);

/** 有输入事件时调用，用来给 idle-notify 续命。 */
void woodland_protocol_notify_activity(struct woodland_server *server);

/** 当前焦点 surface 是否持有生效中的快捷键抑制器（有则跳过合成器键位）。 */
bool woodland_protocol_shortcuts_inhibited(struct woodland_server *server);

/**
 * 输出集合或状态变了，让协议层补一次 output-management 配置广播。
 *
 * 布局变化会自动触发广播（协议层监听 output_layout），但有些变化不经过
 * 布局：DPMS 开关、以及 headless 输出 commit 时没有 preferred mode 可供
 * 重算布局。这些路径需要显式通知一声。
 */
void woodland_protocol_output_changed(struct woodland_server *server);


/**
 * 配置热重载之后，把新的模糊能力位广播给已连接的客户端。
 *
 * ext-background-effect 的 capability 在 bind 时发一次，客户端之后不会再问；
 * 所以 [effects] 开关变了要主动给所有已绑定的 manager 补一条（协议允许重复
 * 发送，以最后一条为准）。
 */
void woodland_protocol_refresh_background_effect(struct woodland_server *server);

/** 将 DRM 输出提议给 DRM lease 管理器 */
void woodland_protocol_offer_drm_lease(struct woodland_server *server,
                                       struct wlr_output *output);

/** 从 DRM lease 管理器撤回 DRM 输出提议 */
void woodland_protocol_withdraw_drm_lease(struct woodland_server *server,
                                          struct wlr_output *output);

/**
 * 新输出的 scene 图元（scene_output + 4 棵 layer tree）建好之后调用。
 *
 * 必须在新输出的 handle_new_output 之后跑：图层树用 lower_to_bottom() 建立，
 * 会把壁纸基线顶到 layer-shell 的 background 之上。这是"壁纸永远在
 * layer-shell 下面"的唯一保证，热插拔路径（不只是启动）也要覆盖。
 */
void woodland_protocol_output_added(struct woodland_server *server,
                                    struct wlr_output *output);

#endif
