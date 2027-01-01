// SPDX-License-Identifier: GPL-2.0-only
/*
 * 纯几何计算实现，见 include/geometry.h。
 *
 * 不得 include view.h / scene.h / server 相关头：这是 geometry_lib 零依赖的
 * 前提，由 tests/unit/test_geometry.c 的最小链接集守着。
 */
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <wlr/util/box.h>
#include <wlr/util/edges.h>

#include "geometry.h"

const char *woodland_placement_policy_name(enum woodland_placement_policy policy)
{
    switch (policy) {
    case WOODLAND_PLACE_CENTER:
        return "center";
    case WOODLAND_PLACE_CURSOR:
        return "cursor";
    case WOODLAND_PLACE_AUTOPLACE:
        return "autoplace";
    case WOODLAND_PLACE_CASCADE:
    default:
        return "cascade";
    }
}

bool woodland_placement_policy_parse(const char *name, enum woodland_placement_policy *out)
{
    if (!name || !out) {
        return false;
    }
    if (strcmp(name, "cascade") == 0) {
        *out = WOODLAND_PLACE_CASCADE;
    } else if (strcmp(name, "center") == 0) {
        *out = WOODLAND_PLACE_CENTER;
    } else if (strcmp(name, "cursor") == 0) {
        *out = WOODLAND_PLACE_CURSOR;
    } else if (strcmp(name, "autoplace") == 0) {
        *out = WOODLAND_PLACE_AUTOPLACE;
    } else {
        return false;
    }
    return true;
}

void woodland_box_constrain(struct wlr_box *box, const struct wlr_box *area)
{
    if (!box || !area || area->width <= 0 || area->height <= 0) {
        return;
    }
    /* 比工作区还大：贴左上，保证标题栏可抓（右下允许被裁） */
    if (box->width >= area->width) {
        box->x = area->x;
    } else if (box->x + box->width > area->x + area->width) {
        box->x = area->x + area->width - box->width;
    } else if (box->x < area->x) {
        box->x = area->x;
    }
    if (box->height >= area->height) {
        box->y = area->y;
    } else if (box->y + box->height > area->y + area->height) {
        box->y = area->y + area->height - box->height;
    } else if (box->y < area->y) {
        box->y = area->y;
    }
}

void woodland_box_constrain_titlebar(struct wlr_box *box, int titlebar_h,
                                     const struct wlr_box *area)
{
    if (!box || !area || area->width <= 0 || area->height <= 0) {
        return;
    }
    if (titlebar_h < 1) {
        titlebar_h = 1;
    }
    if (box->height > 0 && titlebar_h > box->height) {
        titlebar_h = box->height;
    }

    /* 水平方向：仅当标题栏完全超出工作区左右边界时才拉回 */
    if (box->x + box->width <= area->x) {
        box->x = area->x;
    } else if (box->x >= area->x + area->width) {
        box->x = (box->width <= area->width) ? (area->x + area->width - box->width) : area->x;
    }

    /* 垂直方向：仅当标题栏完全超出工作区上下边界时才拉回 */
    if (box->y + titlebar_h <= area->y) {
        box->y = area->y;
    } else if (box->y >= area->y + area->height) {
        int y = area->y + area->height - titlebar_h;
        box->y = y >= area->y ? y : area->y;
    }
}

void woodland_view_placement(const struct wlr_box *area, int content_w, int content_h,
                             const struct woodland_ssd_margins *margins, int cascade,
                             struct wlr_box *out)
{
    int outer_w = content_w + margins->left + margins->right;
    int outer_h = content_h + margins->top + margins->bottom;
    int avail_x = area->width - outer_w;
    int avail_y = area->height - outer_h;
    int base_x = avail_x > 0 ? avail_x / 2 : 0;
    int base_y = avail_y > 0 ? avail_y / 2 : 0;
    int rem_x = avail_x > base_x ? avail_x - base_x : 0;
    int rem_y = avail_y > base_y ? avail_y - base_y : 0;
    int max_cascade = rem_x < rem_y ? rem_x : rem_y;

