// SPDX-License-Identifier: GPL-2.0-only
/*
 * 布局单测：四种布局的几何、成员表语义、每工作区独立布局。
 *
 * 断言的是"外框落在哪"，不是像素级相等——整数除法与客户端尺寸夹取都会带来
 * 1~2px 的偏差，所以每个断言都留了容差。
 *
 * 视图用栈上对象 + 真实 scene_tree（应用几何要写场景节点位置），不起真实
 * surface / 客户端：布局只关心外框，不关心内容由谁画。
 */
#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>

#include <wayland-server-core.h>
#include <wlr/backend/headless.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/edges.h>
#include "scene.h"

#include "config.h"
#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland/xwayland.h>
#endif

#include "action.h"
#include "focus.h"
#include "harness.h"
#include "layout.h"
#include "output.h"
#include "placement.h"
#include "rule_apply.h"
#include "ssd.h"
#include "view.h"
#include "window_rules.h"
#include "woodland.h"
#include "workspace.h"

/* ---------- 小工具 ---------- */

static struct woodland_output *output_for(struct woodland_server *server,
                                          struct wlr_output *wlr_output)
{
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wlr_output == wlr_output) {
            return output;
        }
    }
    return NULL;
}

/*
 * 造一个可参与平铺的视图：mapped、有 scene_tree、归属给定工作区。
 *
 * 布局要求 scene_tree 存在（几何要写场景节点），所以这里真的建一个节点挂到
 * 工作区树下。XDG 类型且 xdg_toplevel 为 NULL 时，woodland_view_request_size /
 * set_tiled / content_box 都走空判分支，不会崩。
 */
static void make_view(struct woodland_view *view, struct woodland_server *server,
                      struct woodland_workspace *ws)
{
    memset(view, 0, sizeof(*view));
    view->server = server;
    view->mapped = true;
    view->workspace = ws;
    view->type = WOODLAND_VIEW_XDG;
    view->scene_tree = wlr_scene_tree_create(ws->tree ? ws->tree : &server->scene->tree);
    assert(view->scene_tree);
    /*
     * 尾插：server->views 的顺序就是创建顺序，布局按它定"谁是 master"。
     * 头插会让最后创建的窗口排在最前，断言里的 a/b/c 角色就全反了。
     */
    wl_list_insert(server->views.prev, &view->link);
}

/*
 * 布局给成员算出的目标外框。
 *
 * 读 target 而不是视图的实际外框：布局只是**请求**客户端改尺寸（xdg set_size /
 * X11 configure），单测里没有真实客户端，content box 永远是 0，实际外框量不出
 * 布局的意图。target 才是"布局打算让它多大"。
 */
static struct wlr_box target_of(struct woodland_workspace *ws, struct woodland_view *view)
{
    struct woodland_layout_member *member = woodland_layout_member_of(&ws->layout, view);
    assert(member != NULL);
    return member->target;
}

/*
 * 拆掉一个测试视图：先从布局成员表摘掉，再出链表、销毁场景节点。
 *
 * 顺序有讲究：只销毁场景节点不清成员表的话，下一个用例的 sync_members 会
 * 看到"还 mapped、scene_tree 非空"的悬空成员并把它算进布局，邻居与几何断言
 * 都会莫名其妙地错。生产路径由 view_detach_from_desktop 负责摘除。
 */
static void drop_view(struct woodland_server *server, struct woodland_workspace *ws,
                      struct woodland_view *view)
{
    woodland_layout_remove(&ws->layout, view);
    if (view->ssd) {
        woodland_ssd_destroy(view);
        view->ssd = NULL;
    }
    wl_list_remove(&view->link);
    if (view->scene_tree) {
        wlr_scene_node_destroy(&view->scene_tree->node);
        view->scene_tree = NULL;
    }
    (void)server;
}

static bool near(int a, int b)
{
    return abs(a - b) <= 2;
}

/* 工作区的可用区（布局坐标）。 */
static struct wlr_box area_of(struct woodland_workspace *ws)
{
    struct wlr_box area = {0};
    bool ok = woodland_layout_work_area(&ws->layout, &area);
    assert(ok);
    return area;
}

/* 给测试视图挂最小假 xdg_toplevel，模拟真实内容尺寸并可观测下发的 scheduled 尺寸。 */
struct fake_xdg {
    struct wlr_xdg_toplevel toplevel;
    struct wlr_xdg_surface base;
};

static void attach_fake_xdg(struct woodland_view *view, struct fake_xdg *fx,
                            int w, int h)
{
    memset(fx, 0, sizeof(*fx));
    fx->base.geometry = (struct wlr_box){0, 0, w, h};
    fx->toplevel.base = &fx->base;
    view->xdg_toplevel = &fx->toplevel;
}

static void assert_outer_inside(const struct wlr_box *outer, const struct wlr_box *area)
{
    assert(outer->x >= area->x);
    assert(outer->y >= area->y);
    assert(outer->x + outer->width <= area->x + area->width);
    assert(outer->y + outer->height <= area->y + area->height);
}

static void assert_origins_distinct(const struct wlr_box *boxes, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        for (size_t j = i + 1; j < n; j++) {
            assert(abs(boxes[i].x - boxes[j].x) > 4 ||
                   abs(boxes[i].y - boxes[j].y) > 4);
        }
    }
}

static struct wlr_box restored_outer_of(const struct woodland_view *view)
{
    struct woodland_ssd_margins m;
    woodland_ssd_get_margins((struct woodland_view *)view, &m);
    int cw = 0, ch = 0;
    if (view->xdg_toplevel && view->xdg_toplevel->scheduled.width > 0) {
        cw = (int)view->xdg_toplevel->scheduled.width;
        ch = (int)view->xdg_toplevel->scheduled.height;
    } else {
        struct wlr_box content;
        woodland_view_content_box(view, &content);
        cw = content.width;
        ch = content.height;
    }
    return (struct wlr_box){
        .x = view->scene_tree->node.x - m.left,
        .y = view->scene_tree->node.y - m.top,
        .width = cw + m.left + m.right,
        .height = ch + m.top + m.bottom,
    };
}

/* ==================== 模式解析 ==================== */

static void test_mode_names(void)
{
    enum woodland_layout_mode mode;

    assert(woodland_layout_mode_parse("stacking", &mode) &&
           mode == WOODLAND_LAYOUT_STACKING);
    assert(woodland_layout_mode_parse("master", &mode) &&
           mode == WOODLAND_LAYOUT_MASTER);
    assert(woodland_layout_mode_parse("scrolling", &mode) &&
           mode == WOODLAND_LAYOUT_SCROLLING);
    assert(woodland_layout_mode_parse("monocle", &mode) &&
           mode == WOODLAND_LAYOUT_MONOCLE);
    /* 认不出的名字必须失败，配置层据此"当没写"，而不是退到某个默认布局。 */
    assert(!woodland_layout_mode_parse("dwindle", &mode));
    assert(!woodland_layout_mode_parse(NULL, &mode));
    assert(!woodland_layout_mode_parse("master", NULL));

    assert(strcmp(woodland_layout_mode_name(WOODLAND_LAYOUT_STACKING), "stacking") == 0);
    assert(strcmp(woodland_layout_mode_name(WOODLAND_LAYOUT_MASTER), "master") == 0);
    assert(strcmp(woodland_layout_mode_name(WOODLAND_LAYOUT_SCROLLING), "scrolling") == 0);
    assert(strcmp(woodland_layout_mode_name(WOODLAND_LAYOUT_MONOCLE), "monocle") == 0);

    /* ops_for 必须给出与模式一致的 ops。 */
    assert(woodland_layout_ops_for(WOODLAND_LAYOUT_MASTER)->mode == WOODLAND_LAYOUT_MASTER);
    assert(woodland_layout_ops_for(WOODLAND_LAYOUT_SCROLLING)->mode ==
           WOODLAND_LAYOUT_SCROLLING);
    assert(woodland_layout_ops_for(WOODLAND_LAYOUT_MONOCLE)->mode ==
           WOODLAND_LAYOUT_MONOCLE);
    assert(woodland_layout_ops_for(WOODLAND_LAYOUT_STACKING)->mode ==
           WOODLAND_LAYOUT_STACKING);

    /* 模式总数只是哨兵，不能被当成合法布局切进去。 */
    struct woodland_layout probe = {0};
    woodland_layout_init(&probe, NULL);
    woodland_layout_set_mode(&probe, WOODLAND_LAYOUT_MONOCLE);
    woodland_layout_set_mode(&probe, WOODLAND_LAYOUT_MODE_COUNT);
    assert(woodland_layout_mode(&probe) == WOODLAND_LAYOUT_MONOCLE);
    woodland_layout_finish(&probe);
}

