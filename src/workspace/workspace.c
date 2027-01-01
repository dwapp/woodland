// SPDX-License-Identifier: GPL-2.0-only
#include "util/listener.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wlr/types/wlr_ext_workspace_v1.h>
#include "scene.h"
#include <wlr/util/log.h>

#include "focus.h"
#include "layer.h"
#include "layout.h"
#include "output.h"
#include "trace.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"
#include "workspace.h"

#define EXT_WORKSPACE_VERSION 1

/* ==================== 组与工作区的创建/销毁 ==================== */

static void ensure_workspace_root(struct woodland_server *server)
{
    if (server->workspace_root || !server->scene) {
        return;
    }
    server->workspace_root = wlr_scene_tree_create(&server->scene->tree);
}

static size_t configured_workspace_count(const struct woodland_server *server)
{
    if (!server || !server->config) {
        return WOODLAND_WORKSPACE_COUNT_DEFAULT;
    }
    /*
     * 与配置加载同一套上下限：1..WOODLAND_WORKSPACE_COUNT_MAX。配置层已经夹过
     * 一次，这里再夹是因为 config 也可能被代码直接赋值（单测、将来的 IPC）。
     */
    uint32_t count = server->config->general.workspace_count;
    if (count < 1) {
        return 1;
    }
    if (count > WOODLAND_WORKSPACE_COUNT_MAX) {
        return WOODLAND_WORKSPACE_COUNT_MAX;
    }
    return (size_t)count;
}

static struct woodland_workspace *workspace_create(
        struct woodland_workspace_group *group, size_t index)
{
    struct woodland_server *server = group->server;
    struct woodland_workspace *ws = calloc(1, sizeof(*ws));
    if (!ws) {
        return NULL;
    }
    ws->server = server;
    ws->group = group;

    char name[16];
    snprintf(name, sizeof(name), "%zu", index + 1);
    ws->name = strdup(name);
    if (!ws->name) {
        free(ws);
        return NULL;
    }

    snprintf(ws->id, sizeof(ws->id), "ws-%u-%u", group->serial,
             ++group->next_workspace_serial);

    ws->tree = wlr_scene_tree_create(group->tree);
    if (!ws->tree) {
        free(ws->name);
        free(ws);
        return NULL;
    }
    /* 仅组内第一个工作区初始可见；组未绑定输出时父树本身是禁用的。 */
    wlr_scene_node_set_enabled(&ws->tree->node, index == 0);

    if (server->ext_workspace_manager) {
        ws->ext_workspace = wlr_ext_workspace_handle_v1_create(
            server->ext_workspace_manager, ws->id,
            EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE);
        if (!ws->ext_workspace) {
            wlr_log(WLR_ERROR, "failed to create ext-workspace handle for %s", ws->id);
            wlr_scene_node_destroy(&ws->tree->node);
            free(ws->name);
            free(ws);
            return NULL;
        }
        ws->ext_workspace->data = ws;
        if (group->ext_group) {
            wlr_ext_workspace_handle_v1_set_group(ws->ext_workspace, group->ext_group);
        }
        wlr_ext_workspace_handle_v1_set_name(ws->ext_workspace, ws->name);
        wlr_ext_workspace_handle_v1_set_active(ws->ext_workspace, index == 0);
    }

    wl_list_insert(group->workspaces.prev, &ws->group_link);
    wl_list_insert(server->workspaces.prev, &ws->link);
    /*
     * 每工作区一个布局实例。初始模式取配置默认值（默认 stacking = 不排几何，
     * 所以引入布局层不改变任何已有行为）。这里直接设 ops 而不是走
     * woodland_layout_set_mode()：那时还没有成员、也没有输出可排。
     */
    woodland_layout_init(&ws->layout, ws);
    if (server->config &&
        server->config->general.default_layout < (uint32_t)WOODLAND_LAYOUT_MODE_COUNT) {
        ws->layout.ops = woodland_layout_ops_for(
            (enum woodland_layout_mode)server->config->general.default_layout);
    }
    if (index == 0) {
        group->active = ws;
    }
    return ws;
}

static struct woodland_workspace_group *workspace_group_create(
        struct woodland_server *server)
{
    struct woodland_workspace_group *group = calloc(1, sizeof(*group));
    if (!group) {
        return NULL;
    }
    group->server = server;
    group->serial = ++server->workspace_group_serial;
    wl_list_init(&group->workspaces);

