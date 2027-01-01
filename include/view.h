// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_VIEW_H
#define WOODLAND_VIEW_H

#include <stdbool.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_foreign_toplevel_management_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <xkbcommon/xkbcommon.h>

/* 位置管理与焦点管理的接口都按 struct woodland_view 定义，
 * 统一从这里带出去，调用方只需要 include "view.h"。 */
#include "view_anim.h" /* struct woodland_view_anim（按值内嵌） */
#include "effect.h" /* struct woodland_effect_state（按值内嵌） */
#include "focus.h"
#include "icon.h" /* struct woodland_view_icon（按值内嵌） */
#include "placement.h"
#include "ssd.h" /* struct woodland_ssd_overrides（按值内嵌，必须完整定义） */
#include "view_state.h"
#include "window_rules.h" /* struct woodland_view_policy（按值内嵌） */

struct woodland_server;
struct woodland_output;
struct woodland_workspace;
struct woodland_ssd;
struct woodland_ssd_margins;
struct wlr_surface;
struct wlr_output;
struct wlr_scene;
struct wlr_scene_surface;
struct wlr_xwayland_surface;
struct wlr_ext_foreign_toplevel_handle_v1;
struct wlr_ext_image_capture_source_v1;

/** 交互式光标模式（tinywl 语义：移动/缩放/穿越）。 */
enum woodland_cursor_mode {
    WOODLAND_CURSOR_PASSTHROUGH,
    WOODLAND_CURSOR_MOVE,
    WOODLAND_CURSOR_RESIZE,
};

/** 视图后端：Wayland 原生（xdg-shell）或 X11（Xwayland）。 */
enum woodland_view_type {
    WOODLAND_VIEW_XDG = 0,
    WOODLAND_VIEW_XWAYLAND,
};

/** 客户端撕裂提示（wp_tearing_control_v1 presentation_hint）。 */
enum woodland_tearing_hint {
    WOODLAND_TEARING_VSYNC = 0,
    WOODLAND_TEARING_ASYNC = 1,
};

/*
 * 视图堆叠层级：NORMAL < ALWAYS_ON_TOP < OVERLAY < SNAP_MASK < PRIVILEGED_OVERLAY。
 *
 * 后两级由 xdg-toplevel-tag 决定（见 docs/layer-scope-and-tag-special-cases.md），
 * 数值故意大于 OVERLAY，这样所有既有"层级比较"（view_raise_node 的压盖判定、
 * wine 的跨层退化判定、selfcheck）自动把 tag 窗口当作更高层，不需要各自加分支。
 */
enum woodland_view_layer {
    WOODLAND_VIEW_LAYER_NORMAL = 0,
    WOODLAND_VIEW_LAYER_ALWAYS_ON_TOP = 1,
    WOODLAND_VIEW_LAYER_OVERLAY = 2,
    WOODLAND_VIEW_LAYER_SNAP_MASK = 3,
    WOODLAND_VIEW_LAYER_PRIVILEGED_OVERLAY = 4,
};

/*
 * xdg-toplevel-tag 的语义分类。字符串是客户端自报的，分类是唯一把它变成
 * 行为的地方：tag 本身只存不用。
 *
 * 优先级链（与 treeland 一致）：PRIVILEGED_OVERLAY → IM_CANDIDATE_PANEL → SNAP_MASK。
 * 客户端理论上只会设一个 tag，但分类函数仍按这条链取第一个命中，避免
 * 未来多 tag 协议出现时行为不确定。
 */
enum woodland_view_tag_kind {
    WOODLAND_VIEW_TAG_NONE = 0,
    WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY,
    WOODLAND_VIEW_TAG_SNAP_MASK,
    WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL,
};

enum woodland_dde_shell_role {
    WOODLAND_DDE_SHELL_ROLE_NORMAL = 0,
    WOODLAND_DDE_SHELL_ROLE_OVERLAY = 1,
    WOODLAND_DDE_SHELL_ROLE_ALWAYS_ON_TOP = 2,
};

enum woodland_dde_shell_skip_flag {
    WOODLAND_DDE_SHELL_SKIP_FLAG_SWITCHER = 0x1,
    WOODLAND_DDE_SHELL_SKIP_FLAG_DOCK_PREVIEW = 0x2,
    WOODLAND_DDE_SHELL_SKIP_FLAG_MULTITASK_VIEW = 0x4,
};

