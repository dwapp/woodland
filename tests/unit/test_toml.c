// SPDX-License-Identifier: GPL-2.0-only
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "toml.h"

static char *read_entire_file(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    assert(fseek(f, 0, SEEK_END) == 0);
    long sz = ftell(f);
    assert(sz >= 0);
    rewind(f);

    char *buf = malloc((size_t)sz + 1);
    assert(buf != NULL);
    size_t n = fread(buf, 1, (size_t)sz, f);
    assert(n == (size_t)sz);
    fclose(f);
    buf[n] = '\0';
    if (out_len) {
        *out_len = n;
    }
    return buf;
}

static void touch_value(const struct toml_value *v)
{
    assert(v != NULL);
    switch (v->type) {
    case TOML_STRING:
        assert(v->s != NULL);
        break;
    case TOML_INT:
    case TOML_FLOAT:
    case TOML_BOOL:
        break;
    case TOML_ARRAY:
        if (v->arr.count > 0) {
            assert(v->arr.items != NULL);
        }
        for (size_t i = 0; i < v->arr.count; i++) {
            touch_value(&v->arr.items[i]);
        }
        break;
    case TOML_TABLE:
        break;
    }
}

static void touch_table(const struct toml_table *tbl)
{
    assert(tbl != NULL);
    const struct toml_node *last = NULL;
    for (const struct toml_node *n = tbl->nodes; n; n = n->next) {
        assert(n->key != NULL);
        assert(n->line >= 1);
        touch_value(&n->val);
        last = n;
    }
    assert(tbl->nodes_tail == last);
}

static void touch_doc(const struct toml_doc *doc)
{
    assert(doc != NULL);
    assert(doc->root != NULL);
    touch_table(doc->root);
    for (const struct toml_table *t = doc->tables; t; t = t->next) {
        assert(t->name != NULL);
        assert(t->line >= 1);
        touch_table(t);
    }
}

static int cmp_str(const void *a, const void *b)
{
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static size_t list_toml_files(const char *dir_path, char ***out_names)
{
    DIR *dir = opendir(dir_path);
    assert(dir != NULL);

    char **names = NULL;
    size_t count = 0;
    size_t cap = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        size_t len = strlen(ent->d_name);
        if (len < 6 || strcmp(ent->d_name + len - 5, ".toml") != 0) {
            continue;
        }
        if (count >= cap) {
            cap = cap ? cap * 2 : 16;
            char **grown = realloc(names, cap * sizeof(*grown));
            assert(grown != NULL);
            names = grown;
        }
        names[count] = strdup(ent->d_name);
        assert(names[count] != NULL);
        count++;
    }
    closedir(dir);

    if (count > 1) {
        qsort(names, count, sizeof(*names), cmp_str);
    }
    *out_names = names;
    return count;
}

static void free_file_list(char **names, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        free(names[i]);
    }
    free(names);
}

static bool edge_expected_valid(const char *name)
{
    if (strcmp(name, "empty.toml") == 0 ||
        strcmp(name, "comments_only.toml") == 0 ||
        strcmp(name, "int64_limits.toml") == 0 ||
        strcmp(name, "float_extremes.toml") == 0 ||
        strcmp(name, "nested_arrays_max.toml") == 0) {
        return true;
    }
    if (strcmp(name, "nested_arrays_too_deep.toml") == 0 ||
        strcmp(name, "deep_unclosed_brackets.toml") == 0) {
        return false;
    }
    fprintf(stderr, "test_toml: unclassified edge corpus file: %s\n", name);
    assert(0);
    return false;
}

