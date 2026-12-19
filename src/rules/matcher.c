// SPDX-License-Identifier: GPL-2.0-only
/*
 * 规则匹配：glob、字段取值、单规则判定。
 *
 * 这一层是纯函数，不碰 server / view / 配置解析器。所有"属性不存在怎么办"
 * 的语义都集中在这里，改规则语义只需改本文件。
 */
#include "window_rules.h"

#include <ctype.h>
#include <strings.h> /* strcasecmp */
#include <string.h>

/* ==================== glob ==================== */

/*
 * 大小写不敏感的 shell 通配，只支持 * ? [seq]。
 *
 * 为什么不用 fnmatch：fnmatch 受 locale/ FNM_* 标志影响，而窗口规则的匹配
 * 必须是确定的（同一份配置在任何 LANG 下结果一致），而且这里只需要最朴素的
 * 三种语法。代价是不支持 [a-z] 范围以外的花活，这正好是我们想要的克制。
 *
 * 无递归回溯：用两个指针 + 一个"最近一次 * 的位置"做经典回溯，最坏 O(n*m)，
 * 不会因为恶意模式（"*a*a*a*a*a*b"）爆栈。
 */
static bool glob_match_ci(const char *pattern, const char *value)
{
    const char *p = pattern;
    const char *s = value;
    const char *star_p = NULL;
    const char *star_s = NULL;

    while (*s) {
        if (*p == '*') {
            /* 记录最近的星号，先假设它匹配空串 */
            star_p = ++p;
            star_s = s;
            continue;
        }
        if (*p == '?') {
            p++;
            s++;
            continue;
        }
        if (*p == '[') {
            const char *q = p + 1;
            bool negate = false;
            if (*q == '!' || *q == '^') {
                negate = true;
                q++;
            }
            bool matched = false;
            /*
             * 首个字符是 ']' 时按字面量处理（POSIX 惯例，`[]abc]` 匹配
             * ']' 'a' 'b' 'c'）。下面的循环以 "lo == ']' 即集合结束" 为出口，
             * 所以这个 ']' 必须在进循环前单独吃掉，否则 `[]` 会被当成空集、
             * `[]a]` 会退化成"匹配任意字符再要求一个 'a'"，与注释不符。
             */
            if (*q == ']') {
                if (*s == ']') {
                    matched = true;
                }
                q++;
            }
            for (;;) {
                char lo = *q;
                if (lo == '\0') {
                    goto literal; /* 未闭合的 '[' 按字面量 */
                }
                if (lo == ']') {
                    break;
                }
                char hi = lo;
                if (q[1] == '-' && q[2] != '\0' && q[2] != ']') {
                    hi = q[2];
                    q += 3;
                } else {
                    q += 1;
                }
                char c = *s;
                if (tolower((unsigned char)c) >= tolower((unsigned char)lo) &&
                    tolower((unsigned char)c) <= tolower((unsigned char)hi)) {
                    matched = true;
                }
            }
            if (matched == negate) {
                goto backtrack;
            }
            p = q + 1;
            s++;
            continue;
        }
    literal:
        if (tolower((unsigned char)*p) != tolower((unsigned char)*s)) {
            goto backtrack;
        }
        p++;
        s++;
        continue;

    backtrack:
        /* 退回最近一个 '*' 并让它多吞一个字符 */
        if (!star_p) {
            return false;
        }
        p = star_p;
        s = ++star_s;
    }

    while (*p == '*') {
        p++;
    }
    return *p == '\0';
}

bool woodland_rule_glob_match(const char *pattern, const char *value)
{
    if (!pattern || !value) {
        return false;
    }
    return glob_match_ci(pattern, value);
}

/* ==================== 字段取值 ==================== */

/*
 * 字符串条件对 NULL/空值的语义：
 *   - value 为 NULL（属性不存在，例如 Wayland 窗口的 x11_class）→ 判不匹配。
 *     "未就绪不可信"，跳过会让规则意外命中不该命中的窗口。
 *   - value 为非 NULL（含空串）→ 正常比较，`is ""` 能命中，`glob "*"` 也能命中。
 *
 * 大小写：只有 x11 class / instance 这类由 X11 约定大小写的字段才不敏感；
 * app_id 与 tag 严格相等（区分大小写），因为它们是反向域名，大小写有语义，
 * 而且与 woodland_view_tag_kind_from_string() 的 strcmp 归类一致。
 * 注意 glob 一律不区分大小写（glob_match_ci），所以 tag 的 glob 与 is 行为不同；
 * 给 glob 加大小写参数是单独的问题。
 */
