// SPDX-License-Identifier: GPL-2.0-only
/*
 * Alt+Tab 切换器单测：下标轮转、候选快照、高亮移动、中途掉窗口。
 *
 * 不验证"焦点真的换了"——那需要真实 surface 与 seat 键盘 grab，走
 * tests/smoke/switcher_probe.c 的端到端用例（虚拟键盘发真按键）。
 * 这里只钉住"选谁"和"面板状态"，因为这两块出错时最不容易在肉眼上发现：
 * 连按 Tab 弹回同一个窗口、候选被关掉后面板里留着悬空指针。
 */
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/headless.h>
#include <wlr/interfaces/wlr_keyboard.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/util/addon.h>
#include <xkbcommon/xkbcommon.h>

#include "focus.h"
#include "icon.h"
#include "multitask_view.h"
#include "output.h"
#include "scene.h"
#include "session_lock.h"
#include "util/json.h"
#include "view.h"
#include "window_switcher.h"
#include "woodland.h"
#include "workspace.h"

#include "harness.h"

/* 把 status 序列化出来做子串断言：struct 对测试是不透明的，这是它唯一的读口 */
static void expect_status(struct woodland_server *server, const char *active,
                          const char *count, const char *index)
{
    struct woodland_json json;
    woodland_json_init(&json);
    woodland_window_switcher_status(server, &json);
    const char *s = woodland_json_data(&json);
    assert(s != NULL);
    assert(strstr(s, active) != NULL);
    assert(strstr(s, count) != NULL);
    assert(strstr(s, index) != NULL);
    woodland_json_finish(&json);
}

/* 模拟 wlroots xdg_popup 键盘 grab：enter/clear_focus 为 no-op，cancel 结束 grab */
static void popup_grab_enter(struct wlr_seat_keyboard_grab *grab, struct wlr_surface *surface,
                             const uint32_t keycodes[], size_t num_keycodes,
                             const struct wlr_keyboard_modifiers *modifiers)
{
    (void)grab;
    (void)surface;
    (void)keycodes;
    (void)num_keycodes;
    (void)modifiers;
}

static void popup_grab_clear_focus(struct wlr_seat_keyboard_grab *grab)
{
    (void)grab;
}

static void popup_grab_key(struct wlr_seat_keyboard_grab *grab, uint32_t time, uint32_t key,
                           uint32_t state)
{
    (void)grab;
    (void)time;
    (void)key;
    (void)state;
}

static void popup_grab_modifiers(struct wlr_seat_keyboard_grab *grab,
                                 const struct wlr_keyboard_modifiers *modifiers)
{
    (void)grab;
    (void)modifiers;
}

static void popup_grab_cancel(struct wlr_seat_keyboard_grab *grab)
{
    int *cancel_count = grab->data;
    (*cancel_count)++;
}

static const struct wlr_keyboard_grab_interface popup_grab_iface = {
    .enter = popup_grab_enter,
    .clear_focus = popup_grab_clear_focus,
    .key = popup_grab_key,
    .modifiers = popup_grab_modifiers,
    .cancel = popup_grab_cancel,
};

