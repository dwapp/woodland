// SPDX-License-Identifier: GPL-2.0-only
/*
 * 规则求值：遍历规则集，逐属性独立算优先级最高的赢家。
 *
 * 为什么 Resolver 不单独成一个模块："按属性独立算优先级取赢家"本质上就是
 * 一次遍历 + 一个 per-property 的 best_priority[] 数组。拆成两个模块只会让
 * "engine 负责什么"变模糊，还多一层"谁先谁后"的疑问。
 */
#include "window_rules.h"

#include <stdio.h>
#include <string.h>

const char *woodland_policy_prop_name(enum woodland_policy_prop prop)
{
    switch (prop) {
    case WOODLAND_POLICY_PROP_FLOATING:
        return "floating";
    case WOODLAND_POLICY_PROP_MAXIMIZED:
        return "maximized";
    case WOODLAND_POLICY_PROP_FULLSCREEN:
        return "fullscreen";
    case WOODLAND_POLICY_PROP_MINIMIZED:
        return "minimized";
    case WOODLAND_POLICY_PROP_ALWAYS_ON_TOP:
        return "always_on_top";
    case WOODLAND_POLICY_PROP_SKIP_TASKBAR:
        return "skip_taskbar";
    case WOODLAND_POLICY_PROP_DECORATION:
        return "decoration";
    case WOODLAND_POLICY_PROP_COUNT:
        break;
    }
    return "?";
}

const char *woodland_tri_name(enum woodland_tri t)
{
    switch (t) {
    case WOODLAND_TRI_UNSET:
        return "unset";
    case WOODLAND_TRI_FALSE:
        return "false";
    case WOODLAND_TRI_TRUE:
        return "true";
    }
    return "?";
}

static const char *decoration_name(enum woodland_rule_decoration d)
{
    switch (d) {
    case WOODLAND_RULE_DECO_UNSET:
        return "unset";
    case WOODLAND_RULE_DECO_SERVER:
        return "server";
    case WOODLAND_RULE_DECO_CLIENT:
        return "client";
    }
    return "?";
}

void woodland_rule_set_init(struct woodland_rule_set *set,
                            const struct woodland_window_rule *rules, size_t count)
{
    if (!set) {
        return;
    }
    set->rules = rules;
    set->count = rules ? count : 0;
}

/* 取某条规则在这一个属性上给出的三态值；decoration 单独处理 */
static enum woodland_tri tri_for_prop(const struct woodland_window_rule *rule,
                                      enum woodland_policy_prop prop)
{
    const struct woodland_rule_effects *e = &rule->effects;
    switch (prop) {
    case WOODLAND_POLICY_PROP_FLOATING:
        return e->floating;
    case WOODLAND_POLICY_PROP_MAXIMIZED:
        return e->maximized;
    case WOODLAND_POLICY_PROP_FULLSCREEN:
        return e->fullscreen;
    case WOODLAND_POLICY_PROP_MINIMIZED:
        return e->minimized;
    case WOODLAND_POLICY_PROP_ALWAYS_ON_TOP:
        return e->always_on_top;
    case WOODLAND_POLICY_PROP_SKIP_TASKBAR:
        return e->skip_taskbar;
    case WOODLAND_POLICY_PROP_DECORATION:
        /* decoration 用三态编码同一套合并：UNSET/SERVER/CLIENT 一一对应 */
        switch (e->decoration) {
        case WOODLAND_RULE_DECO_UNSET:
            return WOODLAND_TRI_UNSET;
        case WOODLAND_RULE_DECO_SERVER:
            return WOODLAND_TRI_FALSE; /* SERVER == 不要 CSD */
        case WOODLAND_RULE_DECO_CLIENT:
            return WOODLAND_TRI_TRUE; /* CLIENT == 要 CSD */
        }
        return WOODLAND_TRI_UNSET;
    case WOODLAND_POLICY_PROP_COUNT:
        break;
    }
    return WOODLAND_TRI_UNSET;
}

