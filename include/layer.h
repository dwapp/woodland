// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_LAYER_H
#define WOODLAND_LAYER_H

#include <stdbool.h>
#include <wayland-server-core.h>
#include "effect.h"
#include "scene.h"

struct woodland_server;
struct woodland_output;
struct wlr_layer_surface_v1;
struct wlr_xdg_popup;

struct woodland_layer_surface {
    struct woodland_server *server;
    struct wlr_layer_surface_v1 *layer_surface;
    struct wlr_scene_layer_surface_v1 *scene_layer_surface;
    bool mapped;
    struct woodland_effect_state effect;
    struct wl_list popups; // struct woodland_layer_popup.link 链表
    struct wl_listener map;
    struct wl_listener unmap;
    struct wl_listener surface_commit;
    struct wl_listener output_destroy;
    struct wl_listener node_destroy;
    struct wl_listener new_popup;
};

struct woodland_layer_popup {
    struct wlr_xdg_popup *xdg_popup;
    struct wlr_scene_tree *scene_tree;
    struct wlr_scene_tree *container; // 挂在 server->popup_tree 下的容器节点（若未提升为 NULL）
    struct wl_list link;              // woodland_layer_surface.popups
    struct wl_listener commit;
    struct wl_listener destroy;
    struct wl_listener reposition;
    struct woodland_layer_surface *layer;
    bool parent_was_focused;
};

bool woodland_layer_init(struct woodland_server *server);
void woodland_layer_finish(struct woodland_server *server);

void woodland_layer_arrange(struct woodland_server *server,
                            struct woodland_output *output);

void woodland_layer_try_focus(struct woodland_server *server,
                              struct wlr_layer_surface_v1 *layer_surface);
void woodland_layer_handle_surface_commit(struct woodland_layer_surface *layer);


struct wlr_layer_surface_v1 *woodland_layer_surface_at(
    struct woodland_server *server, double lx, double ly,
    struct wlr_surface **surface, double *sx, double *sy);

/* surface → layer surface 对象；不是 layer surface 时返回 NULL */
struct woodland_layer_surface *woodland_layer_surface_from_wlr_surface(
    struct wlr_surface *surface);

/**
 * 根据当前工作区全屏窗口的遮挡情况动态更新 TOP layer 的可见性（对齐 labwc）。
 * 当全屏窗口可见且上方没有其他窗口遮挡时，隐藏 TOP layer；否则恢复显示。
 */
void woodland_layer_update_top_layer_visibility(struct woodland_server *server);

#endif
