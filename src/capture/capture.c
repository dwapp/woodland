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
#include "view.h"
#include "woodland.h"

struct capture_session_watch {
    struct wl_list link; /* server->capture_sessions */
    struct woodland_server *server;
    struct woodland_view *view;
    struct wl_listener destroy;
};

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
    if (!server || !source || !server->views.next) {
        return NULL;
    }
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->capture_source == source) {
            return view;
        }
    }
    return NULL;
}

static void handle_image_copy_new_session(struct wl_listener *listener, void *data) {
    struct woodland_server *server =
        wl_container_of(listener, server, image_copy_new_session);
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
    wl_list_insert(&server->capture_sessions, &watch->link);
    woodland_listener_connect(&watch->destroy, &session->events.destroy,
                              handle_capture_session_destroy,
                              "capture.session_destroy");

    view->active_capture_count++;
    if (view->active_capture_count == 1) {
        capture_notify_suspended(view);
    }
}

static void handle_capture_tree_destroy(struct wl_listener *listener, void *data) {
    struct woodland_view *view =
        wl_container_of(listener, view, capture_tree_destroy);
    wl_list_remove(&view->capture_tree_destroy.link);
    view->capture_tree = NULL;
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
    struct wlr_scene_tree *tree;
    struct wl_listener tree_destroy;
};

static void handle_capture_popup_tree_destroy(struct wl_listener *listener, void *data) {
    struct capture_popup_mirror *mirror =
        wl_container_of(listener, mirror, tree_destroy);
    wl_list_remove(&mirror->tree_destroy.link);
    wlr_addon_finish(&mirror->addon);
    free(mirror);
    (void)data;
}

static void handle_capture_popup_addon_destroy(struct wlr_addon *addon) {
    struct capture_popup_mirror *mirror =
        wl_container_of(addon, mirror, addon);
    struct wlr_scene_tree *tree = mirror->tree;
    wl_list_remove(&mirror->tree_destroy.link);
    wlr_addon_finish(&mirror->addon);
    free(mirror);
    if (tree) {
        wlr_scene_node_destroy(&tree->node);
    }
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
}

static void capture_attach_existing_popups(struct woodland_view *view,
                                           struct wlr_xdg_surface *xdg_surface) {
    if (!view || !xdg_surface || !xdg_surface->popups.next) {
        return;
    }
    struct wlr_xdg_popup *popup;
    wl_list_for_each(popup, &xdg_surface->popups, link) {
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
#if WOODLAND_HAVE_XWAYLAND
    } else if (view->type == WOODLAND_VIEW_XWAYLAND) {
        if (!view->xwayland_surface || !view->xwayland_surface->surface) {
            return false;
        }
        view->capture_tree = wlr_scene_subsurface_tree_create(
            &view->capture_scene->tree, view->xwayland_surface->surface);
#endif
    } else {
        return false;
    }

    if (!view->capture_tree) {
        return false;
    }

    woodland_listener_connect(&view->capture_tree_destroy,
                              &view->capture_tree->node.events.destroy,
                              handle_capture_tree_destroy,
                              "capture.tree_destroy");
    woodland_capture_view_sync_clip(view);
    if (view->type == WOODLAND_VIEW_XDG) {
        capture_attach_existing_popups(view, view->xdg_toplevel->base);
    }
    return true;
}

