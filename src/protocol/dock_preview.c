// SPDX-License-Identifier: GPL-2.0-only
/*
 * dock preview 的合成器侧渲染：treeland-foreign-toplevel-manager-v3 的
 * show / show_list / show_tooltip_surface 落到场景图。
 *
 * 与 treeland 的 DockPreview.qml 的取舍：
 *   - treeland 是 QML 三态（tooltip / 缩略图 / 列表）+ 收缩淡出动画；woodland
 *     只做**静态垂直列表**和 **tooltip surface**，show 与 show_list 共用列表。
 *   - 视觉对齐 window_switcher.c：深色圆角底板 + 行内应用图标 + 标题 + hover
 *     高亮 + 关闭按钮。配色（accent / dark）与字体都从 server->config 读，
 *     和 SSD / 切换器同一套来源，不另造常量。
 *
 * 渲染策略（最小可用）：
 *   - 列表是 cairo 画的一块 buffer，含底板、行 hover 高亮、标题与关闭按钮
 *     符号；应用图标是独立的 wlr_scene_buffer（用 woodland_ssd_get_icon_buffer
 *     的缓存），叠在面板 buffer 之上——和 window_switcher.c 一样，图标不重画。
 *   - tooltip 是 wlr_scene_surface（客户端 surface 自己提交内容），dest 尺寸
 *     取 surface 当前逻辑尺寸，协议要求“无额外内边距”。
 *
 * 布局坐标：popover 的 tree 挂 scene 根，位置是**布局坐标**（绝对）。锚点
 * surface 的布局坐标由协议层用 wlr_scene_node_for_each_buffer 解析后传入，
 * 这里只做 direction 贴边与输出内 clamp。
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <cairo.h>
#include <pango/pangocairo.h>

#include <linux/input-event-codes.h>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#include "dock_preview.h"
#include "action.h"
#include "icon.h"
#include "output.h"
#include "scene.h"
#include "session_lock.h"
#include "ui.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"

/* 列表视觉常量（对齐 window_switcher.c 的密度，观感一致） */
#define DP_ROW_HEIGHT 30
#define DP_PADDING 6
#define DP_TEXT_INSET 10
#define DP_ICON_SIZE 18
#define DP_ICON_GAP 8
#define DP_MIN_WIDTH 200
#define DP_MAX_WIDTH 480
#define DP_CLOSE_SIZE 24 /* 关闭按钮命中区（靠右），符号画在面板上 */
#define DP_MAX_ROWS 16
#define DP_TITLE_MAX 256
/* tooltip 装饰底板圆角（与列表面板一致） */
#define DP_TOOLTIP_CORNER 8

struct dp_row {
    struct woodland_view *view;
    struct wlr_scene_buffer *icon;
};

struct woodland_dock_preview {
    struct woodland_server *server;
    struct wlr_scene_tree *tree;         /* 挂 scene 根，懒建 */
    struct wlr_scene_buffer *panel;      /* 列表底板（cairo buffer） */
    struct wlr_scene_surface *tooltip;   /* tooltip 的 surface 节点 */
    struct wlr_scene_buffer *tooltip_frame; /* tooltip 的装饰底板（背景+边框） */
    struct wl_listener tooltip_destroy;  /* tooltip surface 销毁时清野指针 */
    struct dp_row rows[DP_MAX_ROWS];
    int row_count;
    int hovered; /* -1 无 */
    int width;
    int height;
    int x, y; /* 布局坐标（tree 的位置） */
    bool list_visible;
    bool tooltip_visible;
    float scale;
    /* 最近一次 show 的锚点参数：行数变化（关窗摘行）后按原参数重定位，
     * 不能拿当前左上角冒充锚点（每关一窗向左偏半宽）。 */
    int anchor_x, anchor_y;
    int offset_x, offset_y;
    uint32_t direction;
    /* 按下时命中的行/控件：释放必须落在同一目标才执行动作。 */
    int press_row; /* -1 无按下记录 */
    bool press_close;
    /* press 已被 popover 消费、release 还没到：与动作目标分开记。
     * 列表替换/隐藏/摘行只失效目标（press_row=-1），不能连带丢掉
     * release 消费——否则 release 落到下面客户端，收到无 press 的
     * release，按键状态错位。预览已隐藏时 release 仍须路由到这里。 */
    bool press_consumed;
    /* tooltip surface 被客户端销毁时的通知（协议层据此释放 owner） */
    void (*on_tooltip_destroyed)(void *data);
    void *on_tooltip_destroyed_data;
};

/* ==================== 颜色/字体（复用 config） ==================== */

static bool dp_dark(const struct woodland_dock_preview *dp)
{
    const struct woodland_config *cfg = dp->server->config;
    return cfg && cfg->appearance.color_scheme_set && cfg->appearance.dark;
}