/* ==================== 平铺：装饰与几何请求 ==================== */

/*
 * 平铺成员的三条硬约束：
 *   1. margins 归零 —— 布局不画 SSD，窗口内容必须正好占满格子；
 *   2. 交互式 move/resize 一律忽略 —— 几何归布局管；
 *   3. is_tiled / would_tile 两个口径分别对运行期与协商期负责。
 *
 * 装饰协商本身（xdg-decoration 的 set_mode）要真客户端才能验，这里只断言
 * margins 与请求拦截，这两样是协商结果的**几何后果**。
 */
static void test_tiled_decoration_and_requests(struct woodland_server *server,
                                               struct woodland_workspace *ws)
{
    struct woodland_view a;
    make_view(&a, server, ws);
    /* 策略位是 CSD（默认）：平铺下合成器既不画 SSD，边距也必须为 0。 */
    a.deco_csd = true;

    /* stacking：不是成员，would_tile / is_tiled 都为假。 */
    assert(!woodland_layout_view_is_tiled(&a));
    assert(!woodland_layout_view_would_tile(&a, ws));

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_view_is_tiled(&a));

    /*
     * 协商口径：策略位是 CSD 也必须回 SERVER_SIDE —— 客户端据此撤掉自绘标题栏，
     * 合成器这边又不画 SSD，窗口内容才能占满格子。
     */
    assert(woodland_view_decoration_mode(&a) == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    a.deco_csd = false;
    assert(woodland_view_decoration_mode(&a) == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    a.deco_csd = true;

    struct woodland_ssd_margins m;
    woodland_ssd_get_margins(&a, &m);
    assert(m.left == 0 && m.top == 0 && m.right == 0 && m.bottom == 0);
    assert(!woodland_ssd_titlebar_visible(&a));

    /*
     * 交互式 move/resize 被忽略：抓取状态必须原封不动。
     * 放行的话 server->grabbed_view 会指向窗口，cursor_mode 也会变。
     */
    server->grabbed_view = NULL;
    server->cursor_mode = WOODLAND_CURSOR_PASSTHROUGH;
    woodland_view_begin_interactive(&a, WOODLAND_CURSOR_MOVE, 0);
    assert(server->grabbed_view == NULL);
    assert(server->cursor_mode == WOODLAND_CURSOR_PASSTHROUGH);
    woodland_view_begin_interactive(&a, WOODLAND_CURSOR_RESIZE, WLR_EDGE_RIGHT);
    assert(server->grabbed_view == NULL);
    assert(server->cursor_mode == WOODLAND_CURSOR_PASSTHROUGH);

    /*
     * 协商口径：未 map 的窗口在 initial commit 就要拿到模式，所以 would_tile
     * 不能要求 mapped。但它仍然要排除 transient / override-redirect / 非 NORMAL
     * 模式——否则会给"注定不会被平铺"的窗口提前许诺 SERVER_SIDE。
     */
    struct woodland_view pending, child, orr, full;
    make_view(&pending, server, ws);
    make_view(&child, server, ws);
    make_view(&orr, server, ws);
    make_view(&full, server, ws);
    pending.mapped = false;
    child.parent = &a;
    orr.override_redirect = true;
    full.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;

    assert(woodland_layout_view_would_tile(&pending, ws));
    assert(!woodland_layout_view_would_tile(&child, ws));
    assert(!woodland_layout_view_would_tile(&orr, ws));
    assert(!woodland_layout_view_would_tile(&full, ws));
    /* 未 map 的窗口不在成员表里：is_tiled 只对运行期负责。 */
    assert(!woodland_layout_view_is_tiled(&pending));
    /* initial commit 连目标工作区都尚未写入 view，也必须能按调用方预判。 */
    struct woodland_workspace *saved_ws = pending.workspace;
    pending.workspace = NULL;
    assert(woodland_layout_view_would_tile(&pending, ws));
    assert(!woodland_layout_view_would_tile(&pending, NULL));
    pending.workspace = saved_ws;

    /* 最大化退出成员表时，客户端的 tiled 状态必须一起撤销。 */
    struct wlr_xdg_toplevel fake_toplevel = {0};
    struct wlr_xdg_surface fake_base = {0};
    fake_toplevel.base = &fake_base;
    a.xdg_toplevel = &fake_toplevel;
    a.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    a.xdg_toplevel->scheduled.tiled = WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
    woodland_layout_arrange(&ws->layout);
    assert(!woodland_layout_view_is_tiled(&a));
    assert(a.xdg_toplevel->scheduled.tiled == 0);
    a.xdg_toplevel = NULL;
    a.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    woodland_layout_arrange(&ws->layout);

    /*
     * 离开成员表（切回 stacking）后边距必须回来：否则窗口会一直缩在格子中间。
     * deco_csd 是策略位，这里改回 false 验证"该画的时候还是会画"。
     */
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);
    assert(!woodland_layout_view_is_tiled(&a));
    /* 离开平铺后协商模式回到策略位 */
    assert(woodland_view_decoration_mode(&a) == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
    a.deco_csd = false;
    assert(woodland_view_decoration_mode(&a) == WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    woodland_ssd_get_margins(&a, &m);
    assert(m.top > 0);
    assert(woodland_ssd_titlebar_visible(&a));
    a.deco_csd = true;
    woodland_ssd_get_margins(&a, &m);
    assert(m.top == 0);

    drop_view(server, ws, &a);
    drop_view(server, ws, &pending);
    drop_view(server, ws, &child);
    drop_view(server, ws, &orr);
    drop_view(server, ws, &full);
}

/* ==================== stacking：不排几何 ==================== */

static void test_stacking_is_noop(struct woodland_server *server,
                                  struct woodland_workspace *ws)
{
    struct woodland_view a, b;
    make_view(&a, server, ws);
    make_view(&b, server, ws);

    /* 手动把窗口摆在某处，stacking 排布后必须原封不动。 */
    wlr_scene_node_set_position(&a.scene_tree->node, 111, 222);
    wlr_scene_node_set_position(&b.scene_tree->node, 333, 444);

    assert(woodland_layout_mode(&ws->layout) == WOODLAND_LAYOUT_STACKING);
    /* stacking 下成员表恒空：没有任何窗口"归布局管"。 */
    assert(!woodland_layout_view_wants_tiling(&a, ws));
    assert(!woodland_layout_view_wants_tiling(&b, ws));

    woodland_layout_arrange(&ws->layout);

    assert(woodland_layout_member_count(&ws->layout) == 0);
    assert(a.scene_tree->node.x == 111 && a.scene_tree->node.y == 222);
    assert(b.scene_tree->node.x == 333 && b.scene_tree->node.y == 444);

    /* 切回 stacking 后成员表被清空（切走时会攒成员）。 */
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 2);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);
    assert(woodland_layout_member_count(&ws->layout) == 0);

    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
}

/* ==================== master ==================== */

static void test_master_single_fills(struct woodland_server *server,
                                     struct woodland_workspace *ws)
{
    struct woodland_view a;
    make_view(&a, server, ws);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);
    assert(woodland_layout_member_count(&ws->layout) == 1);

    struct wlr_box area = area_of(ws);
    struct wlr_box box = target_of(ws, &a);
    /*
     * 只有一个窗口时它占满整个可用区（不预留半屏空位），且 smartgaps 下
     * 没有间隙——四周不留缝。
     */
    assert(near(box.x, area.x));
    assert(near(box.y, area.y));
    assert(near(box.width, area.width));
    assert(near(box.height, area.height));

    drop_view(server, ws, &a);
}

static void test_master_two_areas(struct woodland_server *server,
                                  struct woodland_workspace *ws)
{
    struct woodland_view a, b, c;
    make_view(&a, server, ws);
    make_view(&b, server, ws);
    make_view(&c, server, ws);