static bool capture_ensure_scene(struct woodland_view *view) {
    if (!view || view->destroying) {
        return false;
    }
    if (view->capture_scene) {
        if (view->capture_tree) {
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
    return true;
}

static void handle_output_capture_request(struct wl_listener *listener, void *data) {
    struct woodland_server *server =
        wl_container_of(listener, server, output_capture_request);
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
    struct woodland_server *server =
        wl_container_of(listener, server, toplevel_capture_request);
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
    wl_list_init(&server->capture_sessions);

    /* wlr_screencopy_v1 不提供事件：客户端 attach 缓冲后锁住输出的
     * attach_render 并请求一帧，我们的帧回调正常渲染提交，wlroots 在
     * output->events.commit 里把内容拷进客户端缓冲。 */
    server->screencopy_manager = wlr_screencopy_manager_v1_create(server->display);
    if (!server->screencopy_manager) {
        wlr_log(WLR_ERROR, "failed to create screencopy manager");
        return false;
    }

    server->image_copy_capture_manager =
        wlr_ext_image_copy_capture_manager_v1_create(server->display, 1);
    if (!server->image_copy_capture_manager) {
        wlr_log(WLR_ERROR, "failed to create image copy capture manager");
        return false;
    }

    server->output_capture_source_manager =
        wlr_ext_output_image_capture_source_manager_v1_create(server->display, 1);
    if (!server->output_capture_source_manager) {
        wlr_log(WLR_ERROR, "failed to create output capture source manager");
        return false;
    }

    server->toplevel_capture_manager =
        wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(
            server->display, 1);
    if (!server->toplevel_capture_manager) {
        wlr_log(WLR_ERROR, "failed to create toplevel capture source manager");
        return false;
    }

    woodland_listener_connect(&server->output_capture_request,
                              &server->output_capture_source_manager->events.capture_request,
                              handle_output_capture_request, "capture.output_request");

    woodland_listener_connect(&server->toplevel_capture_request,
                              &server->toplevel_capture_manager->events.capture_request,
                              handle_toplevel_capture_request, "capture.capture_request");

    woodland_listener_connect(&server->image_copy_new_session,
                              &server->image_copy_capture_manager->events.new_session,
                              handle_image_copy_new_session, "capture.new_session");

    return true;
}

void woodland_capture_finish(struct woodland_server *server) {
    if (server->output_capture_request.link.prev) {
        wl_list_remove(&server->output_capture_request.link);
        server->output_capture_request.link.prev = NULL;
        server->output_capture_request.link.next = NULL;
    }
    if (server->toplevel_capture_request.link.prev) {
        wl_list_remove(&server->toplevel_capture_request.link);
        server->toplevel_capture_request.link.prev = NULL;
        server->toplevel_capture_request.link.next = NULL;
    }
    if (server->image_copy_new_session.link.prev) {
        wl_list_remove(&server->image_copy_new_session.link);
        server->image_copy_new_session.link.prev = NULL;
        server->image_copy_new_session.link.next = NULL;
    }
    if (server->capture_sessions.next) {
        struct capture_session_watch *watch, *tmp;
        wl_list_for_each_safe(watch, tmp, &server->capture_sessions, link) {
            wl_list_remove(&watch->destroy.link);
            wl_list_remove(&watch->link);
            if (watch->view && watch->view->active_capture_count > 0) {
                watch->view->active_capture_count--;
            }
            free(watch);
        }
    }
}

bool woodland_capture_reinit_render(struct woodland_server *server,
                                    struct wlr_allocator *allocator,
                                    struct wlr_renderer *renderer) {
    if (!server || !allocator || !renderer || !server->views.next) {
        return true;
    }

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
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
            /* 与 src/output/output.c 保持一致：通过 damage 事件同时填充
             * damage_ring 与 pending_commit_damage，让静止窗口的活跃会话
             * 在恢复后立即收到新 renderer 渲染的一帧。 */
            pixman_region32_t damage;
            pixman_region32_init_rect(&damage, 0, 0,
                                      wlr_output->width, wlr_output->height);
            struct wlr_output_event_damage event = {
                .output = wlr_output,
                .damage = &damage,
            };
            wl_signal_emit_mutable(&wlr_output->events.damage, &event);
            pixman_region32_fini(&damage);
        }
    }
    return true;
}

void woodland_capture_view_finish(struct woodland_view *view) {
    if (!view) {
        return;
    }
    if (view->capture_tree) {
        wl_list_remove(&view->capture_tree_destroy.link);
        view->capture_tree = NULL;
    }
    if (view->capture_source) {
        wl_list_remove(&view->capture_source_destroy.link);
        view->capture_source = NULL;
    }
    if (view->capture_scene) {
        struct wlr_scene *scene = view->capture_scene;
        view->capture_scene = NULL;
        /* 销毁根节点会级联销毁挂在其上的 capture_source 与 capture_tree */
        wlr_scene_node_destroy(&scene->tree.node);
    }
    if (view->server && view->server->capture_sessions.next) {
        struct capture_session_watch *watch;
        wl_list_for_each(watch, &view->server->capture_sessions, link) {
            if (watch->view == view) {
                watch->view = NULL;
            }
        }
    }
    view->active_capture_count = 0;
}
