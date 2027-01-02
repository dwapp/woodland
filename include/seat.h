// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_SEAT_H
#define WOODLAND_SEAT_H

#include <linux/input-event-codes.h>
#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_seat.h>
#include <xkbcommon/xkbcommon.h>

struct woodland_server;
struct wlr_surface;
struct wlr_input_device;
struct woodland_keyboard {
    struct wl_list link; // woodland_server.keyboards
    struct woodland_server *server;
    struct wlr_keyboard *wlr_keyboard;
    uint8_t pressed_keys[(KEY_CNT + 7) / 8];
    struct wl_listener modifiers;
    struct wl_listener key;
    struct wl_listener destroy;
};

bool woodland_seat_init(struct woodland_server *server);
void woodland_seat_finish(struct woodland_server *server);

/**
 * 按当前设备重算 seat capabilities（pointer 恒有；keyboard / touch 看是否有设备）。
 * 设备热插拔与销毁后都要调，否则客户端看到的能力集会滞后。
 */
void woodland_seat_update_capabilities(struct woodland_server *server);

/** 设置键盘焦点到指定 surface（NULL 表示清除焦点）。 */
void woodland_seat_focus_surface(struct woodland_server *server, struct wlr_surface *surface);

/** 为输入设备（含虚拟键盘）创建并接入键盘。 */
void woodland_seat_new_keyboard(struct woodland_server *server, struct wlr_input_device *device);

/** --debug-ctl 虚拟键盘：在 headless 等无物理键盘环境下提供完整键盘与快捷键链路。 */
bool woodland_seat_init_debug_keyboard(struct woodland_server *server);
void woodland_seat_finish_debug_keyboard(struct woodland_server *server);
bool woodland_seat_debug_key(struct woodland_server *server, uint32_t keycode,
                             bool pressed, uint32_t time_msec);

/**
 * XF86Switch_VT_1..12 keysym → VT 号（1..12）；不是 VT 切换键则返回 0。
 * 纯函数，单测见 tests/unit/test_seat.c。
 */
unsigned woodland_seat_vt_from_keysym(xkb_keysym_t sym);

#endif
