// SPDX-License-Identifier: GPL-2.0-only
#include "util/listener.h"
#include <stdlib.h>
#include <time.h>

#include <wlr/backend/session.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include "scene.h"
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/util/log.h>

#include "effect.h"
#include "cursor.h"
#include "layer.h"
#include "magnifier.h"
#include "output.h"
#include "output_config.h"
#include "placement.h"
#include "session_lock.h"
#include "trace.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"

static struct woodland_config_output_rule *find_output_rule(struct woodland_server *server,
                                                            const char *name)
{
    if (!server || !server->config || !name) {
        return NULL;
    }
    struct woodland_config_output_rule *rule, *wildcard = NULL;
    wl_list_for_each(rule, &server->config->output_rules, link) {
        if (rule->name && strcmp(rule->name, name) == 0) {
            return rule;
        }
        if (rule->name && strcmp(rule->name, "*") == 0) {
            wildcard = rule;
        }
    }
    return wildcard;
}

/*
 * 输出参数变了之后的统一收尾。
 *
 * 缩放影响的东西分散在四处：光标的 xcursor 主题、scenefx 的圆角/模糊缓存、
 * SSD 的按钮与标题 buffer（缓存了渲染缩放）、X11 窗口的缩放滤波（按所在
 * 输出的 scale 选 nearest/bilinear）。任一处漏刷的表现都是"改了缩放但只有
 * 一部分跟着变"，而这种半生效状态最难查——所以只留一个入口。
 *
 * 调用点全在本文件：request_state（模式/位置请求）、commit（缩放变化）、
 * 新输出接入。别的模块不要再自己拼一份"缩放后要刷什么"。
 *
 * 顺序：先按输出刷"与输出绑定"的东西，再刷"与视图绑定"的东西——后者的
 * 位置判定（woodland_view_on_output）依赖前者已经落定。
 */
static void woodland_output_refresh_all(struct woodland_server *server)
{
    /* outputs.next 判空同时兜住"还没 init"：memset 出来的链表 next 是 NULL，
     * wl_list_for_each 会从 NULL 开始翻 */
    if (!server || !server->outputs.next) {
        return;
    }
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link)
    {
        if (!output->wlr_output) {
            continue;
        }
        woodland_cursor_load_scale(server, output->wlr_output->scale);
        woodland_effect_output_update(output);
    }
    woodland_session_lock_update_layout(server);
    if (server->hooks.xwayland && server->hooks.xwayland->refresh_unmanaged_filters) {
        /* unmanaged 窗口不在 server->views 里，得单独走一遍滤波刷新 */
        server->hooks.xwayland->refresh_unmanaged_filters(server);
    }
    if (!server->views.next) {
        return;
    }
    struct woodland_view *view;
    wl_list_for_each(view, &server->views, link)
    {
        woodland_view_update_outputs(view);
    }
}

void woodland_output_apply_rules(struct woodland_server *server)
{
    if (!server || !server->config || !server->outputs.next) {
        return;
    }
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link)
    {
        struct wlr_output *wlr_output = output->wlr_output;
        if (!wlr_output) {
            continue;
        }
        struct woodland_config_output_rule *rule = find_output_rule(server, wlr_output->name);
        if (!rule || rule->scale <= 0.0) {
            continue;
        }
        if (wlr_output->scale == (float)rule->scale) {
            continue;
        }
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_scale(&state, rule->scale);
        if (wlr_output_commit_state(wlr_output, &state)) {
            wlr_log(WLR_INFO, "output %s: scale %.2f applied from config", wlr_output->name,
                    rule->scale);
        } else {
            wlr_log(WLR_ERROR, "output %s: failed to apply scale %.2f from config",
                    wlr_output->name, rule->scale);
        }
        wlr_output_state_finish(&state);
    }
}

bool woodland_output_get_tearing_allowance(struct woodland_output *output)
{
    if (!output || !output->server) {
        return false;
    }
    if (woodland_session_lock_is_locked(output->server)) {
        return false;
    }
    struct woodland_config *config = output->server->config;
    if (config && !config->general.allow_tearing) {
        return false;
    }
    struct woodland_view *view = output->server->focused_view;
    if (!view) {
        return false;
    }
    if (view->tearing_hint != WOODLAND_TEARING_ASYNC) {
        return false;
    }
    if (!woodland_view_on_output(view, output->wlr_output)) {
        return false;
    }
    return true;
}