static const char *dp_font(const struct woodland_dock_preview *dp)
{
    const struct woodland_config *cfg = dp->server->config;
    if (cfg && cfg->ssd.font && cfg->ssd.font[0]) {
        return cfg->ssd.font;
    }
    return "Sans 10";
}

static void dp_accent(const struct woodland_dock_preview *dp, double *r, double *g, double *b)
{
    woodland_ui_accent_rgb(dp->server->config, r, g, b);
}

/*
 * 输出定位（协议层不能 include placement.h，见 tools/check-layering.sh）：
 * 这里内联一份“找点所在的输出 / 工作区”，只依赖 output.h 里的公开结构。
 */
static struct woodland_output *dp_output_at(struct woodland_dock_preview *dp, double lx, double ly)
{
    struct woodland_server *server = dp->server;
    if (!server || !server->output_layout || !server->outputs.next) {
        return NULL;
    }
    struct woodland_output *wo;
    wl_list_for_each(wo, &server->outputs, link)
    {
        if (!wo->wlr_output) {
            continue;
        }
        struct wlr_box box;
        wlr_output_layout_get_box(server->output_layout, wo->wlr_output, &box);
        if (wlr_box_contains_point(&box, lx, ly)) {
            return wo;
        }
    }
    return NULL;
}

static struct woodland_output *dp_output_nearest(struct woodland_dock_preview *dp, double lx,
                                                 double ly)
{
    struct woodland_server *server = dp->server;
    if (!server || !server->output_layout || !server->outputs.next) {
        return NULL;
    }
    struct woodland_output *best = NULL;
    double best_dist = 0;
    struct woodland_output *wo;
    wl_list_for_each(wo, &server->outputs, link)
    {
        if (!wo->wlr_output) {
            continue;
        }
        struct wlr_box box;
        wlr_output_layout_get_box(server->output_layout, wo->wlr_output, &box);
        if (box.width <= 0 || box.height <= 0) {
            continue;
        }
        double px, py;
        wlr_box_closest_point(&box, lx, ly, &px, &py);
        double dx = lx - px;
        double dy = ly - py;
        double dist = dx * dx + dy * dy;
        if (!best || dist < best_dist) {
            best = wo;
            best_dist = dist;
        }
    }
    return best;
}

static void dp_workarea(struct woodland_output *out, struct wlr_box *area)
{
    memset(area, 0, sizeof(*area));
    if (!out || !out->wlr_output) {
        return;
    }
    if (out->server && out->server->output_layout) {
        wlr_output_layout_get_box(out->server->output_layout, out->wlr_output, area);
    }
    if (out->usable_area_valid) {
        area->x += out->usable_area.x;
        area->y += out->usable_area.y;
        area->width = out->usable_area.width;
        area->height = out->usable_area.height;
    }
}

/* ==================== tree 生命周期 ==================== */

static void dp_ensure_tree(struct woodland_dock_preview *dp)
{
    if (dp->tree) {
        return;
    }
    if (!dp->server->scene) {
        return;
    }
    dp->tree = wlr_scene_tree_create(&dp->server->scene->tree);
    if (dp->tree) {
        wlr_scene_node_set_enabled(&dp->tree->node, false);
    }
}

/* tooltip surface 被客户端销毁（或 compositor 收走）时清野指针。
 * wlroots 的 scene_surface 自己也挂了 surface->events.destroy 监听，会
 * destroy 掉它的 buffer 节点；我们必须同步置空 dp->tooltip，避免在后续
 * dp_clear_nodes 里对同一块 scene_surface 再 destroy 一次（double free）。
 * surface 没了，装饰底板也没意义了，一起收掉。 */
static void dp_tooltip_surface_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_dock_preview *dp = wl_container_of(listener, dp, tooltip_destroy);
    (void)data;
    if (dp->tooltip_destroy.link.prev) {
        wl_list_remove(&dp->tooltip_destroy.link);
        wl_list_init(&dp->tooltip_destroy.link);
    }
    dp->tooltip = NULL;
    if (dp->tooltip_frame) {
        wlr_scene_node_destroy(&dp->tooltip_frame->node);
        dp->tooltip_frame = NULL;
    }
    dp->tooltip_visible = false;
    if (dp->tree) {
        wlr_scene_node_set_enabled(&dp->tree->node, false);
    }
    /* popover 已不在屏上：通知协议层同步释放 owner，不能等下一次
     * motion 兜底（光标层只在 popover active 时才调 handle_motion，
     * 那个兜底分支根本跑不到）。 */
    if (dp->on_tooltip_destroyed) {
        dp->on_tooltip_destroyed(dp->on_tooltip_destroyed_data);
    }
}

