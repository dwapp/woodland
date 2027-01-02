// SPDX-License-Identifier: GPL-2.0-only
/*
 * 不变量检查：把"看起来不对"变成"某条断言失败"。
 *
 * 这些检查是在 PR #8 的评审里逼出来的：那轮有五条意见，其中三条
 * （先清 focused_view 再复位旧焦点、unmap 后 foreign-toplevel 仍是激活态、
 * 副屏窗口按主屏工作区最大化）都不是崩溃，而是**状态之间不自洽**，
 * 只能靠人读数像素或读 wlroots 源码去推。写成断言之后，同样的错误
 * 会直接变成一行 "self-check: x failed (expected .. actual ..)"。
 *
 * 检查全部是只读的：不改状态、不下发 configure、不发焦点事件。
 */
#include "config.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include "scene.h"
#include <wlr/types/wlr_seat.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif

#include "selfcheck.h"
#include "output.h"
#include "show_desktop.h"
#include "util/json.h"
#include "ssd.h"
#include "view.h"
#include "window_switcher.h"
#include "woodland.h"
#include "workspace.h"

/* 链表遍历的硬上限：检测到环时不会把合成器卡死在这里 */
#define SELFCHECK_LIST_LIMIT 4096

/*
 * 自检运行期状态：从 struct woodland_server 收拢到这里（不透明指针）。
 * enabled 由 main 经 woodland_selfcheck_set_enabled() 设置，其余字段本模块私有。
 */
struct woodland_selfcheck_state {
    bool enabled;
    struct wl_event_source *idle;
    const char *reason;
};

static struct woodland_selfcheck_state *selfcheck_ensure(struct woodland_server *server) {
    if (!server) {
        return NULL;
    }
    if (!server->selfcheck) {
        server->selfcheck = calloc(1, sizeof(*server->selfcheck));
    }
    return server->selfcheck;
}

bool woodland_selfcheck_enabled(const struct woodland_server *server) {
    return server && server->selfcheck && server->selfcheck->enabled;
}

void woodland_selfcheck_set_enabled(struct woodland_server *server, bool enabled) {
    struct woodland_selfcheck_state *state = selfcheck_ensure(server);
    if (state) {
        state->enabled = enabled;
    }
}

/* ==================== 小工具 ==================== */

static void set_text(char *dst, size_t len, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    vsnprintf(dst, len, fmt, args);
    va_end(args);
}

/* 视图在 views 链表里？（链表很短，线性找足够，不必维护反查表） */
static bool view_in_list(struct woodland_server *server,
                         const struct woodland_view *view) {
    struct woodland_view *it;
    wl_list_for_each(it, &server->views, link) {
        if (it == view) {
            return true;
        }
    }
    return false;
}

static const char *view_id_str(char *buf, size_t len,
                               const struct woodland_view *view) {
    if (!view) {
        snprintf(buf, len, "none");
    } else {
        snprintf(buf, len, "view#%u", view->id);
    }
    return buf;
}

static int ft_state(const struct woodland_view *view) {
    return view->toplevel_handle ? (int)view->toplevel_handle->state : 0;
}

/* ==================== 各条检查 ==================== */

/*
 * views 链表完整性：手写遍历（wl_list_for_each 遇到环会无限转），
 * 同时要求链表里的视图都带 scene_tree，且 mapped 状态与"在链表里"一致。
 *
 * 这条能抓到的是"摘链表只摘了一半"：unmap 里删了 link 却没清 mapped，
 * 或者反过来，后续所有遍历都会把已卸载的窗口当成活窗口。
 */
static void check_views_list(struct woodland_server *server,
                             struct woodland_check *check) {
    bool ok = true;
    int count = 0;
    int mismatched_mapped = 0;
    int destroying_in_list = 0;
    char actual[WOODLAND_SELFCHECK_TEXT];

    if (!server->views.next) {
        /* 链表没初始化：调用方漏了 wl_list_init(&server->views) */
        check->ok = false;
        set_text(check->expected, sizeof(check->expected),
                 "views list initialised");
        set_text(check->actual, sizeof(check->actual), "views.next is NULL");
        return;
    }

    struct wl_list *pos = server->views.next;
    while (pos && pos != &server->views && count <= SELFCHECK_LIST_LIMIT) {
        struct woodland_view *view = wl_container_of(pos, view, link);
        count++;
        if (!view->mapped) {
            /* 在链表里但 mapped 为假：unmap 的中途状态或漏置标志 */
            mismatched_mapped++;
            ok = false;
        }
        if (view->destroying) {
            destroying_in_list++;
            ok = false;
        }
        if (!view->scene_tree) {
            ok = false;
        }
        pos = pos->next;
    }
    if (pos != &server->views) {
        /* 超过上限还没回到表头：链表有环或被写坏。
         * 后面的检查不再跑（见 collect），这里说清楚免得读者以为漏跑了 */
        set_text(check->actual, sizeof(check->actual),
                 "list did not terminate within %d nodes; "
                 "dependent checks skipped", SELFCHECK_LIST_LIMIT);
        check->ok = false;
        check->fatal = true;
        set_text(check->expected, sizeof(check->expected),
                 "list terminates at sentinel");
        return;
    }

    set_text(actual, sizeof(actual), "%d views, %d mapped=0, %d destroying=1 in list",
             count, mismatched_mapped, destroying_in_list);
    check->ok = ok;
    set_text(check->expected, sizeof(check->expected),
             "all listed views mapped, alive, and with scene_tree");
    set_text(check->actual, sizeof(check->actual), "%s", actual);
}

/*
 * 已映射视图的工作区归属：workspace 非空，且 scene_tree 真的挂在该
 * 工作区的场景树下。
 *
 * 这条防的是"窗口还在旧工作区的树里"——切换工作区时 reparent 漏了，
 * 表现是窗口在当前桌面看不见、在别的桌面看得见，非常难查。
 */