    ws->layout.master_count = 1;
    ws->layout.master_fraction = 0.5;
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 3);

    struct wlr_box area = area_of(ws);
    struct wlr_box ma = target_of(ws, &a);
    struct wlr_box sb = target_of(ws, &b);
    struct wlr_box sc = target_of(ws, &c);

    /* 第一个成员进 master 区，占一半宽、整高。 */
    assert(near(ma.x, area.x));
    assert(near(ma.width, area.width / 2));
    assert(near(ma.height, area.height));

    /* 其余进 stack 区：master 右侧、宽度补齐、纵向平分。 */
    assert(sb.x > ma.x + ma.width - 1);
    assert(sc.x > ma.x + ma.width - 1);
    assert(near(sb.width, sc.width));
    assert(near(sb.y, area.y));
    /* 两个 stack 行的高度之和 + 一个间隙 = 整高。 */
    assert(sb.height + sc.height <= area.height);
    assert(sc.y > sb.y + sb.height - 1);
    /* stack 整体不越出可用区右缘。 */
    assert(sb.x + sb.width <= area.x + area.width + 2);

    /* master 宽度占比调大：master 变宽，stack 变窄，但两侧都还在可用区内。 */
    ws->layout.master_fraction = 0.7;
    woodland_layout_arrange(&ws->layout);
    struct wlr_box ma2 = target_of(ws, &a);
    struct wlr_box sb2 = target_of(ws, &b);
    assert(ma2.width > ma.width);
    assert(sb2.width < sb.width);
    assert(sb2.x + sb2.width <= area.x + area.width + 2);

    /* master_count 调到 2：前两个进 master，master 区内纵向平分。 */
    ws->layout.master_count = 2;
    ws->layout.master_fraction = 0.5;
    woodland_layout_arrange(&ws->layout);
    struct wlr_box ma3 = target_of(ws, &a);
    struct wlr_box mb3 = target_of(ws, &b);
    assert(near(ma3.x, mb3.x));
    assert(near(ma3.width, mb3.width));
    assert(ma3.height < area.height);
    assert(mb3.y > ma3.y + ma3.height - 1);

    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
    drop_view(server, ws, &c);
}

static void test_master_neighbor(struct woodland_server *server,
                                 struct woodland_workspace *ws)
{
    struct woodland_view a, b, c;
    make_view(&a, server, ws);
    make_view(&b, server, ws);
    make_view(&c, server, ws);

    ws->layout.master_count = 1;
    woodland_layout_arrange(&ws->layout);

    /* 纵向：master 只有一个行，stack 里 b→c 可走，c 到底返回 NULL（不绕回）。 */
    assert(woodland_layout_neighbor(&ws->layout, &a, false, true) == NULL);
    assert(woodland_layout_neighbor(&ws->layout, &b, false, true) == &c);
    assert(woodland_layout_neighbor(&ws->layout, &c, false, true) == NULL);
    assert(woodland_layout_neighbor(&ws->layout, &c, false, false) == &b);
    assert(woodland_layout_neighbor(&ws->layout, &b, false, false) == NULL);

    /* 横向：master ↔ stack 互跳，落在对方区第一行。 */
    assert(woodland_layout_neighbor(&ws->layout, &a, true, true) == &b);
    assert(woodland_layout_neighbor(&ws->layout, &b, true, false) == &a);

    /* 不在布局里的视图没有邻居。 */
    struct woodland_view outsider = {0};
    assert(woodland_layout_neighbor(&ws->layout, &outsider, false, true) == NULL);

    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
    drop_view(server, ws, &c);
}

/* ==================== scrolling ==================== */

static void test_scrolling_columns(struct woodland_server *server,
                                   struct woodland_workspace *ws)
{
    struct woodland_view a, b, c;
    make_view(&a, server, ws);
    make_view(&b, server, ws);
    make_view(&c, server, ws);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    ws->layout.column_width = 0.5;
    assert(woodland_layout_member_count(&ws->layout) == 3);

    /* 每个新成员默认开新列。 */
    struct woodland_layout_member *ma = woodland_layout_member_of(&ws->layout, &a);
    struct woodland_layout_member *mb = woodland_layout_member_of(&ws->layout, &b);
    struct woodland_layout_member *mc = woodland_layout_member_of(&ws->layout, &c);
    assert(ma && mb && mc);
    assert(ma->column != mb->column && mb->column != mc->column);

    /*
     * 焦点在 a（第 0 列）：它居中，b/c 依次排在右边，列间距恒定。
     * 没有焦点窗口时 focus_column 退回第一个成员所在的列。
     */
    server->focused_view = &a;
    woodland_layout_arrange(&ws->layout);

    struct wlr_box area = area_of(ws);
    struct wlr_box ba = target_of(ws, &a);
    struct wlr_box bb = target_of(ws, &b);
    struct wlr_box bc = target_of(ws, &c);

    int col_w = (int)((double)area.width * 0.5);
    assert(near(ba.width, col_w));
    assert(near(bb.width, col_w));
    assert(near(bc.width, col_w));
    /* 焦点列居中。 */
    assert(near(ba.x, area.x + (area.width - col_w) / 2));
    /* 右侧列相对前一列：间隙 + 列宽。 */
    assert(near(bb.x, ba.x + col_w + 8));
    assert(near(bc.x, bb.x + col_w + 8));
    /* 每列都占满可用区高度。 */
    assert(near(ba.height, area.height));

    /*
     * 焦点移到 c（最后一列）：视口跟着滚，c 居中，a/b 退到左侧。
     * 列间距不变——列位置是相对焦点列推导的，不是从左边界累加。
     */
    server->focused_view = &c;
    woodland_layout_arrange(&ws->layout);
    struct wlr_box ba2 = target_of(ws, &a);
    struct wlr_box bb2 = target_of(ws, &b);
    struct wlr_box bc2 = target_of(ws, &c);
    assert(near(bc2.x, area.x + (area.width - col_w) / 2));
    assert(bb2.x < bc2.x);
    assert(ba2.x < bb2.x);
    assert(near(bb2.x + col_w + 8, bc2.x));

    server->focused_view = NULL;
    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
    drop_view(server, ws, &c);
}

static void test_scrolling_single_centered(struct woodland_server *server,
                                           struct woodland_workspace *ws)
{
    struct woodland_view a;
    make_view(&a, server, ws);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    ws->layout.column_width = 0.5;
    woodland_layout_arrange(&ws->layout);

    struct wlr_box area = area_of(ws);
    struct wlr_box box = target_of(ws, &a);
    int col_w = (int)((double)area.width * 0.5);
    /* 单列居中（不是贴左），且 smartgaps 下没有间隙。 */
    assert(near(box.width, col_w));
    assert(near(box.x, area.x + (area.width - col_w) / 2));
    assert(near(box.height, area.height));

    drop_view(server, ws, &a);
}

static void test_scrolling_stack_in_column(struct woodland_server *server,
                                           struct woodland_workspace *ws)
{
    struct woodland_view a, b;
    make_view(&a, server, ws);
    make_view(&b, server, ws);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    ws->layout.column_width = 0.5;
    /* set_mode 只在成员表非空时排布；这里视图刚建好，先 arrange 一次收成员。 */
    woodland_layout_arrange(&ws->layout);

    /* 手动把 b 并进 a 所在的列：两行纵向堆叠。 */
    struct woodland_layout_member *ma = woodland_layout_member_of(&ws->layout, &a);
    struct woodland_layout_member *mb = woodland_layout_member_of(&ws->layout, &b);
    assert(ma && mb);
    mb->column = ma->column;
    woodland_layout_arrange(&ws->layout);

    struct wlr_box area = area_of(ws);
    struct wlr_box ba = target_of(ws, &a);
    struct wlr_box bb = target_of(ws, &b);
    /* 同列：x 与宽度相同，纵向平分。 */
    assert(near(ba.x, bb.x));
    assert(near(ba.width, bb.width));
    assert(near(ba.y, area.y));
    assert(bb.y > ba.y + ba.height - 1);
    assert(ba.height + bb.height <= area.height);

    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
}

static void test_scrolling_neighbor(struct woodland_server *server,
                                    struct woodland_workspace *ws)
{
    struct woodland_view a, b, c;
    make_view(&a, server, ws);
    make_view(&b, server, ws);
    make_view(&c, server, ws);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    woodland_layout_arrange(&ws->layout);

    /* 横向沿列走，到边界返回 NULL（不绕回）。 */
    assert(woodland_layout_neighbor(&ws->layout, &a, true, true) == &b);
    assert(woodland_layout_neighbor(&ws->layout, &b, true, true) == &c);
    assert(woodland_layout_neighbor(&ws->layout, &c, true, true) == NULL);
    assert(woodland_layout_neighbor(&ws->layout, &a, true, false) == NULL);
    assert(woodland_layout_neighbor(&ws->layout, &c, true, false) == &b);

