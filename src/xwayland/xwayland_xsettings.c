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
    char *last_ext_value[WOODLAND_XRM_EXT_KEY_COUNT];
};

/* RESOURCE_MANAGER 扩展 key 清单：Xft 字体渲染 + Xcursor.theme_core。
 * 与 woodland_xrm_merge_dpi 分开、各占一段 RESOURCE_MANAGER 更新逻辑，互不
 * 影响失败路径（DPI 合并失败不阻塞扩展 key 发布，反之亦然）。 */
static const char *const xrm_ext_keys[WOODLAND_XRM_EXT_KEY_COUNT] = {
    "Xft.antialias", "Xft.hinting", "Xft.hintstyle", "Xft.rgba", "Xft.lcdfilter",
    "Xcursor.theme", "Xcursor.size", "Xcursor.theme_core",
};

/* 拼出 "key:\tvalue" 形式的完整逻辑条目（无结尾换行），调用方 free。 */
static char *xwl_format_entry(const char *key, const char *value) {
    if (!key || !value) {
        return NULL;
    }
    size_t need = strlen(key) + 2 + strlen(value) + 1;
    char *buf = malloc(need);
    if (!buf) {
        return NULL;
    }
    snprintf(buf, need, "%s:\t%s", key, value);
    return buf;
}

/* 提取 key 当前完整条目（动态长度，调用方 free）；不存在或分配失败返回 NULL。 */
static char *xwl_extract_entry(const char *existing, size_t existing_len, const char *key) {
    size_t len = 0;
    woodland_xrm_extract_key(existing, existing_len, key, NULL, 0, &len);
    if (len == 0) {
        return NULL;
    }
    char *buf = malloc(len + 1);
    if (!buf) {
        return NULL;
    }
    if (!woodland_xrm_extract_key(existing, existing_len, key, buf, len + 1, &len)) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* 捕获用户原有条目到 *out（不存在时 *out=NULL 返回 true，分配失败返回 false）。 */
static bool xwl_capture_entry(const char *existing, size_t existing_len, const char *key,
                              char **out) {
    *out = NULL;
    size_t len = 0;
    woodland_xrm_extract_key(existing, existing_len, key, NULL, 0, &len);
    if (len == 0) {
        return true;
    }
    char *buf = malloc(len + 1);
    if (!buf) {
        return false;
    }
    if (!woodland_xrm_extract_key(existing, existing_len, key, buf, len + 1, &len)) {
        free(buf);
        return false;
    }
    *out = buf;
    return true;
}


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
        free(server->xwl_xsettings->last_ext_value[i]);
    }
    free(server->xwl_xsettings);
    server->xwl_xsettings = NULL;
}

