// SPDX-License-Identifier: GPL-2.0-only
/*
 * 布局通用层：模式解析、实例生命周期、成员表维护、排布入口。
 *
 * 各布局的几何算法在各自的 translation unit 里（layout_stacking.c /
 * layout_master.c / layout_scrolling.c / layout_monocle.c），这里只做三件事：
 *
 *   1. 把"哪些窗口参与平铺"收口成一个判定（view_wants_tiling）；
 *   2. 维护成员表，并保证增删都让 revision 自增（调用方据此判断要不要重排）；
 *   3. 提供 arrange 的统一入口——先重建成员表，再按输出可用区交给 ops。
 *
 * 布局只写几何，从不碰场景树层级、焦点与工作区切换：那些是 shell / workspace
 * 的职责，布局越过这条线就会和贴边、全屏、拖动互相打架。
 */
#include "config.h"

#include <stdlib.h>
#include <string.h>

#include <wlr/util/log.h>

#include "layout.h"
#include "layout_internal.h"
#include "output.h"
#include "placement.h"
#include "view.h"
#include "woodland.h"
#include "workspace.h"

/* ==================== 模式与名称 ==================== */

const char *woodland_layout_mode_name(enum woodland_layout_mode mode)
{
    switch (mode) {
    case WOODLAND_LAYOUT_MASTER:
        return "master";
    case WOODLAND_LAYOUT_SCROLLING:
        return "scrolling";
    case WOODLAND_LAYOUT_MONOCLE:
        return "monocle";
    case WOODLAND_LAYOUT_STACKING:
    default:
        return "stacking";
    }
}

bool woodland_layout_mode_parse(const char *name, enum woodland_layout_mode *out)
{
    if (!name || !out) {
        return false;
    }
    if (strcmp(name, "stacking") == 0) {
        *out = WOODLAND_LAYOUT_STACKING;
    } else if (strcmp(name, "master") == 0) {
        *out = WOODLAND_LAYOUT_MASTER;
    } else if (strcmp(name, "scrolling") == 0) {
        *out = WOODLAND_LAYOUT_SCROLLING;
    } else if (strcmp(name, "monocle") == 0) {
        *out = WOODLAND_LAYOUT_MONOCLE;
    } else {
        return false;
    }
    return true;
}

const struct woodland_layout_ops *woodland_layout_ops_for(enum woodland_layout_mode mode)
{
    switch (mode) {
    case WOODLAND_LAYOUT_MASTER:
        return &woodland_layout_master_ops;
    case WOODLAND_LAYOUT_SCROLLING:
        return &woodland_layout_scrolling_ops;
    case WOODLAND_LAYOUT_MONOCLE:
        return &woodland_layout_monocle_ops;
    case WOODLAND_LAYOUT_STACKING:
    default:
        return &woodland_layout_stacking_ops;
    }
}

/* ==================== 实例生命周期 ==================== */

/* 定义在"排布"段，set_mode 切回 stacking 时也要用 */
static void layout_sync_decorations(struct woodland_layout *layout);

void woodland_layout_init(struct woodland_layout *layout, struct woodland_workspace *workspace)
{
    if (!layout) {
        return;
    }
    memset(layout, 0, sizeof(*layout));
    layout->workspace = workspace;
    layout->ops = &woodland_layout_stacking_ops;
    wl_list_init(&layout->members);
    layout->master_fraction = 0.5;
    layout->master_count = 1;
    layout->column_width = 0.5;
    layout->scroll_offset = 0.0;
    layout->scroll_to_focus = true;
    layout->revision = 1;
}

void woodland_layout_finish(struct woodland_layout *layout)
{
    if (!layout) {
        return;
    }
    struct woodland_layout_member *member, *tmp;
    wl_list_for_each_safe(member, tmp, &layout->members, link) {
        wl_list_remove(&member->link);
        free(member);
    }
    wl_list_init(&layout->members);
    layout->ops = &woodland_layout_stacking_ops;
}

