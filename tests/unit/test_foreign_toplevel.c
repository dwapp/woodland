// SPDX-License-Identifier: GPL-2.0-only
/*
 * treeland-foreign-toplevel-manager-v3 的纯逻辑回归：
 *   - state 数组编码（顺序、cap 截断、空数组）；
 *   - handle 属性差量（首次快照、无变化不发、字符串 NULL/空串、pid 只锁存
 *     一次且跳过 0、parent 粘性、finish 清零）。
 *
 * 只测 toplevel_diff_lib，不需要 display / server；bind、handle 生命周期、
 * output_enter/leave、请求回灌与 dock preview 由 smoke-foreign-toplevel
 * 走真实协议覆盖。
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "toplevel_diff.h"

/* 值与 XML 里 state 枚举一致：0..4。写死字面量，上游改枚举就该在这里炸 */
#define STATE_MAXIMIZED 0u
#define STATE_MINIMIZED 1u
#define STATE_ACTIVATED 2u
#define STATE_FULLSCREEN 3u
#define STATE_ATTENTION 4u

static void test_empty(void)
{
    struct woodland_toplevel_state st = {0};
    uint32_t out[5] = {0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff};
    assert(woodland_toplevel_state_encode(&st, out, 5) == 0);
    /* 一个都不置位时不能碰缓冲：客户端拿到空数组才是"普通窗口" */
    for (int i = 0; i < 5; i++) {
        assert(out[i] == 0xffffffff);
    }
}

static void test_single_flags(void)
{
    struct woodland_toplevel_state st = {0};
    uint32_t out[5];

    st.maximized = true;
    assert(woodland_toplevel_state_encode(&st, out, 5) == 1);
    assert(out[0] == STATE_MAXIMIZED);
    st.maximized = false;

    st.minimized = true;
    assert(woodland_toplevel_state_encode(&st, out, 5) == 1);
    assert(out[0] == STATE_MINIMIZED);
    st.minimized = false;

    st.activated = true;
    assert(woodland_toplevel_state_encode(&st, out, 5) == 1);
    assert(out[0] == STATE_ACTIVATED);
    st.activated = false;

    st.fullscreen = true;
    assert(woodland_toplevel_state_encode(&st, out, 5) == 1);
    assert(out[0] == STATE_FULLSCREEN);
    st.fullscreen = false;

    st.attention = true;
    assert(woodland_toplevel_state_encode(&st, out, 5) == 1);
    assert(out[0] == STATE_ATTENTION);
}

static void test_all_flags_in_order(void)
{
    struct woodland_toplevel_state st = {
        .maximized = true,
        .minimized = true,
        .activated = true,
        .fullscreen = true,
        .attention = true,
    };
    uint32_t out[5] = {0};
    /* 顺序固定成枚举升序：客户端按值置位，顺序不影响语义，但反过来会让
     * 任何按位置断言的脚本（包括本仓库的冒烟）失去意义 */
    assert(woodland_toplevel_state_encode(&st, out, 5) == 5);
    assert(out[0] == STATE_MAXIMIZED);
    assert(out[1] == STATE_MINIMIZED);
    assert(out[2] == STATE_ACTIVATED);
    assert(out[3] == STATE_FULLSCREEN);
    assert(out[4] == STATE_ATTENTION);
}

static void test_partial(void)
{
    struct woodland_toplevel_state st = {
        .activated = true,
        .maximized = true,
    };
    uint32_t out[5] = {0};
    assert(woodland_toplevel_state_encode(&st, out, 5) == 2);
    /* 跳过未置位的项，不留 0 占位：数组里出现 maximized(0) 与"没有状态"
     * 在客户端看来是两回事 */
    assert(out[0] == STATE_MAXIMIZED);
    assert(out[1] == STATE_ACTIVATED);
}

static void test_capacity_clamp(void)
{
    struct woodland_toplevel_state st = {
        .maximized = true,
        .minimized = true,
        .activated = true,
    };
    uint32_t out[3] = {0, 0, 0};
    /* cap 不够就截断并返回 cap：宁少发一位，也不能越界写 */
    assert(woodland_toplevel_state_encode(&st, out, 2) == 2);
    assert(out[0] == STATE_MAXIMIZED);
    assert(out[1] == STATE_MINIMIZED);
    assert(out[2] == 0);

    uint32_t none[1] = {7};
    assert(woodland_toplevel_state_encode(&st, none, 0) == 0);
    assert(none[0] == 7);
}