    int x, y;
    if (cascade <= max_cascade) {
        x = area->x + base_x + cascade;
        y = area->y + base_y + cascade;
    } else {
        int min_avail = avail_x < avail_y ? avail_x : avail_y;
        int offset = min_avail > 0 ? (cascade - max_cascade) % (min_avail + 1) : 0;
        x = area->x + offset;
        y = area->y + offset;
    }

    struct wlr_box outer = {
        .x = x,
        .y = y,
        .width = outer_w,
        .height = outer_h,
    };
    woodland_box_constrain(&outer, area);

    out->x = outer.x + margins->left;
    out->y = outer.y + margins->top;
    out->width = content_w;
    out->height = content_h;
}

void woodland_placement_center(const struct wlr_box *area, int content_w, int content_h,
                               const struct woodland_ssd_margins *margins, struct wlr_box *out)
{
    woodland_view_placement(area, content_w, content_h, margins, 0, out);
}

void woodland_placement_cursor(const struct wlr_box *area, double cursor_x, double cursor_y,
                               int content_w, int content_h,
                               const struct woodland_ssd_margins *margins, struct wlr_box *out)
{
    int outer_w = content_w + margins->left + margins->right;
    int outer_h = content_h + margins->top + margins->bottom;
    /* 外框左上角贴光标：这是 labwc "cursor" 策略的语义（不是居中于光标） */
    struct wlr_box outer = {
        .x = (int)cursor_x,
        .y = (int)cursor_y,
        .width = outer_w,
        .height = outer_h,
    };
    woodland_box_constrain(&outer, area);

    out->x = outer.x + margins->left;
    out->y = outer.y + margins->top;
    out->width = content_w;
    out->height = content_h;
}

static int overlap_area(const struct wlr_box *a, const struct wlr_box *b)
{
    int x1 = a->x > b->x ? a->x : b->x;
    int y1 = a->y > b->y ? a->y : b->y;
    int x2 = (a->x + a->width) < (b->x + b->width) ? (a->x + a->width) : (b->x + b->width);
    int y2 = (a->y + a->height) < (b->y + b->height) ? (a->y + a->height) : (b->y + b->height);
    if (x2 <= x1 || y2 <= y1) {
        return 0;
    }
    return (x2 - x1) * (y2 - y1);
}

static int total_overlap(const struct wlr_box *cand, const struct wlr_box *obstacles, int n)
{
    int sum = 0;
    for (int i = 0; i < n; i++) {
        sum += overlap_area(cand, &obstacles[i]);
    }
    return sum;
}

void woodland_placement_autoplace(const struct wlr_box *area, int content_w, int content_h,
                                  const struct woodland_ssd_margins *margins,
                                  const struct wlr_box *obstacles, int n_obstacles, int cascade,
                                  struct wlr_box *out)
{
    int outer_w = content_w + margins->left + margins->right;
    int outer_h = content_h + margins->top + margins->bottom;

    /* 候选 c 个：四角 + 层叠位 + 每个障碍的 4 条贴靠位 */
    int cap = 5 + n_obstacles * 4;
    struct wlr_box *cands = calloc((size_t)cap, sizeof(*cands));
    if (!cands) {
        woodland_view_placement(area, content_w, content_h, margins, cascade, out);
        return;
    }

    int n = 0;
    /* 工作区四角 */
    cands[n++] = (struct wlr_box){area->x, area->y, outer_w, outer_h};
    cands[n++] = (struct wlr_box){area->x + area->width - outer_w, area->y, outer_w, outer_h};
    cands[n++] = (struct wlr_box){area->x, area->y + area->height - outer_h, outer_w, outer_h};
    cands[n++] = (struct wlr_box){area->x + area->width - outer_w, area->y + area->height - outer_h,
                                  outer_w, outer_h};
    /* 层叠位 */
    cands[n++] = (struct wlr_box){area->x + cascade, area->y + cascade, outer_w, outer_h};
    /* 每个障碍的右侧/左侧/下方/上方贴靠 */
    for (int i = 0; i < n_obstacles && n + 4 <= cap; i++) {
        const struct wlr_box *o = &obstacles[i];
        cands[n++] = (struct wlr_box){o->x + o->width, o->y, outer_w, outer_h};
        cands[n++] = (struct wlr_box){o->x - outer_w, o->y, outer_w, outer_h};
        cands[n++] = (struct wlr_box){o->x, o->y + o->height, outer_w, outer_h};
        cands[n++] = (struct wlr_box){o->x, o->y - outer_h, outer_w, outer_h};
    }