/** treeland-dde-shell-unstable-v2 状态（由 dde_shell.c 维护，shell.c 与 placement.c 读取）。 */
struct woodland_dde_shell_state {
    bool active;
    enum woodland_dde_shell_role role;
    bool has_position_hint;
    int32_t position_x;
    int32_t position_y;
    bool has_cursor_placement_hint;
    int32_t cursor_x_offset;
    int32_t cursor_y_offset;
    uint32_t skip_flags;
    bool accept_keyboard_focus;
    void (*role_notify)(struct woodland_view *view, void *user_data);
    void *user_data;
};

struct woodland_view {
    struct wl_list link; // woodland_server.views
    struct woodland_server *server;
    /*
     * 稳定标识（进程内自增）。调试接口里用它指代窗口：指针每次运行都变，
     * 没法写进断言脚本，而 id 单调递增、可读、也能在日志里对上。
     */
    uint32_t id;
    enum woodland_view_type type;
    struct wlr_xdg_toplevel *xdg_toplevel;         // type == XDG 时有效
    struct wlr_xwayland_surface *xwayland_surface; // type == XWAYLAND 时有效
    /* X11 视图的 surface 节点：associate 时建、dissociate 时清（xdg 由 shell 自带） */
    struct wlr_scene_surface *scene_surface;
    bool override_redirect; // X11 覆盖重定向窗口：无装饰、不聚焦、不进窗口列表
    bool focused_before_map; // X11 焦点在 map 之前到达时置位，map 时补偿
    /*
     * root_tree：窗口在场景里的“整体节点”（层级、重挂、启用、销毁都对它做），
     * 只承载几何动画的渲染偏移；scene_tree 挂在它下面，node.x/y 永远是逻辑位置
     * （见 docs/animation.md §4.2）。静止时 root_tree 偏移为 0。
     */
    struct wlr_scene_tree *root_tree;
    struct wlr_scene_tree *scene_tree;
    struct woodland_view *parent; // 父视图（transient 对话框）
    struct wl_list popups;        // 直接子 popup（struct woodland_popup.link，shell.c 维护）

    /* ---- 1. Lifecycle State（由 shell.c 统一维护）---- */
    bool mapped;
    bool placed;     // 是否已做过首次放置（remap 不再重摆）
    bool destroying; // 正在销毁：阻止信号回调重入 map/focus/状态写入

    /* ---- 2. Presentation State（由 view_state.c 统一维护与投影）---- */
    struct woodland_view_presentation presentation;
    /*
     * 这个窗口是被"显示桌面"藏起来的（presentation.minimized 只是结果）。
     *
     * 有了它，还原时只拉起自己藏的那些，用户先前手动最小化的窗口不受影响。
     * 窗口被用户/客户端单独恢复时由 woodland_view_set_minimized() 清掉。
     */
    bool show_desktop_hidden;

    /* ---- 3. Focus State（由 view_state.c 统一写入与投影）---- */
    bool attention;
    /*
     * 我们下发给客户端/装饰的激活态。
     *
     * 单独记一份而不是每次去问后端：X11 的 wlr_xwayland_surface 根本没有
     * activated 字段，而"三态同步"（客户端 activated、SSD 颜色、
     * foreign-toplevel 位）需要一个共同的真值，不变量检查也靠它。
     */
    bool activated;

