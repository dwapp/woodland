// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口规则：数据模型 + 纯计算引擎。
 *
 * 设计边界（改这个文件前请先读）：
 *   1. 本头文件**不包含任何解析器**（config.h 静态数组与 TOML 都在它之上）。
 *   2. 本头文件**不包含 view.h / woodland.h**——引擎只吃
 *      struct woodland_rule_view_info 这个只读快照，这样单元测试可以直接
 *      构造任意窗口组合，不需要拉起 server。对应地 src/rules/ 是零依赖
 *      静态库（link_with: []），谁链它都不会成环。
 *   3. 字符串一律 const char *，由调用方保证生命周期；引擎从不 free、
 *      从不修改、从不接管入参所有权。
 *   4. 零值 = "无约束"：calloc 出来的规则天然是"全部未设置"。
 *
 * 分工：
 *   src/rules/matcher.c   单条规则的匹配判定（glob / 字段取值）
 *   src/rules/rules.c     规则集遍历 + 逐属性优先级合并
 *   src/shell/rule_apply.c 策略快照 → 写入口（进 shell_lib）
 */
#ifndef WOODLAND_WINDOW_RULES_H
#define WOODLAND_WINDOW_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ==================== 三态布尔 ==================== */

/*
 * 规则必须能区分"没提到这个属性"和"明确要求它为 false"。
 *
 * 这是整个规则系统最容易写错的地方。用 enum 而不是 bool 两字段
 * （bool specified + bool value），是因为静态初始化写成
 * `.floating = WOODLAND_TRI_UNSET` 少一行、也不会漏写 "_set" 造成半初始化；
 * UNSSET 取 0，calloc 出来的规则天然"全未设置"，正好符合零值不变量。
 */
enum woodland_tri {
    WOODLAND_TRI_UNSET = 0, /* 规则没提到这个属性 */
    WOODLAND_TRI_FALSE = 1, /* 明确要求关闭 */
    WOODLAND_TRI_TRUE = 2,  /* 明确要求开启 */
};

struct woodland_tri_decode {
    bool set;
    bool value;
};

static inline struct woodland_tri_decode woodland_tri_decode(enum woodland_tri t)
{
    struct woodland_tri_decode d = {
        .set = (t != WOODLAND_TRI_UNSET),
        .value = (t == WOODLAND_TRI_TRUE),
    };
    return d;
}

/* ==================== 匹配 ==================== */

enum woodland_rule_match_op {
    WOODLAND_MATCH_NONE = 0, /* 该字段未参与匹配 */
    WOODLAND_MATCH_IS = 1,   /* 精确相等；对 class/instance/tag 大小写不敏感 */
    WOODLAND_MATCH_GLOB = 2, /* shell 通配 * ? [seq]，大小写不敏感 */
};

struct woodland_rule_match_string {
    enum woodland_rule_match_op op;
    const char *value; /* 静态字符串或规则集的稳定存储 */
};

enum woodland_rule_type {
    WOODLAND_RULE_TYPE_ANY = 0,
    WOODLAND_RULE_TYPE_XDG = 1,
    WOODLAND_RULE_TYPE_XWAYLAND = 2,
};

enum woodland_rule_parent {
    WOODLAND_RULE_PARENT_ANY = 0,
    WOODLAND_RULE_PARENT_REQUIRED = 1,  /* 必须有父（对话框/工具窗） */
    WOODLAND_RULE_PARENT_FORBIDDEN = 2, /* 必须无父（顶层主窗） */
};

struct woodland_rule_match {
    /*
     * app_id 口径与全仓一致：Wayland 取 view->app_id；X11 取 view->app_id
     * （= WM_CLASS 的 instance，见 xwayland.c 的 xwl_set_class），不为规则另立一套。
     */
    struct woodland_rule_match_string app_id;
    struct woodland_rule_match_string title;
    struct woodland_rule_match_string tag;          /* xdg-toplevel-tag */
    struct woodland_rule_match_string x11_class;    /* 仅 X11 */
    struct woodland_rule_match_string x11_instance; /* 仅 X11 */
    struct woodland_rule_match_string x11_role;      /* 仅 X11，WM_WINDOW_ROLE */
    struct woodland_rule_match_string parent_app_id;

    enum woodland_rule_type type;
    enum woodland_rule_parent parent;