bool woodland_output_commit(struct woodland_output *output)
{
    if (!wlr_scene_output_needs_frame(output->scene_output)) {
        return true;
    }

    struct wlr_output_state state;
    wlr_output_state_init(&state);
    /*
     * 放大镜：scene 的 build_state 会按 pending state 里的 scale 渲染。把
     * base×zoom 只塞进渲染，build 完立刻摘掉 SCALE 位，不提交到 wlr_output，
     * 这样布局 box、客户端缩放与 SSD 都保持不变（vela 同样是渲染期缩放）。
     */
    float zoom_scale = 0.0f;
    bool zoomed = woodland_magnifier_render_scale(output->server, output, &zoom_scale);
    if (zoomed) {
        wlr_output_state_set_scale(&state, zoom_scale);
    }
    /* 动画期：锁 attach_render，避免淡入的窗口被 direct scanout 直接送上屏而看不到中间帧 */
    const struct woodland_animation_ops *anim = output->server->hooks.animation;
    bool anim_lock = anim && anim->active && anim->active(output->server);
    if (anim_lock) {
        wlr_output_lock_attach_render(output->wlr_output, true);
    }
    bool built = wlr_scene_output_build_state(output->scene_output, &state, NULL);
    if (anim_lock) {
        wlr_output_lock_attach_render(output->wlr_output, false);
    }
    if (zoomed) {
        state.committed &= ~WLR_OUTPUT_STATE_SCALE;
    }
    if (!built) {
        wlr_output_state_finish(&state);
        return false;
    }

    if (woodland_output_get_tearing_allowance(output)) {
        state.tearing_page_flip = true;
        if (!wlr_output_test_state(output->wlr_output, &state)) {
            state.tearing_page_flip = false;
        }
    }

    bool ok = wlr_output_commit_state(output->wlr_output, &state);
    if (!ok && state.tearing_page_flip) {
        state.tearing_page_flip = false;
        ok = wlr_output_commit_state(output->wlr_output, &state);
    }
    wlr_output_state_finish(&state);
    return ok;
}

struct woodland_output *woodland_output_by_uuid(struct woodland_server *server,
                                                const char *uuid)
{
    if (!server || !uuid || !uuid[0]) {
        return NULL;
    }
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link)
    {
        if (strcmp(output->uuid, uuid) == 0) {
            return output;
        }
    }
    return NULL;
}