    /* ---- 4. Placement & Snap State（工作区 / 置顶层 / 贴边）---- */
    struct woodland_workspace *workspace; // 归属工作区（map 前可由 move_to_workspace 预设）
    bool always_on_top;
    char *title;
    char *app_id;
    struct woodland_view_icon icon;
    /*
     * xdg-toplevel-tag 的原始 tag 字符串（客户端自报）。只用于 wctl 显示与
     * 规则匹配；行为一律走下面的 tag_kind。
     */
    char *tag;
    /* tag 的语义分类（PRIVILEGED_OVERLAY / SNAP_MASK / IM_CANDIDATE_PANEL） */
    enum woodland_view_tag_kind tag_kind;
    /*
     * 规则引擎算出的策略快照。零值 = 没有任何规则命中 = 全部走默认。
     *
     * 它存在的唯一理由：让 wants_tiling() / view_wants_ssd() / place_initial()
     * 这类"到处被问"的判据有一个稳定、可解释、可 wctl 导出的输入，而不是让
     * 它们各自重跑一遍匹配。求值只在 first_map 与配置 reload 发生，代价可忽略。
     * 写入归 src/shell/rule_apply.c，其它模块只读。
     */
    struct woodland_view_policy policy;
    struct woodland_ssd *ssd;                    // 服务端装饰（默认 SSD，见设计）
    /*
     * treeland-decoration-unstable-v1 的每窗口覆盖（圆角/阴影/边框/标题栏）。
     * 全零 = 客户端没接管，SSD 一律用配置默认；写入与生命周期归
     * src/protocol/decoration.c，读的人是 ssd.c 与 ipc/commands.c。
     */
    struct woodland_ssd_overrides ssd_overrides;
    /*
     * ext-background-effect 的已提交状态（blur region）与圆角/模糊的渲染
     * 结果。写入归 protocol/background_effect.c，读的人是 effect.c 与
     * ipc/commands.c；和 ssd_overrides 一样存在 view 上，因为客户端在 map
     * 之前就会设区域，而 scenefx 节点到 map 之后才有。
     */
    struct woodland_effect_state effect;
    /* 窗口动画状态（opacity tween）；静止时 running=false，零成本 */
    struct woodland_view_anim anim;
    struct woodland_dde_shell_state dde_shell;
    bool deco_csd;                               // 客户端请求 CSD（map 后不建 SSD）
    bool deco_registered;                        // 是否已注册 zxdg_decoration listener
    bool deco_pending_reset;                     // zxdg_decoration 销毁后等待下次 commit 退回 CSD
    struct wlr_xdg_toplevel_decoration_v1 *deco; // zxdg decoration 对象
    struct wl_listener deco_destroy;             // zxdg_decoration 销毁监听器
    struct wl_listener deco_request_mode;        // zxdg_decoration 模式请求监听器
    enum woodland_tearing_hint tearing_hint;
    /*
     * 贴边铺满（snap to edge）：
     *   snapped_edges       当前已提交的贴边状态（WLR_EDGE_* 位掩码，0 = 未贴边），
     *                       仅由 view_state.c 的 woodland_view_set_snap()/clear_snap() 写入
     *   pending_snap_edges  拖动中"松手就会贴"的临时交互意图，由 interactive.c 管理
     *   snap_saved_geometry 贴边前的外框（已提交状态），拖出时按它恢复尺寸
     */
    uint32_t snapped_edges;
    uint32_t pending_snap_edges;
    struct wlr_box snap_saved_geometry;
    /*
     * 进入平铺布局前的浮动几何记忆（参考 umbriel FloatingGeometry）：
     *   pos_frac_x/y         外框左上角相对工作区可用区的归一化比例（支持跨分辨率/换输出还原）
     *   content_width/height 记住的内容尺寸（> 0 时配合新 SSD 边距还原外框）
     *   has_pos              是否记下了浮动位置（平铺内新建的窗口为 false）
     *   has_size             是否记下了浮动/自然内容尺寸
     *
     * 平铺布局之间互切（master ↔ scrolling ↔ monocle）不覆盖已有快照；
     * 与 presentation.restore_geometry（最大化/全屏）相互独立。
     */
    struct {
        double pos_frac_x;
        double pos_frac_y;
        int content_width;
        int content_height;
        struct wlr_box pending_tiled_box;
        bool has_pos;
        bool has_size;
        bool pending_restore;
    } layout_float_restore;
    /* 所属输出位掩码（labwc 同款差量闸门，只有跨屏才触发 view_changed 与 enter/leave） */
    uint64_t outputs;
    bool outputs_initialized;
    /* 已下发给客户端的 xdg_toplevel.configure_bounds 缓存，避免重复 schedule_configure */
    int32_t bounds_w;
    int32_t bounds_h;
    bool bounds_configured;
    /* 上次 commit 时已同步过输出归属的 xdg 几何，避免稳态帧重复计算输出交集 */
    struct wlr_box last_committed_geometry;
    struct wlr_foreign_toplevel_handle_v1 *toplevel_handle;
    /* ext-foreign-toplevel-list-v1 的句柄（截图/任务栏客户端用） */
    struct wlr_ext_foreign_toplevel_handle_v1 *ext_toplevel_handle;
    struct wl_listener ext_handle_destroy;
    /* 按窗口取源时惰性创建的独立捕获场景与捕获源，只挂窗口客户端 surface，
     * 与主 server->scene 隔离（避免录到上层遮挡窗口、壁纸或因最小化/切工作区禁用断帧）。 */
    struct wl_list capture_link; /* server->capture_views（独立于 mapped 状态） */
    struct wlr_scene *capture_scene;
    struct wlr_scene_tree *capture_tree;
    struct wl_listener capture_tree_destroy;
    struct wlr_scene_surface *capture_surface;
    struct wl_listener capture_surface_destroy;
    struct wl_listener capture_surface_commit;
    struct wlr_ext_image_capture_source_v1 *capture_source;
    struct wl_listener capture_source_destroy;
    /* 当前正在录制本窗口的 ext-image-copy-capture 会话数（>0 时豁免 xdg_toplevel.suspended） */
    uint32_t active_capture_count;
    struct wl_listener map;
    struct wl_listener unmap;
    struct wl_listener pre_unmap; /* xdg：先于 wlroots 关掉内容节点，给关闭淡出拍快照 */
    struct wl_listener commit;
    struct wl_listener destroy;
    struct wl_listener request_move;
    struct wl_listener request_resize;
    struct wl_listener request_maximize;
    struct wl_listener request_fullscreen;
    struct wl_listener request_minimize;
    struct wl_listener request_show_window_menu;
    struct wl_listener set_title;
    struct wl_listener set_app_id;
    struct wl_listener set_parent;
    struct wl_listener ft_request_activate;
    struct wl_listener ft_request_maximize;
    struct wl_listener ft_request_fullscreen;
    struct wl_listener ft_request_minimize;
    struct wl_listener ft_request_close;
    /* Xwayland 独有事件（type == XWAYLAND 时才接线） */
    struct wl_listener associate;
    struct wl_listener dissociate;
    struct wl_listener map_request; // xsurface->events.map_request
    struct wl_listener request_configure;
    struct wl_listener request_activate;
    struct wl_listener request_close;
    struct wl_listener set_class;
    struct wl_listener set_role; /* WM_WINDOW_ROLE，晚到属性，见 xwl_set_role */
    struct wl_listener set_geometry;
    struct wl_listener set_override_redirect;
    struct wl_listener set_window_type;
    struct wl_listener request_skip_taskbar;
    struct wl_listener set_decorations;
    struct wl_listener focus_in;
    struct wl_listener grab_focus;
    /* Xwayland 缩放切换期间暂存旧 buffer 的保持逻辑尺寸，避免新 buffer 到达前按新 scale 闪缩 */
    bool xwl_scale_pending;
    int xwl_scale_old_x_w;
    int xwl_scale_old_x_h;
    int xwl_scale_hold_dst_w;
    int xwl_scale_hold_dst_h;
};

