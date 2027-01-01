// SPDX-License-Identifier: GPL-2.0-only
#undef NDEBUG
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ipc.h"
#include "ipc_internal.h"
#include "trace.h"
#include "util/json.h"
#include "woodland.h"
#include "woodland_config.h"
#include "workspace.h"

static void test_next_token(void) {
    char tok[128];
    const char *p = "  plain   \"foo bar\" title=\"hello world\" escaped=\"a\\\"b\\\\c\"  ";

    p = woodland_ipc_next_token(p, tok, sizeof(tok));
    assert(p != NULL && strcmp(tok, "plain") == 0);

    p = woodland_ipc_next_token(p, tok, sizeof(tok));
    assert(p != NULL && strcmp(tok, "foo bar") == 0);

    p = woodland_ipc_next_token(p, tok, sizeof(tok));
    assert(p != NULL && strcmp(tok, "title=hello world") == 0);

    p = woodland_ipc_next_token(p, tok, sizeof(tok));
    assert(p != NULL && strcmp(tok, "escaped=a\"b\\c") == 0);

    p = woodland_ipc_next_token(p, tok, sizeof(tok));
    assert(p == NULL);

    /* 空引号参数（title="" / ""） */
    p = "  title=\"\"  \"\" ";
    p = woodland_ipc_next_token(p, tok, sizeof(tok));
    assert(p != NULL && strcmp(tok, "title=") == 0);
    p = woodland_ipc_next_token(p, tok, sizeof(tok));
    assert(p != NULL && strcmp(tok, "") == 0);
    assert(woodland_ipc_next_token(p, tok, sizeof(tok)) == NULL);
}

static void test_rgb_delta(void) {
    uint8_t px[4] = {100, 150, 200, 255};
    assert(woodland_ipc_rgb_delta(px, 0x6496c8u) == 0);
    assert(woodland_ipc_rgb_delta(px, 0x6296c8u) == 2);
    assert(woodland_ipc_rgb_delta(px, 0x6491c8u) == 5);
    assert(woodland_ipc_rgb_delta(px, 0x6496ffu) == 55);
}

static void test_parse_hex_rgb(void) {
    uint32_t rgb = 0;

    assert(woodland_ipc_parse_hex_rgb("#f7f7f7", &rgb) && rgb == 0xf7f7f7u);
    assert(woodland_ipc_parse_hex_rgb("333333", &rgb) && rgb == 0x333333u);
    assert(woodland_ipc_parse_hex_rgb("#FF00AA", &rgb) && rgb == 0xff00aau);

    assert(!woodland_ipc_parse_hex_rgb(NULL, &rgb));
    assert(!woodland_ipc_parse_hex_rgb("", &rgb));
    assert(!woodland_ipc_parse_hex_rgb("#12345", &rgb));
    assert(!woodland_ipc_parse_hex_rgb("#1234567", &rgb));
    assert(!woodland_ipc_parse_hex_rgb("#zzzzzz", &rgb));
    assert(!woodland_ipc_parse_hex_rgb("12345g", &rgb));
}

static bool dispatch_cmd(struct woodland_server *server, const char *line, char *buf,
                         size_t cap) {
    struct woodland_json out;
    woodland_json_init(&out);
    bool ok = woodland_ipc_dispatch(server, line, &out);
    assert(woodland_json_ok(&out));
    assert(woodland_json_len(&out) < cap);
    snprintf(buf, cap, "%s", woodland_json_data(&out));
    woodland_json_finish(&out);
    return ok;
}

/* 记录 apply_side_effects 钩子被调用的次数 */
static int g_side_effects_calls;
static void counting_side_effects(struct woodland_server *server) {
    (void)server;
    g_side_effects_calls++;
}

/*
 * reload_config 必须在成功重载后跑与 SIGHUP 相同的后置刷新。
 * 回归点：曾只调 woodland_config_reload 而不刷新在线设备，
 * wctl reload 回 ok:true 却没有把 [input.touchpad] / 输出缩放重新落到设备上。
 */
