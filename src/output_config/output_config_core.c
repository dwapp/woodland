// SPDX-License-Identifier: GPL-2.0-only
/*
 * 输出配置纯数据层实现，见 include/output_config_core.h。
 * 不得 include output.h / woodland.h / wlr_output 相关头：geometry_lib 式的零依赖叶子。
 */
#include "output_config_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ==================== JSON 极简流式解析器 ==================== */

struct json_cursor {
    const char *p;
};

static void json_ws(struct json_cursor *cur)
{
    while (*cur->p == ' ' || *cur->p == '\t' || *cur->p == '\n' || *cur->p == '\r') {
        cur->p++;
    }
}

static bool json_eat(struct json_cursor *cur, char c)
{
    json_ws(cur);
    if (*cur->p != c) {
        return false;
    }
    cur->p++;
    return true;
}

static bool json_parse_string(struct json_cursor *cur, char **out)
{
    json_ws(cur);
    if (*cur->p != '"') {
        return false;
    }
    cur->p++;

    size_t cap = 32, len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        return false;
    }
    buf[0] = '\0';

    while (*cur->p && *cur->p != '"') {
        char ch = *cur->p++;
        if (ch == '\\') {
            if (!*cur->p) {
                free(buf);
                return false;
            }
            char esc = *cur->p++;
            switch (esc) {
            case '"':  ch = '"'; break;
            case '\\': ch = '\\'; break;
            case '/':  ch = '/'; break;
            case 'b':  ch = '\b'; break;
            case 'f':  ch = '\f'; break;
            case 'n':  ch = '\n'; break;
            case 'r':  ch = '\r'; break;
            case 't':  ch = '\t'; break;
            default:   ch = esc; break;
            }
        }
        if (len + 2 > cap) {
            cap *= 2;
            char *grown = realloc(buf, cap);
            if (!grown) {
                free(buf);
                return false;
            }
            buf = grown;
        }
        buf[len++] = ch;
        buf[len] = '\0';
    }

    if (*cur->p != '"') {
        free(buf);
        return false;
    }
    cur->p++;
    *out = buf;
    return true;
}

static bool json_parse_int(struct json_cursor *cur, int32_t *out)
{
    json_ws(cur);
    char *end = NULL;
    long val = strtol(cur->p, &end, 10);
    if (end == cur->p) {
        return false;
    }
    cur->p = end;
    *out = (int32_t)val;
    return true;
}

static bool json_parse_double(struct json_cursor *cur, double *out)
{
    json_ws(cur);
    char *end = NULL;
    double val = strtod(cur->p, &end);
    if (end == cur->p) {
        return false;
    }
    cur->p = end;
    *out = val;
    return true;
}

static bool json_parse_bool(struct json_cursor *cur, bool *out)
{
    json_ws(cur);
    if (strncmp(cur->p, "true", 4) == 0) {
        cur->p += 4;
        *out = true;
        return true;
    }
    if (strncmp(cur->p, "false", 5) == 0) {
        cur->p += 5;
        *out = false;
        return true;
    }
    return false;
}

static bool json_skip_value(struct json_cursor *cur)
{
    json_ws(cur);
    switch (*cur->p) {
    case '"': {
        char *dummy = NULL;
        bool ok = json_parse_string(cur, &dummy);
        free(dummy);
        return ok;
    }
    case '{': {
        cur->p++;
        json_ws(cur);
        if (*cur->p == '}') {
            cur->p++;
            return true;
        }
        for (;;) {
            char *key = NULL;
            if (!json_parse_string(cur, &key) || !json_eat(cur, ':')) {
                free(key);
                return false;
            }
            free(key);
            if (!json_skip_value(cur)) {
                return false;
            }
            json_ws(cur);
            if (*cur->p == ',') {
                cur->p++;
                continue;
            }
            if (*cur->p == '}') {
                cur->p++;
                return true;
            }
            return false;
        }
    }
    case '[': {
        cur->p++;
        json_ws(cur);
        if (*cur->p == ']') {
            cur->p++;
            return true;
        }
        for (;;) {
            if (!json_skip_value(cur)) {
                return false;
            }
            json_ws(cur);
            if (*cur->p == ',') {
                cur->p++;
                continue;
            }
            if (*cur->p == ']') {
                cur->p++;
                return true;
            }
            return false;
        }
    }
    default: {
        while (*cur->p && *cur->p != ',' && *cur->p != '}' && *cur->p != ']' &&
               *cur->p != ' ' && *cur->p != '\t' && *cur->p != '\n' && *cur->p != '\r') {
            cur->p++;
        }
        return true;
    }
    }
}


void woodland_saved_outputs_finish(struct woodland_saved_outputs *list)
{
    if (!list) {
        return;
    }
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].name);
        free(list->items[i].output_id);
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

const struct woodland_saved_output *
woodland_saved_outputs_find_by_name(const struct woodland_saved_outputs *list, const char *name)
{
    if (!list || !name) {
        return NULL;
    }
    for (size_t i = 0; i < list->count; i++) {
        if (list->items[i].name && strcmp(list->items[i].name, name) == 0) {
            return &list->items[i];
        }
    }
    return NULL;
}


