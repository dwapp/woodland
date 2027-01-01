// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PROTOCOL_TOPLEVEL_H
#define WOODLAND_PROTOCOL_TOPLEVEL_H

struct woodland_server;
struct woodland_view;
struct woodland_json;

/* ==================== treeland-foreign-toplevel-manager-v3 ==================== */

/*
 * 窗口状态位（struct woodland_toplevel_state）、state 数组编码与 handle
 * 属性差量是纯计算，住在 include/toplevel_diff.h（toplevel_diff_lib），
 * 这里只负责协议对象与状态同步。
 */

/** 本协议族的全局诊断（bind 数、跟踪的窗口数、最近一次请求怎么处置）。 */
void woodland_protocol_toplevel_status(struct woodland_server *server,
                                       struct woodland_json *out);

/**
 * 单个视图在本协议里的对外形态（identifier、几个客户端各拿一个 handle）。
 *
 * 协议族没建起来时写 {"tracked": false}，调用方不必自己判空。
 */
void woodland_protocol_toplevel_view_status(struct woodland_view *view,
                                            struct woodland_json *out);

#endif
