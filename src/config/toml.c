// SPDX-License-Identifier: GPL-2.0-only
#include "toml.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool is_value_delim(char c)
{
    return c == '\0' || isspace((unsigned char)c) || c == ',' || c == ']' || c == '#';
}

static bool is_valid_key(const char *s, bool allow_dot)
{
    if (!s || !*s) {
        return false;
    }
    bool prev_dot = true; /* 禁止前导 '.' */
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '.') {
            if (!allow_dot || prev_dot) {
                return false;
            }
            prev_dot = true;
        } else if (isalnum(*p) || *p == '_' || *p == '-') {
            prev_dot = false;
        } else {
            return false;
        }
    }
    return !prev_dot; /* 禁止尾随 '.' */
}

static bool is_forbidden_string_ctrl(unsigned char ch)
{
    return (ch < 0x20 && ch != '\t') || ch == 0x7f;
}

static void set_err(char *errbuf, size_t errbuf_len, const char *fmt, int line, const char *msg)
{
    if (errbuf && errbuf_len > 0) {
        snprintf(errbuf, errbuf_len, "line %d: %s", line, msg ? msg : fmt);
    }
}

static char *skip_ws(char *p)
{
    while (*p && (*p == ' ' || *p == '\t')) {
        p++;
    }
    return p;
}

static void trim_right(char *p)
{
    size_t len = strlen(p);
    while (len > 0 &&
           (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n')) {
        p[--len] = '\0';
    }
}

static void toml_free_value(struct toml_value *v)
{
    if (!v) {
        return;
    }
    if (v->type == TOML_STRING) {
        free(v->s);
        v->s = NULL;
    } else if (v->type == TOML_ARRAY) {
        for (size_t i = 0; i < v->arr.count; i++) {
            toml_free_value(&v->arr.items[i]);
        }
        free(v->arr.items);
        v->arr.items = NULL;
        v->arr.count = 0;
    }
}

static void toml_free_nodes(struct toml_node *node)
{
    while (node) {
        struct toml_node *next = node->next;
        free(node->key);
        toml_free_value(&node->val);
        free(node);
        node = next;
    }
}

static void toml_free_table(struct toml_table *tbl)
{
    if (!tbl) {
        return;
    }
    free(tbl->name);
    toml_free_nodes(tbl->nodes);
    free(tbl);
}

void toml_free(struct toml_doc *doc)
{
    if (!doc) {
        return;
    }
    toml_free_table(doc->root);
    struct toml_table *t = doc->tables;
    while (t) {
        struct toml_table *next = t->next;
        toml_free_table(t);
        t = next;
    }
    free(doc);
}

static struct toml_table *toml_create_table(const char *name, bool is_array_elem, int line)
{
    struct toml_table *t = calloc(1, sizeof(*t));
    if (!t) {
        return NULL;
    }
    if (name) {
        t->name = strdup(name);
        if (!t->name) {
            free(t);
            return NULL;
        }
    }
    t->is_array_elem = is_array_elem;
    t->line = line;
    return t;
}

struct toml_table *toml_find_table(const struct toml_doc *doc, const char *name)
{
    if (!doc || !name) {
        return NULL;
    }
    for (struct toml_table *t = doc->tables; t; t = t->next) {
        if (t->name && strcmp(t->name, name) == 0) {
            return t;
        }
    }
    return NULL;
}

struct toml_table *toml_next_table(const struct toml_table *tbl, const char *name)
{
    if (!tbl || !name) {
        return NULL;
    }
    for (struct toml_table *t = tbl->next; t; t = t->next) {
        if (t->name && strcmp(t->name, name) == 0) {
            return t;
        }
    }
    return NULL;
}

const struct toml_value *toml_get(const struct toml_table *tbl, const char *key)
{
    if (!tbl || !key) {
        return NULL;
    }
    for (struct toml_node *n = tbl->nodes; n; n = n->next) {
        if (strcmp(n->key, key) == 0) {
            return &n->val;
        }
    }
    return NULL;
}

const char *toml_get_string(const struct toml_table *tbl, const char *key, const char *def)
{
    const struct toml_value *v = toml_get(tbl, key);
    return (v && v->type == TOML_STRING) ? v->s : def;
}

int64_t toml_get_int(const struct toml_table *tbl, const char *key, int64_t def)
{
    const struct toml_value *v = toml_get(tbl, key);
    return (v && v->type == TOML_INT) ? v->i : def;
}

double toml_get_float(const struct toml_table *tbl, const char *key, double def)
{
    const struct toml_value *v = toml_get(tbl, key);
    if (!v) {
        return def;
    }
    if (v->type == TOML_FLOAT) {
        return v->d;
    }
    if (v->type == TOML_INT) {
        return (double)v->i;
    }
    return def;
}

bool toml_get_bool(const struct toml_table *tbl, const char *key, bool def)
{
    const struct toml_value *v = toml_get(tbl, key);
    return (v && v->type == TOML_BOOL) ? v->b : def;
}

/* 解析双引号转义字符串 */
static char *parse_quoted_string(const char *src, const char **endpos)
{
    if (*src != '"') {
        return NULL;
    }
    src++; // 跳过起始 '"'
    size_t cap = 32;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        return NULL;
    }

    while (*src && *src != '"') {
        char ch = *src++;
        if (is_forbidden_string_ctrl((unsigned char)ch)) {
            free(buf);
            return NULL;
        }
        if (ch == '\\') {
            if (!*src) {
                free(buf);
                return NULL;
            }
            char esc = *src++;
            switch (esc) {
            case '"':
                ch = '"';
                break;
            case '\\':
                ch = '\\';
                break;
            case 'b':
                ch = '\b';
                break;
            case 'f':
                ch = '\f';
                break;
            case 'n':
                ch = '\n';
                break;
            case 't':
                ch = '\t';
                break;
            case 'r':
                ch = '\r';
                break;
            default:
                free(buf);
                return NULL;
            }
        }
        if (len + 1 >= cap) {
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) {
                free(buf);
                return NULL;
            }
            buf = nb;
        }
        buf[len++] = ch;
    }

    if (*src != '"') {
        free(buf);
        return NULL; // 未闭合字符串
    }
    src++; // 跳过结束 '"'
    buf[len] = '\0';
    if (endpos) {
        *endpos = src;
    }
    return buf;
}