static void check_workspace_membership(struct woodland_server *server,
                                       struct woodland_check *check) {
    int bad = 0;
    unsigned bad_id = 0;
    char what[64] = "ok";

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (!view->mapped) {
            continue;
        }
        if (!view->workspace) {
            bad++;
            bad_id = view->id;
            snprintf(what, sizeof(what), "no workspace");
            continue;
        }
        if (!view->scene_tree) {
            bad++;
            bad_id = view->id;
            snprintf(what, sizeof(what), "no scene_tree");
            continue;
        }
        /*
         * tag 特判窗口的场景树本来就在专用树（或 popup 树）下，不在工作区树下；
         * 它们的归属由 check_special_trees 按 tag_kind 单独校验，这里不重复判。
         */
        if (view->tag_kind != WOODLAND_VIEW_TAG_NONE) {
            continue;
        }
        if (woodland_view_root_node(view)->parent != view->workspace->tree) {
            struct wlr_scene_tree *preview_tree = NULL;
            struct woodland_view *preview =
                woodland_window_switcher_preview_view(server, &preview_tree);
            if (!(preview == view && preview_tree &&
                  woodland_view_root_node(view)->parent == preview_tree)) {
                bad++;
                bad_id = view->id;
                snprintf(what, sizeof(what), "scene_tree not under workspace tree");
            }
        }
    }

    check->ok = (bad == 0);
    set_text(check->expected, sizeof(check->expected),
             "0 mapped views misplaced");
    if (bad == 0) {
        set_text(check->actual, sizeof(check->actual), "0 misplaced");
    } else {
        set_text(check->actual, sizeof(check->actual),
                 "%d misplaced, first view#%u: %s", bad, bad_id, what);
    }
}

/*
 * focused_view 的有效性：在链表里、可聚焦、有 surface 可以收键盘。
 *
 * 另外核对 seat 的键盘 surface：有键盘设备时键盘焦点必须指向同一个视图，
 * 否则就是"标题栏亮着但按键跑到别处"。
 */
static void check_focused_view(struct woodland_server *server,
                               struct woodland_check *check) {
    struct woodland_view *focused = server->focused_view;
    if (!focused) {
        check->ok = true;
        set_text(check->expected, sizeof(check->expected), "no focused view");
        set_text(check->actual, sizeof(check->actual), "no focused view");
        return;
    }

    char id[32];
    view_id_str(id, sizeof(id), focused);

    if (!view_in_list(server, focused)) {
        check->ok = false;
        set_text(check->expected, sizeof(check->expected),
                 "%s present in views list", id);
        set_text(check->actual, sizeof(check->actual),
                 "%s missing from list", id);
        return;
    }
    if (!woodland_view_focusable(focused)) {
        check->ok = false;
        set_text(check->expected, sizeof(check->expected),
                 "%s focusable", id);
        set_text(check->actual, sizeof(check->actual),
                 "%s not focusable (mapped=%d minimized=%d orid=%d same_ws=%d)",
                 id, focused->mapped, woodland_view_is_minimized(focused),
                 focused->override_redirect,
                 woodland_workspace_is_active(focused->workspace));
        return;
    }
    if (!woodland_view_surface(focused)) {
        check->ok = false;
        set_text(check->expected, sizeof(check->expected),
                 "%s has a wlr_surface", id);
        set_text(check->actual, sizeof(check->actual),
                 "%s has no surface", id);
        return;
    }

    /* 键盘实际指向谁：只有 seat 里确实记着一个属于视图的 surface 时才比 */
    if (server->seat) {
        struct wlr_surface *kbd =
            server->seat->keyboard_state.focused_surface;
        if (kbd) {
            struct woodland_view *from_kbd = woodland_view_from_surface(kbd);
            if (from_kbd && from_kbd != focused) {
                char kbd_id[32];
                view_id_str(kbd_id, sizeof(kbd_id), from_kbd);
                check->ok = false;
                set_text(check->expected, sizeof(check->expected),
                         "keyboard surface belongs to %s", id);
                set_text(check->actual, sizeof(check->actual),
                         "keyboard surface belongs to %s", kbd_id);
                return;
            }
        }
    }

    check->ok = true;
    set_text(check->expected, sizeof(check->expected), "%s focusable", id);
    set_text(check->actual, sizeof(check->actual), "%s ok", id);
}

/*
 * 激活态唯一：至多一个视图 activated，且必须是 focused_view。
 *
 * 这正是 PR #8 评审第 4 条的形状：unmap 里只清 focused_view 不复位旧视图，
 * 有键盘时靠反查还能补救，无键盘（headless）时没人负责变暗，
 * 结果两扇窗口的标题栏同时是激活色。断言写成"恰好一个且等于焦点"。
 */
static void check_activated_unique(struct woodland_server *server,
                                   struct woodland_check *check) {
    int activated = 0;
    unsigned activated_id = 0;
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->activated) {
            activated++;
            activated_id = view->id;
        }
    }

    if (activated == 0) {
        check->ok = (server->focused_view == NULL);
        set_text(check->expected, sizeof(check->expected),
                 "0 activated views matches no focus");
        if (check->ok) {
            set_text(check->actual, sizeof(check->actual), "0 activated, no focus");
        } else {
            char id[32];
            view_id_str(id, sizeof(id), server->focused_view);
            set_text(check->actual, sizeof(check->actual),
                     "0 activated but %s is focused", id);
        }
        return;
    }

    if (activated > 1) {
        check->ok = false;
        set_text(check->expected, sizeof(check->expected),
                 "at most 1 activated view");
        set_text(check->actual, sizeof(check->actual),
                 "%d activated views", activated);
        return;
    }

    check->ok = (server->focused_view && server->focused_view->id == activated_id
                 && server->focused_view->activated);
    set_text(check->expected, sizeof(check->expected),
             "the activated view is the focused view");
    if (check->ok) {
        set_text(check->actual, sizeof(check->actual), "view#%u both", activated_id);
    } else {
        char id[32];
        view_id_str(id, sizeof(id), server->focused_view);
        set_text(check->actual, sizeof(check->actual),
                 "view#%u activated but focus is %s", activated_id, id);
    }
}

