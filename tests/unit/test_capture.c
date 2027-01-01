// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>

#include "capture.h"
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

/* 截图模块的接线测试与会话计数生命周期测试。 */
int main(void) {
    struct woodland_server server = {0};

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

    /* 3) 会话存活期间结束 capture 模块：无泄漏、无悬空链表 */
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
    assert(view2.active_capture_count == 0);

    wl_signal_emit_mutable(&s4.events.destroy, NULL);
    wl_list_remove(&view2.link);
    wl_list_remove(&view2.capture_source_destroy.link);

    wl_display_destroy(server.display);

    printf("capture: ok\n");
    return 0;
}