    /* 每列只有一个成员，纵向无处可去。 */
    assert(woodland_layout_neighbor(&ws->layout, &a, false, true) == NULL);
    assert(woodland_layout_neighbor(&ws->layout, &a, false, false) == NULL);

    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
    drop_view(server, ws, &c);
}

/* ==================== monocle ==================== */

static void test_monocle_geometry_and_neighbor(struct woodland_server *server,
                                               struct woodland_workspace *ws)
{
    struct woodland_view a, b, c;
    make_view(&a, server, ws);
    make_view(&b, server, ws);
    make_view(&c, server, ws);
    a.deco_csd = true; /* 平铺下即使策略位是 CSD，也该协商成 SERVER_SIDE。 */

    /* 从 scrolling 切入：列归属是私有状态，monocle 不该把它清掉。 */
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    woodland_layout_arrange(&ws->layout);
    int ca = woodland_layout_member_of(&ws->layout, &a)->column;
    int cb = woodland_layout_member_of(&ws->layout, &b)->column;
    int cc = woodland_layout_member_of(&ws->layout, &c)->column;
    assert(ca >= 0 && ca < cb && cb < cc);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MONOCLE);
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 3);

    struct wlr_box area = area_of(ws);
    struct wlr_box ba = target_of(ws, &a);
    struct wlr_box bb = target_of(ws, &b);
    struct wlr_box bc = target_of(ws, &c);
    /* 所有成员都拿同一份可用区，而不是只有一个焦点窗口被放大。 */
    assert(near(ba.x, area.x) && near(ba.y, area.y));
    assert(near(ba.width, area.width) && near(ba.height, area.height));
    assert(near(bb.x, ba.x) && near(bb.y, ba.y));
    assert(near(bb.width, ba.width) && near(bb.height, ba.height));
    assert(near(bc.x, ba.x) && near(bc.y, ba.y));
    assert(near(bc.width, ba.width) && near(bc.height, ba.height));

    /* 与 master/scrolling 共用"平铺成员"的装饰、tiled 与请求拦截语义。 */
    assert(woodland_layout_view_is_tiled(&a));
    assert(woodland_view_decoration_mode(&a) ==
           WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    struct woodland_ssd_margins margins;
    woodland_ssd_get_margins(&a, &margins);
    assert(margins.left == 0 && margins.top == 0 &&
           margins.right == 0 && margins.bottom == 0);
    server->grabbed_view = NULL;
    woodland_view_begin_interactive(&a, WOODLAND_CURSOR_MOVE, 0);
    assert(server->grabbed_view == NULL);

    /* 四个方向都沿成员表循环；forward 下一个，backward 上一个。 */
    assert(woodland_layout_neighbor(&ws->layout, &a, true, true) == &b);
    assert(woodland_layout_neighbor(&ws->layout, &b, true, true) == &c);
    assert(woodland_layout_neighbor(&ws->layout, &c, true, true) == &a);
    assert(woodland_layout_neighbor(&ws->layout, &a, true, false) == &c);
    assert(woodland_layout_neighbor(&ws->layout, &b, false, true) == &c);
    assert(woodland_layout_neighbor(&ws->layout, &a, false, false) == &c);
    struct woodland_view outsider = {0};
    assert(woodland_layout_neighbor(&ws->layout, &outsider, true, true) == NULL);

    /* 与其它平铺布局往返：成员表、tiled 状态和 scrolling 的列号都不丢。 */
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    assert(woodland_layout_member_of(&ws->layout, &a)->column == ca);
    assert(woodland_layout_member_of(&ws->layout, &b)->column == cb);
    assert(woodland_layout_member_of(&ws->layout, &c)->column == cc);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);
    assert(woodland_layout_view_is_tiled(&a));
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MONOCLE);
    assert(woodland_layout_view_is_tiled(&a));
    assert(near(target_of(ws, &a).width, area.width));
    assert(near(target_of(ws, &c).width, area.width));

    /* 只剩一个成员时不做"自己到自己"的空切换。 */
    drop_view(server, ws, &b);
    drop_view(server, ws, &c);
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 1);
    assert(woodland_layout_neighbor(&ws->layout, &a, true, true) == NULL);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);
    assert(!woodland_layout_view_is_tiled(&a));
    drop_view(server, ws, &a);
}

/* ==================== 成员表语义 ==================== */

static void test_member_exclusions(struct woodland_server *server,
                                   struct woodland_workspace *ws)
{
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);

    struct woodland_view plain, mini, full, maxi, snapped, child, orr;
    make_view(&plain, server, ws);
    make_view(&mini, server, ws);
    make_view(&full, server, ws);
    make_view(&maxi, server, ws);
    make_view(&snapped, server, ws);
    make_view(&child, server, ws);
    make_view(&orr, server, ws);

    mini.presentation.minimized = true;
    full.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;
    maxi.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    snapped.snapped_edges = WLR_EDGE_LEFT;
    child.parent = &plain;
    orr.override_redirect = true;

    assert(woodland_layout_view_wants_tiling(&plain, ws));
    assert(!woodland_layout_view_wants_tiling(&mini, ws));
    assert(!woodland_layout_view_wants_tiling(&full, ws));
    assert(!woodland_layout_view_wants_tiling(&maxi, ws));
    assert(!woodland_layout_view_wants_tiling(&snapped, ws));
    assert(!woodland_layout_view_wants_tiling(&child, ws));
    assert(!woodland_layout_view_wants_tiling(&orr, ws));

    /* 别的工��区的窗口、没 map 的窗口也不算。 */
    struct woodland_workspace other = {0};
    assert(!woodland_layout_view_wants_tiling(&plain, &other));
    plain.mapped = false;
    assert(!woodland_layout_view_wants_tiling(&plain, ws));
    plain.mapped = true;

    /* sync 只把 plain 收进成员表。 */
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 1);
    assert(woodland_layout_member_of(&ws->layout, &plain) != NULL);
    assert(woodland_layout_member_of(&ws->layout, &mini) == NULL);

    /*
     * 状态变化后 sync 要把它移出去：最小化/全屏这类状态各自有几何归属，
     * 布局不能继续管。
     */
    plain.presentation.mode = WOODLAND_VIEW_MODE_FULLSCREEN;
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 0);
    plain.presentation.mode = WOODLAND_VIEW_MODE_NORMAL;
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 1);

    /* 重复 add 不产生第二个成员；权重不被冲掉。 */
    struct woodland_layout_member *m = woodland_layout_member_of(&ws->layout, &plain);
    m->weight = 3.0;
    woodland_layout_add(&ws->layout, &plain);
    assert(woodland_layout_member_count(&ws->layout) == 1);
    assert(woodland_layout_member_of(&ws->layout, &plain)->weight == 3.0);

    /*
     * 规则 floating 三态：TRUE 永不进成员表；FALSE 与 UNSET 一样走常规判定，
     * 窗口不被特殊对待，但也**不能**借 FALSE 绕过其他排除条件（全屏、最大化、
     * 最小化、贴边、子窗口、override-redirect 各自有几何归属）。
     * 没有"默认浮动"的判据，所以 FALSE 的"强制平铺"在现有架构里天然成立：
     * arrange 按 z 序补进所有 wants_tiling 的窗口，map 与晚到重求值后都会 arrange。
     */
    plain.policy.floating = WOODLAND_TRI_TRUE;
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 0);
    plain.policy.floating = WOODLAND_TRI_FALSE;
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 1);
    /* 规则变回 TRUE（晚到的 tag 改了结果）：已在表里的窗口被摘掉 */
    plain.policy.floating = WOODLAND_TRI_TRUE;
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 0);
    plain.policy.floating = WOODLAND_TRI_FALSE;
    woodland_layout_arrange(&ws->layout);
    assert(woodland_layout_member_count(&ws->layout) == 1);
    /* FALSE 不绕过其他排除条件 */
    mini.policy.floating = WOODLAND_TRI_FALSE;
    full.policy.floating = WOODLAND_TRI_FALSE;
    snapped.policy.floating = WOODLAND_TRI_FALSE;
    child.policy.floating = WOODLAND_TRI_FALSE;
    orr.policy.floating = WOODLAND_TRI_FALSE;
    assert(!woodland_layout_view_wants_tiling(&mini, ws));
    assert(!woodland_layout_view_wants_tiling(&full, ws));
    assert(!woodland_layout_view_wants_tiling(&snapped, ws));
    assert(!woodland_layout_view_wants_tiling(&child, ws));
    assert(!woodland_layout_view_wants_tiling(&orr, ws));
    plain.policy.floating = WOODLAND_TRI_UNSET;

    /* remove 之后成员表干净。 */
    woodland_layout_remove(&ws->layout, &plain);
    assert(woodland_layout_member_count(&ws->layout) == 0);

    drop_view(server, ws, &plain);
    drop_view(server, ws, &mini);
    drop_view(server, ws, &full);
    drop_view(server, ws, &maxi);
    drop_view(server, ws, &snapped);
    drop_view(server, ws, &child);
    drop_view(server, ws, &orr);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);
}