/* SSD 标题栏颜色与激活态一致（三态同步里最容易漏的一处） */
static void check_ssd_active(struct woodland_server *server,
                             struct woodland_check *check) {
    int bad = 0;
    unsigned bad_id = 0;
    bool bad_ssd = false;
    bool bad_view = false;

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (!view->ssd) {
            continue;
        }
        bool ssd_active = woodland_ssd_is_active(view);
        if (ssd_active != view->activated) {
            bad++;
            bad_id = view->id;
            bad_ssd = ssd_active;
            bad_view = view->activated;
        }
    }

    check->ok = (bad == 0);
    set_text(check->expected, sizeof(check->expected),
             "SSD active colour equals view activated state");
    if (bad == 0) {
        set_text(check->actual, sizeof(check->actual), "0 mismatched SSDs");
    } else {
        set_text(check->actual, sizeof(check->actual),
                 "%d mismatched, first view#%u: ssd=%d activated=%d",
                 bad, bad_id, (int)bad_ssd, (int)bad_view);
    }
}

/* foreign-toplevel 的激活位（任务栏/切换器看到的那一份） */
static void check_ft_activated(struct woodland_server *server,
                               struct woodland_check *check) {
    int bad = 0;
    unsigned bad_id = 0;

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (!view->toplevel_handle) {
            continue;
        }
        bool ft = (ft_state(view)
                   & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_ACTIVATED) != 0;
        if (ft != view->activated) {
            bad++;
            bad_id = view->id;
        }
    }

    check->ok = (bad == 0);
    set_text(check->expected, sizeof(check->expected),
             "foreign-toplevel ACTIVE bit equals activated state");
    if (bad == 0) {
        set_text(check->actual, sizeof(check->actual), "0 mismatched handles");
    } else {
        set_text(check->actual, sizeof(check->actual),
                 "%d mismatched, first view#%u", bad, bad_id);
    }
}

/*
 * xdg configure 的 activated 位。
 *
 * 用 scheduled 而不是 current：set_activated 只写 scheduled，
 * current 要等客户端 ack，检查它必然在 ack 之前假警报。
 */
static void check_xdg_activated(struct woodland_server *server,
                                struct woodland_check *check) {
    int bad = 0;
    unsigned bad_id = 0;

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->type != WOODLAND_VIEW_XDG || !view->xdg_toplevel) {
            continue;
        }
        if (view->xdg_toplevel->scheduled.activated != view->activated) {
            bad++;
            bad_id = view->id;
        }
    }

    check->ok = (bad == 0);
    set_text(check->expected, sizeof(check->expected),
             "xdg scheduled.activated equals activated state");
    if (bad == 0) {
        set_text(check->actual, sizeof(check->actual), "0 mismatched toplevels");
    } else {
        set_text(check->actual, sizeof(check->actual),
                 "%d mismatched, first view#%u", bad, bad_id);
    }
}

/*
 * SSD 缓存的几何 == 当前内容尺寸。
 *
 * ssd_update() 只在 commit / 状态变化时跑；少调一次的表现是标题栏宽度
 * 停在旧尺寸（窗口拉宽后按钮浮在中间），肉眼看得出来但不好定位。
 */
static void check_ssd_geometry(struct woodland_server *server,
                               struct woodland_check *check) {
    int bad = 0;
    unsigned bad_id = 0;
    int ssd_w = 0, ssd_h = 0, content_w = 0, content_h = 0;

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (!view->ssd || !woodland_view_surface(view)) {
            continue;
        }
        int w = 0, h = 0;
        if (!woodland_ssd_content_size(view, &w, &h)) {
            continue;
        }
        struct wlr_box content;
        woodland_view_content_box(view, &content);
        if (w != content.width || h != content.height) {
            bad++;
            bad_id = view->id;
            ssd_w = w;
            ssd_h = h;
            content_w = content.width;
            content_h = content.height;
        }
    }

    check->ok = (bad == 0);
    set_text(check->expected, sizeof(check->expected),
             "SSD cached size equals content size");
    if (bad == 0) {
        set_text(check->actual, sizeof(check->actual), "0 mismatched SSDs");
    } else {
        set_text(check->actual, sizeof(check->actual),
                 "%d mismatched, first view#%u: ssd=%dx%d content=%dx%d",
                 bad, bad_id, ssd_w, ssd_h, content_w, content_h);
    }
}

/*
 * 壁纸节点是否真在最底层。
 *
 * 壁纸树在初始化时 lower_to_bottom()，但图层树也是一路 lower_to_bottom()
 * 建的（src/output/output.c），每来一个新输出就把壁纸顶到 layer-shell 的
 * background 之上——表现是"壁纸没了"，而截图里只看得出"桌面上有个底色"，
 * 极难反推。所以把"壁纸是 scene 根的第一个子节点"写成断言。
 */
static void check_wallpaper_z_order(struct woodland_server *server,
                                    struct woodland_check *check) {
    struct wlr_scene_tree *tree = server->wallpaper_tree;
    if (!tree) {
        /* 没建协议层（单元测试里很常见）不算失败 */
        check->ok = true;
        set_text(check->expected, sizeof(check->expected),
                 "wallpaper tree is the bottom-most scene child");
        set_text(check->actual, sizeof(check->actual), "no wallpaper tree");
        return;
    }

    struct wl_list *first = server->scene->tree.children.next;
    struct wlr_scene_node *bottom =
        first ? wl_container_of(first, bottom, link) : NULL;

    check->ok = (bottom == &tree->node);
    set_text(check->expected, sizeof(check->expected),
             "wallpaper tree is the bottom-most scene child");
    set_text(check->actual, sizeof(check->actual), "bottom child is %s",
             bottom == &tree->node ? "the wallpaper tree" : "something else");
}