/* 解析字面量单引号字符串 */
static char *parse_literal_string(const char *src, const char **endpos)
{
    if (*src != '\'') {
        return NULL;
    }
    src++;
    const char *start = src;
    while (*src && *src != '\'') {
        if (is_forbidden_string_ctrl((unsigned char)*src)) {
            return NULL;
        }
        src++;
    }
    if (*src != '\'') {
        return NULL;
    }
    size_t len = (size_t)(src - start);
    char *buf = malloc(len + 1);
    if (!buf) {
        return NULL;
    }
    memcpy(buf, start, len);
    buf[len] = '\0';
    src++;
    if (endpos) {
        *endpos = src;
    }
    return buf;
}

/* 单个值解析 */
static bool parse_value(const char *src, struct toml_value *out, const char **endpos, int depth)
{
    while (*src == ' ' || *src == '\t') {
        src++;
    }
    if (!*src) {
        return false;
    }

    /* 1. 字符串 */
    if (*src == '"') {
        char *s = parse_quoted_string(src, endpos);
        if (!s) {
            return false;
        }
        out->type = TOML_STRING;
        out->s = s;
        return true;
    }
    if (*src == '\'') {
        char *s = parse_literal_string(src, endpos);
        if (!s) {
            return false;
        }
        out->type = TOML_STRING;
        out->s = s;
        return true;
    }

    /* 2. 数组 [item, item] */
    if (*src == '[') {
        if (depth >= TOML_MAX_DEPTH) {
            return false;
        }
        src++; // 跳过 '['
        size_t cap = 4;
        size_t count = 0;
        struct toml_value *items = malloc(cap * sizeof(*items));
        if (!items) {
            return false;
        }

        while (true) {
            while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') {
                src++;
            }
            if (*src == ']') {
                src++;
                break;
            }
            if (!*src || count >= TOML_MAX_ARRAY_ITEMS) {
                for (size_t i = 0; i < count; i++) {
                    toml_free_value(&items[i]);
                }
                free(items);
                return false;
            }
            struct toml_value val = {0};
            const char *next_pos = NULL;
            if (!parse_value(src, &val, &next_pos, depth + 1)) {
                for (size_t i = 0; i < count; i++) {
                    toml_free_value(&items[i]);
                }
                free(items);
                return false;
            }
            if (count >= cap) {
                cap *= 2;
                struct toml_value *ni = realloc(items, cap * sizeof(*ni));
                if (!ni) {
                    toml_free_value(&val);
                    for (size_t i = 0; i < count; i++) {
                        toml_free_value(&items[i]);
                    }
                    free(items);
                    return false;
                }
                items = ni;
            }
            items[count++] = val;
            src = next_pos;
            while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') {
                src++;
            }
            if (*src == ',') {
                src++;
            } else if (*src == ']') {
                src++;
                break;
            } else {
                for (size_t i = 0; i < count; i++) {
                    toml_free_value(&items[i]);
                }
                free(items);
                return false;
            }
        }

        out->type = TOML_ARRAY;
        out->arr.items = items;
        out->arr.count = count;
        if (endpos) {
            *endpos = src;
        }
        return true;
    }

    /* 3. 布尔值 */
    if (strncmp(src, "true", 4) == 0 && is_value_delim(src[4])) {
        out->type = TOML_BOOL;
        out->b = true;
        if (endpos) {
            *endpos = src + 4;
        }
        return true;
    }
    if (strncmp(src, "false", 5) == 0 && is_value_delim(src[5])) {
        out->type = TOML_BOOL;
        out->b = false;
        if (endpos) {
            *endpos = src + 5;
        }
        return true;
    }

    /* 4. 数值 (整数或浮点数) */
    char *end = NULL;
    /* 检查是否含小数点或科学计数法 */
    const char *p = src;
    bool is_float = false;
    if (*p == '+' || *p == '-') {
        p++;
    }
    while (*p && (isdigit((unsigned char)*p) || *p == '.' || *p == 'e' || *p == 'E')) {
        if (*p == '.' || *p == 'e' || *p == 'E') {
            is_float = true;
        }
        p++;
    }

    if (is_float) {
        errno = 0;
        double d = strtod(src, &end);
        if (end != src && is_value_delim(*end) && isfinite(d)) {
            out->type = TOML_FLOAT;
            out->d = d;
            if (endpos) {
                *endpos = end;
            }
            return true;
        }
    } else {
        errno = 0;
        int64_t i = strtoll(src, &end, 0);
        if (end != src && errno != ERANGE && is_value_delim(*end)) {
            out->type = TOML_INT;
            out->i = i;
            if (endpos) {
                *endpos = end;
            }
            return true;
        }
    }

    return false;
}

