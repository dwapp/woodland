// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口规则引擎的纯计算层单测。
 *
 * 这个测试**只链 rules_lib**（没有 scene / wlroots / server）：引擎本身不碰
 * 任何运行时状态，正是为了能这样测。若哪天有人往 src/rules 里塞了场景操作，
 * 这里会第一个链接失败——那是有意为之的分层哨兵。
 *
 * 覆盖重点（对应 docs/window-rules.md 里最容易写错的地方）：
 *   - glob 语义与大小写口径
 *   - 元数据为 NULL 时"不匹配"而不是"跳过"
 *   - UNSET 不参与竞争（三态的存在理由）
 *   - 同 priority 时数组靠前者赢（用 > 而非 >=）
 *   - priority 覆盖
 *   - decoration 的编码/反解码往返
 *   - matched[] 上限与 any_matched
 *   - explain 不越界、不虚构来源
 *   - 加载期校验（events / priority / match op-value 配对 / tag / 几何 / 重名）
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "window_rules.h"

static struct woodland_rule_match_string is(const char *v)
{
    return (struct woodland_rule_match_string){ .op = WOODLAND_MATCH_IS, .value = v };
}

static struct woodland_rule_match_string glob(const char *v)
{
    return (struct woodland_rule_match_string){ .op = WOODLAND_MATCH_GLOB, .value = v };
}

/* 一个"什么都没有"的视图快照，各用例按需改字段 */
static struct woodland_rule_view_info base_info(void)
{
    struct woodland_rule_view_info info = { 0 };
    info.app_id = "org.example.App";
    info.title = "Hello World";
    info.workspace_name = "1";
    return info;
}

/* ==================== glob ==================== */

static void test_glob(void)
{
    /* 基本通配 */
    assert(woodland_rule_glob_match("firefox", "firefox"));
    assert(woodland_rule_glob_match("*", "anything"));
    assert(woodland_rule_glob_match("*", ""));

    assert(woodland_rule_glob_match("org.gnome.*", "org.gnome.Nautilus"));
    assert(!woodland_rule_glob_match("org.gnome.*", "org.kde.dolphin"));
    assert(woodland_rule_glob_match("*Nautilus", "org.gnome.Nautilus"));
    assert(woodland_rule_glob_match("org.*.Nautilus", "org.gnome.Nautilus"));

    /* ? 恰好一个字符 */
    assert(woodland_rule_glob_match("a?c", "abc"));
    assert(!woodland_rule_glob_match("a?c", "ac"));
    assert(!woodland_rule_glob_match("a?c", "abcc"));

    /* [seq] */
    assert(woodland_rule_glob_match("a[bc]d", "abd"));
    assert(woodland_rule_glob_match("a[bc]d", "acd"));
    assert(!woodland_rule_glob_match("a[bc]d", "add"));
    assert(woodland_rule_glob_match("[0-9][0-9]", "42"));
    assert(!woodland_rule_glob_match("[0-9][0-9]", "4x"));
    assert(woodland_rule_glob_match("a[!b]d", "acd"));
    assert(!woodland_rule_glob_match("a[!b]d", "abd"));

    /* 大小写不敏感（与 fnmatch 的默认行为一致，且不依赖 locale） */
    assert(woodland_rule_glob_match("FI*", "firefox"));
    assert(!woodland_rule_glob_match("FR*", "firefox"));
    assert(woodland_rule_glob_match("*nautilus", "org.gnome.Nautilus"));
    assert(woodland_rule_glob_match("org.gnome.Nautilus", "ORG.GNOME.NAUTILUS"));

    /* 星号回溯：这条是最容易写错成贪心的 */
    assert(woodland_rule_glob_match("*a*b", "xxaxxb"));
    assert(woodland_rule_glob_match("*ab*ab", "abab"));
    assert(!woodland_rule_glob_match("*ab*ab", "abac"));

    /* 连续星号与空模式 */
    assert(woodland_rule_glob_match("**", "x"));
    assert(woodland_rule_glob_match("", ""));
    assert(!woodland_rule_glob_match("", "a"));

    /* NULL 模式：不当成空串，判不匹配 */
    assert(!woodland_rule_glob_match(NULL, "a"));
}

/* ==================== 单条规则匹配 ==================== */

static void test_match_metadata(void)
{
    struct woodland_rule_view_info info = base_info();

    /* IS：app_id 大小写敏感（GTK/Wayland 的 app_id 就是身份，不做模糊） */
    struct woodland_window_rule r = WOODLAND_RULE_DEFAULT;
    r.match.app_id = is("org.example.App");
    assert(woodland_rule_match_one(&r, &info));
    r.match.app_id = is("org.example.app");
    assert(!woodland_rule_match_one(&r, &info));

    /* GLOB */
    r.match.app_id = glob("org.example.*");
    assert(woodland_rule_match_one(&r, &info));

    /* 未设置的条件不参与（全 UNSET 规则匹配一切） */
    struct woodland_window_rule all = WOODLAND_RULE_DEFAULT;
    assert(woodland_rule_match_one(&all, &info));

    /* 元数据为 NULL → 条件判不匹配，而不是"跳过" */
    struct woodland_rule_view_info bare = { 0 };
    struct woodland_window_rule has_app = WOODLAND_RULE_DEFAULT;
    has_app.match.app_id = is("org.example.App");
    assert(!woodland_rule_match_one(&has_app, &bare));

    /* title 同样区分大小写 */
    struct woodland_window_rule t = WOODLAND_RULE_DEFAULT;
    t.match.title = is("Hello World");
    assert(woodland_rule_match_one(&t, &info));
    t.match.title = is("hello world");
    assert(!woodland_rule_match_one(&t, &info));
}

