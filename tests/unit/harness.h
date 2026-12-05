// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_TEST_HARNESS_H
#define WOODLAND_TEST_HARNESS_H

#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "output.h"
#include "scene.h"
#include "woodland.h"
#include "workspace.h"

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

/* ---------------- 工作区组 ---------------- */

/*
 * 每输出一个工作区组之后，“活动工作区”不再是全局唯一的：切换、相邻、
 * 可见性都按组判定。只往 server->workspaces 塞扁平节点已经不够用了，
 * 手工造的 Workspace 必须挂进一个组，否则会被当成“不在屏上”。
 */

/* 没有输出时用的占位输出：可见性判定只看 group->output 是否非空。 */
static inline struct woodland_output *test_placeholder_output(void)
{
    static struct woodland_output output;
    return &output;
}

/*
 * 初始化一个测试用工作区组（调用方给栈上对象，避免单测在 LSan 下漏内存），
 * 绑定到 server 的第一个输出（没有输出就绑占位输出，让组内工作区算作
 * “在屏可见”）。scene 存在时顺带建组树。
 * server->active_group 为空时顺带占位，切工作区的入口都要求它非空。
 */
static inline void test_workspace_group_init(struct woodland_server *server,
                                             struct woodland_workspace_group *group)
{
    assert(server && group);
    memset(group, 0, sizeof(*group));
    group->server = server;
    wl_list_init(&group->workspaces);

    if (server->scene) {
        group->tree = wlr_scene_tree_create(&server->scene->tree);
        assert(group->tree);
        wlr_scene_node_set_enabled(&group->tree->node, true);
    }

    if (server->outputs.next && server->outputs.next != &server->outputs) {
        struct woodland_output *output =
            wl_container_of(server->outputs.next, output, link);
        group->output = output;
        group->wlr_output = output->wlr_output;
    } else {
        group->output = test_placeholder_output();
    }

    if (!server->active_group) {
        server->active_group = group;
    }
}

/* 把工作区纳入组；组里还没有活动工作区时顺带把它设为活动。 */
static inline void test_workspace_attach(struct woodland_workspace_group *group,
                                         struct woodland_workspace *workspace)
{
    assert(group && workspace);
    workspace->group = group;
    wl_list_insert(group->workspaces.prev, &workspace->group_link);
    if (!group->active) {
        group->active = workspace;
        group->server->active_workspace = workspace;
    }
}

/* 切换组内活动工作区（不碰场景节点，只改判定用的状态）。 */
static inline void test_workspace_set_active(struct woodland_workspace_group *group,
                                             struct woodland_workspace *workspace)
{
    assert(group && workspace && workspace->group == group);
    group->previous = group->active;
    group->active = workspace;
    if (group->server->active_group == group) {
        group->server->active_workspace = workspace;
    }
}

#endif /* WOODLAND_TEST_HARNESS_H */