    ensure_workspace_root(server);
    if (!server->workspace_root) {
        free(group);
        return NULL;
    }
    group->tree = wlr_scene_tree_create(server->workspace_root);
    if (!group->tree) {
        free(group);
        return NULL;
    }
    wlr_scene_node_set_enabled(&group->tree->node, false);

    if (server->ext_workspace_manager) {
        group->ext_group = wlr_ext_workspace_group_handle_v1_create(
            server->ext_workspace_manager, 0);
        if (!group->ext_group) {
            wlr_log(WLR_ERROR, "failed to create ext-workspace group");
            wlr_scene_node_destroy(&group->tree->node);
            free(group);
            return NULL;
        }
    }

    size_t count = configured_workspace_count(server);
    for (size_t i = 0; i < count; i++) {
        if (!workspace_create(group, i)) {
            /* workspace_create 已经清掉自己创建到一半的资源；这里回收组。 */
            struct woodland_workspace *ws, *tmp;
            wl_list_for_each_safe(ws, tmp, &group->workspaces, group_link) {
                wl_list_remove(&ws->group_link);
                wl_list_remove(&ws->link);
                woodland_layout_finish(&ws->layout);
                if (ws->ext_workspace) {
                    wlr_ext_workspace_handle_v1_destroy(ws->ext_workspace);
                }
                wlr_scene_node_destroy(&ws->tree->node);
                free(ws->name);
                free(ws);
            }
            if (group->ext_group) {
                wlr_ext_workspace_group_handle_v1_destroy(group->ext_group);
            }
            wlr_scene_node_destroy(&group->tree->node);
            free(group);
            return NULL;
        }
    }

    wl_list_insert(server->workspace_groups.prev, &group->link);
    return group;
}

static void workspace_group_destroy(struct woodland_workspace_group *group)
{
    if (!group) {
        return;
    }
    struct woodland_workspace *ws, *tmp;
    wl_list_for_each_safe(ws, tmp, &group->workspaces, group_link) {
        wl_list_remove(&ws->group_link);
        wl_list_remove(&ws->link);
        woodland_layout_finish(&ws->layout);
        if (ws->ext_workspace) {
            wlr_ext_workspace_handle_v1_destroy(ws->ext_workspace);
        }
        if (ws->tree) {
            wlr_scene_node_destroy(&ws->tree->node);
        }
        free(ws->name);
        free(ws);
    }
    if (group->tree) {
        wlr_scene_node_destroy(&group->tree->node);
    }
    if (group->ext_group) {
        wlr_ext_workspace_group_handle_v1_destroy(group->ext_group);
    }
    wl_list_remove(&group->link);
    free(group->output_name);
    free(group);
}

/* ==================== 输出绑定 ==================== */

static bool output_is_live(struct woodland_server *server,
                           struct woodland_output *output)
{
    if (!server || !output || !server->outputs.next) {
        return false;
    }
    /* 被 --off 禁用的输出仍在链表里，但不能承载可见的工作区组。 */
    if (output->wlr_output && !output->wlr_output->enabled) {
        return false;
    }
    struct woodland_output *it;
    wl_list_for_each(it, &server->outputs, link) {
        if (it == output) {
            return true;
        }
    }
    return false;
}

static void workspace_group_bind(struct woodland_workspace_group *group,
                                 struct woodland_output *output)
{
    if (!group || !output || !output->wlr_output || !output->wlr_output->enabled) {
        return;
    }
    if (group->output == output) {
        return;
    }
    if (group->output) {
        /* 重新绑定前先解除旧输出关系。 */
        if (group->ext_group && group->wlr_output) {
            wlr_ext_workspace_group_handle_v1_output_leave(group->ext_group,
                                                           group->wlr_output);
        }
    }
    group->output = output;
    group->wlr_output = output->wlr_output;
    free(group->output_name);
    group->output_name = strdup(output->wlr_output->name);
    if (group->ext_group) {
        wlr_ext_workspace_group_handle_v1_output_enter(group->ext_group,
                                                       output->wlr_output);
    }
    if (group->tree) {
        wlr_scene_node_set_enabled(&group->tree->node, true);
    }
    /* 可用区属于新输出：尺寸/分辨率/位置都可能不同，不能沿用旧坐标。 */
    struct woodland_workspace *workspace;
    wl_list_for_each(workspace, &group->workspaces, group_link) {
        woodland_workspace_layout_arrange(workspace);
    }
    wlr_log(WLR_INFO, "workspace group %u bound to output %s", group->serial,
            output->wlr_output->name);
}

