// SPDX-License-Identifier: GPL-2.0-only
/*
 * output_config_core 单测：outputs.json / output-uuids.json 的解析、合并、格式校验。
 * 只链 output_config_core_lib，输入是 JSON 文本，不建 display、不碰文件系统。
 */
#include <assert.h>
#include <stdlib.h>
#include <string.h>

#include "output_config_core.h"

static void test_parse_basic(void)
{
    const char *json = "[{\"name\":\"DP-1\",\"id\":\"M:S1\",\"enabled\":true,"
                       "\"x\":10,\"y\":20,\"width\":1920,\"height\":1080,\"refresh\":60000,"
                       "\"scale\":1.5,\"transform\":1,\"adaptive_sync\":true},"
                       "{\"name\":\"HDMI-A-1\",\"enabled\":false}]";
    struct woodland_saved_outputs list;
    bool ok = woodland_saved_outputs_parse(json, &list);
    assert(ok);
    (void)ok;
    assert(list.count == 2);
    assert(strcmp(list.items[0].name, "DP-1") == 0);
    assert(list.items[0].output_id && strcmp(list.items[0].output_id, "M:S1") == 0);
    assert(list.items[0].enabled && list.items[0].x == 10 && list.items[0].y == 20);
    assert(list.items[0].width == 1920 && list.items[0].height == 1080);
    assert(list.items[0].refresh == 60000 && list.items[0].scale == 1.5);
    assert(list.items[0].adaptive_sync);
    assert(strcmp(list.items[1].name, "HDMI-A-1") == 0 && list.items[1].output_id == NULL);
    assert(!list.items[1].enabled);
    woodland_saved_outputs_finish(&list);
    assert(list.count == 0 && list.items == NULL);
}

static void test_parse_bad_input(void)
{
    struct woodland_saved_outputs list;
    /* 顶层不是数组 */
    bool ok = woodland_saved_outputs_parse("{\"name\":\"x\"}", &list);
    assert(!ok);
    assert(list.count == 0);
    ok = woodland_saved_outputs_parse("", &list);
    assert(!ok);
    ok = woodland_saved_outputs_parse(NULL, &list);
    assert(!ok);
    ok = woodland_saved_outputs_parse("[]", NULL);
    assert(!ok);
    /* 空数组合法 */
    ok = woodland_saved_outputs_parse("[]", &list);
    assert(ok);
    assert(list.count == 0);
    woodland_saved_outputs_finish(&list);
    /* 坏条目只跳过自己，后面的合法条目保留 */
    ok = woodland_saved_outputs_parse("[{\"name\":\"A\"},{\"width\":},{\"name\":\"C\"}]", &list);
    assert(ok);
    assert(list.count == 2);
    assert(strcmp(list.items[0].name, "A") == 0);
    assert(strcmp(list.items[1].name, "C") == 0);
    woodland_saved_outputs_finish(&list);
    /* 截断的文本不崩 */
    ok = woodland_saved_outputs_parse("[{\"name\":\"A\"", &list);
    assert(ok || list.count == 0);
    (void)ok;
    woodland_saved_outputs_finish(&list);
    woodland_saved_outputs_finish(NULL);
}

