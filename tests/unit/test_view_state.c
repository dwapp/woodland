// SPDX-License-Identifier: GPL-2.0-only
#include "config.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/addon.h>

#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "focus.h"
#include "layer.h"
#include "output.h"
#include "placement.h"
#include "scene.h"
#include "selfcheck.h"
#include "ssd.h"
#include "view.h"
#include "woodland.h"
#include "workspace.h"

struct test_xdg_view {
    struct woodland_view view;
    struct wlr_xdg_toplevel toplevel;
    struct wlr_xdg_surface xdg_surface;
    struct wlr_surface surface;
};

static int view_changed_count = 0;

static void on_view_changed(struct wl_listener *listener, void *data)
{
    (void)listener;
    (void)data;
    view_changed_count++;
}

static struct woodland_output *find_output(struct woodland_server *server,
                                           struct wlr_output *wlr_output)
{
    struct woodland_output *wo;
    wl_list_for_each(wo, &server->outputs, link)
    {
        if (wo->wlr_output == wlr_output) {
            return wo;
        }
    }
    return NULL;
}

static void assert_box_eq(struct wlr_box box, int x, int y, int width, int height)
{
    assert(box.x == x);
    assert(box.y == y);
    assert(box.width == width);
    assert(box.height == height);
}

static void assert_selfcheck_all_ok(struct woodland_server *server, const char *stage)
{
    struct woodland_check checks[WOODLAND_SELFCHECK_MAX];
    int n = woodland_selfcheck_collect(server, checks, WOODLAND_SELFCHECK_MAX);
    assert(n > 0);
    for (int i = 0; i < n; i++) {
        if (!checks[i].ok) {
            fprintf(stderr, "self-check %s failed at %s: expected %s, got %s\n",
                    checks[i].name, stage, checks[i].expected, checks[i].actual);
            assert(0);
        }
    }
}

static void init_xdg_view(struct test_xdg_view *tv, struct woodland_server *server,
                          struct woodland_workspace *ws, uint32_t id,
                          int x, int y, int w, int h, bool deco_csd)
{
    memset(tv, 0, sizeof(*tv));
    tv->view.id = id;
    tv->view.server = server;
    tv->view.type = WOODLAND_VIEW_XDG;
    tv->view.xdg_toplevel = &tv->toplevel;
    tv->view.workspace = ws;
    tv->view.mapped = true;
    tv->view.placed = true;
    tv->view.deco_csd = deco_csd;

    tv->toplevel.base = &tv->xdg_surface;
    tv->xdg_surface.surface = &tv->surface;
    tv->xdg_surface.role = WLR_XDG_SURFACE_ROLE_TOPLEVEL;
    tv->xdg_surface.toplevel = &tv->toplevel;
    tv->xdg_surface.geometry = (struct wlr_box){.x = 0, .y = 0, .width = w, .height = h};
    wl_list_init(&tv->xdg_surface.popups);

    wlr_addon_set_init(&tv->surface.addons);
    wl_list_init(&tv->surface.current.subsurfaces_below);
    wl_list_init(&tv->surface.current.subsurfaces_above);

    tv->view.scene_tree = wlr_scene_tree_create(ws->tree);
    assert(tv->view.scene_tree != NULL);
    tv->view.scene_tree->node.data = &tv->view;
    tv->xdg_surface.data = tv->view.scene_tree;
    wlr_scene_node_set_position(&tv->view.scene_tree->node, x, y);

    wl_list_insert(&server->views, &tv->view.link);
    woodland_view_init_handles(&tv->view);
    assert(tv->view.toplevel_handle != NULL);
}

static void fini_xdg_view(struct test_xdg_view *tv)
{
    if (tv->view.ssd) {
        woodland_ssd_destroy(&tv->view);
    }
    woodland_view_finish_handles(&tv->view);
    if (tv->view.link.prev && tv->view.link.next) {
        wl_list_remove(&tv->view.link);
    }
    if (tv->view.scene_tree) {
        wlr_scene_node_destroy(&tv->view.scene_tree->node);
        tv->view.scene_tree = NULL;
    }
    wlr_addon_set_finish(&tv->surface.addons);
}