static void test_match_case_folding(void)
{
    /*
     * tag / x11_class / x11_instance 不区分大小写：这三个值来自外部
     * （treeland 私有协议、X11 WM_CLASS），大小写不稳定，按字面匹配会漏。
     */
    struct woodland_rule_view_info info = base_info();
    info.tag = "org.deepin.treeland.snap-mask";
    info.is_xwayland = true;
    info.x11_class = "Steam";
    info.x11_instance = "steam";
    info.x11_role = "PopupMenu";

    struct woodland_window_rule r = WOODLAND_RULE_DEFAULT;
    r.match.tag = is("org.deepin.treeland.snap-mask");
    assert(woodland_rule_match_one(&r, &info));

    struct woodland_window_rule x = WOODLAND_RULE_DEFAULT;
    x.match.x11_class = is("steam");
    assert(woodland_rule_match_one(&x, &info));

    struct woodland_window_rule xi = WOODLAND_RULE_DEFAULT;
    xi.match.x11_instance = is("STEAM");
    assert(woodland_rule_match_one(&xi, &info));

    /* x11_role 与 class/instance 同理：WM_WINDOW_ROLE 的大小写不受合成器保证 */
    struct woodland_window_rule xr = WOODLAND_RULE_DEFAULT;
    xr.match.x11_role = is("popupmenu");
    assert(woodland_rule_match_one(&xr, &info));

    /* app_id 不走这条折叠：同一个 view 上 app_id 仍大小写敏感 */
    struct woodland_window_rule a = WOODLAND_RULE_DEFAULT;
    a.match.app_id = is("ORG.EXAMPLE.APP");
    assert(!woodland_rule_match_one(&a, &info));

    /* Wayland 窗口没有 x11_role（NULL），条件非 NONE 时必须判不匹配，而不是跳过 */
    struct woodland_rule_view_info wl_info = base_info();
    struct woodland_window_rule xr2 = WOODLAND_RULE_DEFAULT;
    xr2.match.x11_role = is("popupmenu");
    assert(!woodland_rule_match_one(&xr2, &wl_info));
}

static void test_match_type_and_parent(void)
{
    struct woodland_rule_view_info wayland = base_info();
    struct woodland_rule_view_info x11 = base_info();
    x11.is_xwayland = true;

    struct woodland_window_rule xdg_only = WOODLAND_RULE_DEFAULT;
    xdg_only.match.type = WOODLAND_RULE_TYPE_XDG;
    assert(woodland_rule_match_one(&xdg_only, &wayland));
    assert(!woodland_rule_match_one(&xdg_only, &x11));

    struct woodland_window_rule x11_only = WOODLAND_RULE_DEFAULT;
    x11_only.match.type = WOODLAND_RULE_TYPE_XWAYLAND;
    assert(!woodland_rule_match_one(&x11_only, &wayland));
    assert(woodland_rule_match_one(&x11_only, &x11));

    /* parent 关系 */
    struct woodland_rule_view_info no_parent = base_info();
    struct woodland_rule_view_info with_parent = base_info();
    with_parent.has_parent = true;
    with_parent.parent_app_id = "org.example.App";

    struct woodland_window_rule req = WOODLAND_RULE_DEFAULT;
    req.match.parent = WOODLAND_RULE_PARENT_REQUIRED;
    assert(!woodland_rule_match_one(&req, &no_parent));
    assert(woodland_rule_match_one(&req, &with_parent));

    struct woodland_window_rule forb = WOODLAND_RULE_DEFAULT;
    forb.match.parent = WOODLAND_RULE_PARENT_FORBIDDEN;
    assert(woodland_rule_match_one(&forb, &no_parent));
    assert(!woodland_rule_match_one(&forb, &with_parent));

    /*
     * parent_app_id 一旦给出，就隐含"必须有父"：没有父窗口的视图根本
     * 没有 parent_app_id 可比，此时判不匹配比靠调用方记得同时写
     * parent = REQUIRED 更可靠。
     */
    struct woodland_window_rule by_parent_app = WOODLAND_RULE_DEFAULT;
    by_parent_app.match.parent_app_id = is("org.example.App");
    assert(woodland_rule_match_one(&by_parent_app, &with_parent));
    assert(!woodland_rule_match_one(&by_parent_app, &no_parent));

    by_parent_app.match.parent_app_id = is("org.other.App");
    assert(!woodland_rule_match_one(&by_parent_app, &with_parent));
}