static void test_null_guard(void)
{
    struct woodland_toplevel_state st = {.activated = true};
    uint32_t out[5] = {0};
    assert(woodland_toplevel_state_encode(NULL, out, 5) == 0);
    assert(woodland_toplevel_state_encode(&st, NULL, 5) == 0);
    assert(out[0] == 0);
}

/* ==================== 属性差量 ==================== */

#define CHANGED_ID WOODLAND_TOPLEVEL_CHANGED_IDENTIFIER
#define CHANGED_PID WOODLAND_TOPLEVEL_CHANGED_PID
#define CHANGED_TITLE WOODLAND_TOPLEVEL_CHANGED_TITLE
#define CHANGED_APP WOODLAND_TOPLEVEL_CHANGED_APP_ID
#define CHANGED_STATE WOODLAND_TOPLEVEL_CHANGED_STATE
#define CHANGED_PARENT WOODLAND_TOPLEVEL_CHANGED_PARENT

static void test_diff_first_snapshot(void)
{
    struct woodland_toplevel_sent sent = {0};
    struct woodland_toplevel_attrs a = {
        .identifier = 7,
        .pid = 123,
        .title = "term",
        .app_id = "foot",
        .state = {.activated = true},
    };
    uint32_t c = woodland_toplevel_diff_apply(&sent, &a);
    /* parent_known 默认 false：第一次不发 parent，和旧实现一致 */
    assert(c == (CHANGED_ID | CHANGED_PID | CHANGED_TITLE | CHANGED_APP |
                 CHANGED_STATE));
    assert(sent.identifier_sent && sent.identifier == 7);
    assert(sent.pid_sent && sent.pid == 123);
    assert(sent.title && strcmp(sent.title, "term") == 0);
    assert(sent.app_id && strcmp(sent.app_id, "foot") == 0);
    assert(sent.state_sent && sent.state_len == 1 && sent.state[0] == STATE_ACTIVATED);
    assert(sent.parent == NULL);

    /* 同样内容（不同字符串地址）再刷一次：零变化，且字符串不重分配 */
    char title[8];
    snprintf(title, sizeof(title), "%s", "term");
    char *old_title = sent.title;
    struct woodland_toplevel_attrs same = {
        .identifier = 999, /* identifier 只发一次，后续值变化不触发事件 */
        .pid = 555,        /* pid 同样只锁存首次非零值 */
        .title = title,
        .app_id = "foot",
        .state = {.activated = true},
    };
    assert(woodland_toplevel_diff_apply(&sent, &same) == 0);
    assert(sent.title == old_title);
    woodland_toplevel_sent_finish(&sent);
}

static void test_diff_title_and_app_id(void)
{
    struct woodland_toplevel_sent sent = {0};
    struct woodland_toplevel_attrs a = {
        .identifier = 1,
        .pid = 0,
        .title = NULL,
        .app_id = NULL,
    };
    /* 首次：identifier + 空状态（state 第一次必发） */
    assert(woodland_toplevel_diff_apply(&sent, &a) == (CHANGED_ID | CHANGED_STATE));
    assert(sent.title == NULL && sent.app_id == NULL);

    /* NULL -> "" 也是一次变化（旧实现 streq(NULL,"") 为假） */
    a.title = "";
    a.app_id = "";
    assert(woodland_toplevel_diff_apply(&sent, &a) == (CHANGED_TITLE | CHANGED_APP));
    assert(sent.title && strcmp(sent.title, "") == 0);
    assert(sent.app_id && strcmp(sent.app_id, "") == 0);
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);

    a.title = "hello";
    assert(woodland_toplevel_diff_apply(&sent, &a) == CHANGED_TITLE);
    assert(strcmp(sent.title, "hello") == 0);
    assert(strcmp(sent.app_id, "") == 0);

    /* -> NULL 同样触发并清空保存值 */
    a.title = NULL;
    a.app_id = NULL;
    assert(woodland_toplevel_diff_apply(&sent, &a) == (CHANGED_TITLE | CHANGED_APP));
    assert(sent.title == NULL && sent.app_id == NULL);
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);
    woodland_toplevel_sent_finish(&sent);
}

static void test_diff_pid_latch(void)
{
    struct woodland_toplevel_sent sent = {0};
    struct woodland_toplevel_attrs a = {.identifier = 1, .pid = 0};
    assert(woodland_toplevel_diff_apply(&sent, &a) == (CHANGED_ID | CHANGED_STATE));
    assert(!sent.pid_sent && sent.pid == 0);

    a.pid = 55;
    assert(woodland_toplevel_diff_apply(&sent, &a) == CHANGED_PID);
    assert(sent.pid_sent && sent.pid == 55);

    /* 锁存后不再随进程号变化重发：旧实现只在 !sent_pid 时发一次 */
    a.pid = 99;
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);
    assert(sent.pid == 55);
    woodland_toplevel_sent_finish(&sent);
}