/*
 * 取下一行：按单个 '\n' 切分，**空行也返回**（空串）。
 *
 * 不用 strtok_r：它把连续的分隔符当成一个，空行不产生 token，调用方数出来的
 * 行号就比文件里的实际行号小，而规则解析要靠行号在语义错误里定位到具体一行。
 * 原地把 '\n' 改成 '\0'，和 strtok_r 一样会修改 buffer。
 */
static char *next_line(char **cursor)
{
    char *start = *cursor;
    if (!start) {
        return NULL;
    }
    char *nl = strchr(start, '\n');
    if (nl) {
        /* CRLF：行尾的 '\r' 不属于内容，留着会让 `a = 1\r` 报"值后有多余字符" */
        if (nl > start && nl[-1] == '\r') {
            nl[-1] = '\0';
        }
        *nl = '\0';
        *cursor = nl + 1;
    } else {
        size_t len = strlen(start);
        if (len > 0 && start[len - 1] == '\r') {
            start[len - 1] = '\0';
        }
        *cursor = NULL; /* 最后一行（没有结尾换行）；之后再取就是 NULL */
    }
    return start;
}

#define TOML_TABLE_INDEX_THRESHOLD 16
#define TOML_TABLE_INDEX_CAP       (TOML_MAX_TABLES * 2)

_Static_assert((TOML_TABLE_INDEX_CAP & (TOML_TABLE_INDEX_CAP - 1)) == 0 &&
                   TOML_TABLE_INDEX_CAP > TOML_MAX_TABLES,
               "TOML_TABLE_INDEX_CAP must be a power of two greater than TOML_MAX_TABLES");

static uint32_t hash_table_name(const char *name)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

static struct toml_table *table_index_find(struct toml_table *const *index, const char *name)
{
    size_t mask = TOML_TABLE_INDEX_CAP - 1;
    size_t slot = hash_table_name(name) & mask;
    while (index[slot]) {
        if (strcmp(index[slot]->name, name) == 0) {
            return index[slot];
        }
        slot = (slot + 1) & mask;
    }
    return NULL;
}