void woodland_layout_set_mode(struct woodland_layout *layout, enum woodland_layout_mode mode)
{
    if (!layout || mode >= WOODLAND_LAYOUT_MODE_COUNT) {
        return;
    }
    const struct woodland_layout_ops *ops = woodland_layout_ops_for(mode);
    if (layout->ops == ops) {
        return;
    }
    /*
     * 成员表原样带过去：切到平铺布局时用户已经在 stacking 里摆好的窗口会
     * 立刻被重排，这正是"换布局"的语义；反过来切回 stacking 时成员表被清空
     * （stacking 不管几何），窗口停在切换前的那一刻位置——不会跳回屏幕外，
     * 因为离开平铺布局前它们本来就在可用区内。
     */
    layout->ops = ops;
    layout->revision++;
    if (mode == WOODLAND_LAYOUT_STACKING) {
        struct woodland_layout_member *member, *tmp;
        wl_list_for_each_safe(member, tmp, &layout->members, link) {
            woodland_view_set_constrained(member->view, 0);
            wl_list_remove(&member->link);
            free(member);
        }
        wl_list_init(&layout->members);
        /* stacking 下要撤掉 tiled 状态，否则客户端以为还被平铺着。 */
        struct woodland_view *view;
        struct woodland_server *server = layout->workspace ? layout->workspace->server : NULL;
        if (server && server->views.next) {
            wl_list_for_each(view, &server->views, link) {
                if (view->workspace == layout->workspace) {
                    woodland_view_set_tiled(view, 0);
                    if (view->snapped_edges == 0) {
                        woodland_view_set_constrained(view, 0);
                    }
                }
            }
        }
        /* 成员表空了：这些窗口不再被平铺，SSD 与装饰模式要按策略位恢复。 */
        layout_sync_decorations(layout);
        return;
    }
    /* 新布局也要初始化保留下来的成员（例如 master → scrolling 分配列号）。 */
    if (ops->attach) {
        struct woodland_layout_member *member;
        wl_list_for_each(member, &layout->members, link) {
            ops->attach(layout, member);
        }
    }
    woodland_layout_arrange(layout);
}

enum woodland_layout_mode woodland_layout_mode(const struct woodland_layout *layout)
{
    return layout && layout->ops ? layout->ops->mode : WOODLAND_LAYOUT_STACKING;
}

/* ==================== 成员管理 ==================== */

/*
 * "这个窗口该不该进成员表"的唯一判定。
 *
 * require_mapped=true 是运行期口径（成员表只装已 map 的窗口）；false 是协商
 * 口径（initial commit 时窗口还没 map，但装饰模式必须提前定下来）。两者的
 * 排除规则必须逐条相同，否则会出现"协商时以为是平铺、map 后其实不是"，
 * 表现为客户端白撤一次 CSD 标题栏。
 *
 * ignore_policy=true 表示"只看规则之外的事实"：判据不读 view->policy.floating。
 * 规则引擎求值时用它算 floating 条件的取值——否则"规则里写了 floating"会通过
 * 这个函数反过来影响"当前是不是 floating"，形成自指（详见
 * docs/window-rules.md §4.3.1）。用参数而不是复制一份 view，是因为
 * struct woodland_view 里全是 wl_listener 钩子，整份拷贝既浪费又容易误用。
 */
static bool layout_view_wants_tiling(const struct woodland_view *view,
                                     const struct woodland_workspace *workspace,
                                     bool require_mapped, bool ignore_policy)
{
    if (!view || !workspace) {
        return false;
    }
    /* initial commit 还没选工作区，允许调用方给出唯一的目标工作区做预判；
     * 一旦已有归属，就不能跨工作区猜平铺。 */
    if (view->workspace && view->workspace != workspace) {
        return false;
    }
    if (view->destroying || !view->scene_tree) {
        return false;
    }
    if (require_mapped && !view->mapped) {
        return false;
    }
    /*
     * 这些状态各自有专门的几何归属：全屏/最大化由 view_state 投影到输出，
     * 贴边由 snap 逻辑管，最小化根本不显示，transient 要跟着父窗口居中，
     * override-redirect 连装饰和焦点都没有。布局跟它们抢几何只会互相覆盖。
     */
    if (view->presentation.mode != WOODLAND_VIEW_MODE_NORMAL) {
        return false;
    }
    if (view->presentation.minimized || view->snapped_edges != 0) {
        return false;
    }
    if (view->parent != NULL || view->override_redirect) {
        return false;
    }
    /*
     * 窗口规则声明"这个窗口应该浮动"：永不进成员表。
     *
     * 这里判 TRI_TRUE 而**不是** !UNSET：TRI_FALSE（规则强制平铺）不在这里
     * 处理——它需要 arrange 后主动 add，属于后续阶段。读 policy 而不是重跑
     * 匹配，是为了避免"floating 条件 ↔ floating 效果"自指
     * （见 docs/window-rules.md §4.3.1）。
     */
    if (view->policy.floating == WOODLAND_TRI_TRUE && !ignore_policy) {
        return false;
    }
    /*
     * tag 特判窗口（贴边遮罩 / 输入法候选面板 / 特权覆盖层）由客户端自己
     * 决定几何，布局不该跟它们抢。它们在 map 时被搬进专用场景树，本来也
     * 不属于任何工作区成员表，这里显式写出来是为了让"为什么没进成员表"
     * 在代码里可读。
     */
    if (view->tag_kind != WOODLAND_VIEW_TAG_NONE) {
        return false;
    }
    /* stacking 不排几何，成员表恒空——让"要不要平铺"在所有模式下只有一个答案。 */
    const struct woodland_layout *layout = &workspace->layout;
    if (!layout->ops || layout->ops->mode == WOODLAND_LAYOUT_STACKING) {
        return false;
    }
    return true;
}

