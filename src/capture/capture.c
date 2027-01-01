// SPDX-License-Identifier: GPL-2.0-only
#include <pixman.h>
#include <stdlib.h>

#include "scene.h"
#include "util/listener.h"
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/addon.h>
#include <wlr/util/log.h>

#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "capture.h"
#include "capture_internal.h"
#include "session_lock.h"
#include "view.h"
#include "woodland.h"

struct capture_session_watch {
    struct wl_list link; /* server->capture->capture_sessions */
    struct woodland_server *server;
    struct woodland_view *view;
    struct wl_listener destroy;
};

static bool capture_is_locked(const struct woodland_server *server) {
    return server && server->session_lock && server->session_lock->locked;
}

/* 经 output->events.damage 失效场景上的私有捕获输出：同时填充 damage_ring
 * 与 pending_commit_damage，确保源重新执行 source_render() 并重算 extents
 * （popup 扩出原输出边界时，popup 自身 damage 落不到旧输出范围内）。 */
static void capture_damage_scene_outputs(struct wlr_scene *scene) {
    if (!scene || !scene->outputs.next) {
        return;
    }
    struct wlr_scene_output *scene_output;
    wl_list_for_each(scene_output, &scene->outputs, link) {
        struct wlr_output *wlr_output = scene_output->output;
        if (!wlr_output) {
            continue;
        }
        int dw = wlr_output->width > 0 ? wlr_output->width : 1;
        int dh = wlr_output->height > 0 ? wlr_output->height : 1;
        pixman_region32_t damage;
        pixman_region32_init_rect(&damage, 0, 0, dw, dh);
        struct wlr_output_event_damage event = {
            .output = wlr_output,
            .damage = &damage,
        };
        wl_signal_emit_mutable(&wlr_output->events.damage, &event);
        pixman_region32_fini(&damage);
    }
}

static void capture_notify_suspended(struct woodland_view *view) {
    if (!view || view->destroying || !view->server) {
        return;
    }
    if (view->server->hooks.shell && view->server->hooks.shell->sync_suspended) {
        view->server->hooks.shell->sync_suspended(view);
    }
}

static void handle_capture_session_destroy(struct wl_listener *listener, void *data) {
    struct capture_session_watch *watch =
        wl_container_of(listener, watch, destroy);
    struct woodland_view *view = watch->view;

    wl_list_remove(&watch->destroy.link);
    wl_list_remove(&watch->link);
    free(watch);

    if (view && view->active_capture_count > 0) {
        view->active_capture_count--;
        if (view->active_capture_count == 0) {
            capture_notify_suspended(view);
        }
    }
    (void)data;
}

static struct woodland_view *capture_find_view_by_source(
    struct woodland_server *server,
    struct wlr_ext_image_capture_source_v1 *source) {
    if (!server || !server->capture || !source) {
        return NULL;
    }
    struct woodland_view *view;
    /* 优先查独立于 mapped 状态的 capture_views，避免 XDG unmap 后漏记会话 */
    if (server->capture->capture_views.next) {
        wl_list_for_each(view, &server->capture->capture_views, capture_link) {
            if (view->capture_source == source) {
                return view;
            }
        }
    }
    if (server->views.next) {
        wl_list_for_each(view, &server->views, link) {
            if (view->capture_source == source) {
                return view;
            }
        }
    }
    return NULL;
}

static void handle_image_copy_new_session(struct wl_listener *listener, void *data) {
    struct woodland_capture_state *capture =
        wl_container_of(listener, capture, image_copy_new_session);
    struct woodland_server *server = capture->server;
    struct wlr_ext_image_copy_capture_session_v1 *session = data;
    if (!session || !session->source) {
        return;
    }

    struct woodland_view *view =
        capture_find_view_by_source(server, session->source);
    if (!view || view->destroying) {
        return;
    }

    struct capture_session_watch *watch = calloc(1, sizeof(*watch));
    if (!watch) {
        wlr_log(WLR_ERROR, "failed to allocate capture session watch");
        return;
    }

    watch->server = server;
    watch->view = view;
    wl_list_insert(&server->capture->capture_sessions, &watch->link);
    woodland_listener_connect(&watch->destroy, &session->events.destroy,
                              handle_capture_session_destroy,
                              "capture.session_destroy");

    view->active_capture_count++;
    if (view->active_capture_count == 1) {
        capture_notify_suspended(view);
    }
}

