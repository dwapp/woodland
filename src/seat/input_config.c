// SPDX-License-Identifier: GPL-2.0-only
#include <stdlib.h>
#include <string.h>

#include <wlr/backend/libinput.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/util/log.h>

#include "input_config.h"
#include "util/listener.h"
#include "woodland.h"
#include "woodland_config.h"

struct woodland_touchpad {
    struct wl_list link; // woodland_server.touchpads
    struct wlr_input_device *device;
    struct wl_listener destroy;
};

/* 三态布尔 → libinput 开关；UNSET 返回 false 表示“不覆盖设备默认” */
static bool tri_to_libinput(enum woodland_tri t, bool *out)
{
    switch (t) {
    case WOODLAND_TRI_TRUE:
        *out = true;
        return true;
    case WOODLAND_TRI_FALSE:
        *out = false;
        return true;
    case WOODLAND_TRI_UNSET:
        break;
    }
    return false;
}

/*
 * [input.touchpad] 扩展项：对齐 labwc src/seat.c configure_libinput() 的
 * 写法——每一项先看设备支不支持（libinput 的 is_available / get_methods /
 * get_modes 返回值），支持才写，不支持只记一条 DEBUG，不假装配置成功。
 * UNSET 的项一律不动，保留 libinput 设备默认值。
 */
static void touchpad_apply_extended(struct wlr_input_device *device, struct libinput_device *dev,
                                    const struct woodland_config_touchpad *tp)
{
    bool on = false;

    /* tap 按钮映射（左/右/中 顺序） */
    if (tp->tap_button_map != WOODLAND_TOUCHPAD_TAP_MAP_UNSET) {
        enum libinput_config_tap_button_map map =
            tp->tap_button_map == WOODLAND_TOUCHPAD_TAP_MAP_LMR ? LIBINPUT_CONFIG_TAP_MAP_LMR
                                                                : LIBINPUT_CONFIG_TAP_MAP_LRM;
        libinput_device_config_tap_set_button_map(dev, map);
    }

    /* tap-and-drag / drag-lock */
    if (tri_to_libinput(tp->tap_and_drag, &on)) {
        libinput_device_config_tap_set_drag_enabled(
            dev, on ? LIBINPUT_CONFIG_DRAG_ENABLED : LIBINPUT_CONFIG_DRAG_DISABLED);
    }
    if (tri_to_libinput(tp->drag_lock, &on)) {
        libinput_device_config_tap_set_drag_lock_enabled(
            dev, on ? LIBINPUT_CONFIG_DRAG_LOCK_ENABLED : LIBINPUT_CONFIG_DRAG_LOCK_DISABLED);
    }

    /* disable-while-typing（打字时禁用触摸板） */
    if (tri_to_libinput(tp->dwt, &on)) {
        if (libinput_device_config_dwt_is_available(dev)) {
            libinput_device_config_dwt_set_enabled(
                dev, on ? LIBINPUT_CONFIG_DWT_ENABLED : LIBINPUT_CONFIG_DWT_DISABLED);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': dwt not available", device->name);
        }
    }

    /* 点击方式（button areas / clickfinger）与 clickfinger 按钮映射 */
    if (tp->click_method != WOODLAND_TOUCHPAD_CLICK_METHOD_UNSET) {
        enum libinput_config_click_method method = LIBINPUT_CONFIG_CLICK_METHOD_NONE;
        switch (tp->click_method) {
        case WOODLAND_TOUCHPAD_CLICK_METHOD_BUTTON_AREAS:
            method = LIBINPUT_CONFIG_CLICK_METHOD_BUTTON_AREAS;
            break;
        case WOODLAND_TOUCHPAD_CLICK_METHOD_CLICKFINGER:
            method = LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER;
            break;
        default:
            break;
        }
        uint32_t methods = libinput_device_config_click_get_methods(dev);
        if (method == LIBINPUT_CONFIG_CLICK_METHOD_NONE || (methods & method) != 0) {
            libinput_device_config_click_set_method(dev, method);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': click method %d not supported", device->name,
                    (int)method);
        }
    }
    if (tp->clickfinger_button_map != WOODLAND_TOUCHPAD_CLICKFINGER_MAP_UNSET) {
        if ((libinput_device_config_click_get_methods(dev) &
             LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER) == 0) {
            wlr_log(WLR_DEBUG, "touchpad '%s': clickfinger not supported", device->name);
        } else {
            enum libinput_config_clickfinger_button_map map =
                tp->clickfinger_button_map == WOODLAND_TOUCHPAD_CLICKFINGER_MAP_LMR
                    ? LIBINPUT_CONFIG_CLICKFINGER_MAP_LMR
                    : LIBINPUT_CONFIG_CLICKFINGER_MAP_LRM;
            libinput_device_config_click_set_clickfinger_button_map(dev, map);
        }
    }

    /* 中键模拟（左右键同按 = 中键） */
    if (tri_to_libinput(tp->middle_emulation, &on)) {
        if (libinput_device_config_middle_emulation_is_available(dev)) {
            libinput_device_config_middle_emulation_set_enabled(
                dev, on ? LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED
                        : LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': middle emulation not available", device->name);
        }
    }

    /* 左手模式 */
    if (tri_to_libinput(tp->left_handed, &on)) {
        if (libinput_device_config_left_handed_is_available(dev)) {
            libinput_device_config_left_handed_set(dev, on);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': left-handed not available", device->name);
        }
    }

    /* 滚动方式与 on-button-down 的触发按钮 */
    if (tp->scroll_method != WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET) {
        enum libinput_config_scroll_method sm = LIBINPUT_CONFIG_SCROLL_NO_SCROLL;
        switch (tp->scroll_method) {
        case WOODLAND_TOUCHPAD_SCROLL_METHOD_2FG:
            sm = LIBINPUT_CONFIG_SCROLL_2FG;
            break;
        case WOODLAND_TOUCHPAD_SCROLL_METHOD_EDGE:
            sm = LIBINPUT_CONFIG_SCROLL_EDGE;
            break;
        case WOODLAND_TOUCHPAD_SCROLL_METHOD_ON_BUTTON_DOWN:
            sm = LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN;
            break;
        default:
            break;
        }
        uint32_t methods = libinput_device_config_scroll_get_methods(dev);
        if (sm == LIBINPUT_CONFIG_SCROLL_NO_SCROLL || (methods & sm) != 0) {
            libinput_device_config_scroll_set_method(dev, sm);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': scroll method %d not supported", device->name,
                    (int)sm);
        }
    }
    if (tp->scroll_button > 0) {
        libinput_device_config_scroll_set_button(dev, (uint32_t)tp->scroll_button);
    }

    /* 发送事件模式（含插外接鼠标时禁用触摸板） */
    if (tp->send_events_mode != WOODLAND_TOUCHPAD_SEND_EVENTS_UNSET) {
        enum libinput_config_send_events_mode mode = LIBINPUT_CONFIG_SEND_EVENTS_ENABLED;
        switch (tp->send_events_mode) {
        case WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED:
            mode = LIBINPUT_CONFIG_SEND_EVENTS_DISABLED;
            break;
        case WOODLAND_TOUCHPAD_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE:
            mode = LIBINPUT_CONFIG_SEND_EVENTS_DISABLED_ON_EXTERNAL_MOUSE;
            break;
        default:
            break;
        }
        uint32_t modes = libinput_device_config_send_events_get_modes(dev);
        if (mode == LIBINPUT_CONFIG_SEND_EVENTS_ENABLED || (modes & mode) != 0) {
            libinput_device_config_send_events_set_mode(dev, mode);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': send events mode %d not supported", device->name,
                    (int)mode);
        }
    }
}

