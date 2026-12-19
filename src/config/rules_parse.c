// SPDX-License-Identifier: GPL-2.0-only
/*
 * [[window_rule]] → struct woodland_window_rule。
 *
 * 这里只做"机械翻译 + 类型校验"：TOML 值 → C 字段，类型写错就带行号报错。
 * 语义校验（events 为空、priority 越界、op 没 value……）交给
 * woodland_rule_set_validate()，静态配置也走同一套，不在这里再抄一份。
 *
 * 不用 toml_get_bool/int/string(.., def)：它们把"键不存在"和"类型不对"都变成默认值，
 * 用户写了 `effect_floating = "yes"` 规则就无声失效。这里一律 toml_get() 后查 type。
 */
#include "config.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <wlr/util/log.h>

#include "toml.h"
#include "window_rules.h"
#include "woodland_config.h"

/* 一次解析一条规则用的上下文：错误一律带 "line N: [[window_rule]] #i (name)" 前缀 */
struct rule_ctx {
    const struct toml_table *tbl;
    struct woodland_rule_owned *owned;
    size_t index;
    bool failed;
};

static void ctx_error(struct rule_ctx *c, const char *key, const char *fmt, const char *got)
{
    const struct toml_node *n = NULL;
    for (const struct toml_node *it = c->tbl->nodes; it; it = it->next) {
        if (key && strcmp(it->key, key) == 0) {
            n = it;
            break;
        }
    }
    int line = n ? n->line : c->tbl->line;
    const char *name = c->owned->rule.name;
    wlr_log(WLR_ERROR, "config: line %d: [[window_rule]] #%zu%s%s%s: %s: ", line, c->index,
            name ? " (" : "", name ? name : "", name ? ")" : "", key ? key : "(rule)");
    wlr_log(WLR_ERROR, "config:   %s%s%s", fmt, got ? ", got " : "", got ? got : "");
    c->failed = true;
}

static const char *type_name(enum toml_type t)
{
    switch (t) {
    case TOML_STRING:
        return "string";
    case TOML_INT:
        return "int";
    case TOML_FLOAT:
        return "float";
    case TOML_BOOL:
        return "bool";
    case TOML_ARRAY:
        return "array";
    case TOML_TABLE:
        return "table";
    }
    return "?";
}

/* 字符串进池：规则里所有 const char * 都指向这里，销毁时一个循环 */
static const char *pool_add(struct rule_ctx *c, const char *s)
{
    char *dup = strdup(s);
    char **grown = dup ? realloc(c->owned->strings, (c->owned->nstrings + 1) * sizeof(char *)) : NULL;
    if (!grown) {
        free(dup);
        c->failed = true;
        return NULL;
    }
    c->owned->strings = grown;
    grown[c->owned->nstrings++] = dup;
    return dup;
}

/* 取类型为 want 的值；键不存在返回 NULL 且不是错误；类型不对报错并返回 NULL */
static const struct toml_value *get_typed(struct rule_ctx *c, const char *key, enum toml_type want)
{
    const struct toml_value *v = toml_get(c->tbl, key);
    if (!v) {
        return NULL;
    }
    if (v->type != want) {
        const char *expected = type_name(want);
        char buf[64];
        snprintf(buf, sizeof(buf), "expected %s", expected);
        ctx_error(c, key, buf, type_name(v->type));
        return NULL;
    }
    return v;
}

/*
 * 三态布尔：键不存在 = UNSET，写了 false = FALSE。
 * toml_get_bool(t, key, false) 会把这两者变成同一个值，而它们在规则里含义完全相反。
 */
static enum woodland_tri get_tri(struct rule_ctx *c, const char *key)
{
    const struct toml_value *v = get_typed(c, key, TOML_BOOL);
    if (!v) {
        return WOODLAND_TRI_UNSET;
    }
    return v->b ? WOODLAND_TRI_TRUE : WOODLAND_TRI_FALSE;
}

