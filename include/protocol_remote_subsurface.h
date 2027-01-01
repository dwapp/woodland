// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_PROTOCOL_REMOTE_SUBSURFACE_H
#define WOODLAND_PROTOCOL_REMOTE_SUBSURFACE_H

#include "util/surface.h"

struct woodland_server;
struct woodland_json;

/* ==================== treeland-remote-subsurface-v1 ==================== */
/*
 * 父链的登记与回溯（woodland_remote_subsurface_set_parent / _parent /
 * woodland_surface_get_root_surface）属于纯 surface 查询，声明在
 * util/surface.h，本头已 include，协议层照旧可以直接调。
 */

/** 全局诊断（bind 数、导出数、关联数、拒绝与重排计数）写进 get_tree。 */
void woodland_protocol_remote_subsurface_status(struct woodland_server *server,
                                                struct woodland_json *out);

#endif