static void touchpad_apply(struct woodland_server *server, struct wlr_input_device *device,
                           struct libinput_device *dev)
{
    const struct woodland_config_touchpad *tp = &server->config->touchpad;

    libinput_device_config_tap_set_enabled(
        dev, tp->tap_to_click ? LIBINPUT_CONFIG_TAP_ENABLED : LIBINPUT_CONFIG_TAP_DISABLED);
    if (libinput_device_config_scroll_has_natural_scroll(dev)) {
        libinput_device_config_scroll_set_natural_scroll_enabled(dev, tp->natural_scroll);
    }
    if (libinput_device_config_accel_is_available(dev)) {
        bool flat = tp->accel_profile && strcmp(tp->accel_profile, "flat") == 0;
        uint32_t profiles = libinput_device_config_accel_get_profiles(dev);
        enum libinput_config_accel_profile want = flat ? LIBINPUT_CONFIG_ACCEL_PROFILE_FLAT
                                                       : LIBINPUT_CONFIG_ACCEL_PROFILE_ADAPTIVE;
        if (profiles & want) {
            libinput_device_config_accel_set_profile(dev, want);
        }
        libinput_device_config_accel_set_speed(dev, tp->accel_speed);
    }
    touchpad_apply_extended(device, dev, tp);
    wlr_log(WLR_DEBUG,
            "touchpad '%s': tap=%d natural=%d accel=%.2f/%s tap_map=%d drag=%d lock=%d "
            "dwt=%d click=%d cf_map=%d middle=%d left=%d scroll=%d/%d send=%d",
            device->name, tp->tap_to_click, tp->natural_scroll, tp->accel_speed,
            tp->accel_profile ? tp->accel_profile : "adaptive", (int)tp->tap_button_map,
            (int)tp->tap_and_drag, (int)tp->drag_lock, (int)tp->dwt, (int)tp->click_method,
            (int)tp->clickfinger_button_map, (int)tp->middle_emulation, (int)tp->left_handed,
            (int)tp->scroll_method, tp->scroll_button, (int)tp->send_events_mode);
}

static void touchpad_handle_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_touchpad *tp = wl_container_of(listener, tp, destroy);
    wl_list_remove(&tp->destroy.link);
    wl_list_remove(&tp->link);
    free(tp);
    (void)data;
}

void woodland_input_configure(struct woodland_server *server, struct wlr_input_device *device)
{
    if (!server || !server->config || !device || !wlr_input_device_is_libinput(device)) {
        return;
    }
    struct libinput_device *dev = wlr_libinput_get_device_handle(device);
    /* tap 手指数 > 0 即触摸板；鼠标 / 触摸屏为 0 */
    if (!dev || libinput_device_config_tap_get_finger_count(dev) <= 0) {
        return;
    }
    touchpad_apply(server, device, dev);

    struct woodland_touchpad *tp = calloc(1, sizeof(*tp));
    if (!tp) {
        return;
    }
    tp->device = device;
    woodland_listener_connect(&tp->destroy, &device->events.destroy, touchpad_handle_destroy,
                              "touchpad.destroy");
    wl_list_insert(&server->touchpads, &tp->link);
}

void woodland_input_reconfigure(struct woodland_server *server)
{
    if (!server || !server->config) {
        return;
    }
    struct woodland_touchpad *tp;
    wl_list_for_each(tp, &server->touchpads, link) {
        struct libinput_device *dev = wlr_libinput_get_device_handle(tp->device);
        if (dev) {
            touchpad_apply(server, tp->device, dev);
        }
    }
}
