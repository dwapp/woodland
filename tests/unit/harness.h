// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_TEST_HARNESS_H
#define WOODLAND_TEST_HARNESS_H

#include <stdbool.h>

#include "woodland.h"

struct wlr_output;

/*
 * 单测公用的 headless 合成器骨架。
 *
 * 只搭"任何要真实 scene / 输出 / 光标才能跑"的最小环境：display、
 * headless backend、renderer、allocator、scene、output layout、一个输出、
 * cursor，以及 view/workspace 信号。UI 面板、视图状态机这类测试不再各自
 * 复制一份初始化顺序（顺序错了往往表现成偶发崩溃，而不是编译错误）。
 *
 * 需要工作区时由测试自己往 server->workspaces 里插；harness 不预设策略。
 * 返回值就是新加的输出。
 */
struct wlr_output *test_server_init(struct woodland_server *server, int width, int height);

/** 按与 test_server_init 相反的顺序拆掉（scene / output / cursor / display）。 */
void test_server_finish(struct woodland_server *server);

#endif /* WOODLAND_TEST_HARNESS_H */