static void test_corpus_dir(const char *corpus_root)
{
    char dir_path[1024];
    char file_path[1280];
    char err[256];

    /* 1. valid/ */
    snprintf(dir_path, sizeof(dir_path), "%s/valid", corpus_root);
    char **names = NULL;
    size_t count = list_toml_files(dir_path, &names);
    assert(count > 0);
    for (size_t i = 0; i < count; i++) {
        snprintf(file_path, sizeof(file_path), "%s/%s", dir_path, names[i]);
        char *src = read_entire_file(file_path, NULL);
        err[0] = '\0';
        struct toml_doc *doc = toml_parse(src, err, sizeof(err));
        if (!doc) {
            fprintf(stderr, "valid corpus failed: %s (%s)\n", file_path, err);
            assert(0);
        }
        touch_doc(doc);
        toml_free(doc);
        free(src);
    }
    free_file_list(names, count);

    /* 2. invalid/ */
    snprintf(dir_path, sizeof(dir_path), "%s/invalid", corpus_root);
    count = list_toml_files(dir_path, &names);
    assert(count > 0);
    for (size_t i = 0; i < count; i++) {
        snprintf(file_path, sizeof(file_path), "%s/%s", dir_path, names[i]);
        char *src = read_entire_file(file_path, NULL);
        err[0] = '\0';
        struct toml_doc *doc = toml_parse(src, err, sizeof(err));
        if (doc) {
            fprintf(stderr, "invalid corpus unexpectedly accepted: %s\n", file_path);
            toml_free(doc);
            assert(0);
        }
        assert(err[0] != '\0');
        /* errbuf == NULL 也必须安全 */
        assert(toml_parse(src, NULL, 0) == NULL);
        free(src);
    }
    free_file_list(names, count);

    /* 3. edge/ */
    snprintf(dir_path, sizeof(dir_path), "%s/edge", corpus_root);
    count = list_toml_files(dir_path, &names);
    assert(count > 0);
    for (size_t i = 0; i < count; i++) {
        snprintf(file_path, sizeof(file_path), "%s/%s", dir_path, names[i]);
        char *src = read_entire_file(file_path, NULL);
        bool expect_ok = edge_expected_valid(names[i]);
        err[0] = '\0';
        struct toml_doc *doc = toml_parse(src, err, sizeof(err));
        if (expect_ok) {
            if (!doc) {
                fprintf(stderr, "edge corpus expected valid but failed: %s (%s)\n",
                        file_path, err);
                assert(0);
            }
            touch_doc(doc);
            toml_free(doc);
        } else {
            if (doc) {
                fprintf(stderr, "edge corpus expected invalid but accepted: %s\n", file_path);
                toml_free(doc);
                assert(0);
            }
            assert(err[0] != '\0');
        }
        free(src);
    }
    free_file_list(names, count);
}

