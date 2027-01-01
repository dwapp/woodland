// SPDX-License-Identifier: GPL-2.0-only
/*
 * XSETTINGS / Xft.dpi / RESOURCE_MANAGER 环境状态机。
 *
 * 向 X11 客户端发布缩放与光标参数（GTK / Chromium / Electron / Steam 等
 * 读 _XSETTINGS_SETTINGS 或 Xft.dpi），并记住自己写过的 Xft.dpi 以便关闭
 * xsettings 或 Xwayland 重启时恢复用户原值。xcb 连接复用 XWM 连接，另起
 * 短连接只用于 atom 解析与 RESOURCE_MANAGER 读取，避免读空 XWM 事件队列。
 */
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <xcb/xcb.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/util/log.h>
#include <wlr/xwayland.h>

#include "woodland.h"
#include "woodland_config.h"
#include "xwayland_scale.h"
#include "xwayland_internal.h"

/* 扩展 RESOURCE_MANAGER key：字体渲染 + cursor theme_core。与 Xft.dpi 分开
 * 记录"重启前原值"，因为它们的来源（config）变化频率和 dpi（随 scale 变）
 * 不同，没必要共用同一个 captured 标记。 */
#define WOODLAND_XRM_EXT_KEY_COUNT 8

struct woodland_xwl_xsettings {
    xcb_connection_t *conn;
    xcb_window_t window;
    xcb_atom_t selection_atom;
    xcb_atom_t settings_atom;
    xcb_atom_t manager_atom;
    uint32_t serial;
    struct woodland_xsettings_values last;
    int last_dpi;
    bool xrm_published;
    bool prev_dpi_captured;
    bool had_prev_dpi;
    char *prev_dpi_entry;
    bool ext_captured;
    bool had_prev_ext[WOODLAND_XRM_EXT_KEY_COUNT];
    char *prev_ext_entry[WOODLAND_XRM_EXT_KEY_COUNT];
    char last_ext_value[WOODLAND_XRM_EXT_KEY_COUNT][64];
};

/* RESOURCE_MANAGER 扩展 key 清单：Xft 字体渲染 + Xcursor.theme_core。
 * 与 woodland_xrm_merge_dpi 分开、各占一段 RESOURCE_MANAGER 更新逻辑，互不
 * 影响失败路径（DPI 合并失败不阻塞扩展 key 发布，反之亦然）。 */
static const char *const xrm_ext_keys[WOODLAND_XRM_EXT_KEY_COUNT] = {
    "Xft.antialias", "Xft.hinting", "Xft.hintstyle", "Xft.rgba", "Xft.lcdfilter",
    "Xcursor.theme", "Xcursor.size", "Xcursor.theme_core",
};


static bool xwl_resolve_xsettings_atoms(const char *display_name, xcb_atom_t *sel,
                                        xcb_atom_t *settings, xcb_atom_t *mgr) {
    *sel = XCB_ATOM_NONE;
    *settings = XCB_ATOM_NONE;
    *mgr = XCB_ATOM_NONE;
    if (!display_name) {
        return false;
    }
    /* 用独立短连接同步取 atom，避免在 XWM 连接上等 reply 时把事件读空 */
    xcb_connection_t *c = xcb_connect(display_name, NULL);
    if (!c || xcb_connection_has_error(c) != 0) {
        if (c) {
            xcb_disconnect(c);
        }
        return false;
    }
    static const char *const names[3] = {"_XSETTINGS_S0", "_XSETTINGS_SETTINGS", "MANAGER"};
    xcb_intern_atom_cookie_t cookies[3];
    for (int i = 0; i < 3; i++) {
        cookies[i] = xcb_intern_atom(c, 0, (uint16_t)strlen(names[i]), names[i]);
    }
    xcb_atom_t resolved[3] = {XCB_ATOM_NONE, XCB_ATOM_NONE, XCB_ATOM_NONE};
    for (int i = 0; i < 3; i++) {
        xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(c, cookies[i], NULL);
        if (reply) {
            resolved[i] = reply->atom;
            free(reply);
        }
    }
    xcb_disconnect(c);
    *sel = resolved[0];
    *settings = resolved[1];
    *mgr = resolved[2];
    return *sel != XCB_ATOM_NONE && *settings != XCB_ATOM_NONE && *mgr != XCB_ATOM_NONE;
}