static void workspace_group_unbind(struct woodland_workspace_group *group)
{
    if (!group || !group->output) {
        return;
    }
    if (group->ext_group && group->wlr_output) {
        wlr_ext_workspace_group_handle_v1_output_leave(group->ext_group,
                                                       group->wlr_output);
    }
    if (group->tree) {
        wlr_scene_node_set_enabled(&group->tree->node, false);
    }
    wlr_log(WLR_INFO, "workspace group %u detached from output %s", group->serial,
            group->output_name ? group->output_name : "-");
    group->output = NULL;
    group->wlr_output = NULL;
}

struct woodland_workspace_group *woodland_workspace_group_for_output(
        struct woodland_server *server, struct woodland_output *output)
{
    if (!server || !output || !server->workspace_groups.next) {
        return NULL;
    }
    struct woodland_workspace_group *group;
    wl_list_for_each(group, &server->workspace_groups, link) {
        if (group->output == output) {
            return group;
        }
    }
    return NULL;
}

struct woodland_workspace_group *woodland_workspace_active_group(
        struct woodland_server *server)
{
    return server ? server->active_group : NULL;
}

struct woodland_workspace *woodland_workspace_active_for_output(
        struct woodland_server *server, struct woodland_output *output)
{
    struct woodland_workspace_group *group =
        woodland_workspace_group_for_output(server, output);
    if (group && group->active) {
        return group->active;
    }
    return server ? server->active_workspace : NULL;
}

void woodland_workspace_set_focus_output(struct woodland_server *server,
                                         struct woodland_output *output)
{
    if (!server || !output) {
        return;
    }
    struct woodland_workspace_group *group =
        woodland_workspace_group_for_output(server, output);
    if (!group) {
        return;
    }
    server->active_group = group;
    server->active_workspace = group->active;
}

bool woodland_workspace_is_active(const struct woodland_workspace *workspace)
{
    if (!workspace) {
        return false;
    }
    struct woodland_workspace_group *group = workspace->group;
    if (!group) {
        /*
         * 没有组归属：只可能是单测里手工构造的对象，或组销毁过程中的过渡态。
         * 退回旧的“全局活动工作区”判定，避免这类对象在所有可见性判断里
         * 一律被当成不可见（焦点、layer 遮挡、SSD 命中测试共用这条判定）。
         */
        return workspace->server && workspace->server->active_workspace == workspace;
    }
    /* 组已脱离输出（显示器被拔掉）时它上面的一切都不可见，也不能接焦点。 */
    return group->active == workspace && group->output != NULL;
}

void woodland_workspace_sync_outputs(struct woodland_server *server)
{
    if (!server || !server->workspace_groups.next) {
        return;
    }

    bool binding_changed = false;
    struct woodland_workspace_group *group, *tmp;
    wl_list_for_each_safe(group, tmp, &server->workspace_groups, link) {
        if (group->output && !output_is_live(server, group->output)) {
            workspace_group_unbind(group);
            binding_changed = true;
        }
    }

    if (server->outputs.next) {
        struct woodland_output *output;
        wl_list_for_each(output, &server->outputs, link) {
            if (!output->wlr_output || !output->wlr_output->enabled) {
                continue;
            }
            if (woodland_workspace_group_for_output(server, output)) {
                continue;
            }
            struct woodland_workspace_group *free_group = NULL;
            wl_list_for_each(group, &server->workspace_groups, link) {
                if (!group->output) {
                    free_group = group;
                    break;
                }
            }
            if (!free_group) {
                free_group = workspace_group_create(server);
            }
            if (free_group) {
                workspace_group_bind(free_group, output);
                binding_changed = true;
            }
        }
    }

    /*
     * active_group 优先落在有绑定输出的组上，避免指向一个被禁用/拔掉输出
     * 的隐藏组（那时 active_workspace 指向的树显示不出来，且没有 visible
     * 的窗口可聚焦）。所有输出都不可用时才退回第一组。
     */
    if (!server->active_group || !server->active_group->output) {
        struct woodland_workspace_group *bound = NULL;
        wl_list_for_each(group, &server->workspace_groups, link) {
            if (group->output) {
                bound = group;
                break;
            }
        }
        if (bound) {
            server->active_group = bound;
        } else if (!server->active_group) {
            struct woodland_workspace_group *first = NULL;
            server->active_group = wl_container_of(server->workspace_groups.next,
                                                   first, link);
        }
    }
    server->active_workspace = server->active_group ? server->active_group->active : NULL;
    if (binding_changed) {
        woodland_shell_sync_suspended(server);
    }
}

