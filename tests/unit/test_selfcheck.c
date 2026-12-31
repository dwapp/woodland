// SPDX-License-Identifier: GPL-2.0-only
/*
 * 不变量检查单测。
 *
 * 造一批"状态不自洽"的假视图，断言对应那条检查失败、且失败信息指向
 * 正确的视图。这是自检模块的价值所在：把 PR #8 评审里"两扇窗口标题栏
 * 同时是激活色"那类问题变成一条可断言的规则。
 *
 * 假窗口要给到 xdg_toplevel 和一个哑 surface：焦点检查要求"焦点视图
 * 能收键盘"，没有 surface 会正当地判失败。
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <wayland-server-core.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_data_device.h>
#include "scene.h"
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/edges.h>

#include "selfcheck.h"
#include "layer.h"
#include "output.h"
#include "show_desktop.h"
#include "ssd.h"
#include "util/json.h"
#include "view.h"
#include "window_switcher.h"
#include "woodland.h"
#include "workspace.h"

struct fake_view {
    struct woodland_view view;
    struct wlr_xdg_toplevel toplevel;
    struct wlr_xdg_surface xdg_surface;   /* toplevel->base 指向它 */
    struct wlr_surface surface;
};

static void fake_init(struct fake_view *fake, struct woodland_server *server,
                      uint32_t id, struct woodland_workspace *ws) {
    memset(fake, 0, sizeof(*fake));
    fake->view.server = server;
    fake->view.id = id;
    fake->view.type = WOODLAND_VIEW_XDG;
    fake->view.xdg_toplevel = &fake->toplevel;
    /* base 是指针（wlr_xdg_toplevel.base），必须指到一个真实存在的结构上 */
    fake->toplevel.base = &fake->xdg_surface;
    fake->xdg_surface.surface = &fake->surface;
    fake->view.scene_tree = wlr_scene_tree_create(ws->tree);
    fake->view.mapped = true;
    fake->view.workspace = ws;
}

/* 同时改两处：我们的记录、xdg configure 里的 activated 位 */
static void fake_set_activated(struct fake_view *fake, bool on) {
    fake->view.activated = on;
    fake->toplevel.scheduled.activated = on;
}

static const struct woodland_check *find(const struct woodland_check *checks,
                                         int n, const char *name) {
    for (int i = 0; i < n; i++) {
        if (strcmp(checks[i].name, name) == 0) {
            return &checks[i];
        }
    }
    assert(!"check not found");
    return NULL;
}

static int run(struct woodland_server *server,
               struct woodland_check *checks) {
    return woodland_selfcheck_collect(server, checks, WOODLAND_SELFCHECK_MAX);
}

static void assert_all_ok(struct woodland_server *server, const char *stage) {
    struct woodland_check out[WOODLAND_SELFCHECK_MAX];
    int n = run(server, out);
    for (int i = 0; i < n; i++) {
        if (!out[i].ok) {
            fprintf(stderr, "unexpected failure at %s: %s (expected %s, got %s)\n",
                    stage, out[i].name, out[i].expected, out[i].actual);
            assert(0);
        }
    }
}