/*
 * tag 特判窗口的场景树归属与 z 序不变量。
 *
 * 三条都是"看不见 / 盖错东西"的直接成因：
 *   1. tag_kind 与 scene_tree->node.parent 不一致 —— reparent 失败或回滚漏了，
 *      表现为 privileged_overlay 窗口被工作区的普通窗口盖住；
 *   2. popup_tree 之上必须紧接着 snap_mask / privileged_overlay 两棵树，
 *      且后两者相对顺序固定 —— 任何人新建一棵挂在 scene 根上的树并 raise
 *      （session_lock 就干过）都会打破它，表现为锁屏时输入法候选窗被吃掉；
 *   3. 归类为 tag 的窗口不得可聚焦 —— 它们是"装饰性"覆盖层，抢焦点会让
 *      DDE 的 dock 预览、截图遮罩把真实应用的键盘焦点夺走。
 */
static void check_special_trees(struct woodland_server *server,
                                struct woodland_check *check) {
    check->ok = true;

    /*
     * 完整不变量是一条链（自下而上）：
     *   每个输出的 layer_tree[0..3] < popup_tree < snap_mask_tree < privileged_overlay_tree
     *
     * 只查"snap 与 priv 相邻"漏掉真实事故：新建输出时 layer_tree 被插到根末尾、
     * popup 被抬到 overlay 之上，专用树就被压到新 layer_tree 之下
     * （output.c 建树后必须重新收敛，修复在那边）。
     *
     * 这里直接按 scene 根的子链表顺序断言，而不是靠"谁记得调用过 raise"的标志：
     * 标志只能证明"有人跑过收敛"，证明不了结果；只有链表顺序才是渲染真正看到的。
     *
     * 但不能把"专用树必须是根的最后一项"写成硬断言：session-lock、窗口菜单、
     * 切换器、多任务视图、拖拽图标、输入法候选框都是合法地压在专用树之上的
     * 临时树。所以断言的是"专用树在下、临时树在上"，只对 layer tree 与 popup
     * 这两类**常驻**节点要求必须低于专用树。
     */
    if (server->scene && server->snap_mask_tree) {
        struct wlr_scene_node *snap = &server->snap_mask_tree->node;
        struct wlr_scene_node *node;
        bool above_snap = false;
        /* 自底向上遍历：一旦越过 snap，之后出现的常驻节点都是违规 */
        wl_list_for_each(node, &server->scene->tree.children, link) {
            if (node == snap) {
                above_snap = true;
                continue;
            }
            if (!above_snap) {
                continue;
            }
            bool must_be_below =
                (server->popup_tree && node == &server->popup_tree->node) ||
                (server->xwayland_unmanaged_tree &&
                 node == &server->xwayland_unmanaged_tree->node);
            struct woodland_output *output;
            wl_list_for_each(output, &server->outputs, link) {
                for (int i = 0; i < 4; i++) {
                    if (output->layer_tree[i] && node == &output->layer_tree[i]->node) {
                        must_be_below = true;
                    }
                }
            }
            if (must_be_below) {
                check->ok = false;
                set_text(check->actual, sizeof(check->actual),
                         "popup, unmanaged tree, or a layer tree sits above "
                         "snap_mask/privileged_overlay "
                         "(output hotplug raised layer trees above the special trees)");
                return;
            }
        }
    }
    if (server->scene && server->xwayland_unmanaged_tree) {
        struct wlr_scene_node *unmanaged = &server->xwayland_unmanaged_tree->node;
        struct wlr_scene_node *node;
        bool seen_unmanaged = false;
        bool seen_overlay = false;
        bool seen_popup = false;
        wl_list_for_each(node, &server->scene->tree.children, link) {
            if (node == unmanaged) {
                if (seen_overlay) {
                    check->ok = false;
                    set_text(check->actual, sizeof(check->actual),
                             "xwayland_unmanaged_tree sits above an overlay layer tree");
                    return;
                }
                if (seen_popup) {
                    check->ok = false;
                    set_text(check->actual, sizeof(check->actual),
                             "xwayland_unmanaged_tree sits above popup_tree");
                    return;
                }
                seen_unmanaged = true;
                continue;
            }
            if (server->popup_tree && node == &server->popup_tree->node) {
                seen_popup = true;
                continue;
            }
            struct woodland_output *output;
            wl_list_for_each(output, &server->outputs, link) {
                if (output->layer_tree[3] && node == &output->layer_tree[3]->node) {
                    seen_overlay = true;
                }
                if (!seen_unmanaged) {
                    continue;
                }
                for (int i = 0; i < 3; i++) {
                    if (output->layer_tree[i] && node == &output->layer_tree[i]->node) {
                        check->ok = false;
                        set_text(check->actual, sizeof(check->actual),
                                 "a background/bottom/top layer tree sits above "
                                 "xwayland_unmanaged_tree");
                        return;
                    }
                }
            }
        }
    }
    if (server->snap_mask_tree) {
        struct wl_list *snap = &server->snap_mask_tree->node.link;
        if (server->popup_tree && snap->prev != &server->popup_tree->node.link) {
            check->ok = false;
            set_text(check->actual, sizeof(check->actual),
                     "popup tree and snap_mask tree are not adjacent");
            return;
        }
        if (server->privileged_overlay_tree &&
            snap->next != &server->privileged_overlay_tree->node.link) {
            check->ok = false;
            set_text(check->actual, sizeof(check->actual),
                     "snap_mask and privileged_overlay trees are not adjacent");
            return;
        }
    }

    /* 每棵专用树的父节点必须是 scene 根，且归类的 view 必须挂在自己那棵树上 */
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->tag_kind == WOODLAND_VIEW_TAG_NONE || !view->scene_tree) {
            continue;
        }
        struct wlr_scene_tree *expect = NULL;
        switch (view->tag_kind) {
        case WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY:
            expect = server->privileged_overlay_tree;
            break;
        case WOODLAND_VIEW_TAG_SNAP_MASK:
            expect = server->snap_mask_tree;
            break;
        case WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL:
            expect = server->popup_tree;
            break;
        default:
            break;
        }
        if (expect && woodland_view_root_node(view)->parent != expect) {
            /* 未 mapped 的窗口还没被 reparent，不算违规 */
            if (view->mapped) {
                char buf[64];
                check->ok = false;
                set_text(check->actual, sizeof(check->actual),
                         "%s is not in its special tree",
                         view_id_str(buf, sizeof(buf), view));
                return;
            }
        }
        if (view->mapped && woodland_view_focusable(view)) {
            char buf[64];
            check->ok = false;
            set_text(check->actual, sizeof(check->actual),
                     "%s is tagged but still focusable",
                     view_id_str(buf, sizeof(buf), view));
            return;
        }
    }

    set_text(check->expected, sizeof(check->expected),
             "tagged views stay in their special tree and cannot focus");
    set_text(check->actual, sizeof(check->actual), "all special trees consistent");
}

