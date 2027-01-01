// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_TOPLEVEL_DIFF_H
#define WOODLAND_TOPLEVEL_DIFF_H

/*
 * foreign-toplevel 的纯计算叶子层：state 数组编码与 handle 属性差量。
 *
 * 与 rules_lib / geometry_lib / layout_calc_lib 同一模式：零运行时依赖，
 * 单测不需要起 display / server。读 view、解析 wl_resource、发协议事件与
 * output_enter/leave 留在 src/protocol/foreign_toplevel.c。
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WOODLAND_TOPLEVEL_STATE_MAX 5

/*
 * state 数组里的枚举值（与 treeland-foreign-toplevel-manager-unstable-v3.xml
 * 的 state 枚举一致）。协议层用编译期断言钉住生成头，防止 XML 改号后静默漂移。
 */
enum woodland_toplevel_state_value {
    WOODLAND_TOPLEVEL_STATE_MAXIMIZED = 0,
    WOODLAND_TOPLEVEL_STATE_MINIMIZED = 1,
    WOODLAND_TOPLEVEL_STATE_ACTIVATED = 2,
    WOODLAND_TOPLEVEL_STATE_FULLSCREEN = 3,
    WOODLAND_TOPLEVEL_STATE_ATTENTION = 4,
};

/*
 * 一个窗口的状态位。编码后按上面的枚举值升序输出。
 */
struct woodland_toplevel_state {
    bool maximized;
    bool minimized;
    bool activated;
    bool fullscreen;
    bool attention;
};

/*
 * 期望下发给某个 handle 的属性快照。
 *
 * 字符串只借用，本结构不持有分配。parent 是不透明身份（协议层传
 * wl_resource *），NULL 表示根窗口；parent_known 为 false 表示父窗口存在
 * 但拿不到同客户端 handle，按协议保留上一次发出的值。
 */
struct woodland_toplevel_attrs {
    uint32_t identifier;
    uint32_t pid;
    const char *title;
    const char *app_id;
    struct woodland_toplevel_state state;
    bool parent_known;
    const void *parent;
};

/* 某个 handle 已经发出去的快照（含 title/app_id 的已发送副本）。 */
struct woodland_toplevel_sent {
    bool identifier_sent;
    uint32_t identifier;
    bool pid_sent;
    uint32_t pid;
    char *title;
    char *app_id;
    bool state_sent;
    uint32_t state[WOODLAND_TOPLEVEL_STATE_MAX];
    size_t state_len;
    const void *parent;
};

/* woodland_toplevel_diff_apply() 返回的变化位掩码。 */
enum woodland_toplevel_changed {
    WOODLAND_TOPLEVEL_CHANGED_IDENTIFIER = 1u << 0,
    WOODLAND_TOPLEVEL_CHANGED_PID        = 1u << 1,
    WOODLAND_TOPLEVEL_CHANGED_TITLE      = 1u << 2,
    WOODLAND_TOPLEVEL_CHANGED_APP_ID     = 1u << 3,
    WOODLAND_TOPLEVEL_CHANGED_STATE      = 1u << 4,
    WOODLAND_TOPLEVEL_CHANGED_PARENT     = 1u << 5,
};

/**
 * 编码成协议要的 uint32 数组（升序、只含置位的项），返回写入个数。
 *
 * cap 不足时截断并返回 cap：调用方的缓冲按 5 个开，正常永远够。
 */
size_t woodland_toplevel_state_encode(const struct woodland_toplevel_state *state,
                                      uint32_t *out, size_t cap);

/**
 * 把 sent 对齐到 attrs，只更新确实变化的字段，返回 changed 位掩码。
 *
 * 语义与旧 handle_refresh 内联实现逐条一致：
 *   - identifier 只发一次；
 *   - pid 只锁存一次且跳过 0（拿不到就等下次）；
 *   - title / app_id 字符串比较（NULL 与 NULL 相等），变化时才复制新值；
 *   - state 按编码后的数组比较，空数组也算一次合法状态；
 *   - parent 仅当 parent_known 为真时比较，否则保留上次值。
 * 分配失败时 title / app_id 置 NULL（下次刷新会重发），与原实现一致。
 */
uint32_t woodland_toplevel_diff_apply(struct woodland_toplevel_sent *sent,
                                      const struct woodland_toplevel_attrs *attrs);

/* 释放 sent 持有的 title/app_id 并把快照清零（幂等，可传 NULL）。 */
void woodland_toplevel_sent_finish(struct woodland_toplevel_sent *sent);

#endif /* WOODLAND_TOPLEVEL_DIFF_H */
