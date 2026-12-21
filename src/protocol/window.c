// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口族：xdg-activation（把已有窗口拽到前台）、xdg-toplevel-tag（窗口
 * 自带的分组标签）、xdg-toplevel-icon（客户端提供的窗口图标）、
 * xdg-foreign-v2（跨客户端 transient 父子关联）与 xdg-system-bell
 * （客户端请求响铃）。
 *
 * 五者都只作用于"已经存在的视图"，不改变生命周期：激活就是一次焦点切换，
 * tag/icon 就是一次元信息更新，响铃就是一次 attention 置位，
 * xdg-foreign-v2 由 wlroots 转发为
 * xdg_toplevel.set_parent 事件。跟 shell.c 的关系是单向的——本文件
 * 调 shell 的公开接口，shell 不反过来依赖这里。
 */
#include "util/listener.h"
#include <stdlib.h>

#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_foreign_registry.h>
#include <wlr/types/wlr_xdg_foreign_v2.h>
#include <wlr/types/wlr_xdg_toplevel_icon_v1.h>
#include <wlr/types/wlr_xdg_system_bell_v1.h>
#include <wlr/types/wlr_xdg_toplevel_tag_v1.h>
#include <wlr/util/log.h>

#include "action.h"
#include "icon.h"
#include "protocol_internal.h"
#include "view.h"
#include "woodland.h"

struct woodland_proto_window {
    struct woodland_server *server;

    struct wlr_xdg_activation_v1 *activation;
    struct wl_listener activate;

    struct wlr_xdg_toplevel_tag_manager_v1 *toplevel_tag;
    struct wl_listener set_tag;

    struct wlr_xdg_toplevel_icon_manager_v1 *toplevel_icon;
    struct wl_listener set_icon;

    struct wlr_xdg_foreign_registry *foreign_registry;
    struct wlr_xdg_foreign_v2 *foreign_v2;

    struct wlr_xdg_system_bell_v1 *system_bell;
    struct wl_listener ring;
    uint32_t ring_count;
};

/*
 * 这里只处理"已经存在的窗口被要求置顶/聚焦"（点通知栏、从浏览器拉起
 * 已开的窗口）。启动器拉起新窗口的情形不需要处理：map 路径本来就会
 * 聚焦新窗口。
 *
 * token 里的 app_id 提示没被消费——要按 app_id 找窗口得等窗口规则
 * （M6）落地，现在硬猜只能猜错。
 */
static void window_handle_activate(struct wl_listener *listener, void *data) {
    struct woodland_proto_window *window =
        wl_container_of(listener, window, activate);
    struct wlr_xdg_activation_v1_request_activate_event *event = data;

    struct woodland_view *view = woodland_view_from_surface(event->surface);
    if (!view) {
        /* layer surface / 尚未建视图的 surface：不抢焦点 */
        return;
    }
    struct woodland_action_request req = {
        .action = WOODLAND_ACTION_FOCUS,
        .source = WOODLAND_ACTION_SOURCE_XDG_ACTIVATION,
        .view = view,
    };
    (void)woodland_action_run(view->server, &req);
    (void)window;
}

static void window_handle_set_tag(struct wl_listener *listener, void *data) {
    struct woodland_proto_window *window =
        wl_container_of(listener, window, set_tag);
    struct wlr_xdg_toplevel_tag_manager_v1_set_tag_event *event = data;

    struct woodland_view *view =
        woodland_view_from_surface(event->toplevel->base->surface);
    if (!view) {
        return;
    }
    /*
     * 协议里 tag 是必填字符串，没有独立的"撤销"请求，空串就是撤销。
     * 转成 NULL 再下发，避免 view->tag 留下空串：空串不是 NULL，会让
     * "有没有 tag" 的判断、规则的 match.tag 与 explain 输出都出现歧义。
     */
    const char *tag = (event->tag && event->tag[0] != '\0') ? event->tag : NULL;
    woodland_view_set_tag(view, tag);
    (void)window;
}

static void window_handle_set_icon(struct wl_listener *listener, void *data) {
    struct woodland_proto_window *window =
        wl_container_of(listener, window, set_icon);
    struct wlr_xdg_toplevel_icon_manager_v1_set_icon_event *event = data;

    if (!event || !event->toplevel || !event->toplevel->base ||
        !event->toplevel->base->surface) {
        return;
    }

    struct woodland_view *view =
        woodland_view_from_surface(event->toplevel->base->surface);
    if (!view) {
        return;
    }

    if (!event->icon) {
        woodland_view_set_pending_icon(view, NULL, NULL, 0);
        return;
    }

    size_t count = (size_t)wl_list_length(&event->icon->buffers);
    struct woodland_icon_buffer_input *inputs = NULL;
    size_t filled = 0;

    if (count > 0) {
        inputs = calloc(count, sizeof(*inputs));
        if (inputs) {
            struct wlr_xdg_toplevel_icon_v1_buffer *icon_buf;
            wl_list_for_each(icon_buf, &event->icon->buffers, link) {
                inputs[filled].buffer = icon_buf->buffer;
                inputs[filled].scale = icon_buf->scale;
                filled++;
            }
        } else {
            wlr_log(WLR_ERROR, "failed to allocate toplevel icon buffer input array");
        }
    }

    woodland_view_set_pending_icon(view, event->icon->name, inputs, filled);
    free(inputs);
    (void)window;
}