static void handle_capture_lock_changed(struct wl_listener *listener, void *data) {
    struct woodland_capture_state *capture =
        wl_container_of(listener, capture, capture_lock_changed);
    struct woodland_server *server = capture->server;
    (void)data;
    if (!server->capture || !capture_is_locked(server) ||
        !server->capture->capture_views.next) {
        return;
    }

    /* 锁屏生效时无条件撤销所有 toplevel 的隔离捕获场景与源，阻止既有会话
     * 继续获取窗口画面（不采信客户端可控的 overlay tag）。 */
    struct woodland_view *view, *tmp;
    wl_list_for_each_safe(view, tmp, &server->capture->capture_views, capture_link) {
        woodland_capture_view_finish(view);
    }
}

static void handle_capture_tree_destroy(struct wl_listener *listener, void *data) {
    struct woodland_view *view =
        wl_container_of(listener, view, capture_tree_destroy);
    wl_list_remove(&view->capture_tree_destroy.link);
    view->capture_tree = NULL;
    (void)data;
}

static void handle_capture_surface_destroy(struct wl_listener *listener, void *data) {
    struct woodland_view *view =
        wl_container_of(listener, view, capture_surface_destroy);
    wl_list_remove(&view->capture_surface_destroy.link);
    wl_list_remove(&view->capture_surface_commit.link);
    view->capture_surface = NULL;
    (void)data;
}

static void handle_capture_surface_commit(struct wl_listener *listener, void *data) {
    struct woodland_view *view =
        wl_container_of(listener, view, capture_surface_commit);
    /* 注册在 wlr_scene_surface 的 commit 监听之后，覆盖它重置回原始像素尺寸的 dst_size */
    woodland_capture_view_sync_xwayland(view);
    (void)data;
}

/* 捕获源随它绑定的 capture_scene 根节点销毁（wlroots 内部监听节点 destroy），
 * 这里只负责把 view 上的指针清掉，避免视图销毁时访问已释放的源。 */
static void handle_capture_source_destroy(struct wl_listener *listener, void *data) {
    struct woodland_view *view =
        wl_container_of(listener, view, capture_source_destroy);
    wl_list_remove(&view->capture_source_destroy.link);
    view->capture_source = NULL;
    (void)data;
}

struct capture_popup_mirror {
    struct wlr_addon addon; /* 挂在 popup->base->surface->addons，owner = view->capture_scene */
    struct woodland_view *view;
    struct wlr_scene *scene;
    struct wlr_xdg_popup *popup;
    struct wlr_scene_tree *tree;
    struct wlr_box last_geometry;
    struct wl_listener tree_destroy;
    struct wl_listener surface_map;
    struct wl_listener surface_unmap;
    struct wl_listener surface_commit;
};

static void capture_popup_mirror_destroy_common(struct capture_popup_mirror *mirror,
                                                bool destroy_tree) {
    struct woodland_view *view = mirror->view;
    struct wlr_scene *scene = mirror->scene;
    struct wlr_scene_tree *tree = destroy_tree ? mirror->tree : NULL;

    wl_list_remove(&mirror->tree_destroy.link);
    wl_list_remove(&mirror->surface_map.link);
    wl_list_remove(&mirror->surface_unmap.link);
    wl_list_remove(&mirror->surface_commit.link);
    wlr_addon_finish(&mirror->addon);
    free(mirror);

    if (tree) {
        wlr_scene_node_destroy(&tree->node);
    }
    if (view && view->capture_scene == scene) {
        capture_damage_scene_outputs(scene);
    }
}