/* 仅当同名表尚未入表时插入，确保与 toml_find_table() 一样总是返回首个同名表 */
static void table_index_insert_first(struct toml_table **index, struct toml_table *tbl)
{
    size_t mask = TOML_TABLE_INDEX_CAP - 1;
    size_t slot = hash_table_name(tbl->name) & mask;
    while (index[slot]) {
        if (strcmp(index[slot]->name, tbl->name) == 0) {
            return;
        }
        slot = (slot + 1) & mask;
    }
    index[slot] = tbl;
}

static bool table_index_ensure(struct toml_table ***index_ptr, const struct toml_doc *doc,
                               size_t table_count)
{
    if (*index_ptr || table_count < TOML_TABLE_INDEX_THRESHOLD) {
        return true;
    }
    struct toml_table **index = calloc(TOML_TABLE_INDEX_CAP, sizeof(*index));
    if (!index) {
        return false;
    }
    for (struct toml_table *t = doc->tables; t; t = t->next) {
        if (t->name) {
            table_index_insert_first(index, t);
        }
    }
    *index_ptr = index;
    return true;
}

struct toml_doc *toml_parse(const char *src, char *errbuf, size_t errbuf_len)
{
    if (!src) {
        set_err(errbuf, errbuf_len, NULL, 0, "source is null");
        return NULL;
    }
    if (strnlen(src, TOML_MAX_INPUT_BYTES + 1) > TOML_MAX_INPUT_BYTES) {
        set_err(errbuf, errbuf_len, NULL, 0, "input exceeds maximum size");
        return NULL;
    }

    struct toml_doc *doc = calloc(1, sizeof(*doc));
    if (!doc) {
        set_err(errbuf, errbuf_len, NULL, 0, "out of memory");
        return NULL;
    }
    doc->root = toml_create_table(NULL, false, 0);
    if (!doc->root) {
        set_err(errbuf, errbuf_len, NULL, 0, "out of memory");
        toml_free(doc);
        return NULL;
    }

    struct toml_table *current_tbl = doc->root;
    struct toml_table *tables_tail = NULL;
    struct toml_table **table_index = NULL;
    size_t table_count = 0;
    size_t node_count = 0;

    /* 复制一份用于按行切割处理 */
    char *content = strdup(src);
    if (!content) {
        set_err(errbuf, errbuf_len, NULL, 0, "out of memory");
        goto fail;
    }

    char *cursor = content;
    char *line = next_line(&cursor);
    int line_no = 0;