static void test_values_and_api(void)
{
    /* NULL 安全 */
    assert(toml_parse(NULL, NULL, 0) == NULL);
    toml_free(NULL);
    assert(toml_find_table(NULL, "a") == NULL);
    assert(toml_next_table(NULL, "a") == NULL);
    assert(toml_get(NULL, "k") == NULL);
    assert(strcmp(toml_get_string(NULL, "k", "def"), "def") == 0);
    assert(toml_get_int(NULL, "k", 42) == 42);
    assert(toml_get_float(NULL, "k", 1.5) == 1.5);
    assert(toml_get_bool(NULL, "k", true) == true);

    char err[256] = "";
    const char *src =
        "esc = \"\\\"\\\\\\b\\f\\n\\t\\r\"\n"
        "lit = 'a\\nb'\n"
        "utf8 = \"中文测试\"\n"
        "imax = 9223372036854775807\n"
        "imin = -9223372036854775808\n"
        "hex = 0x1a\n"
        "flt = 2.5\n"
        "flag = true\n"
        "arr = [1, [\"x\", false],]\n"
        "[sec]\n"
        "a = 1\n"
        "[other]\n"
        "x = 9\n"
        "[sec]\n"
        "b = 2\n";
    struct toml_doc *doc = toml_parse(src, err, sizeof(err));
    assert(doc != NULL);
    assert(toml_find_table(doc, NULL) == NULL);
    assert(toml_next_table(doc->tables, NULL) == NULL);
    assert(toml_get(doc->root, NULL) == NULL);

    assert(strcmp(toml_get_string(doc->root, "esc", ""), "\"\\\b\f\n\t\r") == 0);
    assert(strcmp(toml_get_string(doc->root, "lit", ""), "a\\nb") == 0);
    assert(strcmp(toml_get_string(doc->root, "utf8", ""), "中文测试") == 0);
    assert(toml_get_int(doc->root, "imax", 0) == INT64_MAX);
    assert(toml_get_int(doc->root, "imin", 0) == INT64_MIN);
    assert(toml_get_int(doc->root, "hex", 0) == 26);
    assert(fabs(toml_get_float(doc->root, "flt", 0.0) - 2.5) < 1e-12);
    assert(fabs(toml_get_float(doc->root, "hex", 0.0) - 26.0) < 1e-12);
    assert(toml_get_bool(doc->root, "flag", false) == true);
    /* 类型不符回退默认值 */
    assert(toml_get_int(doc->root, "utf8", -7) == -7);
    assert(strcmp(toml_get_string(doc->root, "hex", "fallback"), "fallback") == 0);
    assert(toml_get_bool(doc->root, "hex", false) == false);
    assert(fabs(toml_get_float(doc->root, "utf8", 3.5) - 3.5) < 1e-12);

    const struct toml_value *arr = toml_get(doc->root, "arr");
    assert(arr && arr->type == TOML_ARRAY && arr->arr.count == 2);
    assert(arr->arr.items[0].type == TOML_INT && arr->arr.items[0].i == 1);
    assert(arr->arr.items[1].type == TOML_ARRAY && arr->arr.items[1].arr.count == 2);
    assert(arr->arr.items[1].arr.items[0].type == TOML_STRING);
    assert(strcmp(arr->arr.items[1].arr.items[0].s, "x") == 0);
    assert(arr->arr.items[1].arr.items[1].type == TOML_BOOL);
    assert(arr->arr.items[1].arr.items[1].b == false);

    const struct toml_table *sec = toml_find_table(doc, "sec");
    assert(sec != NULL);
    assert(toml_get_int(sec, "a", 0) == 1);
    assert(toml_get_int(sec, "b", 0) == 2);
    assert(toml_next_table(sec, "sec") == NULL);
    toml_free(doc);

    /* CRLF（包括末尾无 '\n' 的 '\r'） */
    doc = toml_parse("a = 1\r\nb = 2\r", err, sizeof(err));
    assert(doc != NULL);
    assert(toml_get_int(doc->root, "a", 0) == 1);
    assert(toml_get_int(doc->root, "b", 0) == 2);
    toml_free(doc);

    doc = toml_parse("a = 1\r\n   \r", err, sizeof(err));
    assert(doc != NULL);
    assert(toml_get_int(doc->root, "a", 0) == 1);
    toml_free(doc);

    /* 字符串允许 raw '\t'，拒绝其他控制字符 */
    {
        struct toml_doc *tab_doc = toml_parse("s = \"a\tb\"\n", err, sizeof(err));
        assert(tab_doc != NULL);
        assert(strcmp(toml_get_string(tab_doc->root, "s", ""), "a\tb") == 0);
        toml_free(tab_doc);
    }
    assert(toml_parse("s = \"a\x01" "b\"\n", err, sizeof(err)) == NULL);
    assert(toml_parse("s = \"a\rb\"\n", err, sizeof(err)) == NULL);
    assert(toml_parse("s = \"a\x7f" "b\"\n", err, sizeof(err)) == NULL);
    assert(toml_parse("s = 'a\x01" "b'\n", err, sizeof(err)) == NULL);
    assert(toml_parse("s = 'a\rb'\n", err, sizeof(err)) == NULL);
    assert(toml_parse("s = 'a\x7f" "b'\n", err, sizeof(err)) == NULL);
}

