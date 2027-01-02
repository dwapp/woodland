// SPDX-License-Identifier: GPL-2.0-only
#include "util/listener.h"
#include <stdint.h>
#include <stdlib.h>

#include <wlr/backend/session.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_virtual_pointer_v1.h>
#include <wlr/util/log.h>
#include "scene.h"
#include <xkbcommon/xkbcommon.h>

#include "cursor.h"
#include "dnd.h"
#include "ime.h"
#include "protocol_action.h"
#include "protocol_core.h"
#include "input_config.h"
#include "seat.h"
#include "touch.h"
#include "session_lock.h"
#include "trace.h"
#include "view.h"
#include "shell.h"
#include "woodland.h"
#include "woodland_config.h"
#include "multitask_view.h"
#include "window_menu.h"
#include "window_switcher.h"

/* ==================== 键盘 ==================== */

/*
 * 汇总所有非 IME 虚拟键盘的修饰键（对齐 labwc keyboard_get_all_modifiers）：
 * 排除输入法虚拟键盘，防止卡住的修饰位让窗口切换器无法提交关闭。
 */
static uint32_t seat_get_all_modifiers(struct woodland_server *server)
{
    uint32_t modifiers = 0;
    struct woodland_keyboard *kb;
    wl_list_for_each(kb, &server->keyboards, link)
    {
        if (woodland_ime_is_emulated_keyboard(server, kb->wlr_keyboard)) {
            continue;
        }
        modifiers |= wlr_keyboard_get_modifiers(kb->wlr_keyboard);
    }
    return modifiers;
}

static void keyboard_handle_modifiers(struct wl_listener *listener, void *data)
{
    struct woodland_keyboard *keyboard = wl_container_of(listener, keyboard, modifiers);
    if (woodland_session_lock_is_locked(keyboard->server)) {
        if (keyboard->server->seat->keyboard_state.focused_surface &&
            wlr_session_lock_surface_v1_try_from_wlr_surface(
                keyboard->server->seat->keyboard_state.focused_surface)) {
            wlr_seat_set_keyboard(keyboard->server->seat, keyboard->wlr_keyboard);
            wlr_seat_keyboard_notify_modifiers(keyboard->server->seat,
                                               &keyboard->wlr_keyboard->modifiers);
        }
        (void)data;
        return;
    }
    if (woodland_window_switcher_is_active(keyboard->server)) {
        if (woodland_ime_is_emulated_keyboard(keyboard->server, keyboard->wlr_keyboard)) {
            (void)data;
            return;
        }
        wlr_seat_set_keyboard(keyboard->server->seat, keyboard->wlr_keyboard);
        woodland_window_switcher_handle_modifiers(
            keyboard->server, seat_get_all_modifiers(keyboard->server));
        (void)data;
        return;
    }
    if (!woodland_ime_keyboard_grab_modifiers(keyboard->server, keyboard->wlr_keyboard)) {
        wlr_seat_set_keyboard(keyboard->server->seat, keyboard->wlr_keyboard);
        wlr_seat_keyboard_notify_modifiers(keyboard->server->seat,
                                           &keyboard->wlr_keyboard->modifiers);
    }
    (void)data;
}

/*
 * 这里没有"内置键位表"了。
 *
 * 原来 Alt+Tab / Alt+F1 / Alt+S / Alt+1..0 / Alt+Esc 是本文件里一张写死的
 * switch，现在全部改由 woodland-shortcutd（非 DDE）或 DDE 的 shortcut
 * manager 通过 treeland-shortcut-manager-v3 注册，命中后落到 action 层执行
 * ——键位是数据，不再是代码。Alt+Esc（直接 wl_display_terminate）已删除：
 * 合成器不该有任何"按一下就退出"的键，要退就 kill 进程或用会话管理器。
 */

/*
 * VT 切换键识别与执行（labwc src/input/keyboard.c 的 change_vt /
 * handle_change_vt_key 同款语义）。
 *
 * 1. xkeyboard-config 的 compat 规则把 Ctrl+Alt+F1..F12 翻成
 *    XF86Switch_VT_1..12 keysym，所以不用自己核对修饰键组合——能从
 *    当前键盘状态翻出这个 keysym，组合就已经成立。
 * 2. press 被合成器吃掉后不下传客户端；对应的 release 要么在切回本
 *    VT 后才到、要么根本不来，晚到的孤儿 release 也一并丢弃——
 *    没有 press 配对的 release 会让客户端按键状态错乱。
 */