static void handle_capture_popup_tree_destroy(struct wl_listener *listener, void *data) {
    struct capture_popup_mirror *mirror =
        wl_container_of(listener, mirror, tree_destroy);
    capture_popup_mirror_destroy_common(mirror, false);
    (void)data;
}

static void handle_capture_popup_addon_destroy(struct wlr_addon *addon) {
    struct capture_popup_mirror *mirror =
        wl_container_of(addon, mirror, addon);
    capture_popup_mirror_destroy_common(mirror, true);
}

static void handle_capture_popup_map(struct wl_listener *listener, void *data) {
    struct capture_popup_mirror *mirror =
        wl_container_of(listener, mirror, surface_map);
    if (mirror->popup) {
        mirror->last_geometry = mirror->popup->current.geometry;
    }
    capture_damage_scene_outputs(mirror->scene);
    (void)data;
}

static void handle_capture_popup_unmap(struct wl_listener *listener, void *data) {
    struct capture_popup_mirror *mirror =
        wl_container_of(listener, mirror, surface_unmap);
    capture_damage_scene_outputs(mirror->scene);
    (void)data;
}

static void handle_capture_popup_commit(struct wl_listener *listener, void *data) {
    struct capture_popup_mirror *mirror =
        wl_container_of(listener, mirror, surface_commit);
    if (!mirror->popup) {
        return;
    }
    struct wlr_box geom = mirror->popup->current.geometry;
    if (!wlr_box_equal(&mirror->last_geometry, &geom)) {
        mirror->last_geometry = geom;
        capture_damage_scene_outputs(mirror->scene);
    }
    (void)data;
}

static const struct wlr_addon_interface capture_popup_addon_impl = {
    .name = "woodland_capture_popup",
    .destroy = handle_capture_popup_addon_destroy,
};

void woodland_capture_popup_attach(struct woodland_view *view,
                                   struct wlr_xdg_popup *popup) {
    if (!view || view->destroying || !view->capture_scene ||
        view->type != WOODLAND_VIEW_XDG || !view->xdg_toplevel ||
        !view->xdg_toplevel->base || !popup || !popup->base ||
        !popup->base->surface || !popup->parent) {
        return;
    }

    if (wlr_addon_find(&popup->base->surface->addons, view->capture_scene,
                       &capture_popup_addon_impl) != NULL) {
        return;
    }

    struct wlr_xdg_surface *parent_xdg =
        wlr_xdg_surface_try_from_wlr_surface(popup->parent);
    if (!parent_xdg) {
        return;
    }

    struct wlr_scene_tree *parent_tree = NULL;
    if (parent_xdg->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
        if (parent_xdg != view->xdg_toplevel->base) {
            return;
        }
        /* 一级 popup 挂为 capture_tree 的兄弟节点，天然在窗口之上且不受
         * toplevel 的 geometry clip 影响。 */
        parent_tree = &view->capture_scene->tree;
    } else if (parent_xdg->role == WLR_XDG_SURFACE_ROLE_POPUP) {
        struct wlr_addon *parent_addon =
            wlr_addon_find(&parent_xdg->surface->addons, view->capture_scene,
                           &capture_popup_addon_impl);
        if (!parent_addon && parent_xdg->popup) {
            woodland_capture_popup_attach(view, parent_xdg->popup);
            parent_addon =
                wlr_addon_find(&parent_xdg->surface->addons, view->capture_scene,
                               &capture_popup_addon_impl);
        }
        if (!parent_addon) {
            return;
        }
        struct capture_popup_mirror *parent_mirror =
            wl_container_of(parent_addon, parent_mirror, addon);
        parent_tree = parent_mirror->tree;
    } else {
        return;
    }

    struct capture_popup_mirror *mirror = calloc(1, sizeof(*mirror));
    if (!mirror) {
        wlr_log(WLR_ERROR, "failed to allocate capture popup mirror");
        return;
    }

    mirror->view = view;
    mirror->scene = view->capture_scene;
    mirror->popup = popup;
    mirror->last_geometry = popup->current.geometry;
    mirror->tree = wlr_scene_xdg_surface_create(parent_tree, popup->base);
    if (!mirror->tree) {
        free(mirror);
        return;
    }

    wlr_addon_init(&mirror->addon, &popup->base->surface->addons,
                   view->capture_scene, &capture_popup_addon_impl);
    woodland_listener_connect(&mirror->tree_destroy,
                              &mirror->tree->node.events.destroy,
                              handle_capture_popup_tree_destroy,
                              "capture.popup_tree_destroy");
    /* 注册在 wlr_scene_xdg_surface_create 之后，确保 wlroots 先更新节点启用与位置 */
    woodland_listener_connect(&mirror->surface_map,
                              &popup->base->surface->events.map,
                              handle_capture_popup_map,
                              "capture.popup_map");
    woodland_listener_connect(&mirror->surface_unmap,
                              &popup->base->surface->events.unmap,
                              handle_capture_popup_unmap,
                              "capture.popup_unmap");
    woodland_listener_connect(&mirror->surface_commit,
                              &popup->base->surface->events.commit,
                              handle_capture_popup_commit,
                              "capture.popup_commit");

    if (popup->base->surface->mapped) {
        capture_damage_scene_outputs(view->capture_scene);
    }
}