/* ==================== 初始化/释放 ==================== */

static void handle_output_added(struct wl_listener *listener, void *data)
{
    struct woodland_server *server =
        wl_container_of(listener, server, workspace_output_added);
    woodland_workspace_sync_outputs(server);
    (void)data;
}

static void handle_output_removed(struct wl_listener *listener, void *data)
{
    struct woodland_server *server =
        wl_container_of(listener, server, workspace_output_removed);
    woodland_workspace_sync_outputs(server);
    (void)data;
}

static void handle_output_enabled_changed(struct wl_listener *listener, void *data)
{
    struct woodland_server *server =
        wl_container_of(listener, server, workspace_output_enabled_changed);
    woodland_workspace_sync_outputs(server);
    (void)data;
}

static void handle_ext_workspace_commit(struct wl_listener *listener, void *data)
{
    struct woodland_server *server =
        wl_container_of(listener, server, ext_workspace_commit);
    struct wlr_ext_workspace_v1_commit_event *event = data;

    struct wlr_ext_workspace_v1_request *req;
    wl_list_for_each(req, event->requests, link) {
        if (req->type == WLR_EXT_WORKSPACE_V1_REQUEST_ACTIVATE &&
            req->activate.workspace != NULL) {
            struct woodland_workspace *ws = req->activate.workspace->data;
            woodland_workspace_switch(server, ws);
            wlr_log(WLR_INFO, "activating workspace %s", ws->name);
        }
    }
}

bool woodland_workspace_init(struct woodland_server *server)
{
    if (!server) {
        return false;
    }
    wl_list_init(&server->workspace_groups);
    wl_list_init(&server->workspaces);
    server->workspace_group_serial = 0;

    /* 信号可能已由 output_init / server init 初始化；单测里也可能没初始化。 */
    if (!server->workspace_changed.listener_list.next) {
        wl_signal_init(&server->workspace_changed);
    }
    if (!server->output_added.listener_list.next) {
        wl_signal_init(&server->output_added);
    }
    if (!server->output_removed.listener_list.next) {
        wl_signal_init(&server->output_removed);
    }
    if (!server->output_enabled_changed.listener_list.next) {
        wl_signal_init(&server->output_enabled_changed);
    }

    server->ext_workspace_manager =
        wlr_ext_workspace_manager_v1_create(server->display, EXT_WORKSPACE_VERSION);
    if (!server->ext_workspace_manager) {
        wlr_log(WLR_ERROR, "failed to create ext-workspace manager");
        return false;
    }

    struct woodland_workspace_group *group = workspace_group_create(server);
    if (!group) {
        woodland_workspace_finish(server);
        return false;
    }
    server->active_group = group;
    server->active_workspace = group->active;

    woodland_listener_connect(&server->ext_workspace_commit,
                          &server->ext_workspace_manager->events.commit,
                          handle_ext_workspace_commit, "workspace.commit");
    woodland_listener_connect(&server->workspace_output_added,
                          &server->output_added, handle_output_added,
                          "workspace.output_added");
    woodland_listener_connect(&server->workspace_output_removed,
                          &server->output_removed, handle_output_removed,
                          "workspace.output_removed");
    woodland_listener_connect(&server->workspace_output_enabled_changed,
                          &server->output_enabled_changed, handle_output_enabled_changed,
                          "workspace.output_enabled_changed");

    woodland_workspace_sync_outputs(server);
    return true;
}