enum xwl_xrm_read_status {
    XWL_XRM_READ_ABSENT = 0,
    XWL_XRM_READ_OK,
    XWL_XRM_READ_ERROR,
};

void xwl_free_xsettings(struct woodland_server *server) {
    if (!server || !server->xwl_xsettings) {
        return;
    }
    free(server->xwl_xsettings->prev_dpi_entry);
    for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
        free(server->xwl_xsettings->prev_ext_entry[i]);
    }
    free(server->xwl_xsettings);
    server->xwl_xsettings = NULL;
}

/* 用独立短连接读取现有 RESOURCE_MANAGER（避免在 XWM 连接上等 reply 读空事件） */
static enum xwl_xrm_read_status xwl_read_resource_manager(const char *display_name,
                                                          char **data_out,
                                                          size_t *len_out) {
    *data_out = NULL;
    *len_out = 0;
    if (!display_name) {
        return XWL_XRM_READ_ERROR;
    }
    xcb_connection_t *c = xcb_connect(display_name, NULL);
    if (!c || xcb_connection_has_error(c) != 0) {
        if (c) {
            xcb_disconnect(c);
        }
        return XWL_XRM_READ_ERROR;
    }
    enum xwl_xrm_read_status status = XWL_XRM_READ_ERROR;
    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(c));
    if (screens.rem != 0) {
        xcb_get_property_cookie_t cookie =
            xcb_get_property(c, 0, screens.data->root, XCB_ATOM_RESOURCE_MANAGER,
                             XCB_ATOM_STRING, 0, 16384);
        xcb_generic_error_t *err = NULL;
        xcb_get_property_reply_t *reply = xcb_get_property_reply(c, cookie, &err);
        if (err) {
            free(err);
            free(reply);
            status = XWL_XRM_READ_ERROR;
        } else if (!reply) {
            status = XWL_XRM_READ_ERROR;
        } else if (reply->type == XCB_ATOM_NONE) {
            status = XWL_XRM_READ_ABSENT;
        } else if (reply->type != XCB_ATOM_STRING || reply->format != 8 ||
                   reply->bytes_after > 0) {
            status = XWL_XRM_READ_ERROR;
        } else {
            int vlen = xcb_get_property_value_length(reply);
            if (vlen <= 0) {
                status = XWL_XRM_READ_ABSENT;
            } else {
                char *result = malloc((size_t)vlen + 1);
                if (result) {
                    memcpy(result, xcb_get_property_value(reply), (size_t)vlen);
                    result[vlen] = '\0';
                    *data_out = result;
                    *len_out = (size_t)vlen;
                    status = XWL_XRM_READ_OK;
                } else {
                    status = XWL_XRM_READ_ERROR;
                }
            }
        }
        if (reply && !err) {
            free(reply);
        }
    }
    xcb_disconnect(c);
    return status;
}