static void test_reload_runs_side_effects(void) {
    char tmpdir[] = "/tmp/woodland_ipc_reload_XXXXXX";
    char *dir = mkdtemp(tmpdir);
    assert(dir != NULL);

    char path[512];
    snprintf(path, sizeof(path), "%s/config.toml", dir);
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fputs("[input.touchpad]\ntap_to_click = true\n", f);
    fclose(f);

    struct woodland_server server = {0};
    wl_list_init(&server.views);
    wl_list_init(&server.outputs);
    wl_list_init(&server.workspaces);
    wl_list_init(&server.keyboards);
    wl_list_init(&server.touchpads);
    server.config = woodland_config_load(path);
    assert(server.config != NULL);

    static const struct woodland_config_ops ops = {
        .apply_side_effects = counting_side_effects,
    };
    server.hooks.config = &ops;
    /* reload 会改动在线设备（缩放/触摸板），属于写命令，必须开 --debug-ctl */
    server.debug_ctl = true;
    g_side_effects_calls = 0;

    char buf[32768];
    assert(dispatch_cmd(&server, "reload", buf, sizeof(buf)));
    /* 成功重载 -> 后置刷新必须被调一次，且只有一次 */
    assert(strstr(buf, "\"reloaded\":true") != NULL);
    assert(g_side_effects_calls == 1);

    /* 写坏配置文件：重载失败，后置刷新不得被调用 */
    f = fopen(path, "wb");
    assert(f != NULL);
    fputs("[general\nbroken\n", f);
    fclose(f);

    g_side_effects_calls = 0;
    assert(!dispatch_cmd(&server, "reload", buf, sizeof(buf)));
    assert(strstr(buf, "\"reloaded\":false") != NULL);
    assert(g_side_effects_calls == 0);

    /*
     * 未开 --debug-ctl：reload 必须被拒，且不改任何状态。
     * 它会把文件里的触摸板/输出缩放重新落到在线设备上，与 move/focus 同属
     * 写操作，不能因为“历史上就开放”而绕过默认只读约束。
     */
    server.debug_ctl = false;
    g_side_effects_calls = 0;
    const char *good = "[input.touchpad]\ntap_to_click = true\n";
    f = fopen(path, "wb");
    assert(f != NULL);
    fputs(good, f);
    fclose(f);
    struct woodland_config *before = server.config;
    assert(!dispatch_cmd(&server, "reload", buf, sizeof(buf)));
    assert(strstr(buf, "--debug-ctl") != NULL);
    assert(server.config == before);
    assert(g_side_effects_calls == 0);

    woodland_config_destroy(server.config);
    unlink(path);
    rmdir(dir);
}