static void handle_frame(struct wl_listener *listener, void *data)
{
    struct woodland_output *output = wl_container_of(listener, output, frame);
    /*
     * 切到其他 TTY（session inactive）时不渲染：设备暂停/恢复由 wlroots
     * 后端自己处理，但 frame 事件照发，不拦着会把帧提交到已被内核收走的
     * 输出上（labwc src/output.c 同款守卫）。headless 没有 session，照常。
     */
    struct wlr_session *session = output->server->session;
    if (session && !session->active) {
        return;
    }
    woodland_magnifier_tick_output(output->server, output);
    /* 与放大镜并列、必须在 commit 之前：塞进 commit 内部会被 needs_frame 早退拦掉 */
    const struct woodland_animation_ops *anim = output->server->hooks.animation;
    if (anim && anim->tick) {
        anim->tick(output->server, output);
    }
    if (!woodland_output_commit(output)) {
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_scene_output_send_frame_done(output->scene_output, &now);
    (void)data;
}

/*
 * 缩放落地后重刷所有跟 scale 绑定的东西。
 *
 * 为什么挂在 commit 而不是逐个入口去调：改 scale 的路径有三条，只有
 * backend 的 request_state 会发 request_state 事件；output-management 的
 * apply 走 wlr_backend_commit()，配置重载走 wlr_output_commit_state()，两者
 * 都不发。而三条最终都会以一次成功的 commit 收尾，所以这里才是唯一能覆盖
 * 全部路径的点。
 *
 * commit 每帧都发，所以必须先比 last_scale——否则就是每帧重排全部窗口的
 * SSD（pango + cairo）加重建 X11 滤波。
 */
static void handle_commit(struct wl_listener *listener, void *data)
{
    struct woodland_output *output = wl_container_of(listener, output, commit);
    if (!output->wlr_output) {
        return;
    }
    int eff_w = 0, eff_h = 0;
    wlr_output_effective_resolution(output->wlr_output, &eff_w, &eff_h);
    /*
     * enabled 翻转必须放在缩放闸门之前：--off 一个输出时分辨率可能不变，
     * 若先被闸门拦掉，workspace 就不知道要解绑这个输出。
     */
    bool enabled = output->wlr_output->enabled;
    bool enabled_changed = enabled != output->last_enabled;
    if (enabled_changed) {
        output->last_enabled = enabled;
        wl_signal_emit_mutable(&output->server->output_enabled_changed, output);
    }
    if (output->wlr_output->scale == output->last_scale &&
        eff_w == output->last_eff_width && eff_h == output->last_eff_height) {
        return;
    }
    output->last_scale = output->wlr_output->scale;
    output->last_eff_width = eff_w;
    output->last_eff_height = eff_h;
    woodland_output_refresh_all(output->server);
    if (output->wlr_output->enabled && output->scene_output) {
        woodland_layer_arrange(output->server, output);
    }
    (void)data;
}

static void handle_request_state(struct wl_listener *listener, void *data)
{
    struct woodland_output *output = wl_container_of(listener, output, request_state);
    const struct wlr_output_event_request_state *event = data;
    /* wlr_output_commit_state 会同步 emit events.commit，由 handle_commit 统一做闸门比对与刷新 */
    wlr_output_commit_state(output->wlr_output, event->state);
}

static void handle_output_layout_change(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, output_layout_change);
    if (!server || !server->outputs.next) {
        return;
    }
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link)
    {
        if (!output->wlr_output || !output->wlr_output->enabled || !output->scene_output ||
            output->destroying) {
            continue;
        }
        /*
         * layer tree 挂在 server->scene->tree 下，位置只在 arrange 里按
         * scene_output->x/y 同步；纯位移（wlr-randr --pos）既不改 usable_area
         * 也不产生 commit，不在这里补一次 arrange，顶栏/壁纸会留在旧坐标。
         */
        woodland_layer_arrange(server, output);
        /*
         * 纯位移时 usable_area 不变，arrange 内部的 area_changed 闸门不会放行，
         * 窗口不会跟着平移，所以这里必须显式再来一次。该函数对每个视图都比对
         * 目标外框，重复调用是幂等的。
         */
        woodland_shell_handle_output_workarea_change(server, output);
    }
    (void)data;
}

static void handle_destroy(struct wl_listener *listener, void *data)
{
    struct woodland_output *output = wl_container_of(listener, output, destroy);
    struct woodland_server *server = output->server;
    output->destroying = true;
    /* 先清理预模糊节点、各 layer surface 与 layer tree */
    woodland_effect_output_destroy(output);
    for (int i = 0; i < 4; i++) {
        if (output->layer_tree[i]) {
            struct wlr_scene_node *node, *tmp;
            wl_list_for_each_safe(node, tmp, &output->layer_tree[i]->children, link)
            {
                struct woodland_layer_surface *surface = node->data;
                if (surface) {
                    wlr_layer_surface_v1_destroy(surface->layer_surface);
                }
            }
        }
    }
    wlr_scene_output_destroy(output->scene_output);
    for (int i = 0; i < 4; i++) {
        if (output->layer_tree[i]) {
            wlr_scene_node_destroy(&output->layer_tree[i]->node);
            output->layer_tree[i] = NULL;
        }
    }
    output->wlr_output->data = NULL;
    wl_list_remove(&output->destroy.link);
    wl_list_remove(&output->frame.link);
    wl_list_remove(&output->request_state.link);
    wl_list_remove(&output->commit.link);
    wl_list_remove(&output->link);
    if (output->server && output->server->views.next) {
        struct woodland_view *v;
        wl_list_for_each(v, &output->server->views, link) {
            v->outputs &= ~output->id_bit;
        }
    }

    /*
     * 摘链之后才通知：协议层的广播会遍历 server->outputs，这里必须已经
     * 看不到它。用 wlr_output 而不是 output 作参数，因为 output 马上就被
     * 释放了，而在 wlr_output_finish() 期间它仍然有效。
     *
     * 这里走 server 的信号而不是直接调协议层，是为了不让 output 反过来
     * 依赖 protocol（test_output 只链 output_lib）。
     */
    wl_signal_emit_mutable(&server->output_removed, output->wlr_output);
    woodland_trace_add("output_remove", 0, "%s heads=%d", output->wlr_output->name,
                       wl_list_length(&server->outputs));

    woodland_magnifier_output_destroyed(server, output);
    /* 动画 driver 是借用指针：释放前必须摘掉，否则下一帧 tick 会读已释放的 output */
    const struct woodland_animation_ops *anim = server->hooks.animation;
    if (anim && anim->output_destroyed) {
        anim->output_destroyed(server, output);
    }

    free(output);
    (void)data;
}