static void xwl_restore_resource_manager(struct woodland_server *server,
                                         struct woodland_xwl_xsettings *xs,
                                         xcb_connection_t *conn) {
    if (!xs->xrm_published || !server->xwayland || !server->xwayland->display_name) {
        return;
    }
    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(conn));
    if (screens.rem == 0) {
        return;
    }
    char *current = NULL;
    size_t current_len = 0;
    enum xwl_xrm_read_status status =
        xwl_read_resource_manager(server->xwayland->display_name, &current, &current_len);
    if (status != XWL_XRM_READ_OK) {
        free(current);
        return;
    }

    /* 第一步：恢复 Xft.dpi（原逻辑不变） */
    char *stage1 = current;
    size_t stage1_len = current_len;
    char *stage1_owned = NULL;
    {
        char cur_dpi[256];
        char expected[64];
        size_t cur_dpi_len = 0;
        int elen = snprintf(expected, sizeof(expected), "Xft.dpi:\t%d", xs->last_dpi);
        if (elen > 0 && (size_t)elen < sizeof(expected) &&
            woodland_xrm_extract_dpi(current, current_len, cur_dpi, sizeof(cur_dpi),
                                     &cur_dpi_len) &&
            strcmp(cur_dpi, expected) == 0) {
            const char *replacement = xs->had_prev_dpi ? xs->prev_dpi_entry : NULL;
            size_t repl_len = replacement ? strlen(replacement) : 0;
            size_t out_cap = current_len + repl_len + 16;
            char *restored = malloc(out_cap);
            if (restored) {
                size_t restored_len = 0;
                if (woodland_xrm_replace_dpi(current, current_len, replacement,
                                             restored, out_cap, &restored_len)) {
                    stage1_owned = restored;
                    stage1 = restored;
                    stage1_len = restored_len;
                } else {
                    free(restored);
                }
            }
        }
    }

    /* 第二步：恢复扩展 key（字体渲染 + Xcursor.theme_core），仅还原当前仍
     * 等于我们上次发布值的条目，避免覆盖用户在此期间手动改过的设置。 */
    const char *restore_keys[WOODLAND_XRM_EXT_KEY_COUNT];
    const char *restore_values[WOODLAND_XRM_EXT_KEY_COUNT];
    size_t restore_n = 0;
    for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
        char cur_buf[256];
        size_t cur_len = 0;
        char expected[300];
        int elen = snprintf(expected, sizeof(expected), "%s:\t%s", xrm_ext_keys[i],
                            xs->last_ext_value[i]);
        if (elen <= 0 || (size_t)elen >= sizeof(expected)) {
            continue;
        }
        if (!woodland_xrm_extract_key(stage1, stage1_len, xrm_ext_keys[i], cur_buf,
                                      sizeof(cur_buf), &cur_len) ||
            strcmp(cur_buf, expected) != 0) {
            /* 当前值已不是我们发布的那份（用户改过或还没发布过）：不动它。 */
            continue;
        }
        restore_keys[restore_n] = xrm_ext_keys[i];
        restore_values[restore_n] = xs->had_prev_ext[i] ? xs->prev_ext_entry[i] : NULL;
        restore_n++;
    }

    const char *final_data = NULL;
    size_t final_len = 0;
    char *restored = NULL;
    if (restore_n > 0) {
        /* 恢复值可能比发布值长（用户原条目），给足余量 */
        size_t out_cap = stage1_len + restore_n * 320 + 64;
        restored = malloc(out_cap);
        if (restored) {
            /* merge_keys 失败与"成功但结果为空"都返回 0：用哨兵区分 */
            restored[0] = '\x01';
            size_t n = woodland_xrm_merge_keys(stage1, stage1_len, restore_keys,
                                               restore_values, restore_n,
                                               restored, out_cap);
            if (n > 0 || restored[0] == '\0') {
                final_data = restored;
                final_len = n;
            } else {
                free(restored);
                restored = NULL;
            }
        }
    }
    if (!restored && stage1_owned) {
        /* 没有扩展 key 需要恢复（或合并失败），但 DPI 那步产生了新内容，仍要写回 */
        final_data = stage1_owned;
        final_len = stage1_len;
    }
    if (final_data) {
        if (final_len > 0) {
            xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screens.data->root,
                                XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 8,
                                (uint32_t)final_len, final_data);
        } else {
            xcb_delete_property(conn, screens.data->root, XCB_ATOM_RESOURCE_MANAGER);
        }
    }

    free(restored);
    free(stage1_owned);
    free(current);
}