/* 清掉面板与 tooltip 的节点，但保留 tree（下次 show 复用） */
static void dp_clear_nodes(struct woodland_dock_preview *dp)
{
    if (dp->panel) {
        wlr_scene_node_destroy(&dp->panel->node);
        dp->panel = NULL;
    }
    if (dp->tooltip_frame) {
        wlr_scene_node_destroy(&dp->tooltip_frame->node);
        dp->tooltip_frame = NULL;
    }
    if (dp->tooltip) {
        /* 先摘掉 surface 的 destroy 监听：scene_surface 被销毁时它自己会
         * 摘掉自己那份（surface_destroy），但我们这份挂在同一个 signal 上，
         * 不摘就会在 surface 之后销毁时踩到已释放的 scene_surface 内存。 */
        if (dp->tooltip_destroy.link.prev) {
            wl_list_remove(&dp->tooltip_destroy.link);
            wl_list_init(&dp->tooltip_destroy.link);
        }
        wlr_scene_node_destroy(&dp->tooltip->buffer->node);
        dp->tooltip = NULL;
    }
    for (int i = 0; i < dp->row_count; i++) {
        if (dp->rows[i].icon) {
            wlr_scene_node_destroy(&dp->rows[i].icon->node);
        }
        dp->rows[i].icon = NULL;
        dp->rows[i].view = NULL;
    }
    dp->row_count = 0;
    dp->hovered = -1;
    /* 只失效动作目标；press_consumed 保留到匹配的 release 到达 */
    dp->press_row = -1;
    dp->press_close = false;
}

struct woodland_dock_preview *woodland_dock_preview_create(struct woodland_server *server)
{
    struct woodland_dock_preview *dp = calloc(1, sizeof(*dp));
    if (!dp) {
        return NULL;
    }
    dp->server = server;
    dp->hovered = -1;
    dp->press_row = -1;
    wl_list_init(&dp->tooltip_destroy.link);
    return dp;
}

void woodland_dock_preview_destroy(struct woodland_dock_preview *dp)
{
    if (!dp) {
        return;
    }
    dp_clear_nodes(dp);
    if (dp->tree) {
        wlr_scene_node_destroy(&dp->tree->node);
        dp->tree = NULL;
    }
    free(dp);
}

bool woodland_dock_preview_is_active(const struct woodland_dock_preview *dp)
{
    return dp && (dp->list_visible || dp->tooltip_visible);
}

void woodland_dock_preview_set_tooltip_destroyed_callback(
    struct woodland_dock_preview *dp, void (*callback)(void *data), void *data)
{
    if (!dp) {
        return;
    }
    dp->on_tooltip_destroyed = callback;
    dp->on_tooltip_destroyed_data = data;
}

/* ==================== 布局测量与摆放 ==================== */

static void dp_measure(struct woodland_dock_preview *dp)
{
    int max_text_w = 0;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        dp->width = DP_MIN_WIDTH;
        dp->height = DP_PADDING * 2 + dp->row_count * DP_ROW_HEIGHT;
        return;
    }
    cairo_t *cr = cairo_create(surf);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string(dp_font(dp));
    if (desc) {
        pango_layout_set_font_description(layout, desc);
        pango_font_description_free(desc);
    }
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);

    for (int i = 0; i < dp->row_count; i++) {
        struct woodland_view *v = dp->rows[i].view;
        const char *title = (v->title && v->title[0]) ? v->title
                           : (v->app_id && v->app_id[0]) ? v->app_id : "Untitled";
        pango_layout_set_text(layout, title, -1);
        int tw = 0, th = 0;
        pango_layout_get_pixel_size(layout, &tw, &th);
        if (tw > max_text_w) {
            max_text_w = tw;
        }
    }

    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_destroy(surf);

    /* 文本右侧给关闭按钮让位 */
    int w = DP_PADDING * 2 + DP_TEXT_INSET + DP_ICON_SIZE + DP_ICON_GAP + max_text_w +
            DP_CLOSE_SIZE;
    if (w < DP_MIN_WIDTH) {
        w = DP_MIN_WIDTH;
    }
    if (w > DP_MAX_WIDTH) {
        w = DP_MAX_WIDTH;
    }
    dp->width = w;
    dp->height = DP_PADDING * 2 + dp->row_count * DP_ROW_HEIGHT;
}

static void dp_clamp_to_output(struct woodland_dock_preview *dp, int *lx, int *ly)
{
    struct woodland_output *out = dp_output_at(dp, *lx, *ly);
    if (!out) {
        out = dp_output_nearest(dp, *lx, *ly);
    }
    struct wlr_box area = {0};
    dp_workarea(out, &area);
    if (area.width <= 0 || area.height <= 0) {
        /* 没有输出（单测/早期启动）：不 clamp */
        return;
    }
    if (*lx < area.x) {
        *lx = area.x;
    }
    if (*ly < area.y) {
        *ly = area.y;
    }
    if (*lx + dp->width > area.x + area.width) {
        *lx = area.x + area.width - dp->width;
    }
    if (*ly + dp->height > area.y + area.height) {
        *ly = area.y + area.height - dp->height;
    }
}