/*
 * 未设置的权重（0）要拿"已有权重的平均值"，而不是恒定 1.0；并且归一化
 * **不写回** member->weight —— 写回之后就分不清"用户调过"和"自动补的"。
 */
static void test_weight_normalization(struct woodland_server *server,
                                      struct woodland_workspace *ws)
{
    struct woodland_view a, b, c;
    make_view(&a, server, ws);
    make_view(&b, server, ws);
    make_view(&c, server, ws);

    ws->layout.master_count = 4; /* 四个都进 master，纵向分行（d 稍后加入） */
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);
    /* 模式可能已经是 master（上个用例留下的），set_mode 同模式不排布：显式收成员。 */
    woodland_layout_arrange(&ws->layout);

    /* a 被调成 2.0，b/c 还没设置（0）。 */
    struct woodland_layout_member *ma = woodland_layout_member_of(&ws->layout, &a);
    struct woodland_layout_member *mb = woodland_layout_member_of(&ws->layout, &b);
    struct woodland_layout_member *mc = woodland_layout_member_of(&ws->layout, &c);
    assert(ma && mb && mc);
    ma->weight = 2.0;
    woodland_layout_arrange(&ws->layout);

    /* 归一化不写回：b/c 的权重仍是"未设置"。 */
    assert(mb->weight == 0.0);
    assert(mc->weight == 0.0);

    /* 但几何上它们拿的是 a 的权重（2.0），不是 1.0 —— 三行等高。 */
    struct wlr_box ba = target_of(ws, &a);
    struct wlr_box bb = target_of(ws, &b);
    struct wlr_box bc = target_of(ws, &c);
    assert(near(ba.height, bb.height));
    assert(near(bb.height, bc.height));

    /*
     * 关键区别：再往这个区里加一个窗口，它拿的仍是"用户调过的平均值"
     * （只有 a 的 2.0），而不是被自动值污染过的数 —— 所以四行等高。
     */
    struct woodland_view d;
    make_view(&d, server, ws);
    woodland_layout_arrange(&ws->layout);
    struct wlr_box ba3 = target_of(ws, &a);
    struct wlr_box bd = target_of(ws, &d);
    assert(near(bd.height, ba3.height));
    assert(woodland_layout_member_of(&ws->layout, &d)->weight == 0.0);

    /* 真的调一下 b：它从"未设置"变成"已设置"，b/c/d 的比例跟着重算。 */
    mb->weight = 6.0;
    woodland_layout_arrange(&ws->layout);
    struct wlr_box ba2 = target_of(ws, &a);
    struct wlr_box bb2 = target_of(ws, &b);
    /* 2 : 6 : 2 : 2 —— b 明显更高，a 比上一轮矮。 */
    assert(bb2.height > ba2.height);
    assert(ba2.height < ba3.height);
    assert(near(ba2.height, bb2.height / 3));

    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
    drop_view(server, ws, &c);
    drop_view(server, ws, &d);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);
}

/* 成员表不能有固定上限：旧实现的 64 项静默丢弃会让窗口没有几何。 */
static void test_many_members(struct woodland_server *server,
                              struct woodland_workspace *ws)
{
    enum { COUNT = 65 };
    struct woodland_view views[COUNT];
    for (size_t i = 0; i < COUNT; i++) {
        make_view(&views[i], server, ws);
    }

    ws->layout.master_count = COUNT;
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);
    assert(woodland_layout_member_count(&ws->layout) == COUNT);
    for (size_t i = 0; i < COUNT; i++) {
        assert(target_of(ws, &views[i]).height > 0);
    }

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    assert(woodland_layout_member_count(&ws->layout) == COUNT);
    for (size_t i = 0; i < COUNT; i++) {
        assert(target_of(ws, &views[i]).width > 0);
    }
    assert(woodland_layout_member_of(&ws->layout, &views[COUNT - 1])->column == COUNT - 1);

    for (size_t i = 0; i < COUNT; i++) {
        drop_view(server, ws, &views[i]);
    }
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);
}

/* ==================== 每工作区独立布局 ==================== */

static void test_per_workspace_layout(struct woodland_server *server,
                                      struct woodland_workspace_group *group)
{
    struct woodland_workspace *ws_a = group->active;
    assert(ws_a != NULL);
    struct woodland_workspace *ws_b = NULL;
    struct woodland_workspace *it;
    wl_list_for_each(it, &group->workspaces, group_link) {
        if (it != ws_a) {
            ws_b = it;
            break;
        }
    }
    assert(ws_b != NULL);

    /* 两个工作区各自一个布局实例，互不影响。 */
    woodland_workspace_layout_set_mode(ws_a, WOODLAND_LAYOUT_MASTER);
    woodland_workspace_layout_set_mode(ws_b, WOODLAND_LAYOUT_SCROLLING);
    assert(woodland_layout_mode(&ws_a->layout) == WOODLAND_LAYOUT_MASTER);
    assert(woodland_layout_mode(&ws_b->layout) == WOODLAND_LAYOUT_SCROLLING);
    assert(&ws_a->layout != &ws_b->layout);

    /* 各放一个窗口：master 的铺满，scrolling 的居中半宽。 */
    struct woodland_view va, vb;
    make_view(&va, server, ws_a);
    make_view(&vb, server, ws_b);
    woodland_workspace_layout_arrange(ws_a);
    woodland_workspace_layout_arrange(ws_b);

    struct wlr_box area = area_of(ws_a);
    struct wlr_box ba = target_of(ws_a, &va);
    struct wlr_box bb = target_of(ws_b, &vb);
    assert(near(ba.width, area.width));        /* master 单窗口铺满 */
    assert(bb.width < area.width);             /* scrolling 半宽 */
    assert(near(bb.x, area.x + (area.width - bb.width) / 2));

    /* 改 a 的布局不影响 b。 */
    woodland_workspace_layout_set_mode(ws_a, WOODLAND_LAYOUT_STACKING);
    assert(woodland_layout_mode(&ws_a->layout) == WOODLAND_LAYOUT_STACKING);
    assert(woodland_layout_mode(&ws_b->layout) == WOODLAND_LAYOUT_SCROLLING);
    assert(woodland_layout_member_count(&ws_a->layout) == 0);
    assert(woodland_layout_member_count(&ws_b->layout) == 1);

    /* 迁移窗口：迁出的与迁入的工作区都要重排。 */
    woodland_workspace_layout_set_mode(ws_a, WOODLAND_LAYOUT_MASTER);
    woodland_workspace_move_view(&vb, ws_a);
    assert(vb.workspace == ws_a);
    assert(woodland_layout_member_of(&ws_a->layout, &vb) != NULL);
    assert(woodland_layout_member_of(&ws_b->layout, &vb) == NULL);
    assert(woodland_layout_member_count(&ws_b->layout) == 0);
    assert(woodland_layout_member_count(&ws_a->layout) == 2);

    /* vb 已经迁到 ws_a，清理时按当前归属摘成员表。 */
    drop_view(server, ws_a, &va);
    drop_view(server, ws_a, &vb);
    woodland_workspace_layout_set_mode(ws_a, WOODLAND_LAYOUT_STACKING);
    woodland_workspace_layout_set_mode(ws_b, WOODLAND_LAYOUT_STACKING);
}

/* ==================== action 层的布局动作 ==================== */

/*
 * 布局动作走统一的 woodland_action_run()：协议适配器只翻译枚举。
 * 这里验证结果枚举——尤其 stacking 下 FOCUS_DIR 必须返回 UNSUPPORTED，
 * 快捷键适配器据此把按键放行，而不是吞掉。
 */
static void test_layout_actions(struct woodland_server *server,
                                struct woodland_workspace_group *group)
{
    struct woodland_workspace *ws = group->active;
    assert(ws != NULL);

    struct woodland_view a, b;
    make_view(&a, server, ws);
    make_view(&b, server, ws);