static void handle_new_output(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, new_output);
    struct wlr_output *wlr_output = data;

    /* 去重：同一 output 可能被重复通知 */
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link)
    {
        if (output->wlr_output == wlr_output) {
            return;
        }
    }

    /* 非桌面显示设备（如 VR 头显），不加入桌面输出布局与渲染，留给 DRM lease 租用 */
    if (wlr_output->non_desktop) {
        wlr_log(WLR_INFO, "output %s is non-desktop, skipping desktop configuration",
                wlr_output->name);
        return;
    }

    /* ---- 1. 建壳：分配 woodland_output 并接通渲染 ---- */
    output = calloc(1, sizeof(*output));
    if (!output) {
        wlr_log(WLR_ERROR, "failed to allocate woodland_output");
        return;
    }
    output->server = server;
    output->wlr_output = wlr_output;
    /* 建的时候就是当前缩放，别让第一次 commit 白刷一遍全量 */
    output->last_scale = wlr_output->scale;
    wlr_output_effective_resolution(wlr_output, &output->last_eff_width,
                                    &output->last_eff_height);
    /* 同理，enabled 也记当前值：第一次 commit 不该被当成翻转。后面的
     * commit 里若 enabled 变了，再发 output_enabled_changed 给 workspace。 */
    output->last_enabled = wlr_output->enabled;
    wlr_output->data = output;
    uint64_t used_bits = 0;
    struct woodland_output *it;
    wl_list_for_each(it, &server->outputs, link) {
        used_bits |= it->id_bit;
    }
    output->id_bit = 1;
    for (int i = 0; i < 64; i++) {
        uint64_t bit = 1ULL << i;
        if (!(used_bits & bit)) {
            output->id_bit = bit;
            break;
        }
    }

    if (!wlr_output_init_render(wlr_output, server->allocator, server->renderer)) {
        wlr_log(WLR_ERROR, "failed to init output render");
        free(output);
        return;
    }

    /* ---- 2. 挂监听：frame / request_state / commit / destroy ---- */
    /* frame 不用 verbose：headless 静态场景没有帧事件（无 damage 不
     * commit），而且它是高频路径，每次 emit 都付一次账本线性查找不
     * 划算。verbose 的活体示例见 server.c 的 new_output_broadcast */
    woodland_listener_connect(&output->frame, &wlr_output->events.frame, handle_frame,
                              "output.frame");
    woodland_listener_connect(&output->request_state, &wlr_output->events.request_state,
                              handle_request_state, "output.request_state");
    woodland_listener_connect(&output->commit, &wlr_output->events.commit, handle_commit,
                              "output.commit");
    woodland_listener_connect(&output->destroy, &wlr_output->events.destroy, handle_destroy,
                              "output.destroy");

    /*
     * ---- 3. 建 scene：scene_output + 4 棵 layer tree ----
     *
     * 顺序在这里很关键：layout_add_auto() 会立刻触发 layout change，而
     * output-management 的广播正是挂在那个信号上。所以凡是广播里要读的
     * 东西（链表成员、scene_output、layer tree）都必须先就位，否则客户端
     * 收到的第一份配置里根本没有这个 head。
     *
     * 这个 bug 只在热插拔时暴露：headless 输出的 preferred_mode 是 NULL，
     * 下面只提交 ENABLED，不会引起 layout 重算，也就没有第二次广播来纠正
     * 第一份——wdisplays / kanshi 从此看不到这个输出。
     */
    struct wlr_scene_output *scene_output = wlr_scene_output_create(server->scene, wlr_output);
    if (!scene_output) {
        wlr_log(WLR_ERROR, "failed to create scene output");
        goto err_listeners;
    }
    output->scene_output = scene_output;

    /* 创建 4 棵 layer tree，z-order 从下到上：
     * background → bottom → [工作区] → top → overlay → server->popup_tree。
     * lower_to_bottom 先 [1] 后 [0]，保证 background 在 bottom 之下；
     * raise_to_top 先 [2] 后 [3]，再将 server->popup_tree 置于 overlay 之上，
     * 保证所有 popup 统一高于全部 layer-shell 窗口。 */
    for (int i = 0; i < 4; i++) {
        output->layer_tree[i] = wlr_scene_tree_create(&server->scene->tree);
    }
    wlr_scene_node_lower_to_bottom(&output->layer_tree[1]->node);
    wlr_scene_node_lower_to_bottom(&output->layer_tree[0]->node);
    wlr_scene_node_raise_to_top(&output->layer_tree[2]->node);
    wlr_scene_node_raise_to_top(&output->layer_tree[3]->node);
    struct wlr_scene_node *below_popup = &output->layer_tree[3]->node;
    if (server->xwayland_unmanaged_tree) {
        wlr_scene_node_place_above(&server->xwayland_unmanaged_tree->node, below_popup);
        below_popup = &server->xwayland_unmanaged_tree->node;
    }
    if (server->popup_tree) {
        wlr_scene_node_place_above(&server->popup_tree->node, below_popup);
    }
    /*
     * 新建的 layer tree 是插到 scene->tree 末尾的（= 全场景最顶层），
     * popup_tree 又被显式插到 overlay 之上，于是此时的不变量是
     *   ... < layer[3] < popup_tree < (新建的 layer tree 们)
     * 而专用树 snap_mask / privileged_overlay 若已存在，就被压到了新 layer tree
     * 之下 —— 热插拔一块输出后，贴边遮罩与特权覆盖层会突然"钻到"该输出的
     * 面板底下。这里重新抬一次，把不变量恢复：
     *   ... < popup_tree < snap_mask_tree < privileged_overlay_tree
     *
     * selfcheck 的 special_trees_consistent 直接按 scene 根顺序断言这条链，
     * 漏掉这一步就会红（test_selfcheck 里造了同样的现场）。
     */
    woodland_server_raise_special_trees(server, false);

    /* ---- 4. 入链 + 布局 + 提交 + 广播 ---- */
    wl_list_insert(&server->outputs, &output->link);

    /* uuid 在入链后、广播前赋：协议层查 uuid 时输出必须已在链上 */
    woodland_output_uuid_assign(output);

    struct wlr_output_state state;
    wlr_output_state_init(&state);

    int32_t x = 0, y = 0;
    bool has_saved = woodland_output_config_restore(output, &state, &x, &y);

    struct wlr_output_layout_output *layout_output = NULL;
    if (has_saved) {
        layout_output = wlr_output_layout_add(server->output_layout, wlr_output, x, y);
    } else {
        layout_output = wlr_output_layout_add_auto(server->output_layout, wlr_output);
        wlr_output_state_set_enabled(&state, true);
        struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
        if (mode != NULL) {
            wlr_output_state_set_mode(&state, mode);
        }
        struct woodland_config_output_rule *rule = find_output_rule(server, wlr_output->name);
        if (rule && rule->scale > 0.0) {
            wlr_output_state_set_scale(&state, rule->scale);
        }
    }

    if (!layout_output) {
        wlr_log(WLR_ERROR, "failed to add output to layout");
        wlr_output_state_finish(&state);
        wl_list_remove(&output->link);
        goto err_trees;
    }

    wlr_scene_output_layout_add_output(server->scene_layout, layout_output, scene_output);

    if (!wlr_output_commit_state(wlr_output, &state)) {
        wlr_log(WLR_ERROR, "failed to commit output state");
    }
    wlr_output_state_finish(&state);
    output->last_scale = wlr_output->scale;
    wlr_output_effective_resolution(wlr_output, &output->last_eff_width,
                                    &output->last_eff_height);

    /* commit 之后还要再广播一次（enabled/mode 这时才是真值），
     * 由 server.c 的 new_output 后置监听器负责：output 层不该反过来
     * 依赖协议层 */
    wlr_output_create_global(wlr_output, server->display);
    woodland_trace_add("output_add", 0, "%s %dx%d heads=%d", wlr_output->name, wlr_output->width,
                       wlr_output->height, wl_list_length(&server->outputs));
    woodland_session_lock_add_output(server, output);
    /* 新输出可能改变了既有窗口的所在输出（布局/缩放都可能不同） */
    woodland_output_refresh_all(server);
    /* workspace 层据此把工作区组绑定到新输出；放在 commit/广播之后，组拿到的是真值。 */
    wl_signal_emit_mutable(&server->output_added, output);
    return;