/* 计算 popover 左上角（布局坐标），锚点 (ax,ay) + 偏移 (px,py) + direction。
 *
 * 对齐 treeland DockPreview.qml 的 unadjustedFrameX/Y：客户端给的 (px,py)
 * 是**垂直于 direction 方向上的中心点**，不是左上角——
 *   - bottom/top：水平居中于 px（X = ax+px-w/2）；
 *   - left/right：垂直居中于 py（Y = ay+py-h/2）。
 * 沿 direction 方向则贴对应边：top 贴顶、bottom 贴底、left 贴左、right 贴右。 */
static void dp_place(struct woodland_dock_preview *dp, int ax, int ay, int px, int py,
                     uint32_t direction, int w, int h)
{
    dp->width = w;
    dp->height = h;
    int lx, ly;
    switch (direction) {
    case 0: /* top：顶边贴锚点偏移，水平居中 */
        lx = ax + px - w / 2;
        ly = ay + py;
        break;
    case 1: /* right：右边缘贴锚点偏移，垂直居中 */
        lx = ax + px - w;
        ly = ay + py - h / 2;
        break;
    case 3: /* left：左边缘贴锚点偏移，垂直居中 */
        lx = ax + px;
        ly = ay + py - h / 2;
        break;
    case 2: /* bottom：底边贴锚点偏移，水平居中 */
    default:
        lx = ax + px - w / 2;
        ly = ay + py - h;
        break;
    }
    dp_clamp_to_output(dp, &lx, &ly);
    dp->x = lx;
    dp->y = ly;
    if (dp->tree) {
        wlr_scene_node_set_position(&dp->tree->node, lx, ly);
    }
}

/* ==================== 列表渲染 ==================== */

/* 画 tooltip 的装饰底板：圆角背景 + 边框，垫在客户端 tooltip surface 之下。
 * 客户端只提供内容（协议说它不得自绘 popover 背景），所以背景/边框由合成器
 * 画。尺寸与 tooltip surface 逻辑尺寸一致，无额外内边距。 */
static void dp_render_tooltip_frame(struct woodland_dock_preview *dp)
{
    if (dp->width <= 0 || dp->height <= 0) {
        return;
    }
    float scale = dp->scale > 0.0f ? dp->scale : 1.0f;
    int px_w = (int)ceil(dp->width * scale);
    int px_h = (int)ceil(dp->height * scale);
    if (px_w <= 0 || px_h <= 0) {
        return;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px_w, px_h);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return;
    }
    cairo_surface_set_device_scale(surf, scale, scale);
    cairo_t *cr = cairo_create(surf);

    /* 与列表面板同一套配色来源：深/浅色 + 边框 */
    bool dark = dp_dark(dp);
    double bg[4] = {0.98, 0.98, 0.98, 0.97};
    double border[4] = {0.80, 0.80, 0.80, 0.90};
    if (dark) {
        bg[0] = 0.16; bg[1] = 0.16; bg[2] = 0.16;
        border[0] = 0.32; border[1] = 0.32; border[2] = 0.32;
    }

    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    woodland_ui_rounded_rect(cr, 0.5, 0.5, dp->width - 1.0, dp->height - 1.0,
                             DP_TOOLTIP_CORNER);
    cairo_set_source_rgba(cr, bg[0], bg[1], bg[2], bg[3]);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, border[0], border[1], border[2], border[3]);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    cairo_destroy(cr);
    cairo_surface_flush(surf);

    struct wlr_buffer *buf = woodland_ui_wrap_cairo_surface(surf, dp->width, dp->height);
    if (!buf) {
        return;
    }
    if (!dp->tooltip_frame) {
        dp->tooltip_frame = wlr_scene_buffer_create(dp->tree, buf);
    } else {
        wlr_scene_buffer_set_buffer(dp->tooltip_frame, buf);
    }
    wlr_buffer_drop(buf);
    if (dp->tooltip_frame) {
        wlr_scene_buffer_set_dest_size(dp->tooltip_frame, dp->width, dp->height);
        wlr_scene_node_set_position(&dp->tooltip_frame->node, 0, 0);
        wlr_scene_node_set_enabled(&dp->tooltip_frame->node, true);
        /* 底板垫在 surface 之下 */
        if (dp->tooltip) {
            wlr_scene_node_place_below(&dp->tooltip_frame->node, &dp->tooltip->buffer->node);
        }
    }
}