int main(void) {
    struct woodland_server server = {0};
    wl_list_init(&server.views);
    wl_list_init(&server.workspaces);
    wl_list_init(&server.outputs);
    /* 切换器 / 显示桌面 init 会订阅这些信号（零初始化的 wl_signal 不能插链） */
    wl_signal_init(&server.view_mapped);
    wl_signal_init(&server.view_unmapped);
    wl_signal_init(&server.view_changed);
    server.scene = wlr_scene_create();
    assert(server.scene);

    struct woodland_workspace ws1 = {.server = &server, .name = "1"};
    struct woodland_workspace ws2 = {.server = &server, .name = "2"};
    ws1.tree = wlr_scene_tree_create(&server.scene->tree);
    ws2.tree = wlr_scene_tree_create(&server.scene->tree);
    assert(ws1.tree && ws2.tree);
    server.active_workspace = &ws1;

    /* ---------- 空状态：全部通过 ---------- */
    struct woodland_check out[WOODLAND_SELFCHECK_MAX];
    int n = run(&server, out);
    assert(n == 15);
    assert_all_ok(&server, "empty");

    /* ---------- 壁纸树必须在 scene 最底层 ---------- */
    /*
     * 没有壁纸树（没建协议层）不算失败：上一步的 assert_all_ok 已经覆盖。
     * 这里造一个"建了但没压底"的树——也就是输出热插拔把基线顶上去之后的
     * 形状——断言它被抓出来。
     */
    struct wlr_scene_tree *wallpaper = wlr_scene_tree_create(&server.scene->tree);
    assert(wallpaper);
    server.wallpaper_tree = wallpaper;
    n = run(&server, out);
    const struct woodland_check *wp = find(out, n, "wallpaper_below_layers");
    assert(!wp->ok);
    assert(strstr(wp->actual, "something else"));

    wlr_scene_node_lower_to_bottom(&wallpaper->node);
    assert_all_ok(&server, "wallpaper lowered");
    server.wallpaper_tree = NULL;
    wlr_scene_node_destroy(&wallpaper->node);

    /* ---------- 拖拽图标树：空闲时必须关着，拖拽中必须开着且置顶 ---------- */
    /*
     * 没有图标树（没 init 拖拽）不算失败，上面几步已经覆盖。这里造出
     * "拖完了但树还亮着"的形状——症状是屏幕上留着一个拖拽影子。
     */
    struct woodland_dnd *dnd = &server.dnd;
    dnd->icons = wlr_scene_tree_create(&server.scene->tree);
    assert(dnd->icons);
    wlr_scene_node_set_enabled(&dnd->icons->node, true);
    n = run(&server, out);
    const struct woodland_check *dnd_check = find(out, n, "dnd_icon");
    assert(!dnd_check->ok);
    assert(strstr(dnd_check->actual, "still enabled"));

    wlr_scene_node_set_enabled(&dnd->icons->node, false);
    assert_all_ok(&server, "idle dnd tree disabled");

    /* 拖拽中：树要开着、在最上层，图标节点可以没有（客户端不设图标） */
    struct wlr_drag drag = {0};
    dnd->drag = &drag;
    n = run(&server, out);
    assert(!find(out, n, "dnd_icon")->ok); /* 还关着 → 图标看不见 */
    wlr_scene_node_set_enabled(&dnd->icons->node, true);
    assert_all_ok(&server, "dragging with icon tree on top");
    wlr_scene_node_lower_to_bottom(&dnd->icons->node);
    n = run(&server, out);
    assert(!find(out, n, "dnd_icon")->ok); /* 被顶下去 → 会被 panel 盖住 */
    dnd->drag = NULL;
    wlr_scene_node_destroy(&dnd->icons->node);
    dnd->icons = NULL;

    /* ---------- 一个正常聚焦的视图：全部通过 ---------- */
    struct fake_view a;
    fake_init(&a, &server, 1, &ws1);
    wl_list_insert(&server.views, &a.view.link);
    server.focused_view = &a.view;
    fake_set_activated(&a, true);
    assert_all_ok(&server, "single focused view");

    /* 焦点还在、但激活态被清 → activated_unique 失败（"标题栏不变色"） */
    fake_set_activated(&a, false);
    n = run(&server, out);
    assert(!find(out, n, "activated_unique")->ok);
    fake_set_activated(&a, true);

    /* ---------- 两扇窗口同时激活（PR #8 那个 bug 的形状）---------- */
    struct fake_view b;
    fake_init(&b, &server, 2, &ws1);
    fake_set_activated(&b, true);
    wl_list_insert(server.views.next, &b.view.link);   /* b 在最上 */

    n = run(&server, out);
    const struct woodland_check *act = find(out, n, "activated_unique");
    assert(!act->ok);
    assert(strcmp(act->actual, "2 activated views") == 0);

    fake_set_activated(&b, false);
    assert_all_ok(&server, "back to single active");

    /* ---------- 焦点指向不可聚焦的视图 ---------- */
    server.focused_view = &b.view;
    fake_set_activated(&a, false);
    fake_set_activated(&b, true);
    b.view.presentation.minimized = true;
    n = run(&server, out);
    const struct woodland_check *focus = find(out, n, "focused_view_valid");
    assert(!focus->ok);
    assert(strstr(focus->actual, "not focusable"));

    /* ---------- 场景树挂到别的工作区 ---------- */
    b.view.presentation.minimized = false;
    wlr_scene_node_reparent(&b.view.scene_tree->node, ws2.tree);
    n = run(&server, out);
    const struct woodland_check *ws = find(out, n, "mapped_in_workspace");
    assert(!ws->ok);
    assert(strstr(ws->actual, "scene_tree not under workspace tree"));
    wlr_scene_node_reparent(&b.view.scene_tree->node, ws1.tree);
    assert_all_ok(&server, "reparented back");

    /* ---------- tag 窗口的场景树在专用树下，不算"挂错工作区" ---------- */
    /*
     * privileged-overlay / snap-mask / im-candidate-panel 窗口被搬进专用树，
     * 本来就不在 workspace->tree 下；它们的归属由 special_trees_consistent
     * 按 tag_kind 校验。mapped_in_workspace 若不豁免，任何 tag 窗口一出现
     * self_check 就会报错（冒烟 smoke-tag 抓到过这个）。
     */
    server.focused_view = NULL;
    fake_set_activated(&b, false);
    server.privileged_overlay_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.privileged_overlay_tree);
    b.view.tag_kind = WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY;
    wlr_scene_node_reparent(&b.view.scene_tree->node, server.privileged_overlay_tree);
    n = run(&server, out);
    assert(find(out, n, "mapped_in_workspace")->ok);
    assert(find(out, n, "special_trees_consistent")->ok);
    /* 豁免只针对 tag 窗口：同样的位置，tag_kind 一撤销就必须被抓出来 */
    b.view.tag_kind = WOODLAND_VIEW_TAG_NONE;
    n = run(&server, out);
    assert(!find(out, n, "mapped_in_workspace")->ok);
    /* 还原 */
    wlr_scene_node_reparent(&b.view.scene_tree->node, ws1.tree);
    wlr_scene_node_destroy(&server.privileged_overlay_tree->node);
    server.privileged_overlay_tree = NULL;
    fake_set_activated(&b, true);
    server.focused_view = &b.view;
    assert_all_ok(&server, "tag exemption restored");

    /* 链表里留着已卸载或销毁中的视图 */
    server.focused_view = NULL;
    fake_set_activated(&b, false);
    b.view.mapped = false;
    n = run(&server, out);
    assert(!find(out, n, "views_list_intact")->ok);
    /* mapped=0 的视图不再参与工作区检查，那条仍然成立 */
    assert(find(out, n, "mapped_in_workspace")->ok);
    b.view.mapped = true;
    assert_all_ok(&server, "remapped");

    b.view.destroying = true;
    n = run(&server, out);
    const struct woodland_check *vl = find(out, n, "views_list_intact");
    assert(!vl->ok);
    assert(strstr(vl->actual, "1 destroying=1"));
    b.view.destroying = false;
    assert_all_ok(&server, "alive again");

    /* ---------- 切换器快照：面板开着时每一项都还得是活的、还是合法目标 ---------- */
    /*
     * 这条抓的是 view_unmapped 监听的漏挂/漏摘。下面故意只改 mapped、不发
     * 信号，模拟"监听没挂上"的形状——面板外观上看不出来（最多少一行），
     * 但快照里那一项已经不该在候选里了。
     */
    assert(woodland_window_switcher_init(&server));
    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_is_active(&server));
    assert_all_ok(&server, "switcher open");

    /*
     * 最小化的候选是**合法**的（面板上那行标"已最小化"，提交时恢复）：
     * 自检在这一格必须保持绿，否则"最小化窗口进列表"这条功能一上线就被
     * 自己的不变量判红。
     */
    b.view.presentation.minimized = true;
    wlr_scene_node_set_enabled(&b.view.scene_tree->node, false);
    assert_all_ok(&server, "a minimized candidate is still valid");
    b.view.presentation.minimized = false;
    wlr_scene_node_set_enabled(&b.view.scene_tree->node, true);

    /* 切换器正在预览的窗口即使处于最小化，scene 仍启用以显示预览 */
    a.view.presentation.minimized = true;
    assert_all_ok(&server, "minimized preview view remains valid");
    a.view.presentation.minimized = false;

    b.view.mapped = false;
    n = run(&server, out);
    const struct woodland_check *sw = find(out, n, "switcher_snapshot");
    assert(!sw->ok);
    assert(strstr(sw->actual, "no longer a valid target"));
    b.view.mapped = true;
    assert_all_ok(&server, "switcher healthy again");

    /* 模拟候选已从 server->views 摘除但未通知切换器：必须走 !view_in_list 且不解引用 */
    wl_list_remove(&b.view.link);
    n = run(&server, out);
    sw = find(out, n, "switcher_snapshot");
    assert(!sw->ok);
    assert(strstr(sw->actual, "is not in server->views"));
    wl_list_insert(&server.views, &b.view.link);
    assert_all_ok(&server, "switcher list restored");

    /* 收起后面板不再持有候选；自检也该回到绿 */
    woodland_window_switcher_cancel(&server);
    assert_all_ok(&server, "switcher cancelled");
    woodland_window_switcher_finish(&server);
    assert(server.window_switcher == NULL);

    /* ---------- show_desktop 状态一致性 ---------- */
    assert(woodland_show_desktop_init(&server));
    assert_all_ok(&server, "show_desktop initialized");

    /* 未激活却残留隐藏标记 */
    b.view.show_desktop_hidden = true;
    n = run(&server, out);
    const struct woodland_check *sd_chk = find(out, n, "show_desktop_state");
    assert(!sd_chk->ok);
    assert(strstr(sd_chk->actual, "inactive but flagged=1"));
    b.view.show_desktop_hidden = false;
    assert_all_ok(&server, "show_desktop clean again");

    /* 正常进入显示桌面 */
    assert(woodland_show_desktop_show(&server));
    assert_all_ok(&server, "show_desktop active");

    /* 激活态下被标记窗口没最小化 */
    b.view.presentation.minimized = false;
    n = run(&server, out);
    sd_chk = find(out, n, "show_desktop_state");
    assert(!sd_chk->ok);
    assert(strstr(sd_chk->actual, "first view#2"));
    b.view.presentation.minimized = true;
    assert_all_ok(&server, "show_desktop minimized restored");

    /* 激活态下被标记窗口跨到非当前工作区 */
    b.view.workspace = &ws2;
    n = run(&server, out);
    sd_chk = find(out, n, "show_desktop_state");
    assert(!sd_chk->ok);
    assert(strstr(sd_chk->actual, "same_ws=0"));
    b.view.workspace = &ws1;
    assert_all_ok(&server, "show_desktop workspace restored");

    assert(woodland_show_desktop_hide(&server));
    assert_all_ok(&server, "show_desktop hidden restored");
    woodland_show_desktop_finish(&server);
    assert(server.show_desktop == NULL);

    /* ---------- xdg configure 的 activated 与状态不符 ---------- */
    fake_set_activated(&b, false);
    b.toplevel.scheduled.activated = true;   /* configure 说激活了，记录说没激活 */
    n = run(&server, out);
    const struct woodland_check *xdg = find(out, n, "xdg_activated_matches");
    assert(!xdg->ok);
    assert(strstr(xdg->actual, "view#2"));

    b.toplevel.scheduled.activated = false;
    assert_all_ok(&server, "xdg configure synced");

    /* ---------- 呈现状态不变量：非普通态缺恢复几何 / 协议-场景脱节 / 非法枚举 ---------- */
    b.view.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    b.view.presentation.restore_geometry_valid = false;
    n = run(&server, out);
    const struct woodland_check *pres = find(out, n, "presentation_state_valid");
    assert(!pres->ok);
    assert(strstr(pres->actual, "without restore_geometry"));

    b.view.presentation.restore_geometry_valid = true;
    n = run(&server, out);
    pres = find(out, n, "presentation_state_valid");
    assert(!pres->ok);
    assert(strstr(pres->actual, "xdg mismatch"));

    woodland_view_sync_presentation(&b.view);
    assert(b.toplevel.scheduled.maximized);
    assert_all_ok(&server, "maximized synced via projection");

    b.view.presentation.minimized = true;
    n = run(&server, out);
    pres = find(out, n, "presentation_state_valid");
    assert(!pres->ok);
    assert(strstr(pres->actual, "scene visibility mismatch"));

    woodland_view_sync_presentation(&b.view);
    assert(!b.view.scene_tree->node.enabled);
    assert_all_ok(&server, "minimized synced via projection");

    b.view.presentation.minimized = false;
    b.view.presentation.mode = (enum woodland_view_mode)99;
    n = run(&server, out);
    pres = find(out, n, "presentation_state_valid");
    assert(!pres->ok);
    assert(strstr(pres->actual, "invalid mode"));

    b.view.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    b.view.presentation.restore_geometry_valid = false;
    woodland_view_sync_presentation(&b.view);
    assert(b.view.scene_tree->node.enabled);
    assert(!b.toplevel.scheduled.maximized && !b.toplevel.scheduled.fullscreen);
    assert_all_ok(&server, "presentation state restored to normal");

    /* ---------- 放置与交互状态不变量：互斥边界与 DDE role 一致性 ---------- */
    b.view.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    b.view.presentation.restore_geometry_valid = true;
    woodland_view_sync_presentation(&b.view);
    b.view.snapped_edges = WLR_EDGE_LEFT;
    n = run(&server, out);
    const struct woodland_check *plc = find(out, n, "placement_state_valid");
    assert(!plc->ok);
    assert(strstr(plc->actual, "mode=maximized with snapped_edges="));

    b.view.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    b.view.presentation.restore_geometry_valid = false;
    woodland_view_sync_presentation(&b.view);
    b.view.snapped_edges = WLR_EDGE_TOP;
    n = run(&server, out);
    plc = find(out, n, "placement_state_valid");
    assert(!plc->ok);
    assert(strstr(plc->actual, "snapped_edges=top must be MAXIMIZED"));
    b.view.snapped_edges = 0;

    b.view.dde_shell.active = true;
    b.view.dde_shell.role = WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP;
    b.view.always_on_top = false;
    n = run(&server, out);
    plc = find(out, n, "placement_state_valid");
    assert(!plc->ok);
    assert(strstr(plc->actual, "always_on_top=0 disagrees with dde_role=2"));
    b.view.dde_shell.active = false;
    b.view.dde_shell.role = WOODLAND_DDE_SHELL_ROLE_NORMAL;
    assert_all_ok(&server, "placement invariants clean");

    /* ---------- JSON 输出：ok/failures 与失败项字段 ---------- */
    struct woodland_json json;
    woodland_json_init(&json);
    fake_set_activated(&a, true);            /* 焦点为空却激活 → 至少一条失败 */
    int failures = woodland_selfcheck_run(&server, &json);
    assert(failures >= 1);
    const char *text = woodland_json_data(&json);
    assert(strstr(text, "\"ok\":false"));
    assert(strstr(text, "\"failures\":"));
    assert(strstr(text, "\"expected\":"));
    assert(strstr(text, "\"actual\":"));
    woodland_json_finish(&json);
    fake_set_activated(&a, false);

    /* 修好之后 ok:true、没有 expected/actual 噪音 */
    woodland_json_init(&json);
    failures = woodland_selfcheck_run(&server, &json);
    assert(failures == 0);
    text = woodland_json_data(&json);
    assert(strstr(text, "\"ok\":true"));
    assert(strstr(text, "\"expected\"") == NULL);
    woodland_json_finish(&json);

    /*
     * ---------- 链表成环：报出来，而不是让自检把自己挂住 ----------
     *
     * 其余检查都用 wl_list_for_each 无界遍历，环一旦存在它们会死循环；
     * 一个用来诊断问题的自检把合成器冻住，比它想报的 bug 更糟。
     * 所以致命那条一失败就必须收手。
     */
    a.view.link.next = &a.view.link;   /* 自环：从表头出发永远回不到 sentinel */
    n = run(&server, out);
    assert(n == 1);          /* 只跑到 views_list_intact 就停 */
    assert(strcmp(out[0].name, "views_list_intact") == 0);
    assert(!out[0].ok);
    assert(out[0].fatal);
    assert(strstr(out[0].actual, "did not terminate"));
    assert(strstr(out[0].actual, "dependent checks skipped"));

    a.view.link.next = &server.views;    /* 还原成单链表 */
    assert_all_ok(&server, "list repaired");

    /* ---------- tag 特判树的不变量 ---------- */
    /*
     * 两种情况会被抓出来：两棵树不相邻（有人插了一棵树进来，典型是
     * session_lock 建锁屏树后忘了重抬），以及归类的窗口没挂在自己那棵树上
     * （reparent 失败或回滚漏了）。
     */
    server.popup_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.popup_tree);
    server.snap_mask_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.snap_mask_tree);
    server.privileged_overlay_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.privileged_overlay_tree);
    /*
     * 这三棵树是尾插创建的，初始顺序天然是 popup < snap < priv，但"位置已收敛"
     * 的标志由 raise_special_trees() 置位——生产路径上 server.c 建完就调。
     */
    woodland_server_raise_special_trees(&server, false);
    assert_all_ok(&server, "special trees adjacent");

    /*
     * 只插一棵临时树到专用树之上（不插进它们之间）：相邻性仍然成立，
     * layer tree / popup 也都还在专用树之下，所以这一条必须**通过**——
     * session-lock、窗口菜单这类临时树本来就允许压在专用树上面。
     */
    struct wlr_scene_tree *on_top = wlr_scene_tree_create(&server.scene->tree);
    assert(on_top);
    wlr_scene_node_raise_to_top(&on_top->node);
    assert_all_ok(&server, "transient tree above special trees is legal");
    wlr_scene_node_destroy(&on_top->node);

    /*
     * 插一棵树到两棵专用树之间 → 相邻性被破坏。
     * 用 place_above 精确插进 snap_mask 与 privileged_overlay 之间，
     * 模拟"有人在这两棵树之间新建了一棵"（treeland 未来加新特判层时会发生）。
     */
    const struct woodland_check *st;
    struct wlr_scene_tree *intruder = wlr_scene_tree_create(&server.scene->tree);
    assert(intruder);
    wlr_scene_node_place_above(&intruder->node, &server.snap_mask_tree->node);
    n = run(&server, out);
    st = find(out, n, "special_trees_consistent");
    assert(!st->ok);
    assert(strstr(st->actual, "not adjacent"));

    wlr_scene_node_destroy(&intruder->node);

    /*
     * 热插拔事故形态：新建的 layer tree 被尾插到 scene 根末尾，压过专用树
     * （output.c 建完 layer tree 后没有重抬专用树就是这个样子）。
     * 注意此时 popup 仍紧邻 snap 之下，所以旧断言"两树相邻"照样通过——
     * 只有按 scene 根顺序扫"layer tree 是否高于专用树"才抓得到。
     */
    struct woodland_output fake = { 0 };
    wl_list_init(&fake.link);
    fake.layer_tree[3] = wlr_scene_tree_create(&server.scene->tree);
    assert(fake.layer_tree[3]);
    wl_list_insert(&server.outputs, &fake.link);
    n = run(&server, out);
    st = find(out, n, "special_trees_consistent");
    assert(!st->ok);
    assert(strstr(st->actual, "layer tree sits above"));

    /*
     * 照 output.c 的修复动作走一遍：先把 popup 放回 layer[3] 之上，
     * 再 raise_special_trees。做完必须全绿——证明修复手段与断言是配对的。
     */
    wlr_scene_node_place_above(&server.popup_tree->node, &fake.layer_tree[3]->node);
    woodland_server_raise_special_trees(&server, false);
    assert_all_ok(&server, "special trees re-raised after hotplug");

    /*
     * xwayland_unmanaged_tree 层级不变量：
     *   layer_tree[0..2] (BG/BOTTOM/TOP) < xwayland_unmanaged_tree < layer_tree[3] (OVERLAY)
     *     < popup_tree < snap_mask_tree < privileged_overlay_tree
     */
    fake.layer_tree[2] = wlr_scene_tree_create(&server.scene->tree);
    assert(fake.layer_tree[2]);
    wlr_scene_node_place_below(&fake.layer_tree[2]->node, &fake.layer_tree[3]->node);
    server.xwayland_unmanaged_tree = wlr_scene_tree_create(&server.scene->tree);
    assert(server.xwayland_unmanaged_tree);
    woodland_server_place_xwayland_unmanaged_tree(&server);
    assert_all_ok(&server, "xwayland_unmanaged_tree ordered between top and overlay");

    /* 违规 1：压在 snap_mask_tree 之上 */
    wlr_scene_node_place_above(&server.xwayland_unmanaged_tree->node, &server.snap_mask_tree->node);
    n = run(&server, out);
    st = find(out, n, "special_trees_consistent");
    assert(!st->ok);

    /* 违规 2：压在 OVERLAY (layer_tree[3]) 之上 */
    wlr_scene_node_place_above(&server.xwayland_unmanaged_tree->node, &fake.layer_tree[3]->node);
    n = run(&server, out);
    st = find(out, n, "special_trees_consistent");
    assert(!st->ok);
    assert(strstr(st->actual, "overlay"));

    /* 违规 3：热插拔后被 TOP (layer_tree[2]) 压在底下 */
    wlr_scene_node_place_below(&server.xwayland_unmanaged_tree->node, &fake.layer_tree[2]->node);
    n = run(&server, out);
    st = find(out, n, "special_trees_consistent");
    assert(!st->ok);
    assert(strstr(st->actual, "xwayland_unmanaged_tree"));

    /* 通过单一 helper 恢复不变量 */
    woodland_server_place_xwayland_unmanaged_tree(&server);
    assert_all_ok(&server, "xwayland_unmanaged_tree restored after hotplug");

    wlr_scene_node_destroy(&server.xwayland_unmanaged_tree->node);
    server.xwayland_unmanaged_tree = NULL;

    wl_list_remove(&fake.link);
    wlr_scene_node_destroy(&fake.layer_tree[2]->node);
    fake.layer_tree[2] = NULL;
    wlr_scene_node_destroy(&fake.layer_tree[3]->node);
    fake.layer_tree[3] = NULL;

    server.popup_tree = NULL;
    server.snap_mask_tree = NULL;
    server.privileged_overlay_tree = NULL;
    assert_all_ok(&server, "intruder removed");

    /* 释放场景树：不清的话 LeakSanitizer 会把测试自身当泄漏源，
     * 真出问题时反而被这堆噪音埋掉 */
    wlr_scene_node_destroy(&server.scene->tree.node);

    return 0;
}