int main(void)
{
    /* ---------- 1. 下标轮转（纯函数） ---------- */
    assert(woodland_switcher_next_index(0, 0, true) == -1);
    assert(woodland_switcher_next_index(-3, 0, false) == -1);
    assert(woodland_switcher_next_index(1, 0, true) == 0);
    assert(woodland_switcher_next_index(3, 0, true) == 1);
    assert(woodland_switcher_next_index(3, 2, true) == 0); /* 末尾回绕 */
    assert(woodland_switcher_next_index(3, 0, false) == 2); /* 开头回绕 */
    assert(woodland_switcher_next_index(3, 2, false) == 1);
    /* from 越界（选中项已经被关掉了之类）：按方向取首/尾，不能返回 -1 */
    assert(woodland_switcher_next_index(3, -1, true) == 0);
    assert(woodland_switcher_next_index(3, 7, false) == 2);

    /* ---------- 2. 预选下标 ---------- */
    struct woodland_view va = {0}, vb = {0}, vc = {0};
    struct woodland_view *list[3] = {&va, &vb, &vc};
    /* 焦点在最上那个、往前：越过自己一格，落到 b——这就是"Alt+Tab 换到上一个用过的窗口" */
    assert(woodland_switcher_initial_index(list, 3, &va, true) == 1);
    assert(woodland_switcher_initial_index(list, 3, &va, false) == 2);
    assert(woodland_switcher_initial_index(list, 3, &vc, true) == 0);
    /* 焦点不在候选里（例如在 layer surface 上）：往前取最上、往回取最下 */
    assert(woodland_switcher_initial_index(list, 3, NULL, true) == 0);
    assert(woodland_switcher_initial_index(list, 3, NULL, false) == 2);
    assert(woodland_switcher_initial_index(list, 0, &va, true) == -1);

    /* ---------- 2b. 同 app 过滤（纯函数） ---------- */
    {
        struct woodland_view a1 = {0}, b1 = {0}, a2 = {0}, noname = {0};
        a1.app_id = "org.a";
        b1.app_id = "org.b";
        a2.app_id = "org.a";
        /* noname 没有 app_id：既不该匹配别人，也不该被当成参照 */
        struct woodland_view *cand[4] = {&a1, &b1, &a2, &noname};
        bool mini[4] = {false, true, false, false};

        /* 只留 org.a，顺序保持 z 序 */
        assert(woodland_switcher_filter_same_app(cand, mini, 4, "org.a") == 2);
        assert(cand[0] == &a1 && cand[1] == &a2);
        /* minimized 必须跟着被留下的那一项搬：原 mini[2]=false，不是 b1 的 true */
        assert(mini[0] == false && mini[1] == false);

        /* 参照为空/不存在/非法参数：一律 0（不开面板，而不是把整表当成同一个 app） */
        struct woodland_view *cand2[4] = {&a1, &b1, &a2, &noname};
        bool mini2[4] = {false, true, false, false};
        assert(woodland_switcher_filter_same_app(cand2, mini2, 4, "org.none") == 0);
        assert(woodland_switcher_filter_same_app(cand2, mini2, 4, "") == 0);
        assert(woodland_switcher_filter_same_app(cand2, mini2, 4, NULL) == 0);
        assert(woodland_switcher_filter_same_app(cand2, mini2, 0, "org.a") == 0);
        assert(woodland_switcher_filter_same_app(NULL, mini2, 4, "org.a") == 0);
    }

    /* ---------- 2c. 触发修饰键掩码（纯函数） ---------- */
    assert(woodland_switcher_hold_modifiers(WLR_MODIFIER_ALT) == WLR_MODIFIER_ALT);
    assert(woodland_switcher_hold_modifiers(WLR_MODIFIER_ALT | WLR_MODIFIER_SHIFT) ==
           WLR_MODIFIER_ALT);
    assert(woodland_switcher_hold_modifiers(WLR_MODIFIER_LOGO | WLR_MODIFIER_SHIFT) ==
           WLR_MODIFIER_LOGO);
    assert(woodland_switcher_hold_modifiers(WLR_MODIFIER_CTRL | WLR_MODIFIER_SHIFT) ==
           WLR_MODIFIER_CTRL);
    assert(woodland_switcher_hold_modifiers(WLR_MODIFIER_SHIFT) == WLR_MODIFIER_SHIFT);
    assert(woodland_switcher_hold_modifiers(0) == 0);

    /* ---------- 3. 真状态机（要 scene：面板要画出来） ---------- */
    struct woodland_server server = {0};
    struct wlr_output *out = test_server_init(&server, 800, 600);
    (void)out;

    struct woodland_workspace ws1 = {0};
    ws1.name = "1";
    ws1.server = &server;
    ws1.tree = wlr_scene_tree_create(&server.scene->tree);
    wl_list_insert(&server.workspaces, &ws1.link);
    struct woodland_workspace ws2 = {0};
    ws2.name = "2";
    ws2.server = &server;
    ws2.tree = wlr_scene_tree_create(&server.scene->tree);
    wl_list_insert(&server.workspaces, &ws2.link);
    server.active_workspace = &ws1;

    /* z 序（链表头最上）：a b c，焦点在 a */
    va.server = &server;
    va.id = 1;
    va.mapped = true;
    va.workspace = &ws1;
    va.scene_tree = wlr_scene_tree_create(ws1.tree);
    vb.server = &server;
    vb.id = 2;
    vb.mapped = true;
    vb.workspace = &ws1;
    vb.scene_tree = wlr_scene_tree_create(ws1.tree);
    vc.server = &server;
    vc.id = 3;
    vc.mapped = true;
    vc.workspace = &ws1;
    vc.scene_tree = wlr_scene_tree_create(ws1.tree);
    wl_list_insert(&server.views, &vc.link);
    wl_list_insert(&server.views, &vb.link);
    wl_list_insert(&server.views, &va.link);

    /*
     * 假的会话锁：只需要 locked 与 lock_changed 两个字段（is_locked 就是读
     * server->session_lock->locked）。必须在 init 之前挂上去——切换器是在
     * init 里订阅信号的。
     */
    struct woodland_session_lock fake_lock = {0};
    fake_lock.server = &server;
    wl_signal_init(&fake_lock.lock_changed);
    server.session_lock = &fake_lock;

    assert(woodland_window_switcher_init(&server));
    assert(!woodland_window_switcher_is_active(&server));
    expect_status(&server, "\"active\":false", "\"count\":0", "\"index\":-1");

    /* 不在当前工作区的窗口不进候选：ws2 里那个 */
    struct woodland_view vd = {0};
    vd.server = &server;
    vd.id = 4;
    vd.mapped = true;
    vd.workspace = &ws2;
    vd.scene_tree = wlr_scene_tree_create(ws2.tree);
    wl_list_insert(server.views.prev, &vd.link);

    server.focused_view = &va;

    /* ---------- 3b. 拖动/缩放中不接 Alt+Tab ---------- */
    /*
     * 那两个状态键盘归 interactive 那一层（方向键微调、Escape 取消），
     * 开面板会把键盘抢走，并在拖动途中改焦点。
     */
    server.cursor_mode = WOODLAND_CURSOR_MOVE;
    assert(!woodland_window_switcher_begin(&server, true));
    assert(!woodland_window_switcher_is_active(&server));
    server.cursor_mode = WOODLAND_CURSOR_RESIZE;
    assert(!woodland_window_switcher_begin(&server, true));
    server.cursor_mode = WOODLAND_CURSOR_PASSTHROUGH;
    assert(!woodland_window_switcher_is_active(&server));

    /* ---------- 4. 打开：预选 b，面板激活 ---------- */
    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_is_active(&server));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");
    /* 高亮项就是 b */
    {
        struct woodland_json json;
        woodland_json_init(&json);
        woodland_window_switcher_status(&server, &json);
        assert(strstr(woodland_json_data(&json), "\"selected\":2") != NULL);
        woodland_json_finish(&json);
    }

    /* ---------- 5. 连按 Tab 只在 3 个候选里循环，不会弹回 ---------- */
    assert(woodland_window_switcher_step(&server, true));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":2");
    assert(woodland_window_switcher_step(&server, true));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":0");
    assert(woodland_window_switcher_step(&server, false));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":2");

    /* ---------- 6. 键盘：Tab / Shift+Tab / 方向键 / Escape ---------- */
    /* Tab press 往前走一格（2 → 0）；Shift+Tab（ISO_Left_Tab）往回 */
    assert(woodland_window_switcher_handle_key(&server, XKB_KEY_Tab,
                                               WL_KEYBOARD_KEY_STATE_PRESSED, 0));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":0");
    assert(woodland_window_switcher_handle_key(&server, XKB_KEY_ISO_Left_Tab,
                                               WL_KEYBOARD_KEY_STATE_PRESSED,
                                               WLR_MODIFIER_SHIFT));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":2");
    assert(woodland_window_switcher_handle_key(&server, XKB_KEY_Up,
                                               WL_KEYBOARD_KEY_STATE_PRESSED, 0));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");
    /* 松开 Tab 不由切换器状态机响应（由 seat 层吞键位图配对吞掉），不改选择也不关面板 */
    assert(!woodland_window_switcher_handle_key(&server, XKB_KEY_Tab,
                                                WL_KEYBOARD_KEY_STATE_RELEASED, 0));
    assert(woodland_window_switcher_is_active(&server));
    /* 其它字符键被吞掉但不动选择 */
    assert(woodland_window_switcher_handle_key(&server, XKB_KEY_x,
                                               WL_KEYBOARD_KEY_STATE_PRESSED, 0));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");
    /* Escape 取消：只关面板 */
    assert(woodland_window_switcher_handle_key(&server, XKB_KEY_Escape,
                                               WL_KEYBOARD_KEY_STATE_PRESSED, 0));
    assert(!woodland_window_switcher_is_active(&server));
    expect_status(&server, "\"active\":false", "\"count\":0", "\"index\":-1");

    /* 没激活时按键不被消费（否则 Tab 会被永久吞掉） */
    assert(!woodland_window_switcher_handle_key(&server, XKB_KEY_Tab,
                                                WL_KEYBOARD_KEY_STATE_PRESSED, 0));

    /* ---------- 7. 反向打开：预选最后一个，由 modifiers 事件提交 ---------- */
    assert(woodland_window_switcher_begin(&server, false));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":2");
    /* 切换器激活期间，外部 woodland_seat_focus_surface() 不得把键盘焦点抢给客户端 */
    {
        struct wlr_seat *tmp_seat = wlr_seat_create(server.display, "seat0");
        assert(tmp_seat != NULL);
        server.seat = tmp_seat;
        struct wlr_surface fake_surf = {0};
        woodland_seat_focus_surface(&server, &fake_surf);
        assert(server.seat->keyboard_state.focused_surface == NULL);
        server.seat = NULL;
        wlr_seat_destroy(tmp_seat);
    }
    woodland_window_switcher_set_trigger_mods(&server, WLR_MODIFIER_ALT | WLR_MODIFIER_SHIFT);
    /* release key 本身不提交（等 xkb_state 更新后的 modifiers） */
    assert(!woodland_window_switcher_handle_key(&server, XKB_KEY_Alt_L,
                                                WL_KEYBOARD_KEY_STATE_RELEASED, 0));
    assert(woodland_window_switcher_is_active(&server));
    /* Alt 仍按着时不提交；先松 Alt 仅剩 Shift 时立即提交 */
    assert(!woodland_window_switcher_handle_modifiers(&server, WLR_MODIFIER_ALT));
    assert(woodland_window_switcher_is_active(&server));
    assert(woodland_window_switcher_handle_modifiers(&server, WLR_MODIFIER_SHIFT));
    assert(!woodland_window_switcher_is_active(&server));

    /* ---------- 7b. 锁屏：面板立刻收起，不留陈旧高亮 ---------- */
    server.focused_view = &va;
    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_is_active(&server));
    fake_lock.locked = true;
    wl_signal_emit_mutable(&fake_lock.lock_changed, NULL);
    assert(!woodland_window_switcher_is_active(&server));
    /* 解锁不该把面板再弹回来 */
    fake_lock.locked = false;
    wl_signal_emit_mutable(&fake_lock.lock_changed, NULL);
    assert(!woodland_window_switcher_is_active(&server));

    /* ---------- 7c. 切换中候选被最小化：行留着，只是标记变了 ---------- */
    /*
     * 最小化走的是 woodland_view_set_minimized()：关 scene 节点 + 发
     * view_changed，**不发 view_unmapped**。这一行不能摘——Alt+Tab 正是把
     * 最小化窗口叫回来的入口，摘掉等于"最小化的窗口再也切不回来"。
     * 要做的只是把标记改掉（面板上那行加"(已最小化)"、压暗）。
     */
    server.focused_view = &va;
    assert(woodland_window_switcher_begin(&server, true));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");
    /* 前提：最小化之后它自己确实不再是 focusable，但仍然是合法目标 */
    vb.presentation.minimized = true;
    assert(!woodland_view_focusable(&vb));
    assert(woodland_view_restorable(&vb));
    wl_signal_emit_mutable(&server.view_changed, &vb);
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");
    /* 恢复：同一行走回普通外观，行数还是 3 */
    vb.presentation.minimized = false;
    wl_signal_emit_mutable(&server.view_changed, &vb);
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");

    /* ---------- 7d. 提交到最小化的目标：先恢复，再聚焦 ---------- */
    /*
     * focus_view 对最小化视图是"恢复 + 继续往下聚焦"（恢复完就 return 的老
     * 写法会让窗口恢复了却拿不到焦点，见 focus.c 那段注释）。这里只钉住
     * "恢复真的发生了"：假视图没有 surface，聚焦本身在这一层观测不到，
     * 端到端由 tests/smoke/switcher_probe.c 用真按键 + get_focus 验。
     */
    vb.presentation.minimized = true;
    wl_signal_emit_mutable(&server.view_changed, &vb);
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");
    woodland_window_switcher_set_trigger_mods(&server, WLR_MODIFIER_ALT);
    assert(woodland_window_switcher_handle_modifiers(&server, 0));
    assert(!woodland_window_switcher_is_active(&server));
    assert(!woodland_view_is_minimized(&vb));

    /* ---------- 7e. 全部候选都最小化：面板照开 ---------- */
    /*
     * 只剩最小化窗口时最容易写成"不弹空面板"，但那恰好把唯一能恢复它们的
     * 入口关掉了。候选集用的是 restorable 而不是 focusable，就是为了这条。
     */
    struct woodland_view *all3[3] = {&va, &vb, &vc};
    for (int i = 0; i < 3; i++) {
        all3[i]->presentation.minimized = true;
    }
    server.focused_view = NULL;
    assert(woodland_window_switcher_begin(&server, true));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":0");
    for (int i = 0; i < 3; i++) {
        all3[i]->presentation.minimized = false;
    }
    woodland_window_switcher_cancel(&server);
    assert(!woodland_window_switcher_is_active(&server));

    /* ---------- 7f. 一次信号里"最小化 + 挪去别的工作区"：摘掉 ---------- */
    /*
     * 这两件事都只走 view_changed，而且真会一起发生。判定顺序要是反过来
     * （先看最小化标记），就会走进"更新标记、重排重画"那条分支然后 return，
     * 面板里留一行**已经切不过去**的候选（直到下一个信号才消失）。
     */
    server.focused_view = &va;
    assert(woodland_window_switcher_begin(&server, true));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");
    vb.presentation.minimized = true;
    vb.workspace = &ws2;
    wl_signal_emit_mutable(&server.view_changed, &vb);
    expect_status(&server, "\"active\":true", "\"count\":2", "\"index\":1");
    /* 回到当前工作区也不会自己回来：候选集是打开那一刻拍下来的 */
    vb.presentation.minimized = false;
    vb.workspace = &ws1;
    wlr_scene_node_reparent(&vb.scene_tree->node, ws1.tree);
    wlr_scene_node_place_above(&vb.scene_tree->node, &va.scene_tree->node);
    wl_signal_emit_mutable(&server.view_changed, &vb);
    expect_status(&server, "\"active\":true", "\"count\":2", "\"index\":1");
    woodland_window_switcher_cancel(&server);
    assert(!woodland_window_switcher_is_active(&server));

    /* ---------- 7g. 切工作区：面板立刻收起，不留旧工作区快照 ---------- */
    server.focused_view = &va;
    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_is_active(&server));
    server.active_workspace = &ws2;
    wl_signal_emit_mutable(&server.workspace_changed, &ws2);
    assert(!woodland_window_switcher_is_active(&server));
    server.active_workspace = &ws1;

    /* ---------- 7h. 与多任务视图互斥 ---------- */
    assert(woodland_multitask_view_init(&server));
    woodland_multitask_view_open(&server);
    assert(woodland_multitask_view_is_active(&server));
    assert(!woodland_window_switcher_begin(&server, true));
    assert(!woodland_window_switcher_is_active(&server));
    woodland_multitask_view_close(&server, false);
    assert(!woodland_multitask_view_is_active(&server));

    /* 反过来：切换器开着时打开多任务视图，先收起切换器 */
    server.focused_view = &va;
    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_is_active(&server));
    woodland_multitask_view_open(&server);
    assert(!woodland_window_switcher_is_active(&server));
    assert(woodland_multitask_view_is_active(&server));
    woodland_multitask_view_close(&server, false);
    woodland_multitask_view_finish(&server);

    /* ---------- 7i. 拖拽中打开切换器：拖拽图标树仍保持最顶层 ---------- */
    struct wlr_drag fake_drag = {0};
    server.dnd.drag = &fake_drag;
    server.dnd.icons = wlr_scene_tree_create(&server.scene->tree);
    assert(server.dnd.icons != NULL);
    server.focused_view = &va;
    assert(woodland_window_switcher_begin(&server, true));
    assert(woodland_window_switcher_is_active(&server));
    {
        struct wl_list *last = server.scene->tree.children.prev;
        struct wlr_scene_node *top = wl_container_of(last, top, link);
        assert(top == &server.dnd.icons->node);
    }
    woodland_window_switcher_cancel(&server);
    server.dnd.drag = NULL;
    wlr_scene_node_destroy(&server.dnd.icons->node);
    server.dnd.icons = NULL;

    /* ---------- 7j. 超长中文 UTF-8 标题 + 最小化后缀：按字符边界截断不崩溃 ---------- */
    {
        char long_zh[320];
        size_t pos = 0;
        const char *unit = "中文测试";
        size_t ulen = strlen(unit);
        while (pos + ulen < sizeof(long_zh) - 1) {
            memcpy(long_zh + pos, unit, ulen);
            pos += ulen;
        }
        long_zh[pos] = '\0';
        va.title = long_zh;
        va.presentation.minimized = true;
        server.focused_view = &vb;
        assert(woodland_window_switcher_begin(&server, true));
        assert(woodland_window_switcher_is_active(&server));
        woodland_window_switcher_cancel(&server);
        va.title = NULL;
        va.presentation.minimized = false;
    }

    /* ---------- 7k. 图标节点、全屏遮罩与预览窗口临时抬升（含最小化与跨工作区） ---------- */
    {
        struct wlr_scene_buffer *buf_a = wlr_scene_buffer_create(va.scene_tree, NULL);
        struct wlr_scene_buffer *buf_b = wlr_scene_buffer_create(vb.scene_tree, NULL);
        struct wlr_scene_buffer *buf_c = wlr_scene_buffer_create(vc.scene_tree, NULL);
        float rect_color[4] = {0.8f, 0.8f, 0.8f, 1.0f};
        struct wlr_scene_rect *rect_a = wlr_scene_rect_create(va.scene_tree, 40, 20, rect_color);
        assert(buf_a && buf_b && buf_c && rect_a);

        server.focused_view = &va;
        assert(woodland_window_switcher_begin(&server, true));

        /* 1. 不修改其他窗口的 buffer opacity / rect color */
        assert(fabsf(buf_a->opacity - 1.0f) < 0.01f);
        assert(fabsf(buf_b->opacity - 1.0f) < 0.01f);
        assert(fabsf(buf_c->opacity - 1.0f) < 0.01f);
        assert(fabsf(woodland_scene_rect_color(rect_a)[3] - 1.0f) < 0.01f);

        /* 2. 面板树包含启用的遮罩、预览树（在遮罩之上、面板之下）及 1+3=4 个启用 buffer */
        struct wlr_scene_tree *preview_tree = NULL;
        assert(woodland_window_switcher_preview_view(&server, &preview_tree) == &vb);
        assert(preview_tree != NULL);
        assert(vb.scene_tree->node.parent == preview_tree);
        assert(va.scene_tree->node.parent == ws1.tree);
        assert(vc.scene_tree->node.parent == ws1.tree);

        struct wlr_scene_node *sw_node =
            wl_container_of(server.scene->tree.children.prev, sw_node, link);
        assert(sw_node->type == WLR_SCENE_NODE_TREE);
        struct wlr_scene_tree *sw_tree = wlr_scene_tree_from_node(sw_node);

        struct wlr_scene_node *backdrop_node =
            wl_container_of(sw_tree->children.next, backdrop_node, link);
        assert(backdrop_node->type == WLR_SCENE_NODE_RECT && backdrop_node->enabled);
        struct wlr_scene_rect *backdrop_rect = wlr_scene_rect_from_node(backdrop_node);
        assert(backdrop_rect->width >= 800 && backdrop_rect->height >= 600);
        struct wlr_scene_node *next_node =
            wl_container_of(backdrop_node->link.next, next_node, link);
        assert(next_node == &preview_tree->node);

        int enabled_bufs = 0;
        bool saw_preview_before_panel = false;
        bool seen_preview = false;
        struct wlr_scene_node *child;
        wl_list_for_each(child, &sw_tree->children, link)
        {
            if (child == &preview_tree->node) {
                seen_preview = true;
            } else if (child->type == WLR_SCENE_NODE_BUFFER && child->enabled) {
                if (seen_preview) {
                    saw_preview_before_panel = true;
                }
                enabled_bufs++;
            }
        }
        assert(enabled_bufs == 4);
        assert(saw_preview_before_panel);

        /* 3. 切到 vc 后 vb 准确回到 ws1.tree 且位于 va 之上，vc 进入 preview_tree */
        assert(woodland_window_switcher_step(&server, true));
        assert(woodland_window_switcher_preview_view(&server, NULL) == &vc);
        assert(vb.scene_tree->node.parent == ws1.tree);
        assert(vb.scene_tree->node.link.prev == &va.scene_tree->node.link);
        assert(vc.scene_tree->node.parent == preview_tree);

        /* 取消后 vc 回到 ws1.tree 顶部且无预览视图残留 */
        woodland_window_switcher_cancel(&server);
        assert(woodland_window_switcher_preview_view(&server, NULL) == NULL);
        assert(vc.scene_tree->node.parent == ws1.tree);
        assert(vc.scene_tree->node.link.prev == &vb.scene_tree->node.link);

        /* 4. 最小化窗口预览时临时置可见，取消后恢复隐藏且保留最小化标志 */
        vc.presentation.minimized = true;
        wlr_scene_node_set_enabled(&vc.scene_tree->node, false);
        assert(woodland_window_switcher_begin(&server, false));
        assert(woodland_window_switcher_preview_view(&server, NULL) == &vc);
        assert(vc.scene_tree->node.parent == preview_tree);
        assert(vc.scene_tree->node.enabled);
        assert(woodland_view_is_minimized(&vc));
        woodland_window_switcher_cancel(&server);
        assert(vc.scene_tree->node.parent == ws1.tree);
        assert(!vc.scene_tree->node.enabled);
        assert(woodland_view_is_minimized(&vc));
        vc.presentation.minimized = false;
        wlr_scene_node_set_enabled(&vc.scene_tree->node, true);

        /* 5. 预览期间窗口被移到 ws2 并发 view_changed：应归还到 ws2.tree 并切换预览对象 */
        assert(woodland_window_switcher_begin(&server, false));
        assert(woodland_window_switcher_preview_view(&server, NULL) == &vc);
        vc.workspace = &ws2;
        wl_signal_emit_mutable(&server.view_changed, &vc);
        assert(vc.scene_tree->node.parent == ws2.tree);
        assert(woodland_window_switcher_preview_view(&server, NULL) == &vb);
        woodland_window_switcher_cancel(&server);
        vc.workspace = &ws1;
        wlr_scene_node_reparent(&vc.scene_tree->node, ws1.tree);

        wlr_scene_node_destroy(&rect_a->node);
        wlr_scene_node_destroy(&buf_a->node);
        wlr_scene_node_destroy(&buf_b->node);
        wlr_scene_node_destroy(&buf_c->node);
    }

    /* ---------- 7c. 同 app 变体：只切 app_id 相同的窗口 ---------- */
    /*
     * va/vb 同属 org.alpha，vc 是 org.beta，焦点在 va。
     * 同 app 打开时 vc 不该进候选：count=2、预选 vb（和普通 Alt+Tab 一样
     * "越过自己一格"）。
     */
    va.app_id = "org.alpha";
    vb.app_id = "org.alpha";
    vc.app_id = "org.beta";
    server.focused_view = &va;
    assert(woodland_window_switcher_begin_same_app(&server, true));
    expect_status(&server, "\"active\":true", "\"count\":2", "\"index\":1");
    assert(woodland_window_switcher_handle_key(&server, XKB_KEY_Escape,
                                               WL_KEYBOARD_KEY_STATE_PRESSED, 0));
    assert(!woodland_window_switcher_is_active(&server));

    /* vb 也换成 org.beta：同 app 只剩自己 → 不弹面板、返回 false（键不该被吞） */
    vb.app_id = "org.beta";
    assert(!woodland_window_switcher_begin_same_app(&server, true));
    assert(!woodland_window_switcher_is_active(&server));
    expect_status(&server, "\"active\":false", "\"count\":0", "\"index\":-1");

    /* 没有 app_id 的窗口：判断不了"同 app"，同样不开面板 */
    va.app_id = NULL;
    vb.app_id = NULL;
    vc.app_id = NULL;
    assert(!woodland_window_switcher_begin_same_app(&server, true));
    assert(!woodland_window_switcher_is_active(&server));

    /* ---------- 8. 切换中候选被卸载：从快照里摘掉，不悬空 ---------- */
    server.focused_view = &va;
    assert(woodland_window_switcher_begin(&server, true));
    expect_status(&server, "\"active\":true", "\"count\":3", "\"index\":1");
    /* 被摘的是高亮项（b）→ 高亮落到原位置上的下一个（c，id 3） */
    vb.mapped = false;
    wl_list_remove(&vb.link); /* shell 是先摘链表再回退焦点，切换器只看信号 */
    wl_signal_emit_mutable(&server.view_unmapped, &vb);
    expect_status(&server, "\"active\":true", "\"count\":2", "\"index\":1");
    {
        struct woodland_json json;
        woodland_json_init(&json);
        woodland_window_switcher_status(&server, &json);
        assert(strstr(woodland_json_data(&json), "\"selected\":3") != NULL);
        woodland_json_finish(&json);
    }
    /* 再摘掉一个 → 只剩 a，高亮钳到最后一项 */
    vc.mapped = false;
    wl_list_remove(&vc.link);
    wl_signal_emit_mutable(&server.view_unmapped, &vc);
    expect_status(&server, "\"active\":true", "\"count\":1", "\"index\":0");
    /* 只有一个候选时连按 Tab 也不动 */
    assert(woodland_window_switcher_step(&server, true));
    expect_status(&server, "\"active\":true", "\"count\":1", "\"index\":0");
    /* 最后一个也走掉 → 面板自动收起 */
    va.mapped = false;
    wl_list_remove(&va.link);
    wl_signal_emit_mutable(&server.view_unmapped, &va);
    assert(!woodland_window_switcher_is_active(&server));

    /* ---------- 9. 没有候选（全部 unmap）时不弹空面板 ---------- */
    assert(!woodland_window_switcher_begin(&server, true));
    assert(!woodland_window_switcher_is_active(&server));

    /* ---------- 10. 存在非 DnD 键盘 grab（如 xdg_popup）时必须先结束 grab ---------- */
    {
        int fds[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) == 0);
        struct wl_client *client = wl_client_create(server.display, fds[0]);
        assert(client != NULL);

        struct wlr_seat *tmp_seat = wlr_seat_create(server.display, "seat0");
        assert(tmp_seat != NULL);
        struct wlr_keyboard kb;
        wlr_keyboard_init(&kb, NULL, "test-kb");
        wlr_seat_set_keyboard(tmp_seat, &kb);
        server.seat = tmp_seat;

        struct wlr_surface surf_a = {0};
        struct wlr_surface surf_b = {0};
        surf_a.resource = wl_resource_create(client, &wl_surface_interface, 1, 0);
        surf_b.resource = wl_resource_create(client, &wl_surface_interface, 1, 0);
        assert(surf_a.resource && surf_b.resource);
        surf_a.mapped = true;
        surf_b.mapped = true;
        wl_signal_init(&surf_a.events.destroy);
        wl_signal_init(&surf_b.events.destroy);
        wlr_addon_set_init(&surf_a.addons);
        wlr_addon_set_init(&surf_b.addons);

        struct wlr_xdg_surface xdg_surf_a = {
            .surface = &surf_a,
            .role = WLR_XDG_SURFACE_ROLE_TOPLEVEL,
            .client = NULL,
            .initialized = false,
        };
        struct wlr_xdg_surface xdg_surf_b = {
            .surface = &surf_b,
            .role = WLR_XDG_SURFACE_ROLE_TOPLEVEL,
            .client = NULL,
            .initialized = false,
        };
        struct wlr_xdg_toplevel toplevel_a = { .base = &xdg_surf_a };
        struct wlr_xdg_toplevel toplevel_b = { .base = &xdg_surf_b };
        xdg_surf_a.toplevel = &toplevel_a;
        xdg_surf_b.toplevel = &toplevel_b;

        struct woodland_view ga = {
            .server = &server,
            .type = WOODLAND_VIEW_XDG,
            .id = 11,
            .mapped = true,
            .workspace = &ws1,
            .xdg_toplevel = &toplevel_a,
            .scene_tree = wlr_scene_tree_create(ws1.tree),
        };
        struct woodland_view gb = {
            .server = &server,
            .type = WOODLAND_VIEW_XDG,
            .id = 12,
            .mapped = true,
            .workspace = &ws1,
            .xdg_toplevel = &toplevel_b,
            .scene_tree = wlr_scene_tree_create(ws1.tree),
        };
        assert(ga.scene_tree && gb.scene_tree);
        wl_list_insert(server.views.prev, &ga.link);
        wl_list_insert(server.views.prev, &gb.link);

        int cancel_count = 0;
        struct wlr_seat_keyboard_grab popup_grab = {
            .interface = &popup_grab_iface,
            .data = &cancel_count,
        };

        /* Case A: 菜单 grab 打开时提交 Alt+Tab，应结束 grab 并将键盘焦点移到 gb */
        server.focused_view = &ga;
        wlr_seat_keyboard_enter(tmp_seat, &surf_a, NULL, 0, NULL);
        wlr_seat_keyboard_start_grab(tmp_seat, &popup_grab);
        assert(wlr_seat_keyboard_has_grab(tmp_seat));
        assert(woodland_window_switcher_begin(&server, true));
        assert(cancel_count == 1);
        assert(!wlr_seat_keyboard_has_grab(tmp_seat));
        assert(tmp_seat->keyboard_state.focused_surface == NULL);
        assert(woodland_window_switcher_handle_key(&server, XKB_KEY_Return,
                                                   WL_KEYBOARD_KEY_STATE_PRESSED, 0));
        assert(!woodland_window_switcher_is_active(&server));
        assert(server.focused_view == &gb);
        assert(tmp_seat->keyboard_state.focused_surface == &surf_b);

        /* Case B: 菜单 grab 打开时取消 Alt+Tab，应结束 grab 并将键盘焦点恢复到 ga */
        server.focused_view = &ga;
        wlr_seat_keyboard_enter(tmp_seat, &surf_a, NULL, 0, NULL);
        wlr_seat_keyboard_start_grab(tmp_seat, &popup_grab);
        assert(wlr_seat_keyboard_has_grab(tmp_seat));
        assert(woodland_window_switcher_begin(&server, true));
        assert(cancel_count == 2);
        assert(!wlr_seat_keyboard_has_grab(tmp_seat));
        assert(tmp_seat->keyboard_state.focused_surface == NULL);
        woodland_window_switcher_cancel(&server);
        assert(!woodland_window_switcher_is_active(&server));
        assert(server.focused_view == &ga);
        assert(tmp_seat->keyboard_state.focused_surface == &surf_a);

        /* Case C: 拖拽 grab 打开时打开切换器，不得取消拖拽键盘 grab */
        struct wlr_drag fake_drag = {0};
        server.dnd.drag = &fake_drag;
        wlr_seat_keyboard_clear_focus(tmp_seat);
        wlr_seat_keyboard_start_grab(tmp_seat, &popup_grab);
        assert(wlr_seat_keyboard_has_grab(tmp_seat));
        assert(woodland_window_switcher_begin(&server, true));
        assert(cancel_count == 2);
        assert(wlr_seat_keyboard_has_grab(tmp_seat));
        woodland_window_switcher_cancel(&server);
        server.dnd.drag = NULL;
        wlr_seat_keyboard_end_grab(tmp_seat);
        assert(cancel_count == 3);

        server.focused_view = NULL;
        wlr_seat_keyboard_clear_focus(tmp_seat);
        server.seat = NULL;
        wlr_keyboard_finish(&kb);
        wlr_seat_destroy(tmp_seat);
        wl_list_remove(&ga.link);
        wl_list_remove(&gb.link);
        wlr_scene_node_destroy(&ga.scene_tree->node);
        wlr_scene_node_destroy(&gb.scene_tree->node);
        wl_client_destroy(client);
        close(fds[1]);
    }

    woodland_window_switcher_finish(&server);
    woodland_icon_cache_finish();
    assert(server.window_switcher == NULL);
    server.session_lock = NULL;

    test_server_finish(&server);
    return 0;
}