static void dp_render_panel(struct woodland_dock_preview *dp)
{
    if (dp->row_count <= 0 || dp->width <= 0 || dp->height <= 0) {
        return;
    }
    float scale = dp->scale > 0.0f ? dp->scale : 1.0f;
    int px_w = (int)ceil(dp->width * scale);
    int px_h = (int)ceil(dp->height * scale);
    if (px_w <= 0 || px_h <= 0) {
        return;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px_w, px_h);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        return;
    }
    cairo_surface_set_device_scale(surf, scale, scale);
    cairo_t *cr = cairo_create(surf);

    bool dark = dp_dark(dp);
    double bg[4] = {0.98, 0.98, 0.98, 0.98};
    double border[4] = {0.80, 0.80, 0.80, 0.90};
    double text[4] = {0.12, 0.12, 0.12, 1.0};
    double close_icon[4] = {0.35, 0.35, 0.35, 0.9};
    if (dark) {
        bg[0] = 0.16; bg[1] = 0.16; bg[2] = 0.16;
        border[0] = 0.32; border[1] = 0.32; border[2] = 0.32;
        text[0] = 0.92; text[1] = 0.92; text[2] = 0.92;
        close_icon[0] = 0.75; close_icon[1] = 0.75; close_icon[2] = 0.75;
    }
    double ar = 0, ag = 0, ab = 0;
    dp_accent(dp, &ar, &ag, &ab);

    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    /* 底板 + 边框 */
    double corner_r = 8.0;
    woodland_ui_rounded_rect(cr, 0.5, 0.5, dp->width - 1.0, dp->height - 1.0, corner_r);
    cairo_set_source_rgba(cr, bg[0], bg[1], bg[2], bg[3]);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, border[0], border[1], border[2], border[3]);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *desc = pango_font_description_from_string(dp_font(dp));
    if (desc) {
        pango_layout_set_font_description(layout, desc);
        pango_font_description_free(desc);
    }
    pango_layout_set_single_paragraph_mode(layout, TRUE);
    pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    int text_x = DP_PADDING + DP_TEXT_INSET + DP_ICON_SIZE + DP_ICON_GAP;
    int text_w = dp->width - text_x - DP_PADDING - DP_CLOSE_SIZE;
    if (text_w < 1) {
        text_w = 1;
    }
    pango_layout_set_width(layout, text_w * PANGO_SCALE);

    for (int i = 0; i < dp->row_count; i++) {
        int row_y = DP_PADDING + i * DP_ROW_HEIGHT;
        bool hovered = (i == dp->hovered);

        if (hovered) {
            woodland_ui_rounded_rect(cr, DP_PADDING, row_y,
                                     dp->width - 2 * DP_PADDING, DP_ROW_HEIGHT - 2, 4.0);
            cairo_set_source_rgba(cr, ar, ag, ab, 0.30);
            cairo_fill(cr);
        }

        struct woodland_view *v = dp->rows[i].view;
        const char *title = (v->title && v->title[0]) ? v->title
                           : (v->app_id && v->app_id[0]) ? v->app_id : "Untitled";
        pango_layout_set_text(layout, title, -1);
        int tw = 0, th = 0;
        pango_layout_get_pixel_size(layout, &tw, &th);
        cairo_set_source_rgba(cr, text[0], text[1], text[2], text[3]);
        cairo_move_to(cr, text_x, row_y + (DP_ROW_HEIGHT - th) / 2.0);
        pango_cairo_show_layout(cr, layout);

        /* 关闭按钮 ×（画在面板 buffer 上，命中区在 handle_button 里算） */
        double cx = dp->width - DP_PADDING - DP_CLOSE_SIZE / 2.0;
        double cy = row_y + DP_ROW_HEIGHT / 2.0;
        double s = DP_CLOSE_SIZE * 0.28;
        cairo_set_source_rgba(cr, close_icon[0], close_icon[1], close_icon[2],
                              hovered ? 1.0 : 0.55);
        cairo_set_line_width(cr, 1.4);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_move_to(cr, cx - s, cy - s);
        cairo_line_to(cr, cx + s, cy + s);
        cairo_move_to(cr, cx + s, cy - s);
        cairo_line_to(cr, cx - s, cy + s);
        cairo_stroke(cr);
    }

    g_object_unref(layout);
    cairo_destroy(cr);
    cairo_surface_flush(surf);

    struct wlr_buffer *buf = woodland_ui_wrap_cairo_surface(surf, dp->width, dp->height);
    if (!buf) {
        return;
    }
    if (!dp->panel) {
        dp->panel = wlr_scene_buffer_create(dp->tree, buf);
    } else {
        wlr_scene_buffer_set_buffer(dp->panel, buf);
    }
    wlr_buffer_drop(buf);
    if (dp->panel) {
        wlr_scene_buffer_set_dest_size(dp->panel, dp->width, dp->height);
        wlr_scene_node_set_position(&dp->panel->node, 0, 0);
        wlr_scene_node_set_enabled(&dp->panel->node, true);
    }
}