/* ==================== 双后端访问器 ==================== */

/*
 * 下面几个函数把「xdg toplevel 还是 xwayland surface」的差异收在一处，
 * shell/ssd/seat/layer 都只走这些接口，不再直接摸 view->xdg_toplevel。
 */

/** 视图当前的 wlr_surface（未 associate / 已销毁时为 NULL）。 */
struct wlr_surface *woodland_view_surface(const struct woodland_view *view);

/** 内容矩形（相对 scene_tree 原点）。xdg 取 base->geometry，X11 取窗口尺寸、原点 0,0。 */
void woodland_view_content_box(const struct woodland_view *view, struct wlr_box *box);

/** 请求客户端调整内容尺寸（xdg set_size / X11 configure）。 */
void woodland_view_request_size(struct woodland_view *view, int width, int height);

/** 设置激活态（xdg set_activated / X11 _NET_WM_STATE + 输入焦点）。 */
void woodland_view_set_activated(struct woodland_view *view, bool activated);

/** 请求客户端关闭窗口（标题栏关闭按钮）。 */
void woodland_view_close(struct woodland_view *view);

/** 由 wlr_surface 反查视图（可能是 xdg toplevel 或 xwayland surface）。 */
struct woodland_view *woodland_view_from_surface(struct wlr_surface *surface);

/* ==================== 视图生命周期（两个后端共用） ==================== */

/** 窗口 map：归入工作区、建 SSD、首次放置、聚焦。 */
void woodland_view_map(struct woodland_view *view);

/** 窗口 unmap：清指针状态、销毁 SSD、摘出 views 链表。 */
void woodland_view_unmap(struct woodland_view *view);

/** 释放视图（各后端先摘掉自己的 listener 再调这里）。 */
void woodland_view_destroy(struct woodland_view *view);

/** 标记视图已完成首次摆位（map 前由提示或首次落位写入，remap 不再重摆）。 */
void woodland_view_mark_placed(struct woodland_view *view);

static inline enum woodland_view_lifecycle woodland_view_lifecycle(const struct woodland_view *view)
{
    if (!view) {
        return WOODLAND_VIEW_UNMAPPED;
    }
    if (view->destroying) {
        return WOODLAND_VIEW_DESTROYING;
    }
    return view->mapped ? WOODLAND_VIEW_MAPPED : WOODLAND_VIEW_UNMAPPED;
}

static inline bool woodland_view_is_mapped(const struct woodland_view *view)
{
    return woodland_view_lifecycle(view) == WOODLAND_VIEW_MAPPED;
}

static inline bool woodland_view_is_destroying(const struct woodland_view *view)
{
    return woodland_view_lifecycle(view) == WOODLAND_VIEW_DESTROYING;
}

static inline bool woodland_view_is_placed(const struct woodland_view *view)
{
    return view && view->placed;
}