err_trees:
    woodland_effect_output_destroy(output);
    for (int i = 0; i < 4; i++) {
        if (output->layer_tree[i]) {
            wlr_scene_node_destroy(&output->layer_tree[i]->node);
        }
    }
    wlr_scene_output_destroy(scene_output);
err_listeners:
    wl_list_remove(&output->frame.link);
    wl_list_remove(&output->request_state.link);
    wl_list_remove(&output->commit.link);
    wl_list_remove(&output->destroy.link);
    free(output);
}

bool woodland_output_reinit_render(struct woodland_server *server,
                                   struct wlr_allocator *allocator,
                                   struct wlr_renderer *renderer)
{
    if (!server || !allocator || !renderer || !server->outputs.next) {
        return false;
    }
    /*
     * 禁用中的输出也要重绑：它仍在 server->outputs 里，wlr_output
     * 内部的 renderer/swapchain 状态还指着旧的一对，重新启用时
     * 第一帧就会踩到已销毁的 renderer（kywc 同此处理）。
     * 恢复在 idle 里跑、与 frame 回调不重叠，热插拔的新输出在
     * handle_new_output 里读的是 server->renderer 当前值——切换
     * 前后接入的输出分别绑旧/新一对，但切换瞬间 server 指针已
     * 更新且本函数遍历的是当下链表，不会漏掉中途接入者之外的。
     */
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link) {
        if (!output->wlr_output) {
            continue;
        }
        if (!wlr_output_init_render(output->wlr_output, allocator, renderer)) {
            wlr_log(WLR_ERROR, "failed to re-init render for output %s",
                    output->wlr_output->name);
            return false;
        }
    }
    /*
     * scene 里还有不在 server->outputs 的私有输出：窗口捕获源
     * （create_with_scene_node）为每个源建一个 wlr_output 并绑创建时的
     * allocator/renderer，源缓存在 view 上跨截图复用。只重绑真实输出
     * 的话，恢复销毁旧的一对后下一次抓同一窗口会踩已释放的 renderer。
     * 把 scene 的全部 scene_output 过一遍，跳过已重绑的真实输出，
     * 其余（捕获私有输出）一并换绑；init_render 会销毁旧 swapchain，
     * 下一帧捕获时按新 allocator 重建并经 constraints_update 刷新
     * 广告的格式，活跃 session 不需要失效重建。回滚路径同样走这里，
     * 换回旧的一对，语义对称。
     */
    if (server->scene && server->scene->outputs.next) {
        struct wlr_scene_output *scene_output;
        wl_list_for_each(scene_output, &server->scene->outputs, link) {
            struct wlr_output *wlr_output = scene_output->output;
            if (!wlr_output) {
                continue;
            }
            bool managed = false;
            wl_list_for_each(output, &server->outputs, link) {
                if (output->wlr_output == wlr_output) {
                    managed = true;
                    break;
                }
            }
            if (managed) {
                continue;
            }
            if (!wlr_output_init_render(wlr_output, allocator, renderer)) {
                wlr_log(WLR_ERROR, "failed to re-init render for capture output %s",
                        wlr_output->name);
                return false;
            }
            /*
             * swapchain 已换，旧 damage 不可信：全量标脏让活跃捕获
             * session 尽快拿到新 renderer 渲的帧。必须走 output 的
             * damage 事件而不是直接加 damage_ring——捕获源的帧回调
             * 只看 scene_output->pending_commit_damage 是否非空，
             * damage_ring 不填充它，静止窗口的 session 会一直等不到
             * 恢复后的第一帧。damage 事件经 scene 的监听同时填充
             * 两处并排帧。
             */
            pixman_region32_t damage;
            pixman_region32_init_rect(&damage, 0, 0,
                                      wlr_output->width, wlr_output->height);
            struct wlr_output_event_damage event = {
                .output = wlr_output,
                .damage = &damage,
            };
            wl_signal_emit_mutable(&wlr_output->events.damage, &event);
            pixman_region32_fini(&damage);
        }
    }
    return true;
}