static void store_prop(struct woodland_view_policy *out, enum woodland_policy_prop prop,
                       enum woodland_tri value, int32_t rule_index, int32_t priority)
{
    switch (prop) {
    case WOODLAND_POLICY_PROP_FLOATING:
        out->floating = value;
        break;
    case WOODLAND_POLICY_PROP_MAXIMIZED:
        out->maximized = value;
        break;
    case WOODLAND_POLICY_PROP_FULLSCREEN:
        out->fullscreen = value;
        break;
    case WOODLAND_POLICY_PROP_MINIMIZED:
        out->minimized = value;
        break;
    case WOODLAND_POLICY_PROP_ALWAYS_ON_TOP:
        out->always_on_top = value;
        break;
    case WOODLAND_POLICY_PROP_SKIP_TASKBAR:
        out->skip_taskbar = value;
        break;
    case WOODLAND_POLICY_PROP_DECORATION:
        /* 反向映射回 decoration：TRI_FALSE == SERVER(不要 CSD)，TRI_TRUE == CLIENT */
        out->decoration = (value == WOODLAND_TRI_TRUE)     ? WOODLAND_RULE_DECO_CLIENT
                          : (value == WOODLAND_TRI_FALSE)  ? WOODLAND_RULE_DECO_SERVER
                                                           : WOODLAND_RULE_DECO_UNSET;
        break;
    case WOODLAND_POLICY_PROP_COUNT:
        return;
    }
    out->source[prop].rule_index = rule_index;
    out->source[prop].priority = priority;
}

/* policy 里某个属性当前的三态编码（explain 用，不重复实现一遍合并） */
static enum woodland_tri tri_from_policy(const struct woodland_view_policy *policy,
                                         enum woodland_policy_prop prop)
{
    switch (prop) {
    case WOODLAND_POLICY_PROP_FLOATING:
        return policy->floating;
    case WOODLAND_POLICY_PROP_MAXIMIZED:
        return policy->maximized;
    case WOODLAND_POLICY_PROP_FULLSCREEN:
        return policy->fullscreen;
    case WOODLAND_POLICY_PROP_MINIMIZED:
        return policy->minimized;
    case WOODLAND_POLICY_PROP_ALWAYS_ON_TOP:
        return policy->always_on_top;
    case WOODLAND_POLICY_PROP_SKIP_TASKBAR:
        return policy->skip_taskbar;
    case WOODLAND_POLICY_PROP_DECORATION:
        switch (policy->decoration) {
        case WOODLAND_RULE_DECO_UNSET:
            return WOODLAND_TRI_UNSET;
        case WOODLAND_RULE_DECO_SERVER:
            return WOODLAND_TRI_FALSE;
        case WOODLAND_RULE_DECO_CLIENT:
            return WOODLAND_TRI_TRUE;
        }
        return WOODLAND_TRI_UNSET;
    case WOODLAND_POLICY_PROP_COUNT:
        break;
    }
    return WOODLAND_TRI_UNSET;
}

bool woodland_tag_is_known(const char *tag)
{
    return tag && (strcmp(tag, WOODLAND_TAG_PRIVILEGED_OVERLAY) == 0 ||
                   strcmp(tag, WOODLAND_TAG_IM_CANDIDATE_PANEL) == 0 ||
                   strcmp(tag, WOODLAND_TAG_SNAP_MASK) == 0);
}

void woodland_view_policy_reset(struct woodland_view_policy *policy)
{
    if (!policy) {
        return;
    }
    /* memset 就能把三态置 UNSET（0）、matched_count / any_matched 清零 */
    memset(policy, 0, sizeof(*policy));
    for (int i = 0; i < WOODLAND_POLICY_PROP_COUNT; i++) {
        policy->source[i].rule_index = -1;
        policy->source[i].priority = 0;
    }
}

void woodland_rule_evaluate(const struct woodland_rule_set *set,
                            const struct woodland_rule_view_info *info,
                            struct woodland_view_policy *out)
{
    if (!out) {
        return;
    }
    /* 先整体清零：本函数不保留旧值，"未命中"必须是 UNSET 而不是上次的残留 */
    woodland_view_policy_reset(out);
    if (!set || !set->rules || !info) {
        return;
    }

    int32_t best[WOODLAND_POLICY_PROP_COUNT];
    for (int i = 0; i < WOODLAND_POLICY_PROP_COUNT; i++) {
        best[i] = INT32_MIN;
    }