static void capture_attach_existing_popups(struct woodland_view *view,
                                           struct wlr_xdg_surface *xdg_surface) {
    if (!view || !xdg_surface || !xdg_surface->popups.next) {
        return;
    }
    /* wlroots 向 parent->popups 头部插入新 popup（新→旧）；反向遍历才能让
     * 先打开的镜像在下、后打开的重叠兄弟镜像在上，与桌面 z 序一致。 */
    struct wlr_xdg_popup *popup;
    wl_list_for_each_reverse(popup, &xdg_surface->popups, link) {
        woodland_capture_popup_attach(view, popup);
        if (popup->base) {
            capture_attach_existing_popups(view, popup->base);
        }
    }
}

void woodland_capture_view_sync_clip(struct woodland_view *view) {
    if (!view || !view->capture_tree || view->type != WOODLAND_VIEW_XDG ||
        !view->xdg_toplevel || !view->xdg_toplevel->base) {
        return;
    }
    struct wlr_box clip = view->xdg_toplevel->base->geometry;
    wlr_scene_subsurface_tree_set_clip(&view->capture_tree->node, &clip);
}

void woodland_capture_view_sync_xwayland(struct woodland_view *view) {
#if WOODLAND_HAVE_XWAYLAND
    if (!view || view->type != WOODLAND_VIEW_XWAYLAND ||
        !view->capture_surface || !view->capture_surface->buffer ||
        !view->scene_surface || !view->scene_surface->buffer) {
        return;
    }
    struct wlr_scene_buffer *src = view->scene_surface->buffer;
    struct wlr_scene_buffer *dst = view->capture_surface->buffer;
    if (dst->dst_width != src->dst_width || dst->dst_height != src->dst_height) {
        wlr_scene_buffer_set_dest_size(dst, src->dst_width, src->dst_height);
    }
    if (dst->filter_mode != src->filter_mode) {
        wlr_scene_buffer_set_filter_mode(dst, src->filter_mode);
    }
#else
    (void)view;
#endif
}