    while (line) {
        line_no++;
        char *p = skip_ws(line);

        /* 忽略注释和空行 */
        if (!*p || *p == '#') {
            line = next_line(&cursor);
            continue;
        }

        /* 1. 数组表 [[name]] */
        if (p[0] == '[' && p[1] == '[') {
            char *close_bracket = strstr(p + 2, "]]");
            if (!close_bracket) {
                set_err(errbuf, errbuf_len, NULL, line_no,
                        "malformed table array header (missing ']]')");
                goto fail;
            }
            char *after = skip_ws(close_bracket + 2);
            if (*after && *after != '#') {
                set_err(errbuf, errbuf_len, NULL, line_no,
                        "unexpected characters after table header");
                goto fail;
            }
            *close_bracket = '\0';
            char *tbl_name = skip_ws(p + 2);
            trim_right(tbl_name);
            if (!*tbl_name) {
                set_err(errbuf, errbuf_len, NULL, line_no, "empty table array name");
                goto fail;
            }
            if (!is_valid_key(tbl_name, true)) {
                set_err(errbuf, errbuf_len, NULL, line_no, "invalid table array name");
                goto fail;
            }
            if (table_count >= TOML_MAX_TABLES) {
                set_err(errbuf, errbuf_len, NULL, line_no, "too many tables");
                goto fail;
            }

            struct toml_table *new_tbl = toml_create_table(tbl_name, true, line_no);
            if (!new_tbl) {
                set_err(errbuf, errbuf_len, NULL, line_no, "out of memory");
                goto fail;
            }
            /* 追加到 doc->tables 尾部（O(1)） */
            if (!tables_tail) {
                doc->tables = new_tbl;
            } else {
                tables_tail->next = new_tbl;
            }
            tables_tail = new_tbl;
            if (table_index) {
                table_index_insert_first(table_index, new_tbl);
            }
            table_count++;
            current_tbl = new_tbl;
            line = next_line(&cursor);
            continue;
        }

        /* 2. 普通表 [name] */
        if (p[0] == '[') {
            char *close_bracket = strchr(p + 1, ']');
            if (!close_bracket) {
                set_err(errbuf, errbuf_len, NULL, line_no, "malformed table header (missing ']')");
                goto fail;
            }
            char *after = skip_ws(close_bracket + 1);
            if (*after && *after != '#') {
                set_err(errbuf, errbuf_len, NULL, line_no,
                        "unexpected characters after table header");
                goto fail;
            }
            *close_bracket = '\0';
            char *tbl_name = skip_ws(p + 1);
            trim_right(tbl_name);
            if (!*tbl_name) {
                set_err(errbuf, errbuf_len, NULL, line_no, "empty table name");
                goto fail;
            }
            if (!is_valid_key(tbl_name, true)) {
                set_err(errbuf, errbuf_len, NULL, line_no, "invalid table name");
                goto fail;
            }

            if (!table_index_ensure(&table_index, doc, table_count)) {
                set_err(errbuf, errbuf_len, NULL, line_no, "out of memory");
                goto fail;
            }
            /* 如果表已存在则复用，否则新建追加 */
            struct toml_table *existing = table_index ? table_index_find(table_index, tbl_name)
                                                      : toml_find_table(doc, tbl_name);
            if (existing && !existing->is_array_elem) {
                current_tbl = existing;
            } else {
                if (table_count >= TOML_MAX_TABLES) {
                    set_err(errbuf, errbuf_len, NULL, line_no, "too many tables");
                    goto fail;
                }
                struct toml_table *new_tbl = toml_create_table(tbl_name, false, line_no);
                if (!new_tbl) {
                    set_err(errbuf, errbuf_len, NULL, line_no, "out of memory");
                    goto fail;
                }
                if (!tables_tail) {
                    doc->tables = new_tbl;
                } else {
                    tables_tail->next = new_tbl;
                }
                tables_tail = new_tbl;
                if (table_index) {
                    table_index_insert_first(table_index, new_tbl);
                }
                table_count++;
                current_tbl = new_tbl;
            }
            line = next_line(&cursor);
            continue;
        }

        /* 3. 键值对 key = value */
        char *eq = strchr(p, '=');
        if (!eq) {
            set_err(errbuf, errbuf_len, NULL, line_no, "syntax error: expected '='");
            goto fail;
        }

        *eq = '\0';
        char *key = skip_ws(p);
        trim_right(key);
        if (!*key) {
            set_err(errbuf, errbuf_len, NULL, line_no, "empty key name");
            goto fail;
        }
        if (!is_valid_key(key, false)) {
            set_err(errbuf, errbuf_len, NULL, line_no, "invalid key name");
            goto fail;
        }

        char *val_str = skip_ws(eq + 1);
        struct toml_value val = {0};
        const char *endpos = NULL;
        if (!parse_value(val_str, &val, &endpos, 0)) {
            set_err(errbuf, errbuf_len, NULL, line_no, "malformed value expression");
            goto fail;
        }

        /* 校验值后是否有未闭合非法字符（除了空白或行尾注释） */
        if (endpos) {
            const char *trailing = skip_ws((char *)endpos);
            if (*trailing && *trailing != '#') {
                set_err(errbuf, errbuf_len, NULL, line_no, "unexpected characters after value");
                toml_free_value(&val);
                goto fail;
            }
        }

        if (node_count >= TOML_MAX_NODES) {
            set_err(errbuf, errbuf_len, NULL, line_no, "too many key-value entries");
            toml_free_value(&val);
            goto fail;
        }

        /* 挂载节点到当前表 */
        struct toml_node *node = calloc(1, sizeof(*node));
        if (!node) {
            set_err(errbuf, errbuf_len, NULL, line_no, "out of memory");
            toml_free_value(&val);
            goto fail;
        }
        node->key = strdup(key);
        if (!node->key) {
            set_err(errbuf, errbuf_len, NULL, line_no, "out of memory");
            free(node);
            toml_free_value(&val);
            goto fail;
        }
        node->val = val;
        node->line = line_no;

        /* 追加到 current_tbl->nodes 链表（O(1)） */
        if (!current_tbl->nodes_tail) {
            current_tbl->nodes = node;
        } else {
            current_tbl->nodes_tail->next = node;
        }
        current_tbl->nodes_tail = node;
        node_count++;

        line = next_line(&cursor);
    }

    free(table_index);
    free(content);
    return doc;

fail:
    free(table_index);
    free(content);
    toml_free(doc);
    return NULL;
}