/*
 * 拖拽图标树的不变量。
 *
 * 三条都是"画了但看不见 / 掉错窗口"的直接成因：图标树忘了 enable（拖起来
 * 什么都没有）、忘了置顶（被 panel 盖住，labwc #1936）、drag 已经结束但树
 * 还亮着（拖拽残影）。
 *
 * 只在 start / destroy 之后跑，**不在拖拽过程中跑**：那时图标坐标每帧都在
 * 变，拿它做断言只会制造假警报。
 */
static void check_dnd_icon(struct woodland_server *server,
                           struct woodland_check *check) {
    const struct woodland_dnd *dnd = &server->dnd;
    check->ok = true;
    set_text(check->expected, sizeof(check->expected),
             "icon tree enabled iff dragging, top-most and populated while dragging");

    if (!dnd->icons) {
        /* 没 init 拖拽（单元测试里伪造的 server 很常见）不算失败 */
        set_text(check->actual, sizeof(check->actual), "no drag icon tree");
        return;
    }

    if (!dnd->drag) {
        if (dnd->icons->node.enabled) {
            check->ok = false;
            set_text(check->actual, sizeof(check->actual),
                     "idle but icon tree is still enabled");
        } else {
            set_text(check->actual, sizeof(check->actual), "idle, icon tree disabled");
        }
        return;
    }

    if (!dnd->icons->node.enabled) {
        check->ok = false;
        set_text(check->actual, sizeof(check->actual),
                 "dragging but icon tree is disabled (invisible icon)");
        return;
    }

    struct wl_list *last = server->scene->tree.children.prev;
    struct wlr_scene_node *top = last ? wl_container_of(last, top, link) : NULL;
    if (top != &dnd->icons->node) {
        check->ok = false;
        set_text(check->actual, sizeof(check->actual),
                 "dragging but icon tree is not the top-most scene child");
        return;
    }

    /* 有图标必须有节点：节点由我们建，不存在"客户端给了图标我们没建"的合法态 */
    if (dnd->drag->icon && !dnd->icon.tree) {
        check->ok = false;
        set_text(check->actual, sizeof(check->actual),
                 "drag has an icon surface but no icon node");
        return;
    }
    set_text(check->actual, sizeof(check->actual), "dragging, icon %s, top-most",
             dnd->drag->icon ? "present" : "absent");
}

/*
 * 切换器快照一致性。
 *
 * 面板开着时快照是"按下 Alt 那一刻的 z 序"，里面每一项都必须还在
 * server->views 里、且仍然满足 woodland_view_restorable()（= focusable
 * 放过"最小化"那一条；最小化的候选是合法的，提交时会被恢复）。
 * 这条专抓 view_unmapped 监听的漏挂/漏摘：快照里留着已卸载的窗口，面板画的
 * 是陈旧行；留着已 free 的窗口，渲染时读 view->title 就是 UAF——两者从面板
 * 外观上都看不出来（最多是"少一行/多一行"），只有拿链表对照才说得清。
 *
 * 先查链表成员（纯指针比较，不解引用），再查 restorable（会读 workspace 等
 * 字段）——顺序反过来，如果那个 view 已经 free 了就是先崩在解引用上。
 */
static void check_switcher(struct woodland_server *server,
                           struct woodland_check *check) {
    check->ok = true;
    set_text(check->expected, sizeof(check->expected),
             "inactive => empty snapshot; active => every candidate still in views "
             "and still restorable (focusable, or minimized but restorable)");

    if (!server->window_switcher) {
        /* 没 init 切换器（伪造 server 的单测）不算失败 */
        set_text(check->actual, sizeof(check->actual), "no switcher");
        return;
    }

    struct woodland_view *views[WOODLAND_SWITCHER_MAX_ITEMS];
    int selected = -1;
    int n = woodland_window_switcher_snapshot(server, views,
                                              WOODLAND_SWITCHER_MAX_ITEMS, &selected);
    if (!woodland_window_switcher_is_active(server)) {
        struct woodland_view *preview = woodland_window_switcher_preview_view(server, NULL);
        if (n != 0 || selected != -1 || preview != NULL) {
            check->ok = false;
            set_text(check->actual, sizeof(check->actual),
                     "inactive but snapshot holds %d candidate(s), preview=%p", n,
                     (const void *)preview);
        } else {
            set_text(check->actual, sizeof(check->actual), "inactive, snapshot empty");
        }
        return;
    }

    if (n <= 0) {
        check->ok = false;
        set_text(check->actual, sizeof(check->actual), "active with an empty snapshot");
        return;
    }
    if (selected < 0 || selected >= n) {
        check->ok = false;
        set_text(check->actual, sizeof(check->actual),
                 "highlight out of range (index=%d, count=%d)", selected, n);
        return;
    }
    for (int i = 0; i < n; i++) {
        if (!view_in_list(server, views[i])) {
            check->ok = false;
            set_text(check->actual, sizeof(check->actual),
                     "candidate %d (%p) is not in server->views", i,
                     (const void *)views[i]);
            return;
        }
        if (!woodland_view_restorable(views[i])) {
            check->ok = false;
            set_text(check->actual, sizeof(check->actual),
                     "candidate %d (view#%u) is no longer a valid target "
                     "(mapped=%d minimized=%d orid=%d same_ws=%d)",
                     i, (unsigned)views[i]->id, views[i]->mapped,
                     woodland_view_is_minimized(views[i]),
                     views[i]->override_redirect,
                     woodland_workspace_is_active(views[i]->workspace));
            return;
        }
    }
    set_text(check->actual, sizeof(check->actual),
             "active, %d candidate(s), index %d, all in views and restorable", n, selected);
}