static void test_match_state(void)
{
    struct woodland_rule_view_info info = base_info();
    info.floating = true;
    info.fullscreen = false;

    struct woodland_window_rule r = WOODLAND_RULE_DEFAULT;
    r.match.floating = WOODLAND_TRI_TRUE;
    assert(woodland_rule_match_one(&r, &info));
    r.match.floating = WOODLAND_TRI_FALSE;
    assert(!woodland_rule_match_one(&r, &info));

    /* 状态条件也支持"明确要求为 false" */
    r.match.floating = WOODLAND_TRI_UNSET;
    r.match.fullscreen = WOODLAND_TRI_FALSE;
    assert(woodland_rule_match_one(&r, &info));

    /* workspace_name 精确匹配 */
    r.match.fullscreen = WOODLAND_TRI_UNSET;
    r.match.workspace_name = "1";
    assert(woodland_rule_match_one(&r, &info));
    r.match.workspace_name = "2";
    assert(!woodland_rule_match_one(&r, &info));

    /* workspace_name 条件遇上没有工作区的视图（info 里为 NULL）→ 不匹配 */
    struct woodland_rule_view_info no_ws = base_info();
    no_ws.workspace_name = NULL;
    r.match.workspace_name = "1";
    assert(!woodland_rule_match_one(&r, &no_ws));
}

static void test_match_events(void)
{
    struct woodland_rule_view_info info = base_info();

    struct woodland_window_rule r = WOODLAND_RULE_DEFAULT;
    r.events = 0;
    assert(!woodland_rule_match_one(&r, &info)); /* 不属于任何时机 → 永不生效 */

    r.events = WOODLAND_RULE_ON_FIRST_MAP;
    assert(woodland_rule_match_one(&r, &info));

    /* enabled = false 的规则不参与 */
    r.enabled = false;
    assert(!woodland_rule_match_one(&r, &info));
}

/* ==================== 求值与合并 ==================== */

static void test_evaluate_empty(void)
{
    struct woodland_rule_set set = { 0 };
    struct woodland_rule_view_info info = base_info();
    struct woodland_view_policy p;
    memset(&p, 0xAA, sizeof(p)); /* 脏数据，验证求值会全部覆盖 */

    woodland_rule_evaluate(&set, &info, &p);

    assert(p.floating == WOODLAND_TRI_UNSET);
    assert(p.maximized == WOODLAND_TRI_UNSET);
    assert(p.fullscreen == WOODLAND_TRI_UNSET);
    assert(p.minimized == WOODLAND_TRI_UNSET);
    assert(p.always_on_top == WOODLAND_TRI_UNSET);
    assert(p.skip_taskbar == WOODLAND_TRI_UNSET);
    assert(p.decoration == WOODLAND_RULE_DECO_UNSET);
    assert(!p.any_matched);
    assert(p.matched_count == 0);
    for (int i = 0; i < WOODLAND_POLICY_PROP_COUNT; i++) {
        assert(p.source[i].rule_index == -1);
    }
}

static void test_unset_does_not_compete(void)
{
    /*
     * 三态的存在理由：低优先级规则没提 floating 时，不能把高优先级规则
     * 已经设好的 floating 覆盖成"未设置"。
     */
    struct woodland_window_rule rules[] = {
        { .name = "high", .priority = 100,
          .match = { .app_id = is("org.example.App") },
          .effects = { .floating = WOODLAND_TRI_TRUE } },
        { .name = "low", .priority = 0,
          .match = { .app_id = glob("*") },
          .effects = { .maximized = WOODLAND_TRI_TRUE } },
    };
    /* 静态初始化会漏掉 enabled/events/apply，显式补齐 */
    for (size_t i = 0; i < 2; i++) {
        rules[i].enabled = true;
        rules[i].events = WOODLAND_RULE_ON_FIRST_MAP;
        rules[i].apply = WOODLAND_RULE_APPLY_INITIAL;
    }

    struct woodland_view_policy p;
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 2);
    woodland_rule_evaluate(&set, &(struct woodland_rule_view_info){ .app_id = "org.example.App" }, &p);

    assert(p.floating == WOODLAND_TRI_TRUE);
    assert(p.maximized == WOODLAND_TRI_TRUE);
    /* maximized 只由 low 提供，不能因为 high 没提就变成 FALSE */
    assert(p.source[WOODLAND_POLICY_PROP_FLOATING].rule_index == 0);
    assert(p.source[WOODLAND_POLICY_PROP_MAXIMIZED].rule_index == 1);
    assert(p.any_matched);
    assert(p.matched_count == 2);
}

