// SPDX-License-Identifier: GPL-2.0-only
#include "config.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>

#include "capture.h"
#include "scene.h"
#include "session_lock.h"
#include "view.h"
#include "woodland.h"

static int sync_suspended_calls = 0;
static struct woodland_view *last_sync_view = NULL;

static void stub_sync_suspended(struct woodland_view *view) {
    sync_suspended_calls++;
    last_sync_view = view;
}

static const struct woodland_shell_ops stub_shell_ops = {
    .sync_suspended = stub_sync_suspended,
};

/* 截图模块的接线测试、会话计数、unmap 登记表、锁屏撤销与 Xwayland 缩放同步测试。 */
int main(void) {
    struct woodland_server server = {0};
    struct woodland_session_lock fake_lock = {0};
    wl_signal_init(&fake_lock.lock_changed);
    server.session_lock = &fake_lock;

    server.display = wl_display_create();
    assert(server.display);
    server.event_loop = wl_display_get_event_loop(server.display);
    wl_list_init(&server.views);
    server.hooks.shell = &stub_shell_ops;

    assert(woodland_capture_init(&server));
    assert(server.screencopy_manager);
    assert(server.image_copy_capture_manager);
    assert(server.output_capture_source_manager);
    assert(server.output_capture_request.link.prev);
    assert(server.output_capture_request.link.next);
    assert(server.toplevel_capture_manager);
    assert(server.toplevel_capture_request.link.prev);
    assert(server.toplevel_capture_request.link.next);
    assert(server.image_copy_new_session.link.prev);
    assert(server.image_copy_new_session.link.next);
    assert(server.capture_lock_changed.link.prev);
    assert(server.capture_lock_changed.link.next);

    /* 1) 同一窗口两个并发会话：只在 0->1 与 1->0 触发 sync_suspended */
    struct wlr_ext_image_capture_source_v1 fake_source = {0};
    struct wlr_ext_image_capture_source_v1 other_source = {0};
    struct wl_signal fake_source_destroy;
    wl_signal_init(&fake_source_destroy);

    struct woodland_view view = {
        .server = &server,
        .capture_source = &fake_source,
    };
    wl_signal_add(&fake_source_destroy, &view.capture_source_destroy);
    wl_list_insert(&server.views, &view.link);

    struct wlr_ext_image_copy_capture_session_v1 s_other = {
        .source = &other_source,
    };
    wl_signal_init(&s_other.events.destroy);
    wl_signal_emit_mutable(&server.image_copy_capture_manager->events.new_session, &s_other);
    assert(view.active_capture_count == 0);
    assert(sync_suspended_calls == 0);
    wl_signal_emit_mutable(&s_other.events.destroy, NULL);

    struct wlr_ext_image_copy_capture_session_v1 s1 = {
        .source = &fake_source,
    };
    struct wlr_ext_image_copy_capture_session_v1 s2 = {
        .source = &fake_source,
    };
    wl_signal_init(&s1.events.destroy);
    wl_signal_init(&s2.events.destroy);

    wl_signal_emit_mutable(&server.image_copy_capture_manager->events.new_session, &s1);
    assert(view.active_capture_count == 1);
    assert(sync_suspended_calls == 1);
    assert(last_sync_view == &view);

    wl_signal_emit_mutable(&server.image_copy_capture_manager->events.new_session, &s2);
    assert(view.active_capture_count == 2);
    assert(sync_suspended_calls == 1);

    wl_signal_emit_mutable(&s1.events.destroy, NULL);
    assert(view.active_capture_count == 1);
    assert(sync_suspended_calls == 1);

    wl_signal_emit_mutable(&s2.events.destroy, NULL);
    assert(view.active_capture_count == 0);
    assert(sync_suspended_calls == 2);
    assert(last_sync_view == &view);

    /* 2) 会话存活期间销毁视图：计数清零，后续会话 destroy 不触碰已结束的 view */
    struct wlr_ext_image_copy_capture_session_v1 s3 = {
        .source = &fake_source,
    };
    wl_signal_init(&s3.events.destroy);
    wl_signal_emit_mutable(&server.image_copy_capture_manager->events.new_session, &s3);
    assert(view.active_capture_count == 1);
    assert(sync_suspended_calls == 3);

    wl_list_remove(&view.link);
    woodland_capture_view_finish(&view);
    assert(view.capture_source == NULL);
    assert(view.active_capture_count == 0);

    wl_signal_emit_mutable(&s3.events.destroy, NULL);
    assert(view.active_capture_count == 0);
    assert(sync_suspended_calls == 3);

    /* 3) unmap 视图（不在 server->views 中）只要在 capture_views 里仍应追踪会话 */
    struct woodland_view unmapped_view = {
        .server = &server,
        .capture_source = &fake_source,
    };
    wl_list_init(&unmapped_view.capture_source_destroy.link);
    wl_list_insert(&server.capture_views, &unmapped_view.capture_link);

    struct wlr_ext_image_copy_capture_session_v1 s_unmap = {
        .source = &fake_source,
    };
    wl_signal_init(&s_unmap.events.destroy);
    wl_signal_emit_mutable(&server.image_copy_capture_manager->events.new_session, &s_unmap);
    assert(unmapped_view.active_capture_count == 1);
    wl_signal_emit_mutable(&s_unmap.events.destroy, NULL);
    assert(unmapped_view.active_capture_count == 0);

    /* 4) 锁屏生效：无条件撤销 capture_views 中所有 toplevel（含自报 overlay tag）的隔离场景与源 */
    struct woodland_view locked_view = {
        .server = &server,
        .capture_scene = wlr_scene_create(),
        .capture_source = &fake_source,
        .active_capture_count = 1,
    };
    assert(locked_view.capture_scene != NULL);
    wl_list_init(&locked_view.capture_source_destroy.link);
    wl_list_insert(&server.capture_views, &locked_view.capture_link);

    struct woodland_view tagged_locked_view = {
        .server = &server,
        .tag_kind = WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY,
        .capture_scene = wlr_scene_create(),
        .capture_source = &fake_source,
        .active_capture_count = 1,
    };
    assert(tagged_locked_view.capture_scene != NULL);
    wl_list_init(&tagged_locked_view.capture_source_destroy.link);
    wl_list_insert(&server.capture_views, &tagged_locked_view.capture_link);

    fake_lock.locked = true;
    wl_signal_emit_mutable(&fake_lock.lock_changed, NULL);
    assert(locked_view.capture_scene == NULL);
    assert(locked_view.capture_source == NULL);
    assert(locked_view.active_capture_count == 0);
    assert(tagged_locked_view.capture_scene == NULL);
    assert(tagged_locked_view.capture_source == NULL);
    assert(tagged_locked_view.active_capture_count == 0);
    fake_lock.locked = false;

    woodland_capture_view_finish(&unmapped_view);
    assert(unmapped_view.capture_link.prev == NULL);

#if WOODLAND_HAVE_XWAYLAND
    /* 5) Xwayland 隔离捕获缓冲同步 dst_size 与 filter_mode */
    struct wlr_scene *xscene = wlr_scene_create();
    assert(xscene != NULL);
    struct wlr_scene_buffer *src_buf = wlr_scene_buffer_create(&xscene->tree, NULL);
    struct wlr_scene_buffer *dst_buf = wlr_scene_buffer_create(&xscene->tree, NULL);
    assert(src_buf && dst_buf);
    wlr_scene_buffer_set_dest_size(src_buf, 400, 300);
    wlr_scene_buffer_set_filter_mode(src_buf, WLR_SCALE_FILTER_NEAREST);
    struct wlr_scene_surface src_ss = {.buffer = src_buf};
    struct wlr_scene_surface dst_ss = {.buffer = dst_buf};
    struct woodland_view xview = {
        .type = WOODLAND_VIEW_XWAYLAND,
        .scene_surface = &src_ss,
        .capture_surface = &dst_ss,
    };
    woodland_capture_view_sync_xwayland(&xview);
    assert(dst_buf->dst_width == 400);
    assert(dst_buf->dst_height == 300);
    assert(dst_buf->filter_mode == WLR_SCALE_FILTER_NEAREST);
    wlr_scene_node_destroy(&xscene->tree.node);
#endif

    /* 6) 会话存活期间结束 capture 模块：无泄漏、无悬空链表 */
    struct woodland_view view2 = {
        .server = &server,
        .capture_source = &fake_source,
    };
    wl_list_init(&view2.capture_source_destroy.link);
    wl_list_insert(&server.views, &view2.link);

    struct wlr_ext_image_copy_capture_session_v1 s4 = {
        .source = &fake_source,
    };
    wl_signal_init(&s4.events.destroy);
    wl_signal_emit_mutable(&server.image_copy_capture_manager->events.new_session, &s4);
    assert(view2.active_capture_count == 1);

    woodland_capture_finish(&server);
    assert(server.output_capture_request.link.prev == NULL);
    assert(server.output_capture_request.link.next == NULL);
    assert(server.toplevel_capture_request.link.prev == NULL);
    assert(server.toplevel_capture_request.link.next == NULL);
    assert(server.image_copy_new_session.link.prev == NULL);
    assert(server.image_copy_new_session.link.next == NULL);
    assert(server.capture_lock_changed.link.prev == NULL);
    assert(server.capture_lock_changed.link.next == NULL);
    assert(view2.active_capture_count == 0);

    wl_signal_emit_mutable(&s4.events.destroy, NULL);
    wl_list_remove(&view2.link);
    wl_list_remove(&view2.capture_source_destroy.link);

    wl_display_destroy(server.display);

    printf("capture: ok\n");
    return 0;
}