int main(void) {
    test_next_token();
    test_parse_hex_rgb();
    test_rgb_delta();
    test_reload_runs_side_effects();

    struct woodland_server server = {0};
    wl_list_init(&server.views);
    wl_list_init(&server.outputs);
    wl_list_init(&server.workspaces);

    char buf[32768];
    char expected_ver[32];
    snprintf(expected_ver, sizeof(expected_ver), "\"schema_version\":%d",
             WOODLAND_IPC_SCHEMA_VERSION);

    /* help 列出 pixel / screenshot / wait 且都带 fields，并包含 schema_version */
    assert(dispatch_cmd(&server, "help", buf, sizeof(buf)));
    assert(strstr(buf, expected_ver) != NULL);
    assert(strstr(buf, "\"name\":\"schema_version\"") != NULL);
    assert(strstr(buf, "\"name\":\"pixel\"") != NULL);
    assert(strstr(buf, "\"name\":\"screenshot\"") != NULL);
    assert(strstr(buf, "\"name\":\"wait\"") != NULL);
    assert(strstr(buf, "\"fields\":[{\"name\":") != NULL);

    /* get_tree 顶层导出 schema_version */
    assert(dispatch_cmd(&server, "get_tree", buf, sizeof(buf)));
    assert(strstr(buf, "\"cmd\":\"get_tree\"") != NULL);
    assert(strstr(buf, expected_ver) != NULL);

    /*
     * 别名路由：命令表化之后，别名只活在 ipc_commands[].names[] 里——写错一个
     * 字符、或者漏了一条，既没有编译期报错，也不会被 canonical 名的用例发现。
     * 这里只断言"路由到了正确 handler"（响应里的 cmd 字段），不假设 handler
     * 本身成功（self_check 在空 server 上会真报 failures，reload 无配置文件返回
     * ok:false，都属于正常）。
     */
    (void)dispatch_cmd(&server, "self-check", buf, sizeof(buf));
    assert(strstr(buf, "\"cmd\":\"self_check\"") != NULL);
    assert(strstr(buf, "unknown command") == NULL);

    assert(dispatch_cmd(&server, "config", buf, sizeof(buf)));
    assert(strstr(buf, "\"cmd\":\"get_config\"") != NULL);
    assert(strstr(buf, "unknown command") == NULL);

    (void)dispatch_cmd(&server, "reload", buf, sizeof(buf));
    assert(strstr(buf, "\"cmd\":\"reload_config\"") != NULL);
    assert(strstr(buf, "unknown command") == NULL);

    /* pixel: 参数错误与无渲染器安全报错 */
    assert(!dispatch_cmd(&server, "pixel", buf, sizeof(buf)));
    assert(strstr(buf, "\"ok\":false") != NULL);
    assert(!dispatch_cmd(&server, "pixel 10", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "pixel 10 abc", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "pixel 10 20 30", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "pixel 10 20", buf, sizeof(buf)));
    assert(strstr(buf, "\"cmd\":\"pixel\"") != NULL);
    assert(strstr(buf, "\"ok\":false") != NULL);

    /* screenshot: 参数校验 */
    assert(!dispatch_cmd(&server, "screenshot --region bad", buf, sizeof(buf)));
    assert(strstr(buf, "\"ok\":false") != NULL);
    assert(!dispatch_cmd(&server, "screenshot --expect nope", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "screenshot --tolerance 999", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "screenshot --bogus", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "screenshot 0 0 0 10", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "screenshot --region 2147483640,0,100,100", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "screenshot --dump-ppm /tmp/should-not-exist.ppm", buf, sizeof(buf)));
    assert(strstr(buf, "--debug-ctl") != NULL);
    server.debug_ctl = true;
    assert(!dispatch_cmd(&server, "screenshot --output missing", buf, sizeof(buf)));
    server.debug_ctl = false;
    assert(!dispatch_cmd(&server, "screenshot", buf, sizeof(buf)));
    assert(strstr(buf, "\"cmd\":\"screenshot\"") != NULL);

    /* key: 默认只读拒绝，启用 --debug-ctl 后无虚拟键盘明确报错，help 列出 key */
    assert(!dispatch_cmd(&server, "key 30 tap", buf, sizeof(buf)));
    assert(strstr(buf, "--debug-ctl") != NULL);
    server.debug_ctl = true;
    assert(dispatch_cmd(&server, "help", buf, sizeof(buf)));
    assert(strstr(buf, "\"name\":\"key\"") != NULL);
    assert(!dispatch_cmd(&server, "key 30 tap", buf, sizeof(buf)));
    assert(strstr(buf, "debug keyboard unavailable") != NULL);
    server.debug_ctl = false;

    /* wait snap_preview */
    assert(dispatch_cmd(&server, "wait snap_preview active=0", buf, sizeof(buf)));
    assert(strstr(buf, "\"matched\":true") != NULL);
    assert(!dispatch_cmd(&server, "wait snap_preview active=1", buf, sizeof(buf)));
    assert(strstr(buf, "\"matched\":false") != NULL);

    /* wait: 坏条件、未知参数、同步命中/未命中 */
    assert(!dispatch_cmd(&server, "wait", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "wait unknown_cond", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "wait view_mapped bogus=1", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "wait view_count", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "wait view_count min=5 max=2", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "wait workspace", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "wait pixel x=1 y=2 hex=bad", buf, sizeof(buf)));
    assert(!dispatch_cmd(&server, "wait trace what=action timeout=0", buf, sizeof(buf)));

    /* 未开 --trace 时 wait trace 应立即明确报错 */
    assert(!dispatch_cmd(&server, "wait trace what=action", buf, sizeof(buf)));
    assert(strstr(buf, "trace is disabled") != NULL);

    assert(dispatch_cmd(&server, "wait view_unmapped kind=x11", buf, sizeof(buf)));
    assert(strstr(buf, "\"matched\":true") != NULL);

    assert(dispatch_cmd(&server, "wait view_count count=0", buf, sizeof(buf)));
    assert(strstr(buf, "\"ok\":true") != NULL);
    assert(strstr(buf, "\"matched\":true") != NULL);
    assert(strstr(buf, "\"count\":0") != NULL);

    assert(!dispatch_cmd(&server, "wait view_count count=1", buf, sizeof(buf)));
    assert(strstr(buf, "\"ok\":false") != NULL);
    assert(strstr(buf, "\"matched\":false") != NULL);

    assert(dispatch_cmd(&server, "wait focus none=1", buf, sizeof(buf)));
    assert(strstr(buf, "\"ok\":true") != NULL);
    assert(strstr(buf, "\"matched\":true") != NULL);

    struct woodland_workspace ws = {.name = "1"};
    server.active_workspace = &ws;
    assert(dispatch_cmd(&server, "wait workspace name=1", buf, sizeof(buf)));
    assert(strstr(buf, "\"matched\":true") != NULL);
    assert(!dispatch_cmd(&server, "wait workspace name=2", buf, sizeof(buf)));
    assert(strstr(buf, "\"matched\":false") != NULL);

    /* trace 条件匹配与未匹配 */
    woodland_trace_init(true);
    woodland_trace_add("action", 42, "hello world");
    assert(!dispatch_cmd(&server, "wait trace what=action detail=missing", buf, sizeof(buf)));
    assert(dispatch_cmd(&server, "wait trace what=action detail=hello obj=42", buf, sizeof(buf)));
    assert(strstr(buf, "\"ok\":true") != NULL);
    assert(strstr(buf, "\"matched\":true") != NULL);
    woodland_trace_finish();

    return 0;
}