unsigned woodland_seat_vt_from_keysym(xkb_keysym_t sym)
{
    unsigned vt = sym - XKB_KEY_XF86Switch_VT_1 + 1;
    return (vt >= 1 && vt <= 12) ? vt : 0;
}

static void change_vt(struct woodland_server *server, unsigned vt)
{
    if (!server->session) {
        /* headless 后端没有 wlr_session：键路是通的，但切换无处执行 */
        woodland_trace_add("vt", 0, "no session, vt %u ignored", vt);
        return;
    }
    woodland_trace_add("vt", 0, "session change_vt %u", vt);
    wlr_session_change_vt(server->session, vt);
}

/*
 * 按 evdev keycode 记账"哪几个 press 被合成器内部消费了"。
 *
 * 只吞那些 press 确实被合成器吃掉的键的 release：
 *   - 面板打开前已下发给客户端的键（如先按住的 Shift 或 Alt），位图里为 0，
 *     release 必须放行给原表面配对，否则客户端 xkb 里修饰键会卡住；
 *   - 面板打开时或激活期间被合成器吃掉的键（如 Tab / Escape / Return），
 *     位图里为 1，即使面板先因 Escape / Alt 松开而关闭，随后的晚到 release
 *     也在此拦截，不会漏成孤儿 release。
 */
static void seat_forward_key(struct woodland_server *server,
                             struct wlr_keyboard *wlr_keyboard,
                             struct wlr_keyboard_key_event *event)
{
    if (!woodland_ime_keyboard_grab_key(server, wlr_keyboard, event)) {
        wlr_seat_set_keyboard(server->seat, wlr_keyboard);
        wlr_seat_keyboard_notify_key(server->seat, event->time_msec, event->keycode, event->state);
    }
}