static void test_same_priority_first_wins(void)
{
    /*
     * 同 priority 时数组靠前者赢。用 `>` 而非 `>=` 就是这一条的实现——
     * 这个约定让用户在配置里"往上挪一行"来改优先级，比记数字直观。
     */
    struct woodland_window_rule rules[2] = {0};
    rules[0] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    rules[0].name = "first";
    rules[0].priority = 50;
    rules[0].effects.floating = WOODLAND_TRI_TRUE;

    rules[1] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    rules[1].name = "second";
    rules[1].priority = 50;
    rules[1].effects.floating = WOODLAND_TRI_FALSE;

    struct woodland_view_policy p;
    struct woodland_rule_view_info info = base_info();
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 2);
    woodland_rule_evaluate(&set, &info, &p);

    assert(p.floating == WOODLAND_TRI_TRUE);
    assert(p.source[WOODLAND_POLICY_PROP_FLOATING].rule_index == 0);
    assert(p.source[WOODLAND_POLICY_PROP_FLOATING].priority == 50);
}

static void test_priority_overrides(void)
{
    /* 数组靠后但 priority 更高 → 赢 */
    struct woodland_window_rule rules[2] = {0};
    rules[0] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    rules[0].priority = 10;
    rules[0].effects.floating = WOODLAND_TRI_TRUE;

    rules[1] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    rules[1].priority = 900;
    rules[1].effects.floating = WOODLAND_TRI_FALSE;

    struct woodland_view_policy p;
    struct woodland_rule_view_info info = base_info();
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 2);
    woodland_rule_evaluate(&set, &info, &p);

    assert(p.floating == WOODLAND_TRI_FALSE);
    assert(p.source[WOODLAND_POLICY_PROP_FLOATING].rule_index == 1);
    assert(p.source[WOODLAND_POLICY_PROP_FLOATING].priority == 900);

    /* 负数 priority 也合法（范围 -1000..1000） */
    struct woodland_window_rule neg[2] = {0};
    neg[0] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    neg[0].priority = -5;
    neg[0].effects.fullscreen = WOODLAND_TRI_TRUE;
    neg[1] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    neg[1].priority = WOODLAND_RULE_PRIORITY_MIN;
    neg[1].effects.fullscreen = WOODLAND_TRI_FALSE;
    woodland_rule_set_init(&set, neg, 2);
    woodland_rule_evaluate(&set, &info, &p);
    assert(p.fullscreen == WOODLAND_TRI_TRUE);
    assert(p.source[WOODLAND_POLICY_PROP_FULLSCREEN].rule_index == 0);
}

static void test_decoration_roundtrip(void)
{
    /*
     * decoration 不是三态，但走同一个"逐属性合并"通道（int 载体，0 = 未设置）。
     * 这里断言四个取值往返无损。
     */
    struct woodland_window_rule rules[1] = {0};
    rules[0] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    rules[0].effects.decoration = WOODLAND_RULE_DECO_CLIENT;

    struct woodland_view_policy p;
    struct woodland_rule_view_info info = base_info();
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 1);

    woodland_rule_evaluate(&set, &info, &p);
    assert(p.decoration == WOODLAND_RULE_DECO_CLIENT);
    assert(p.source[WOODLAND_POLICY_PROP_DECORATION].rule_index == 0);

    rules[0].effects.decoration = WOODLAND_RULE_DECO_SERVER;
    woodland_rule_evaluate(&set, &info, &p);
    assert(p.decoration == WOODLAND_RULE_DECO_SERVER);

    /* NONE 与前三个值走同一条合并通道，往返无损 */
    rules[0].effects.decoration = WOODLAND_RULE_DECO_NONE;
    woodland_rule_evaluate(&set, &info, &p);
    assert(p.decoration == WOODLAND_RULE_DECO_NONE);
    assert(p.source[WOODLAND_POLICY_PROP_DECORATION].rule_index == 0);
    /* explain 带 view 快照头和每个属性一行，512 字节会把 decoration 行截掉 */
    char buf[2048];
    woodland_rule_explain(&set, &info, &p, buf, sizeof(buf));
    assert(strstr(buf, "decoration") != NULL && strstr(buf, "none") != NULL);

    /* UNSET 的 decoration 不参与竞争 */
    rules[0].effects.decoration = WOODLAND_RULE_DECO_UNSET;
    woodland_rule_evaluate(&set, &info, &p);
    assert(p.decoration == WOODLAND_RULE_DECO_UNSET);
    assert(p.source[WOODLAND_POLICY_PROP_DECORATION].rule_index == -1);
}

static void test_matched_cap(void)
{
    /* matched[] 只有 WOODLAND_POLICY_MAX_MATCHED 个槽，溢出不许写越界 */
    enum { N = WOODLAND_POLICY_MAX_MATCHED + 8 };
    struct woodland_window_rule rules[N];
    for (int i = 0; i < N; i++) {
        rules[i] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
        rules[i].priority = i; /* 逐个升高，最终赢家是最后一条 */
        rules[i].effects.floating = WOODLAND_TRI_TRUE;
    }

    struct woodland_view_policy p;
    struct woodland_rule_view_info info = base_info();
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, N);
    woodland_rule_evaluate(&set, &info, &p);

    assert(p.any_matched);
    assert(p.matched_count == WOODLAND_POLICY_MAX_MATCHED);
    /* 合并本身不受上限影响：赢家仍是 priority 最大的那条 */
    assert(p.source[WOODLAND_POLICY_PROP_FLOATING].rule_index == N - 1);
}