/*
 * 显示桌面状态一致性：
 *   1. 非激活态时，不应残留 show_desktop_hidden 标记或 restore_focus_id；
 *   2. 激活态时，至少有一个带标记的视图，且每个带标记视图都已映射、最小化
 *      并位于当前工作区。
 */
static void check_show_desktop(struct woodland_server *server,
                               struct woodland_check *check) {
    check->ok = true;
    set_text(check->expected, sizeof(check->expected),
             "inactive => clean flags/focus; active => >=1 hidden view (mapped, minimized, active ws)");

    if (!server->show_desktop) {
        set_text(check->actual, sizeof(check->actual), "no show_desktop");
        return;
    }

    int flagged = 0;
    int bad = 0;
    unsigned bad_id = 0;
    char what[64] = "ok";
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        if (!view->show_desktop_hidden) {
            continue;
        }
        flagged++;
        if (!view->mapped || !woodland_view_is_minimized(view) ||
            !woodland_workspace_is_active(view->workspace)) {
            if (bad == 0) {
                bad_id = view->id;
                snprintf(what, sizeof(what), "mapped=%d min=%d same_ws=%d",
                         view->mapped, woodland_view_is_minimized(view),
                         woodland_workspace_is_active(view->workspace));
            }
            bad++;
        }
    }

    bool active = woodland_show_desktop_is_active(server);
    uint32_t restore_focus = woodland_show_desktop_restore_focus_id(server);
    if (!active) {
        if (flagged > 0 || restore_focus != 0) {
            check->ok = false;
            set_text(check->actual, sizeof(check->actual),
                     "inactive but flagged=%d restore_focus=%u", flagged, restore_focus);
        } else {
            set_text(check->actual, sizeof(check->actual), "inactive, clean");
        }
        return;
    }

    if (flagged == 0) {
        check->ok = false;
        set_text(check->actual, sizeof(check->actual), "active with 0 hidden views");
        return;
    }
    if (bad > 0) {
        check->ok = false;
        set_text(check->actual, sizeof(check->actual),
                 "%d invalid hidden view(s), first view#%u: %s", bad, bad_id, what);
        return;
    }
    set_text(check->actual, sizeof(check->actual),
             "active, %d hidden view(s), restore_focus=%u", flagged, restore_focus);
}

/*
 * 呈现状态不变量：
 *   1. mode 必须落在合法枚举内；restore_mode 只允许 NORMAL/MAXIMIZED 且仅在
 *      FULLSCREEN 期间非零；fullscreen_output 只允许在 FULLSCREEN 期间非 NULL
 *      （退出全屏后必须清零，否则会带着过期记忆）；
 *   2. 已映射且处于 MAXIMIZED / FULLSCREEN 的视图必须有有效 restore_geometry；
 *   3. 后端协议状态（XDG scheduled / XWayland _NET_WM_STATE）与 presentation 一致；
 *   4. foreign-toplevel 的 max/fullscreen/minimized 位与 presentation 一致；
 *   5. 场景树节点启用状态与 !minimized 一致（跳过切换器正在预览的临时托管视图）。
 *
 * 第 3 条对 XDG 读的是 `scheduled.*`，它成立的前提是**只有本仓写这两个字段**：
 * wlroots 的 xdg_toplevel.set_maximized / unset_maximized 只改 `requested.*` 并
 * emit 事件，不碰 `scheduled.*`；`scheduled.*` 仅由 wlr_xdg_toplevel_configure()
 * 与 wlr_xdg_toplevel_set_maximized/set_fullscreen() 写。本仓只用后两者。
 * 一旦有人改用 wlr_xdg_toplevel_configure()（例如为了同时下发 tiled/bounds），
 * 这条断言会退化成「最后一次 configure 的值 vs presentation」的伪红，
 * 届时必须改成读 `current.*` 或换成别的判据。
 */