    /* 状态条件，三态：UNSET = 不提这个条件 */
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;

    const char *workspace_name; /* NULL = 不限；用名字不用 id，见 docs/window-rules.md §15.1 */
};

/* ==================== 效果 ==================== */

enum woodland_rule_decoration {
    WOODLAND_RULE_DECO_UNSET = 0,
    WOODLAND_RULE_DECO_SERVER = 1, /* 强制 SSD */
    WOODLAND_RULE_DECO_CLIENT = 2, /* 强制 CSD */
    /*
     * 不画服务端装饰（无标题栏、无可见边框），但保留四周的 resize 抓取区。
     * 和 CLIENT 的区别：CLIENT 把绘制交给客户端，NONE 是合成器自己不画也不要
     * 客户端画，常用于自己绘制整窗的壳体窗口。
     */
    WOODLAND_RULE_DECO_NONE = 3,
};

/*
 * 外框几何。尺寸是**外框**（含 SSD 边距），与 woodland_view_apply_outer_geometry
 * 同口径——若用内容尺寸，每个调用点都要自己做一遍 margins 换算，而这套换算
 * 只该有一份。
 */
struct woodland_rule_geometry {
    bool x_set;
    int32_t x;
    bool y_set;
    int32_t y;
    bool width_set;
    int32_t width;
    bool height_set;
    int32_t height;
};

struct woodland_rule_effects {
    /* 持续属性：写进 view->policy，代表"这个窗口应该处于什么状态" */
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;
    enum woodland_tri always_on_top;
    enum woodland_tri skip_taskbar;
    enum woodland_rule_decoration decoration;

    /* 一次性动作：只在 first map 求值并立刻执行，执行完不再有"应该" */
    struct woodland_rule_geometry geometry;
    bool center; /* 仅在未显式给 x/y 时生效 */
    const char *workspace_name;
    const char *output_name;
};

/* ==================== 规则 ==================== */

enum woodland_rule_event {
    WOODLAND_RULE_ON_FIRST_MAP = 1u << 0,
};

/* 所有已定义事件位的并集；新增事件时只改这里，校验自动跟随 */
#define WOODLAND_RULE_ON_ALL ((uint32_t)WOODLAND_RULE_ON_FIRST_MAP)

enum woodland_rule_apply {
    WOODLAND_RULE_APPLY_INITIAL = 0,
    /*
     * 以下值第一版不实现，解析到时报错。占位是为了让 TOML 的未知值诊断
     * 能给出"已保留但未实现"而不是"打字错了"。
     */
    WOODLAND_RULE_APPLY_DYNAMIC = 1,
    WOODLAND_RULE_APPLY_FORCE = 2,
    WOODLAND_RULE_APPLY_REMEMBER = 3,
};

struct woodland_window_rule {
    const char *name; /* NULL = 匿名，wctl 显示 "#<index>" */
    int32_t priority; /* 大的先赢；范围见 WOODLAND_RULE_PRIORITY_* */
    bool enabled;
    uint32_t events; /* WOODLAND_RULE_ON_* 位掩码 */
    enum woodland_rule_apply apply;
    struct woodland_rule_match match;
    struct woodland_rule_effects effects;
};

#define WOODLAND_RULE_PRIORITY_MIN (-1000)
#define WOODLAND_RULE_PRIORITY_MAX 1000

/*
 * 静态初始化的默认值。漏写 enabled 会让规则被静默关掉，而"规则不生效"
 * 与"规则没匹配上"在现象上无法区分——这是真实存在的坑，所以给宏。
 */
#define WOODLAND_RULE_DEFAULT                          \
    {                                                  \
        .enabled = true,                               \
        .events = WOODLAND_RULE_ON_FIRST_MAP,          \
        .apply = WOODLAND_RULE_APPLY_INITIAL,          \
    }

/* ==================== 窗口只读快照 ==================== */

struct woodland_rule_view_info {
    /* 后端 */
    bool is_xwayland;

    /* 元数据（可能为 NULL） */
    const char *app_id;
    const char *title;
    const char *tag;
    const char *x11_class;    /* X11 only */
    const char *x11_instance; /* X11 only */
    const char *x11_role;     /* X11 only, WM_WINDOW_ROLE */

