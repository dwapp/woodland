// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_SERVER_H
#define WOODLAND_SERVER_H

#include <stdbool.h>

struct woodland_server;

bool woodland_server_init(struct woodland_server *server);
/*
 * 调试用：模拟一次 GPU reset（连发两次 renderer lost，验证合并），
 * 走与真实 lost 完全相同的 idle 恢复路径。仅 --debug-ctl 的
 * wctl gpu_reset 调用；返回是否已排上恢复。
 */
bool woodland_server_debug_renderer_lost(struct woodland_server *server);
bool woodland_server_start(struct woodland_server *server);
void woodland_server_run(struct woodland_server *server);
void woodland_server_finish(struct woodland_server *server);

#endif