void xwl_stop_xsettings(struct woodland_server *server, bool restore_xrm) {
    if (!server || !server->xwl_xsettings) {
        return;
    }
    struct woodland_xwl_xsettings *xs = server->xwl_xsettings;
    xcb_connection_t *conn = server->xwayland
        ? wlr_xwayland_get_xwm_connection(server->xwayland)
        : NULL;
    if (conn && conn == xs->conn && xcb_connection_has_error(conn) == 0) {
        if (restore_xrm) {
            xwl_restore_resource_manager(server, xs, conn);
        }
        /* 只销毁 Woodland 自己的 manager 窗口：仅当它仍是 owner 时 X11 会自动
         * 释放 _XSETTINGS_S0，不会误清已接管的后继管理器。 */
        if (xs->window != XCB_NONE) {
            xcb_destroy_window(conn, xs->window);
        }
        xcb_flush(conn);
    }
    xwl_free_xsettings(server);
}

bool xwl_user_event_handler(struct wlr_xwayland *xwayland,
                                   xcb_generic_event_t *event) {
    struct woodland_server *server = xwayland ? xwayland->data : NULL;
    if (!server || !server->xwl_xsettings || server->xwl_xsettings->window == XCB_NONE) {
        return false;
    }
    uint8_t type = event->response_type & 0x7f;
    xcb_window_t xsw = server->xwl_xsettings->window;
    if (type == XCB_CREATE_NOTIFY &&
        ((const xcb_create_notify_event_t *)event)->window == xsw) {
        return true;
    }
    if (type == XCB_DESTROY_NOTIFY &&
        ((const xcb_destroy_notify_event_t *)event)->window == xsw) {
        return true;
    }
    return false;
}