static void test_diff_state(void)
{
    struct woodland_toplevel_sent sent = {0};
    struct woodland_toplevel_attrs a = {.identifier = 1};
    assert(woodland_toplevel_diff_apply(&sent, &a) == (CHANGED_ID | CHANGED_STATE));
    assert(sent.state_sent && sent.state_len == 0);
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);

    a.state.maximized = true;
    a.state.fullscreen = true;
    assert(woodland_toplevel_diff_apply(&sent, &a) == CHANGED_STATE);
    assert(sent.state_len == 2);
    assert(sent.state[0] == STATE_MAXIMIZED);
    assert(sent.state[1] == STATE_FULLSCREEN);
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);

    /* 回到空状态也要发一条空数组（不能因为长度为 0 就跳过） */
    a.state = (struct woodland_toplevel_state){0};
    assert(woodland_toplevel_diff_apply(&sent, &a) == CHANGED_STATE);
    assert(sent.state_len == 0);
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);
    woodland_toplevel_sent_finish(&sent);
}

static void test_diff_parent_sticky(void)
{
    static int parent_a, parent_b;
    struct woodland_toplevel_sent sent = {0};
    struct woodland_toplevel_attrs a = {.identifier = 1};

    /* parent_known == false：保留上次值（初始 NULL，不发） */
    a.parent_known = false;
    a.parent = &parent_a;
    assert(woodland_toplevel_diff_apply(&sent, &a) == (CHANGED_ID | CHANGED_STATE));
    assert(sent.parent == NULL);

    a.parent_known = true;
    assert(woodland_toplevel_diff_apply(&sent, &a) == CHANGED_PARENT);
    assert(sent.parent == &parent_a);
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);

    /* 父窗口存在但客户端拿不到同 client handle：不能发 null，保持旧值 */
    a.parent_known = false;
    a.parent = NULL;
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);
    assert(sent.parent == &parent_a);

    /* 视图变成根窗口：发一次 null */
    a.parent_known = true;
    a.parent = NULL;
    assert(woodland_toplevel_diff_apply(&sent, &a) == CHANGED_PARENT);
    assert(sent.parent == NULL);
    assert(woodland_toplevel_diff_apply(&sent, &a) == 0);

    a.parent = &parent_b;
    assert(woodland_toplevel_diff_apply(&sent, &a) == CHANGED_PARENT);
    assert(sent.parent == &parent_b);
    woodland_toplevel_sent_finish(&sent);
}

static void test_diff_null_guard_and_finish(void)
{
    struct woodland_toplevel_sent sent = {0};
    struct woodland_toplevel_attrs a = {.identifier = 3, .title = "t", .pid = 8};
    assert(woodland_toplevel_diff_apply(NULL, &a) == 0);
    assert(woodland_toplevel_diff_apply(&sent, NULL) == 0);
    assert(!sent.identifier_sent && !sent.pid_sent && sent.title == NULL);

    assert(woodland_toplevel_diff_apply(&sent, &a) ==
           (CHANGED_ID | CHANGED_PID | CHANGED_TITLE | CHANGED_STATE));
    woodland_toplevel_sent_finish(&sent);
    assert(sent.title == NULL && sent.app_id == NULL);
    assert(!sent.identifier_sent && !sent.pid_sent && !sent.state_sent);
    assert(sent.state_len == 0 && sent.parent == NULL);
    /* 幂等：已清零后再 finish 一次不崩；NULL 也不崩 */
    woodland_toplevel_sent_finish(&sent);
    woodland_toplevel_sent_finish(NULL);

    /* finish 后相当于全新 handle：首次快照重发 */
    assert(woodland_toplevel_diff_apply(&sent, &a) ==
           (CHANGED_ID | CHANGED_PID | CHANGED_TITLE | CHANGED_STATE));
    woodland_toplevel_sent_finish(&sent);
}

int main(void)
{
    test_empty();
    test_single_flags();
    test_all_flags_in_order();
    test_partial();
    test_capacity_clamp();
    test_null_guard();
    test_diff_first_snapshot();
    test_diff_title_and_app_id();
    test_diff_pid_latch();
    test_diff_state();
    test_diff_parent_sticky();
    test_diff_null_guard_and_finish();
    printf("foreign_toplevel: all assertions passed\n");
    return 0;
}