static bool capture_attach_view_tree(struct woodland_view *view) {
    if (!view || !view->capture_scene) {
        return false;
    }

    if (view->type == WOODLAND_VIEW_XDG) {
        if (!view->xdg_toplevel || !view->xdg_toplevel->base ||
            !view->xdg_toplevel->base->surface) {
            return false;
        }
        view->capture_tree = wlr_scene_xdg_surface_create(
            &view->capture_scene->tree, view->xdg_toplevel->base);
        if (!view->capture_tree) {
            return false;
        }
        woodland_listener_connect(&view->capture_tree_destroy,
                                  &view->capture_tree->node.events.destroy,
                                  handle_capture_tree_destroy,
                                  "capture.tree_destroy");
        woodland_capture_view_sync_clip(view);
        capture_attach_existing_popups(view, view->xdg_toplevel->base);
        return true;
#if WOODLAND_HAVE_XWAYLAND
    } else if (view->type == WOODLAND_VIEW_XWAYLAND) {
        if (!view->xwayland_surface || !view->xwayland_surface->surface) {
            return false;
        }
        view->capture_surface = wlr_scene_surface_create(
            &view->capture_scene->tree, view->xwayland_surface->surface);
        if (!view->capture_surface || !view->capture_surface->buffer) {
            return false;
        }
        woodland_listener_connect(&view->capture_surface_destroy,
                                  &view->capture_surface->buffer->node.events.destroy,
                                  handle_capture_surface_destroy,
                                  "capture.surface_destroy");
        woodland_listener_connect(&view->capture_surface_commit,
                                  &view->xwayland_surface->surface->events.commit,
                                  handle_capture_surface_commit,
                                  "capture.surface_commit");
        woodland_capture_view_sync_xwayland(view);
        return true;
#endif
    }

    return false;
}

static bool capture_ensure_scene(struct woodland_view *view) {
    if (!view || view->destroying) {
        return false;
    }
    if (view->capture_scene) {
        if (view->capture_tree || view->capture_surface) {
            return true;
        }
        return capture_attach_view_tree(view);
    }

    view->capture_scene = wlr_scene_create();
    if (!view->capture_scene) {
        wlr_log(WLR_ERROR, "failed to create isolated capture scene");
        return false;
    }
    view->capture_scene->restack_xwayland_surfaces = false;

    if (!capture_attach_view_tree(view)) {
        wlr_scene_node_destroy(&view->capture_scene->tree.node);
        view->capture_scene = NULL;
        return false;
    }
    if (view->server && view->server->capture &&
        view->server->capture->capture_views.next && !view->capture_link.prev) {
        wl_list_insert(&view->server->capture->capture_views, &view->capture_link);
    }
    return true;
}

static void handle_output_capture_request(struct wl_listener *listener, void *data) {
    struct woodland_capture_state *capture =
        wl_container_of(listener, capture, output_capture_request);
    struct woodland_server *server = capture->server;
    struct wlr_ext_output_image_capture_source_manager_v1_request_event *request = data;
    (void)server;

    struct wlr_ext_image_capture_source_v1 *source =
        wlr_ext_image_capture_source_v1_create_with_raw_output(request->output);
    if (!source) {
        wlr_log(WLR_ERROR, "failed to create output capture source");
        return;
    }

    if (!wlr_ext_output_image_capture_source_manager_v1_request_accept(
            request, source)) {
        wlr_log(WLR_ERROR, "failed to accept output capture request");
    }
}

/* 客户端要抓某个窗口：首次请求时惰性创建独立的 capture_scene（仅挂窗口
 * 客户端 surface），再把捕获源绑到它的根节点上。这样与主 server->scene
 * 完全隔离：不会被上层遮挡窗口、壁纸或特效污染，也不受最小化/切工作区影响。 */