/* 用独立短连接读取现有 RESOURCE_MANAGER（避免在 XWM 连接上等 reply 读空事件）。
 * 分块循环读完整个属性，避免超过单次 64KiB 读取上限后误判截断。 */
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
        uint32_t root = screens.data->root;
        char *buf = NULL;
        size_t len = 0;
        size_t cap = 0;
        uint32_t offset = 0;
        bool first = true;
        bool failed = false;
        for (;;) {
            xcb_get_property_cookie_t cookie =
                xcb_get_property(c, 0, root, XCB_ATOM_RESOURCE_MANAGER,
                                 XCB_ATOM_STRING, offset, 16384);
            xcb_generic_error_t *err = NULL;
            xcb_get_property_reply_t *reply = xcb_get_property_reply(c, cookie, &err);
            if (err) {
                free(err);
                free(reply);
                failed = true;
                break;
            }
            if (!reply) {
                failed = true;
                break;
            }
            if (first) {
                if (reply->type == XCB_ATOM_NONE) {
                    free(reply);
                    status = XWL_XRM_READ_ABSENT;
                    break;
                }
                if (reply->type != XCB_ATOM_STRING || reply->format != 8) {
                    free(reply);
                    failed = true;
                    break;
                }
                first = false;
            } else if (reply->type != XCB_ATOM_STRING || reply->format != 8) {
                free(reply);
                failed = true;
                break;
            }
            int vlen = xcb_get_property_value_length(reply);
            uint32_t after = reply->bytes_after;
            if (vlen > 0) {
                size_t need = len + (size_t)vlen + 1;
                if (need > cap) {
                    size_t want = cap ? cap * 2 : 256;
                    while (want < need) {
                        want *= 2;
                    }
                    char *grown = realloc(buf, want);
                    if (!grown) {
                        free(reply);
                        failed = true;
                        break;
                    }
                    buf = grown;
                    cap = want;
                }
                memcpy(buf + len, xcb_get_property_value(reply), (size_t)vlen);
                len += (size_t)vlen;
            }
            free(reply);
            if (after == 0) {
                break;
            }
            if (vlen <= 0) {
                failed = true;
                break;
            }
            offset += (uint32_t)(((size_t)vlen + 3) / 4);
        }
        if (failed || status == XWL_XRM_READ_ABSENT) {
            free(buf);
        } else if (len == 0) {
            free(buf);
            status = XWL_XRM_READ_ABSENT;
        } else {
            buf[len] = '\0';
            *data_out = buf;
            *len_out = len;
            status = XWL_XRM_READ_OK;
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
     * 等于我们上次发布值的条目，避免覆盖用户在此期间手动改过的设置。
     * 恢复的是捕获到的完整原始条目（可含续行），用 merge_entries 原样写回。 */
    const char *restore_keys[WOODLAND_XRM_EXT_KEY_COUNT];
    const char *restore_entries[WOODLAND_XRM_EXT_KEY_COUNT];
    size_t restore_n = 0;
    for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
        if (!xs->last_ext_value[i]) {
            continue;
        }
        char *expected = xwl_format_entry(xrm_ext_keys[i], xs->last_ext_value[i]);
        if (!expected) {
            continue;
        }
        char *cur = xwl_extract_entry(stage1, stage1_len, xrm_ext_keys[i]);
        bool match = cur && strcmp(cur, expected) == 0;
        free(cur);
        free(expected);
        if (!match) {
            /* 当前值已不是我们发布的那份（用户改过或还没发布过）：不动它。 */
            continue;
        }
        restore_keys[restore_n] = xrm_ext_keys[i];
        restore_entries[restore_n] = xs->had_prev_ext[i] ? xs->prev_ext_entry[i] : NULL;
        restore_n++;
    }

    const char *final_data = NULL;
    size_t final_len = 0;
    char *restored = NULL;
    if (restore_n > 0) {
        /* 恢复条目按实际长度计入容量，用户原条目可能远长于发布值 */
        size_t out_cap = stage1_len + 64;
        for (size_t i = 0; i < restore_n; i++) {
            if (restore_entries[i]) {
                out_cap += strlen(restore_entries[i]) + 2;
            }
        }
        restored = malloc(out_cap);
        if (restored) {
            /* merge_entries 失败与"成功但结果为空"都返回 0：用哨兵区分 */
            restored[0] = '\x01';
            size_t n = woodland_xrm_merge_entries(stage1, stage1_len, restore_keys,
                                                  restore_entries, restore_n,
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
    bool dpi_changed = (dpi != xs->last_dpi);

    const struct woodland_config *cfg = server->config;
    char *ext_values[WOODLAND_XRM_EXT_KEY_COUNT] = {0};
    bool ext_ready = false;
    if (cfg) {
        char num_buf[32];
        ext_values[0] = strdup(cfg->appearance.antialias ? "1" : "0");
        snprintf(num_buf, sizeof(num_buf), "%d", (int)cfg->appearance.hinting);
        ext_values[1] = strdup(num_buf);
        ext_values[2] = strdup(cfg->appearance.hintstyle ? cfg->appearance.hintstyle
                                                         : "hintslight");
        ext_values[3] = strdup(cfg->appearance.rgba ? cfg->appearance.rgba : "rgb");
        ext_values[4] = strdup(cfg->appearance.lcdfilter ? cfg->appearance.lcdfilter
                                                         : "lcddefault");
        ext_values[5] = strdup(cursor_theme ? cursor_theme : "default");
        snprintf(num_buf, sizeof(num_buf), "%d", cursor_size);
        ext_values[6] = strdup(num_buf);
        ext_values[7] = strdup(cfg->cursor.theme_core ? "true" : "false");
        ext_ready = true;
        for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
            if (!ext_values[i]) {
                ext_ready = false;
            }
        }
    }

    /* 一次 read-modify-write 同时落 DPI 与扩展 key：单独读两次会让后一次读到
     * 前一次尚未 flush 的旧快照，覆盖掉刚写入的 Xft.dpi。后续刷新只更新配置
     * 发生变化的 key，不覆盖用户手动改过的其它条目。 */
    const char *update_keys[1 + WOODLAND_XRM_EXT_KEY_COUNT];
    const char *update_values[1 + WOODLAND_XRM_EXT_KEY_COUNT];
    bool ext_write[WOODLAND_XRM_EXT_KEY_COUNT] = {0};
    size_t update_n = 0;
    char dpi_buf[32];
    if (dpi_changed) {
        snprintf(dpi_buf, sizeof(dpi_buf), "%d", dpi);
        update_keys[update_n] = "Xft.dpi";
        update_values[update_n] = dpi_buf;
        update_n++;
    }
    if (ext_ready) {
        for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
            if (!xs->ext_captured || !xs->last_ext_value[i] ||
                strcmp(ext_values[i], xs->last_ext_value[i]) != 0) {
                ext_write[i] = true;
                update_keys[update_n] = xrm_ext_keys[i];
                update_values[update_n] = ext_values[i];
                update_n++;
            }
        }
    }

    if (update_n > 0) {
        xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(conn));
        if (screens.rem != 0) {
            char *existing = NULL;
            size_t existing_len = 0;
            enum xwl_xrm_read_status status =
                xwl_read_resource_manager(server->xwayland->display_name,
                                          &existing, &existing_len);
            if (status == XWL_XRM_READ_ERROR) {
                wlr_log(WLR_DEBUG,
                        "xwayland: failed to read RESOURCE_MANAGER; skipping update");
            } else {
                bool capture_ok = true;
                if (!xs->prev_dpi_captured) {
                    char *prev = NULL;
                    capture_ok = xwl_capture_entry(existing, existing_len, "Xft.dpi", &prev);
                    if (capture_ok) {
                        xs->prev_dpi_entry = prev;
                        xs->had_prev_dpi = (prev != NULL);
                        xs->prev_dpi_captured = true;
                    }
                }
                if (capture_ok && !xs->ext_captured && ext_ready) {
                    for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
                        char *entry = NULL;
                        if (!xwl_capture_entry(existing, existing_len, xrm_ext_keys[i],
                                               &entry)) {
                            capture_ok = false;
                            break;
                        }
                        xs->prev_ext_entry[i] = entry;
                        xs->had_prev_ext[i] = (entry != NULL);
                    }
                    if (capture_ok) {
                        xs->ext_captured = true;
                    } else {
                        for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
                            free(xs->prev_ext_entry[i]);
                            xs->prev_ext_entry[i] = NULL;
                            xs->had_prev_ext[i] = false;
                        }
                    }
                }
                if (capture_ok) {
                    size_t out_cap = existing_len + 64;
                    for (size_t i = 0; i < update_n; i++) {
                        out_cap += strlen(update_keys[i]) + strlen(update_values[i]) + 4;
                    }
                    char *merged = malloc(out_cap);
                    if (merged) {
                        size_t n = woodland_xrm_merge_keys(existing, existing_len,
                                                           update_keys, update_values,
                                                           update_n, merged, out_cap);
                        if (n > 0) {
                            xcb_change_property(conn, XCB_PROP_MODE_REPLACE,
                                                screens.data->root,
                                                XCB_ATOM_RESOURCE_MANAGER,
                                                XCB_ATOM_STRING, 8, (uint32_t)n, merged);
                            if (dpi_changed) {
                                xs->last_dpi = dpi;
                            }
                            for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
                                if (!ext_write[i]) {
                                    continue;
                                }
                                char *copy = strdup(ext_values[i]);
                                if (copy) {
                                    free(xs->last_ext_value[i]);
                                    xs->last_ext_value[i] = copy;
                                }
                            }
                            xs->xrm_published = true;
                            flushed_needed = true;
                        } else {
                            wlr_log(WLR_ERROR,
                                    "xwayland: failed to merge RESOURCE_MANAGER keys");
                        }
                        free(merged);
                    }
                }
            }
            free(existing);
        }
    }

    for (int i = 0; i < WOODLAND_XRM_EXT_KEY_COUNT; i++) {
        free(ext_values[i]);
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
            free(server->xwl_xsettings->last_ext_value[i]);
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