/* 逐行摆放图标 buffer（叠在面板上） */
static void dp_update_icons(struct woodland_dock_preview *dp)
{
    float scale = dp->scale > 0.0f ? dp->scale : 1.0f;
    for (int i = 0; i < dp->row_count; i++) {
        struct wlr_buffer *icon =
            woodland_ssd_get_icon_buffer(dp->rows[i].view, DP_ICON_SIZE, scale);
        if (!icon) {
            if (dp->rows[i].icon) {
                wlr_scene_node_set_enabled(&dp->rows[i].icon->node, false);
                wlr_scene_buffer_set_buffer(dp->rows[i].icon, NULL);
            }
            continue;
        }
        if (!dp->rows[i].icon) {
            dp->rows[i].icon = wlr_scene_buffer_create(dp->tree, icon);
        } else {
            wlr_scene_buffer_set_buffer(dp->rows[i].icon, icon);
        }
        if (dp->rows[i].icon) {
            int row_y = DP_PADDING + i * DP_ROW_HEIGHT;
            int icon_x = DP_PADDING + DP_TEXT_INSET;
            int icon_y = row_y + (DP_ROW_HEIGHT - DP_ICON_SIZE) / 2;
            wlr_scene_buffer_set_dest_size(dp->rows[i].icon, DP_ICON_SIZE, DP_ICON_SIZE);
            wlr_scene_node_set_position(&dp->rows[i].icon->node, icon_x, icon_y);
            wlr_scene_node_set_enabled(&dp->rows[i].icon->node, true);
            if (dp->panel) {
                wlr_scene_node_place_above(&dp->rows[i].icon->node, &dp->panel->node);
            }
        }
    }
}

/* ==================== 公开入口 ==================== */