static void check_presentation_state(struct woodland_server *server,
                                     struct woodland_check *check) {
    int bad = 0;
    unsigned bad_id = 0;
    char what[96] = "ok";
    struct woodland_view *preview = woodland_window_switcher_preview_view(server, NULL);

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        enum woodland_view_mode mode = view->presentation.mode;
        if (mode != WOODLAND_VIEW_MODE_NORMAL &&
            mode != WOODLAND_VIEW_MODE_MAXIMIZED &&
            mode != WOODLAND_VIEW_MODE_FULLSCREEN) {
            if (bad == 0) {
                bad_id = view->id;
                snprintf(what, sizeof(what), "invalid mode=%d", (int)mode);
            }
            bad++;
            continue;
        }
        enum woodland_view_mode restore_mode = view->presentation.restore_mode;
        bool restore_ok = (mode == WOODLAND_VIEW_MODE_FULLSCREEN)
                              ? (restore_mode == WOODLAND_VIEW_MODE_NORMAL ||
                                 restore_mode == WOODLAND_VIEW_MODE_MAXIMIZED)
                              : (restore_mode == WOODLAND_VIEW_MODE_NORMAL);
        if (!restore_ok) {
            if (bad == 0) {
                bad_id = view->id;
                snprintf(what, sizeof(what), "invalid restore_mode=%d for mode=%s",
                         (int)restore_mode, woodland_view_mode_name(mode));
            }
            bad++;
            continue;
        }
        if (mode != WOODLAND_VIEW_MODE_FULLSCREEN &&
            view->presentation.fullscreen_output != NULL) {
            if (bad == 0) {
                bad_id = view->id;
                snprintf(what, sizeof(what), "stale fullscreen_output for mode=%s",
                         woodland_view_mode_name(mode));
            }
            bad++;
            continue;
        }
        if (view->mapped && mode != WOODLAND_VIEW_MODE_NORMAL &&
            !view->presentation.restore_geometry_valid) {
            if (bad == 0) {
                bad_id = view->id;
                snprintf(what, sizeof(what), "mode=%s without restore_geometry",
                         woodland_view_mode_name(mode));
            }
            bad++;
            continue;
        }
        bool is_max = woodland_view_is_maximized(view);
        bool is_full = woodland_view_is_fullscreen(view);
        bool is_min = woodland_view_is_minimized(view);

        if (view->type == WOODLAND_VIEW_XDG && view->xdg_toplevel) {
            bool sched_max = view->xdg_toplevel->scheduled.maximized;
            bool sched_full = view->xdg_toplevel->scheduled.fullscreen;
            if (sched_max != is_max || sched_full != is_full) {
                if (bad == 0) {
                    bad_id = view->id;
                    snprintf(what, sizeof(what),
                             "xdg mismatch (max=%d/%d full=%d/%d)",
                             sched_max, is_max, sched_full, is_full);
                }
                bad++;
                continue;
            }
        }
#if WOODLAND_HAVE_XWAYLAND
        else if (view->type == WOODLAND_VIEW_XWAYLAND && view->xwayland_surface) {
            struct wlr_xwayland_surface *xs = view->xwayland_surface;
            if (xs->maximized_horz != is_max || xs->maximized_vert != is_max ||
                xs->fullscreen != is_full || xs->minimized != is_min) {
                if (bad == 0) {
                    bad_id = view->id;
                    snprintf(what, sizeof(what),
                             "xwl mismatch (max=%d,%d/%d full=%d/%d min=%d/%d)",
                             xs->maximized_horz, xs->maximized_vert, is_max,
                             xs->fullscreen, is_full, xs->minimized, is_min);
                }
                bad++;
                continue;
            }
        }
#endif

        if (view->toplevel_handle) {
            int st = ft_state(view);
            bool ft_max = (st & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MAXIMIZED) != 0;
            bool ft_full = (st & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_FULLSCREEN) != 0;
            bool ft_min = (st & WLR_FOREIGN_TOPLEVEL_HANDLE_V1_STATE_MINIMIZED) != 0;
            if (ft_max != is_max || ft_full != is_full || ft_min != is_min) {
                if (bad == 0) {
                    bad_id = view->id;
                    snprintf(what, sizeof(what),
                             "ft mismatch (max=%d/%d full=%d/%d min=%d/%d)",
                             ft_max, is_max, ft_full, is_full, ft_min, is_min);
                }
                bad++;
                continue;
            }
        }

        if (view->scene_tree && view != preview) {
            bool enabled = woodland_view_root_node(view)->enabled;
            if (enabled != !is_min) {
                if (bad == 0) {
                    bad_id = view->id;
                    snprintf(what, sizeof(what),
                             "scene visibility mismatch (enabled=%d min=%d)",
                             enabled, is_min);
                }
                bad++;
                continue;
            }
        }
    }

    check->ok = (bad == 0);
    set_text(check->expected, sizeof(check->expected),
             "presentation mode/restore_mode, restore_geometry, protocol, ft, and scene visibility synced");
    if (bad == 0) {
        set_text(check->actual, sizeof(check->actual), "0 presentation mismatches");
    } else {
        set_text(check->actual, sizeof(check->actual),
                 "%d mismatched, first view#%u: %s", bad, bad_id, what);
    }
}

/*
 * 放置与交互状态不变量：
 *   1. MAXIMIZED / FULLSCREEN 与 snapped_edges 互斥；
 *   2. WLR_EDGE_TOP 上边贴边归为 MAXIMIZED，不允许单独留在 snapped_edges；
 *   3. 启用 dde_shell 时 always_on_top 与 role == ALWAYS_ON_TOP 严格一致。
 */
static void check_placement_state(struct woodland_server *server,
                                  struct woodland_check *check) {
    int bad = 0;
    unsigned bad_id = 0;
    char what[96] = "ok";

    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link) {
        enum woodland_view_mode mode = view->presentation.mode;
        if (mode != WOODLAND_VIEW_MODE_NORMAL && view->snapped_edges != 0) {
            if (bad == 0) {
                bad_id = view->id;
                snprintf(what, sizeof(what), "mode=%s with snapped_edges=%u",
                         woodland_view_mode_name(mode), view->snapped_edges);
            }
            bad++;
            continue;
        }
        if (view->snapped_edges == WLR_EDGE_TOP) {
            if (bad == 0) {
                bad_id = view->id;
                snprintf(what, sizeof(what), "snapped_edges=top must be MAXIMIZED");
            }
            bad++;
            continue;
        }
        if (view->dde_shell.active) {
            bool role_aot = (view->dde_shell.role == WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP);
            if (view->always_on_top != role_aot) {
                if (bad == 0) {
                    bad_id = view->id;
                    snprintf(what, sizeof(what),
                             "always_on_top=%d disagrees with dde_role=%u",
                             view->always_on_top ? 1 : 0, (unsigned)view->dde_shell.role);
                }
                bad++;
                continue;
            }
        }
    }

    check->ok = (bad == 0);
    set_text(check->expected, sizeof(check->expected),
             "snap exclusive of max/fullscreen, no snapped=top, always_on_top matches dde_role");
    if (bad == 0) {
        set_text(check->actual, sizeof(check->actual), "0 placement mismatches");
    } else {
        set_text(check->actual, sizeof(check->actual),
                 "%d mismatched, first view#%u: %s", bad, bad_id, what);
    }
}

