// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>

#include "cursor.h"
#include "output.h"
#include "scene.h"
#include "woodland.h"

#include "harness.h"

struct wlr_output *test_server_init(struct woodland_server *server, int width, int height)
{
    assert(server);
    server->display = wl_display_create();
    assert(server->display);
    server->event_loop = wl_display_get_event_loop(server->display);
    server->backend = wlr_headless_backend_create(server->event_loop);
    assert(server->backend);
    server->renderer = wlr_renderer_autocreate(server->backend);
    assert(server->renderer);
    server->allocator = wlr_allocator_autocreate(server->backend, server->renderer);
    assert(server->allocator);
    server->scene = wlr_scene_create();
    assert(server->scene);

    assert(woodland_output_init(server));

    struct wlr_output *output = wlr_headless_add_output(server->backend, width, height);
    assert(output);
    wl_signal_emit_mutable(&server->backend->events.new_output, output);

    server->cursor = wlr_cursor_create();
    assert(server->cursor);
    wlr_cursor_attach_output_layout(server->cursor, server->output_layout);

    wl_list_init(&server->workspaces);
    wl_list_init(&server->views);
    wl_signal_init(&server->view_mapped);
    wl_signal_init(&server->view_unmapped);
    wl_signal_init(&server->view_changed);
    wl_signal_init(&server->workspace_changed);

    return output;
}

void test_server_finish(struct woodland_server *server)
{
    assert(server);

    if (server->cursor) {
        wlr_cursor_destroy(server->cursor);
        server->cursor = NULL;
    }
    woodland_output_finish(server);
    if (server->scene) {
        wlr_scene_node_destroy(&server->scene->tree.node);
        server->scene = NULL;
    }
    if (server->allocator) {
        wlr_allocator_destroy(server->allocator);
        server->allocator = NULL;
    }
    if (server->renderer) {
        wlr_renderer_destroy(server->renderer);
        server->renderer = NULL;
    }
    if (server->backend) {
        wlr_backend_destroy(server->backend);
        server->backend = NULL;
    }
    if (server->display) {
        wl_display_destroy(server->display);
        server->display = NULL;
    }
}