    struct wlr_box best = cands[0];
    int best_overlap = INT_MAX;
    int best_dist = INT_MAX;
    for (int i = 0; i < n; i++) {
        struct wlr_box cand = cands[i];
        /* 候选必须先落进工作区，越界的贴靠位是无效候选 */
        woodland_box_constrain(&cand, area);
        int ov = total_overlap(&cand, obstacles, n_obstacles);
        /*
         * 重叠相同时取离工作区左上更近的：否则"右上角"这类候选会先命中，
         * 窗口被甩到屏幕另一头，而不是紧挨着已有窗口排开。
         */
        int dx = cand.x - area->x;
        int dy = cand.y - area->y;
        int dist = dx + dy;
        if (ov < best_overlap || (ov == best_overlap && dist < best_dist)) {
            best_overlap = ov;
            best_dist = dist;
            best = cand;
        }
    }
    free(cands);

    out->x = best.x + margins->left;
    out->y = best.y + margins->top;
    out->width = content_w;
    out->height = content_h;
}

uint32_t woodland_snap_cursor_edges(const struct wlr_box *area, double cursor_x, double cursor_y,
                                    int threshold)
{
    if (!area || threshold <= 0 || area->width <= 0 || area->height <= 0) {
        return 0;
    }
    if (cursor_x < area->x - threshold || cursor_x > area->x + area->width + threshold ||
        cursor_y < area->y - threshold || cursor_y > area->y + area->height + threshold) {
        return 0;
    }

    double y1 = cursor_y - area->y;
    double corner_limit = area->height * 0.25;

    /* 左右优先判定（四角是 1/4 屏，中间是半屏） */
    if (cursor_x - area->x <= threshold) {
        if (y1 <= corner_limit) {
            return WLR_EDGE_LEFT | WLR_EDGE_TOP;
        } else if (y1 >= area->height - corner_limit) {
            return WLR_EDGE_LEFT | WLR_EDGE_BOTTOM;
        } else {
            return WLR_EDGE_LEFT;
        }
    } else if ((area->x + area->width) - cursor_x <= threshold) {
        if (y1 <= corner_limit) {
            return WLR_EDGE_RIGHT | WLR_EDGE_TOP;
        } else if (y1 >= area->height - corner_limit) {
            return WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM;
        } else {
            return WLR_EDGE_RIGHT;
        }
    } else if (cursor_y - area->y <= threshold) {
        /* 单贴上边 = 最大化 */
        return WLR_EDGE_TOP;
    }

    return 0;
}

bool woodland_snap_tile_box(const struct wlr_box *area, uint32_t edges, struct wlr_box *out_outer)
{
    if (!area || !out_outer) {
        return false;
    }
    bool left = edges & WLR_EDGE_LEFT;
    bool right = edges & WLR_EDGE_RIGHT;
    bool top = edges & WLR_EDGE_TOP;
    bool bottom = edges & WLR_EDGE_BOTTOM;

    /* 左右同时贴住 → 没有"半屏"语义；上下同时贴住同理，交给最大化处理 */
    if ((left && right) && (top && bottom)) {
        return false;
    }

    struct wlr_box box = *area;
    /* 顺序要紧：左右优先（四角是"半屏 + 半高"），只有单贴上边才是最大化 */
    if (left && !right) {
        box.width = area->width / 2;
        if (top) {
            box.height = area->height / 2;
        } else if (bottom) {
            box.height = area->height / 2;
            box.y = area->y + area->height - box.height;
        }
    } else if (right && !left) {
        box.width = area->width / 2;
        box.x = area->x + area->width - box.width;
        if (top) {
            box.height = area->height / 2;
        } else if (bottom) {
            box.height = area->height / 2;
            box.y = area->y + area->height - box.height;
        }
    } else if (top && bottom) {
        /* 只有纵向两端贴住：纵向铺满，横向保持 */
        box.y = area->y;
        box.height = area->height;
    } else if (top && !bottom) {
        /* 上边：labwc snapToEdge 语义 —— 最大化（占满工作区） */
        box = *area;
    } else {
        return false;
    }

    *out_outer = box;
    return true;
}