static void test_no_match(void)
{
    struct woodland_window_rule rules[1] = {0};
    rules[0] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    rules[0].match.app_id = is("org.other.App");
    rules[0].effects.floating = WOODLAND_TRI_TRUE;

    struct woodland_view_policy p;
    struct woodland_rule_view_info info = base_info();
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 1);
    woodland_rule_evaluate(&set, &info, &p);

    assert(!p.any_matched);
    assert(p.matched_count == 0);
    assert(p.floating == WOODLAND_TRI_UNSET);
    assert(p.source[WOODLAND_POLICY_PROP_FLOATING].rule_index == -1);
}

/* ==================== explain ==================== */

static void test_explain(void)
{
    struct woodland_window_rule rules[2] = {0};
    rules[0] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    rules[0].name = "float-dialogs";
    rules[0].priority = 10;
    rules[0].effects.floating = WOODLAND_TRI_TRUE;

    rules[1] = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;
    rules[1].name = "no-decoration";
    rules[1].priority = 20;
    rules[1].effects.decoration = WOODLAND_RULE_DECO_SERVER;

    struct woodland_rule_view_info info = base_info();
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 2);

    struct woodland_view_policy p;
    woodland_rule_evaluate(&set, &info, &p);

    char buf[1024];
    size_t n = woodland_rule_explain(&set, &info, &p, buf, sizeof(buf));
    assert(n > 0);
    assert(n == strlen(buf));
    assert(n < sizeof(buf));
    /* 两个属性名都应出现，且带上来源规则名 */
    assert(strstr(buf, "floating") != NULL);
    assert(strstr(buf, "decoration") != NULL);
    assert(strstr(buf, "float-dialogs") != NULL);
    assert(strstr(buf, "no-decoration") != NULL);

    /* 截断：极小的 buffer 也不能越界，返回长度必须 < buflen */
    char tiny[8];
    memset(tiny, 0, sizeof(tiny));
    size_t m = woodland_rule_explain(&set, &info, &p, tiny, sizeof(tiny));
    assert(m < sizeof(tiny));

    /* 空规则集：不虚构来源 */
    struct woodland_rule_set empty = { 0 };
    struct woodland_view_policy pe;
    woodland_rule_evaluate(&empty, &info, &pe);
    n = woodland_rule_explain(&empty, &info, &pe, buf, sizeof(buf));
    assert(strstr(buf, "float-dialogs") == NULL);
}

/* ==================== 名字表 ==================== */

static void test_names(void)
{
    for (int i = 0; i < WOODLAND_POLICY_PROP_COUNT; i++) {
        const char *name = woodland_policy_prop_name((enum woodland_policy_prop)i);
        assert(name != NULL);
        assert(name[0] != '\0');
    }
    assert(strcmp(woodland_policy_prop_name(WOODLAND_POLICY_PROP_FLOATING), "floating") == 0);
    assert(strcmp(woodland_policy_prop_name(WOODLAND_POLICY_PROP_DECORATION), "decoration") == 0);

    assert(strcmp(woodland_tri_name(WOODLAND_TRI_UNSET), "unset") == 0);
    assert(strcmp(woodland_tri_name(WOODLAND_TRI_FALSE), "false") == 0);
    assert(strcmp(woodland_tri_name(WOODLAND_TRI_TRUE), "true") == 0);
    assert(woodland_tri_name((enum woodland_tri)999) != NULL);

    /* 越界的 prop 不能返回 NULL（wctl 会直接打印它） */
    assert(woodland_policy_prop_name((enum woodland_policy_prop)999) != NULL);
}

static void test_tri_decode(void)
{
    struct woodland_tri_decode d = woodland_tri_decode(WOODLAND_TRI_UNSET);
    assert(!d.set && !d.value);

    d = woodland_tri_decode(WOODLAND_TRI_FALSE);
    assert(d.set && !d.value);

    d = woodland_tri_decode(WOODLAND_TRI_TRUE);
    assert(d.set && d.value);
}

static void test_set_init(void)
{
    struct woodland_window_rule rules[3] = {0};
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 3);
    assert(set.rules == rules);
    assert(set.count == 3);

    woodland_rule_set_init(&set, NULL, 0);
    assert(set.rules == NULL);
    assert(set.count == 0);
}

/* ==================== 评审回归：op 写了但没给 value ==================== */

/*
 * 曾经返回 true（视为"未参与"）。这会让一条残缺规则——op 写对了、值忘了填——
 * 命中所有窗口，是最坏的失败模式：越写错越"生效"。
 */
static void test_match_op_without_value(void)
{
    struct woodland_rule_view_info info = base_info();

    struct woodland_window_rule r = WOODLAND_RULE_DEFAULT;
    r.match.app_id = (struct woodland_rule_match_string){ .op = WOODLAND_MATCH_IS,
                                                          .value = NULL };
    assert(!woodland_rule_match_one(&r, &info));

    r.match.app_id = (struct woodland_rule_match_string){ .op = WOODLAND_MATCH_GLOB,
                                                          .value = NULL };
    assert(!woodland_rule_match_one(&r, &info));

    /* 即使 info 那边也是 NULL，也不能因为"两边都空"而误判为匹配 */
    struct woodland_rule_view_info bare = { 0 };
    r.match.x11_class = (struct woodland_rule_match_string){ .op = WOODLAND_MATCH_IS,
                                                             .value = NULL };
    assert(!woodland_rule_match_one(&r, &bare));
}