void xwl_publish_xsettings(struct woodland_server *server) {
    if (!server || !server->xwayland || !server->xwl_xsettings) {
        return;
    }
    if (server->config && !server->config->xwayland.xsettings) {
        return;
    }
    struct woodland_xwl_xsettings *xs = server->xwl_xsettings;
    xcb_connection_t *conn = wlr_xwayland_get_xwm_connection(server->xwayland);
    if (!conn || conn != xs->conn || xcb_connection_has_error(conn) != 0) {
        return;
    }

    double scale = server->xwl_map.scale > 1.0 ? server->xwl_map.scale : 1.0;
    const char *cursor_theme = NULL;
    int cursor_size = 24;
    if (server->xcursor_manager) {
        cursor_theme = server->xcursor_manager->name;
        if (server->xcursor_manager->size > 0) {
            cursor_size = (int)server->xcursor_manager->size;
        }
    } else if (server->config) {
        cursor_theme = server->config->cursor.theme;
        if (server->config->cursor.size > 0) {
            cursor_size = server->config->cursor.size;
        }
    }

    bool flushed_needed = false;
    if (xs->window != XCB_NONE && xs->settings_atom != XCB_ATOM_NONE) {
        struct woodland_xsettings_values values;
        woodland_xsettings_for(scale, cursor_theme, cursor_size, &values);
        if (xs->serial == 0 || memcmp(&values, &xs->last, sizeof(values)) != 0) {
            uint8_t buf[512];
            uint32_t next_serial = xs->serial + 1;
            size_t len = woodland_xsettings_encode(next_serial, &values, buf, sizeof(buf));
            if (len > 0) {
                xs->serial = next_serial;
                xs->last = values;
                xcb_change_property(conn, XCB_PROP_MODE_REPLACE, xs->window,
                                    xs->settings_atom, xs->settings_atom, 8,
                                    (uint32_t)len, buf);
                flushed_needed = true;
            }
        }
    }

    int dpi = (int)lround(96.0 * scale);
    if (dpi != xs->last_dpi) {
        xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(conn));
        if (screens.rem != 0) {
            char *existing = NULL;
            size_t existing_len = 0;
            enum xwl_xrm_read_status status =
                xwl_read_resource_manager(server->xwayland->display_name,
                                          &existing, &existing_len);
            if (status == XWL_XRM_READ_ERROR) {
                wlr_log(WLR_DEBUG,
                        "xwayland: failed or truncated RESOURCE_MANAGER read; skipping Xft.dpi update");
            } else {
                if (!xs->prev_dpi_captured) {
                    if (status == XWL_XRM_READ_OK) {
                        char prev_buf[256];
                        size_t prev_len = 0;
                        if (woodland_xrm_extract_dpi(existing, existing_len, prev_buf,
                                                     sizeof(prev_buf), &prev_len)) {
                            xs->prev_dpi_entry = strdup(prev_buf);
                            xs->had_prev_dpi = (xs->prev_dpi_entry != NULL);
                        }
                    }
                    xs->prev_dpi_captured = true;
                }
                size_t out_cap = existing_len + 64;
                char *merged = malloc(out_cap);
                if (merged) {
                    size_t n = woodland_xrm_merge_dpi(existing, existing_len, dpi,
                                                      merged, out_cap);
                    if (n > 0) {
                        xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screens.data->root,
                                            XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 8,
                                            (uint32_t)n, merged);
                        xs->last_dpi = dpi;
                        xs->xrm_published = true;
                        flushed_needed = true;
                    }
                    free(merged);
                }
            }
            free(existing);
        }
    }

    if (server->config) {
        const struct woodland_config *cfg = server->config;
        char ext_values[WOODLAND_XRM_EXT_KEY_COUNT][64];
        snprintf(ext_values[0], sizeof(ext_values[0]), "%s", cfg->appearance.antialias ? "1" : "0");
        snprintf(ext_values[1], sizeof(ext_values[1]), "%d", (int)cfg->appearance.hinting);
        snprintf(ext_values[2], sizeof(ext_values[2]), "%s", cfg->appearance.hintstyle ? cfg->appearance.hintstyle : "hintslight");
        snprintf(ext_values[3], sizeof(ext_values[3]), "%s", cfg->appearance.rgba ? cfg->appearance.rgba : "rgb");
        snprintf(ext_values[4], sizeof(ext_values[4]), "%s", cfg->appearance.lcdfilter ? cfg->appearance.lcdfilter : "lcddefault");
        snprintf(ext_values[5], sizeof(ext_values[5]), "%s", cursor_theme ? cursor_theme : "default");
        snprintf(ext_values[6], sizeof(ext_values[6]), "%d", cursor_size);
        snprintf(ext_values[7], sizeof(ext_values[7]), "%s", cfg->cursor.theme_core ? "true" : "false");

        bool changed = !xs->ext_captured;
        for (int i = 0; !changed && i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
            if (strcmp(ext_values[i], xs->last_ext_value[i]) != 0) {
                changed = true;
            }
        }

        if (changed) {
            xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(conn));
            if (screens.rem != 0) {
                char *existing = NULL;
                size_t existing_len = 0;
                enum xwl_xrm_read_status status =
                    xwl_read_resource_manager(server->xwayland->display_name,
                                              &existing, &existing_len);
                if (status != XWL_XRM_READ_ERROR) {
                    if (!xs->ext_captured) {
                        if (status == XWL_XRM_READ_OK) {
                            for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
                                char prev_buf[256];
                                size_t prev_len = 0;
                                if (woodland_xrm_extract_key(existing, existing_len,
                                                             xrm_ext_keys[i], prev_buf,
                                                             sizeof(prev_buf), &prev_len)) {
                                    xs->prev_ext_entry[i] = strdup(prev_buf);
                                    xs->had_prev_ext[i] = (xs->prev_ext_entry[i] != NULL);
                                }
                            }
                        }
                        xs->ext_captured = true;
                    }
                    size_t out_cap = existing_len + 512;
                    char *merged = malloc(out_cap);
                    if (merged) {
                        const char *values_ptr[WOODLAND_XRM_EXT_KEY_COUNT];
                        for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
                            values_ptr[i] = ext_values[i];
                        }
                        size_t n = woodland_xrm_merge_keys(existing, existing_len,
                                                           xrm_ext_keys, values_ptr,
                                                           WOODLAND_XRM_EXT_KEY_COUNT,
                                                           merged, out_cap);
                        if (n > 0) {
                            xcb_change_property(conn, XCB_PROP_MODE_REPLACE, screens.data->root,
                                                XCB_ATOM_RESOURCE_MANAGER, XCB_ATOM_STRING, 8,
                                                (uint32_t)n, merged);
                            for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
                                snprintf(xs->last_ext_value[i], sizeof(xs->last_ext_value[i]),
                                        "%s", ext_values[i]);
                            }
                            xs->xrm_published = true;
                            flushed_needed = true;
                        }
                        free(merged);
                    }
                }
                free(existing);
            }
        }
    }

    if (flushed_needed) {
        xcb_flush(conn);
    }
}

