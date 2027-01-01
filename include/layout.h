// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_LAYOUT_H
#define WOODLAND_LAYOUT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <wayland-server-core.h>
#include <wlr/util/box.h>

struct woodland_server;
struct woodland_view;
struct woodland_workspace;
struct woodland_output;

/*
 * 布局（layout）回答一个问题：这个工作区里参与平铺的窗口，各自的外框应该
 * 是多少。
 *
 * 三条边界，先说清楚，因为它们决定了为什么需要 layout_ops 这层间接：
 *
 * 1. **布局是每工作区的属性，不是全局的。** 每个 woodland_workspace 挂一个
 *    woodland_layout 实例，实例里存自己的成员表与私有比例。于是工作区 1 可以
 *    是 master、工作区 2 是 scrolling，互不干扰——切工作区不需要"把全局布局
 *    换成另一个再重排"，只需要 arrange 目标工作区。
 *
 * 2. **stacking 是"不排"的布局，不是"没有布局"。** woodland 现有的浮动行为
 *    （层叠放置、贴边、最大化、用户拖出来的位置）全部归 stacking：它的 arrange
 *    什么都不做，窗口几何只由用户与 placement 决定。master / scrolling /
 *    monocle 则接管几何并向客户端下发 tiled 状态。所以 stacking 必须走同一个
 *    接口——否则
 *    "这个工作区要不要重排"就会散成一堆 if (mode == STACKING)。
 *
 * 3. **布局只管成员。** 全屏、最大化、贴边、最小化、transient 对话框、
 *    override-redirect 都不进成员表：它们的几何由各自的子系统负责，布局
 *    不该跟它们抢。判定收口在 woodland_layout_view_wants_tiling()。
 */

/** 布局模式。取值顺序即 IPC / 配置里的稳定编号，不要重排。 */
enum woodland_layout_mode {
    WOODLAND_LAYOUT_STACKING = 0,
    WOODLAND_LAYOUT_MASTER,
    WOODLAND_LAYOUT_SCROLLING,
    WOODLAND_LAYOUT_MONOCLE,
    /** 不是布局模式，只用于校验外部传入的数值；新增模式必须插在它前面。 */
    WOODLAND_LAYOUT_MODE_COUNT,
};

/** 布局成员：一个参与平铺的窗口，以及布局自己挂在它身上的每窗口状态。 */
struct woodland_layout_member {
    struct wl_list link;                 // woodland_layout.members
    struct woodland_view *view;
    /*
     * 每窗口的次轴权重（master 的行高、scrolling 列内行高）。
     *
     * **0 表示"用户还没调过比例"**，arrange 时按"已有权重的平均值"临时算一个
     * 参与分摊，但**不写回**——写回之后就再也分不清"用户调过"和"自动补的"，
     * 后续再往这个区/列里加窗口时平均值会被自动值污染。mango 用 weight /
     * proportion 两个字段区分这两者，这里只存权重、比例每次现算。
     */
    double weight;
    /* scrolling 的列归属：同一个 column 的成员纵向堆叠。master 不使用。 */
    int column;
    /*
     * 最近一次 arrange 给这个成员算出的目标外框（布局坐标）。
     *
     * 布局只是**请求**客户端改尺寸（xdg set_size / X11 configure），客户端可以
     * 不接受。所以"布局打算让它多大"和"它实际多大"是两个值：诊断与测试要看
     * 前者（后者在客户端 ack 之前读不出来）。
     */
    struct wlr_box target;
};

/** 布局实例（每工作区一个）。ops 决定行为，其余字段是各布局共用的状态。 */
struct woodland_layout {
    const struct woodland_layout_ops *ops;
    struct woodland_workspace *workspace;
    struct wl_list members;              // struct woodland_layout_member.link

    /* ---- master ---- */
    double master_fraction;              // master 区宽度占比（0..1）
    int master_count;                    // master 区最多放几个窗口

    /* ---- scrolling ---- */
    double column_width;                 // 每列宽度相对可用区的占比
    double scroll_offset;                // 视口左缘相对第一列左缘的偏移（布局坐标）
    bool scroll_to_focus;                // arrange 时是否把焦点列滚进视口