static void keyboard_handle_key(struct wl_listener *listener, void *data)
{
    struct woodland_keyboard *keyboard = wl_container_of(listener, keyboard, key);
    struct woodland_server *server = keyboard->server;
    struct wlr_keyboard_key_event *event = data;
    struct wlr_seat *seat = server->seat;

    /* 在任何早退前按键盘维护物理按下位图，精确识别 auto-repeat */
    bool is_repeat = false;
    if (event->keycode < sizeof(keyboard->pressed_keys) * 8) {
        uint8_t mask = (uint8_t)(1u << (event->keycode % 8));
        if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            is_repeat = (keyboard->pressed_keys[event->keycode / 8] & mask) != 0;
            keyboard->pressed_keys[event->keycode / 8] |= mask;
        } else {
            keyboard->pressed_keys[event->keycode / 8] &= (uint8_t)~mask;
        }
    }

    uint32_t keycode = event->keycode + 8;
    const xkb_keysym_t *syms;
    int nsyms = xkb_state_key_get_syms(keyboard->wlr_keyboard->xkb_state, keycode, &syms);

    /* 任何按键都算"人还在"，idle 计时从这里续 */
    woodland_protocol_notify_activity(server);

    /*
     * VT 切换键（Ctrl+Alt+F1..F12）。排在锁屏与 shortcuts-inhibit 之前：
     * 切走 TTY 是系统级逃生通道，锁屏和游戏的全键抓取都不该拦住它
     * （labwc 同序：VT 键在 locked 判定之前处理）。
     */
    if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
        for (int i = 0; i < nsyms; i++) {
            unsigned vt = woodland_seat_vt_from_keysym(syms[i]);
            if (vt) {
                woodland_swallowed_key_set(server, event->keycode);
                change_vt(server, vt);
                return;
            }
        }
    } else if (!woodland_window_switcher_is_active(server) &&
               woodland_swallowed_key_consume(server, event->keycode)) {
        /* 孤儿 release：press 被 VT 切换、切换器或快捷键绑定吃掉的那颗键，release 不下传 */
        return;
    }

    /* 锁屏状态下：禁止所有快捷键，按键只能发给锁屏表面 */
    if (woodland_session_lock_is_locked(server)) {
        if (seat->keyboard_state.focused_surface &&
            wlr_session_lock_surface_v1_try_from_wlr_surface(
                seat->keyboard_state.focused_surface)) {
            wlr_seat_set_keyboard(seat, keyboard->wlr_keyboard);
            wlr_seat_keyboard_notify_key(seat, event->time_msec, event->keycode, event->state);
        }
        return;
    }

    uint32_t modifiers = wlr_keyboard_get_modifiers(keyboard->wlr_keyboard);

    /*
     * Alt+Tab 切换器处于激活态：键盘焦点已清空，全部按键归切换器消费。
     *
     * 排在 keyboard-shortcuts-inhibit 与全局快捷键之前是有意的：
     *   - 抑制器只拦"启动新快捷键"（协议那条投递）；一旦面板已经打开，
     *     即使焦点客户端中途异步挂上抑制器，面板也必须能收到 modifiers /
     *     Escape 完成收尾，否则面板会永久卡在屏幕上；
     *   - 激活期间的所有 press 一律记入吞键位图并由切换器消费；
     *   - release 一律不转发给客户端（面板打开时已通过 wl_keyboard.leave
     *     取消了客户端之前的修饰键按压）；修饰键松开提交由
     *     keyboard_handle_modifiers() 在 xkb_state 更新后处理。
     */
    if (woodland_window_switcher_is_active(server)) {
        if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            woodland_swallowed_key_set(server, event->keycode);
            wlr_seat_set_keyboard(seat, keyboard->wlr_keyboard);
            for (int i = 0; i < nsyms; i++) {
                if (woodland_window_switcher_handle_key(server, syms[i], event->state, modifiers)) {
                    break;
                }
            }
        } else {
            woodland_swallowed_key_consume(server, event->keycode);
        }
        return;
    }

    /* 窗口菜单处于激活态时，键盘事件优先由窗口菜单消费 */
    if (woodland_window_menu_is_active(server)) {
        if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            for (int i = 0; i < nsyms; i++) {
                if (woodland_window_menu_handle_key(server, syms[i])) {
                    return;
                }
            }
        } else {
            return;
        }
    }

    /* 多任务视图处于激活态时，键盘事件优先由多任务视图消费，不透传给底层窗口 */
    if (woodland_multitask_view_is_active(server)) {
        if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            bool was_swallowed = woodland_swallowed_key_test(server, event->keycode);
            woodland_swallowed_key_set(server, event->keycode);
            for (int i = 0; i < nsyms; i++) {
                if (woodland_multitask_view_handle_key(server, syms[i], modifiers)) {
                    return;
                }
            }
            if (!was_swallowed) {
                woodland_swallowed_key_clear(server, event->keycode);
            }
        }
        /* 总览已经打开时不受 shortcuts-inhibit 阻拦，确保 Win+S / Alt+S 能收起 */
        woodland_protocol_shortcuts_key(server, keyboard->wlr_keyboard, event, is_repeat);
        return;
    }

    /* 处于交互式移动或缩放状态时（由菜单或键盘发起） */
    if (server->cursor_mode == WOODLAND_CURSOR_MOVE ||
        server->cursor_mode == WOODLAND_CURSOR_RESIZE) {
        if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            for (int i = 0; i < nsyms; i++) {
                if (woodland_interactive_handle_key(server, syms[i], modifiers)) {
                    return;
                }
            }
        } else {
            return;
        }
    }

    /*
     * 焦点 surface 若持有 keyboard-shortcuts-inhibit，合成器键位要让路
     * （游戏、远程桌面全屏抓键就靠这个）。抑制器随焦点走，切走即失效，
     * 所以不存在"客户端把 Alt+Tab 永久吞掉"的死角。
     *
     * 全局快捷键（treeland-shortcut-manager-v3）与一次性捕获排在所有面板
     * 钩子之后：capture 要抢在绑定前面，绑定命中后按键也不该再发给焦点
     * surface。抑制器生效时一起让路。
     */
    bool inhibited = woodland_protocol_shortcuts_inhibited(server);
    if (!inhibited &&
        woodland_protocol_shortcuts_key(server, keyboard->wlr_keyboard, event, is_repeat)) {
        /* 绑定命中打开了切换器：按触发快捷键那块键盘的修饰键计算 trigger_mods，
         * 避免另一块键盘上无关的按住修饰键拖延提交 */
        if (woodland_window_switcher_is_active(server)) {
            wlr_seat_set_keyboard(seat, keyboard->wlr_keyboard);
            woodland_window_switcher_set_trigger_mods(
                server, wlr_keyboard_get_modifiers(keyboard->wlr_keyboard));
        }
        return;
    }

    seat_forward_key(server, keyboard->wlr_keyboard, event);
}