static void test_find_and_upsert(void)
{
    struct woodland_saved_outputs list = {0};
    struct woodland_saved_output a = {.name = "DP-1", .output_id = "M:S1", .x = 0, .y = 0,
                                      .width = 1920, .height = 1080, .scale = 1.0};
    struct woodland_saved_output b = {.name = "DP-2", .x = 1920, .y = 0, .scale = 1.0};
    woodland_saved_outputs_upsert(&list, &a, false);
    woodland_saved_outputs_upsert(&list, &b, false);
    assert(list.count == 2);

    /* 物理标识优先于名字 */
    const struct woodland_saved_output *hit =
        woodland_saved_outputs_find_by_identity(&list, "M:S1", "whatever");
    assert(hit && strcmp(hit->name, "DP-1") == 0);
    /* 标识不命中回退名字；无标识只能按名字 */
    hit = woodland_saved_outputs_find_by_identity(&list, "M:nope", "DP-2");
    assert(hit && strcmp(hit->name, "DP-2") == 0);
    hit = woodland_saved_outputs_find_by_identity(&list, NULL, "DP-2");
    assert(hit && strcmp(hit->name, "DP-2") == 0);
    assert(!woodland_saved_outputs_find_by_identity(&list, NULL, "none"));
    assert(!woodland_saved_outputs_find_by_name(&list, NULL));

    /* 同标识换名字：替换而不是追加；preserve_position 保留旧坐标 */
    struct woodland_saved_output a2 = {.name = "DP-3", .output_id = "M:S1", .x = 500, .y = 600,
                                       .width = 2560, .height = 1440, .scale = 2.0};
    woodland_saved_outputs_upsert(&list, &a2, true);
    assert(list.count == 2);
    hit = woodland_saved_outputs_find_by_name(&list, "DP-3");
    assert(hit && hit->x == 0 && hit->y == 0 && hit->width == 2560 && hit->scale == 2.0);
    /* 不保留位置时采用新坐标 */
    woodland_saved_outputs_upsert(&list, &a2, false);
    hit = woodland_saved_outputs_find_by_name(&list, "DP-3");
    assert(hit && hit->x == 500 && hit->y == 600);
    /* 深拷贝：改 entry 不影响列表 */
    assert(hit->name != a2.name);
    (void)hit;
    woodland_saved_outputs_finish(&list);
}

static void test_uuid(void)
{
    assert(woodland_uuid_format_valid("0123abcd-4567-89ab-cdef-0123456789ab"));
    assert(!woodland_uuid_format_valid("0123ABCD-4567-89ab-cdef-0123456789ab")); /* 大写 */
    assert(!woodland_uuid_format_valid("0123abcd-4567-89ab-cdef-0123456789a"));  /* 短 */
    assert(!woodland_uuid_format_valid("0123abcd_4567-89ab-cdef-0123456789ab")); /* 分隔符 */
    assert(!woodland_uuid_format_valid("0123abcd-4567-89ab-cdef-0123456789ag")); /* 非 hex */
    assert(!woodland_uuid_format_valid(NULL));

    char out[64];
    woodland_uuid_key_escape("a:b@c#d%e", out, sizeof(out));
    assert(strcmp(out, "a%3Ab%40c%23d%25e") == 0);
    woodland_uuid_key_escape("plain", out, sizeof(out));
    assert(strcmp(out, "plain") == 0);
    /* 小缓冲区：截断但必须 NUL 结尾 */
    char small[6];
    woodland_uuid_key_escape("::::::", small, sizeof(small));
    assert(strlen(small) < sizeof(small));

    struct woodland_uuid_list list;
    const char *json = "[{\"id\":\"s:M:S\",\"uuid\":\"0123abcd-4567-89ab-cdef-0123456789ab\",\"fmt\":2},"
                       "{\"id\":\"old\",\"uuid\":\"x\",\"fmt\":7},"
                       "{\"id\":5},"
                       "{\"id\":\"legacy\",\"uuid\":\"y\"}]";
    bool ok = woodland_uuid_list_parse(json, &list);
    assert(ok);
    assert(list.count == 3);
    assert(list.items[0].fmt == 2 && strcmp(list.items[0].id, "s:M:S") == 0);
    /* 非 2 的 fmt 一律归一成旧编码 0 */
    assert(list.items[1].fmt == 0 && list.items[2].fmt == 0);
    assert(list.items[2].id && strcmp(list.items[2].id, "legacy") == 0);
    woodland_uuid_list_finish(&list);
    assert(list.count == 0);

    ok = woodland_uuid_list_parse("{}", &list);
    assert(!ok);
    ok = woodland_uuid_list_parse("[]", &list);
    assert(ok && list.count == 0);
    (void)ok;
    woodland_uuid_list_finish(&list);
}

int main(void)
{
    test_parse_basic();
    test_parse_bad_input();
    test_find_and_upsert();
    test_uuid();
    return 0;
}