static bool match_string_ci(const struct woodland_rule_match_string *cond,
                            const char *value, bool ignore_case)
{
    if (cond->op == WOODLAND_MATCH_NONE) {
        return true; /* 这个条件没参与匹配 */
    }
    /*
     * 写了 op 却没给值：配置错误。这里必须判不匹配而不是"视为未参与"——
     * 后者会让一条残缺规则（op 写对、值忘了填）命中所有窗口，是最坏的失败模式。
     * 加载阶段由 woodland_rule_set_validate() 拦下这种规则，但引擎不能依赖它。
     */
    if (!cond->value) {
        return false;
    }
    if (!value) {
        return false;
    }

    if (cond->op == WOODLAND_MATCH_GLOB) {
        return woodland_rule_glob_match(cond->value, value);
    }
    if (ignore_case) {
        return strcasecmp(cond->value, value) == 0;
    }
    return strcmp(cond->value, value) == 0;
}

static bool match_tri(enum woodland_tri cond, bool actual)
{
    switch (cond) {
    case WOODLAND_TRI_UNSET:
        return true;
    case WOODLAND_TRI_TRUE:
        return actual;
    case WOODLAND_TRI_FALSE:
        return !actual;
    }
    return true;
}

bool woodland_rule_match_one(const struct woodland_window_rule *rule,
                             const struct woodland_rule_view_info *info)
{
    if (!rule || !info) {
        return false;
    }
    /*
     * enabled 必须在匹配入口检查，而不是只在 evaluate / 解析器里过滤：
     * wctl rules explain 也会单条调用本函数，"禁用但仍能匹配"会让输出
     * 自相矛盾。静态初始化漏写 enabled 是常见笔误，所以给 WOODLAND_RULE_DEFAULT。
     */
    if (!rule->enabled) {
        return false;
    }
    /* 引擎只处理 first_map 事件；其它事件（未来）由 evaluate 先过滤 */
    if ((rule->events & WOODLAND_RULE_ON_FIRST_MAP) == 0) {
        return false;
    }

    const struct woodland_rule_match *m = &rule->match;

    /* 后端 */
    if (m->type == WOODLAND_RULE_TYPE_XDG && info->is_xwayland) {
        return false;
    }
    if (m->type == WOODLAND_RULE_TYPE_XWAYLAND && !info->is_xwayland) {
        return false;
    }

    /* 元数据 */
    if (!match_string_ci(&m->app_id, info->app_id, false)) {
        return false;
    }
    if (!match_string_ci(&m->title, info->title, false)) {
        return false;
    }
    if (!match_string_ci(&m->tag, info->tag, false)) {
        return false;
    }
    /* X11 专属条件在 Wayland 窗口上判不匹配；下面的 match_string_ci 会因为
     * info->x11_class == NULL 返回 false，正是我们要的语义，所以不用特判。 */
    if (!match_string_ci(&m->x11_class, info->x11_class, true)) {
        return false;
    }
    if (!match_string_ci(&m->x11_instance, info->x11_instance, true)) {
        return false;
    }
    if (!match_string_ci(&m->x11_role, info->x11_role, true)) {
        return false;
    }

    /* 父子关系 */
    if (m->parent == WOODLAND_RULE_PARENT_REQUIRED && !info->has_parent) {
        return false;
    }
    if (m->parent == WOODLAND_RULE_PARENT_FORBIDDEN && info->has_parent) {
        return false;
    }
    /* 写了 parent_app_id 就隐含"必须有父" */
    if (m->parent_app_id.op != WOODLAND_MATCH_NONE) {
        if (!info->has_parent) {
            return false;
        }
        if (!match_string_ci(&m->parent_app_id, info->parent_app_id, false)) {
            return false;
        }
    }

    /* 状态 */
    if (!match_tri(m->floating, info->floating)) {
        return false;
    }
    if (!match_tri(m->maximized, info->maximized)) {
        return false;
    }
    if (!match_tri(m->fullscreen, info->fullscreen)) {
        return false;
    }
    if (!match_tri(m->minimized, info->minimized)) {
        return false;
    }

    /* 工作区 */
    if (m->workspace_name) {
        if (!info->workspace_name || strcmp(m->workspace_name, info->workspace_name) != 0) {
            return false;
        }
    }

    return true;
}