static const char *get_str(struct rule_ctx *c, const char *key)
{
    const struct toml_value *v = get_typed(c, key, TOML_STRING);
    return v ? pool_add(c, v->s) : NULL;
}

/* 枚举字符串：不认识的值报错并列出可选项，而不是静默当没写 */
static bool get_enum(struct rule_ctx *c, const char *key, const char *const *names, int n,
                     int *out)
{
    const struct toml_value *v = get_typed(c, key, TOML_STRING);
    if (!v) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        if (names[i] && strcmp(v->s, names[i]) == 0) {
            *out = i;
            return true;
        }
    }
    char got[96];
    snprintf(got, sizeof(got), "\"%s\"", v->s);
    ctx_error(c, key, "unknown value", got);
    return false;
}

/* 整数；写了但不是 int 报错。范围由 validate 或调用方管，这里只钳到 int32 */
static bool get_int(struct rule_ctx *c, const char *key, int32_t *out)
{
    const struct toml_value *v = get_typed(c, key, TOML_INT);
    if (!v) {
        return false;
    }
    if (v->i < INT32_MIN || v->i > INT32_MAX) {
        ctx_error(c, key, "integer out of int32 range", NULL);
        return false;
    }
    *out = (int32_t)v->i;
    return true;
}

/*
 * 字符串匹配条件：<field> + <field>_op（is / glob）+ <field>_glob（语法糖）。
 *
 * 只写 value 不写 op 时默认 is；只写 op 不写 value 交给 validate 报
 * MATCH_OP_NO_VALUE（它能定位到字段，这里就不重复判了）。
 */
static void parse_match_string(struct rule_ctx *c, const char *field,
                               struct woodland_rule_match_string *out)
{
    char key_op[64], key_glob[64];
    snprintf(key_op, sizeof(key_op), "%s_op", field);
    snprintf(key_glob, sizeof(key_glob), "%s_glob", field);

    const char *value = get_str(c, field);
    static const char *const ops[] = {NULL, "is", "glob"};
    int op = 0;
    bool has_op = get_enum(c, key_op, ops, 3, &op) && op != 0;

    const struct toml_value *g = get_typed(c, key_glob, TOML_BOOL);
    if (g && g->b) {
        if (has_op && op != WOODLAND_MATCH_GLOB) {
            ctx_error(c, key_glob, "conflicts with an explicit _op = \"is\"", NULL);
            return;
        }
        op = WOODLAND_MATCH_GLOB;
        has_op = true;
    }

    out->value = value;
    if (value && !has_op) {
        out->op = WOODLAND_MATCH_IS;
    } else if (has_op) {
        out->op = (enum woodland_rule_match_op)op;
    }
}

/* 白名单：未知键只打 INFO（多半是拼写错误），不拒绝整份配置 */
static const char *const known_keys[] = {
    "name", "priority", "enabled", "events", "apply",
    "match_app_id", "match_app_id_op", "match_app_id_glob",
    "match_title", "match_title_op", "match_title_glob",
    "match_tag", "match_tag_op", "match_tag_glob",
    "match_x11_class", "match_x11_class_op", "match_x11_class_glob",
    "match_x11_instance", "match_x11_instance_op", "match_x11_instance_glob",
    "match_x11_role", "match_x11_role_op", "match_x11_role_glob",
    "match_parent_app_id", "match_parent_app_id_op", "match_parent_app_id_glob",
    "match_type", "match_parent", "match_floating", "match_maximized",
    "match_fullscreen", "match_minimized", "match_workspace",
    "effect_floating", "effect_maximized", "effect_fullscreen", "effect_minimized",
    "effect_always_on_top", "effect_skip_taskbar", "effect_decoration",
    "effect_x", "effect_y", "effect_width", "effect_height", "effect_center",
    "effect_workspace", "effect_output", NULL,
};