static void test_guardrails(void)
{
    char err[256] = "";

    /* 1. 数组嵌套深度边界与超深未闭合 '[' */
    {
        size_t ok_len = 4 + (size_t)TOML_MAX_DEPTH * 2 + 2;
        char *ok = malloc(ok_len);
        assert(ok != NULL);
        size_t pos = 0;
        memcpy(ok + pos, "a = ", 4);
        pos += 4;
        for (int i = 0; i < TOML_MAX_DEPTH; i++) {
            ok[pos++] = '[';
        }
        for (int i = 0; i < TOML_MAX_DEPTH; i++) {
            ok[pos++] = ']';
        }
        ok[pos] = '\0';
        struct toml_doc *doc = toml_parse(ok, err, sizeof(err));
        assert(doc != NULL);
        toml_free(doc);
        free(ok);

        size_t bad_len = 4 + (size_t)(TOML_MAX_DEPTH + 1) * 2 + 2;
        char *bad = malloc(bad_len);
        assert(bad != NULL);
        pos = 0;
        memcpy(bad + pos, "a = ", 4);
        pos += 4;
        for (int i = 0; i < TOML_MAX_DEPTH + 1; i++) {
            bad[pos++] = '[';
        }
        for (int i = 0; i < TOML_MAX_DEPTH + 1; i++) {
            bad[pos++] = ']';
        }
        bad[pos] = '\0';
        assert(toml_parse(bad, err, sizeof(err)) == NULL);
        assert(err[0] != '\0');
        free(bad);

        size_t open_len = 4 + 4096 + 1;
        char *open = malloc(open_len);
        assert(open != NULL);
        memcpy(open, "a = ", 4);
        memset(open + 4, '[', 4096);
        open[4 + 4096] = '\0';
        assert(toml_parse(open, err, sizeof(err)) == NULL);
        free(open);
    }

    /* 2. 输入大小上限 TOML_MAX_INPUT_BYTES */
    {
        size_t big_len = (size_t)TOML_MAX_INPUT_BYTES + 1;
        char *big = malloc(big_len + 1);
        assert(big != NULL);
        memset(big, '#', big_len);
        big[big_len] = '\0';
        err[0] = '\0';
        assert(toml_parse(big, err, sizeof(err)) == NULL);
        assert(err[0] != '\0');
        free(big);
    }

    /* 3. 表数量上限 TOML_MAX_TABLES */
    {
        size_t cap = (size_t)(TOML_MAX_TABLES + 1) * 12 + 1;
        char *buf = malloc(cap);
        assert(buf != NULL);
        size_t pos = 0;
        for (int i = 0; i < TOML_MAX_TABLES; i++) {
            pos += (size_t)snprintf(buf + pos, cap - pos, "[[t]]\n");
        }
        struct toml_doc *doc = toml_parse(buf, err, sizeof(err));
        assert(doc != NULL);
        toml_free(doc);

        pos += (size_t)snprintf(buf + pos, cap - pos, "[[t]]\n");
        err[0] = '\0';
        assert(toml_parse(buf, err, sizeof(err)) == NULL);
        assert(err[0] != '\0');
        free(buf);
    }

    /* 4. 键值节点数量上限 TOML_MAX_NODES */
    {
        size_t cap = (size_t)(TOML_MAX_NODES + 1) * 8 + 1;
        char *buf = malloc(cap);
        assert(buf != NULL);
        size_t pos = 0;
        for (int i = 0; i < TOML_MAX_NODES; i++) {
            pos += (size_t)snprintf(buf + pos, cap - pos, "k=1\n");
        }
        struct toml_doc *doc = toml_parse(buf, err, sizeof(err));
        assert(doc != NULL);
        toml_free(doc);

        pos += (size_t)snprintf(buf + pos, cap - pos, "k=1\n");
        err[0] = '\0';
        assert(toml_parse(buf, err, sizeof(err)) == NULL);
        assert(err[0] != '\0');
        free(buf);
    }

    /* 5. 单数组元素上限 TOML_MAX_ARRAY_ITEMS */
    {
        size_t cap = 4 + (size_t)(TOML_MAX_ARRAY_ITEMS + 1) * 2 + 4;
        char *buf = malloc(cap);
        assert(buf != NULL);
        size_t pos = 0;
        memcpy(buf + pos, "a=[", 3);
        pos += 3;
        for (int i = 0; i < TOML_MAX_ARRAY_ITEMS; i++) {
            if (i > 0) {
                buf[pos++] = ',';
            }
            buf[pos++] = '1';
        }
        buf[pos] = ']';
        buf[pos + 1] = '\0';
        struct toml_doc *doc = toml_parse(buf, err, sizeof(err));
        assert(doc != NULL);
        const struct toml_value *arr = toml_get(doc->root, "a");
        assert(arr && arr->type == TOML_ARRAY && arr->arr.count == TOML_MAX_ARRAY_ITEMS);
        toml_free(doc);

        buf[pos++] = ',';
        buf[pos++] = '1';
        buf[pos++] = ']';
        buf[pos] = '\0';
        err[0] = '\0';
        assert(toml_parse(buf, err, sizeof(err)) == NULL);
        assert(err[0] != '\0');
        free(buf);
    }
}