    /* 输出不可用时切回 stacking 留下的待恢复标记，输出重绑/可用后在 arrange 补齐。 */
    bool has_pending_float_restore;

    /*
     * 布局版本号：任何结构变化（增删成员、改比例、切模式）都自增。
     * 调用方据此判断"要不要重新 arrange"，避免无谓地给客户端发 configure。
     */
    uint32_t revision;
};

/**
 * 布局虚表。
 *
 * 只有 arrange 是必须的；其余可选（NULL 表示该布局不支持这个动作，调用方
 * 必须把"不支持"当成"什么都没发生"，不能当成错误——scrolling 没有 master
 * 区，master 没有滚动视口，这很正常）。
 */
struct woodland_layout_ops {
    const char *name;
    enum woodland_layout_mode mode;

    /**
     * 按 area（输出可用区，布局坐标）给所有成员算外框并下发。
     *
     * 只写几何与 tiled 状态，不动场景树层级、不动焦点、不切工作区。
     * area 宽高 <= 0 时必须直接返回（输出还没就绪）。
     */
    void (*arrange)(struct woodland_layout *layout, const struct wlr_box *area);

    /** 成员加入/离开时的私有记账（通用层已经维护好 members 链表）。 */
    void (*attach)(struct woodland_layout *layout, struct woodland_layout_member *member);
    void (*detach)(struct woodland_layout *layout, struct woodland_layout_member *member);

    /** 焦点沿主轴/次轴移动时该落到哪个成员；没有就返回 NULL。 */
    struct woodland_view *(*neighbor)(struct woodland_layout *layout,
                                       struct woodland_view *from,
                                       bool horizontal, bool forward);

    /** 调整主轴占比（master 宽度 / scrolling 列宽）；delta 为正表示变宽。 */
    bool (*resize_primary)(struct woodland_layout *layout, double delta);
};

/* ==================== 模式与名称 ==================== */

const char *woodland_layout_mode_name(enum woodland_layout_mode mode);
bool woodland_layout_mode_parse(const char *name, enum woodland_layout_mode *out);
const struct woodland_layout_ops *woodland_layout_ops_for(enum woodland_layout_mode mode);

/* ==================== 实例生命周期 ==================== */

/** 初始化为 stacking（什么都不用做，几何全交给 placement）。 */
void woodland_layout_init(struct woodland_layout *layout, struct woodland_workspace *workspace);
void woodland_layout_finish(struct woodland_layout *layout);

/** 切换布局模式：成员表原样带过去（新布局自己决定怎么排），并重排一次。 */
void woodland_layout_set_mode(struct woodland_layout *layout, enum woodland_layout_mode mode);
enum woodland_layout_mode woodland_layout_mode(const struct woodland_layout *layout);

/* ==================== 成员管理 ==================== */

/**
 * 该窗口是否应该参与平铺。
 *
 * 排除：未映射、销毁中、最小化、全屏、最大化、贴边、transient（跟随父窗口）、
 * override-redirect。stacking 工作区下一律返回 false——它的成员表恒为空，
 * 这样"这个窗口归布局管吗"在所有模式下只有一个答案。
 */
bool woodland_layout_view_wants_tiling(const struct woodland_view *view,
                                       const struct woodland_workspace *workspace);

/**
 * 布局**会不会**接管这个窗口：排除规则与 wants_tiling 完全一致，但不要求
 * 窗口已 map、也不要求它已经在成员表里。
 *
 * 给装饰协商用：xdg-decoration 在 initial commit 就要给出模式，那时窗口还没
 * map、成员表里也没有它，但"它落在这个工作区会不会被平铺"已经能定下来——
 * 提前协商好，客户端才不会先画一条 CSD 标题栏再被撤掉。
 */
bool woodland_layout_view_would_tile(const struct woodland_view *view,
                                     const struct woodland_workspace *workspace);

/**
 * 与 wants_tiling 相同，但**不读 view->policy.floating**：只按规则之外的事实
 * （模式、贴边、transient、工作区、tag）判断。
 *
 * 唯一使用者是规则引擎求值时的 floating 条件快照。若这里也读 policy，
 * "规则要求 floating" 就会反过来让 "当前是否 floating" 成立，形成自指，
 * 使同一份规则在不同求值次数下给出不同结论（docs/window-rules.md §4.3.1）。
 */