int main(void)
{
    struct woodland_server server = {0};
    server.display = wl_display_create();
    assert(server.display != NULL);
    server.event_loop = wl_display_get_event_loop(server.display);
    server.backend = wlr_headless_backend_create(server.event_loop);
    assert(server.backend != NULL);
    server.renderer = wlr_renderer_autocreate(server.backend);
    assert(server.renderer != NULL);
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    assert(server.allocator != NULL);
    server.scene = wlr_scene_create();
    assert(server.scene != NULL);

    wl_list_init(&server.views);
    wl_list_init(&server.workspaces);
    wl_signal_init(&server.view_mapped);
    wl_signal_init(&server.view_unmapped);
    wl_signal_init(&server.view_changed);
    wl_signal_init(&server.workspace_changed);

    assert(woodland_output_init(&server));
    assert(woodland_layer_init(&server));
    server.seat = wlr_seat_create(server.display, "seat0");
    assert(server.seat != NULL);
    server.foreign_toplevel_manager = wlr_foreign_toplevel_manager_v1_create(server.display);
    assert(server.foreign_toplevel_manager != NULL);

    struct wl_listener view_changed_listener = {
        .notify = on_view_changed,
    };
    wl_signal_add(&server.view_changed, &view_changed_listener);

    struct woodland_workspace ws1 = {
        .server = &server,
        .name = "1",
        .tree = wlr_scene_tree_create(&server.scene->tree),
    };
    assert(ws1.tree != NULL);
    wl_list_insert(&server.workspaces, &ws1.link);
    server.active_workspace = &ws1;

    /* 两个输出一起建好排好布局，再设工作区 usable_area（new_output 会重排清空手动值） */
    struct wlr_output *out1 = wlr_headless_add_output(server.backend, 1920, 1080);
    assert(out1 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out1);

    struct wlr_output *out2 = wlr_headless_add_output(server.backend, 1280, 720);
    assert(out2 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out2);

    wlr_output_layout_add(server.output_layout, out1, 0, 0);
    wlr_output_layout_add(server.output_layout, out2, 1920, 0);

    struct woodland_output *wo1 = find_output(&server, out1);
    struct woodland_output *wo2 = find_output(&server, out2);
    assert(wo1 != NULL && wo2 != NULL);
    wo1->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1920, .height = 1040};
    wo1->usable_area_valid = true;
    wo2->usable_area = (struct wlr_box){.x = 1920, .y = 0, .width = 1280, .height = 680};
    wo2->usable_area_valid = true;

    uint32_t top = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert(wo2->layer_tree[top]->node.enabled == true);

    struct test_xdg_view v;
    init_xdg_view(&v, &server, &ws1, 1, 100, 100, 800, 600, true);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!woodland_view_is_maximized(&v.view));
    assert(!woodland_view_is_fullscreen(&v.view));
    assert(!woodland_view_is_minimized(&v.view));
    assert(!v.view.presentation.restore_geometry_valid);
    assert_selfcheck_all_ok(&server, "initial");

    /* 1. NORMAL -> MAX -> NORMAL */
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(woodland_view_is_maximized(&v.view));
    assert(!woodland_view_is_fullscreen(&v.view));
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert(v.view.scene_tree->node.x == 0 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    assert(v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) != 0);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) == 0);
    assert_selfcheck_all_ok(&server, "normal->max");

    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(!v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert((v.view.toplevel_handle->state &
            (WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED |
             WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN)) == 0);
    assert_selfcheck_all_ok(&server, "max->normal");
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};

    /* 2. NORMAL -> FULL -> NORMAL */
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_FULLSCREEN);
    assert(woodland_view_is_fullscreen(&v.view));
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert(v.view.scene_tree->node.x == 0 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1080);
    assert(v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "normal->full");

    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "full->normal");
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};

    /* 3. 回归测试：MAX -> FULL -> NORMAL 必须恢复最初普通几何 (100,100,800,600) */
    woodland_view_set_maximized(&v.view, true);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};

    woodland_view_set_fullscreen(&v.view, true, NULL);
    assert(woodland_view_is_fullscreen(&v.view));
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1080);
    assert(v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "max->full");
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};

    woodland_view_set_fullscreen(&v.view, false, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(!v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "max->full->normal");

    /* 4. FULL -> MAX -> NORMAL 同样恢复原始普通几何 */
    wlr_scene_node_set_position(&v.view.scene_tree->node, 120, 80);
    v.xdg_surface.geometry = (struct wlr_box){.width = 640, .height = 480};

    woodland_view_set_fullscreen(&v.view, true, NULL);
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};
    assert(wo1->layer_tree[top]->node.enabled == false);

    woodland_view_set_maximized(&v.view, true);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 120, 80, 640, 480);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    assert(v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "full->max");
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};

    woodland_view_set_maximized(&v.view, false);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x == 120 && v.view.scene_tree->node.y == 80);
    assert(v.toplevel.scheduled.width == 640 && v.toplevel.scheduled.height == 480);
    assert_selfcheck_all_ok(&server, "full->max->normal");

    /* 5. FULL -> MINIMIZED -> RESTORE 保持 FULL 模式 */
    wlr_scene_node_set_position(&v.view.scene_tree->node, 100, 100);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    woodland_view_set_fullscreen(&v.view, true, NULL);
    assert(wo1->layer_tree[top]->node.enabled == false);

    woodland_view_set_minimized(&v.view, true);
    assert(woodland_view_is_minimized(&v.view));
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_FULLSCREEN);
    assert(!v.view.scene_tree->node.enabled);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) != 0);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "full->minimized");

    woodland_view_set_minimized(&v.view, false);
    assert(!woodland_view_is_minimized(&v.view));
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_FULLSCREEN);
    assert(v.view.scene_tree->node.enabled);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) == 0);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "full->minimized->restore");

    woodland_view_set_fullscreen(&v.view, false, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(wo1->layer_tree[top]->node.enabled == true);

    /* 6. 兼容包装函数保护与幂等性 */
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    int prev_changes = view_changed_count;
    woodland_view_set_maximized(&v.view, false);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_FULLSCREEN);
    assert(view_changed_count == prev_changes);

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    prev_changes = view_changed_count;
    woodland_view_set_fullscreen(&v.view, false, NULL);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_MAXIMIZED);
    assert(view_changed_count == prev_changes);

    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    prev_changes = view_changed_count;
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(view_changed_count == prev_changes);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};

    /* 7. 最小化当前焦点视图 -> 焦点正确回退 */
    struct test_xdg_view v2;
    init_xdg_view(&v2, &server, &ws1, 2, 200, 200, 300, 200, true);
    woodland_focus_view(&v.view, true);
    assert(server.focused_view == &v.view);
    assert(v.view.activated && !v2.view.activated);
    assert_selfcheck_all_ok(&server, "focused v");

    woodland_view_set_minimized(&v.view, true);
    assert(server.focused_view == &v2.view);
    assert(!v.view.activated && v2.view.activated);
    assert_selfcheck_all_ok(&server, "minimize focused v -> fallback v2");

    woodland_view_set_minimized(&v2.view, true);
    assert(server.focused_view == NULL);
    assert(!v2.view.activated);
    assert_selfcheck_all_ok(&server, "minimize v2 -> no focus");

    woodland_view_set_minimized(&v.view, false);
    fini_xdg_view(&v2);

    /* 8. 指定输出全屏 & SSD 视图标题栏保留 */
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out2);
    assert(v.view.scene_tree->node.x == 1920 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1280 && v.toplevel.scheduled.height == 720);
    assert(wo2->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "fullscreen on out2");

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(wo2->layer_tree[top]->node.enabled == true);

    struct test_xdg_view ssd_v;
    init_xdg_view(&ssd_v, &server, &ws1, 3, 150, 150, 500, 400, false);
    woodland_ssd_create(&ssd_v.view);
    assert(ssd_v.view.ssd != NULL);
    assert_selfcheck_all_ok(&server, "ssd initial");

    woodland_view_set_mode(&ssd_v.view, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(ssd_v.view.scene_tree->node.x == 0);
    assert(ssd_v.view.scene_tree->node.y == WOODLAND_SSD_TITLEBAR_H);
    assert(ssd_v.toplevel.scheduled.width == 1920);
    assert(ssd_v.toplevel.scheduled.height == (uint32_t)(1040 - WOODLAND_SSD_TITLEBAR_H));
    assert(woodland_ssd_titlebar_visible(&ssd_v.view));
    ssd_v.xdg_surface.geometry =
        (struct wlr_box){.width = 1920, .height = 1040 - WOODLAND_SSD_TITLEBAR_H};
    woodland_ssd_update(&ssd_v.view);
    assert_selfcheck_all_ok(&server, "ssd maximized");

    woodland_view_set_mode(&ssd_v.view, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    assert(ssd_v.view.scene_tree->node.x == 0 && ssd_v.view.scene_tree->node.y == 0);
    assert(ssd_v.toplevel.scheduled.width == 1920 && ssd_v.toplevel.scheduled.height == 1080);
    assert_box_eq(ssd_v.view.presentation.restore_geometry, 150, 150, 500, 400);
    assert(!woodland_ssd_titlebar_visible(&ssd_v.view));
    ssd_v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1080};
    woodland_ssd_update(&ssd_v.view);
    assert_selfcheck_all_ok(&server, "ssd fullscreen");

    woodland_view_set_mode(&ssd_v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(ssd_v.view.scene_tree->node.x == 150 && ssd_v.view.scene_tree->node.y == 150);
    assert(ssd_v.toplevel.scheduled.width == 500 && ssd_v.toplevel.scheduled.height == 400);
    assert(woodland_ssd_titlebar_visible(&ssd_v.view));
    ssd_v.xdg_surface.geometry = (struct wlr_box){.width = 500, .height = 400};
    woodland_ssd_update(&ssd_v.view);
    assert_selfcheck_all_ok(&server, "ssd normal");
    fini_xdg_view(&ssd_v);

#if WOODLAND_HAVE_XWAYLAND
    /* 9. XWayland 视图模式转换与状态同步 */
    struct wlr_surface xs_surf = {0};
    wlr_addon_set_init(&xs_surf.addons);
    wl_list_init(&xs_surf.current.subsurfaces_below);
    wl_list_init(&xs_surf.current.subsurfaces_above);
    struct wlr_xwayland_surface xs = {
        .surface = &xs_surf,
        .x = 100,
        .y = 100,
        .width = 800,
        .height = 600,
    };
    struct woodland_view xv = {
        .id = 4,
        .server = &server,
        .type = WOODLAND_VIEW_XWAYLAND,
        .xwayland_surface = &xs,
        .workspace = &ws1,
        .mapped = true,
        .placed = true,
        .deco_csd = true,
        .scene_tree = wlr_scene_tree_create(ws1.tree),
    };
    assert(xv.scene_tree != NULL);
    xv.scene_tree->node.data = &xv;
    xs.data = &xv;
    wlr_scene_node_set_position(&xv.scene_tree->node, 100, 100);
    wl_list_insert(&server.views, &xv.link);
    woodland_view_init_handles(&xv);
    assert(xv.toplevel_handle != NULL);

    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(xs.maximized_horz && xs.maximized_vert && !xs.fullscreen);
    assert(xs.x == 0 && xs.y == 0 && xs.width == 1920 && xs.height == 1040);
    assert_box_eq(xv.presentation.restore_geometry, 100, 100, 800, 600);
    assert_selfcheck_all_ok(&server, "xwayland max");

    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    assert(!xs.maximized_horz && !xs.maximized_vert && xs.fullscreen);
    assert(xs.x == 0 && xs.y == 0 && xs.width == 1920 && xs.height == 1080);
    assert_box_eq(xv.presentation.restore_geometry, 100, 100, 800, 600);
    assert_selfcheck_all_ok(&server, "xwayland full");

    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(!xs.maximized_horz && !xs.maximized_vert && !xs.fullscreen);
    assert(xs.x == 100 && xs.y == 100 && xs.width == 800 && xs.height == 600);
    assert(xv.scene_tree->node.x == 100 && xv.scene_tree->node.y == 100);
    assert(!xv.presentation.restore_geometry_valid);
    assert_selfcheck_all_ok(&server, "xwayland normal");

    woodland_view_finish_handles(&xv);
    wl_list_remove(&xv.link);
    wlr_scene_node_destroy(&xv.scene_tree->node);
    wlr_addon_set_finish(&xs_surf.addons);
#endif

    wl_list_remove(&view_changed_listener.link);
    fini_xdg_view(&v);

    woodland_layer_finish(&server);
    woodland_output_finish(&server);
    wlr_scene_node_destroy(&server.scene->tree.node);
    server.scene = NULL;
    wlr_allocator_destroy(server.allocator);
    server.allocator = NULL;
    wlr_renderer_destroy(server.renderer);
    server.renderer = NULL;
    wlr_backend_destroy(server.backend);
    server.backend = NULL;
    wl_display_destroy(server.display);
    server.display = NULL;

    return 0;
}
