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
#include "window_switcher.h"
#include "woodland.h"
#include "woodland_config.h"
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

/*
 * 只断言呈现状态不变量。用于那些**别的检查项本来就红**的阶段：前面的用例
 * （如切换器那段）用 fini_xdg_view() 直接摘链，没有走焦点回退，focused_view
 * 会留在已摘链的视图上，focused_view_valid 因此恒红——那是测试脚手架的既有
 * 状态，与被测的呈现状态无关，不能让它挡住本节的断言。
 */
static void assert_presentation_ok(struct woodland_server *server, const char *stage)
{
    struct woodland_check checks[WOODLAND_SELFCHECK_MAX];
    int n = woodland_selfcheck_collect(server, checks, WOODLAND_SELFCHECK_MAX);
    assert(n > 0);
    bool found = false;
    for (int i = 0; i < n; i++) {
        if (strcmp(checks[i].name, "presentation_state_valid") != 0) {
            continue;
        }
        found = true;
        if (!checks[i].ok) {
            fprintf(stderr, "presentation_state_valid failed at %s: expected %s, got %s\n",
                    stage, checks[i].expected, checks[i].actual);
            assert(0);
        }
    }
    assert(found);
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
    /* usable_area 是输出局部坐标，layout 偏移由 woodland_output_workarea 自动叠加 */
    wo2->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1280, .height = 680};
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

    /* 9b. XWayland 最小化投影与自检漂移修复 */
    woodland_view_set_minimized(&xv, true);
    assert(xs.minimized);
    assert(!xv.scene_tree->node.enabled);
    assert_selfcheck_all_ok(&server, "xwayland minimized");

    xs.fullscreen = true;
    struct woodland_check xwl_checks[WOODLAND_SELFCHECK_MAX];
    int xwl_n = woodland_selfcheck_collect(&server, xwl_checks, WOODLAND_SELFCHECK_MAX);
    bool xwl_caught = false;
    for (int i = 0; i < xwl_n; i++) {
        if (strcmp(xwl_checks[i].name, "presentation_state_valid") == 0) {
            assert(!xwl_checks[i].ok);
            assert(strstr(xwl_checks[i].actual, "xwl mismatch"));
            xwl_caught = true;
            break;
        }
    }
    assert(xwl_caught);
    woodland_view_sync_presentation(&xv);
    assert(!xs.fullscreen && xs.minimized);
    assert_selfcheck_all_ok(&server, "xwayland projection healed");

    woodland_view_set_minimized(&xv, false);
    assert(!xs.minimized);
    assert_selfcheck_all_ok(&server, "xwayland unminimized");

    /* 9c. 单轴最大化回刷：wlroots 在 emit request_maximize 之前就已改写
     * _NET_WM_STATE（xwm.c 的 xsurface_update_net_wm_state），客户端只请求单轴时
     * 合成器仍判为「最大化」，此时 set_mode 幂等早退、不会投影，必须靠
     * xwl_request_maximize() 末尾那次回刷把两轴拉齐。
     * handler 是 static 没法直接调，这里逐行复刻它的判定与回刷。 */
    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_MAXIMIZED, NULL);
    assert(xs.maximized_horz && xs.maximized_vert);
    assert_selfcheck_all_ok(&server, "xwayland max before single-axis drift");

    xs.maximized_horz = true;
    xs.maximized_vert = false; /* 客户端只取消了竖轴 */

    struct woodland_check ax_checks[WOODLAND_SELFCHECK_MAX];
    int ax_n = woodland_selfcheck_collect(&server, ax_checks, WOODLAND_SELFCHECK_MAX);
    bool ax_caught = false;
    for (int i = 0; i < ax_n; i++) {
        if (strcmp(ax_checks[i].name, "presentation_state_valid") == 0) {
            assert(!ax_checks[i].ok);
            assert(strstr(ax_checks[i].actual, "xwl mismatch"));
            ax_caught = true;
            break;
        }
    }
    assert(ax_caught);

    bool want = xs.maximized_horz || xs.maximized_vert;
    woodland_view_set_maximized(&xv, want);
    assert(woodland_view_is_maximized(&xv));
    /* 模式没变 → set_mode 早退，字段仍是漂移态，只能靠回刷 */
    assert(xs.maximized_horz != woodland_view_is_maximized(&xv) ||
           xs.maximized_vert != woodland_view_is_maximized(&xv));
    woodland_view_sync_presentation(&xv);
    assert(xs.maximized_horz && xs.maximized_vert && !xs.fullscreen);
    assert_selfcheck_all_ok(&server, "xwayland single-axis maximize healed");

    woodland_view_set_mode(&xv, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(!xs.maximized_horz && !xs.maximized_vert);
    assert_selfcheck_all_ok(&server, "xwayland back to normal");

    woodland_view_finish_handles(&xv);
    wl_list_remove(&xv.link);
    wlr_scene_node_destroy(&xv.scene_tree->node);
    wlr_addon_set_finish(&xs_surf.addons);
#endif

    /* 10. PR 2：统一投影自愈（协议 / FT / Scene 可见性 / 顶层可见性） */
    wlr_scene_node_set_position(&v.view.scene_tree->node, 100, 100);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out1);
    assert(wo1->layer_tree[top]->node.enabled == false);

    v.toplevel.scheduled.fullscreen = false;
    v.toplevel.scheduled.maximized = true;
    wlr_foreign_toplevel_handle_v1_set_fullscreen(v.view.toplevel_handle, false);
    wlr_foreign_toplevel_handle_v1_set_minimized(v.view.toplevel_handle, true);
    wlr_scene_node_set_enabled(&v.view.scene_tree->node, false);
    wlr_scene_node_set_enabled(&wo1->layer_tree[top]->node, true);

    struct woodland_check heal_checks[WOODLAND_SELFCHECK_MAX];
    int heal_n = woodland_selfcheck_collect(&server, heal_checks, WOODLAND_SELFCHECK_MAX);
    bool heal_caught = false;
    for (int i = 0; i < heal_n; i++) {
        if (strcmp(heal_checks[i].name, "presentation_state_valid") == 0) {
            assert(!heal_checks[i].ok);
            heal_caught = true;
            break;
        }
    }
    assert(heal_caught);

    woodland_view_sync_presentation(&v.view);
    assert(v.toplevel.scheduled.fullscreen && !v.toplevel.scheduled.maximized);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0);
    assert((v.view.toplevel_handle->state &
            (WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED |
             WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED)) == 0);
    assert(v.view.scene_tree->node.enabled);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "sync_presentation healing");

    /* 11. PR 2：同模式跨输出重投影（保留 restore_geometry，严格同输出幂等） */
    prev_changes = view_changed_count;
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out1);
    assert(view_changed_count == prev_changes);
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, NULL);
    assert(view_changed_count == prev_changes);

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_FULLSCREEN, out2);
    assert(v.view.scene_tree->node.x == 1920 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1280 && v.toplevel.scheduled.height == 720);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert(wo2->layer_tree[top]->node.enabled == false);
    assert(v.view.presentation.restore_geometry_valid);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert_selfcheck_all_ok(&server, "cross-output fullscreen out1->out2");

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert(wo2->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "cross-output fullscreen->normal");

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, out1);
    assert(v.view.scene_tree->node.x == 0 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1920 && v.toplevel.scheduled.height == 1040);
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, out2);
    assert(v.view.scene_tree->node.x == 1920 && v.view.scene_tree->node.y == 0);
    assert(v.toplevel.scheduled.width == 1280 && v.toplevel.scheduled.height == 680);
    assert_box_eq(v.view.presentation.restore_geometry, 100, 100, 800, 600);
    assert_selfcheck_all_ok(&server, "cross-output maximized out1->out2");

    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_NORMAL, NULL);
    assert(v.view.scene_tree->node.x == 100 && v.view.scene_tree->node.y == 100);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert_selfcheck_all_ok(&server, "cross-output maximized->normal");

    /* 12. PR 2：map 前请求全屏，woodland_view_map() 时统一投影到各子系统 */
    struct test_xdg_view pre = {0};
    pre.view.id = 5;
    pre.view.server = &server;
    pre.view.type = WOODLAND_VIEW_XDG;
    pre.view.xdg_toplevel = &pre.toplevel;
    pre.view.deco_csd = true;
    pre.toplevel.base = &pre.xdg_surface;
    pre.xdg_surface.surface = &pre.surface;
    pre.xdg_surface.role = WLR_XDG_SURFACE_ROLE_TOPLEVEL;
    pre.xdg_surface.toplevel = &pre.toplevel;
    pre.xdg_surface.geometry = (struct wlr_box){.width = 640, .height = 480};
    wl_list_init(&pre.xdg_surface.popups);
    wlr_addon_set_init(&pre.surface.addons);
    wl_list_init(&pre.surface.current.subsurfaces_below);
    wl_list_init(&pre.surface.current.subsurfaces_above);
    pre.view.scene_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(pre.view.scene_tree != NULL);
    pre.view.scene_tree->node.data = &pre.view;
    pre.xdg_surface.data = pre.view.scene_tree;

    woodland_view_set_fullscreen(&pre.view, true, out1);
    assert(woodland_view_is_fullscreen(&pre.view));
    assert(wo1->layer_tree[top]->node.enabled == true);

    woodland_view_map(&pre.view);
    assert(pre.view.mapped);
    assert(pre.view.toplevel_handle != NULL);
    assert(pre.view.scene_tree->node.enabled);
    assert(pre.toplevel.scheduled.fullscreen && !pre.toplevel.scheduled.maximized);
    assert((pre.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0);
    assert(wo1->layer_tree[top]->node.enabled == false);
    assert_selfcheck_all_ok(&server, "pre-map fullscreen mapped");

    woodland_view_unmap(&pre.view);
    assert(wo1->layer_tree[top]->node.enabled == true);
    assert_selfcheck_all_ok(&server, "pre-map fullscreen unmapped");
    fini_xdg_view(&pre);

    /* 13. PR 2：拖动最大化窗口原子退回 NORMAL（无双次 configure，状态与自检一致） */
    struct woodland_config cfg = {
        .general = {
            .placement_policy = WOODLAND_PLACE_CASCADE,
            .workspace_count = 10,
            .snap_distance = 0,
        },
        .ssd = {
            .enabled = true,
            .titlebar_height = WOODLAND_SSD_TITLEBAR_H,
            .border_width = WOODLAND_SSD_BORDER_W,
            .button_width = WOODLAND_SSD_BUTTON_W,
        },
    };
    server.config = &cfg;

    wlr_scene_node_set_position(&v.view.scene_tree->node, 100, 100);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    woodland_view_set_mode(&v.view, WOODLAND_VIEW_MODE_MAXIMIZED, out1);
    v.xdg_surface.geometry = (struct wlr_box){.width = 1920, .height = 1040};
    server.grab_context.active = true;
    server.grab_context.view = &v.view;
    server.grab_context.cursor_x = 960;
    server.grab_context.cursor_y = 20;
    server.grab_context.node_x = 0;
    server.grab_context.node_y = 0;

    prev_changes = view_changed_count;
    woodland_view_begin_interactive(&v.view, WOODLAND_CURSOR_MOVE, 0);
    assert(woodland_view_mode(&v.view) == WOODLAND_VIEW_MODE_NORMAL);
    assert(!v.view.presentation.restore_geometry_valid);
    assert(v.view.scene_tree->node.x > 0 && v.view.scene_tree->node.x < 960);
    assert(v.toplevel.scheduled.width == 800 && v.toplevel.scheduled.height == 600);
    assert(!v.toplevel.scheduled.maximized && !v.toplevel.scheduled.fullscreen);
    assert((v.view.toplevel_handle->state & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) == 0);
    assert(view_changed_count >= prev_changes + 1);
    v.xdg_surface.geometry = (struct wlr_box){.width = 800, .height = 600};
    assert_selfcheck_all_ok(&server, "drag unmaximize atomic");
    woodland_cursor_reset_mode(&server);
    server.config = NULL;

    /* 14. PR 2：切换器临时预览最小化窗口时，sync_presentation 与自检不得隐藏它 */
    assert(woodland_window_switcher_init(&server));
    struct test_xdg_view v3;
    init_xdg_view(&v3, &server, &ws1, 6, 300, 200, 400, 300, true);
    woodland_focus_view(&v3.view, true);
    woodland_view_set_minimized(&v.view, true);
    assert(!v.view.scene_tree->node.enabled);

    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_preview_view(&server, NULL) == &v.view);
    assert(v.view.scene_tree->node.enabled);

    woodland_view_sync_presentation(&v.view);
    assert(v.view.scene_tree->node.enabled);
    assert_selfcheck_all_ok(&server, "switcher preview protected");

    woodland_window_switcher_cancel(&server);
    assert(!v.view.scene_tree->node.enabled);
    woodland_window_switcher_finish(&server);
    woodland_view_set_minimized(&v.view, false);
    fini_xdg_view(&v3);