bool woodland_layout_view_wants_tiling_ignoring_policy(
    const struct woodland_view *view, const struct woodland_workspace *workspace);

/**
 * 该窗口**当前**是否被所在工作区的布局接管几何（已在成员表里）。
 *
 * 这是"平铺模式"唯一的真值：SSD 是否该画、margins 是否为 0、客户端的
 * move/resize 请求是否忽略，全都问它。stacking 工作区下恒为 false。
 */
bool woodland_layout_view_is_tiled(const struct woodland_view *view);

struct woodland_layout_member *woodland_layout_member_of(struct woodland_layout *layout,
                                                         const struct woodland_view *view);

/** 当前成员数；stacking 下恒为 0。 */
size_t woodland_layout_member_count(const struct woodland_layout *layout);

/** 增删成员并自增 revision。已存在 / 不存在时是 no-op。 */
void woodland_layout_add(struct woodland_layout *layout, struct woodland_view *view);
void woodland_layout_remove(struct woodland_layout *layout, struct woodland_view *view);

/**
 * 按当前工作区的窗口集合重建成员表：把不再想平铺的移出去、把新窗口加进来。
 *
 * 幂等——重复调用不会让已有成员丢失权重或列归属。窗口顺序按 server->views
 * 的链表顺序（z 序），因此新窗口总是落在已有成员之后。
 */
void woodland_layout_sync_members(struct woodland_layout *layout);

/**
 * 记录浮动窗口进入平铺前的位置比例与内容尺寸。
 * 应在窗口从浮动进入平铺成员表之前调用；平铺布局之间互切不要调用。
 */
void woodland_layout_remember_float(struct woodland_view *view,
                                    struct woodland_layout *layout);

/**
 * 在平铺工作区首次 map 窗口时，仅记录客户端自然内容尺寸（不记 has_pos），
 * 供日后退回 stacking 时还原合理窗口尺寸。已有 has_size 时不覆盖。
 */
void woodland_layout_remember_natural_size(struct woodland_view *view);

/**
 * 单个窗口离开平铺进入浮动/stacking 时恢复几何（如迁入 stacking 工作区或规则改为 floating）。
 * prev_tiled_box 为离开前的布局 target 外框（可为 NULL）。
 * 调用前必须已把窗口移出平铺成员表并对齐装饰（SSD margins 已是浮动态）。
 */
void woodland_layout_restore_floating_view(struct woodland_view *view,
                                           struct woodland_layout *layout,
                                           const struct wlr_box *prev_tiled_box);

/* ==================== 排布 ==================== */

/**
 * 重新排布该工作区。
 *
 * 会先重建成员表（见 sync_members），再按工作区所在输出的可用区调
 * ops->arrange。没有输出、输出被禁用、可用区为空时直接返回——布局不需要
 * 为"看不见的工作区"算几何。
 */
void woodland_layout_arrange(struct woodland_layout *layout);

/** 工作区所属输出的可用区（布局坐标）；拿不到时返回 false。 */
bool woodland_layout_work_area(struct woodland_layout *layout, struct wlr_box *out);

/** 焦点在布局里的邻居（供方向键 / 焦点移动用）；布局不支持时返回 NULL。 */
struct woodland_view *woodland_layout_neighbor(struct woodland_layout *layout,
                                               struct woodland_view *from,
                                               bool horizontal, bool forward);

/* ==================== 便捷入口（按工作区） ==================== */

/** 以下四个是 workspace 版糖，内部转成 layout 版；workspace->layout 为空时 no-op。 */
void woodland_workspace_layout_arrange(struct woodland_workspace *workspace);
void woodland_workspace_layout_add(struct woodland_workspace *workspace,
                                   struct woodland_view *view);
void woodland_workspace_layout_remove(struct woodland_workspace *workspace,
                                      struct woodland_view *view);
void woodland_workspace_layout_set_mode(struct woodland_workspace *workspace,
                                        enum woodland_layout_mode mode);

#endif