/** 创建 foreign-toplevel / ext-foreign-toplevel-list 句柄（两个后端共用）。 */
void woodland_view_init_handles(struct woodland_view *view);
/** 销毁 foreign-toplevel / ext-foreign-toplevel-list 句柄。 */
void woodland_view_finish_handles(struct woodland_view *view);

/** 判断视图是否应作为顶层窗口暴露给任务栏（foreign-toplevel）。 */
bool woodland_view_wants_foreign_toplevel(const struct woodland_view *view);

/** 根据视图当前映射状态与 toplevel 属性更新任务栏句柄的增删。 */
void woodland_view_update_taskbar_presence(struct woodland_view *view);

/** 开始交互式移动/缩放。 */
void woodland_view_begin_interactive(struct woodland_view *view, enum woodland_cursor_mode mode,
                                     uint32_t edges);

static inline enum woodland_view_mode woodland_view_mode(const struct woodland_view *view)
{
    return view ? view->presentation.mode : WOODLAND_VIEW_MODE_NORMAL;
}

static inline bool woodland_view_is_maximized(const struct woodland_view *view)
{
    return view && view->presentation.mode == WOODLAND_VIEW_MODE_MAXIMIZED;
}

static inline bool woodland_view_is_fullscreen(const struct woodland_view *view)
{
    return view && view->presentation.mode == WOODLAND_VIEW_MODE_FULLSCREEN;
}

static inline bool woodland_view_is_minimized(const struct woodland_view *view)
{
    return view && view->presentation.minimized;
}

static inline bool woodland_view_is_activated(const struct woodland_view *view)
{
    return view && view->activated;
}

static inline bool woodland_view_has_attention(const struct woodland_view *view)
{
    return view && view->attention;
}

static inline bool woodland_view_is_always_on_top(const struct woodland_view *view)
{
    return view && view->always_on_top;
}

static inline bool woodland_view_is_snapped(const struct woodland_view *view)
{
    return view && view->snapped_edges != 0;
}

/**
 * 窗口呈现状态转换的结果。调用方（尤其是 action 层）据此区分"真的变了"和
 * "什么都没发生"，不能再靠静默返回猜。以后 snap-mask、特殊窗口角色、窗口规则
 * 等约束都在转换入口统一返回 REJECTED。
 */
enum woodland_view_transition_result {
    WOODLAND_VIEW_TRANSITION_CHANGED,   /* 状态转换已执行 */
    WOODLAND_VIEW_TRANSITION_UNCHANGED, /* 已处于目标状态，无需变化 */
    WOODLAND_VIEW_TRANSITION_REJECTED,  /* 不允许执行（无效窗口/模式等） */
    WOODLAND_VIEW_TRANSITION_NO_OUTPUT, /* 找不到有效输出或几何无效 */
};

/** CHANGED / UNCHANGED 视为成功：目标状态已成立。 */
static inline bool woodland_view_transition_ok(enum woodland_view_transition_result r)
{
    return r == WOODLAND_VIEW_TRANSITION_CHANGED || r == WOODLAND_VIEW_TRANSITION_UNCHANGED;
}

enum woodland_view_transition_result
woodland_view_set_mode(struct woodland_view *view, enum woodland_view_mode mode,
                       struct wlr_output *output);
enum woodland_view_transition_result woodland_view_set_maximized(struct woodland_view *view,
                                                                 bool maximized);
enum woodland_view_transition_result
woodland_view_set_fullscreen(struct woodland_view *view, bool fullscreen, struct wlr_output *output);
void woodland_view_set_minimized(struct woodland_view *view, bool minimized);
/** 同步视图的视觉装饰投影（SSD 布局/边框/按钮与 scenefx 圆角/模糊/阴影）。 */
void woodland_view_sync_visuals(struct woodland_view *view);
/**
 * 按"这个窗口现在归不归布局管"对齐装饰状态：平铺成员不画 SSD（margins 为 0），
 * 且 xdg-decoration 一律回 SERVER_SIDE 让客户端撤掉自绘标题栏；离开成员表后
 * 按策略位把 SSD 与协商模式恢复回来。
 *
 * 由布局层在重建成员表之后、算几何之前调用（见 layout.c 的
 * layout_sync_decorations），所以 map、切换布局、改窗口状态、切工作区这些
 * 路径都会自动对齐，不需要各自记得处理。
 */
void woodland_view_sync_layout_decoration(struct woodland_view *view);
/**
 * 综合客户端装饰请求（deco_csd）与窗口规则（policy.decoration）判定当前是否按 CSD 处理。
 * 不改写 deco_csd，避免把规则意图伪造成客户端请求。
 */