static void test_table_index_many_tables(void)
{
    char err[256] = "";

    /* 4096 个长共同前缀的普通表 + 跨越阈值重新打开，验证顺序与复用语义 */
    {
        size_t cap = (size_t)(TOML_MAX_TABLES + 1) * 48 + 512;
        char *buf = malloc(cap);
        assert(buf != NULL);
        size_t pos = 0;
        for (int i = 0; i < TOML_MAX_TABLES; i++) {
            pos += (size_t)snprintf(buf + pos, cap - pos,
                                    "[long_shared_table_prefix_%04d]\na=%d\n", i, i);
        }
        static const int reopen_ids[] = {0, 15, 16, 2048, TOML_MAX_TABLES - 1};
        for (size_t k = 0; k < sizeof(reopen_ids) / sizeof(reopen_ids[0]); k++) {
            int idx = reopen_ids[k];
            pos += (size_t)snprintf(buf + pos, cap - pos,
                                    "[long_shared_table_prefix_%04d]\nb=%d\n", idx, idx + 10000);
        }
        assert(pos <= TOML_MAX_INPUT_BYTES);

        struct toml_doc *doc = toml_parse(buf, err, sizeof(err));
        assert(doc != NULL);

        int count = 0;
        char expected_name[64];
        for (struct toml_table *t = doc->tables; t; t = t->next) {
            snprintf(expected_name, sizeof(expected_name),
                     "long_shared_table_prefix_%04d", count);
            assert(t->name && strcmp(t->name, expected_name) == 0);
            assert(!t->is_array_elem);
            assert(toml_get_int(t, "a", -1) == count);
            bool reopened = false;
            for (size_t k = 0; k < sizeof(reopen_ids) / sizeof(reopen_ids[0]); k++) {
                if (reopen_ids[k] == count) {
                    reopened = true;
                    break;
                }
            }
            if (reopened) {
                assert(toml_get_int(t, "b", -1) == count + 10000);
            } else {
                assert(toml_get(t, "b") == NULL);
            }
            count++;
        }
        assert(count == TOML_MAX_TABLES);
        toml_free(doc);

        /* 多加一个不同的普通表必须触发 TOML_MAX_TABLES 上限 */
        pos += (size_t)snprintf(buf + pos, cap - pos,
                                "[long_shared_table_prefix_%04d]\n", TOML_MAX_TABLES);
        err[0] = '\0';
        assert(toml_parse(buf, err, sizeof(err)) == NULL);
        assert(err[0] != '\0');
        free(buf);
    }

    /* 索引激活后（>=16 个表），[[arr]] 先出现时后续 [arr] 不应复用首个数组表 */
    {
        char buf[2048];
        size_t pos = 0;
        for (int i = 0; i < 20; i++) {
            pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos, "[t%d]\nv=%d\n", i, i);
        }
        pos += (size_t)snprintf(buf + pos, sizeof(buf) - pos,
                                "[[arr]]\nx=1\n"
                                "[arr]\ny=2\n"
                                "[arr]\nz=3\n");
        struct toml_doc *doc = toml_parse(buf, err, sizeof(err));
        assert(doc != NULL);
        const struct toml_table *t1 = toml_find_table(doc, "arr");
        assert(t1 && t1->is_array_elem && toml_get_int(t1, "x", 0) == 1);
        const struct toml_table *t2 = toml_next_table(t1, "arr");
        assert(t2 && !t2->is_array_elem && toml_get_int(t2, "y", 0) == 2);
        assert(toml_get(t2, "z") == NULL);
        const struct toml_table *t3 = toml_next_table(t2, "arr");
        assert(t3 && !t3->is_array_elem && toml_get_int(t3, "z", 0) == 3);
        assert(toml_next_table(t3, "arr") == NULL);
        toml_free(doc);
    }
}