    /* stacking 下没有"布局邻居"：UNSUPPORTED，而不是 NO_VIEW。 */
    struct woodland_action_request req = {
        .action = WOODLAND_ACTION_LAYOUT_FOCUS_DIR,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .view = &a,
        .horizontal = false,
        .forward = true,
    };
    assert(woodland_action_run(server, &req) == WOODLAND_ACTION_UNSUPPORTED);

    /* 切到 master：布局动作生效。 */
    struct woodland_action_request set = {
        .action = WOODLAND_ACTION_LAYOUT_SET,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .workspace = ws,
        .layout_mode = WOODLAND_LAYOUT_MASTER,
    };
    /*
     * master_count 显式设成 1：a 在 master 区，b 在 stack 区，横向才有邻居。
     * 前面的用例会改这个值，而布局实例是每工作区持久的。
     */
    ws->layout.master_count = 1;
    ws->layout.master_fraction = 0.5;
    assert(woodland_action_run(server, &set) == WOODLAND_ACTION_OK);
    assert(woodland_layout_mode(&ws->layout) == WOODLAND_LAYOUT_MASTER);
    assert(woodland_layout_member_count(&ws->layout) == 2);

    /* 横向移动焦点从 a（master）到 b（stack）。 */
    req.horizontal = true;
    req.forward = true;
    assert(woodland_action_run(server, &req) == WOODLAND_ACTION_OK);

    /* 到边界：master 区只有一个行，a 纵向往前没有邻居 —— REJECTED。 */
    req.horizontal = false;
    assert(woodland_action_run(server, &req) == WOODLAND_ACTION_REJECTED);

    /* LAYOUT_SET 必须接受新增的 monocle 模式，并把焦点成员抬到重叠窗口最上层。 */
    server->focused_view = &a;
    woodland_view_raise(&b);
    assert(server->views.next == &b.link);
    set.layout_mode = WOODLAND_LAYOUT_MONOCLE;
    assert(woodland_action_run(server, &set) == WOODLAND_ACTION_OK);
    assert(woodland_layout_mode(&ws->layout) == WOODLAND_LAYOUT_MONOCLE);
    assert(woodland_layout_member_count(&ws->layout) == 2);
    assert(server->views.next == &a.link);
    assert(woodland_layout_neighbor(&ws->layout, &a, true, true) == &b);

    /* 没有视图可解析时是 NO_VIEW。 */
    struct woodland_action_request no_view = {
        .action = WOODLAND_ACTION_LAYOUT_FOCUS_DIR,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .view = NULL,
    };
    server->focused_view = NULL;
    assert(woodland_action_run(server, &req) == WOODLAND_ACTION_NO_VIEW ||
           woodland_action_run(server, &no_view) == WOODLAND_ACTION_NO_VIEW);

    /* 越界的模式值不能当合法枚举用，包括"刚好等于模式总数"的哨兵。 */
    struct woodland_action_request bogus = set;
    bogus.layout_mode = 99;
    assert(woodland_action_run(server, &bogus) == WOODLAND_ACTION_UNSUPPORTED);
    bogus.layout_mode = WOODLAND_LAYOUT_MODE_COUNT;
    assert(woodland_action_run(server, &bogus) == WOODLAND_ACTION_UNSUPPORTED);

    /* LAYOUT_SET 省略 workspace 时退回活动工作区。 */
    struct woodland_action_request implicit = {
        .action = WOODLAND_ACTION_LAYOUT_SET,
        .source = WOODLAND_ACTION_SOURCE_DEBUG,
        .layout_mode = WOODLAND_LAYOUT_STACKING,
    };
    assert(woodland_action_run(server, &implicit) == WOODLAND_ACTION_OK);
    assert(woodland_layout_mode(&ws->layout) == WOODLAND_LAYOUT_STACKING);

    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
}

/* ==================== 无输出时不排 ==================== */

static void test_no_output_no_arrange(struct woodland_server *server,
                                      struct woodland_workspace *ws)
{
    struct woodland_view a;
    make_view(&a, server, ws);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);

    wlr_scene_node_set_position(&a.scene_tree->node, 55, 66);
    struct woodland_workspace_group *group = ws->group;
    struct woodland_output *saved = group->output;
    group->output = NULL; /* 模拟输出被拔掉 */

    struct wlr_box area;
    assert(!woodland_layout_work_area(&ws->layout, &area));
    woodland_layout_arrange(&ws->layout);
    /* 看不见的工作区不排几何：位置原样，避免给客户端发无意义的 configure。 */
    assert(a.scene_tree->node.x == 55 && a.scene_tree->node.y == 66);

    group->output = saved;
    drop_view(server, ws, &a);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);
}

/* ==================== 退出平铺回到 stacking 的恢复 ==================== */

/*
 * scrolling 下存在视口外列，切回 stacking 时：
 *   1. 全部窗口外框（含恢复的 SSD 标题栏）严格落在带面板偏移的可用区内；
 *   2. 焦点窗从满高收敛并保持 Z 序最顶层；
 *   3. 收回的窗口原点互不重叠（不叠死在边缘）。
 */
static void test_scrolling_to_stacking_offscreen_recovery(struct woodland_server *server,
                                                        struct woodland_workspace *ws,
                                                        struct woodland_output *wo)
{
    struct wlr_box saved_usable = wo->usable_area;
    wo->usable_area = (struct wlr_box){60, 40, 940, 760};
    wo->usable_area_valid = true;

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    ws->layout.column_width = 0.5;

    struct woodland_view views[4];
    struct fake_xdg fxs[4];
    for (size_t i = 0; i < 4; i++) {
        make_view(&views[i], server, ws);
        attach_fake_xdg(&views[i], &fxs[i], 470, 760);
    }
    server->focused_view = &views[1];
    woodland_layout_arrange(&ws->layout);

    struct wlr_box area = area_of(ws);
    /* 确认确实存在落在视口外的列。 */
    struct wlr_box t3 = target_of(ws, &views[3]);
    assert(t3.x >= area.x + area.width);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);

    struct wlr_box outers[4];
    for (size_t i = 0; i < 4; i++) {
        assert(!woodland_layout_view_is_tiled(&views[i]));
        struct woodland_ssd_margins m;
        woodland_ssd_get_margins(&views[i], &m);
        assert(m.top > 0);
        outers[i] = restored_outer_of(&views[i]);
        assert_outer_inside(&outers[i], &area);
    }
    /* 焦点窗从满高（760）收敛，且保持在 Z 序最顶层。 */
    assert(outers[1].height < area.height);
    assert(server->views.next == &views[1].link);
    assert_origins_distinct(outers, 4);

    server->focused_view = NULL;
    for (size_t i = 0; i < 4; i++) {
        views[i].xdg_toplevel = NULL;
        drop_view(server, ws, &views[i]);
    }
    wo->usable_area = saved_usable;
}

/*
 * stacking → scrolling → master → monocle → stacking 往返：
 *   - 保留最初的浮动位置与内容尺寸，平铺互切不覆盖快照；
 *   - 跨分辨率/可用区变化时按归一化比例落到新可用区对应位置。
 */
static void test_stacking_roundtrip_preserves_float_geometry(struct woodland_server *server,
                                                           struct woodland_workspace *ws,
                                                           struct woodland_output *wo)
{
    struct wlr_box saved_usable = wo->usable_area;
    wo->usable_area = (struct wlr_box){0, 0, 1000, 800};
    wo->usable_area_valid = true;

    struct woodland_view a, b;
    struct fake_xdg fxa, fxb;
    make_view(&a, server, ws);
    make_view(&b, server, ws);
    attach_fake_xdg(&a, &fxa, 420, 310);
    attach_fake_xdg(&b, &fxb, 500, 360);