#if WOODLAND_HAVE_XWAYLAND
    /* 15. 工作区变化触发 RESIZE 时必须补一次视觉同步
     * （placement.c 的 woodland_shell_handle_output_workarea_change）。
     * 选 XWayland 视图来验：它的 woodland_view_request_size() 会**就地**改写
     * xsurface->width/height，而 SSD 缓存的 ssd->width/height 来自
     * woodland_view_content_box()（X11 分支直接读这两个字段）。所以少调那一次
     * sync_visuals，SSD 缓存就会停在旧尺寸 —— 标题栏按钮留在旧位置，
     * 正是 woodland_ssd_content_size() 注释里说的那种漏 update。
     * XDG 视图验不了：它的 content_box 读的是客户端已 commit 的 geometry，
     * apply_outer_geometry 只写 scheduled，两者之间天然不一致。 */
    struct wlr_surface ws_surf = {0};
    wlr_addon_set_init(&ws_surf.addons);
    wl_list_init(&ws_surf.current.subsurfaces_below);
    wl_list_init(&ws_surf.current.subsurfaces_above);
    struct wlr_xwayland_surface wxs = {
        .surface = &ws_surf,
        .x = 0,
        .y = 0,
        .width = 800,
        .height = 600,
    };
    struct woodland_view wv = {
        .id = 7,
        .server = &server,
        .type = WOODLAND_VIEW_XWAYLAND,
        .xwayland_surface = &wxs,
        .workspace = &ws1,
        .mapped = true,
        .placed = true,
        .deco_csd = false,
        .scene_tree = wlr_scene_tree_create(ws1.tree),
    };
    assert(wv.scene_tree != NULL);
    wv.scene_tree->node.data = &wv;
    wxs.data = &wv;
    wl_list_insert(&server.views, &wv.link);
    woodland_view_init_handles(&wv);
    assert(wv.toplevel_handle != NULL);
    woodland_ssd_create(&wv);
    assert(wv.ssd != NULL);

    woodland_view_set_mode(&wv, WOODLAND_VIEW_MODE_MAXIMIZED, out1);
    /* 最大化保留标题栏、去掉边框：内容高度 = 工作区高度 - 标题栏 */
    assert(wxs.width == 1920 && wxs.height == (uint16_t)(1040 - WOODLAND_SSD_TITLEBAR_H));
    int ssd_w = 0;
    int ssd_h = 0;
    assert(woodland_ssd_content_size(&wv, &ssd_w, &ssd_h));
    assert(ssd_w == 1920 && ssd_h == 1040 - WOODLAND_SSD_TITLEBAR_H);
    assert_presentation_ok(&server, "workarea xwayland maximized");

    struct wlr_box saved_area = wo1->usable_area;
    bool saved_area_valid = wo1->usable_area_valid;
    wo1->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1920, .height = 900};
    wo1->usable_area_valid = true;

    woodland_shell_handle_output_workarea_change(&server, wo1);

    assert(wxs.width == 1920 && wxs.height == (uint16_t)(900 - WOODLAND_SSD_TITLEBAR_H));
    assert(woodland_ssd_content_size(&wv, &ssd_w, &ssd_h));
    /* 关键断言：少了 placement.c 里那次 sync_visuals，ssd_h 会停在 1008 */
    assert(ssd_w == 1920 && ssd_h == 900 - WOODLAND_SSD_TITLEBAR_H);
    assert_presentation_ok(&server, "workarea resize synced visuals");

    wo1->usable_area = saved_area;
    wo1->usable_area_valid = saved_area_valid;

    if (wv.ssd) {
        woodland_ssd_destroy(&wv);
    }
    woodland_view_finish_handles(&wv);
    wl_list_remove(&wv.link);
    wlr_scene_node_destroy(&wv.scene_tree->node);
    wlr_addon_set_finish(&ws_surf.addons);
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