static uint64_t xorshift64(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void test_deterministic_mutations(void)
{
    static const char *const seeds[] = {
        "[general]\nplacement_policy = \"center\"\nworkspace_count = 4\n",
        "[[output]]\nname = \"DP-1\"\nposition = [0, 0]\nscale = 1.5\n",
        "a = [1, [\"x\", 'y', true, false, 0x10, -2.5e3]] # note\n",
        "k = \"a\\nb\\tc\\\"d\\\\e\"\r\n[t.sub]\r\nflag = true\r",
        "[[r]]\nname = \"app\"\nmatch_app_id = \"*foo*\"\neffect_floating = true\n",
    };
    static const char interesting[] = "[]=\"'\\,# \t\r\n.+-09eExaftru";

    uint64_t rng = 0x517cc1b727220a95ULL;
    char buf[512];
    char err[128];

    for (int iter = 0; iter < 2000; iter++) {
        const char *seed = seeds[xorshift64(&rng) % (sizeof(seeds) / sizeof(seeds[0]))];
        size_t len = strlen(seed);
        assert(len < sizeof(buf) - 16);
        memcpy(buf, seed, len);

        size_t ops = (size_t)(xorshift64(&rng) % 4) + 1;
        for (size_t op = 0; op < ops; op++) {
            uint64_t kind = xorshift64(&rng) % 6;
            if (kind == 0 && len > 0) {
                /* byte flip */
                size_t pos = (size_t)(xorshift64(&rng) % len);
                buf[pos] = (char)(xorshift64(&rng) & 0xff);
            } else if (kind == 1 && len + 1 < sizeof(buf)) {
                /* insert interesting char */
                size_t pos = len > 0 ? (size_t)(xorshift64(&rng) % (len + 1)) : 0;
                memmove(buf + pos + 1, buf + pos, len - pos);
                buf[pos] = interesting[xorshift64(&rng) % (sizeof(interesting) - 1)];
                len++;
            } else if (kind == 2 && len > 0) {
                /* delete byte */
                size_t pos = (size_t)(xorshift64(&rng) % len);
                memmove(buf + pos, buf + pos + 1, len - pos - 1);
                len--;
            } else if (kind == 3 && len > 0) {
                /* truncate */
                len = (size_t)(xorshift64(&rng) % len);
            } else if (kind == 4 && len > 0) {
                /* NUL injection */
                size_t pos = (size_t)(xorshift64(&rng) % len);
                buf[pos] = '\0';
            } else if (len + 8 < sizeof(buf)) {
                /* bracket / quote burst */
                size_t pos = len > 0 ? (size_t)(xorshift64(&rng) % (len + 1)) : 0;
                size_t burst = (size_t)(xorshift64(&rng) % 8) + 1;
                char ch = (xorshift64(&rng) & 1) ? '[' : '"';
                memmove(buf + pos + burst, buf + pos, len - pos);
                memset(buf + pos, ch, burst);
                len += burst;
            }
        }
        buf[len] = '\0';

        struct toml_doc *doc = toml_parse(buf, err, sizeof(err));
        if (doc) {
            touch_doc(doc);
            toml_free(doc);
        }
    }
}

int main(int argc, char **argv)
{
    assert(argc >= 2);
    test_corpus_dir(argv[1]);
    test_values_and_api();
    test_guardrails();
    test_table_index_many_tables();
    test_deterministic_mutations();
    printf("toml tests OK\n");
    return 0;
}