    for (size_t i = 0; i < set->count; i++) {
        const struct woodland_window_rule *rule = &set->rules[i];
        if (!rule->enabled) {
            continue;
        }
        if (!woodland_rule_match_one(rule, info)) {
            continue;
        }

        if (out->matched_count < WOODLAND_POLICY_MAX_MATCHED) {
            out->matched[out->matched_count++] = (int32_t)i;
        }
        out->matched_total++;
        out->any_matched = true;

        for (int p = 0; p < WOODLAND_POLICY_PROP_COUNT; p++) {
            enum woodland_tri v = tri_for_prop(rule, (enum woodland_policy_prop)p);
            if (v == WOODLAND_TRI_UNSET) {
                continue; /* 未设置根本不参与竞争 */
            }
            /*
             * 严格大于才更新：priority 相同时**数组里靠前的赢**。
             * 配置书写顺序天然是"先写的更基础"，覆盖它要靠显式调 priority，
             * 而不是靠文件里的行号谁先谁后这种不可见的东西。
             */
            if (rule->priority > best[p]) {
                best[p] = rule->priority;
                store_prop(out, (enum woodland_policy_prop)p, v, (int32_t)i, rule->priority);
            }
        }
    }
}

/* ==================== explain ==================== */

size_t woodland_rule_explain(const struct woodland_rule_set *set,
                             const struct woodland_rule_view_info *info,
                             const struct woodland_view_policy *policy, char *buf,
                             size_t buflen)
{
    if (!buf || buflen == 0) {
        return 0;
    }
    buf[0] = '\0';
    if (!policy) {
        return 0;
    }

    size_t used = 0;

    /*
     * snprintf 返回"本该写入的长度"，用它累加可以正确跨越截断；最后再用
     * strnlen 兜一次，确保返回的是真实字节数而不是理论值。
     *
     * 截断后 used 会**超过** buflen（反映应有的总长度），此时不能再算
     * buf + used —— 那已经越过缓冲区末尾，形式上是 UB（把越界指针传给
     * snprintf 本身就不合法，哪怕 size=0）。
     *
     * 实测（glibc + ASan）旧写法在本机并不崩：size=0 时 glibc 不解引用指针，
     * 所以它依赖的是实现细节而不是标准保证。换个 libc、或将来改 size 的
     * 算法，就会变成真的越界写。修法只要一个三元表达式，就别留着了。
     */
#define APPEND(...)                                                                    \
    do {                                                                               \
        int n = snprintf(used < buflen ? buf + used : NULL,                             \
                         used < buflen ? buflen - used : 0, __VA_ARGS__);                \
        if (n > 0) {                                                                   \
            used += (size_t)n;                                                         \
        }                                                                              \
    } while (0)

    /*
     * 先把"拿什么去匹配的"打出来。没有这一段，`matched 0 rule(s)` 无法判断是
     * 规则写得不对还是快照里的字段本来就是空的（例如 X11 的 WM_CLASS 还没到）。
     */
    if (info) {
        APPEND("view: backend=%s app_id=%s title=%s tag=%s\n", info->is_xwayland ? "x11" : "wayland",
               info->app_id ? info->app_id : "(null)", info->title ? info->title : "(null)",
               info->tag ? info->tag : "(null)");
        APPEND("      x11_class=%s x11_instance=%s workspace=%s parent=%s\n",
               info->x11_class ? info->x11_class : "(null)",
               info->x11_instance ? info->x11_instance : "(null)",
               info->workspace_name ? info->workspace_name : "(null)",
               info->has_parent ? "yes" : "no");
        APPEND("      floating=%d maximized=%d fullscreen=%d minimized=%d\n", info->floating,
               info->maximized, info->fullscreen, info->minimized);
    }

    APPEND("matched %zu rule(s):", policy->matched_total);
    for (size_t i = 0; i < policy->matched_count; i++) {
        int32_t idx = policy->matched[i];
        const char *name = (set && set->rules && idx >= 0 && (size_t)idx < set->count &&
                            set->rules[idx].name)
                               ? set->rules[idx].name
                               : NULL;
        if (name) {
            APPEND(" #%d(%s)", idx, name);
        } else {
            APPEND(" #%d", idx);
        }
    }
    if (policy->matched_total > policy->matched_count) {
        APPEND(" ... (%zu more truncated at MAX_MATCHED=%d)",
               policy->matched_total - policy->matched_count, WOODLAND_POLICY_MAX_MATCHED);
    }
    APPEND("\n");

    for (int p = 0; p < WOODLAND_POLICY_PROP_COUNT; p++) {
        const struct woodland_policy_source *src = &policy->source[p];
        enum woodland_tri v = tri_from_policy(policy, (enum woodland_policy_prop)p);
        if (p == WOODLAND_POLICY_PROP_DECORATION) {
            APPEND("%-14s = %-6s (rule #%d, priority %d)\n", woodland_policy_prop_name(p),
                   decoration_name(policy->decoration), src->rule_index, src->priority);
        } else {
            APPEND("%-14s = %-6s (rule #%d, priority %d)\n", woodland_policy_prop_name(p),
                   woodland_tri_name(v), src->rule_index, src->priority);
        }
    }
#undef APPEND

    size_t len = strnlen(buf, buflen - 1);
    return len;
}