const struct woodland_saved_output *
woodland_saved_outputs_find_by_identity(const struct woodland_saved_outputs *list,
                                        const char *output_id, const char *name)
{
    if (!list) {
        return NULL;
    }
    if (output_id && output_id[0]) {
        for (size_t i = 0; i < list->count; i++) {
            if (list->items[i].output_id && strcmp(list->items[i].output_id, output_id) == 0) {
                return &list->items[i];
            }
        }
    }
    return woodland_saved_outputs_find_by_name(list, name);
}

static bool parse_output_object(struct json_cursor *cur, struct woodland_saved_output *item)
{
    if (!json_eat(cur, '{')) {
        return false;
    }
    memset(item, 0, sizeof(*item));
    item->enabled = true;
    item->scale = 1.0;

    json_ws(cur);
    if (*cur->p == '}') {
        cur->p++;
        return item->name != NULL;
    }

    for (;;) {
        char *key = NULL;
        if (!json_parse_string(cur, &key) || !json_eat(cur, ':')) {
            free(key);
            return false;
        }

        bool ok = true;
        if (strcmp(key, "name") == 0) {
            char *value = NULL;
            ok = json_parse_string(cur, &value);
            if (ok) {
                free(item->name);
                item->name = value;
            }
        } else if (strcmp(key, "id") == 0) {
            char *value = NULL;
            ok = json_parse_string(cur, &value);
            if (ok) {
                free(item->output_id);
                item->output_id = value;
            }
        } else if (strcmp(key, "enabled") == 0) {
            ok = json_parse_bool(cur, &item->enabled);
        } else if (strcmp(key, "x") == 0) {
            ok = json_parse_int(cur, &item->x);
        } else if (strcmp(key, "y") == 0) {
            ok = json_parse_int(cur, &item->y);
        } else if (strcmp(key, "width") == 0) {
            ok = json_parse_int(cur, &item->width);
        } else if (strcmp(key, "height") == 0) {
            ok = json_parse_int(cur, &item->height);
        } else if (strcmp(key, "refresh") == 0) {
            ok = json_parse_int(cur, &item->refresh);
        } else if (strcmp(key, "scale") == 0) {
            ok = json_parse_double(cur, &item->scale);
        } else if (strcmp(key, "transform") == 0) {
            int32_t tf = 0;
            ok = json_parse_int(cur, &tf);
            item->transform = (enum wl_output_transform)tf;
        } else if (strcmp(key, "adaptive_sync") == 0) {
            ok = json_parse_bool(cur, &item->adaptive_sync);
        } else {
            ok = json_skip_value(cur);
        }
        free(key);
        if (!ok) {
            return false;
        }

        json_ws(cur);
        if (*cur->p == ',') {
            cur->p++;
            continue;
        }
        if (*cur->p == '}') {
            cur->p++;
            break;
        }
        return false;
    }

    return item->name != NULL;
}

bool woodland_saved_outputs_parse(const char *text, struct woodland_saved_outputs *list)
{
    if (!list) {
        return false;
    }
    memset(list, 0, sizeof(*list));
    if (!text) {
        return false;
    }

    struct json_cursor cur = {.p = text};
    if (!json_eat(&cur, '[')) {
                return false;
    }

    size_t cap = 4;
    list->items = calloc(cap, sizeof(struct woodland_saved_output));
    if (!list->items) {
                return false;
    }

    json_ws(&cur);
    if (*cur.p != ']') {
        for (;;) {
            struct woodland_saved_output item = {0};
            struct json_cursor entry_start = cur;
            if (!parse_output_object(&cur, &item)) {
                free(item.name);
                free(item.output_id);
                /* 与 uuid 注册表同理：坏条目只跳过它自己，
                 * 后面的合法配置不能陪葬 */
                cur = entry_start;
                if (!json_skip_value(&cur)) {
                    break;
                }
                json_ws(&cur);
                if (*cur.p == ',') {
                    cur.p++;
                    continue;
                }
                break;
            }

            if (list->count >= cap) {
                cap *= 2;
                struct woodland_saved_output *grown =
                    realloc(list->items, cap * sizeof(struct woodland_saved_output));
                if (!grown) {
                    free(item.name);
                    free(item.output_id);
                        break;
                }
                list->items = grown;
            }
            list->items[list->count++] = item;

            json_ws(&cur);
            if (*cur.p == ',') {
                cur.p++;
                continue;
            }
            if (*cur.p == ']') {
                break;
            }
            break;
        }
    }


    return true;
}

/*
 * treeland-output-uuid 要求 36 字节小写 8-4-4-4-12 十六进制格式。
 * 已存值不合格式（旧文件手改、截断）一律当作不存在，重新生成，
 * 免得把非法字符串广播给客户端。
 */
