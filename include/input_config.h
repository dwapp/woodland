// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_INPUT_CONFIG_H
#define WOODLAND_INPUT_CONFIG_H

struct woodland_server;
struct wlr_input_device;
#include "woodland_config.h"

/*
 * 三态布尔的重配动作（导出给单测）。
 *
 * TOUCHPAD_WRITE_ON / OFF 是用户显式开的/关的；RESET_DEFAULT 只用于
 * “上次写过、这次把键删了”——与显式关闭必须区分，否则在默认开启的
 * 设备上写 dwt = false 会被当成删键而恢复成开启。
 */
enum touchpad_write_action {
    TOUCHPAD_WRITE_SKIP = 0,
    TOUCHPAD_WRITE_ON,
    TOUCHPAD_WRITE_OFF,
    TOUCHPAD_RESET_DEFAULT,
};

enum touchpad_write_action woodland_touchpad_tri_action(enum woodland_tri cur,
                                                        enum woodland_tri old);

/**
 * 把 [input.touchpad] 配置落到 libinput 设备上。
 *
 * 只对 libinput 后端的触摸板生效（支持 tap 的 pointer 设备）；鼠标、触摸屏、
 * headless / 虚拟设备一律原样放过。设备热插拔时由 seat 逐个调用。
 */
void woodland_input_configure(struct woodland_server *server, struct wlr_input_device *device);

/** 配置重载（SIGHUP）后，对所有在线触摸板重新应用 [input.touchpad]。 */
void woodland_input_reconfigure(struct woodland_server *server);

#endif