static void handle_toplevel_capture_request(struct wl_listener *listener, void *data) {
    struct woodland_capture_state *capture =
        wl_container_of(listener, capture, toplevel_capture_request);
    struct woodland_server *server = capture->server;
    struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_event *request = data;

    if (!request->toplevel_handle || !request->toplevel_handle->data) {
        wlr_log(WLR_DEBUG, "toplevel capture request for unknown handle");
        wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
            request, NULL);
        return;
    }

    struct woodland_view *view = request->toplevel_handle->data;
    if (view->destroying) {
        wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
            request, NULL);
        return;
    }

    if (capture_is_locked(server)) {
        wlr_log(WLR_DEBUG, "rejecting toplevel capture request while session is locked");
        wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
            request, NULL);
        return;
    }

    bool created_scene = (view->capture_scene == NULL);
    if (!capture_ensure_scene(view)) {
        wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
            request, NULL);
        return;
    }

    if (!view->capture_source) {
        view->capture_source =
            wlr_ext_image_capture_source_v1_create_with_scene_node(
                &view->capture_scene->tree.node, server->event_loop,
                server->allocator, server->renderer);
        if (!view->capture_source) {
            wlr_log(WLR_ERROR, "failed to create scene capture source");
            if (created_scene) {
                woodland_capture_view_finish(view);
            }
            wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
                request, NULL);
            return;
        }
        woodland_listener_connect(&view->capture_source_destroy,
                                  &view->capture_source->events.destroy,
                                  handle_capture_source_destroy,
                                  "capture.destroy");
    }

    if (!wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(
            request, view->capture_source)) {
        wlr_log(WLR_ERROR, "failed to accept toplevel capture request");
    }
}

bool woodland_capture_init(struct woodland_server *server) {
    if (!server || !server->display) {
        return false;
    }
    if (server->capture) {
        return false;
    }
    struct woodland_capture_state *capture = calloc(1, sizeof(*capture));
    if (!capture) {
        return false;
    }
    capture->server = server;
    server->capture = capture;
    wl_list_init(&capture->capture_sessions);
    wl_list_init(&capture->capture_views);
    wl_list_init(&capture->capture_lock_changed.link);

    /* wlr_screencopy_v1 不提供事件：客户端 attach 缓冲后锁住输出的
     * attach_render 并请求一帧，我们的帧回调正常渲染提交，wlroots 在
     * output->events.commit 里把内容拷进客户端缓冲。 */
    server->capture->screencopy_manager = wlr_screencopy_manager_v1_create(server->display);
    if (!server->capture->screencopy_manager) {
        wlr_log(WLR_ERROR, "failed to create screencopy manager");
        return false;
    }

    server->capture->image_copy_capture_manager =
        wlr_ext_image_copy_capture_manager_v1_create(server->display, 1);
    if (!server->capture->image_copy_capture_manager) {
        wlr_log(WLR_ERROR, "failed to create image copy capture manager");
        return false;
    }

    server->capture->output_capture_source_manager =
        wlr_ext_output_image_capture_source_manager_v1_create(server->display, 1);
    if (!server->capture->output_capture_source_manager) {
        wlr_log(WLR_ERROR, "failed to create output capture source manager");
        return false;
    }

    server->capture->toplevel_capture_manager =
        wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(
            server->display, 1);
    if (!server->capture->toplevel_capture_manager) {
        wlr_log(WLR_ERROR, "failed to create toplevel capture source manager");
        return false;
    }

    woodland_listener_connect(&server->capture->output_capture_request,
                              &server->capture->output_capture_source_manager->events
                                  .capture_request,
                              handle_output_capture_request, "capture.output_request");

    woodland_listener_connect(&server->capture->toplevel_capture_request,
                              &server->capture->toplevel_capture_manager->events.capture_request,
                              handle_toplevel_capture_request, "capture.capture_request");

    woodland_listener_connect(&server->capture->image_copy_new_session,
                              &server->capture->image_copy_capture_manager->events.new_session,
                              handle_image_copy_new_session, "capture.new_session");

    if (server->session_lock) {
        woodland_listener_connect(&server->capture->capture_lock_changed,
                                  &server->session_lock->lock_changed,
                                  handle_capture_lock_changed, "capture.lock_changed");
    }

    return true;
}