static inline bool woodland_view_uses_csd(const struct woodland_view *view)
{
    if (!view) {
        return false;
    }
    switch (view->policy.decoration) {
    case WOODLAND_RULE_DECO_CLIENT:
        return true;
    case WOODLAND_RULE_DECO_SERVER:
    case WOODLAND_RULE_DECO_NONE:
        /*
         * 客户端未请求 CSD（!deco_csd）或支持 zxdg-decoration 协商（view->deco）时，
         * 合成器可采用 SERVER_SIDE（none 在 ssd.c 里把标题栏与边框折成 0，保留隐形
         * resize 抓取区）；纯 CSD 客户端（无 view->deco）无法协商取消自绘标题栏，
         * 仍按 CSD 处理，避免叠出双标题栏。
         */
        return view->deco_csd && !view->deco;
    case WOODLAND_RULE_DECO_UNSET:
    default:
        return view->deco_csd;
    }
}
/**
 * 实际回给客户端的 xdg-decoration 模式。
 *
 * 与策略位 deco_csd 不是一回事：平铺成员一律回 SERVER_SIDE（让客户端撤掉
 * 自绘标题栏），此时合成器自己并不画 SSD；非平铺窗口同时考虑规则覆盖
 * （policy.decoration，见 woodland_view_uses_csd()）。诊断"客户端为什么还在
 * 画标题栏"要看这个值，而不是 csd。
 */
enum wlr_xdg_toplevel_decoration_v1_mode
woodland_view_decoration_mode(const struct woodland_view *view);
/**
 * 将窗口呈现状态（view->presentation）统一投影到 Scene 可见性、
 * XDG/XWayland 协议、Foreign Toplevel、SSD/Effects、输出归属、
 * view_changed 信号与顶层 Layer Shell 可见性。
 */
void woodland_view_sync_presentation(struct woodland_view *view);
void woodland_view_set_always_on_top(struct woodland_view *view, bool always_on_top);
void woodland_view_set_attention(struct woodland_view *view, bool attention);
/**
 * 统一跨工作区迁移入口：未映射视图预设目标工作区（首个 map 生效）；
 * 已映射视图迁移节点与归属、按 follow 切换工作区并处理失焦回退/顶层遮挡/信号与自检。
 */
void woodland_view_move_to_workspace(struct woodland_view *view,
                                     struct woodland_workspace *target, bool follow);
/**
 * 跨输出迁移统一入口：把已映射视图迁往目标输出的活动工作区（走
 * woodland_view_move_to_workspace(..., follow=true) 补齐 reparent、Z 序重排、
 * 布局成员/装饰同步、焦点跟随、顶层图层可见性、view_changed 与自检），
 * 并按窗口当前模式与目标工作区布局落位几何。
 *
 * 返回转换结果（CHANGED / UNCHANGED / REJECTED / NO_OUTPUT）：
 * 目标与当前输出/工作区均一致时返回 UNCHANGED，且既不扰动几何也**不改焦点**
 * （与 CHANGED 的"跟随"语义不同：调用方若需要聚焦，请自己调 woodland_focus_view）；
 * target 为 NULL（调用方错误）或有视图不可迁移时返回 REJECTED；目标输出存在但
 * 销毁中/未启用、或可用区/几何非法时返回 NO_OUTPUT，且都不做半途迁移。
 *
 * 两点副作用需要调用方知道：
 *   1. 最小化视图迁移后会经焦点路径恢复（focus_view 会先 unminimize）；
 *   2. 仅接受已映射视图；未映射时返回 REJECTED，pre-map 阶段请用
 *      woodland_view_move_to_workspace() 记录目标工作区。
 */
enum woodland_view_transition_result
woodland_view_move_to_output(struct woodland_view *view, struct woodland_output *target);
/** 同步 treeland-dde-shell role 与 always_on_top 状态，并在已映射时重排堆叠。 */
void woodland_view_sync_dde_role(struct woodland_view *view, enum woodland_dde_shell_role role);
/**
 * 已提交 Snap 状态的唯一写入口：保存原始外框几何、更新 snapped_edges 与 tiled 状态、
 * 退出/同步工作区布局成员表、应用目标贴边外框并刷新 SSD/Effects/信号与自检。
 *
 * output 为 NULL 时自动取视图当前所在输出。WLR_EDGE_TOP 遵循上边最大化规则，
 * 转入 MAXIMIZED（避免同时处于 MAXIMIZED 与 TOP Snap 的双重状态）。
 *
 * 返回值沿用 view_set_mode 的转换结果约定（CHANGED / REJECTED / NO_OUTPUT）。
 * 不做「已是该边就短路」的 UNCHANGED 分支：贴边状态与几何必须每次一起落，
 * 否则会退化成「标志位说贴着边、几何被别处改掉了」的脱钩。
 */