/*
 * xdg-system-bell：协议把"响铃长什么样"完全留给合成器（声音、视觉反馈、
 * 甚至什么都不做）。Woodland 没有声音子系统，视觉反馈走现成的 attention
 * 状态机——未激活窗口响铃即置 attention，foreign-toplevel 的 attention
 * 位与任务栏闪烁随之投影，用户聚焦该窗口时由 set_activated 清除。
 *
 * 已激活窗口响铃不置 attention：用户正看着它，置位只会让任务栏闪一个
 * 已聚焦的窗口。无关联 surface（ring(NULL)）或 surface 不属于任何视图
 * （layer surface 等）时只计数、不置位——协议允许无关联响铃，但没有
 * 可归属的窗口就没有可闪烁的对象。重复响铃由 set_attention 的同值
 * 短路天然幂等，不需要额外的节流状态。
 */
static void window_handle_ring(struct wl_listener *listener, void *data) {
    struct woodland_proto_window *window =
        wl_container_of(listener, window, ring);
    struct wlr_xdg_system_bell_v1_ring_event *event = data;

    window->ring_count++;
    if (!event || !event->surface) {
        return;
    }
    struct woodland_view *view = woodland_view_from_surface(event->surface);
    if (!view || view->activated) {
        return;
    }
    woodland_view_set_attention(view, true);
}

bool woodland_proto_window_init(struct woodland_proto *proto) {
    struct woodland_server *server = proto->server;

    struct woodland_proto_window *window = calloc(1, sizeof(*window));
    if (!window) {
        wlr_log(WLR_ERROR, "cannot allocate window protocol state");
        return false;
    }
    window->server = server;
    /* 先挂上去：init 中途失败时 finish 也能把它收走 */
    proto->window = window;

    window->activation = wlr_xdg_activation_v1_create(server->display);
    if (!window->activation) {
        wlr_log(WLR_ERROR, "failed to create xdg-activation");
        return false;
    }
    woodland_listener_connect(&window->activate, &window->activation->events.request_activate,
                          window_handle_activate, "window.request_activate");

    window->toplevel_tag = wlr_xdg_toplevel_tag_manager_v1_create(
        server->display, 1);
    if (!window->toplevel_tag) {
        wlr_log(WLR_ERROR, "failed to create xdg-toplevel-tag");
        return false;
    }
    woodland_listener_connect(&window->set_tag, &window->toplevel_tag->events.set_tag,
                          window_handle_set_tag, "window.set_tag");

    window->toplevel_icon = wlr_xdg_toplevel_icon_manager_v1_create(
        server->display, 1);
    if (!window->toplevel_icon) {
        wlr_log(WLR_ERROR, "failed to create xdg-toplevel-icon");
        return false;
    }
    int icon_sizes[] = {16, 20, 24, 32, 48};
    wlr_xdg_toplevel_icon_manager_v1_set_sizes(
        window->toplevel_icon, icon_sizes,
        sizeof(icon_sizes) / sizeof(icon_sizes[0]));
    woodland_listener_connect(&window->set_icon, &window->toplevel_icon->events.set_icon,
                          window_handle_set_icon, "window.set_icon");

    /*
     * xdg-foreign-v2：跨客户端导出/导入 toplevel 句柄。
     * wlroots 在 set_parent_of 时调用 wlr_xdg_toplevel_set_parent()，
     * 并在 export/import/parent 销毁或父窗口 unmap 时自动清空 parent，
     * 因此无需在本文件额外挂监听器；子窗口 null-buffer unmap 时 wlroots 静默
     * reset toplevel->parent（不发 set_parent），由 xdg_toplevel_unmap() 同步清理。
     * 两对象随 server->display 销毁自动释放。
     */
    window->foreign_registry = wlr_xdg_foreign_registry_create(server->display);
    if (!window->foreign_registry) {
        wlr_log(WLR_ERROR, "failed to create xdg-foreign-registry");
        return false;
    }
    window->foreign_v2 = wlr_xdg_foreign_v2_create(
        server->display, window->foreign_registry);
    if (!window->foreign_v2) {
        wlr_log(WLR_ERROR, "failed to create xdg-foreign-v2");
        return false;
    }

    window->system_bell = wlr_xdg_system_bell_v1_create(server->display, 1);
    if (!window->system_bell) {
        wlr_log(WLR_ERROR, "failed to create xdg-system-bell");
        return false;
    }
    woodland_listener_connect(&window->ring, &window->system_bell->events.ring,
                          window_handle_ring, "window.ring");

    return true;
}

void woodland_proto_window_finish(struct woodland_proto *proto) {
    struct woodland_proto_window *window = proto->window;
    if (!window) {
        return;
    }
    if (window->activate.link.prev) {
        wl_list_remove(&window->activate.link);
    }
    if (window->set_tag.link.prev) {
        wl_list_remove(&window->set_tag.link);
    }
    if (window->set_icon.link.prev) {
        wl_list_remove(&window->set_icon.link);
    }
    if (window->ring.link.prev) {
        wl_list_remove(&window->ring.link);
    }
    free(window);
    proto->window = NULL;
}