/* ==================== 加载期校验 ==================== */

const char *woodland_rule_error_name(enum woodland_rule_error error)
{
    switch (error) {
    case WOODLAND_RULE_ERROR_NONE:
        return "none";
    case WOODLAND_RULE_ERROR_EVENTS_EMPTY:
        return "events_empty";
    case WOODLAND_RULE_ERROR_EVENTS_UNKNOWN:
        return "events_unknown";
    case WOODLAND_RULE_ERROR_APPLY_UNSUPPORTED:
        return "apply_unsupported";
    case WOODLAND_RULE_ERROR_PRIORITY_RANGE:
        return "priority_range";
    case WOODLAND_RULE_ERROR_MATCH_OP_NO_VALUE:
        return "match_op_no_value";
    case WOODLAND_RULE_ERROR_MATCH_VALUE_NO_OP:
        return "match_value_no_op";
    case WOODLAND_RULE_ERROR_MATCH_OP_UNKNOWN:
        return "match_op_unknown";
    case WOODLAND_RULE_ERROR_GEOMETRY_NONPOS:
        return "geometry_nonpositive";
    case WOODLAND_RULE_ERROR_TAG_KIND_MISMATCH:
        return "tag_kind_mismatch";
    case WOODLAND_RULE_ERROR_NAME_DUPLICATE:
        return "name_duplicate";
    case WOODLAND_RULE_ERROR_COUNT:
        break;
    }
    return "?";
}

struct match_string_slot {
    const struct woodland_rule_match_string *cond;
    const char *field;
};

static enum woodland_rule_error validate_match_string(const struct match_string_slot *slot,
                                                      const char **blame_field)
{
    const struct woodland_rule_match_string *cond = slot->cond;
    switch (cond->op) {
    case WOODLAND_MATCH_NONE:
        /*
         * 给了值却没写 op：引擎会静默忽略它。这是最容易让人"以为规则生效了"
         * 的错误配置，必须报出来而不是放行。
         */
        if (cond->value) {
            *blame_field = slot->field;
            return WOODLAND_RULE_ERROR_MATCH_VALUE_NO_OP;
        }
        return WOODLAND_RULE_ERROR_NONE;
    case WOODLAND_MATCH_IS:
    case WOODLAND_MATCH_GLOB:
        if (!cond->value) {
            *blame_field = slot->field;
            return WOODLAND_RULE_ERROR_MATCH_OP_NO_VALUE;
        }
        return WOODLAND_RULE_ERROR_NONE;
    }
    *blame_field = slot->field;
    return WOODLAND_RULE_ERROR_MATCH_OP_UNKNOWN;
}