bool woodland_output_init(struct woodland_server *server)
{
    wl_list_init(&server->outputs);
    wl_signal_init(&server->output_removed);
    wl_signal_init(&server->output_added);
    wl_signal_init(&server->output_enabled_changed);

    if (!server->popup_tree && server->scene) {
        server->popup_tree = wlr_scene_tree_create(&server->scene->tree);
        if (!server->popup_tree) {
            return false;
        }
    }

    server->output_layout = wlr_output_layout_create(server->display);
    if (!server->output_layout) {
        return false;
    }

    server->scene_layout = wlr_scene_attach_output_layout(server->scene, server->output_layout);
    if (!server->scene_layout) {
        wlr_output_layout_destroy(server->output_layout);
        server->output_layout = NULL;
        return false;
    }

    /* xdg-output：客户端（grim 等截图工具）靠它拿输出的布局位置与逻辑尺寸，
     * 否则只能按 wl_output 的物理模式猜，区域截图会算错。 */
    server->xdg_output_manager =
        wlr_xdg_output_manager_v1_create(server->display, server->output_layout);
    if (!server->xdg_output_manager) {
        wlr_log(WLR_ERROR, "failed to create xdg-output manager");
        return false;
    }

    woodland_listener_connect(&server->new_output, &server->backend->events.new_output,
                              handle_new_output, "output.new_output");
    woodland_listener_connect(&server->output_layout_change,
                              &server->output_layout->events.change,
                              handle_output_layout_change, "output.layout_change");

    return true;
}