/* ==================== 评审回归：glob 的 []a] 与空集 ==================== */

static void test_glob_leading_bracket(void)
{
    /* POSIX 惯例：']' 紧跟 '[' 时按字面量，`[]a]` 匹配 ']' 或 'a' */
    assert(woodland_rule_glob_match("[]a]", "]"));
    assert(woodland_rule_glob_match("[]a]", "a"));
    assert(!woodland_rule_glob_match("[]a]", "b"));

    /* `[]` 中的 ']' 之后立刻闭集：空集——不匹配任何字符，也不匹配空串 */
    assert(!woodland_rule_glob_match("[]", "]"));
    assert(!woodland_rule_glob_match("[]", "a"));
    assert(!woodland_rule_glob_match("[]", ""));

    /* 带否定前缀的字面量 ']'：`[!]]` 匹配除 ']' 外的任意单字符 */
    assert(!woodland_rule_glob_match("[!]]", "]"));
    assert(woodland_rule_glob_match("[!]]", "a"));

    /* 现有的中括号语义不能被这次修改破坏 */
    assert(woodland_rule_glob_match("[abc]", "b"));
    assert(!woodland_rule_glob_match("[abc]", "d"));
    assert(woodland_rule_glob_match("[a-c]x", "bx"));
}

/* ==================== 评审回归：matched_total 与截断说明 ==================== */

static void test_matched_total(void)
{
    /*
     * 超过 MAX_MATCHED 时 matched[] 截断，但 matched_total 必须反映真实条数：
     * explain 靠它说清"还有多少条没列出来"，否则运维会以为就命中这么多。
     */
    const size_t N = WOODLAND_POLICY_MAX_MATCHED + 5;
    struct woodland_window_rule *rules = calloc(N, sizeof(*rules));
    assert(rules);
    for (size_t i = 0; i < N; i++) {
        rules[i].enabled = true;
        rules[i].events = WOODLAND_RULE_ON_FIRST_MAP;
    }
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, N);

    struct woodland_rule_view_info info = base_info();
    struct woodland_view_policy policy;
    woodland_rule_evaluate(&set, &info, &policy);

    assert(policy.matched_count == WOODLAND_POLICY_MAX_MATCHED);
    assert(policy.matched_total == N);
    assert(policy.any_matched);

    char buf[2048];
    woodland_rule_explain(&set, &info, &policy, buf, sizeof(buf));
    assert(strstr(buf, "truncated"));
    assert(strstr(buf, "MAX_MATCHED"));

    free(rules);
}

/* ==================== 评审回归：explain 的截断与 info ==================== */

static void test_explain_truncation_is_safe(void)
{
    /*
     * 旧的 APPEND 宏在截断后继续算 `buf + used`，used 已经超过 buflen，
     * 指针落在缓冲区之外——形式上是 UB（把越界指针传给 snprintf 本身就不合法，
     * 哪怕 size=0）。
     *
     * 诚实地说：实测 glibc + ASan 下旧写法并不崩（size=0 时 glibc 不解引用
     * 指针），所以这条用例**钉不住那个 UB 本身**，它钉的是可观察行为：
     * 无论缓冲区多小，返回值都在 len 以内、结尾 NUL 一定落在缓冲区内。
     * 修复的理由是"别依赖实现细节"，而不是"现在会崩"。
     */
    struct woodland_window_rule rules[2] = {
        { .name = "wide-rule", .enabled = true, .events = WOODLAND_RULE_ON_FIRST_MAP,
          .effects = { .floating = WOODLAND_TRI_TRUE } },
        { .name = "another", .enabled = true, .events = WOODLAND_RULE_ON_FIRST_MAP,
          .effects = { .always_on_top = WOODLAND_TRI_TRUE } },
    };
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 2);

    struct woodland_rule_view_info info = base_info();
    struct woodland_view_policy policy;
    woodland_rule_evaluate(&set, &info, &policy);

    for (size_t len = 1; len <= 512; len++) {
        char *buf = malloc(len);
        assert(buf);
        memset(buf, 'X', len);
        size_t n = woodland_rule_explain(&set, &info, &policy, buf, len);
        /* 返回值恒为 (len - 1) 以内，且结尾 NUL 一定在缓冲区里 */
        assert(n < len);
        assert(buf[n] == '\0');
        free(buf);
    }

    /* info 为 NULL 时也不能崩（只是少打几行快照） */
    char small[64];
    woodland_rule_explain(&set, NULL, &policy, small, sizeof(small));
    assert(strstr(small, "matched"));
}