static void keyboard_handle_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_keyboard *keyboard = wl_container_of(listener, keyboard, destroy);
    struct woodland_server *server = keyboard->server;
    const char *name = keyboard->wlr_keyboard->base.name ? keyboard->wlr_keyboard->base.name : "(null)";
    wlr_log(WLR_DEBUG, "[focus-diag] keyboard_destroy wlr_keyboard=%p name=%s",
            (void *)keyboard->wlr_keyboard, name);
    wl_list_remove(&keyboard->modifiers.link);
    wl_list_remove(&keyboard->key.link);
    wl_list_remove(&keyboard->destroy.link);
    wl_list_remove(&keyboard->link);
    free(keyboard);
    /* 拔掉最后一个键盘后 KEYBOARD 能力必须收回，和 touch 销毁路径对称 */
    woodland_seat_update_capabilities(server);
    (void)data;
}

void woodland_seat_new_keyboard(struct woodland_server *server, struct wlr_input_device *device)
{
    struct wlr_keyboard *wlr_keyboard = wlr_keyboard_from_input_device(device);

    struct woodland_keyboard *keyboard = calloc(1, sizeof(*keyboard));
    if (!keyboard) {
        return;
    }
    keyboard->server = server;
    keyboard->wlr_keyboard = wlr_keyboard;

    struct xkb_rule_names rules = {0};
    int32_t repeat_rate = 25;
    int32_t repeat_delay = 600;
    if (server->config) {
        rules.model = server->config->keyboard.model;
        rules.layout = server->config->keyboard.layout;
        rules.variant = server->config->keyboard.variant;
        rules.options = server->config->keyboard.options;
        repeat_rate = server->config->keyboard.repeat_rate;
        repeat_delay = server->config->keyboard.repeat_delay;
    }

    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap *keymap =
        xkb_keymap_new_from_names(context, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);

    wlr_keyboard_set_keymap(wlr_keyboard, keymap);
    xkb_keymap_unref(keymap);
    xkb_context_unref(context);
    wlr_keyboard_set_repeat_info(wlr_keyboard, repeat_rate, repeat_delay);

    woodland_listener_connect(&keyboard->modifiers, &wlr_keyboard->events.modifiers,
                              keyboard_handle_modifiers, "seat.modifiers");
    woodland_listener_connect(&keyboard->key, &wlr_keyboard->events.key, keyboard_handle_key,
                              "seat.key");
    woodland_listener_connect(&keyboard->destroy, &device->events.destroy, keyboard_handle_destroy,
                              "seat.destroy");

    wlr_seat_set_keyboard(server->seat, wlr_keyboard);

    wl_list_insert(&server->keyboards, &keyboard->link);
    wlr_log(WLR_DEBUG, "[focus-diag] keyboard_new wlr_keyboard=%p name=%s",
            (void *)wlr_keyboard, wlr_keyboard->base.name ? wlr_keyboard->base.name : "(null)");
}

static const struct wlr_keyboard_impl debug_keyboard_impl = {
    .name = "woodland-debug-keyboard",
};

bool woodland_seat_init_debug_keyboard(struct woodland_server *server)
{
    if (!server || !server->seat) {
        return false;
    }
    if (server->debug_keyboard) {
        return true;
    }

    struct wlr_keyboard *kb = calloc(1, sizeof(*kb));
    if (!kb) {
        return false;
    }
    wlr_keyboard_init(kb, &debug_keyboard_impl, "woodland-debug-keyboard");
    woodland_seat_new_keyboard(server, &kb->base);
    if (wl_list_empty(&kb->base.events.destroy.listener_list)) {
        wlr_keyboard_finish(kb);
        free(kb);
        return false;
    }
    server->debug_keyboard = kb;
    woodland_seat_update_capabilities(server);
    return true;
}