enum woodland_view_transition_result woodland_view_set_snap(struct woodland_view *view,
                                                            uint32_t edges,
                                                            struct woodland_output *output);
/** 清空贴边状态与临时目标，并向支持 tiled 的后端下发 cleared 通知。 */
void woodland_view_clear_snap(struct woodland_view *view);
enum woodland_view_layer woodland_view_get_layer(const struct woodland_view *view);
void woodland_view_restack(struct woodland_view *view);

/**
 * tag 字符串 → 语义分类。纯函数（不碰 view/server），纯字符串比较，
 * 未知值一律 NONE——与 treeland "不匹配就走默认路径"一致。
 *
 * 优先级链：PRIVILEGED_OVERLAY → IM_CANDIDATE_PANEL → SNAP_MASK。
 */
enum woodland_view_tag_kind woodland_view_tag_kind_from_string(const char *tag);

/**
 * 把 tag 派生状态（场景树归属 + 层级 + 焦点）同步到当前 tag_kind。
 *
 * 幂等：tag_kind 与场景树已一致时不重排。tag 撤销或改变时先回滚到
 * workspace 树，再按新 tag_kind 应用（treeland 的"撤销旧状态、应用新状态"）。
 * unmapped / destroying 的视图只更新分类，不动场景节点。
 */
void woodland_view_sync_special_state(struct woodland_view *view);

/** tag_kind 是否为"不参与窗口列表 / 普通焦点循环"的特判类窗口。 */
static inline bool woodland_view_tag_is_special(const struct woodland_view *view)
{
    return view && view->tag_kind != WOODLAND_VIEW_TAG_NONE;
}

/** 更新标题/应用标识（内部拷一份，不接管入参所有权）。 */
void woodland_view_set_title(struct woodland_view *view, const char *title);
void woodland_view_set_app_id(struct woodland_view *view, const char *app_id);
/** 暂存客户端图标到 pending 态（xdg_toplevel_icon_v1 双缓冲，待 surface commit 生效）。 */
void woodland_view_set_pending_icon(struct woodland_view *view, const char *name,
                                    const struct woodland_icon_buffer_input *buffers,
                                    size_t buffer_count);
/** 提交视图的 pending 客户端图标并在变更时刷新 SSD。 */
void woodland_view_commit_icon(struct woodland_view *view);
/** 设置客户端图标（内部拷贝像素数据与名称，不接管入参所有权）。 */
void woodland_view_set_icon(struct woodland_view *view, const char *name,
                            const struct woodland_icon_buffer_input *buffers,
                            size_t buffer_count);
/** 记录 xdg-toplevel-tag（内部拷一份）。传 NULL 清空。会更新 tag_kind 并广播。 */
void woodland_view_set_tag(struct woodland_view *view, const char *tag);

/** 设置父视图（transient 对话框相对父窗口居中）。 */
void woodland_view_set_parent(struct woodland_view *view, struct woodland_view *parent);

/** 更新窗口在 foreign-toplevel 中的所属显示器（触发 output_enter/output_leave）。 */
void woodland_view_update_outputs(struct woodland_view *view);

/** 计算视图当前是否应向 xdg_toplevel 下发 suspended 状态。 */
bool woodland_view_should_suspend(const struct woodland_view *view);
/** 按当前可见性差量同步单个视图的 xdg_toplevel suspended 状态。 */
void woodland_view_sync_suspended(struct woodland_view *view);
/** 同步所有已映射视图的 xdg_toplevel suspended 状态（切工作区/锁屏/多任务开关时调用）。 */
void woodland_shell_sync_suspended(struct woodland_server *server);
/** 差量同步单个视图的 xdg_toplevel.configure_bounds（工作区/切屏/装饰变化时调用）。 */
void woodland_view_sync_bounds(struct woodland_view *view);

struct woodland_ssd_margins;
/**
 * SSD 边距变了（标题栏显隐、边框宽度）之后，把最大化/贴边窗口的外框重新贴回目标矩形。
 *
 * old_margins 是变化**之前**的边距。无变化、未 map、非最大化/贴边时是空操作。
 * 协议层（treeland-decoration）不能 include shell 内部头，走这个公开入口。
 */
void woodland_view_refit_for_margin_change(struct woodland_view *view,
                                           const struct woodland_ssd_margins *old_margins);

/**
 * 视图此刻是否（部分）落在给定输出上。
 *
 * 与 woodland_view_update_outputs 共用同一份判定：外框与输出相交即算可见，
 * 外框还没算出来时退到"窗口所属输出"。协议层要按输出做差量时用它，
 * 免得自己抄一遍（抄出来的答案迟早和任务栏看到的不一致）。
 */
