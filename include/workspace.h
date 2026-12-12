// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_WORKSPACE_H
#define WOODLAND_WORKSPACE_H

#include <stdbool.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include "layout.h"
#include "scene.h"

struct woodland_server;
struct woodland_output;
struct woodland_view;
struct wlr_output;
struct wlr_ext_workspace_group_handle_v1;
struct wlr_ext_workspace_handle_v1;

/*
 * 一个输出对应一个工作区组。组本身可以在输出热插拔时脱离/重新绑定输出，
 * 这样拔掉显示器后工作区及其窗口不会丢，重新插回时还能恢复。
 */
struct woodland_workspace_group {
    struct wl_list link;                 // woodland_server.workspace_groups
    struct woodland_server *server;
    struct woodland_output *output;      // NULL = 当前未绑定输出
    struct wlr_output *wlr_output;       // 绑定期间的 wlr 句柄，仅用于 ext 协议
    char *output_name;                   // 最近一次绑定的输出名，仅诊断
    struct wl_list workspaces;           // struct woodland_workspace.group_link
    struct woodland_workspace *active;
    struct woodland_workspace *previous;
    struct wlr_scene_tree *tree;         // 所有工作区树的父节点
    struct wlr_ext_workspace_group_handle_v1 *ext_group;
    uint32_t serial;                     // 稳定 id 前缀
    uint32_t next_workspace_serial;
};

struct woodland_workspace {
    struct wl_list link;                 // server->workspaces（扁平索引，兼容旧迭代）
    struct wl_list group_link;           // group->workspaces
    struct woodland_workspace_group *group;
    struct woodland_server *server;
    char id[64];                         // 稳定 id：ws-<group serial>-<workspace serial>
    char *name;                          // "1".."<workspace_count>"
    struct wlr_scene_tree *tree;
    struct wlr_ext_workspace_handle_v1 *ext_workspace;
    /*
     * 布局实例。**每工作区独立**——工作区 1 可以是 master、工作区 2 是
     * scrolling，切工作区不需要换全局布局再重排。默认 stacking（不排几何，
     * 保持现有浮动行为），所以引入布局层不会改变任何已有行为。
     */
    struct woodland_layout layout;
};

bool woodland_workspace_init(struct woodland_server *server);
void woodland_workspace_finish(struct woodland_server *server);

/* 当前获得焦点的输出所在组；没有输出时是默认组。 */
struct woodland_workspace_group *woodland_workspace_active_group(
    struct woodland_server *server);

/* 某个输出对应的组；输出未绑定或不存在时返回 NULL。 */
struct woodland_workspace_group *woodland_workspace_group_for_output(
    struct woodland_server *server, struct woodland_output *output);

/* 某个输出当前的活动工作区；没有对应组时退回 server->active_workspace。 */
struct woodland_workspace *woodland_workspace_active_for_output(
    struct woodland_server *server, struct woodland_output *output);

/**
 * 键盘焦点转移到某个输出时，同步 active_group / active_workspace 到该输出的组。
 *
 * 只更新"焦点所在输出"的记账，不切换任何工作区树：layer surface 浮在所有
 * 工作区之上，它拿到焦点不该改变各输出当前显示的工作区。layer-shell 的
 * focus handoff 必须调这个，否则第二输出上的 layer 拿焦点后，workspace 动作、
 * get_tree、show-desktop 仍指向旧输出。
 */
void woodland_workspace_set_focus_output(struct woodland_server *server,
                                         struct woodland_output *output);

/* 该工作区是否正被它所属的输出显示。热插拔脱离的组不算。 */
bool woodland_workspace_is_active(const struct woodland_workspace *workspace);

struct woodland_workspace *woodland_workspace_by_name(
    struct woodland_server *server, const char *name);
struct woodland_workspace *woodland_workspace_by_name_in_group(
    struct woodland_workspace_group *group, const char *name);

void woodland_workspace_switch(struct woodland_server *server,
                               struct woodland_workspace *target);

/**
 * 相邻工作区：next=true 取后一个，否则前一个。
 *
 * 只在 active_group 内移动；走到组边界返回 NULL，不绕回（协议与快捷键都要求
 * “不能执行的动作直接忽略”）。
 */
struct woodland_workspace *woodland_workspace_adjacent(struct woodland_server *server,
                                                       bool next);

/**
 * 切换工作区并处理键盘焦点。
 *
 * restore_focus=true：切完把焦点交给新工作区 z 序最上的窗口（用户按
 * Alt+N 的正常语义）；false：只清焦点，调用方稍后会自己设焦点
 * （聚焦其它工作区的窗口时用，避免焦点先落到别人身上再被抢走）。
 *
 * 目标在另一个输出组时，只把 active_group 移过去，并切换该组自己的活动
 * 工作区；其它输出当前显示的工作区不受影响。
 */
void woodland_workspace_switch_focus(struct woodland_server *server,
                                     struct woodland_workspace *target,
                                     bool restore_focus);

/**
 * 底层工作区迁移原语：更新 view->workspace、reparent 场景树并重排源/目标工作区布局
 * （不处理 Z 序重排、工作区切换、焦点回退、Layer 可见性、view_changed 与自检）。
 *
 * 仅供 view_state.c 的 woodland_view_move_to_workspace() 调用；shell / action / UI
 * 调用方必须使用 woodland_view_move_to_workspace() 或 woodland_view_move_to_output()，
 * 避免绕开状态同步。
 */
void woodland_workspace_move_view(struct woodland_view *view,
                                  struct woodland_workspace *target);

/*
 * 按 server->outputs 重算组绑定：新输出优先复用已脱离的组，没有就新建；
 * 已移除输出的组保留工作区与窗口，只脱离并隐藏，等下次输出回来再绑定。
 */
void woodland_workspace_sync_outputs(struct woodland_server *server);

#endif