void woodland_capture_finish(struct woodland_server *server) {
    if (!server || !server->capture) {
        return;
    }
    if (server->capture->output_capture_request.link.prev) {
        wl_list_remove(&server->capture->output_capture_request.link);
        server->capture->output_capture_request.link.prev = NULL;
        server->capture->output_capture_request.link.next = NULL;
    }
    if (server->capture->toplevel_capture_request.link.prev) {
        wl_list_remove(&server->capture->toplevel_capture_request.link);
        server->capture->toplevel_capture_request.link.prev = NULL;
        server->capture->toplevel_capture_request.link.next = NULL;
    }
    if (server->capture->image_copy_new_session.link.prev) {
        wl_list_remove(&server->capture->image_copy_new_session.link);
        server->capture->image_copy_new_session.link.prev = NULL;
        server->capture->image_copy_new_session.link.next = NULL;
    }
    if (server->capture->capture_lock_changed.link.prev &&
        server->capture->capture_lock_changed.link.next) {
        wl_list_remove(&server->capture->capture_lock_changed.link);
        server->capture->capture_lock_changed.link.prev = NULL;
        server->capture->capture_lock_changed.link.next = NULL;
    }
    if (server->capture->capture_sessions.next) {
        struct capture_session_watch *watch, *tmp;
        wl_list_for_each_safe(watch, tmp, &server->capture->capture_sessions, link) {
            wl_list_remove(&watch->destroy.link);
            wl_list_remove(&watch->link);
            if (watch->view && watch->view->active_capture_count > 0) {
                watch->view->active_capture_count--;
            }
            free(watch);
        }
    }
    if (server->capture->capture_views.next) {
        struct woodland_view *view, *tmp;
        wl_list_for_each_safe(view, tmp, &server->capture->capture_views, capture_link) {
            wl_list_remove(&view->capture_link);
            view->capture_link.prev = NULL;
            view->capture_link.next = NULL;
        }
    }
    free(server->capture);
    server->capture = NULL;
}

bool woodland_capture_reinit_render(struct woodland_server *server,
                                    struct wlr_allocator *allocator,
                                    struct wlr_renderer *renderer) {
    if (!server || !allocator || !renderer || !server->capture ||
        !server->capture->capture_views.next) {
        return true;
    }

    struct woodland_view *view;
    wl_list_for_each(view, &server->capture->capture_views, capture_link) {
        if (!view->capture_scene || !view->capture_scene->outputs.next) {
            continue;
        }
        struct wlr_scene_output *scene_output;
        wl_list_for_each(scene_output, &view->capture_scene->outputs, link) {
            struct wlr_output *wlr_output = scene_output->output;
            if (!wlr_output) {
                continue;
            }
            if (!wlr_output_init_render(wlr_output, allocator, renderer)) {
                wlr_log(WLR_ERROR, "failed to re-init render for capture output %s",
                        wlr_output->name);
                return false;
            }
        }
        capture_damage_scene_outputs(view->capture_scene);
    }
    return true;
}

void woodland_capture_view_finish(struct woodland_view *view) {
    if (!view) {
        return;
    }
    if (view->capture_link.prev) {
        wl_list_remove(&view->capture_link);
        view->capture_link.prev = NULL;
        view->capture_link.next = NULL;
    }
    if (view->capture_tree) {
        wl_list_remove(&view->capture_tree_destroy.link);
        view->capture_tree = NULL;
    }
    if (view->capture_surface) {
        wl_list_remove(&view->capture_surface_destroy.link);
        wl_list_remove(&view->capture_surface_commit.link);
        view->capture_surface = NULL;
    }
    if (view->capture_source) {
        wl_list_remove(&view->capture_source_destroy.link);
        view->capture_source = NULL;
    }
    if (view->capture_scene) {
        struct wlr_scene *scene = view->capture_scene;
        view->capture_scene = NULL;
        /* 销毁根节点会级联销毁挂在其上的 capture_source、capture_tree、
         * capture_surface 以及 popup 镜像。 */
        wlr_scene_node_destroy(&scene->tree.node);
    }
    if (view->server && view->server->capture &&
        view->server->capture->capture_sessions.next) {
        struct capture_session_watch *watch;
        wl_list_for_each(watch, &view->server->capture->capture_sessions, link) {
            if (watch->view == view) {
                watch->view = NULL;
            }
        }
    }
    view->active_capture_count = 0;
}
