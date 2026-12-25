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

/*
 * 扩展项快照。只用值类型枚举（无指针），可以安全地拷贝保存；
 * woodpad_config_touchpad 里的 accel_profile 是字符串指针，重载后旧 config 会
 * 被销毁，所以不能把整个结构体拷进设备条目做快照。
 */
struct woodland_touchpad_ext {
    enum woodland_touchpad_tap_map tap_button_map;
    enum woodland_tri tap_and_drag;
    enum woodland_tri drag_lock;
    enum woodland_tri dwt;
    enum woodland_touchpad_click_method click_method;
    enum woodland_touchpad_clickfinger_map clickfinger_button_map;
    enum woodland_tri middle_emulation;
    enum woodland_tri left_handed;
    enum woodland_touchpad_scroll_method scroll_method;
    enum woodland_touchpad_send_events send_events_mode;
};

static void touchpad_ext_from_config(struct woodland_touchpad_ext *out,
                                    const struct woodland_config_touchpad *tp)
{
    out->tap_button_map = tp->tap_button_map;
    out->tap_and_drag = tp->tap_and_drag;
    out->drag_lock = tp->drag_lock;
    out->dwt = tp->dwt;
    out->click_method = tp->click_method;
    out->clickfinger_button_map = tp->clickfinger_button_map;
    out->middle_emulation = tp->middle_emulation;
    out->left_handed = tp->left_handed;
    out->scroll_method = tp->scroll_method;
    out->send_events_mode = tp->send_events_mode;
}

/*
 * 已接入触摸板的条目。
 *
 * applied 记住上一次真正写进 libinput 的扩展项：热重载时要靠它判断哪些项
 * 从“已配置”变成“未配置”，从而写回设备默认值。没有这份快照，删除一个
 * 键（如 send_events_mode = "disabled"）后重载只会跳过该项，libinput 设备
 * 依旧保留旧值，触控板就永远是死的。
 */
struct woodland_touchpad {
    struct wl_list link; // woodland_server.touchpads
    struct wlr_input_device *device;
    struct wl_listener destroy;
    struct woodland_touchpad_ext applied;
    bool has_applied;
};

/*
 * 重配时的三态决定：
 *   - 新配置写了 TRUE  → WRITE_ON
 *   - 新配置写了 FALSE → WRITE_OFF（不是“回落默认”！）
 *   - 新配置未写、旧值写过 → RESET_TO_DEFAULT
 *   - 两边都未写 → SKIP（从未配置过的项不碰设备）
 *
 * 这里必须把“是否写”与“写什么”拆成两个独立结果：之前用一个 bool 兼表
 * 两者，导致显式 false 落进了“恢复默认”分支——在默认开启 dwt 的设备上写
 * dwt = false，反而会把默认值（开启）重新写回去，用户的显式关闭被吃掉。
 */
enum touchpad_write_action woodland_touchpad_tri_action(enum woodland_tri cur,
                                                        enum woodland_tri old)
{
    switch (cur) {
    case WOODLAND_TRI_TRUE:
        return TOUCHPAD_WRITE_ON;
    case WOODLAND_TRI_FALSE:
        return TOUCHPAD_WRITE_OFF;
    case WOODLAND_TRI_UNSET:
        /* 从“写过”回到“没写”：回落默认。旧值本身是 UNSET 时什么都不做。 */
        return (old != WOODLAND_TRI_UNSET) ? TOUCHPAD_RESET_DEFAULT : TOUCHPAD_WRITE_SKIP;
    }
    return TOUCHPAD_WRITE_SKIP;
}

/*
 * 扩展项的应用。old 为 NULL（设备刚接入）时只写新配置里显式给出的项；
 * 非 NULL（热重载）时，从已配置变成未配置的项要写回 libinput 默认值。
 *
 * 每一项仍然先查设备能力，不支持就只记 DEBUG——写默认值也走同一道门，
 * 避免对一个不支持的设备硬写。
 */
