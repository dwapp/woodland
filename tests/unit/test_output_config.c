// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>

#include "output.h"
#include "output_config.h"
#include "scene.h"
#include "woodland.h"

int main(void)
{
    char tmp_dir[] = "/tmp/woodland-test-output-config-XXXXXX";
    assert(mkdtemp(tmp_dir) != NULL);
    setenv("XDG_CONFIG_HOME", tmp_dir, 1);

    struct woodland_server server = {0};
    server.display = wl_display_create();
    server.event_loop = wl_display_get_event_loop(server.display);
    server.backend = wlr_headless_backend_create(server.event_loop);
    server.renderer = wlr_renderer_autocreate(server.backend);
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);
    server.scene = wlr_scene_create();

    assert(woodland_output_init(&server));

    /* 1. 空配置加载应返回 false */
    struct woodland_saved_outputs list = {0};
    assert(!woodland_saved_outputs_load(&list));

    /* 2. 创建一个 headless 输出并模拟具有物理 model 和 serial */
    struct wlr_output *out = wlr_headless_add_output(server.backend, 800, 600);
    assert(out != NULL);
    out->model = strdup("WOODLAND-PANEL");
    out->serial = strdup("SN123456");

    wl_signal_emit_mutable(&server.backend->events.new_output, out);

    /* 验证输出已进入链表和布局 */
    struct woodland_output *w_out = out->data;
    assert(w_out != NULL);
    struct wlr_box box = {0};
    wlr_output_layout_get_box(server.output_layout, out, &box);
    assert(box.width == 800 && box.height == 600);

    /* 3. 保存配置到 outputs.json */
    woodland_output_config_save(&server);

    /* 4. 读取验证 outputs.json */
    assert(woodland_saved_outputs_load(&list));
    assert(list.count == 1);
    const struct woodland_saved_output *saved = woodland_saved_outputs_find_by_name(&list, out->name);
    assert(saved != NULL);
    assert(saved->enabled == true);
    assert(saved->width == 800);
    assert(saved->height == 600);
    assert(saved->scale == 1.0);
    assert(saved->x == box.x && saved->y == box.y);
    assert(saved->output_id != NULL);
    assert(strcmp(saved->output_id, "WOODLAND-PANEL:SN123456") == 0);
    woodland_saved_outputs_finish(&list);

    /* 5. 模拟修改保存配置（例如缩放 1.5，坐标 100, 200，分辨率 1024x768，指定物理 id） */
    FILE *f = fopen("/tmp/test_outputs.json", "w");
    assert(f != NULL);
    fprintf(f, "[\n  {\n    \"name\": \"%s\",\n    \"id\": \"WOODLAND-PANEL:SN123456\",\n"
               "    \"enabled\": true,\n"
               "    \"x\": 100,\n    \"y\": 200,\n    \"width\": 1024,\n"
               "    \"height\": 768,\n    \"refresh\": 60000,\n"
               "    \"scale\": 1.500,\n    \"transform\": 0,\n    \"adaptive_sync\": false\n"
               "  },\n"
               "  {\n    \"name\": \"OFFLINE-1\",\n    \"enabled\": true,\n"
               "    \"x\": 1124,\n    \"y\": 200,\n    \"width\": 1920,\n"
               "    \"height\": 1080,\n    \"refresh\": 144000,\n"
               "    \"scale\": 2.000,\n    \"transform\": 1,\n    \"adaptive_sync\": true\n"
               "  }\n]\n", out->name);
    fclose(f);

    char dest_path[512];
    snprintf(dest_path, sizeof(dest_path), "%s/woodland/outputs.json", tmp_dir);
    assert(rename("/tmp/test_outputs.json", dest_path) == 0);

    /* 6. 测试多屏合并保存 & 单屏位置保护 (preservePosition)：
     * 当前只有 out 在线且在 (0, 0)，保存时不应把已配置的 (100, 200) 冲刷成 (0, 0)，且不丢弃 OFFLINE-1 */
    woodland_output_config_save(&server);

    assert(woodland_saved_outputs_load(&list));
    assert(list.count == 2);
    const struct woodland_saved_output *offline = woodland_saved_outputs_find_by_name(&list, "OFFLINE-1");
    assert(offline != NULL);
    assert(offline->width == 1920 && offline->height == 1080);
    assert(offline->refresh == 144000);
    assert(offline->scale == 2.0);
    assert(offline->transform == 1);
    assert(offline->adaptive_sync == true);

    const struct woodland_saved_output *preserved = woodland_saved_outputs_find(&list, out);
    assert(preserved != NULL);
    /* 验证 preservePosition 生效：保留了 100, 200 */
    assert(preserved->x == 100 && preserved->y == 200);
    woodland_saved_outputs_finish(&list);

    /* 7. 测试换端口名时通过物理 ID (model:serial) 命中 */
    struct wlr_output new_port_out = {0};
    new_port_out.name = "NEW-PORT-1";
    new_port_out.model = "WOODLAND-PANEL";
    new_port_out.serial = "SN123456";

    assert(woodland_saved_outputs_load(&list));
    const struct woodland_saved_output *by_id = woodland_saved_outputs_find(&list, &new_port_out);
    assert(by_id != NULL);
    assert(by_id->x == 100 && by_id->y == 200);
    woodland_saved_outputs_finish(&list);

    /* 8. 测试恢复函数 woodland_output_config_restore */
    struct wlr_output_state restore_state;
    wlr_output_state_init(&restore_state);
    int32_t rx = 0, ry = 0;
    bool restored = woodland_output_config_restore(w_out, &restore_state, &rx, &ry);
    assert(restored == true);
    assert(rx == 100 && ry == 200);
    wlr_output_state_finish(&restore_state);

    /* 9. uuid 持久化：畸形条目不崩溃、不陪葬；无序列号退回键带 model */
    assert(strlen(w_out->uuid) == 36);

    char uuids_path[512];
    snprintf(uuids_path, sizeof(uuids_path), "%s/woodland/output-uuids.json", tmp_dir);
    FILE *uf = fopen(uuids_path, "w");
    assert(uf != NULL);
    /* 第一条：重复 id 且第二个值非法（旧解析会 double-free）；
     * 第二条：本输出的合法条目，必须在坏条目之后仍被读到 */
    fprintf(uf, "[{\"id\":\"BAD\",\"id\":null,\"uuid\":\"junk\"},"
                "{\"id\":\"WOODLAND-PANEL:SN123456\","
                "\"uuid\":\"11111111-2222-4333-8444-555555555555\"}]\n");
    fclose(uf);

    assert(!woodland_output_uuid_assign(w_out)); /* 恢复已存值，不新生成 */
    assert(strcmp(w_out->uuid, "11111111-2222-4333-8444-555555555555") == 0);

    /* 无序列号输出：键带 model，同接口换型号不串号 */
    struct wlr_output *out2 = wlr_headless_add_output(server.backend, 1024, 768);
    assert(out2 != NULL);
    out2->model = strdup("OTHER-PANEL");
    wl_signal_emit_mutable(&server.backend->events.new_output, out2);
    struct woodland_output *w_out2 = out2->data;
    assert(w_out2 != NULL);
    assert(strlen(w_out2->uuid) == 36);
    assert(strcmp(w_out2->uuid, w_out->uuid) != 0);

    /* 合并落盘后：两条分配都在，退回键含 model */
    uf = fopen(uuids_path, "r");
    assert(uf != NULL);
    char uuids_text[4096] = {0};
    size_t uuids_len = fread(uuids_text, 1, sizeof(uuids_text) - 1, uf);
    fclose(uf);
    assert(uuids_len > 0);
    assert(strstr(uuids_text, "11111111-2222-4333-8444-555555555555") != NULL);
    /* 旧编码条目已被迁移到带种类标签的新键 */
    assert(strstr(uuids_text, "s:WOODLAND-PANEL:SN123456") != NULL);
    assert(strstr(uuids_text, "OTHER-PANEL@") != NULL);
    assert(strstr(uuids_text, w_out2->uuid) != NULL);

    free(out2->model);
    out2->model = NULL;
    wlr_output_destroy(out2);
    unlink(uuids_path);

    /* 10. 键空间碰撞：serial 带 "@<接口名>" 的设备与无序列号退回键
     * 不得撞车；注册表被写成同 uuid 时唯一性闸门必须让后接入者重号 */
    struct woodland_server fake_server = {0};
    wl_list_init(&fake_server.outputs);
    struct wlr_output fake_a = {.name = "DP-2", .model = "ABC", .serial = "Panel@DP-1"};
    struct wlr_output fake_b = {.name = "DP-1", .make = "ABC", .model = "Panel"};
    struct woodland_output fake_oa = {.server = &fake_server, .wlr_output = &fake_a};
    struct woodland_output fake_ob = {.server = &fake_server, .wlr_output = &fake_b};
    wl_list_insert(&fake_server.outputs, &fake_oa.link);
    wl_list_insert(&fake_server.outputs, &fake_ob.link);

    woodland_output_uuid_assign(&fake_oa);
    woodland_output_uuid_assign(&fake_ob);
    assert(strlen(fake_oa.uuid) == 36 && strlen(fake_ob.uuid) == 36);
    assert(strcmp(fake_oa.uuid, fake_ob.uuid) != 0);

    /* 重载后各自稳定、仍互异 */
    char uuid_a[37], uuid_b[37];
    memcpy(uuid_a, fake_oa.uuid, sizeof(uuid_a));
    memcpy(uuid_b, fake_ob.uuid, sizeof(uuid_b));
    fake_oa.uuid[0] = '\0';
    fake_ob.uuid[0] = '\0';
    woodland_output_uuid_assign(&fake_oa);
    woodland_output_uuid_assign(&fake_ob);
    assert(strcmp(fake_oa.uuid, uuid_a) == 0);
    assert(strcmp(fake_ob.uuid, uuid_b) == 0);

    /* 注册表手改成同 uuid：后接入者必须重新生成 */
    uf = fopen(uuids_path, "w");
    assert(uf != NULL);
    fprintf(uf, "[{\"id\":\"s:ABC:Panel%%40DP-1\","
                "\"uuid\":\"22222222-3333-4444-8555-666666666666\",\"fmt\":2},"
                "{\"id\":\"f:ABC:Panel@DP-1\","
                "\"uuid\":\"22222222-3333-4444-8555-666666666666\",\"fmt\":2}]\n");
    fclose(uf);
    fake_oa.uuid[0] = '\0';
    fake_ob.uuid[0] = '\0';
    woodland_output_uuid_assign(&fake_oa);
    woodland_output_uuid_assign(&fake_ob);
    assert(strcmp(fake_oa.uuid, "22222222-3333-4444-8555-666666666666") == 0);
    assert(strcmp(fake_ob.uuid, fake_oa.uuid) != 0);
    assert(strlen(fake_ob.uuid) == 36);

    wl_list_remove(&fake_oa.link);
    wl_list_remove(&fake_ob.link);
    unlink(uuids_path);

    /* 11. 双胞胎显示器（同 model+serial）：后到者用次级记录，
     * 先到者重连、以及重启后接入顺序互换，都找回各自 uuid */
    struct wlr_output twin_a = {.name = "DP-1", .model = "TWIN", .serial = "SN1"};
    struct wlr_output twin_b = {.name = "DP-2", .model = "TWIN", .serial = "SN1"};
    struct woodland_output twin_oa = {.server = &fake_server, .wlr_output = &twin_a};
    struct woodland_output twin_ob = {.server = &fake_server, .wlr_output = &twin_b};
    wl_list_insert(&fake_server.outputs, &twin_oa.link);
    wl_list_insert(&fake_server.outputs, &twin_ob.link);

    woodland_output_uuid_assign(&twin_oa);
    woodland_output_uuid_assign(&twin_ob);
    assert(strlen(twin_oa.uuid) == 36 && strlen(twin_ob.uuid) == 36);
    assert(strcmp(twin_oa.uuid, twin_ob.uuid) != 0);
    char twin_uuid_a[37], twin_uuid_b[37];
    memcpy(twin_uuid_a, twin_oa.uuid, sizeof(twin_uuid_a));
    memcpy(twin_uuid_b, twin_ob.uuid, sizeof(twin_uuid_b));

    /* A 拔下重连（B 在线）：找回 u1，不是 B 的 u2 也不是新的 */
    twin_oa.uuid[0] = '\0';
    woodland_output_uuid_assign(&twin_oa);
    assert(strcmp(twin_oa.uuid, twin_uuid_a) == 0);

    /* 重启后 B 先接入：B 命中自己的次级记录，A 仍找回 u1 */
    twin_oa.uuid[0] = '\0';
    twin_ob.uuid[0] = '\0';
    woodland_output_uuid_assign(&twin_ob);
    woodland_output_uuid_assign(&twin_oa);
    assert(strcmp(twin_ob.uuid, twin_uuid_b) == 0);
    assert(strcmp(twin_oa.uuid, twin_uuid_a) == 0);

    wl_list_remove(&twin_oa.link);
    wl_list_remove(&twin_ob.link);
    unlink(uuids_path);

    /* 12. 旧键文本撞上现行键：model 含 "s:" 的设备不得把别人的
     * 现行记录当旧记录迁走 */
    struct wlr_output amb_1 = {.name = "DP-1", .model = "Panel", .serial = "123"};
    struct wlr_output amb_2 = {.name = "DP-2", .model = "s:Panel", .serial = "123"};
    struct woodland_output amb_o1 = {.server = &fake_server, .wlr_output = &amb_1};
    struct woodland_output amb_o2 = {.server = &fake_server, .wlr_output = &amb_2};
    wl_list_insert(&fake_server.outputs, &amb_o1.link);
    wl_list_insert(&fake_server.outputs, &amb_o2.link);

    woodland_output_uuid_assign(&amb_o1);
    woodland_output_uuid_assign(&amb_o2);
    assert(strlen(amb_o1.uuid) == 36 && strlen(amb_o2.uuid) == 36);
    assert(strcmp(amb_o1.uuid, amb_o2.uuid) != 0);
    char amb_uuid_1[37];
    memcpy(amb_uuid_1, amb_o1.uuid, sizeof(amb_uuid_1));

    /* amb_1 重连：记录没被 amb_2 迁走，找回原 uuid */
    amb_o1.uuid[0] = '\0';
    woodland_output_uuid_assign(&amb_o1);
    assert(strcmp(amb_o1.uuid, amb_uuid_1) == 0);

    wl_list_remove(&amb_o1.link);
    wl_list_remove(&amb_o2.link);
    unlink(uuids_path);

    /* 13. 保存不得把未迁移的旧记录误标 fmt=2：两条旧记录先后接入，
     * 第二台仍找回自己的 uuid */
    uf = fopen(uuids_path, "w");
    assert(uf != NULL);
    fprintf(uf, "[{\"id\":\"Panel:A\",\"uuid\":\"33333333-4444-4555-8666-777777777777\"},"
                "{\"id\":\"Panel:B\",\"uuid\":\"44444444-5555-4666-8777-888888888888\"}]\n");
    fclose(uf);

    struct wlr_output leg_a = {.name = "DP-1", .model = "Panel", .serial = "A"};
    struct wlr_output leg_b = {.name = "DP-2", .model = "Panel", .serial = "B"};
    struct woodland_output leg_oa = {.server = &fake_server, .wlr_output = &leg_a};
    struct woodland_output leg_ob = {.server = &fake_server, .wlr_output = &leg_b};
    wl_list_insert(&fake_server.outputs, &leg_oa.link);
    wl_list_insert(&fake_server.outputs, &leg_ob.link);

    woodland_output_uuid_assign(&leg_oa); /* 迁移 A 并触发保存 */
    assert(strcmp(leg_oa.uuid, "33333333-4444-4555-8666-777777777777") == 0);
    woodland_output_uuid_assign(&leg_ob); /* B 的旧记录不能被上次保存误标 */
    assert(strcmp(leg_ob.uuid, "44444444-5555-4666-8777-888888888888") == 0);

    wl_list_remove(&leg_oa.link);
    wl_list_remove(&leg_ob.link);
    unlink(uuids_path);

    /* 销毁测试资源 */
    free(out->model);
    free(out->serial);
    out->model = NULL;
    out->serial = NULL;

    wlr_output_destroy(out);
    woodland_output_finish(&server);
    wlr_scene_node_destroy(&server.scene->tree.node);
    server.scene = NULL;
    wlr_allocator_destroy(server.allocator);
    wlr_renderer_destroy(server.renderer);
    wlr_backend_destroy(server.backend);
    wl_display_destroy(server.display);

    /* 清理临时目录 */
    unlink(dest_path);
    char dir_path[512];
    snprintf(dir_path, sizeof(dir_path), "%s/woodland", tmp_dir);
    rmdir(dir_path);
    rmdir(tmp_dir);

    return 0;
}