void woodland_dock_preview_show_list(struct woodland_dock_preview *dp,
                                     struct woodland_view **views, size_t count,
                                     int anchor_x, int anchor_y, int x, int y,
                                     uint32_t direction)
{
    if (!dp) {
        return;
    }
    /* 锁屏期间不显示：popover tree 挂 scene 根并 raise_to_top，
     * 无门控会画到锁屏上方。 */
    if (woodland_session_lock_is_locked(dp->server)) {
        woodland_dock_preview_hide(dp);
        return;
    }
    dp->scale = 1.0f;
    struct woodland_output *out = dp_output_at(dp, anchor_x, anchor_y);
    if (!out) {
        out = dp_output_nearest(dp, anchor_x, anchor_y);
    }
    if (out && out->wlr_output && out->wlr_output->scale > 0.0f) {
        dp->scale = out->wlr_output->scale;
    }

    /* 先清掉旧 popover 的节点与行数据（含 row_count / hovered），再填新行 */
    dp_clear_nodes(dp);
    dp->row_count = 0;
    for (size_t i = 0; i < count && dp->row_count < DP_MAX_ROWS; i++) {
        if (!views[i]) {
            continue;
        }
        /* 重复 identifier 去重：同一 view 多行时 unmapped 摘不干净会 UAF */
        bool dup = false;
        for (int j = 0; j < dp->row_count; j++) {
            if (dp->rows[j].view == views[i]) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        dp->rows[dp->row_count].view = views[i];
        dp->rows[dp->row_count].icon = NULL;
        dp->row_count++;
    }
    dp->anchor_x = anchor_x;
    dp->anchor_y = anchor_y;
    dp->offset_x = x;
    dp->offset_y = y;
    dp->direction = direction;

    if (dp->row_count <= 0) {
        /* 空列表：协议语义是收起 popover */
        woodland_dock_preview_hide(dp);
        return;
    }

    /* 先量尺寸，再按锚点 + direction 摆位置 */
    dp_ensure_tree(dp);
    if (!dp->tree) {
        return;
    }
    dp->list_visible = true;
    dp->tooltip_visible = false;
    wlr_scene_node_set_enabled(&dp->tree->node, true);
    wlr_scene_node_raise_to_top(&dp->tree->node);

    dp_measure(dp);
    dp_place(dp, anchor_x, anchor_y, x, y, direction, dp->width, dp->height);
    dp_render_panel(dp);
    dp_update_icons(dp);
}

void woodland_dock_preview_show_tooltip(struct woodland_dock_preview *dp,
                                        struct wlr_surface *surface,
                                        int anchor_x, int anchor_y, int x, int y,
                                        uint32_t direction)
{
    if (!dp || !surface) {
        return;
    }
    if (woodland_session_lock_is_locked(dp->server)) {
        woodland_dock_preview_hide(dp);
        return;
    }
    int w = surface->current.width;
    int h = surface->current.height;
    if (w <= 0 || h <= 0) {
        woodland_dock_preview_hide(dp);
        return;
    }

    /* 与 show_list 一样，scale 取锚点所在输出，装饰底板按输出缩放绘制 */
    dp->scale = 1.0f;
    struct woodland_output *out = dp_output_at(dp, anchor_x, anchor_y);
    if (!out) {
        out = dp_output_nearest(dp, anchor_x, anchor_y);
    }
    if (out && out->wlr_output && out->wlr_output->scale > 0.0f) {
        dp->scale = out->wlr_output->scale;
    }

    dp_clear_nodes(dp);
    dp->anchor_x = anchor_x;
    dp->anchor_y = anchor_y;
    dp->offset_x = x;
    dp->offset_y = y;
    dp->direction = direction;
    dp->list_visible = false;
    dp->tooltip_visible = false;
    dp_ensure_tree(dp);
    if (!dp->tree) {
        return;
    }

    dp_place(dp, anchor_x, anchor_y, x, y, direction, w, h);

    dp->tooltip = wlr_scene_surface_create(dp->tree, surface);
    if (!dp->tooltip) {
        return;
    }
    /* 节点真的建好才算显示：is_active 必须如实，协议层靠它决定
     * owner 归属与诊断记录，不能先置 visible 再失败。 */
    dp->tooltip_visible = true;
    wlr_scene_node_set_enabled(&dp->tree->node, true);
    wlr_scene_node_raise_to_top(&dp->tree->node);
    wlr_scene_node_set_position(&dp->tooltip->buffer->node, 0, 0);
    /* 客户端只画内容（文字），背景/边框由合成器画在 surface 之下 */
    dp_render_tooltip_frame(dp);
    /* 监听 surface 销毁：surface 死了我们得清野指针，否则下次 dp_clear_nodes
     * 会对一块已释放的 scene_surface 重复 destroy（见 crash 分析）。 */
    dp->tooltip_destroy.notify = dp_tooltip_surface_destroy;
    wl_signal_add(&surface->events.destroy, &dp->tooltip_destroy);
}

void woodland_dock_preview_hide(struct woodland_dock_preview *dp)
{
    if (!dp) {
        return;
    }
    dp->list_visible = false;
    dp->tooltip_visible = false;
    dp_clear_nodes(dp);
    if (dp->tree) {
        wlr_scene_node_set_enabled(&dp->tree->node, false);
    }
}

/* ==================== 命中测试与输入 ==================== */

/* 返回命中的行（-1 = 无），关闭按钮命中在 hit_close 里单独算 */
static int dp_hit_row(struct woodland_dock_preview *dp, double lx, double ly)
{
    if (!dp->list_visible || dp->row_count <= 0 || !dp->tree) {
        return -1;
    }
    double rx = lx - dp->x;
    double ry = ly - dp->y;
    if (rx < 0 || ry < 0 || rx >= dp->width || ry >= dp->height) {
        return -1;
    }
    int idx = (int)((ry - DP_PADDING) / DP_ROW_HEIGHT);
    if (idx < 0 || idx >= dp->row_count) {
        return -1;
    }
    int row_y = DP_PADDING + idx * DP_ROW_HEIGHT;
    if (ry < row_y || ry >= row_y + DP_ROW_HEIGHT) {
        return -1;
    }
    return idx;
}

static bool dp_hit_close(struct woodland_dock_preview *dp, double lx, double ly, int *out_idx)
{
    if (!dp->list_visible || dp->row_count <= 0) {
        return false;
    }
    double rx = lx - dp->x;
    double ry = ly - dp->y;
    if (rx < 0 || ry < 0 || rx >= dp->width || ry >= dp->height) {
        return false;
    }
    int idx = (int)((ry - DP_PADDING) / DP_ROW_HEIGHT);
    if (idx < 0 || idx >= dp->row_count) {
        return false;
    }
    int close_x = dp->width - DP_PADDING - DP_CLOSE_SIZE;
    if (rx >= close_x && rx < close_x + DP_CLOSE_SIZE) {
        if (out_idx) {
            *out_idx = idx;
        }
        return true;
    }
    return false;
}

bool woodland_dock_preview_handle_motion(struct woodland_dock_preview *dp, double lx, double ly)
{
    if (!dp || !dp->list_visible) {
        /* tooltip 不消费 motion：指针照常命中 dock 本体 */
        return false;
    }
    double rx = lx - dp->x;
    double ry = ly - dp->y;
    bool inside = rx >= 0 && ry >= 0 && rx < dp->width && ry < dp->height;
    int idx = inside ? dp_hit_row(dp, lx, ly) : -1;
    if (idx != dp->hovered) {
        dp->hovered = idx;
        dp_render_panel(dp);
    }
    /* 只在矩形内消费；矩形外放行正常命中测试，dock 才能观察指针离开 */
    return inside;
}

int woodland_dock_preview_row_count(const struct woodland_dock_preview *dp)
{
    return (dp && dp->list_visible) ? dp->row_count : 0;
}

bool woodland_dock_preview_rect(const struct woodland_dock_preview *dp, int *x, int *y,
                                int *width, int *height)
{
    if (!dp || !(dp->list_visible || dp->tooltip_visible)) {
        return false;
    }
    if (x) {
        *x = dp->x;
    }
    if (y) {
        *y = dp->y;
    }
    if (width) {
        *width = dp->width;
    }
    if (height) {
        *height = dp->height;
    }
    return true;
}

bool woodland_dock_preview_handle_button(struct woodland_dock_preview *dp, uint32_t button,
                                         uint32_t state, double lx, double ly)
{
    if (!dp || button != BTN_LEFT) {
        return false;
    }
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
        /* 新 press 永远开启新配对：上一对的 release 若被快捷键捕获
         * 吃掉或设备拔掉而没到这里，残留记账必须先清，否则这次
         * 点击的 release 会被误吞、客户端按钮卡死。 */
        dp->press_row = -1;
        dp->press_close = false;
        dp->press_consumed = false;
        if (!dp->list_visible) {
            return false;
        }
        int close_idx = -1;
        if (dp_hit_close(dp, lx, ly, &close_idx)) {
            dp->press_row = close_idx;
            dp->press_close = true;
            dp->press_consumed = true;
            return true;
        }
        int idx = dp_hit_row(dp, lx, ly);
        dp->press_row = idx;
        dp->press_close = false;
        dp->press_consumed = idx >= 0;
        return idx >= 0;
    }
    /* RELEASED：只认按下时记录的目标，同行同控件释放才执行；
     * 按下被 popover 消费时释放也消费，避免 release 漏给客户端错配。
     * 列表已被替换/隐藏/摘行时动作目标已失效（press_row=-1），但
     * press_consumed 还在：这一发 release 仍须吞掉，且光标层在
     * popover inactive 时也会把 release 路由到这里。 */
    int press_row = dp->press_row;
    bool press_close = dp->press_close;
    bool press_consumed = dp->press_consumed;
    dp->press_row = -1;
    dp->press_close = false;
    dp->press_consumed = false;
    if (!press_consumed) {
        return false;
    }
    if (press_row < 0 || !dp->list_visible) {
        return true;
    }
    if (press_close) {
        int close_idx = -1;
        if (dp_hit_close(dp, lx, ly, &close_idx) && close_idx == press_row &&
            press_row < dp->row_count && dp->rows[press_row].view) {
            woodland_view_close(dp->rows[press_row].view);
        }
        return true;
    }
    int idx = dp_hit_row(dp, lx, ly);
    if (idx == press_row && idx >= 0 && idx < dp->row_count && dp->rows[idx].view) {
        struct woodland_action_request req = {
            .action = WOODLAND_ACTION_FOCUS,
            .source = WOODLAND_ACTION_SOURCE_FOREIGN_TOPLEVEL,
            .view = dp->rows[idx].view,
        };
        (void)woodland_action_run(dp->server, &req);
    }
    return true;
}