void woodland_seat_finish_debug_keyboard(struct woodland_server *server)
{
    if (!server || !server->debug_keyboard) {
        return;
    }
    struct wlr_keyboard *kb = server->debug_keyboard;
    server->debug_keyboard = NULL;
    wlr_keyboard_finish(kb);
    free(kb);
    woodland_seat_update_capabilities(server);
}

bool woodland_seat_debug_key(struct woodland_server *server, uint32_t keycode,
                             bool pressed, uint32_t time_msec)
{
    if (!server || !server->debug_keyboard) {
        return false;
    }
    struct wlr_keyboard_key_event ev = {
        .time_msec = time_msec,
        .keycode = keycode,
        .update_state = true,
        .state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                         : WL_KEYBOARD_KEY_STATE_RELEASED,
    };
    wlr_keyboard_notify_key(server->debug_keyboard, &ev);
    return true;
}

void woodland_seat_update_capabilities(struct woodland_server *server)
{
    if (!server || !server->seat) {
        return;
    }
    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (!wl_list_empty(&server->keyboards)) {
        caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    }
    if (!wl_list_empty(&server->touch_devices)) {
        caps |= WL_SEAT_CAPABILITY_TOUCH;
    }
    wlr_seat_set_capabilities(server->seat, caps);
}

static void server_new_pointer(struct woodland_server *server, struct wlr_input_device *device)
{
    wlr_cursor_attach_input_device(server->cursor, device);
    woodland_input_configure(server, device);
    /* 手势协议按设备挂监听，交给协议层自己管生命周期 */
    woodland_protocol_attach_input(server, device);
}

struct woodland_virtual_pointer {
    struct woodland_server *server;
    struct wlr_input_device *device;
    struct wl_listener device_destroy;
    struct wl_listener output_destroy;
};

static void virtual_pointer_handle_output_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_virtual_pointer *vp = wl_container_of(listener, vp, output_destroy);
    if (vp->server->cursor) {
        wlr_cursor_map_input_to_output(vp->server->cursor, vp->device, NULL);
    }
    wl_list_remove(&vp->output_destroy.link);
    vp->output_destroy.link.prev = NULL;
    (void)data;
}

static void virtual_pointer_handle_device_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_virtual_pointer *vp = wl_container_of(listener, vp, device_destroy);
    wl_list_remove(&vp->device_destroy.link);
    if (vp->output_destroy.link.prev) {
        wl_list_remove(&vp->output_destroy.link);
        vp->output_destroy.link.prev = NULL;
    }
    free(vp);
    (void)data;
}

static void handle_new_virtual_pointer(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, new_virtual_pointer);
    struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
    struct wlr_virtual_pointer_v1 *pointer = event->new_pointer;
    struct wlr_input_device *device = &pointer->pointer.base;

    server_new_pointer(server, device);
    if (event->suggested_output) {
        struct woodland_virtual_pointer *vp = calloc(1, sizeof(*vp));
        if (vp) {
            vp->server = server;
            vp->device = device;
            woodland_listener_connect(&vp->device_destroy, &device->events.destroy,
                                      virtual_pointer_handle_device_destroy,
                                      "virtual_pointer.device_destroy");
            woodland_listener_connect(&vp->output_destroy, &event->suggested_output->events.destroy,
                                      virtual_pointer_handle_output_destroy,
                                      "virtual_pointer.output_destroy");
            wlr_cursor_map_input_to_output(server->cursor, device, event->suggested_output);
        } else {
            wlr_log(WLR_ERROR, "failed to allocate virtual pointer tracker");
        }
    }
    woodland_seat_update_capabilities(server);
}

static void server_new_input(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, new_input);
    struct wlr_input_device *device = data;
    switch (device->type) {
    case WLR_INPUT_DEVICE_KEYBOARD:
        woodland_seat_new_keyboard(server, device);
        break;
    case WLR_INPUT_DEVICE_POINTER:
        server_new_pointer(server, device);
        break;
    case WLR_INPUT_DEVICE_TOUCH:
        woodland_touch_new_device(server, device);
        break;
    default:
        break;
    }
    woodland_seat_update_capabilities(server);
}

/* ==================== seat 事件 ==================== */

