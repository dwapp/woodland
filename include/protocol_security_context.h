// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PROTOCOL_SECURITY_CONTEXT_H
#define WOODLAND_PROTOCOL_SECURITY_CONTEXT_H

#include <stdbool.h>

struct woodland_server;
struct woodland_view;
struct woodland_json;
struct wl_client;
struct wlr_security_context_v1_state;

/* ==================== wp-security-context-v1 ==================== */

/**
 * 纯函数：协议接口是否允许沙箱客户端访问（白名单机制，对齐 labwc）。
 */
bool woodland_security_context_is_allowed(const char *interface_name);

/**
 * 纯函数：协议接口是否属于特权协议（黑名单，用于诊断和安全断言）。
 */
bool woodland_security_context_is_privileged(const char *interface_name);

/**
 * 查询指定客户端的 security context 状态（未关联或未沙箱化返回 NULL）。
 */
const struct wlr_security_context_v1_state *
woodland_protocol_client_security_context(struct woodland_server *server,
                                          const struct wl_client *client);

/**
 * 查询指定视图所属客户端的 security context 状态。
 */
const struct wlr_security_context_v1_state *
woodland_protocol_view_security_context(struct woodland_server *server,
                                        const struct woodland_view *view);

/**
 * security context 协议状态与诊断信息，供 wctl get_tree 使用。
 */
void woodland_protocol_security_context_status(struct woodland_server *server,
                                               struct woodland_json *out);

#endif