void woodland_dock_preview_reset_press(struct woodland_dock_preview *dp)
{
    if (!dp) {
        return;
    }
    dp->press_row = -1;
    dp->press_close = false;
    dp->press_consumed = false;
}

bool woodland_dock_preview_view_unmapped(struct woodland_dock_preview *dp,
                                         struct woodland_view *view)
{
    if (!dp || !dp->list_visible || !view) {
        return false;
    }
    /* 摘除全部匹配行（双保险：show 已去重，这里仍不假设唯一），
     * 否则残留行重绘时会读已释放的 view。 */
    bool removed = false;
    int write = 0;
    for (int i = 0; i < dp->row_count; i++) {
        if (dp->rows[i].view == view) {
            if (dp->rows[i].icon) {
                wlr_scene_node_destroy(&dp->rows[i].icon->node);
            }
            removed = true;
            continue;
        }
        if (write != i) {
            dp->rows[write] = dp->rows[i];
        }
        write++;
    }
    if (!removed) {
        return false;
    }
    for (int i = write; i < dp->row_count; i++) {
        dp->rows[i].view = NULL;
        dp->rows[i].icon = NULL;
    }
    dp->row_count = write;
    /* 行序变了，hover/press 下标不再可信；press_consumed 保留，
     * 匹配的 release 仍须吞掉（见 press_consumed 注释） */
    dp->hovered = -1;
    dp->press_row = -1;
    dp->press_close = false;
    if (dp->row_count <= 0) {
        woodland_dock_preview_hide(dp);
        /* 通知协议层同步释放 owner，不等下一次 motion 兜底 */
        return true;
    }
    dp_measure(dp);
    /* 按最近一次 show 的锚点参数重定位，不拿当前左上角冒充锚点 */
    dp_place(dp, dp->anchor_x, dp->anchor_y, dp->offset_x, dp->offset_y, dp->direction,
             dp->width, dp->height);
    dp_render_panel(dp);
    dp_update_icons(dp);
    return false;
}