enum woodland_rule_error woodland_rule_validate(const struct woodland_window_rule *rule,
                                                const char **blame_field)
{
    const char *dummy = NULL;
    if (!blame_field) {
        blame_field = &dummy;
    }
    *blame_field = NULL;
    if (!rule) {
        return WOODLAND_RULE_ERROR_NONE;
    }

    /*
     * events == 0 的规则永远 match 不上（match_one 第一关就返回 false）。
     * 除了静态初始化漏写 events 之外没有别的原因会造成这个，所以当错误报。
     */
    if (rule->events == 0) {
        *blame_field = "events";
        return WOODLAND_RULE_ERROR_EVENTS_EMPTY;
    }
    if ((rule->events & ~WOODLAND_RULE_ON_ALL) != 0) {
        *blame_field = "events";
        return WOODLAND_RULE_ERROR_EVENTS_UNKNOWN;
    }
    /* 占位值解析时报错，而不是悄悄按 INITIAL 执行 */
    if (rule->apply != WOODLAND_RULE_APPLY_INITIAL) {
        *blame_field = "apply";
        return WOODLAND_RULE_ERROR_APPLY_UNSUPPORTED;
    }
    if (rule->priority < WOODLAND_RULE_PRIORITY_MIN ||
        rule->priority > WOODLAND_RULE_PRIORITY_MAX) {
        *blame_field = "priority";
        return WOODLAND_RULE_ERROR_PRIORITY_RANGE;
    }

    const struct match_string_slot slots[] = {
        {&rule->match.app_id, "match.app_id"},
        {&rule->match.title, "match.title"},
        {&rule->match.tag, "match.tag"},
        {&rule->match.x11_class, "match.x11_class"},
        {&rule->match.x11_instance, "match.x11_instance"},
        {&rule->match.parent_app_id, "match.parent_app_id"},
    };
    for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
        enum woodland_rule_error e = validate_match_string(&slots[i], blame_field);
        if (e != WOODLAND_RULE_ERROR_NONE) {
            return e;
        }
    }

    /*
     * xdg-toplevel-tag 是通用协议，任何应用都能设自己的 tag，按 tag 写规则正是
     * 它的主要用途，所以第三方 tag 与 glob 一律合法。只抓一种高概率笔误：
     * 精确匹配（IS）一个 org.deepin.treeland. 前缀的值，却不是合成器认识的
     * 三个之一——前缀说明作者想匹配 treeland 的特判 tag，写错一个字母就永远
     * 不命中，而它看起来完全合法。
     */
    if (rule->match.tag.op == WOODLAND_MATCH_IS && rule->match.tag.value &&
        strncmp(rule->match.tag.value, "org.deepin.treeland.", 20) == 0 &&
        !woodland_tag_is_known(rule->match.tag.value)) {
        *blame_field = "match.tag";
        return WOODLAND_RULE_ERROR_TAG_KIND_MISMATCH;
    }

    const struct woodland_rule_geometry *g = &rule->effects.geometry;
    if ((g->width_set && g->width <= 0) || (g->height_set && g->height <= 0)) {
        *blame_field = "effects.geometry";
        return WOODLAND_RULE_ERROR_GEOMETRY_NONPOS;
    }

    return WOODLAND_RULE_ERROR_NONE;
}

size_t woodland_rule_set_validate(const struct woodland_rule_set *set,
                                  woodland_rule_problem_fn cb, void *data)
{
    if (!set || !set->rules || set->count == 0) {
        return 0;
    }

    size_t problems = 0;
    for (size_t i = 0; i < set->count; i++) {
        const char *field = NULL;
        enum woodland_rule_error e = woodland_rule_validate(&set->rules[i], &field);
        if (e != WOODLAND_RULE_ERROR_NONE) {
            problems++;
            if (cb) {
                cb(i, e, field, data);
            }
        }
    }

    /* 重名：wctl rules explain 只显示名字，重名会让输出无法对应到配置的哪一条。
     * O(n^2)：规则集是手写配置，规模在几十条以内，不值得为此建哈希表。 */
    for (size_t i = 0; i < set->count; i++) {
        const char *name = set->rules[i].name;
        if (!name) {
            continue;
        }
        for (size_t j = 0; j < i; j++) {
            if (set->rules[j].name && strcmp(set->rules[j].name, name) == 0) {
                problems++;
                if (cb) {
                    cb(i, WOODLAND_RULE_ERROR_NAME_DUPLICATE, "name", data);
                }
                break;
            }
        }
    }
    return problems;
}
