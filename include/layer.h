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

/*
 * layer-shell 的 scope 分类。
 *
 * 来源是 get_layer_surface 时客户端自报的 namespace 字符串：DDE 壳体用固定
 * 字符串标记"我是桌面画布 / 大启动器 / 快速启动器"，合成器据此改写层内 z 序。
 * 只影响**同层内的兄弟顺序**与 cover，不改变跨层关系，所以不涉及提权，
 * 也不需要客户端校验（docs/layer-scope-and-tag-special-cases.md §4.6.4）。
 *
 * namespace 协议上不可变：创建 woodland_layer_surface 时解析一次即固定，
 * 不需要 commit listener。
 */
enum woodland_layer_scope {
    WOODLAND_LAYER_SCOPE_NONE = 0,
    WOODLAND_LAYER_SCOPE_DESKTOP,         /* dde-shell/desktop：Background 层内最上 */
    WOODLAND_LAYER_SCOPE_LAUNCHPAD,       /* dde-shell/launchpad：Top 层内最下 */
    WOODLAND_LAYER_SCOPE_QUICK_LAUNCHPAD, /* dde-shell/quick-launchpad：同 launchpad */
};

struct woodland_layer_surface {
    struct woodland_server *server;
    struct wlr_layer_surface_v1 *layer_surface;
    struct wlr_scene_layer_surface_v1 *scene_layer_surface;
    bool mapped;
    int32_t committed_width;  /* 上次 commit 的已提交表面逻辑尺寸，buffer-only resize 判据 */
    int32_t committed_height;
    enum woodland_layer_scope scope; /* get_layer_surface 时固定 */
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
    struct wlr_box last_geometry;     // 上次 commit 生效的几何，嵌套 popup 重新约束判据
    bool geometry_valid;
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

/** namespace → scope 分类。纯字符串比较，未知值 / NULL 一律 NONE。 */
enum woodland_layer_scope woodland_layer_scope_from_namespace(const char *ns);

/** 从已创建的 layer surface 取 scope（等价于 scope_from_namespace(ls->namespace)）。 */
enum woodland_layer_scope woodland_layer_scope(const struct wlr_layer_surface_v1 *ls);

/**
 * 按 scope 重排该输出 Background / Top 两层的层内 z 序（幂等）。
 *
 * wlroots scene 没有数值 z，treeland 的 setZ(±1) 只能用节点顺序表达：
 *   desktop          → Background 层内 raise_to_top（压过第三方壁纸）
 *   launchpad 之类   → Top 层内 lower_to_bottom（位于其他面板之下）
 *
 * 必须整体重排而不是只动自己的节点：新 dock 在 launchpad 之后 map 时，
 * 单纯一次 lower_to_bottom 会被那个新兄弟盖住。
 *
 * 从 map / unmap / arrange 统一调用；节点已失效（销毁中）时安全跳过。
 */
void woodland_layer_apply_scope_z(struct woodland_server *server,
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

/**
 * 把 tag 特判窗口的两棵专用场景树（snap_mask → privileged_overlay）抬回
 * scene 根的顶端。幂等、判空。
 *
 * 任何"新建一棵挂在 scene 根上的树并 raise_to_top"的地方都必须在其后调用它，
 * 否则那棵树会盖住特权覆盖层：调用点是 server 初始化末尾、每个输出挂载
 * layer_tree 之后（output.c），以及 session_lock 为输出建锁屏树之后。
 *
 * 之所以落在 layer 模块（而不是 server 模块）：output / session_lock 都要调它，
 * 把实现放 server.c 会让 session_lock_lib 反向引用 server_lib，而几乎所有单元
 * 测试都链 session_lock_lib 却不链 server_lib，链接期会喷一堆 undefined。
 * 本函数只读 server 的 scene 字段，语义上属图层 z 序，归 layer 模块最贴。
 */
void woodland_server_raise_special_trees(struct woodland_server *server, bool above_all);

/**
 * 收敛 xwayland_unmanaged_tree 的场景 Z 序：
 *   layer_tree[0..2] (BG/BOTTOM/TOP) < xwayland_unmanaged_tree < layer_tree[3] (OVERLAY)
 *     < popup_tree < snap_mask_tree < privileged_overlay_tree
 * 既保证 TOP 面板（如 Dock）上的 XEmbed 托盘图标与 X11 菜单可见，又避免 X11 悬浮窗
 * 盖住 OVERLAY 层（截屏选区/OSD）。
 */
void woodland_server_place_xwayland_unmanaged_tree(struct woodland_server *server);

#endif