void woodland_workspace_finish(struct woodland_server *server)
{
    if (!server) {
        return;
    }
    /*
     * server_finish 会在 init 的任何阶段失败后调用，包括 workspace_init 之前
     * （场景守卫、backend、renderer 等早期失败）。那时这条链表还是零初始化的，
     * wl_list_for_each_safe 会解引用 NULL。server_create 已经 init 过一次，
     * 这里再兜底是给绕过 server_create 的单测/嵌用方用的。
     */
    if (!server->workspace_groups.next) {
        wl_list_init(&server->workspace_groups);
    }
    if (server->ext_workspace_manager &&
        server->ext_workspace_commit.link.next && server->ext_workspace_commit.link.prev) {
        wl_list_remove(&server->ext_workspace_commit.link);
    }
    if (server->workspace_output_added.link.next &&
        server->workspace_output_added.link.prev) {
        wl_list_remove(&server->workspace_output_added.link);
    }
    if (server->workspace_output_removed.link.next &&
        server->workspace_output_removed.link.prev) {
        wl_list_remove(&server->workspace_output_removed.link);
    }
    if (server->workspace_output_enabled_changed.link.next &&
        server->workspace_output_enabled_changed.link.prev) {
        wl_list_remove(&server->workspace_output_enabled_changed.link);
    }

    struct woodland_workspace_group *group, *tmp;
    wl_list_for_each_safe(group, tmp, &server->workspace_groups, link) {
        workspace_group_destroy(group);
    }
    server->active_group = NULL;
    server->active_workspace = NULL;
    /* manager 随 display 销毁，不单独 destroy */
    server->ext_workspace_manager = NULL;
}

/* ==================== 查询与切换 ==================== */

struct woodland_workspace *woodland_workspace_by_name_in_group(
        struct woodland_workspace_group *group, const char *name)
{
    if (!group || !name) {
        return NULL;
    }
    struct woodland_workspace *ws;
    wl_list_for_each(ws, &group->workspaces, group_link) {
        if (ws->name && strcmp(ws->name, name) == 0) {
            return ws;
        }
    }
    return NULL;
}

struct woodland_workspace *woodland_workspace_by_name(
        struct woodland_server *server, const char *name)
{
    if (!server || !name) {
        return NULL;
    }
    struct woodland_workspace *ws =
        woodland_workspace_by_name_in_group(server->active_group, name);
    if (ws) {
        return ws;
    }
    /* 兼容旧的“全局查找”：多输出同名时优先活动组，其次按组顺序取第一个。 */
    struct woodland_workspace_group *group;
    wl_list_for_each(group, &server->workspace_groups, link) {
        ws = woodland_workspace_by_name_in_group(group, name);
        if (ws) {
            return ws;
        }
    }
    return NULL;
}

void woodland_workspace_switch_focus(struct woodland_server *server,
                                     struct woodland_workspace *target,
                                     bool restore_focus)
{
    if (!server || !target || !target->group) {
        return;
    }
    struct woodland_workspace_group *group = target->group;
    /*
     * 输出被拔掉后组的 ext-workspace handle 按设计继续存在，客户端仍可能
     * 发 ACTIVATE。若接受，active_group/active_workspace 会指向一个隐藏的
     * 场景树，而 sync_outputs 要等下一次输出事件才会纠正——期间用户看到
     * 的是黑屏、焦点也回不来。这里直接拒绝这类游离组。
     */
    if (!group->output) {
        wlr_log(WLR_INFO, "rejecting activation of detached workspace %s", target->name);
        return;
    }
    bool group_changed = server->active_group != group;
    if (!group_changed && target == group->active) {
        return;
    }

    /* 先清旧焦点，再切 active_workspace；顺序反了会漏清外观（旧视图已不可聚焦）。 */
    if (!restore_focus && server->seat && server->focused_layer == NULL) {
        woodland_focus_none(server);
    }

    struct woodland_workspace *from = group->active;
    if (from && from != target) {
        wlr_scene_node_set_enabled(&from->tree->node, false);
        if (from->ext_workspace) {
            wlr_ext_workspace_handle_v1_set_active(from->ext_workspace, false);
        }
    }
    if (from != target) {
        wlr_scene_node_set_enabled(&target->tree->node, true);
        if (target->ext_workspace) {
            wlr_ext_workspace_handle_v1_set_active(target->ext_workspace, true);
        }
        group->previous = from;
        group->active = target;
    }

    server->active_group = group;
    server->active_workspace = target;
    woodland_trace_add("workspace", 0, "%s -> %s restore=%d", from ? from->name : "-",
                       target->name, restore_focus ? 1 : 0);

    /* 切工作区后，确保仅当前工作区可见的全屏窗口隐藏 TOP layer（对齐 labwc） */
    woodland_layer_update_top_layer_visibility(server);

    /*
     * 目标工作区按自己的布局重排一次。stacking 的 arrange 是 no-op，所以这条
     * 对现有浮动行为零影响；其它平铺布局则在切进来时拿到正确的几何
     * （窗口可能是在别的输出尺寸下排的）。
     */
    woodland_layout_arrange(&target->layout);
    /*
     * 切进 monocle 工作区时，重叠窗口的可见性取决于焦点成员是否位于最上层；
     * 切工作区本身不保证触发一次带 raise 的 focus，主动补齐这条不变量。
     */
    if (woodland_layout_mode(&target->layout) == WOODLAND_LAYOUT_MONOCLE &&
        server->focused_view && server->focused_view->workspace == target &&
        woodland_layout_view_is_tiled(server->focused_view)) {
        woodland_view_raise(server->focused_view);
    }

    if (restore_focus) {
        /*
         * 限定在目标组：全局 fallback 的 topmost 会扫所有绑定输出的活动
         * 工作区，若旧输出有更高 z 的视图，聚焦它会把 active_group 又切回
         * 旧输出，抵消这次切换（甚至让键盘焦点和场景树不一致）。
         */
        woodland_focus_fallback_in_group(server, group);
    }

    woodland_shell_sync_suspended(server);
    woodland_signal_emit(&server->workspace_changed, target);
}