static void seat_request_cursor(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, request_cursor);
    struct wlr_seat_pointer_request_set_cursor_event *event = data;
    struct wlr_seat_client *focused_client = server->seat->pointer_state.focused_client;
    struct wl_client *constraint_client = woodland_pointer_constraint_get_client(server->current_constraint);
    bool allowed = (focused_client == event->seat_client);
    if (!allowed && constraint_client && event->seat_client &&
        event->seat_client->client == constraint_client) {
        allowed = true;
    }
    if (allowed) {
        if (server->current_constraint &&
            server->current_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
            event->surface != NULL) {
            return;
        }
        wlr_cursor_set_surface(server->cursor, event->surface, event->hotspot_x, event->hotspot_y);
    }
}

static void seat_pointer_focus_change(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, pointer_focus_change);
    struct wlr_seat_pointer_focus_change_event *event = data;
    if (event->new_surface == NULL) {
        woodland_cursor_set(server, "default");
    }
    woodland_pointer_constraint_recheck(server, event->new_surface);
}

static void seat_keyboard_focus_change(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, keyboard_focus_change);
    (void)data;
    woodland_pointer_constraint_update(server);
}

static void seat_request_set_selection(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, request_set_selection);
    struct wlr_seat_request_set_selection_event *event = data;
    wlr_seat_set_selection(server->seat, event->source, event->serial);
}

/* ==================== init/finish ==================== */

bool woodland_seat_init(struct woodland_server *server)
{
    wl_list_init(&server->keyboards);
    wl_list_init(&server->touch_devices);
    wl_list_init(&server->touch_points);

    server->seat = wlr_seat_create(server->display, "seat0");
    if (!server->seat) {
        return false;
    }

    woodland_listener_connect(&server->new_input, &server->backend->events.new_input,
                              server_new_input, "seat.new_input");

    server->virtual_pointer_manager = wlr_virtual_pointer_manager_v1_create(server->display);
    if (!server->virtual_pointer_manager) {
        return false;
    }
    woodland_listener_connect(&server->new_virtual_pointer,
                              &server->virtual_pointer_manager->events.new_virtual_pointer,
                              handle_new_virtual_pointer, "seat.new_virtual_pointer");

    woodland_listener_connect(&server->request_cursor, &server->seat->events.request_set_cursor,
                              seat_request_cursor, "seat.request_set_cursor");

    woodland_listener_connect(&server->pointer_focus_change,
                              &server->seat->pointer_state.events.focus_change,
                              seat_pointer_focus_change, "seat.focus_change");
    woodland_listener_connect(&server->keyboard_focus_change,
                              &server->seat->keyboard_state.events.focus_change,
                              seat_keyboard_focus_change, "seat.keyboard_focus_change");

    woodland_listener_connect(&server->request_set_selection,
                              &server->seat->events.request_set_selection,
                              seat_request_set_selection, "seat.request_set_selection");

    /*
     * 拖拽：图标树 + request_start_drag / start_drag 两个监听器。
     * 放在 seat 里而不是 shell 里，因为它起的是 seat 的 grab——和
     * request_set_selection 同一层，剪贴板与拖拽的入口在一处更好查。
     */
    if (!woodland_dnd_init(server)) {
        return false;
    }

    return true;
}

void woodland_seat_finish(struct woodland_server *server)
{
    if (server->seat) {
        /* 拖拽监听器挂在 seat 上（图标树挂在 scene 上），成对摘除 */
        woodland_dnd_finish(server);
        if (server->new_virtual_pointer.link.prev) {
            wl_list_remove(&server->new_virtual_pointer.link);
            server->new_virtual_pointer.link.prev = NULL;
        }
        server->virtual_pointer_manager = NULL;
        if (server->new_input.link.prev) {
            wl_list_remove(&server->new_input.link);
            server->new_input.link.prev = NULL;
        }
        if (server->request_cursor.link.prev) {
            wl_list_remove(&server->request_cursor.link);
            server->request_cursor.link.prev = NULL;
        }
        if (server->request_set_selection.link.prev) {
            wl_list_remove(&server->request_set_selection.link);
            server->request_set_selection.link.prev = NULL;
        }
        if (server->pointer_focus_change.link.prev) {
            wl_list_remove(&server->pointer_focus_change.link);
            server->pointer_focus_change.link.prev = NULL;
        }
        if (server->keyboard_focus_change.link.prev) {
            wl_list_remove(&server->keyboard_focus_change.link);
            server->keyboard_focus_change.link.prev = NULL;
        }
    }
}