static void touchpad_apply_extended(struct wlr_input_device *device, struct libinput_device *dev,
                                    const struct woodland_config_touchpad *tp,
                                    const struct woodland_touchpad_ext *old)
{
    /* tap 按钮映射（左/右/中 顺序） */
    if (tp->tap_button_map != WOODLAND_TOUCHPAD_TAP_MAP_UNSET) {
        enum libinput_config_tap_button_map map =
            tp->tap_button_map == WOODLAND_TOUCHPAD_TAP_MAP_LMR ? LIBINPUT_CONFIG_TAP_MAP_LMR
                                                                : LIBINPUT_CONFIG_TAP_MAP_LRM;
        libinput_device_config_tap_set_button_map(dev, map);
    } else if (old && old->tap_button_map != WOODLAND_TOUCHPAD_TAP_MAP_UNSET) {
        libinput_device_config_tap_set_button_map(
            dev, libinput_device_config_tap_get_default_button_map(dev));
    }

    /* tap-and-drag / drag-lock */
    switch (woodland_touchpad_tri_action(tp->tap_and_drag,
                                         old ? old->tap_and_drag : WOODLAND_TRI_UNSET)) {
    case TOUCHPAD_WRITE_ON:
        libinput_device_config_tap_set_drag_enabled(dev, LIBINPUT_CONFIG_DRAG_ENABLED);
        break;
    case TOUCHPAD_WRITE_OFF:
        libinput_device_config_tap_set_drag_enabled(dev, LIBINPUT_CONFIG_DRAG_DISABLED);
        break;
    case TOUCHPAD_RESET_DEFAULT:
        libinput_device_config_tap_set_drag_enabled(
            dev, libinput_device_config_tap_get_default_drag_enabled(dev));
        break;
    case TOUCHPAD_WRITE_SKIP:
        break;
    }
    switch (woodland_touchpad_tri_action(tp->drag_lock,
                                        old ? old->drag_lock : WOODLAND_TRI_UNSET)) {
    case TOUCHPAD_WRITE_ON:
        libinput_device_config_tap_set_drag_lock_enabled(dev, LIBINPUT_CONFIG_DRAG_LOCK_ENABLED);
        break;
    case TOUCHPAD_WRITE_OFF:
        libinput_device_config_tap_set_drag_lock_enabled(dev, LIBINPUT_CONFIG_DRAG_LOCK_DISABLED);
        break;
    case TOUCHPAD_RESET_DEFAULT:
        libinput_device_config_tap_set_drag_lock_enabled(
            dev, libinput_device_config_tap_get_default_drag_lock_enabled(dev));
        break;
    case TOUCHPAD_WRITE_SKIP:
        break;
    }

    /* disable-while-typing（打字时禁用触摸板） */
    switch (woodland_touchpad_tri_action(tp->dwt, old ? old->dwt : WOODLAND_TRI_UNSET)) {
    case TOUCHPAD_WRITE_ON:
        if (libinput_device_config_dwt_is_available(dev)) {
            libinput_device_config_dwt_set_enabled(dev, LIBINPUT_CONFIG_DWT_ENABLED);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': dwt not available", device->name);
        }
        break;
    case TOUCHPAD_WRITE_OFF:
        if (libinput_device_config_dwt_is_available(dev)) {
            libinput_device_config_dwt_set_enabled(dev, LIBINPUT_CONFIG_DWT_DISABLED);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': dwt not available", device->name);
        }
        break;
    case TOUCHPAD_RESET_DEFAULT:
        if (libinput_device_config_dwt_is_available(dev)) {
            libinput_device_config_dwt_set_enabled(
                dev, libinput_device_config_dwt_get_default_enabled(dev));
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': dwt not available", device->name);
        }
        break;
    case TOUCHPAD_WRITE_SKIP:
        break;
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
    } else if (old && old->click_method != WOODLAND_TOUCHPAD_CLICK_METHOD_UNSET) {
        libinput_device_config_click_set_method(
            dev, libinput_device_config_click_get_default_method(dev));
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
    } else if (old && old->clickfinger_button_map != WOODLAND_TOUCHPAD_CLICKFINGER_MAP_UNSET &&
               (libinput_device_config_click_get_methods(dev) &
                LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER) != 0) {
        libinput_device_config_click_set_clickfinger_button_map(
            dev, libinput_device_config_click_get_default_clickfinger_button_map(dev));
    }

    /* 中键模拟（左右键同按 = 中键） */
    switch (woodland_touchpad_tri_action(tp->middle_emulation,
                       old ? old->middle_emulation : WOODLAND_TRI_UNSET)) {
    case TOUCHPAD_WRITE_ON:
    case TOUCHPAD_WRITE_OFF: {
        if (libinput_device_config_middle_emulation_is_available(dev)) {
            libinput_device_config_middle_emulation_set_enabled(
                dev, (tp->middle_emulation == WOODLAND_TRI_TRUE)
                         ? LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED
                         : LIBINPUT_CONFIG_MIDDLE_EMULATION_DISABLED);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': middle emulation not available", device->name);
        }
        break;
    }
    case TOUCHPAD_RESET_DEFAULT:
        if (libinput_device_config_middle_emulation_is_available(dev)) {
            libinput_device_config_middle_emulation_set_enabled(
                dev, libinput_device_config_middle_emulation_get_default_enabled(dev));
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': middle emulation not available", device->name);
        }
        break;
    case TOUCHPAD_WRITE_SKIP:
        break;
    }

    /* 左手模式 */
    switch (woodland_touchpad_tri_action(tp->left_handed,
                                         old ? old->left_handed : WOODLAND_TRI_UNSET)) {
    case TOUCHPAD_WRITE_ON:
    case TOUCHPAD_WRITE_OFF: {
        if (libinput_device_config_left_handed_is_available(dev)) {
            libinput_device_config_left_handed_set(
                dev, (tp->left_handed == WOODLAND_TRI_TRUE) ? 1 : 0);
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': left-handed not available", device->name);
        }
        break;
    }
    case TOUCHPAD_RESET_DEFAULT:
        if (libinput_device_config_left_handed_is_available(dev)) {
            libinput_device_config_left_handed_set(
                dev, libinput_device_config_left_handed_get_default(dev));
        } else {
            wlr_log(WLR_DEBUG, "touchpad '%s': left-handed not available", device->name);
        }
        break;
    case TOUCHPAD_WRITE_SKIP:
        break;
    }

    /* 滚动方式 */
    if (tp->scroll_method != WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET) {
        enum libinput_config_scroll_method sm = LIBINPUT_CONFIG_SCROLL_NO_SCROLL;
        switch (tp->scroll_method) {
        case WOODLAND_TOUCHPAD_SCROLL_METHOD_2FG:
            sm = LIBINPUT_CONFIG_SCROLL_2FG;
            break;
        case WOODLAND_TOUCHPAD_SCROLL_METHOD_EDGE:
            sm = LIBINPUT_CONFIG_SCROLL_EDGE;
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
    } else if (old && old->scroll_method != WOODLAND_TOUCHPAD_SCROLL_METHOD_UNSET) {
        libinput_device_config_scroll_set_method(
            dev, libinput_device_config_scroll_get_default_method(dev));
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
    } else if (old && old->send_events_mode != WOODLAND_TOUCHPAD_SEND_EVENTS_UNSET) {
        /*
         * 删除 send_events_mode = "disabled" 后必须真的把设备放回默认模式，
         * 否则触控板永远收不到输入。
         */
        libinput_device_config_send_events_set_mode(
            dev, libinput_device_config_send_events_get_default_mode(dev));
        wlr_log(WLR_INFO, "touchpad '%s': send_events_mode cleared, restored device default",
                device->name);
    }
}

static void touchpad_apply(struct woodland_server *server, struct wlr_input_device *device,
                           struct libinput_device *dev,
                           const struct woodland_touchpad_ext *old)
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
    touchpad_apply_extended(device, dev, tp, old);
    wlr_log(WLR_DEBUG,
            "touchpad '%s': tap=%d natural=%d accel=%.2f/%s tap_map=%d drag=%d lock=%d "
            "dwt=%d click=%d cf_map=%d middle=%d left=%d scroll=%d send=%d",
            device->name, tp->tap_to_click, tp->natural_scroll, tp->accel_speed,
            tp->accel_profile ? tp->accel_profile : "adaptive", (int)tp->tap_button_map,
            (int)tp->tap_and_drag, (int)tp->drag_lock, (int)tp->dwt, (int)tp->click_method,
            (int)tp->clickfinger_button_map, (int)tp->middle_emulation, (int)tp->left_handed,
            (int)tp->scroll_method, (int)tp->send_events_mode);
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
    touchpad_apply(server, device, dev, NULL);

    struct woodland_touchpad *tp = calloc(1, sizeof(*tp));
    if (!tp) {
        return;
    }
    tp->device = device;
    touchpad_ext_from_config(&tp->applied, &server->config->touchpad);
    tp->has_applied = true;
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
        if (!dev) {
            continue;
        }
        /* 只有旧值才用于“从已配置回到未配置”的回落判定 */
        touchpad_apply(server, tp->device, dev, tp->has_applied ? &tp->applied : NULL);
        touchpad_ext_from_config(&tp->applied, &server->config->touchpad);
        tp->has_applied = true;
    }
}