    /* 关系 */
    bool has_parent;
    const char *parent_app_id;

    /* 状态 */
    bool floating; /* 由调用方给出（= !woodland_layout_view_wants_tiling()） */
    bool maximized;
    bool fullscreen;
    bool minimized;
    const char *workspace_name; /* 工作区名，不是 id */
};

/* ==================== 策略 ==================== */

enum woodland_policy_prop {
    WOODLAND_POLICY_PROP_FLOATING = 0,
    WOODLAND_POLICY_PROP_MAXIMIZED,
    WOODLAND_POLICY_PROP_FULLSCREEN,
    WOODLAND_POLICY_PROP_MINIMIZED,
    WOODLAND_POLICY_PROP_ALWAYS_ON_TOP,
    WOODLAND_POLICY_PROP_SKIP_TASKBAR,
    WOODLAND_POLICY_PROP_DECORATION,
    WOODLAND_POLICY_PROP_COUNT,
};

/* 命中列表上限：防止一个荒唐的配置把 policy 撑爆（explain 也只展示这么多） */
#define WOODLAND_POLICY_MAX_MATCHED 16

/* 逐属性记录"这个值来自哪条规则"，是 wctl rules explain 的全部数据来源 */
struct woodland_policy_source {
    int32_t rule_index; /* -1 = 没有规则提供，来自默认值 */
    int32_t priority;
};

struct woodland_view_policy {
    /* 三态属性，与 enum woodland_policy_prop 一一对应 */
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;
    enum woodland_tri always_on_top;
    enum woodland_tri skip_taskbar;
    enum woodland_rule_decoration decoration;

    /* 来源；用 enum 下标而非逐字段成员，加属性时不必改三处 */
    struct woodland_policy_source source[WOODLAND_POLICY_PROP_COUNT];

    int32_t matched[WOODLAND_POLICY_MAX_MATCHED];
    size_t matched_count;  /* 记录进 matched[] 的条数（上限截断后 <= MAX_MATCHED） */
    size_t matched_total;  /* 实际命中的总条数；超过 MAX_MATCHED 时 explain 会明说被截断 */
    bool any_matched;
};

/* ==================== 规则集 ==================== */

struct woodland_rule_set {
    /*
     * rules 指向的数组由谁拥有，由构建方式决定：
     *   - 静态配置：指向 .rodata 的数组，count 由调用方算好
     *   - TOML 配置：指向 config 里摊平出来的数组
     * 引擎只读，不 free。
     */
    const struct woodland_window_rule *rules;
    size_t count;
};

/* ==================== 引擎 API（纯函数） ==================== */

void woodland_rule_set_init(struct woodland_rule_set *set,
                            const struct woodland_window_rule *rules, size_t count);

/**
 * 单条规则的匹配判定。纯函数，可在单测里对任意组合断言。
 *
 * info 里为 NULL 的字段：非 NONE 的对应条件**判不匹配**（不是跳过）。
 * 判不匹配是唯一安全的选择——否则 `x11_class = "Steam"` 这种规则会命中
 * 所有 Wayland 窗口（那个条件被"跳过"了）。
 */
bool woodland_rule_match_one(const struct woodland_window_rule *rule,
                             const struct woodland_rule_view_info *info);

/**
 * 求值：遍历规则集，逐属性算出赢家。
 * out 会先被重置（见 woodland_view_policy_reset），不复用旧值。
 */
void woodland_rule_evaluate(const struct woodland_rule_set *set,
                            const struct woodland_rule_view_info *info,
                            struct woodland_view_policy *out);

/**
 * 把 policy 重置成"没有任何规则命中"的状态：三态全 UNSET、source 全 -1、
 * matched 清空。客户端是 view_apply 与 evaluate 两处，同一个语义只写一遍。
 */
void woodland_view_policy_reset(struct woodland_view_policy *policy);

/**
 * 生成给 wctl rules explain 用的人类可读摘要。返回写入的字节数（不含结尾 NUL）。
 * 只依赖 policy + set，不碰 server，因此能在单测里断言输出。
 */
size_t woodland_rule_explain(const struct woodland_rule_set *set,
                             const struct woodland_rule_view_info *info,
                             const struct woodland_view_policy *policy, char *buf,
                             size_t buflen);