static void test_explain_reports_view(void)
{
    struct woodland_window_rule rule = WOODLAND_RULE_DEFAULT;
    rule.match.app_id = is("org.example.App");
    rule.effects.floating = WOODLAND_TRI_TRUE;
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, &rule, 1);

    struct woodland_rule_view_info info = base_info();
    struct woodland_view_policy policy;
    woodland_rule_evaluate(&set, &info, &policy);

    char buf[2048];
    woodland_rule_explain(&set, &info, &policy, buf, sizeof(buf));
    /* 没打出快照，运维无法判断"0 命中"是规则写错还是字段本来就是空 */
    assert(strstr(buf, "org.example.App"));
    assert(strstr(buf, "backend=wayland"));
    assert(strstr(buf, "matched 1 rule(s)"));
}

/* ==================== 评审回归：policy reset ==================== */

static void test_policy_reset(void)
{
    struct woodland_view_policy policy;
    memset(&policy, 0xff, sizeof(policy)); /* 故意弄脏 */

    woodland_view_policy_reset(&policy);
    assert(policy.floating == WOODLAND_TRI_UNSET);
    assert(policy.maximized == WOODLAND_TRI_UNSET);
    assert(policy.decoration == WOODLAND_RULE_DECO_UNSET);
    assert(policy.matched_count == 0);
    assert(policy.matched_total == 0);
    assert(!policy.any_matched);
    for (int i = 0; i < WOODLAND_POLICY_PROP_COUNT; i++) {
        assert(policy.source[i].rule_index == -1);
        assert(policy.source[i].priority == 0);
    }

    /* NULL 安全 */
    woodland_view_policy_reset(NULL);
}

/* ==================== 加载期校验 ==================== */

static size_t count_problems = 0;
static enum woodland_rule_error last_error = WOODLAND_RULE_ERROR_NONE;
static char last_field[64];

static void problem_cb(size_t index, enum woodland_rule_error error, const char *field,
                       void *data)
{
    (void)index;
    (void)data;
    count_problems++;
    last_error = error;
    snprintf(last_field, sizeof(last_field), "%s", field ? field : "(null)");
}

static void test_validate(void)
{
    const char *field = NULL;

    /* 基线：一条最朴素的规则必须通过 */
    struct woodland_window_rule ok = WOODLAND_RULE_DEFAULT;
    ok.match.app_id = is("org.example.App");
    assert(woodland_rule_validate(&ok, &field) == WOODLAND_RULE_ERROR_NONE);

    /* events == 0：规则永不触发 */
    struct woodland_window_rule no_events = WOODLAND_RULE_DEFAULT;
    no_events.events = 0;
    assert(woodland_rule_validate(&no_events, &field) ==
           WOODLAND_RULE_ERROR_EVENTS_EMPTY);
    assert(strcmp(field, "events") == 0);

    /* 未定义的事件位 */
    struct woodland_window_rule bad_events = WOODLAND_RULE_DEFAULT;
    bad_events.events = 1u << 7;
    assert(woodland_rule_validate(&bad_events, &field) ==
           WOODLAND_RULE_ERROR_EVENTS_UNKNOWN);

    /* 占位的 apply 值不得静默按 INITIAL 执行 */
    struct woodland_window_rule bad_apply = WOODLAND_RULE_DEFAULT;
    bad_apply.apply = WOODLAND_RULE_APPLY_DYNAMIC;
    assert(woodland_rule_validate(&bad_apply, &field) ==
           WOODLAND_RULE_ERROR_APPLY_UNSUPPORTED);
    assert(strcmp(field, "apply") == 0);

    /* priority 越界（MIN/MAX 宏此前从未被检查过） */
    struct woodland_window_rule bad_prio = WOODLAND_RULE_DEFAULT;
    bad_prio.priority = WOODLAND_RULE_PRIORITY_MAX + 1;
    assert(woodland_rule_validate(&bad_prio, &field) ==
           WOODLAND_RULE_ERROR_PRIORITY_RANGE);
    bad_prio.priority = WOODLAND_RULE_PRIORITY_MIN - 1;
    assert(woodland_rule_validate(&bad_prio, &field) ==
           WOODLAND_RULE_ERROR_PRIORITY_RANGE);
    bad_prio.priority = WOODLAND_RULE_PRIORITY_MAX;
    assert(woodland_rule_validate(&bad_prio, &field) == WOODLAND_RULE_ERROR_NONE);

    /* op 无 value / value 无 op：两种都是配置错误，都要报 */
    struct woodland_window_rule no_value = WOODLAND_RULE_DEFAULT;
    no_value.match.title = (struct woodland_rule_match_string){ .op = WOODLAND_MATCH_GLOB };
    assert(woodland_rule_validate(&no_value, &field) ==
           WOODLAND_RULE_ERROR_MATCH_OP_NO_VALUE);
    assert(strcmp(field, "match.title") == 0);

    struct woodland_window_rule no_op = WOODLAND_RULE_DEFAULT;
    no_op.match.x11_class = (struct woodland_rule_match_string){ .value = "Steam" };
    assert(woodland_rule_validate(&no_op, &field) ==
           WOODLAND_RULE_ERROR_MATCH_VALUE_NO_OP);
    assert(strcmp(field, "match.x11_class") == 0);

    struct woodland_window_rule no_op_role = WOODLAND_RULE_DEFAULT;
    no_op_role.match.x11_role = (struct woodland_rule_match_string){ .value = "PopupMenu" };
    assert(woodland_rule_validate(&no_op_role, &field) ==
           WOODLAND_RULE_ERROR_MATCH_VALUE_NO_OP);
    assert(strcmp(field, "match.x11_role") == 0);

    /*
     * xdg-toplevel-tag 是通用协议：第三方 tag 与 glob 都合法。只有"精确匹配
     * org.deepin.treeland. 前缀却不是已归类三者之一"才报错（疑似拼写错误）。
     */
    struct woodland_window_rule tag_rule = WOODLAND_RULE_DEFAULT;
    tag_rule.match.tag = is("org.deepin.treeland.snap-masl");
    assert(woodland_rule_validate(&tag_rule, &field) ==
           WOODLAND_RULE_ERROR_TAG_KIND_MISMATCH);
    assert(strcmp(field, "match.tag") == 0);
    tag_rule.match.tag = is("org.deepin.treeland.snap-mask");
    assert(woodland_rule_validate(&tag_rule, &field) == WOODLAND_RULE_ERROR_NONE);
    /* 第三方 tag：任何应用都能设，按它写规则是协议的主要用途 */
    tag_rule.match.tag = is("com.example.settings");
    assert(woodland_rule_validate(&tag_rule, &field) == WOODLAND_RULE_ERROR_NONE);
    /* glob 一律不校验字面量：既包括 treeland 前缀，也包括任意模式 */
    tag_rule.match.tag = glob("org.deepin.treeland.*");
    assert(woodland_rule_validate(&tag_rule, &field) == WOODLAND_RULE_ERROR_NONE);
    tag_rule.match.tag = glob("*snap-mask");
    assert(woodland_rule_validate(&tag_rule, &field) == WOODLAND_RULE_ERROR_NONE);
    /* woodland_tag_is_known 本身：三个已归类值为真，其余（含 NULL）为假 */
    assert(woodland_tag_is_known("org.deepin.treeland.privileged-overlay"));
    assert(woodland_tag_is_known("org.deepin.treeland.im-candidate-panel"));
    assert(woodland_tag_is_known("org.deepin.treeland.snap-mask"));
    assert(!woodland_tag_is_known("com.example.settings"));
    assert(!woodland_tag_is_known(NULL));

    /* 几何：给了尺寸但不是正数 */
    struct woodland_window_rule bad_geo = WOODLAND_RULE_DEFAULT;
    bad_geo.effects.geometry.width_set = true;
    bad_geo.effects.geometry.width = 0;
    assert(woodland_rule_validate(&bad_geo, &field) ==
           WOODLAND_RULE_ERROR_GEOMETRY_NONPOS);
    bad_geo.effects.geometry.width = 800;
    assert(woodland_rule_validate(&bad_geo, &field) == WOODLAND_RULE_ERROR_NONE);
}

