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

void woodland_rule_evaluate(const struct woodland_rule_set *set,
                            const struct woodland_rule_view_info *info,
                            struct woodland_view_policy *out)
{
    if (!out) {
        return;
    }
    /* 先整体清零：本函数不保留旧值，"未命中"必须是 UNSET 而不是上次的残留 */
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < WOODLAND_POLICY_PROP_COUNT; i++) {
        out->source[i].rule_index = -1;
        out->source[i].priority = 0;
    }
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
    (void)info; /* 目前 explain 只依赖 policy + set；info 保留以便将来标注"为什么没匹配" */

    /*
     * snprintf 返回"本该写入的长度"，用它累加可以正确跨越截断；最后再用
     * strnlen 兜一次，确保返回的是真实字节数而不是理论值。
     */
#define APPEND(...)                                                                   \
    do {                                                                              \
        int n = snprintf(buf + used, used < buflen ? buflen - used : 0, __VA_ARGS__);  \
        if (n > 0) {                                                                  \
            used += (size_t)n;                                                        \
        }                                                                             \
    } while (0)

    APPEND("matched %zu rule(s):", policy->matched_count);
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
