// SPDX-License-Identifier: GPL-2.0-only
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "toml.h"

static void walk_value(const struct toml_value *v)
{
    if (!v) {
        return;
    }
    if (v->type == TOML_ARRAY) {
        for (size_t i = 0; i < v->arr.count; i++) {
            walk_value(&v->arr.items[i]);
        }
    }
}

static void walk_table(const struct toml_table *tbl)
{
    for (const struct toml_node *n = tbl->nodes; n; n = n->next) {
        walk_value(&n->val);
        (void)toml_get_string(tbl, n->key, NULL);
        (void)toml_get_int(tbl, n->key, 0);
        (void)toml_get_float(tbl, n->key, 0.0);
        (void)toml_get_bool(tbl, n->key, false);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    char *buf = malloc(size + 1);
    if (!buf) {
        return 0;
    }
    if (size > 0) {
        memcpy(buf, data, size);
    }
    buf[size] = '\0';

    char err[256] = {0};
    struct toml_doc *doc = toml_parse(buf, err, sizeof(err));
    free(buf);
    if (!doc) {
        return 0;
    }

    if (doc->root) {
        walk_table(doc->root);
    }
    for (const struct toml_table *t = doc->tables; t; t = t->next) {
        walk_table(t);
        if (t->name) {
            (void)toml_find_table(doc, t->name);
            (void)toml_next_table(t, t->name);
        }
    }
    toml_free(doc);
    return 0;
}
