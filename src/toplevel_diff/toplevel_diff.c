// SPDX-License-Identifier: GPL-2.0-only
/*
 * foreign-toplevel 纯差量计算：state 编码与每个 handle 的属性快照对比。
 * 副作用（协议事件、output 集合、wl_resource 生命周期）留在
 * src/protocol/foreign_toplevel.c。
 */
#include "toplevel_diff.h"

#include <stdlib.h>
#include <string.h>

/* 值与 XML 里 state 枚举一致：0..4。顺序固定才能被单测与冒烟按位置断言。 */
enum {
    TOPLEVEL_STATE_MAXIMIZED = 0,
    TOPLEVEL_STATE_MINIMIZED = 1,
    TOPLEVEL_STATE_ACTIVATED = 2,
    TOPLEVEL_STATE_FULLSCREEN = 3,
    TOPLEVEL_STATE_ATTENTION = 4,
};

size_t woodland_toplevel_state_encode(const struct woodland_toplevel_state *state,
                                      uint32_t *out, size_t cap)
{
    if (!state || !out) {
        return 0;
    }
    size_t n = 0;
    if (state->maximized && n < cap) {
        out[n++] = TOPLEVEL_STATE_MAXIMIZED;
    }
    if (state->minimized && n < cap) {
        out[n++] = TOPLEVEL_STATE_MINIMIZED;
    }
    if (state->activated && n < cap) {
        out[n++] = TOPLEVEL_STATE_ACTIVATED;
    }
    if (state->fullscreen && n < cap) {
        out[n++] = TOPLEVEL_STATE_FULLSCREEN;
    }
    if (state->attention && n < cap) {
        out[n++] = TOPLEVEL_STATE_ATTENTION;
    }
    return n;
}

static bool string_equal(const char *a, const char *b)
{
    if (!a || !b) {
        return a == b;
    }
    return strcmp(a, b) == 0;
}

static bool string_update(char **sent, const char *value)
{
    if (string_equal(*sent, value)) {
        return false;
    }
    char *copy = value ? strdup(value) : NULL;
    free(*sent);
    *sent = copy;
    return true;
}

uint32_t woodland_toplevel_diff_apply(struct woodland_toplevel_sent *sent,
                                      const struct woodland_toplevel_attrs *attrs)
{
    if (!sent || !attrs) {
        return 0;
    }
    uint32_t changed = 0;

    if (!sent->identifier_sent) {
        sent->identifier = attrs->identifier;
        sent->identifier_sent = true;
        changed |= WOODLAND_TOPLEVEL_CHANGED_IDENTIFIER;
    }
    if (!sent->pid_sent && attrs->pid != 0) {
        sent->pid = attrs->pid;
        sent->pid_sent = true;
        changed |= WOODLAND_TOPLEVEL_CHANGED_PID;
    }
    if (string_update(&sent->title, attrs->title)) {
        changed |= WOODLAND_TOPLEVEL_CHANGED_TITLE;
    }
    if (string_update(&sent->app_id, attrs->app_id)) {
        changed |= WOODLAND_TOPLEVEL_CHANGED_APP_ID;
    }

    uint32_t state[WOODLAND_TOPLEVEL_STATE_MAX];
    size_t n = woodland_toplevel_state_encode(&attrs->state, state,
                                              WOODLAND_TOPLEVEL_STATE_MAX);
    if (!sent->state_sent || n != sent->state_len ||
        (n > 0 && memcmp(state, sent->state, n * sizeof(state[0])) != 0)) {
        if (n > 0) {
            memcpy(sent->state, state, n * sizeof(state[0]));
        }
        sent->state_len = n;
        sent->state_sent = true;
        changed |= WOODLAND_TOPLEVEL_CHANGED_STATE;
    }

    if (attrs->parent_known && attrs->parent != sent->parent) {
        sent->parent = attrs->parent;
        changed |= WOODLAND_TOPLEVEL_CHANGED_PARENT;
    }
    return changed;
}

void woodland_toplevel_sent_finish(struct woodland_toplevel_sent *sent)
{
    if (!sent) {
        return;
    }
    free(sent->title);
    free(sent->app_id);
    memset(sent, 0, sizeof(*sent));
}
