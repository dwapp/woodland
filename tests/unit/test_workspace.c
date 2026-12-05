// SPDX-License-Identifier: GPL-2.0-only
/*
 * 工作区单测：每输出一个工作区组、稳定 id、配置项个数、跨组切换与输出热插拔。
 *
 * 组模型的关键不变量：
 *   - 组内工作区数量由 general.workspace_count 决定，不再硬编码 10；
 *   - 每个工作区有稳定 id（ws-<组序号>-<工作区序号>），ext-workspace 拿它当 handle id；
 *   - 只切 active_group 的活动工作区，别的组当前显示什么不受影响；
 *   - 输出拔掉只让组“脱离”，工作区与窗口都留着，输出回来优先复用游离组。
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/types/wlr_seat.h>
#include "scene.h"
#include "output.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"
#include "workspace.h"

#include "harness.h"

static size_t group_count(struct woodland_workspace_group *group)
{
    return wl_list_length(&group->workspaces);
}

static struct woodland_output *output_for(struct woodland_server *server,
                                          struct wlr_output *wlr_output)
{
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (output->wlr_output == wlr_output) {
            return output;
        }
    }
    return NULL;
}

int main(void)
{
    struct woodland_server server = {0};
    struct wlr_output *out1 = test_server_init(&server, 800, 600);
    assert(out1 != NULL);
    server.seat = wlr_seat_create(server.display, "test-seat");
    assert(server.seat);

    assert(woodland_workspace_init(&server));

    struct woodland_output *wo1 = output_for(&server, out1);
    assert(wo1 != NULL);

    /* ---------- 默认组：绑定唯一输出，按默认 10 个建工作区 ---------- */
    struct woodland_workspace_group *g1 = woodland_workspace_active_group(&server);
    assert(g1 != NULL);
    assert(g1->output == wo1);
    assert(g1->serial == 1);
    assert(group_count(g1) == 10);
    /* 扁平索引与组内枚举同步，旧的遍历方式不会掉队。 */
    assert(wl_list_length(&server.workspaces) == 10);

    struct woodland_workspace *ws1 = g1->active;
    assert(ws1 != NULL);
    assert(strcmp(ws1->name, "1") == 0);
    assert(server.active_workspace == ws1);
    /* 稳定 id 由组序号 + 组内序号拼成，跨热插拔不变 */
    assert(strcmp(ws1->id, "ws-1-1") == 0);

    /* 工作区 1 enabled，其余 disabled */
    struct woodland_workspace *ws;
    wl_list_for_each(ws, &g1->workspaces, group_link) {
        if (ws == ws1) {
            assert(ws->tree->node.enabled == true);
        } else {
            assert(ws->tree->node.enabled == false);
        }
        assert(ws->group == g1);
        assert(strncmp(ws->id, "ws-1-", 5) == 0);
    }

    /* by_name / by_name_in_group 查找 */
    struct woodland_workspace *ws10 = woodland_workspace_by_name(&server, "10");
    assert(ws10 != NULL);
    assert(strcmp(ws10->name, "10") == 0);
    assert(strcmp(ws10->id, "ws-1-10") == 0);
    assert(woodland_workspace_by_name(&server, "11") == NULL);
    assert(woodland_workspace_by_name_in_group(g1, "10") == ws10);

    /* is_active：只认“自己组的活动工作区 + 该组仍绑在输出上” */
    assert(woodland_workspace_is_active(ws1));
    assert(!woodland_workspace_is_active(ws10));
    assert(!woodland_workspace_is_active(NULL));

    /* 切换工作区后清键盘焦点 */
    struct woodland_workspace *ws3 =
        woodland_workspace_by_name(&server, "3");
    assert(ws3 != NULL);
    woodland_workspace_switch(&server, ws3);
    assert(server.active_workspace == ws3);
    assert(g1->active == ws3);
    assert(g1->previous == ws1);
    assert(ws3->tree->node.enabled == true);
    assert(server.seat->keyboard_state.focused_surface == NULL);
    assert(ws1->tree->node.enabled == false);
    assert(woodland_workspace_is_active(ws3));
    assert(!woodland_workspace_is_active(ws1));

    /*
     * ---------- 切到别的工作区时，旧焦点视图必须真的清掉激活态 ----------
     *
     * 这是"两个窗口标题栏同时亮"的成因：woodland_focus_current() 用
     * “是否活动工作区”判断可聚焦，如果先改 active_workspace 再清焦点，
     * 旧视图已经不可聚焦、headless 下又没有键盘设备可反查，就"找不到是谁"了
     * ——它的 activated / SSD / foreign-toplevel 会一直亮着，等新焦点设上来
     * 就有两个激活窗口。
     */
    woodland_workspace_switch(&server, ws1);
    assert(server.active_workspace == ws1);

    struct woodland_view v = {
        .server = &server,
        .type = WOODLAND_VIEW_XDG,
        .mapped = true,
        .workspace = ws1,
        .activated = true,
    };
    wl_list_insert(&server.views, &v.link);
    server.focused_view = &v;
    /* 假的 xdg 视图没有真实 toplevel，看 activated 这个真值就够 */
    assert(v.activated);

    /* restore_focus=false 正是 woodland_focus_view() 跨工作区聚焦走的路径 */
    woodland_workspace_switch_focus(&server, ws3, false);
    assert(server.active_workspace == ws3);
    assert(server.focused_view == NULL);
    assert(v.activated == false);   /* 漏清这里就会留成第二个激活视图 */

    wl_list_remove(&v.link);

    /* ---------- 第二个输出：独立成组，互不干扰 ---------- */
    struct wlr_output *out2 = wlr_headless_add_output(server.backend, 1024, 768);
    assert(out2 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out2);

    struct woodland_output *wo2 = output_for(&server, out2);
    assert(wo2 != NULL);
    struct woodland_workspace_group *g2 = woodland_workspace_group_for_output(&server, wo2);
    assert(g2 != NULL);
    assert(g2 != g1);
    assert(g2->serial == 2);
    assert(group_count(g2) == 10);
    assert(strcmp(woodland_workspace_active_for_output(&server, wo2)->name, "1") == 0);
    /* 新输出来了也不抢焦点：活动组仍是第一个输出那组 */
    assert(server.active_group == g1);
    assert(g1->active == ws3);

    /* 跨组切换：只改目标组自己的活动工作区 */
    struct woodland_workspace *g2ws2 = woodland_workspace_by_name_in_group(g2, "2");
    assert(g2ws2 != NULL);
    assert(strcmp(g2ws2->id, "ws-2-2") == 0);
    woodland_workspace_switch_focus(&server, g2ws2, false);
    assert(server.active_group == g2);
    assert(server.active_workspace == g2ws2);
    assert(g2->active == g2ws2);
    assert(g1->active == ws3);
    assert(g1->tree->node.enabled == true);
    assert(ws3->tree->node.enabled == true);

    /* adjacent 只在组内移动，走到边界返回 NULL（不绕回） */
    struct woodland_workspace *prev_ws = woodland_workspace_adjacent(&server, false);
    assert(prev_ws != NULL && strcmp(prev_ws->name, "1") == 0);
    struct woodland_workspace *g2ws3 = woodland_workspace_by_name_in_group(g2, "3");
    assert(woodland_workspace_adjacent(&server, true) == g2ws3);

    struct woodland_workspace *g2ws10 = woodland_workspace_by_name_in_group(g2, "10");
    assert(g2ws10 != NULL);
    woodland_workspace_switch_focus(&server, g2ws10, false);
    assert(woodland_workspace_adjacent(&server, true) == NULL);
    woodland_workspace_switch_focus(&server, g2ws2, false);
    assert(server.active_workspace == g2ws2);

    /* ---------- 拔掉第二个输出：组脱离，工作区与窗口保留 ---------- */
    wlr_output_destroy(out2);

    assert(g2->output == NULL);
    assert(g2->wlr_output == NULL);
    assert(g2->tree->node.enabled == false);
    assert(group_count(g2) == 10);
    assert(woodland_workspace_by_name_in_group(g2, "2") == g2ws2);
    assert(!woodland_workspace_is_active(g2ws2));
    /* 活动组回落到仍有输出的那个组 */
    assert(server.active_group == g1);
    assert(server.active_workspace == ws3);
    assert(wl_list_length(&server.workspace_groups) == 2);

    /* 游离组的 ext handle 仍活着：ACTIVATE 到达时必须被拒，不能把活动组
     * 指到隐藏的树上（否则 sync 前用户看到黑屏且焦点回不来）。 */
    woodland_workspace_switch_focus(&server, g2ws2, false);
    assert(server.active_group == g1);
    assert(server.active_workspace == ws3);
    assert(g2->active == g2ws2);   /* 组内部记账也不该被改 */

    /* ---------- 重新插一块屏：复用游离组，不新建 ---------- */
    struct wlr_output *out3 = wlr_headless_add_output(server.backend, 1280, 800);
    assert(out3 != NULL);
    wl_signal_emit_mutable(&server.backend->events.new_output, out3);

    struct woodland_output *wo3 = output_for(&server, out3);
    assert(wo3 != NULL);
    assert(woodland_workspace_group_for_output(&server, wo3) == g2);
    assert(server.workspace_group_serial == 2);   /* 没有多出一个组 */
    assert(g2->output == wo3);
    assert(g2->tree->node.enabled == true);
    /* 工作区与它们的稳定 id 原样回来 */
    assert(woodland_workspace_by_name_in_group(g2, "2") == g2ws2);
    assert(strcmp(g2ws2->id, "ws-2-2") == 0);

    /* ---------- 键盘焦点转移到某输出：记账跟随，但不切工作区树 ---------- */
    woodland_workspace_set_focus_output(&server, wo1);
    assert(server.active_group == g1);
    assert(server.active_workspace == ws3);
    woodland_workspace_set_focus_output(&server, wo3);
    assert(server.active_group == g2);
    assert(server.active_workspace == g2ws2);
    /* 只改记账，两个组当前显示的工作区不变 */
    assert(g1->active == ws3);
    assert(g2->active == g2ws2);

    /* ---------- 输出被 --off 禁用：组解绑，活动组回落到有输出的组 ---------- */
    out3->enabled = false;
    wl_signal_emit_mutable(&server.output_enabled_changed, wo3);
    assert(g2->output == NULL);
    assert(g2->tree->node.enabled == false);
    assert(server.active_group == g1);
    assert(server.active_workspace == ws3);
    assert(!woodland_workspace_is_active(g2ws2));
    /* 禁用输出的组依然保留全部工作区与窗口 */
    assert(group_count(g2) == 10);

    /* 重新 enable：优先复用原组，工作区与 id 不变 */
    out3->enabled = true;
    wl_signal_emit_mutable(&server.output_enabled_changed, wo3);
    assert(woodland_workspace_group_for_output(&server, wo3) == g2);
    assert(g2->tree->node.enabled == true);
    assert(server.workspace_group_serial == 2);
    assert(strcmp(g2ws2->id, "ws-2-2") == 0);

    woodland_workspace_finish(&server);
    assert(server.active_workspace == NULL);
    assert(server.active_group == NULL);

    wlr_seat_destroy(server.seat);
    server.seat = NULL;
    test_server_finish(&server);

    /*
     * ---------- general.workspace_count 运行期生效 ----------
     *
     * 组创建时读配置而不是写死 10。这里用一个最小 server（只要 display + scene）
     * 单独走一遍 init，避免影响上面已经建好的组。
     */
    struct woodland_config cfg = {0};
    cfg.general.workspace_count = 4;

    struct woodland_server small = {0};
    small.display = wl_display_create();
    assert(small.display);
    small.scene = wlr_scene_create();
    assert(small.scene);
    small.config = &cfg;
    wl_list_init(&small.views);

    assert(woodland_workspace_init(&small));
    assert(small.active_group != NULL);
    assert(group_count(small.active_group) == 4);
    assert(wl_list_length(&small.workspaces) == 4);
    assert(woodland_workspace_by_name(&small, "4") != NULL);
    assert(woodland_workspace_by_name(&small, "5") == NULL);

    woodland_workspace_finish(&small);
    wlr_scene_node_destroy(&small.scene->tree.node);
    small.scene = NULL;
    wl_display_destroy(small.display);
    small.display = NULL;

    return 0;
}