static void test_validate_set(void)
{
    struct woodland_window_rule rules[4] = {
        { .name = "a", .enabled = true, .events = WOODLAND_RULE_ON_FIRST_MAP },
        { .name = "a", .enabled = true, .events = WOODLAND_RULE_ON_FIRST_MAP }, /* 重名 */
        { .name = "c", .enabled = true, .events = 0 },                          /* 无事件 */
        { .name = "d", .enabled = true, .events = WOODLAND_RULE_ON_FIRST_MAP },
    };
    struct woodland_rule_set set;
    woodland_rule_set_init(&set, rules, 4);

    count_problems = 0;
    size_t n = woodland_rule_set_validate(&set, problem_cb, NULL);
    assert(n == 2); /* 重名 + events==0 */
    assert(n == count_problems);

    /* 回调可以不传（只要计数） */
    assert(woodland_rule_set_validate(&set, NULL, NULL) == 2);

    /* 空集合合法 */
    woodland_rule_set_init(&set, NULL, 0);
    assert(woodland_rule_set_validate(&set, problem_cb, NULL) == 0);

    /* 错误码名都要有稳定输出 */
    for (int e = 0; e < WOODLAND_RULE_ERROR_COUNT; e++) {
        const char *name = woodland_rule_error_name((enum woodland_rule_error)e);
        assert(name && *name && strcmp(name, "?") != 0);
    }
}

int main(void)
{
    test_glob();
    test_match_metadata();
    test_match_case_folding();
    test_match_type_and_parent();
    test_match_state();
    test_match_events();
    test_evaluate_empty();
    test_unset_does_not_compete();
    test_same_priority_first_wins();
    test_priority_overrides();
    test_decoration_roundtrip();
    test_matched_cap();
    test_no_match();
    test_explain();
    test_names();
    test_tri_decode();
    test_set_init();
    test_match_op_without_value();
    test_glob_leading_bracket();
    test_matched_total();
    test_explain_truncation_is_safe();
    test_explain_reports_view();
    test_policy_reset();
    test_validate();
    test_validate_set();

    puts("test_window_rules: ok");
    return 0;
}