static void warn_unknown_keys(const struct rule_ctx *c)
{
    for (const struct toml_node *n = c->tbl->nodes; n; n = n->next) {
        bool known = false;
        for (int i = 0; known_keys[i]; i++) {
            if (strcmp(n->key, known_keys[i]) == 0) {
                known = true;
                break;
            }
        }
        if (!known) {
            wlr_log(WLR_INFO,
                    "config: line %d: [[window_rule]] #%zu: unknown key \"%s\" (typo?), ignored",
                    n->line, c->index, n->key);
        }
    }
}

static void parse_events(struct rule_ctx *c, struct woodland_window_rule *r)
{
    const struct toml_value *v = get_typed(c, "events", TOML_ARRAY);
    if (!v) {
        return;
    }
    r->events = 0;
    for (size_t i = 0; i < v->arr.count; i++) {
        const struct toml_value *e = &v->arr.items[i];
        if (e->type != TOML_STRING) {
            ctx_error(c, "events", "expected array of strings", type_name(e->type));
            return;
        }
        if (strcmp(e->s, "first_map") == 0) {
            r->events |= WOODLAND_RULE_ON_FIRST_MAP;
        } else {
            char got[96];
            snprintf(got, sizeof(got), "\"%s\"", e->s);
            ctx_error(c, "events", "unknown event", got);
            return;
        }
    }
}

static void parse_one(struct rule_ctx *c)
{
    struct woodland_window_rule *r = &c->owned->rule;
    *r = (struct woodland_window_rule)WOODLAND_RULE_DEFAULT;

    r->name = get_str(c, "name");
    (void)get_int(c, "priority", &r->priority);
    const struct toml_value *en = get_typed(c, "enabled", TOML_BOOL);
    if (en) {
        r->enabled = en->b;
    }
    parse_events(c, r);
    static const char *const applies[] = {"initial", "dynamic", "force", "remember"};
    int ap = 0;
    if (get_enum(c, "apply", applies, 4, &ap)) {
        r->apply = (enum woodland_rule_apply)ap;
    }

    struct woodland_rule_match *m = &r->match;
    parse_match_string(c, "match_app_id", &m->app_id);
    parse_match_string(c, "match_title", &m->title);
    parse_match_string(c, "match_tag", &m->tag);
    parse_match_string(c, "match_x11_class", &m->x11_class);
    parse_match_string(c, "match_x11_instance", &m->x11_instance);
    parse_match_string(c, "match_x11_role", &m->x11_role);
    parse_match_string(c, "match_parent_app_id", &m->parent_app_id);
    /* 匹配父窗口 app_id 隐含"必须有父"（文档 §6.3） */
    static const char *const types[] = {"any", "xdg", "xwayland"};
    static const char *const parents[] = {"any", "required", "forbidden"};
    int e = 0;
    if (get_enum(c, "match_type", types, 3, &e)) {
        m->type = (enum woodland_rule_type)e;
    }
    if (get_enum(c, "match_parent", parents, 3, &e)) {
        m->parent = (enum woodland_rule_parent)e;
    }
    if (m->parent_app_id.op != WOODLAND_MATCH_NONE && m->parent == WOODLAND_RULE_PARENT_ANY) {
        m->parent = WOODLAND_RULE_PARENT_REQUIRED;
    }
    m->floating = get_tri(c, "match_floating");
    m->maximized = get_tri(c, "match_maximized");
    m->fullscreen = get_tri(c, "match_fullscreen");
    m->minimized = get_tri(c, "match_minimized");
    m->workspace_name = get_str(c, "match_workspace");

    struct woodland_rule_effects *f = &r->effects;
    f->floating = get_tri(c, "effect_floating");
    f->maximized = get_tri(c, "effect_maximized");
    f->fullscreen = get_tri(c, "effect_fullscreen");
    f->minimized = get_tri(c, "effect_minimized");
    f->always_on_top = get_tri(c, "effect_always_on_top");
    f->skip_taskbar = get_tri(c, "effect_skip_taskbar");
    static const char *const decos[] = {"unset", "server", "client", "none"};
    if (get_enum(c, "effect_decoration", decos, 4, &e)) {
        f->decoration = (enum woodland_rule_decoration)e;
    }

    struct woodland_rule_geometry *g = &f->geometry;
    g->x_set = get_int(c, "effect_x", &g->x);
    g->y_set = get_int(c, "effect_y", &g->y);
    g->width_set = get_int(c, "effect_width", &g->width);
    g->height_set = get_int(c, "effect_height", &g->height);
    const struct toml_value *ce = get_typed(c, "effect_center", TOML_BOOL);
    f->center = ce && ce->b;
    f->workspace_name = get_str(c, "effect_workspace");
    f->output_name = get_str(c, "effect_output");

    warn_unknown_keys(c);
}