bool woodland_uuid_format_valid(const char *uuid)
{
    if (!uuid || strlen(uuid) != 36) {
        return false;
    }
    for (size_t i = 0; i < 36; i++) {
        char c = uuid[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') {
                return false;
            }
        } else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

void woodland_uuid_key_escape(const char *in, char *out, size_t size)
{
    size_t pos = 0;
    for (const char *p = in; *p && pos + 4 < size; p++) {
        if (*p == '%' || *p == ':' || *p == '@' || *p == '#') {
            pos += (size_t)snprintf(out + pos, size - pos, "%%%02X", (unsigned char)*p);
        } else {
            out[pos++] = *p;
        }
    }
    out[pos] = '\0';
}

void woodland_uuid_list_finish(struct woodland_uuid_list *list)
{
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].id);
        free(list->items[i].uuid);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static bool parse_uuid_object(struct json_cursor *cur, struct woodland_uuid_entry *item)
{
    if (!json_eat(cur, '{')) {
        return false;
    }
    json_ws(cur);
    if (*cur->p == '}') {
        cur->p++;
        return true;
    }
    for (;;) {
        char *key = NULL;
        if (!json_parse_string(cur, &key)) {
            return false;
        }
        bool ok = json_eat(cur, ':');
        if (ok && strcmp(key, "fmt") == 0) {
            ok = json_parse_int(cur, &item->fmt);
        } else if (ok && (strcmp(key, "id") == 0 || strcmp(key, "uuid") == 0)) {
            /* 先解析到临时指针，成功才替换：重复字段的坏值不能让
             * 已释放的旧字符串留在条目里被二次 free */
            char **field = strcmp(key, "id") == 0 ? &item->id : &item->uuid;
            char *value = NULL;
            ok = json_parse_string(cur, &value);
            if (ok) {
                free(*field);
                *field = value;
            }
        } else if (ok) {
            ok = json_skip_value(cur);
        }
        free(key);
        if (!ok) {
            return false;
        }
        json_ws(cur);
        if (*cur->p == ',') {
            cur->p++;
            continue;
        }
        if (*cur->p == '}') {
            cur->p++;
            return true;
        }
        return false;
    }
}

bool woodland_uuid_list_parse(const char *text, struct woodland_uuid_list *list)
{
    if (!list) {
        return false;
    }
    memset(list, 0, sizeof(*list));
    if (!text) {
        return false;
    }

    struct json_cursor cur = {.p = text};
    if (!json_eat(&cur, '[')) {
                return false;
    }

    size_t cap = 4;
    list->items = calloc(cap, sizeof(struct woodland_uuid_entry));
    if (!list->items) {
                return false;
    }

    json_ws(&cur);
    if (*cur.p != ']') {
        for (;;) {
            struct woodland_uuid_entry item = {0};
            struct json_cursor entry_start = cur;
            if (!parse_uuid_object(&cur, &item)) {
                free(item.id);
                free(item.uuid);
                /* 坏条目只跳过它自己：游标回退后整体 skip，
                 * 后面的合法条目不能陪葬（否则下一次合并保存
                 * 会把它们从注册表里抹掉） */
                cur = entry_start;
                if (!json_skip_value(&cur)) {
                    break;
                }
                json_ws(&cur);
                if (*cur.p == ',') {
                    cur.p++;
                    continue;
                }
                break;
            }

            if (list->count >= cap) {
                cap *= 2;
                struct woodland_uuid_entry *grown = realloc(list->items, cap * sizeof(struct woodland_uuid_entry));
                if (!grown) {
                    free(item.id);
                    free(item.uuid);
                    break;
                }
                list->items = grown;
            }
            /* 格式归一：2 是现行编码，其余（缺失/手改）一律按旧编码 */
            if (item.fmt != 2) {
                item.fmt = 0;
            }
            list->items[list->count++] = item;

            json_ws(&cur);
            if (*cur.p == ',') {
                cur.p++;
                continue;
            }
            break;
        }
    }


    return true;
}

void woodland_saved_outputs_upsert(struct woodland_saved_outputs *list,
                                const struct woodland_saved_output *entry,
                                bool preserve_position)
{
    for (size_t i = 0; i < list->count; i++) {
        bool match = false;
        if (entry->output_id && list->items[i].output_id &&
            strcmp(list->items[i].output_id, entry->output_id) == 0) {
            match = true;
        } else if (entry->name && list->items[i].name &&
                   strcmp(list->items[i].name, entry->name) == 0) {
            match = true;
        }

        if (match) {
            int32_t old_x = list->items[i].x;
            int32_t old_y = list->items[i].y;
            free(list->items[i].name);
            free(list->items[i].output_id);
            list->items[i] = *entry;
            list->items[i].name = strdup(entry->name ? entry->name : "");
            list->items[i].output_id = entry->output_id ? strdup(entry->output_id) : NULL;
            if (preserve_position) {
                list->items[i].x = old_x;
                list->items[i].y = old_y;
            }
            return;
        }
    }

    struct woodland_saved_output *grown =
        realloc(list->items, (list->count + 1) * sizeof(struct woodland_saved_output));
    if (!grown) {
        return;
    }
    list->items = grown;
    list->items[list->count] = *entry;
    list->items[list->count].name = strdup(entry->name ? entry->name : "");
    list->items[list->count].output_id = entry->output_id ? strdup(entry->output_id) : NULL;
    list->count++;
}