void woodland_view_center_on(const struct wlr_box *parent_box, int content_w, int content_h,
                             const struct woodland_ssd_margins *margins, const struct wlr_box *area,
                             struct wlr_box *out)
{
    int outer_w = content_w + margins->left + margins->right;
    int outer_h = content_h + margins->top + margins->bottom;

    int x = parent_box->x + (parent_box->width - outer_w) / 2;
    int y = parent_box->y + (parent_box->height - outer_h) / 2;

    struct wlr_box outer = {x, y, outer_w, outer_h};
    woodland_box_constrain(&outer, area);

    out->x = outer.x + margins->left;
    out->y = outer.y + margins->top;
    out->width = content_w;
    out->height = content_h;
}

int woodland_snap_axis(int desired, int size, int lo, int hi, const int *edges, int n_edges,
                       int threshold)
{
    /* 外框比工作区还大：没有可贴的意义，原样返回 */
    if (size > hi - lo) {
        return desired;
    }

    int best = desired;
    int best_delta = threshold + 1;

    /* 先试工作区两端，再试其它窗口的边（同距离时更偏向前者） */
    for (int i = 0; i < n_edges + 2; i++) {
        if (i > 1) {
            int edge = edges[i - 2];
            int d0 = edge - desired;
            int d1 = d0 - size; /* 我们的末边贴到该边 */
            if (d0 < 0) {
                d0 = -d0;
            }
            if (d1 < 0) {
                d1 = -d1;
            }
            if (d0 <= threshold && d0 < best_delta) {
                best_delta = d0;
                best = edge;
            }
            if (d1 <= threshold && d1 < best_delta) {
                best_delta = d1;
                best = edge - size;
            }
            continue;
        }

        int cand = i == 0 ? lo : hi - size;
        int delta = cand - desired;
        if (delta < 0) {
            delta = -delta;
        }
        if (delta <= threshold && delta < best_delta) {
            best_delta = delta;
            best = cand;
        }
    }

    return best;
}

int woodland_snap_axis_motion(int cur, int desired, int size, int lo, int hi,
                              const int *edges, int n_edges, int threshold)
{
    if (threshold <= 0 || size > hi - lo || cur == desired) {
        return desired;
    }

    bool decreasing = (desired < cur);
    int best = desired;

    if (decreasing) {
        /*
         * 向左 / 向上移动：
         * 1. 屏幕左/顶边界 (lo)：从边界内侧跨向边界外侧 (cur > lo && desired <= lo)
         */
        if (cur > lo && desired <= lo && desired >= lo - threshold) {
            best = lo;
        }

        /*
         * 2. 邻窗边缘阻尼：跨越邻窗边缘时拦截
         */
        for (int i = 0; i < n_edges; i++) {
            int edge = edges[i];
            if (cur > edge && desired <= edge && desired >= edge - threshold) {
                if (best == desired || edge > best) {
                    best = edge;
                }
            }
            int cand = edge - size;
            if (cur > cand && desired <= cand && desired >= cand - threshold) {
                if (best == desired || cand > best) {
                    best = cand;
                }
            }
        }
    } else {
        /*
         * 向右 / 向下移动：
         * 1. 屏幕右/底边界 (hi - size)：从边界内侧跨向边界外侧 (cur < hi - size && desired >= hi - size)
         */
        int r_cand = hi - size;
        if (cur < r_cand && desired >= r_cand && desired <= r_cand + threshold) {
            best = r_cand;
        }

        /*
         * 2. 邻窗边缘阻尼：跨越邻窗边缘时拦截
         */
        for (int i = 0; i < n_edges; i++) {
            int edge = edges[i];
            int cand = edge - size;
            if (cur < cand && desired >= cand && desired <= cand + threshold) {
                if (best == desired || cand < best) {
                    best = cand;
                }
            }
            if (cur < edge && desired >= edge && desired <= edge + threshold) {
                if (best == desired || edge < best) {
                    best = edge;
                }
            }
        }
    }

    return best;
}