void woodland_workspace_switch(struct woodland_server *server,
                               struct woodland_workspace *target)
{
    woodland_workspace_switch_focus(server, target, true);
}

struct woodland_workspace *woodland_workspace_adjacent(struct woodland_server *server,
                                                       bool next)
{
    if (!server || !server->active_group || !server->active_group->active) {
        return NULL;
    }
    struct woodland_workspace_group *group = server->active_group;
    struct wl_list *link = next ? group->active->group_link.next
                                : group->active->group_link.prev;
    if (link == &group->workspaces) {
        return NULL;
    }
    struct woodland_workspace *ws = NULL;
    return wl_container_of(link, ws, group_link);
}

void woodland_workspace_move_view(struct woodland_view *view,
                                  struct woodland_workspace *target)
{
    if (!view || !target || view->workspace == target) {
        return;
    }
    /*
     * 两个工作区的布局都要重排：迁出的那个少了成员（master 的 stack 要重分
     * 高度），迁入的那个多了成员。stacking 下两条都是 no-op。
     * 若从平铺迁入 stacking，先快照平铺目标外框，等 target 的 arrange 恢复
     * SSD 后再还原浮动几何/收回屏幕外窗口；反之从浮动迁入平铺前先记住比例
     * 位置与内容尺寸。
     */
    struct woodland_workspace *from = view->workspace;
    struct woodland_layout_member *prev_member =
        from ? woodland_layout_member_of(&from->layout, view) : NULL;
    bool was_tiled = (prev_member != NULL);
    struct wlr_box prev_target = was_tiled ? prev_member->target : (struct wlr_box){0};
    if (!was_tiled && from &&
        woodland_layout_mode(&target->layout) != WOODLAND_LAYOUT_STACKING &&
        view->policy.floating != WOODLAND_TRI_TRUE) {
        woodland_layout_remember_float(view, &from->layout);
    }
    if (from) {
        woodland_layout_remove(&from->layout, view);
    }
    view->workspace = target;
    if (view->layout_float_restore.pending_restore &&
        woodland_layout_mode(&target->layout) == WOODLAND_LAYOUT_STACKING) {
        target->layout.has_pending_float_restore = true;
    }
    if (view->scene_tree && target->tree) {
        wlr_scene_node_reparent(woodland_view_root_node(view), target->tree);
    }
    if (from) {
        woodland_layout_arrange(&from->layout);
    }
    woodland_layout_arrange(&target->layout);
    if (was_tiled &&
        woodland_layout_mode(&target->layout) == WOODLAND_LAYOUT_STACKING) {
        woodland_layout_restore_floating_view(view, &target->layout, &prev_target);
    }
}