    struct woodland_ssd_margins ma, mb;
    woodland_ssd_get_margins(&a, &ma);
    woodland_ssd_get_margins(&b, &mb);
    /* 外框分别放在 (100, 80) 与 (300, 240)。 */
    wlr_scene_node_set_position(&a.scene_tree->node, 100 + ma.left, 80 + ma.top);
    wlr_scene_node_set_position(&b.scene_tree->node, 300 + mb.left, 240 + mb.top);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MASTER);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MONOCLE);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);

    struct wlr_box oa = restored_outer_of(&a);
    struct wlr_box ob = restored_outer_of(&b);
    assert(near(oa.x, 100) && near(oa.y, 80));
    assert(fxa.toplevel.scheduled.width == 420 && fxa.toplevel.scheduled.height == 310);
    assert(near(ob.x, 300) && near(ob.y, 240));
    assert(fxb.toplevel.scheduled.width == 500 && fxb.toplevel.scheduled.height == 360);

    /* 再做一次跨分辨率往返：可用区变成 {0, 0, 2000, 1000}。 */
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    wo->usable_area = (struct wlr_box){0, 0, 2000, 1000};
    struct wlr_box new_area = {0, 0, 2000, 1000};
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);

    struct wlr_box oa2 = restored_outer_of(&a);
    struct wlr_box ob2 = restored_outer_of(&b);
    /* 100/1000=0.1 → 200, 80/800=0.1 → 100；300/1000=0.3 → 600, 240/800=0.3 → 300。 */
    assert(near(oa2.x, 200) && near(oa2.y, 100));
    assert(near(ob2.x, 600) && near(ob2.y, 300));
    assert_outer_inside(&oa2, &new_area);
    assert_outer_inside(&ob2, &new_area);

    a.xdg_toplevel = NULL;
    b.xdg_toplevel = NULL;
    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
    wo->usable_area = saved_usable;
}

/*
 * 多输出下 scrolling 溢出到邻屏坐标范围的窗口，切回 stacking 时必须拉回
 * **工作区绑定输出**的可用区，不能被误判到隔壁输出。
 */
static void test_scrolling_to_stacking_multi_output_stays_on_workspace_output(
    struct woodland_server *server, struct woodland_workspace *ws,
    struct woodland_output *wo1)
{
    struct wlr_output *out2 = wlr_headless_add_output(server->backend, 1000, 800);
    assert(out2 != NULL);
    wl_signal_emit_mutable(&server->backend->events.new_output, out2);
    wlr_output_layout_add(server->output_layout, wo1->wlr_output, 0, 0);
    wlr_output_layout_add(server->output_layout, out2, 1000, 0);
    struct woodland_output *wo2 = output_for(server, out2);
    assert(wo2 != NULL);
    wo2->usable_area = (struct wlr_box){0, 0, 1000, 800};
    wo2->usable_area_valid = true;

    struct wlr_box area1 = {0};
    woodland_output_workarea(wo1, &area1);
    assert(area1.x == 0 && area1.width == 1000);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    ws->layout.column_width = 0.5;

    struct woodland_view a, b, c;
    struct fake_xdg fxa, fxb, fxc;
    make_view(&a, server, ws);
    make_view(&b, server, ws);
    make_view(&c, server, ws);
    attach_fake_xdg(&a, &fxa, 500, 800);
    attach_fake_xdg(&b, &fxb, 500, 800);
    attach_fake_xdg(&c, &fxc, 500, 800);

    server->focused_view = &a;
    woodland_layout_arrange(&ws->layout);
    /* c 已溢出到 out2 坐标范围（x >= 1000）。 */
    struct wlr_box tc = target_of(ws, &c);
    assert(tc.x >= 1000);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);

    struct wlr_box oc = restored_outer_of(&c);
    assert_outer_inside(&oc, &area1);
    assert(oc.x + oc.width <= 1000);

    server->focused_view = NULL;
    a.xdg_toplevel = NULL;
    b.xdg_toplevel = NULL;
    c.xdg_toplevel = NULL;
    drop_view(server, ws, &a);
    drop_view(server, ws, &b);
    drop_view(server, ws, &c);
    wlr_output_destroy(out2);
}

/*
 * 直接在 monocle 下建 3 个无快照窗口，切回 stacking 时：
 * 尺寸从全屏收敛、两两原点不重叠、全部在可用区内、焦点窗在最顶层。
 */
static void test_monocle_to_stacking_fans_out_unsaved(struct woodland_server *server,
                                                      struct woodland_workspace *ws)
{
    struct wlr_box area = area_of(ws);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MONOCLE);

    struct woodland_view views[3];
    struct fake_xdg fxs[3];
    for (size_t i = 0; i < 3; i++) {
        make_view(&views[i], server, ws);
        attach_fake_xdg(&views[i], &fxs[i], area.width, area.height);
    }
    server->focused_view = &views[1];
    woodland_layout_arrange(&ws->layout);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);

    struct wlr_box outers[3];
    for (size_t i = 0; i < 3; i++) {
        outers[i] = restored_outer_of(&views[i]);
        assert_outer_inside(&outers[i], &area);
        assert(outers[i].width < area.width);
        assert(outers[i].height < area.height);
    }
    assert_origins_distinct(outers, 3);
    assert(server->views.next == &views[1].link);

    server->focused_view = NULL;
    for (size_t i = 0; i < 3; i++) {
        views[i].xdg_toplevel = NULL;
        drop_view(server, ws, &views[i]);
    }
}

/*
 * 10 个同尺寸 monocle 无快照窗口（超过 WOODLAND_CASCADE_WRAP = 8）切回
 * stacking 时，级联多对角线网格仍应给出互不重叠的原点。
 */
static void test_monocle_many_windows_cascade_distinct(struct woodland_server *server,
                                                       struct woodland_workspace *ws)
{
    enum { COUNT = 10 };
    enum woodland_placement_policy saved_policy = server->placement_policy;
    server->placement_policy = WOODLAND_PLACE_CASCADE;

    struct wlr_box area = area_of(ws);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_MONOCLE);

    struct woodland_view views[COUNT];
    struct fake_xdg fxs[COUNT];
    for (size_t i = 0; i < COUNT; i++) {
        make_view(&views[i], server, ws);
        attach_fake_xdg(&views[i], &fxs[i], area.width, area.height);
    }
    server->focused_view = &views[0];
    woodland_layout_arrange(&ws->layout);

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);

    struct wlr_box outers[COUNT];
    for (size_t i = 0; i < COUNT; i++) {
        outers[i] = restored_outer_of(&views[i]);
        assert_outer_inside(&outers[i], &area);
    }
    assert_origins_distinct(outers, COUNT);

    server->focused_view = NULL;
    server->placement_policy = saved_policy;
    for (size_t i = 0; i < COUNT; i++) {
        views[i].xdg_toplevel = NULL;
        drop_view(server, ws, &views[i]);
    }
}

/*
 * 输出断开期间从 scrolling 切回 stacking 时保留 pending_restore；
 * 输出重绑触发 arrange 后自动收回视口外窗口。
 */
static void test_detached_output_switch_to_stacking_recovers_on_rebind(
    struct woodland_server *server, struct woodland_workspace *ws)
{
    struct wlr_box area = area_of(ws);
    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_SCROLLING);
    ws->layout.column_width = 0.5;

    struct woodland_view views[3];
    struct fake_xdg fxs[3];
    for (size_t i = 0; i < 3; i++) {
        make_view(&views[i], server, ws);
        attach_fake_xdg(&views[i], &fxs[i], area.width / 2, area.height);
    }
    server->focused_view = &views[0];
    woodland_layout_arrange(&ws->layout);
    assert(target_of(ws, &views[2]).x >= area.x + area.width);

    struct woodland_workspace_group *group = ws->group;
    struct woodland_output *saved_output = group->output;
    group->output = NULL;

    woodland_layout_set_mode(&ws->layout, WOODLAND_LAYOUT_STACKING);
    assert(ws->layout.has_pending_float_restore);
    assert(views[2].layout_float_restore.pending_restore);

    group->output = saved_output;
    woodland_workspace_layout_arrange(ws);
    assert(!ws->layout.has_pending_float_restore);

    struct wlr_box outers[3];
    for (size_t i = 0; i < 3; i++) {
        assert(!views[i].layout_float_restore.pending_restore);
        outers[i] = restored_outer_of(&views[i]);
        assert_outer_inside(&outers[i], &area);
    }
    assert_origins_distinct(outers, 3);

    server->focused_view = NULL;
    for (size_t i = 0; i < 3; i++) {
        views[i].xdg_toplevel = NULL;
        drop_view(server, ws, &views[i]);
    }
}

/*
 * 覆盖三条退出路径的其余两条 + 非平铺成员保护：
 *   1. woodland_workspace_move_view：scrolling 屏幕外窗口迁入 stacking 工作区，
 *      以及 stacking → scrolling → stacking 跨工作区往返还原原几何；
 *   2. woodland_view_rules_reeval：在 scrolling 下命中 floating=true 规则后离队收回；
 *   3. maximized / minimized / snapped / policy.floating=TRUE 不被切回 stacking 误改。
 */