bool woodland_layout_view_wants_tiling(const struct woodland_view *view,
                                       const struct woodland_workspace *workspace)
{
    return layout_view_wants_tiling(view, workspace, true, false);
}

bool woodland_layout_view_would_tile(const struct woodland_view *view,
                                     const struct woodland_workspace *workspace)
{
    return layout_view_wants_tiling(view, workspace, false, false);
}

bool woodland_layout_view_wants_tiling_ignoring_policy(
    const struct woodland_view *view, const struct woodland_workspace *workspace)
{
    return layout_view_wants_tiling(view, workspace, true, true);
}

bool woodland_layout_view_is_tiled(const struct woodland_view *view)
{
    if (!view || !view->workspace) {
        return false;
    }
    return woodland_layout_member_of(&view->workspace->layout, view) != NULL;
}

struct woodland_layout_member *woodland_layout_member_of(struct woodland_layout *layout,
                                                         const struct woodland_view *view)
{
    if (!layout || !view || !layout->members.next) {
        return NULL;
    }
    struct woodland_layout_member *member;
    wl_list_for_each(member, &layout->members, link) {
        if (member->view == view) {
            return member;
        }
    }
    return NULL;
}

void woodland_layout_add(struct woodland_layout *layout, struct woodland_view *view)
{
    if (!layout || !view) {
        return;
    }
    if (woodland_layout_member_of(layout, view)) {
        return;
    }
    struct woodland_layout_member *member = calloc(1, sizeof(*member));
    if (!member) {
        return;
    }
    member->view = view;
    /*
     * 0 表示"还没被调过比例"：布局在 arrange 里按"已有权重的平均值"给它补一个
     * （mango 的 scroller_normalize_stack_weights 口径）。给恒定 1.0 的话，往
     * 一个调过比例的区/列里加窗口会把别人的比例冲掉。
     */
    member->weight = 0.0;
    member->column = -1; /* 由布局在 attach 里分配 */
    wl_list_insert(layout->members.prev, &member->link);
    layout->revision++;
    if (layout->ops && layout->ops->attach) {
        layout->ops->attach(layout, member);
    }
}

void woodland_layout_remove(struct woodland_layout *layout, struct woodland_view *view)
{
    if (!layout || !view) {
        return;
    }
    struct woodland_layout_member *member = woodland_layout_member_of(layout, view);
    if (!member) {
        return;
    }
    if (layout->ops && layout->ops->detach) {
        layout->ops->detach(layout, member);
    }
    woodland_view_set_tiled(view, 0);
    woodland_view_set_constrained(view, 0);
    wl_list_remove(&member->link);
    free(member);
    layout->revision++;
}

