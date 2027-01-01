// SPDX-License-Identifier: GPL-2.0-only
/*
 * Scrolling：横向排成一串列，超出可用区时靠平移视口露出焦点列。
 *
 *   ┌──────┬──────┬──────┬──────┐
 *   │ col0 │ col1 │ col2 │ col3 │  → 视口外还有列
 *   │      │      │      │      │
 *   └──────┴──────┴──────┴──────┘
 *          └─ 焦点列 ─┘
 *
 * 几何口径取自 mango 的 scroller()，只保留 woodland 现在需要的部分：
 *
 *   - **以焦点列定位，左右列相对它推导**（不是从左边界一路累加）。这样列间距
 *     恒定，滚动时不会因为前面某列被夹窄而让后面所有列跟着漂移。
 *   - **单列居中**，且 smartgaps 下无间隙。
 *   - **列内成员纵向堆叠**，按 weight 分摊；权重归一化口径与 master 相同
 *     （未设置的成员拿已有权重的平均值，而不是恒定 1.0）。
 *
 * 没做的：mango 的 overspread（首尾列贴边铺开）、tab 组、交互式 resize grab。
 * 它们都要一整套拖拽状态机，等有对应交互需求时再在 ops 后面加。
 */
#include "config.h"

#include <stddef.h>
#include <stdlib.h>

#include <wlr/util/edges.h>

#include "layout_calc.h"
#include "layout_internal.h"
#include "view.h"
#include "woodland.h"
#include "workspace.h"

/* 成员表里第 column 列的成员，按成员表顺序收集；返回收集到的个数。 */
static size_t collect_column(struct woodland_layout *layout, int column,
                             struct woodland_layout_member **out, size_t max)
{
    size_t n = 0;
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        if (member->column == column) {
            if (!out) {
                n++;
            } else if (n < max) {
                out[n++] = member;
            }
        }
    }
    return n;
}

/*
 * 首次见到某成员时给它分配列号：按成员表顺序递增，保证列的左右次序与窗口
 * 加入的先后一致。已经分配过的成员不动（用户的列归属调整要保留）。
 *
 * 新成员默认开新列（niri / mango 的默认行为）：每列一个窗口，横向滚动。
 * 想让新窗口并入当前列的话由调用方直接改 member->column。
 */
static void scrolling_attach(struct woodland_layout *layout,
                             struct woodland_layout_member *member)
{
    if (member->column >= 0) {
        return;
    }
    int next = 0;
    struct woodland_layout_member *it;
    wl_list_for_each(it, &layout->members, link) {
        if (it != member && it->column >= next) {
            next = it->column + 1;
        }
    }
    member->column = next;
}

/*
 * 列内纵向堆叠：与 master 的行切分同一个口径（未设置的成员拿已有权重的
 * 平均值、余数给最后一个），但归一化只在局部数组里算，**不写回
 * member->weight**——写回之后就分不清"用户调过"和"自动补的"。
 */
static void arrange_column(struct woodland_layout *layout, int column, int columns,
                           const struct wlr_box *col_box, int gap)
{
    size_t n = collect_column(layout, column, NULL, 0);
    if (n == 0) {
        return;
    }
    struct woodland_layout_member **rows = calloc(n, sizeof(*rows));
    double *weights = calloc(n, sizeof(*weights));
    struct wlr_box *boxes = calloc(n, sizeof(*boxes));
    if (!rows || !weights || !boxes) {
        free(rows);
        free(weights);
        free(boxes);
        return;
    }
    collect_column(layout, column, rows, n);
    for (size_t i = 0; i < n; i++) {
        weights[i] = rows[i]->weight;
    }
    if (!woodland_layout_calc_split_rows(col_box, weights, n, gap, boxes)) {
        free(rows);
        free(weights);
        free(boxes);
        return;
    }

    for (size_t i = 0; i < n; i++) {
        struct wlr_box box = boxes[i];
        woodland_layout_clamp(rows[i]->view, &box.width, &box.height);

        uint32_t edges = woodland_layout_calc_row_edges(i, n);
        /*
         * 左右两侧是否"被贴住"取决于这一列外面还有没有邻列：滚动布局里
         * 只有一列时它居中、两侧是空的；多列时左右都有邻居。
         */
        if (columns > 1) {
            edges |= WLR_EDGE_LEFT | WLR_EDGE_RIGHT;
        }
        rows[i]->target = box;
        woodland_layout_apply(rows[i]->view, &box, edges);
    }
    free(rows);
    free(weights);
    free(boxes);
}