static void test_single_view_exit_to_floating(struct woodland_server *server,
                                              struct woodland_workspace_group *group)
{
    struct woodland_workspace *ws_scroll = group->active;
    struct woodland_workspace *ws_stack = NULL;
    struct woodland_workspace *it;
    wl_list_for_each(it, &group->workspaces, group_link) {
        if (it != ws_scroll) {
            ws_stack = it;
            break;
        }
    }
    assert(ws_scroll && ws_stack);
    woodland_workspace_layout_set_mode(ws_stack, WOODLAND_LAYOUT_STACKING);
    woodland_workspace_layout_set_mode(ws_scroll, WOODLAND_LAYOUT_SCROLLING);
    ws_scroll->layout.column_width = 0.5;
    struct wlr_box area = area_of(ws_scroll);

    /* 1a. scrolling 屏幕外窗口迁入 stacking 工作区 → 收回可用区。 */
    struct woodland_view s0, s1, s2;
    struct fake_xdg fx0, fx1, fx2;
    make_view(&s0, server, ws_scroll);
    make_view(&s1, server, ws_scroll);
    make_view(&s2, server, ws_scroll);
    attach_fake_xdg(&s0, &fx0, 500, 800);
    attach_fake_xdg(&s1, &fx1, 500, 800);
    attach_fake_xdg(&s2, &fx2, 500, 800);
    server->focused_view = &s0;
    woodland_workspace_layout_arrange(ws_scroll);
    assert(target_of(ws_scroll, &s2).x >= area.x + area.width);

    woodland_workspace_move_view(&s2, ws_stack);
    assert(!woodland_layout_view_is_tiled(&s2));
    struct wlr_box o_s2 = restored_outer_of(&s2);
    assert_outer_inside(&o_s2, &area);

    /* 1b. stacking → scrolling → stacking 跨工作区往返还原原浮动几何。 */
    struct woodland_view roundtrip;
    struct fake_xdg fx_rt;
    make_view(&roundtrip, server, ws_stack);
    attach_fake_xdg(&roundtrip, &fx_rt, 400, 300);
    struct woodland_ssd_margins mrt;
    woodland_ssd_get_margins(&roundtrip, &mrt);
    wlr_scene_node_set_position(&roundtrip.scene_tree->node,
                                150 + mrt.left, 120 + mrt.top);
    woodland_workspace_move_view(&roundtrip, ws_scroll);
    assert(woodland_layout_view_is_tiled(&roundtrip));
    woodland_workspace_move_view(&roundtrip, ws_stack);
    assert(!woodland_layout_view_is_tiled(&roundtrip));
    struct wlr_box o_rt = restored_outer_of(&roundtrip);
    assert(near(o_rt.x, 150) && near(o_rt.y, 120));
    assert(fx_rt.toplevel.scheduled.width == 400 &&
           fx_rt.toplevel.scheduled.height == 300);

    /* 2. 规则 floating=true 使 scrolling 屏幕外窗口离队并收回可用区。 */
    struct woodland_view s3;
    struct fake_xdg fx3;
    make_view(&s3, server, ws_scroll);
    attach_fake_xdg(&s3, &fx3, 500, 800);
    s3.app_id = "org.test.floatme";
    woodland_workspace_layout_arrange(ws_scroll);
    assert(target_of(ws_scroll, &s3).x >= area.x + area.width);

    struct woodland_window_rule rule = WOODLAND_RULE_DEFAULT;
    rule.match.app_id = (struct woodland_rule_match_string){
        .op = WOODLAND_MATCH_IS,
        .value = "org.test.floatme",
    };
    rule.effects.floating = WOODLAND_TRI_TRUE;
    struct woodland_rule_set saved_rules = server->rule_set;
    woodland_rule_set_init(&server->rule_set, &rule, 1);

    woodland_view_rules_reeval(&s3);
    assert(!woodland_layout_view_is_tiled(&s3));
    struct wlr_box o_s3 = restored_outer_of(&s3);
    assert_outer_inside(&o_s3, &area);

    server->rule_set = saved_rules;
    s3.app_id = NULL;

    /* 3. 非平铺成员（maximized / minimized / snapped / policy.floating=TRUE）不被误改。 */
    struct woodland_view maxi, mini, snap, pfloat;
    make_view(&maxi, server, ws_scroll);
    make_view(&mini, server, ws_scroll);
    make_view(&snap, server, ws_scroll);
    make_view(&pfloat, server, ws_scroll);
    maxi.presentation.mode = WOODLAND_VIEW_MODE_MAXIMIZED;
    mini.presentation.minimized = true;
    snap.snapped_edges = WLR_EDGE_LEFT;
    pfloat.policy.floating = WOODLAND_TRI_TRUE;
    wlr_scene_node_set_position(&maxi.scene_tree->node, -50, -60);
    wlr_scene_node_set_position(&mini.scene_tree->node, -70, -80);
    wlr_scene_node_set_position(&snap.scene_tree->node, -90, -100);
    wlr_scene_node_set_position(&pfloat.scene_tree->node, 222, 333);

    woodland_workspace_layout_set_mode(ws_scroll, WOODLAND_LAYOUT_STACKING);
    assert(maxi.scene_tree->node.x == -50 && maxi.scene_tree->node.y == -60);
    assert(mini.scene_tree->node.x == -70 && mini.scene_tree->node.y == -80);
    assert(snap.scene_tree->node.x == -90 && snap.scene_tree->node.y == -100);
    assert(pfloat.scene_tree->node.x == 222 && pfloat.scene_tree->node.y == 333);

    server->focused_view = NULL;
    s0.xdg_toplevel = NULL;
    s1.xdg_toplevel = NULL;
    s2.xdg_toplevel = NULL;
    s3.xdg_toplevel = NULL;
    roundtrip.xdg_toplevel = NULL;
    drop_view(server, ws_scroll, &s0);
    drop_view(server, ws_scroll, &s1);
    drop_view(server, ws_stack, &s2);
    drop_view(server, ws_scroll, &s3);
    drop_view(server, ws_stack, &roundtrip);
    drop_view(server, ws_scroll, &maxi);
    drop_view(server, ws_scroll, &mini);
    drop_view(server, ws_scroll, &snap);
    drop_view(server, ws_scroll, &pfloat);
}

int main(void)
{
    test_mode_names();

    struct woodland_server server = {0};
    struct wlr_output *out1 = test_server_init(&server, 1000, 800);
    assert(out1 != NULL);
    server.seat = wlr_seat_create(server.display, "test-seat");
    assert(server.seat);

    assert(woodland_workspace_init(&server));
    struct woodland_output *wo1 = output_for(&server, out1);
    assert(wo1 != NULL);
    /* 可用区由 layer arrange 初始化；headless 单输出下就是整个输出。 */
    wo1->usable_area = (struct wlr_box){0, 0, 1000, 800};
    wo1->usable_area_valid = true;

    struct woodland_workspace_group *group = woodland_workspace_active_group(&server);
    assert(group != NULL);
    struct woodland_workspace *ws = group->active;
    assert(ws != NULL);

    /* 默认 stacking：引入布局层不改变现有浮动行为。 */
    assert(woodland_layout_mode(&ws->layout) == WOODLAND_LAYOUT_STACKING);

    test_stacking_is_noop(&server, ws);
    test_tiled_decoration_and_requests(&server, ws);
    test_master_single_fills(&server, ws);
    test_master_two_areas(&server, ws);
    test_master_neighbor(&server, ws);
    test_scrolling_columns(&server, ws);
    test_scrolling_single_centered(&server, ws);
    test_scrolling_stack_in_column(&server, ws);
    test_scrolling_neighbor(&server, ws);
    test_monocle_geometry_and_neighbor(&server, ws);
    test_member_exclusions(&server, ws);
    test_weight_normalization(&server, ws);
    test_many_members(&server, ws);
    test_per_workspace_layout(&server, group);
    test_layout_actions(&server, group);
    test_no_output_no_arrange(&server, ws);
    test_scrolling_to_stacking_offscreen_recovery(&server, ws, wo1);
    test_stacking_roundtrip_preserves_float_geometry(&server, ws, wo1);
    test_monocle_to_stacking_fans_out_unsaved(&server, ws);
    test_monocle_many_windows_cascade_distinct(&server, ws);
    test_detached_output_switch_to_stacking_recovers_on_rebind(&server, ws);
    test_single_view_exit_to_floating(&server, group);
    test_scrolling_to_stacking_multi_output_stays_on_workspace_output(&server, ws, wo1);

    woodland_workspace_finish(&server);
    test_server_finish(&server);
    return 0;
}