bool woodland_view_on_output(struct woodland_view *view, struct wlr_output *output);

bool woodland_shell_init(struct woodland_server *server);
void woodland_shell_finish(struct woodland_server *server);

/**
 * 约束 / 解约束 xdg-popup，使其在屏幕可用区域（工作区）内合理摆位（避让屏幕边缘）。
 * 兼容嵌套 popup（子菜单）、layer-shell 派生 popup 及全屏状态。
 */
void woodland_popup_unconstrain(struct wlr_xdg_popup *popup);

/**
 * reactive popup 的重新约束：父几何/输出/工作区变化后，按当前约束盒重算
 * popup 几何；结果与已下发几何相同则不发 configure（避免无谓重绘）。
 * 非 reactive popup 直接跳过。
 */
void woodland_popup_reconstrain_reactive(struct wlr_xdg_popup *popup);

/** 对 parent 的全部直接子 popup 及其嵌套子 popup 做 reactive 重新约束。 */
void woodland_popup_reconstrain_reactive_tree(struct wlr_xdg_surface *parent);

/**
 * 同步视图全部 popup 的场景容器位置（跟随视图移动），并对 reactive
 * popup 做重新约束。视图几何/输出归属变化后调用。
 */
void woodland_view_sync_popups(struct woodland_view *view);

/** 命中测试：返回 (lx,ly) 处的视图及其 surface 局部坐标。 */
struct woodland_view *woodland_view_at(struct woodland_server *server, double lx, double ly,
                                       struct wlr_surface **surface, double *sx, double *sy);

/**
 * 查找 (lx, ly) 处应响应指针事件的 SSD 视图。
 *
 * surface_view 为同一坐标下客户端 surface 的命中视图（可为 NULL）：
 * 仅当某个处于活动工作区、已映射且未最小化的视图在 Z 序上严格位于
 * surface_view 之上，且其 SSD（含向外扩展的 resize 抓取区）命中 (lx, ly)
 * 时返回该视图；否则返回 NULL。
 */
struct woodland_view *woodland_cursor_ssd_at(struct woodland_server *server,
                                             struct woodland_view *surface_view, double lx,
                                             double ly, enum woodland_ssd_part *out_part,
                                             uint32_t *out_edges);

/**
 * 判断 (lx, ly) 处命中的客户端 surface 是否处于高于普通窗口 SSD 的层级
 * （任意 xdg_popup、IME 候选框、TOP/OVERLAY layer-shell 表面或 Xwayland
 * override-redirect 悬浮窗），若是则不得穿透该表面悬停或点击下层 SSD。
 */
bool woodland_cursor_surface_blocks_ssd(struct woodland_server *server,
                                        struct wlr_surface *surface, double lx, double ly);

/** 交互式移动/缩放的指针 motion 处理。 */
void woodland_cursor_process_motion(struct woodland_server *server, uint32_t time);

/**
 * 一次指针按键的合成器侧处理（锁屏 / 菜单 / 拖拽 / SSD / 点击聚焦 / 下发给客户端）。
 * 物理指针与触摸的鼠标模拟共用这一条路，别在调用方复制其中任何一段。
 */
void woodland_cursor_handle_button(struct woodland_server *server, uint32_t time_msec,
                                   uint32_t button, enum wl_pointer_button_state state);

/** 结束交互式 move/resize。 */
void woodland_cursor_reset_mode(struct woodland_server *server);

/** 交互式 move/resize 期间的键盘处理（Enter确认、Escape取消、方向键移动）。返回 true 表示已消费。 */
bool woodland_interactive_handle_key(struct woodland_server *server, xkb_keysym_t sym,
                                     uint32_t modifiers);

/** 接线 cursor 事件监听器（motion/button/axis/frame）。 */
void woodland_cursor_init_events(struct woodland_server *server);
void woodland_cursor_finish_events(struct woodland_server *server);

/*
 * 几何相关的纯函数（放置/吸附/居中/约束/贴边铺满）与焦点管理接口
 * 分别在 placement.h / focus.h 里声明，本头文件已一并 include。
 */


/* 窗口的整体场景节点：reparent/raise/lower/place/set_enabled/destroy 一律用它 */
/*
 * 宏而非 inline：view.h 不引入 wlr_scene.h（只前向声明），而调用点本来就在解引用
 * scene_tree，必然已有完整类型。
 */
#define woodland_view_root_node(view)                                                       \
    ((view)->root_tree ? &(view)->root_tree->node                                           \
                       : ((view)->scene_tree ? &(view)->scene_tree->node : NULL))

#endif