/* 焦点所在列；找不到焦点窗口时返回第一列。 */
static int focus_column(struct woodland_layout *layout)
{
    struct woodland_workspace *ws = layout->workspace;
    struct woodland_server *server = ws ? ws->server : NULL;
    if (!server) {
        return 0;
    }
    struct woodland_view *focus = server->focused_view;
    if (focus) {
        struct woodland_layout_member *member = woodland_layout_member_of(layout, focus);
        if (member && member->column >= 0) {
            return member->column;
        }
    }
    /* 没有焦点或焦点不在布局里：退回成员表里第一个成员所在的列。 */
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        if (member->column >= 0) {
            return member->column;
        }
    }
    return 0;
}

static void scrolling_arrange(struct woodland_layout *layout, const struct wlr_box *area)
{
    if (!area || area->width <= 0 || area->height <= 0) {
        return;
    }
    int columns = woodland_layout_max_column(layout);
    if (columns <= 0) {
        return;
    }

    struct woodland_layout_scroll_params params = {
        .column_width = layout->column_width,
        .scroll_offset = layout->scroll_offset,
        .scroll_to_focus = layout->scroll_to_focus,
        .columns = columns,
        .focus_column = focus_column(layout),
        .gap = WOODLAND_LAYOUT_SCROLL_GAP,
    };
    struct woodland_layout_scroll_plan plan = {0};
    if (!woodland_layout_calc_scroll_plan(area, &params, &plan)) {
        return;
    }

    struct wlr_box col_box = woodland_layout_calc_scroll_column_box(area, &plan,
                                                                      plan.focus_column);
    arrange_column(layout, plan.focus_column, columns, &col_box, plan.gap);

    /* 左侧列：从焦点列往左逐列减。 */
    for (int i = plan.focus_column - 1; i >= 0; i--) {
        col_box = woodland_layout_calc_scroll_column_box(area, &plan, i);
        arrange_column(layout, i, columns, &col_box, plan.gap);
    }
    /* 右侧列：从焦点列往右逐列加。 */
    for (int i = plan.focus_column + 1; i < columns; i++) {
        col_box = woodland_layout_calc_scroll_column_box(area, &plan, i);
        arrange_column(layout, i, columns, &col_box, plan.gap);
    }

    /* 记下视口偏移，供 get_tree / 后续 arrange 复用。 */
    layout->scroll_offset = plan.scroll_offset;
}

static struct woodland_view *scrolling_neighbor(struct woodland_layout *layout,
                                                struct woodland_view *from,
                                                bool horizontal, bool forward)
{
    if (!from) {
        return NULL;
    }
    struct woodland_layout_member *member = woodland_layout_member_of(layout, from);
    if (!member) {
        return NULL;
    }
    int columns = woodland_layout_max_column(layout);
    if (columns <= 0) {
        return NULL;
    }

    if (horizontal) {
        int target = member->column + (forward ? 1 : -1);
        if (target < 0 || target >= columns) {
            return NULL; /* 到边界不绕回，与工作区切换同语义 */
        }
        size_t n = collect_column(layout, target, NULL, 0);
        if (n == 0) {
            return NULL;
        }
        struct woodland_layout_member **rows = calloc(n, sizeof(*rows));
        if (!rows) {
            return NULL;
        }
        collect_column(layout, target, rows, n);
        struct woodland_view *result = rows[0]->view;
        free(rows);
        return result;
    }

    /* 纵向：同列内上下移动。 */
    size_t n = collect_column(layout, member->column, NULL, 0);
    if (n == 0) {
        return NULL;
    }
    struct woodland_layout_member **rows = calloc(n, sizeof(*rows));
    if (!rows) {
        return NULL;
    }
    collect_column(layout, member->column, rows, n);
    struct woodland_view *result = NULL;
    for (size_t i = 0; i < n; i++) {
        if (rows[i] == member) {
            if (forward) {
                result = i + 1 < n ? rows[i + 1]->view : NULL;
            } else {
                result = i > 0 ? rows[i - 1]->view : NULL;
            }
            break;
        }
    }
    free(rows);
    return result;
}

static bool scrolling_resize_primary(struct woodland_layout *layout, double delta)
{
    double w = woodland_layout_calc_clamp_column_width(layout->column_width + delta);
    if (w == layout->column_width) {
        return false;
    }
    layout->column_width = w;
    layout->revision++;
    return true;
}

const struct woodland_layout_ops woodland_layout_scrolling_ops = {
    .name = "scrolling",
    .mode = WOODLAND_LAYOUT_SCROLLING,
    .arrange = scrolling_arrange,
    .attach = scrolling_attach,
    .detach = NULL,
    .neighbor = scrolling_neighbor,
    .resize_primary = scrolling_resize_primary,
};