static void owned_free(struct woodland_rule_owned *o)
{
    for (size_t i = 0; i < o->nstrings; i++) {
        free(o->strings[i]);
    }
    free(o->strings);
    free(o);
}

/* 校验回调：把 validate 的错误码接上行号，和类型错误同一种输出格式 */
struct validate_ctx {
    const struct toml_table *tbl;
    size_t index;
    const char *name;
};

static void on_problem(size_t index, enum woodland_rule_error error, const char *field, void *data)
{
    const struct validate_ctx *v = data;
    (void)index;
    wlr_log(WLR_ERROR, "config: line %d: [[window_rule]] #%zu%s%s%s: %s (%s)", v->tbl->line,
            v->index, v->name ? " (" : "", v->name ? v->name : "", v->name ? ")" : "",
            woodland_rule_error_name(error), field ? field : "-");
}

size_t woodland_config_parse_window_rules(const struct toml_doc *doc, struct woodland_config *cfg)
{
    if (!doc || !cfg) {
        return 0;
    }
    size_t index = 0, accepted = 0;
    for (const struct toml_table *t = toml_find_table(doc, "window_rule"); t;
         t = toml_next_table(t, "window_rule"), index++) {
        struct woodland_rule_owned *o = calloc(1, sizeof(*o));
        if (!o) {
            break;
        }
        struct rule_ctx c = {.tbl = t, .owned = o, .index = index};
        parse_one(&c);

        /* 单条语义校验：整条通过才收 */
        if (!c.failed) {
            struct woodland_rule_set one;
            woodland_rule_set_init(&one, &o->rule, 1);
            struct validate_ctx vc = {.tbl = t, .index = index, .name = o->rule.name};
            if (woodland_rule_set_validate(&one, on_problem, &vc) > 0) {
                c.failed = true;
            }
        }
        if (c.failed) {
            wlr_log(WLR_ERROR, "config: [[window_rule]] #%zu dropped (the whole rule)", index);
            owned_free(o);
            continue;
        }
        wl_list_insert(cfg->window_rules.prev, &o->link);
        accepted++;
    }

    /* 摊平：引擎吃数组。所有权仍在 cfg，rule_set 只借 */
    free(cfg->flat_rules);
    cfg->flat_rules = NULL;
    cfg->nwindow_rules = 0;
    if (accepted > 0) {
        cfg->flat_rules = calloc(accepted, sizeof(*cfg->flat_rules));
        if (cfg->flat_rules) {
            struct woodland_rule_owned *o;
            wl_list_for_each(o, &cfg->window_rules, link)
            {
                cfg->flat_rules[cfg->nwindow_rules++] = o->rule;
            }
        }
    }
    return accepted;
}

void woodland_config_free_window_rules(struct woodland_config *cfg)
{
    if (!cfg) {
        return;
    }
    struct woodland_rule_owned *o, *tmp;
    wl_list_for_each_safe(o, tmp, &cfg->window_rules, link)
    {
        wl_list_remove(&o->link);
        owned_free(o);
    }
    free(cfg->flat_rules);
    cfg->flat_rules = NULL;
    cfg->nwindow_rules = 0;
}