/** 属性名（"floating"/"decoration"...），用于 explain 与 wctl 输出。 */
const char *woodland_policy_prop_name(enum woodland_policy_prop prop);

/** 三态值名（"unset"/"false"/"true"）。 */
const char *woodland_tri_name(enum woodland_tri t);

/* 通配匹配（暴露给单测；内部也用它）。大小写不敏感，无递归回溯。 */
bool woodland_rule_glob_match(const char *pattern, const char *value);

/* ==================== 已归类的 xdg-toplevel-tag ==================== */

/*
 * 合成器认识的三个 tag 字面量。归类（toplevel_state.c）与规则加载期校验
 * （rules.c）共用这一份，避免新增 tag 时只改一边。
 */
#define WOODLAND_TAG_PRIVILEGED_OVERLAY "org.deepin.treeland.privileged-overlay"
#define WOODLAND_TAG_IM_CANDIDATE_PANEL "org.deepin.treeland.im-candidate-panel"
#define WOODLAND_TAG_SNAP_MASK "org.deepin.treeland.snap-mask"

/** tag 是否是合成器已归类的 tag 之一。无依赖，规则单测可直接用。 */
bool woodland_tag_is_known(const char *tag);

/* ==================== 加载期校验 ==================== */

/*
 * 单条规则的结构性错误。这一层只做"怎么读都是错的"检查：
 * 不做语义冲突裁决（那是 priority 的事），也不猜作者意图。
 *
 * 调用方（未来的 TOML 解析器、wctl rules check）用它把错误定位到具体字段路径，
 * 所以这里不产出人类可读整句，由调用方拼上下文。
 */
enum woodland_rule_error {
    WOODLAND_RULE_ERROR_NONE = 0,
    WOODLAND_RULE_ERROR_EVENTS_EMPTY,     /* events == 0：规则永不触发 */
    WOODLAND_RULE_ERROR_EVENTS_UNKNOWN,   /* events 里有未定义的位 */
    WOODLAND_RULE_ERROR_APPLY_UNSUPPORTED,/* apply 是占位但未实现的值 */
    WOODLAND_RULE_ERROR_PRIORITY_RANGE,   /* priority 超出 [MIN, MAX] */
    WOODLAND_RULE_ERROR_MATCH_OP_NO_VALUE,/* 写了 op 却没给 value */
    WOODLAND_RULE_ERROR_MATCH_VALUE_NO_OP,/* 给了 value 却没写 op（会被静默忽略） */
    WOODLAND_RULE_ERROR_MATCH_OP_UNKNOWN, /* op 不是已定义的取值 */
    WOODLAND_RULE_ERROR_GEOMETRY_NONPOS,  /* width/height 设了但不是正数 */
    WOODLAND_RULE_ERROR_TAG_KIND_MISMATCH,/* IS 匹配 org.deepin.treeland. 前缀却不是已归类的 tag（疑似拼写错误） */
    WOODLAND_RULE_ERROR_NAME_DUPLICATE,   /* 规则集内重名，explain 输出无法对应 */
    WOODLAND_RULE_ERROR_COUNT,
};

/**
 * 校验单条规则。ok 时为 NONE。
 * blame_field 非 NULL 时会写入出错字段的路径（如 "match.app_id"）。
 * 规则在规则集里的下标由 woodland_rule_set_validate() 的回调给出。
 */
enum woodland_rule_error woodland_rule_validate(const struct woodland_window_rule *rule,
                                                const char **blame_field);

/**
 * 校验整个规则集：逐条校验 + 跨条检查（目前只有重名；"priority 相同且条件
 * 重叠"尚未实现）。每个问题调用一次 cb(index, error, field, data)，返回问题总数，
 * 0 表示全部合法。cb 可以为 NULL，只要个数。
 * 这是纯函数，不依赖任何解析器，TOML 解析器与 `wctl rules check` 共用同一套判据。
 */
typedef void (*woodland_rule_problem_fn)(size_t index, enum woodland_rule_error error,
                                         const char *field, void *data);

size_t woodland_rule_set_validate(const struct woodland_rule_set *set,
                                  woodland_rule_problem_fn cb, void *data);

/** 错误码名（"events_empty"...），用于诊断输出。 */
const char *woodland_rule_error_name(enum woodland_rule_error error);

#endif /* WOODLAND_WINDOW_RULES_H */