void xwl_start_xsettings(struct woodland_server *server) {
    if (!server || !server->xwayland) {
        return;
    }
    if (server->config && !server->config->xwayland.xsettings) {
        return;
    }
    xcb_connection_t *conn = wlr_xwayland_get_xwm_connection(server->xwayland);
    if (!conn || xcb_connection_has_error(conn) != 0) {
        return;
    }
    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(conn));
    if (screens.rem == 0) {
        return;
    }
    if (!server->xwl_xsettings) {
        server->xwl_xsettings = calloc(1, sizeof(*server->xwl_xsettings));
        if (!server->xwl_xsettings) {
            return;
        }
    } else {
        free(server->xwl_xsettings->prev_dpi_entry);
        for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
            free(server->xwl_xsettings->prev_ext_entry[i]);
        }
        memset(server->xwl_xsettings, 0, sizeof(*server->xwl_xsettings));
    }
    struct woodland_xwl_xsettings *xs = server->xwl_xsettings;
    xs->conn = conn;
    xs->window = XCB_NONE;

    xcb_atom_t sel = XCB_ATOM_NONE, settings = XCB_ATOM_NONE, mgr = XCB_ATOM_NONE;
    if (!xwl_resolve_xsettings_atoms(server->xwayland->display_name, &sel, &settings, &mgr)) {
        wlr_log(WLR_INFO, "xwayland: XSETTINGS atoms unavailable, falling back to RESOURCE_MANAGER");
        xwl_publish_xsettings(server);
        return;
    }

    xcb_window_t root = screens.data->root;
    xs->selection_atom = sel;
    xs->settings_atom = settings;
    xs->manager_atom = mgr;
    xs->window = xcb_generate_id(conn);
    uint32_t win_values[1] = {1};
    xcb_create_window(conn, 0, xs->window, root, -1, -1, 1, 1, 0,
                      XCB_WINDOW_CLASS_INPUT_ONLY, XCB_COPY_FROM_PARENT,
                      XCB_CW_OVERRIDE_REDIRECT, win_values);
    /* 先写属性再宣称 selection 所有权，收到 MANAGER 的客户端立即就能读到 */
    xwl_publish_xsettings(server);
    xcb_set_selection_owner(conn, xs->window, sel, XCB_CURRENT_TIME);

    xcb_client_message_event_t msg = {0};
    msg.response_type = XCB_CLIENT_MESSAGE;
    msg.format = 32;
    msg.window = root;
    msg.type = mgr;
    msg.data.data32[0] = XCB_CURRENT_TIME;
    msg.data.data32[1] = sel;
    msg.data.data32[2] = xs->window;
    xcb_send_event(conn, 0, root, XCB_EVENT_MASK_STRUCTURE_NOTIFY, (const char *)&msg);
    xcb_flush(conn);
}

/* 同步 XWM 连接变化：连接换了就重建 manager，否则只按当前缩放重发。 */
void xwl_xsettings_refresh(struct woodland_server *server) {
    if (!server || !server->xwayland) {
        return;
    }
    xcb_connection_t *conn = wlr_xwayland_get_xwm_connection(server->xwayland);
    if (!conn) {
        return;
    }
    if (!server->xwl_xsettings || server->xwl_xsettings->conn != conn) {
        xwl_start_xsettings(server);
    } else {
        xwl_publish_xsettings(server);
    }
}

/* new_surface 判据：manager 自己的 INPUT_ONLY 窗口不应被当成普通 X11 窗口。 */
bool xwl_xsettings_owns_window(const struct woodland_server *server, xcb_window_t window) {
    return server && server->xwl_xsettings &&
           server->xwl_xsettings->window != XCB_NONE &&
           window == server->xwl_xsettings->window;
}