void woodland_layout_sync_members(struct woodland_layout *layout)
{
    if (!layout || !layout->workspace) {
        return;
    }
    struct woodland_workspace *workspace = layout->workspace;
    struct woodland_server *server = workspace->server;
    if (!server || !server->views.next) {
        return;
    }

    /* 先摘掉不再想平铺的（状态变了、换了工作区、已经销毁）。 */
    struct woodland_layout_member *member, *tmp;
    wl_list_for_each_safe(member, tmp, &layout->members, link) {
        if (!woodland_layout_view_wants_tiling(member->view, workspace)) {
            if (layout->ops && layout->ops->detach) {
                layout->ops->detach(layout, member);
            }
            /* 客户端必须同步退出 tiled 状态，否则最大化/最小化/迁出布局后
             * 仍会按平铺约束自己的尺寸。 */
            woodland_view_set_tiled(member->view, 0);
            woodland_view_set_constrained(member->view, 0);
            wl_list_remove(&member->link);
            free(member);
            layout->revision++;
        }
    }

    /* 再按 z 序补进新窗口：链表顺序即 z 序，新成员总落在已有成员之后。 */
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (!woodland_layout_view_wants_tiling(view, workspace)) {
            continue;
        }
        if (woodland_layout_member_of(layout, view)) {
            continue;
        }
        struct woodland_layout_member *added = calloc(1, sizeof(*added));
        if (!added) {
            continue;
        }
        added->view = view;
        added->weight = 0.0; /* 见 woodland_layout_add 的权重口径说明 */
        added->column = -1;
        wl_list_insert(layout->members.prev, &added->link);
        layout->revision++;
        if (layout->ops && layout->ops->attach) {
            layout->ops->attach(layout, added);
        }
    }
}

/* ==================== 排布 ==================== */

/*
 * 成员表变了之后，把工作区里每个窗口的装饰状态对齐到新成员表。
 *
 * 平铺成员不画 SSD（margins 为 0），离开成员表的窗口要按策略位把 SSD 建回来。
 * 放在 arrange **之前**同步：外框到内容框的换算读的是 margins，先把边距改对，
 * 再算几何，否则第一次 arrange 会按旧标题栏高度算小一圈、下一帧才对。
 */
static void layout_sync_decorations(struct woodland_layout *layout)
{
    struct woodland_workspace *workspace = layout->workspace;
    struct woodland_server *server = workspace ? workspace->server : NULL;
    if (!server || !server->views.next) {
        return;
    }
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->workspace == workspace) {
            woodland_view_sync_layout_decoration(view);
        }
    }
}

bool woodland_layout_work_area(struct woodland_layout *layout, struct wlr_box *out)
{
    if (!layout || !layout->workspace || !out) {
        return false;
    }
    struct woodland_workspace_group *group = layout->workspace->group;
    if (!group || !group->output || group->output->destroying) {
        return false;
    }
    if (!group->output->wlr_output || !group->output->wlr_output->enabled) {
        return false;
    }
    woodland_output_workarea(group->output, out);
    return out->width > 0 && out->height > 0;
}

void woodland_layout_arrange(struct woodland_layout *layout)
{
    if (!layout || !layout->ops || !layout->ops->arrange) {
        return;
    }
    /* stacking 的 arrange 什么都不做，但成员表仍要重建——它恒空。 */
    woodland_layout_sync_members(layout);
    layout_sync_decorations(layout);
    if (layout->ops->mode == WOODLAND_LAYOUT_STACKING) {
        layout->ops->arrange(layout, NULL);
        return;
    }
    struct wlr_box area;
    if (!woodland_layout_work_area(layout, &area)) {
        /* 输出还没就绪 / 被禁用：不给看不见的工作区算几何。 */
        return;
    }
    layout->ops->arrange(layout, &area);
}

struct woodland_view *woodland_layout_neighbor(struct woodland_layout *layout,
                                               struct woodland_view *from,
                                               bool horizontal, bool forward)
{
    if (!layout || !layout->ops || !layout->ops->neighbor || !from) {
        return NULL;
    }
    return layout->ops->neighbor(layout, from, horizontal, forward);
}

/* ==================== 按工作区的便捷入口 ==================== */

void woodland_workspace_layout_arrange(struct woodland_workspace *workspace)
{
    if (!workspace) {
        return;
    }
    woodland_layout_arrange(&workspace->layout);
}

void woodland_workspace_layout_add(struct woodland_workspace *workspace,
                                   struct woodland_view *view)
{
    if (!workspace || !view) {
        return;
    }
    if (!woodland_layout_view_wants_tiling(view, workspace)) {
        return;
    }
    woodland_layout_add(&workspace->layout, view);
}

void woodland_workspace_layout_remove(struct woodland_workspace *workspace,
                                      struct woodland_view *view)
{
    if (!workspace || !view) {
        return;
    }
    woodland_layout_remove(&workspace->layout, view);
}

void woodland_workspace_layout_set_mode(struct woodland_workspace *workspace,
                                        enum woodland_layout_mode mode)
{
    if (!workspace) {
        return;
    }
    woodland_layout_set_mode(&workspace->layout, mode);
}