/* ==================== 汇总 ==================== */

int woodland_selfcheck_collect(struct woodland_server *server,
                               struct woodland_check *out, int max) {
    if (!server || !out || max <= 0) {
        return 0;
    }
    memset(out, 0, sizeof(*out) * (size_t)max);

    /* 顺序有意义：先看链表本身可用，后面的遍历才有意义 */
    static const struct {
        const char *name;
        void (*run)(struct woodland_server *, struct woodland_check *);
    } checks[] = {
        {"views_list_intact", check_views_list},
        {"mapped_in_workspace", check_workspace_membership},
        {"focused_view_valid", check_focused_view},
        {"activated_unique", check_activated_unique},
        {"ssd_active_matches", check_ssd_active},
        {"ft_activated_matches", check_ft_activated},
        {"xdg_activated_matches", check_xdg_activated},
        {"ssd_geometry_matches", check_ssd_geometry},
        {"presentation_state_valid", check_presentation_state},
        {"placement_state_valid", check_placement_state},
        {"wallpaper_below_layers", check_wallpaper_z_order},
        {"special_trees_consistent", check_special_trees},
        {"dnd_icon", check_dnd_icon},
        {"switcher_snapshot", check_switcher},
        {"show_desktop_state", check_show_desktop},
    };

    int count = 0;
    int n = (int)(sizeof(checks) / sizeof(checks[0]));
    for (int i = 0; i < n && count < max; i++) {
        struct woodland_check *check = &out[count++];
        check->name = checks[i].name;
        check->ok = true;
        checks[i].run(server, check);
        if (check->fatal) {
            /* 链表不闭合时立刻收手：后面的检查全靠 wl_list_for_each
             * 无界遍历，遇上环就是死循环。 */
            break;
        }
    }
    return count;
}

/* JSON 字符串里 name/expected/actual 都可能是空串，用 "" 而不是 null */
static void append_text(struct woodland_json_obj *obj, const char *key,
                        const char *value) {
    woodland_json_obj_str(obj, key, value && value[0] ? value : "-");
}

int woodland_selfcheck_run(struct woodland_server *server,
                           struct woodland_json *out) {
    struct woodland_check checks[WOODLAND_SELFCHECK_MAX];
    int n = woodland_selfcheck_collect(server, checks, WOODLAND_SELFCHECK_MAX);
    int failures = 0;
    for (int i = 0; i < n; i++) {
        if (!checks[i].ok) {
            failures++;
        }
    }

    /* first=false：调用方已经手写了 {"cmd":"self_check" 前缀 */
    struct woodland_json_obj obj = {.json = out, .first = false};
    woodland_json_obj_bool(&obj, "ok", failures == 0);
    woodland_json_obj_int(&obj, "failures", failures);

    woodland_json_obj_key(&obj, "checks");
    struct woodland_json_arr arr;
    woodland_json_arr_open(&arr, out);
    for (int i = 0; i < n; i++) {
        woodland_json_arr_sep(&arr);
        struct woodland_json_obj check;
        woodland_json_obj_open(&check, out);
        woodland_json_obj_str(&check, "name", checks[i].name);
        woodland_json_obj_bool(&check, "ok", checks[i].ok);
        if (!checks[i].ok) {
            append_text(&check, "expected", checks[i].expected);
            append_text(&check, "actual", checks[i].actual);
        }
        woodland_json_obj_close(&check);
    }
    woodland_json_arr_close(&arr);
    return failures;
}

/* ==================== 调度 ==================== */

static void selfcheck_idle(void *data) {
    struct woodland_server *server = data;
    struct woodland_selfcheck_state *state = server ? server->selfcheck : NULL;
    if (!state) {
        return;
    }
    /* idle 源在回调返回后自动销毁，指针必须在这里清掉，
     * 否则下次 schedule 会误以为还有一个待跑的检查 */
    state->idle = NULL;

    struct woodland_check checks[WOODLAND_SELFCHECK_MAX];
    int n = woodland_selfcheck_collect(server, checks, WOODLAND_SELFCHECK_MAX);
    for (int i = 0; i < n; i++) {
        if (checks[i].ok) {
            continue;
        }
        wlr_log(WLR_ERROR, "self-check %s failed after %s: expected %s, got %s",
                checks[i].name,
                state->reason ? state->reason : "?",
                checks[i].expected, checks[i].actual);
    }
}

void woodland_selfcheck_schedule(struct woodland_server *server,
                                 const char *reason) {
    if (!server || !server->selfcheck || !server->selfcheck->enabled ||
        server->selfcheck->idle) {
        return;
    }
    if (!server->event_loop) {
        return;
    }
    struct woodland_selfcheck_state *state = server->selfcheck;
    state->reason = reason;
    state->idle = wl_event_loop_add_idle(server->event_loop, selfcheck_idle, server);
}

void woodland_selfcheck_init(struct woodland_server *server) {
    if (!server) {
        return;
    }
    struct woodland_selfcheck_state *state = selfcheck_ensure(server);
    if (!state) {
        return;
    }
    state->idle = NULL;
    state->reason = NULL;
}

void woodland_selfcheck_finish(struct woodland_server *server) {
    if (!server || !server->selfcheck) {
        return;
    }
    struct woodland_selfcheck_state *state = server->selfcheck;
    if (state->idle) {
        wl_event_source_remove(state->idle);
        state->idle = NULL;
    }
    free(state);
    server->selfcheck = NULL;
}