void woodland_output_finish(struct woodland_server *server)
{
    /*
     * 不能拿 output_layout 非空当"init 走完了"的判据：init 在 xdg-output
     * manager 创建失败时 return false，那时 output_layout 已经建好，但这两个
     * 监听器还没接线。逐条看 link.prev，未接线的直接跳过（同 server_finish）。
     */
    if (server->new_output.link.prev) {
        wl_list_remove(&server->new_output.link);
    }
    if (server->output_layout_change.link.prev) {
        wl_list_remove(&server->output_layout_change.link);
    }

    /* 释放所有 woodland_output 并摘除其在 wlr_output 上的监听器。
     * scene_output 由 scene 销毁负责（server.c 在 scene 释放前调用本函数，
     * 若这里不摘监听，backend 销毁时会再次触发 handle_destroy 而 UAF） */
    struct woodland_output *output, *tmp;
    wl_list_for_each_safe(output, tmp, &server->outputs, link)
    {
        wl_list_remove(&output->frame.link);
        wl_list_remove(&output->request_state.link);
        wl_list_remove(&output->commit.link);
        wl_list_remove(&output->destroy.link);
        wl_list_remove(&output->link);
        free(output);
    }

    if (server->scene_layout) {
        /* 自动随 output_layout 销毁；销毁 output_layout 前先置空自身引用 */
        server->scene_layout = NULL;
    }
    if (server->output_layout) {
        wlr_output_layout_destroy(server->output_layout);
        server->output_layout = NULL;
    }
}
