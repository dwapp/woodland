// SPDX-License-Identifier: GPL-2.0-only
#include "util/listener.h"
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

#include <wlr/types/wlr_alpha_modifier_v1.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_ext_data_control_v1.h>
#include <wlr/types/wlr_fixes.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_pointer_constraints_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/util/log.h>

#include "capture.h"
#include "config.h"
#if WOODLAND_HAVE_XWAYLAND
#include <wlr/xwayland.h>
#endif
#if WOODLAND_HAVE_SYSTEMD
#include <systemd/sd-daemon.h>
#endif
#if WOODLAND_HAVE_EFFECTS
#include <scenefx/render/fx_renderer/fx_renderer.h>
#endif
#include "cursor.h"
#include "effect.h"
#include "ime.h"
#include "ipc.h"
#include "layer.h"
#include "magnifier.h"
#include "output.h"
#include "protocol.h"
#include "seat.h"
#include "touch.h"
#include "input_config.h"
#include "selfcheck.h"
#include "server.h"
#include "session_lock.h"
#include "trace.h"
#include "view_anim.h"
#include "util/env.h"
#include "view.h"
#include "woodland.h"
#include "woodland_config.h"
#include "workspace.h"
#if WOODLAND_HAVE_XWAYLAND
#include "xwayland.h"
#endif

static int handle_terminate(int signal, void *data)
{
    struct wl_display *display = data;
    wlr_log(WLR_INFO, "received signal %d, terminating", signal);
    wl_display_terminate(display);
    return 0;
}

bool woodland_server_appearance_save(struct woodland_server *server)
{
    if (!server || !server->config) {
        return false;
    }
    return woodland_config_appearance_save(server->config);
}

/*
 * 重载成功后的设备刷新。
 *
 * 这些值（[[output]] 的 scale、[input.touchpad]）只在设备接入时读过一次，
 * 所以必须在文件重载后补一次。两个入口（SIGHUP 与 wctl reload）都走这里，
 * 保证“重载成功”与实际生效一致。
 *
 * 之所以不放进 woodland_config_apply：那个函数也会被 treeland-appearance
 * 的 set_* 触发，会把用户刚用 wlr-randr 调的缩放打回配置文件里的值。
 */
static void woodland_server_config_side_effects(struct woodland_server *server)
{
    if (!server) {
        return;
    }
    woodland_output_apply_rules(server);
    /* 触摸板同理：配置只在设备接入时读过一次，重载要对在线设备补一次 */
    woodland_input_reconfigure(server);
}

static int handle_sighup(int signal, void *data)
{
    struct woodland_server *server = data;
    wlr_log(WLR_INFO, "received signal %d (SIGHUP), reloading configuration", signal);
    if (woodland_config_reload(server)) {
        woodland_server_config_side_effects(server);
    }
    return 0;
}

static void handle_request_set_shape(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, request_set_shape);
    if (server->current_constraint &&
        server->current_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
        return;
    }
    struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
    const char *name = wlr_cursor_shape_v1_name(event->shape);
    woodland_cursor_set(server, name);
}

/*
 * 新输出的第二次配置广播。
 *
 * 第一次是 wlr_output_layout_add_auto() 内部触发的（layout change → 协议层
 * 广播），那一刻输出刚进链表、还没 commit；而 headless 输出没有 preferred
 * mode，commit 只设 ENABLED，不会引起布局重算，于是再也没有信号来纠正那
 * 一份——wdisplays / kanshi 从此看不到这个输出。本监听器注册在
 * handle_new_output 之后，跑的时候输出已经完全就位。
 */
static void handle_new_output_broadcast(struct wl_listener *listener, void *data)
{
    struct woodland_server *server = wl_container_of(listener, server, new_output_broadcast);
    struct wlr_output *wlr_output = data;
    if (wlr_output && wlr_output->non_desktop) {
        return;
    }
    /* 协议层可能还没初始化（headless 的首个输出早于 protocol init），
     * 那种情况由 woodland_protocol_init 末尾的补广播覆盖 */
    woodland_protocol_output_changed(server);

    /*
     * 壁纸基线要重新压到图层树之下：output.c 的图层树是 lower_to_bottom()
     * 建的，每来一个输出都会把壁纸顶到 layer-shell background 上面去。
     * 这里必须晚于 handle_new_output（本监听器注册在 protocol init 之后）。
     */
    woodland_protocol_output_added(server, wlr_output);
}

/* ==================== GPU reset 恢复 ==================== */

/*
 * 建 renderer 的唯一入口（init 与 reset 恢复共用）。
 *
 * 有 effects 时必须用 scenefx 的 fx renderer：scenefx 的 scene 把
 * output->renderer 直接当 fx_renderer 用，塞一个 wlroots 的
 * pixman/gles2 renderer 进去会按错误的结构布局读内存。
 */
static struct wlr_renderer *server_create_renderer(struct woodland_server *server)
{
#if WOODLAND_HAVE_EFFECTS
    struct wlr_renderer *renderer = fx_renderer_create(server->backend);
    if (!renderer) {
        /*
         * 软件渲染再试一次。能救回来的是"有 DRM 节点、但 GPU 开不出
         * GLES2 上下文"：EGL 换 llvmpipe，buffer 照样从 gbm 出。
         * 没有 DRM 节点的机器救不回来，见 init 里 allocator 的注释。
         */
        wlr_log(WLR_INFO, "fx renderer creation failed, retrying with llvmpipe");
        setenv("WLR_RENDERER_FORCE_SOFTWARE", "1", 1);
        renderer = fx_renderer_create(server->backend);
    }
    return renderer;
#else
    return wlr_renderer_autocreate(server->backend);
#endif
}

static void handle_renderer_lost(struct wl_listener *listener, void *data);

static void watch_renderer_lost(struct woodland_server *server)
{
    if (server->renderer_lost.link.prev) {
        wl_list_remove(&server->renderer_lost.link);
        wl_list_init(&server->renderer_lost.link);
    }
    woodland_listener_connect(&server->renderer_lost,
                              &server->renderer->events.lost,
                              handle_renderer_lost, "server.renderer_lost");
}

/*
 * idle 里真正换 renderer。顺序对齐 kywc 的 do_renderer_recreate：
 * 先建新的一对、重绑全部输出，任一步失败回滚到旧的一对并重挂
 * lost 监听，等下一次 reset 再试；成功才切换 server 指针、
 * set_renderer、广播，最后先销毁旧 renderer 再销毁旧 allocator
 * （renderer 的监听拆 swapchain 时还引用旧 allocator 的 buffer）。
 *
 * 已知限制（骨架阶段不假装解决）：
 * - dmabuf/syncobj 全局仍绑在旧 renderer 上。wlr_renderer_init_wl_display
 *   不能对新 renderer 再调一次（会多出一个 wl_shm 全局，见 init 注释），
 *   而 wlroots 没有给 linux-dmabuf 全局换 renderer 的入口；新旧
 *   renderer 同设备同驱动时 formats 一致，沿用旧全局可工作，
 *   不一致时客户端拿到的 feedback 可能过期。
 * - 静态 surface 的纹理不重导入：wlr_compositor_set_renderer 只换
 *   指针，client_buffer 的 texture 在旧 renderer 销毁时被置 NULL，
 *   只有客户端再次 commit 才重建，壁纸/面板这类静态 layer-shell
 *   可能空白到下一次 commit。这是 wlroots 上游问题，绕法待定。
 */
static void renderer_recovery_idle(void *data)
{
    struct woodland_server *server = data;
    server->renderer_recovery_idle = NULL;
    server->renderer_recovery_pending = false;

    if (!server->renderer || !server->backend) {
        return;
    }
    wlr_log(WLR_ERROR, "GPU reset: re-creating renderer");

    struct wlr_renderer *renderer = server_create_renderer(server);
    if (!renderer) {
        wlr_log(WLR_ERROR, "GPU reset: failed to re-create renderer, keeping the lost one");
        watch_renderer_lost(server);
        return;
    }
    struct wlr_allocator *allocator = wlr_allocator_autocreate(server->backend, renderer);
    if (!allocator) {
        wlr_log(WLR_ERROR, "GPU reset: failed to re-create allocator, keeping the lost one");
        wlr_renderer_destroy(renderer);
        watch_renderer_lost(server);
        return;
    }

    struct wlr_renderer *old_renderer = server->renderer;
    struct wlr_allocator *old_allocator = server->allocator;

    if (!woodland_output_reinit_render(server, allocator, renderer) ||
        !woodland_capture_reinit_render(server, allocator, renderer)) {
        wlr_log(WLR_ERROR, "GPU reset: failed to rebind outputs, rolling back");
        woodland_output_reinit_render(server, old_allocator, old_renderer);
        woodland_capture_reinit_render(server, old_allocator, old_renderer);
        wlr_allocator_destroy(allocator);
        wlr_renderer_destroy(renderer);
        watch_renderer_lost(server);
        return;
    }

    server->renderer = renderer;
    server->allocator = allocator;
    watch_renderer_lost(server);
    if (server->compositor) {
        wlr_compositor_set_renderer(server->compositor, renderer);
    }
    server->renderer_recoveries++;

    /* 广播在旧的一对销毁之前：订阅者重建缓存用新 renderer，
     * 旧缓存若需显式释放，此时旧 renderer 还活着。 */
    woodland_signal_emit(&server->renderer_changed, renderer);
#if WOODLAND_HAVE_EFFECTS
    /* 预模糊缓存的内容随 reset 丢失，标脏让下一帧重采 */
    woodland_effect_mark_blur_dirty(server);
#endif

    wlr_renderer_destroy(old_renderer);
    if (old_allocator) {
        wlr_allocator_destroy(old_allocator);
    }

    /*
     * 光标图像的纹理在旧 renderer 上。客户端 surface 光标同属
     * "静态纹理不重导入"问题，这里先退回默认 xcursor 保证可见，
     * 客户端下一次 set_cursor 会恢复自己的形状。
     */
    woodland_cursor_set(server, "default");

    /* 全量重绘：reset 前的 damage 状态不可信 */
    if (server->outputs.next) {
        struct woodland_output *output;
        wl_list_for_each(output, &server->outputs, link) {
            if (output->scene_output) {
                wlr_damage_ring_add_whole(&output->scene_output->damage_ring);
            }
            if (output->wlr_output) {
                wlr_output_schedule_frame(output->wlr_output);
            }
        }
    }
    wlr_log(WLR_INFO, "GPU reset: renderer recovered (total %llu)",
            (unsigned long long)server->renderer_recoveries);
}

static void handle_renderer_lost(struct wl_listener *listener, void *data)
{
    (void)data;
    struct woodland_server *server = wl_container_of(listener, server, renderer_lost);
    /*
     * 只排 idle，绝不当场销毁：wl_signal_emit_mutable 迭代时往
     * 监听链表塞临时 link，回调里 destroy 会撞"监听链表须为空"
     * 的断言，失败的那次渲染调用也还在栈上（river 同此处理）。
     * reset 持续期间每次 begin pass 都重复 emit，pending 标志
     * 把它们合并成一次恢复。
     */
    if (server->renderer_recovery_pending) {
        return;
    }
    server->renderer_recovery_pending = true;
    server->renderer_recovery_idle =
        wl_event_loop_add_idle(server->event_loop, renderer_recovery_idle, server);
    if (!server->renderer_recovery_idle) {
        server->renderer_recovery_pending = false;
        wlr_log(WLR_ERROR, "GPU reset: failed to schedule renderer recovery");
    }
}

bool woodland_server_debug_renderer_lost(struct woodland_server *server)
{
    if (!server || !server->renderer) {
        return false;
    }
    /* 连发两次：第二次必须被合并，冒烟测试断言 recoveries 只 +1 */
    wl_signal_emit_mutable(&server->renderer->events.lost, NULL);
    wl_signal_emit_mutable(&server->renderer->events.lost, NULL);
    return server->renderer_recovery_pending;
}

static const struct woodland_animation_ops animation_ops = {
    .tick = woodland_animation_tick,
    .active = woodland_animation_active,
    .output_destroyed = woodland_animation_output_destroyed,
};

static const struct woodland_config_ops config_ops = {
    .appearance_save = woodland_server_appearance_save,
    .apply_side_effects = woodland_server_config_side_effects,
};

static const struct woodland_server_ops server_ops = {
    .debug_renderer_lost = woodland_server_debug_renderer_lost,
};

bool woodland_server_init(struct woodland_server *server)
{
    /* ipc_fd 的 0 是 stdin：先置 -1，避免 finish 里误关标准输入 */
    server->ipc_fd = -1;
    wl_list_init(&server->ipc_clients);
    /*
     * finish 会被 main 在 init **失败之后**无条件调用（`if (!init) { finish;
     * return 1; }`），而它要遍历下面这几个链表。头是 {0} 时
     * wl_list_for_each_safe 第一次就会解引用 NULL —— effects 构建在没有 DRM
     * render node 的机器上（allocator 就在这之前失败）正是段错误退出，而不是
     * 打印一句"起不来"。
     *
     * 各模块的 init 里还会再 wl_list_init 一次，对空链表是幂等的；反过来不能
     * 只留模块那一份——单测直接调模块 init，删了它们自己就崩。
     *
     * touch_devices / touch_points 同理：它们只在 woodland_seat_init 里 init，
     * 而 seat_init 之前的 backend / renderer / allocator 失败都会走到 finish
     * （woodland_touch_finish 会遍历 touch_points）。
     */
    wl_list_init(&server->workspaces);
    wl_list_init(&server->workspace_groups);
    wl_list_init(&server->outputs);
    wl_list_init(&server->touch_devices);
    wl_list_init(&server->touch_points);
    wl_list_init(&server->touchpads);
    wl_signal_init(&server->renderer_changed);
    woodland_selfcheck_init(server);

    server->display = wl_display_create();
    if (!server->display) {
        wlr_log(WLR_ERROR, "failed to create wayland display");
        return false;
    }

    wl_display_set_default_max_buffer_size(server->display, 1024 * 1024);
    /* Java AWT (JetBrains IDEs 等) 默认非 reparenting 避免窗口空白与错位 (对齐 labwc) */
    setenv("_JAVA_AWT_WM_NONREPARENTING", "1", 0);

    server->event_loop = wl_display_get_event_loop(server->display);

    server->sigint_source =
        wl_event_loop_add_signal(server->event_loop, SIGINT, handle_terminate, server->display);
    server->sigterm_source =
        wl_event_loop_add_signal(server->event_loop, SIGTERM, handle_terminate, server->display);
    server->sighup_source =
        wl_event_loop_add_signal(server->event_loop, SIGHUP, handle_sighup, server);
    if (!server->sigint_source || !server->sigterm_source || !server->sighup_source) {
        wlr_log(WLR_ERROR, "failed to register signal handler");
        return false;
    }
    struct sigaction sa = {0};
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPIPE, &sa, NULL);

    struct wlr_session *session = NULL;
    server->backend = wlr_backend_autocreate(server->event_loop, &session);
    if (!server->backend) {
        wlr_log(WLR_ERROR, "failed to create backend");
        return false;
    }
    /*
     * session 由 autocreate 创建（logind / direct 会话），backend 销毁时一并
     * 释放，这里只记句柄：VT 切换键（seat.c）和 session inactive 时跳过
     * 渲染（output.c）都要用它。headless 后端没有会话概念，保持 NULL。
     */
    server->session = session;

    server->renderer = server_create_renderer(server);
    if (!server->renderer) {
        wlr_log(WLR_ERROR, "failed to create renderer");
        return false;
    }
    /* GPU reset 恢复：lost 监听从 renderer 出生就挂上，恢复时重挂到新的一对 */
    watch_renderer_lost(server);

    wlr_renderer_init_wl_display(server->renderer, server->display);

    server->allocator = wlr_allocator_autocreate(server->backend, server->renderer);
    if (!server->allocator) {
        wlr_log(WLR_ERROR, "failed to create allocator");
#if WOODLAND_HAVE_EFFECTS
        /*
         * effects 构建没有软件缓冲路径可退，这是结构性的：fx renderer 只声明
         * WLR_BUFFER_CAP_DMABUF（scenefx 的 render/fx_renderer/fx_renderer.c
         * 里 wlr_renderer_init 的实参），于是 wlr_allocator_autocreate 里：
         *   - shm 分支要求 renderer 也声明 SHM|DATA_PTR，声明里没有 → 跳过；
         *   - udmabuf 分支只判能力位是否 overlap，会试一次，但没有 /dev/udmabuf
         *     （内核模块默认不加载）就失败；
         *   - 剩下只有 gbm，而 gbm 必须有 DRM render node。
         * 所以没有 /dev/dri 的机器（CI runner 就是）上，上面那句 retrying with
         * llvmpipe 顶多把 GL 换成软件实现，buffer 分配仍然过不去。
         */
        int drm_fd = wlr_backend_get_drm_fd(server->backend);
        if (drm_fd < 0) {
            drm_fd = wlr_renderer_get_drm_fd(server->renderer);
        }
        wlr_log(WLR_ERROR,
                "effects build needs a DRM render node for buffer allocation "
                "(fx renderer advertises DMABUF only; drm_fd=%d)", drm_fd);
#endif
        return false;
    }

    /* 基础协议：compositor 是客户端分配 surface 的必需接口；
     * subcompositor 处理 subsurface；data-device-manager 处理剪贴板。
     * 三者均挂在 display 上，随 display 销毁自动释放。 */
    server->compositor = wlr_compositor_create(server->display, 6, server->renderer);
    wlr_subcompositor_create(server->display);
    wlr_data_device_manager_create(server->display);
    /*
     * wl_shm 不用单独建：上面 wlr_renderer_init_wl_display() 内部已经调过
     * wlr_renderer_init_wl_shm()。再调一次会出现**两个 wl_shm 全局**
     * （wayland-info 能看到 name 1 和 name 5），客户端会按名字各绑一个，
     * 谁都不是"唯一的那份"；冒烟探针里也表现为绑第二个时把第一个代理泄漏掉。
     */

    /* 补充协议：全部是 wlroots 原生 manager，创建即完成接线。
     * alpha_modifier / single_pixel 由 scene 自动集成；
     * fractional_scale 由 scene surface 进入输出时自动 notify。
     * 版本号对齐 labwc（ext_data_control=1、fractional_scale=1）。 */
    wlr_data_control_manager_v1_create(server->display);
    wlr_ext_data_control_manager_v1_create(server->display, 1);
    wlr_single_pixel_buffer_manager_v1_create(server->display);
    wlr_fractional_scale_manager_v1_create(server->display, 1);
    wlr_alpha_modifier_v1_create(server->display);
    /* wl_fixes：核心 wayland.xml 协议补丁（destroy_registry），修 wl_registry
     * 的生命周期问题。wlroots 0.20.2 只实现 version 1（ack_global_remove 为
     * since=2），版本号对齐 labwc。 */
    wlr_fixes_create(server->display, 1);

    server->scene = wlr_scene_create();
    if (!server->scene) {
        wlr_log(WLR_ERROR, "failed to create scene");
        return false;
    }
    server->popup_tree = wlr_scene_tree_create(&server->scene->tree);
    if (!server->popup_tree) {
        wlr_log(WLR_ERROR, "failed to create popup tree");
        return false;
    }
    /*
     * 工作区根必须早于 output 层的 layer tree 创建：output.c 会把 background
     * 压到底、把 top/overlay 抬到最高，工作区根自然落在 bottom 与 top 之间。
     * 若等工作区初始化时才建，它会排到 overlay 之上，普通窗口会盖住面板。
     */
    server->workspace_root = wlr_scene_tree_create(&server->scene->tree);
    if (!server->workspace_root) {
        wlr_log(WLR_ERROR, "failed to create workspace root");
        return false;
    }
    /*
     * tag 特判窗口的专用容器（docs/layer-scope-and-tag-special-cases.md §4.5）。
     *
     * 建的顺序 snap_mask → privileged_overlay 就是 z 序自低到高，两者都在
     * popup_tree 之上。但"晚建"只决定此刻的兄弟顺序：output.c 建 layer tree
     * 时会 raise overlay，session_lock.c 建锁屏树时会 raise 自己，都会打乱
     * 这两棵树的相对位置，所以这里建完显式抬一次，session_lock 那边再抬一次。
     */
    server->snap_mask_tree = wlr_scene_tree_create(&server->scene->tree);
    if (!server->snap_mask_tree) {
        wlr_log(WLR_ERROR, "failed to create snap mask tree");
        return false;
    }
    server->privileged_overlay_tree = wlr_scene_tree_create(&server->scene->tree);
    if (!server->privileged_overlay_tree) {
        wlr_log(WLR_ERROR, "failed to create privileged overlay tree");
        return false;
    }
    woodland_server_raise_special_trees(server, false);
    if (!woodland_output_init(server)) {
        wlr_log(WLR_ERROR, "failed to init output");
        return false;
    }
    woodland_magnifier_init(server);

#if WOODLAND_HAVE_EFFECTS
    /* 模糊参数由 [effects] 配置驱动，按需创建预模糊缓存（需在 output_init 之后） */
    woodland_effect_apply_scene_config(server);
#endif
    if (!woodland_cursor_init(server)) {
        wlr_log(WLR_ERROR, "failed to init cursor");
        return false;
    }

    if (!woodland_seat_init(server)) {
        wlr_log(WLR_ERROR, "failed to init seat");
        return false;
    }

    if (!woodland_ime_init(server)) {
        wlr_log(WLR_ERROR, "failed to init ime");
        return false;
    }
    if (!woodland_session_lock_init(server)) {
        wlr_log(WLR_ERROR, "failed to init session lock");
        return false;
    }
    if (!woodland_shell_init(server)) {
        wlr_log(WLR_ERROR, "failed to init shell");
        return false;
    }

    /*
     * 配置要在 workspace 之前装载：workspace_init 按 general.workspace_count
     * 建组，放到 init 末尾的话它只能看到默认值。
     *
     * 位置选在 shell_init 之后，是因为 woodland_config_apply 的 effects 分支会
     * 遍历 server->views —— 那条链表在 shell_init 里才初始化，早一步就是空指针。
     * 此时 cursor / seat / shell 都已就位，keyboards 与 views 还是空的，
     * apply_* 内部都有空判，协议层刷新也在 server->proto 为 NULL 时跳过。
     */
    if (!server->config) {
        struct woodland_config *cfg = woodland_config_load(server->config_path);
        woodland_config_apply(server, cfg);
    }

    if (!woodland_workspace_init(server)) {
        wlr_log(WLR_ERROR, "failed to init workspace");
        return false;
    }

    if (!woodland_layer_init(server)) {
        wlr_log(WLR_ERROR, "failed to init layer");
        return false;
    }

    /*
     * 光标监听器必须**早于**协议层注册。
     *
     * wl_signal 的监听器按注册顺序调用，而协议层的 motion 回调要给
     * relative-pointer 客户端发相对位移——它内部取的是
     * seat->pointer_state.focused_client。shell 的回调会更新 pointer focus，
     * 所以它必须排前面；否则跨 surface（或从桌面首次进入客户端）的那一帧，
     * relative motion 会按旧焦点发送：首个 delta 要么被丢弃，要么发给刚
     * 离开的客户端。
     */
    woodland_cursor_init_events(server);
    woodland_touch_init(server);

    /* 上游协议：依赖 cursor / seat / output_layout / shell 都已就位，
     * 所以放在最后。内部只做接线，失败即整体失败（缺协议比半个协议好查）。 */
    if (!woodland_protocol_init(server)) {
        wlr_log(WLR_ERROR, "failed to init protocol layer");
        return false;
    }

    /* 新输出的收尾广播。必须在 woodland_output_init 之后注册，才会排在
     * handle_new_output 后面执行——那时输出已经进链表、已 commit，
     * 广播里的 enabled/mode 才是真值。
     *
     * verbose 注册（emit 自动计数）：它是 connect_verbose 的活体示例，
     * 选它是因为启动必发一次——smoke 拿"emits >= 1"断言计账链路是活的；
     * 同时它自己就是坑 2 的契约现场，跑没跑一眼可查 */
    woodland_listener_connect_verbose(&server->new_output_broadcast,
                                      &server->backend->events.new_output,
                                      handle_new_output_broadcast, "server.new_output");

    if (!woodland_capture_init(server)) {
        wlr_log(WLR_ERROR, "failed to init capture");
        return false;
    }

    /* Xwayland：需要 compositor（surface 分配）与 seat（X 输入焦点），
     * 所以放在 seat/shell 之后。lazy 模式：首个 X 客户端连接才拉进程。 */
#if WOODLAND_HAVE_XWAYLAND
    if (!woodland_xwayland_init(server)) {
        wlr_log(WLR_ERROR, "failed to init xwayland");
        return false;
    }
#endif

    server->cursor_shape_manager = wlr_cursor_shape_manager_v1_create(server->display, 2);
    if (!server->cursor_shape_manager) {
        wlr_log(WLR_ERROR, "failed to create cursor-shape manager");
        return false;
    }

    woodland_listener_connect(&server->request_set_shape,
                              &server->cursor_shape_manager->events.request_set_shape,
                              handle_request_set_shape, "server.request_set_shape");

    /* 协议层 set_* 后要落盘：config 的写入口经钩子暴露，避免 protocol_lib
     * 链接 config_lib 成环（见 woodland.h 的 woodland_config_ops 注释）。 */
    server->hooks.config = &config_ops;
    server->hooks.animation = &animation_ops;
    server->hooks.server = &server_ops;
    return true;
}

/* ==================== 默认快捷键客户端 ==================== */

/*
 * 非 DDE 会话里把全局快捷键补上：启动 woodland-shortcutd
 * （src/shortcutd，treeland-shortcut-manager-v3 的客户端）。
 *
 * 为什么这件事必须由合成器来做，而且必须看 XDG_CURRENT_DESKTOP：
 *
 *   协议规定同一时刻只有一个客户端能持有 shortcut manager，第二个 acquire
 *   直接 occupied 协议错误。DDE 会话里那个位置是 dde-daemon 的，woodland
 *   要是抢先拉自己的客户端，DDE 的全局快捷键就整套失效——而且失败在对方
 *   那一侧，用户只会看到"DDE 快捷键突然不好使"。
 *
 *   反过来，LXQt / noctalia / quickshell 这些壳体没有 DDE 的 keybinding
 *   服务，桌面里没有任何人能注册快捷键；而合成器自身已经没有内置键位表
 *   （Alt+Tab / Alt+1..0 全交给 shortcut 客户端注册），没人注册就是一台
 *   连"切窗口"都按不出来的机器。所以非 DDE 会话里补一个默认客户端是必要
 *   的，而"是不是 DDE"只能靠会话的桌面名判断。
 *
 * 开关：--no-shortcut-client（合成器）、$WOODLAND_SHORTCUTD=off（环境）、
 * 以及 shortcutd 自己配置里的 [general] enabled = false。
 */
static bool desktop_owns_shortcuts(void)
{
    /* 三个会话变量都看（见 util/env.h：漏设一个就误判，代价是废掉 DDE 键位） */
    return woodland_session_is_dde();
}

static const char *env_or_dash(const char *name)
{
    const char *value = getenv(name);
    return (value && *value) ? value : "-";
}

/*
 * 找可执行文件的顺序：
 *   1. $WOODLAND_SHORTCUTD  —— 冒烟测试和开发时直接指向 build 目录里的二进制
 *   2. 与合成器自己同目录（装完同在 bindir；build 树里退一格是 src/shortcutd/）
 *   3. 编译期 bindir
 *   4. 都没有 → NULL，交给 execvp 搜 PATH
 */
static const char *shortcut_client_locate(char *buf, size_t len)
{
    const char *override = getenv("WOODLAND_SHORTCUTD");
    if (override && *override && !woodland_env_is_off(override)) {
        snprintf(buf, len, "%s", override);
        if (access(buf, X_OK) == 0) {
            return buf;
        }
        wlr_log(WLR_ERROR, "WOODLAND_SHORTCUTD=%s is not executable, falling back", override);
    }

    char exe[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        char *slash = strrchr(exe, '/');
        if (slash) {
            *slash = '\0';
            /* 路径截断时不算命中；检查返回值也避免 -O2 下
             * -Wformat-truncation 对 snprintf 的误报。 */
            if (snprintf(buf, len, "%s/woodland-shortcutd", exe) < (int)len &&
                access(buf, X_OK) == 0) {
                return buf;
            }
            if (snprintf(buf, len, "%s/shortcutd/woodland-shortcutd", exe) < (int)len &&
                access(buf, X_OK) == 0) {
                return buf;
            }
        }
    }

    snprintf(buf, len, "%s/woodland-shortcutd", WOODLAND_BINDIR);
    if (access(buf, X_OK) == 0) {
        return buf;
    }
    return NULL;
}

static void start_shortcut_client(struct woodland_server *server)
{
    if (server->no_shortcut_client) {
        woodland_trace_add("spawn", 0, "shortcut client: disabled by --no-shortcut-client");
        return;
    }
    if (woodland_env_is_off(getenv("WOODLAND_SHORTCUTD"))) {
        woodland_trace_add("spawn", 0, "shortcut client: disabled by WOODLAND_SHORTCUTD");
        wlr_log(WLR_INFO, "shortcut client: disabled by WOODLAND_SHORTCUTD");
        return;
    }
    if (desktop_owns_shortcuts()) {
        woodland_trace_add("spawn", 0,
                           "shortcut client: skipped (DDE session: current=%s session=%s legacy=%s)",
                           env_or_dash("XDG_CURRENT_DESKTOP"),
                           env_or_dash("XDG_SESSION_DESKTOP"),
                           env_or_dash("DESKTOP_SESSION"));
        wlr_log(WLR_INFO, "shortcut client: DDE session (XDG_CURRENT_DESKTOP=%s, "
                          "XDG_SESSION_DESKTOP=%s, DESKTOP_SESSION=%s), "
                          "leaving global shortcuts to the desktop",
                env_or_dash("XDG_CURRENT_DESKTOP"), env_or_dash("XDG_SESSION_DESKTOP"),
                env_or_dash("DESKTOP_SESSION"));
        return;
    }

    char path[PATH_MAX];
    const char *exe = shortcut_client_locate(path, sizeof(path));

    pid_t pid = fork();
    if (pid < 0) {
        wlr_log_errno(WLR_ERROR, "failed to fork for shortcut client");
        return;
    }
    if (pid == 0) {
        /* 和 xwayland 的 xinitrc 同一套模型：中间层立即退出，孙进程脱离会话，
         * 这样 wsd 不会成为合成器的子进程（合成器崩了它也照常收尾），
         * 也不会攒僵尸——父进程阻塞回收的只是这个壳。 */
        setsid();
        pid_t grandchild = fork();
        if (grandchild < 0) {
            _exit(127);
        }
        if (grandchild == 0) {
            if (exe) {
                execl(exe, "woodland-shortcutd", (char *)NULL);
            } else {
                execlp("woodland-shortcutd", "woodland-shortcutd", (char *)NULL);
            }
            _exit(127);
        }
        _exit(0);
    }
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        /* 等壳退出，别被信号打断成僵尸 */
    }

    woodland_trace_add("spawn", 0, "shortcut client: started %s",
                       exe ? exe : "woodland-shortcutd (PATH)");
    wlr_log(WLR_INFO, "shortcut client: started %s", exe ? exe : "woodland-shortcutd");
}

/* ==================== DDE 会话里的合成器辅助拉起 ==================== */

#if WOODLAND_HAVE_SYSTEMD && WOODLAND_HAVE_XWAYLAND
/*
 * 跑一个一次性命令并回收（阻塞等它退出）。只用于 systemctl --user
 * set-environment 这类即时返回的短命令，不用于常驻进程。
 */
static void run_one_shot(const char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0) {
        wlr_log_errno(WLR_ERROR, "fork failed");
        return;
    }
    if (pid == 0) {
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
        /* 等它退出，别被信号打断成僵尸 */
    }
}

/*
 * 把 name=value 导进用户 systemd 会话环境（等价于
 * `systemctl --user set-environment name=value`），让 systemd 之后拉起的
 * 服务（dde-shell、X11 应用、wallpaper-factory 等）都能看到。
 *
 * 为什么不能只 setenv：合成器进程里 setenv 只影响自己和 fork 的子进程，
 * systemd 启动的服务有自己的环境块，看不到合成器进程的内存环境。
 * 动态值（DISPLAY=:1 的 display 号）不能写死在 unit 里，只能运行时导。
 */
static void export_user_environment(const char *name, const char *value)
{
    if (!name || !value || !value[0]) {
        return;
    }
    char entry[512];
    int n = snprintf(entry, sizeof(entry), "%s=%s", name, value);
    if (n < 0 || (size_t)n >= sizeof(entry)) {
        wlr_log(WLR_ERROR, "environment entry too long: %s", name);
        return;
    }
    const char *argv[] = {
        "/usr/bin/systemctl", "--user", "set-environment", entry, NULL,
    };
    run_one_shot(argv);
}
#endif /* WOODLAND_HAVE_SYSTEMD && WOODLAND_HAVE_XWAYLAND */

/*
 * 拉起 treeland-wallpaper-factory（外部壁纸渲染进程）。
 *
 * 背景：woodland 只实现壁纸协议族（manager/shell/notifier），不解码图片
 * 或视频——解码在 treeland-wallpaper-factory 里（图片用 Qt、视频用 mpv）。
 * treeland 在创建 session 时用 WallpaperLauncher 拉起它，woodland 单用户
 * 合成器在这里补同样的动作，只对 DDE 会话启用（其它轻量桌面不受影响）。
 *
 * 开关：$WOODLAND_DISABLE_WALLPAPER（off/0/false 等，见 util/env.h）。
 * 对齐 treeland 的 $TREELAND_DISABLE_WALLPAPER。
 */
static void start_wallpaper_factory(struct woodland_server *server)
{
    (void)server;
    if (!woodland_session_is_dde()) {
        return;
    }
    if (woodland_env_is_off(getenv("WOODLAND_DISABLE_WALLPAPER"))) {
        wlr_log(WLR_INFO, "wallpaper factory: disabled by WOODLAND_DISABLE_WALLPAPER");
        return;
    }

    /*
     * 与 shortcut client / wsd_spawn_command 的双 fork 不同，这里用单 fork：
     * 双 fork 会让孙进程脱离合成器的进程组/会话（合成器退出不带走它），
     * 但壁纸工厂恰恰相反——它必须跟着合成器一起死（对齐 treeland 的
     * WallpaperLauncher，QProcess 单 fork + setChildProcessModifier）。
     *
     * 单 fork 下 child 的父进程就是合成器，PR_SET_PDEATHSIG 直接绑定到
     * 合成器：合成器正常退出或崩溃（甚至 SIGKILL）时，内核都会给 factory
     * 发 SIGTERM，不留孤儿。没有中间层，也没有 prctl 之后父进程提前退出
     * 导致 PDEATHSIG 失效的竞态窗口。
     */
    pid_t pid = fork();
    if (pid < 0) {
        wlr_log_errno(WLR_ERROR, "failed to fork for wallpaper factory");
        return;
    }
    if (pid == 0) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        /* 竞态兑底：若合成器在 fork 之后、prctl 之前就被杀，prctl 不会
         * 补发 PDEATHSIG，这里发现父进程已变 1（init）就直接退。 */
        if (getppid() == 1) {
            _exit(0);
        }
        setenv("QT_QPA_PLATFORM", "wayland", 1);
        execlp("treeland-wallpaper-factory", "treeland-wallpaper-factory",
               (char *)NULL);
        _exit(127);
    }

    /* 单 fork 的子进程是 factory 本身，合成器不能阻塞等它退出（factory
     * 常驻到会话结束），也不装 SIGCHLD handler（与 shortcut client 一致，
     * 孤儿交给 init）。这里只记日志。 */
    wlr_log(WLR_INFO, "wallpaper factory: launched treeland-wallpaper-factory (pid %d)", pid);
}

bool woodland_server_start(struct woodland_server *server)
{
    const char *socket = NULL;

    /*
     * Wayland socket 的三条来源，按优先级：
     *   1. systemd socket activation：fd 已由 systemd bind+listen，socket 名
     *      由 socket unit 的 ListenStream 固定为 woodland.socket，对应
     *      WAYLAND_DISPLAY=woodland.socket（treeland 用 treeland.socket 的
     *      同一套做法，只是名字换成 woodland 自己的）。
     *      [仅 WOODLAND_HAVE_SYSTEMD]
     *   2. --socket 固定名（手动 / 调试用），名字落在 $XDG_RUNTIME_DIR 下。
     *   3. 都缺省时退回 wl_display_add_socket_auto（wayland-N 自动找空位）。
     */
#if WOODLAND_HAVE_SYSTEMD
    int n_fds = sd_listen_fds(0);
    if (n_fds < 0) {
        wlr_log(WLR_ERROR, "sd_listen_fds failed: %s", strerror(-n_fds));
        return false;
    }
    if (n_fds > 1) {
        wlr_log(WLR_ERROR, "expected at most one systemd socket, got %d", n_fds);
        return false;
    }
    if (n_fds == 1) {
        if (wl_display_add_socket_fd(server->display, SD_LISTEN_FDS_START) < 0) {
            wlr_log(WLR_ERROR, "failed to use systemd-activated wayland socket");
            return false;
        }
        socket = "woodland.socket";
        wlr_log(WLR_INFO, "using systemd-activated socket (WAYLAND_DISPLAY=%s)",
                socket);
    } else if (server->socket_name) {
#else /* !WOODLAND_HAVE_SYSTEMD：只剩 --socket 和自动分配两条来源 */
    if (server->socket_name) {
#endif /* WOODLAND_HAVE_SYSTEMD */
        if (wl_display_add_socket(server->display, server->socket_name) < 0) {
            wlr_log(WLR_ERROR, "failed to add wayland socket %s",
                    server->socket_name);
            return false;
        }
        socket = server->socket_name;
    } else {
        socket = wl_display_add_socket_auto(server->display);
        if (!socket) {
            wlr_log(WLR_ERROR, "failed to add wayland socket");
            return false;
        }
    }

    if (!wlr_backend_start(server->backend)) {
        wlr_log(WLR_ERROR, "failed to start backend");
        return false;
    }

    setenv("WAYLAND_DISPLAY", socket, true);

    /*
     * 通知 systemd 已就绪：Type=notify 的 service 依赖它判定启动完成，
     * 也用于 service 到达 active 态后（systemd 会给同一 socket 上的客户端
     * 排队 accept）。没有 NOTIFY_SOCKET（裸跑/冒烟）时是空操作。
     */
#if WOODLAND_HAVE_SYSTEMD
    sd_notify(0, "READY=1");
#endif

    if (server->debug_ctl && !woodland_seat_init_debug_keyboard(server)) {
        wlr_log(WLR_ERROR, "failed to init debug virtual keyboard");
    }

    /* 调试接口：路径按 wayland socket 名派生，并导出 WOODLAND_IPC。
     * 起不来只记日志——调试面挂了不该影响合成器本身。 */
    if (!woodland_ipc_init(server, socket)) {
        wlr_log(WLR_ERROR, "debug IPC unavailable, continuing without it");
    }

#if WOODLAND_HAVE_XWAYLAND
    /* X 客户端（以及 startup command 拉起的 X 程序）通过 DISPLAY 找 Xwayland */
    if (server->xwayland && server->xwayland->display_name) {
        setenv("DISPLAY", server->xwayland->display_name, true);
#if WOODLAND_HAVE_SYSTEMD
        /* 同步导进用户 systemd 环境：dde-shell、X11 应用等由 systemd 拉起的
         * 进程看不到合成器进程的内存环境，必须走 set-environment。 */
        export_user_environment("DISPLAY", server->xwayland->display_name);
#endif
        wlr_log(WLR_INFO, "DISPLAY=%s", server->xwayland->display_name);
    }
#endif
    if (server->startup_cmd) {
        pid_t pid = fork();
        if (pid < 0) {
            wlr_log(WLR_ERROR, "failed to fork for startup command");
            return false;
        } else if (pid == 0) {
            execl("/bin/sh", "/bin/sh", "-c", server->startup_cmd, (void *)NULL);
        }
    }

    /*
     * 放在最后：此时 socket / WAYLAND_DISPLAY / DISPLAY 都已就位，
     * 客户端一连上来就能看到完整的 global 列表。
     */
    start_shortcut_client(server);
    start_wallpaper_factory(server);

    return true;
}

void woodland_server_run(struct woodland_server *server)
{
    wl_display_run(server->display);
    wl_display_destroy_clients(server->display);
}

void woodland_server_finish(struct woodland_server *server)
{
    if (server->sigint_source) {
        wl_event_source_remove(server->sigint_source);
        server->sigint_source = NULL;
    }
    if (server->sigterm_source) {
        wl_event_source_remove(server->sigterm_source);
        server->sigterm_source = NULL;
    }
    if (server->sighup_source) {
        wl_event_source_remove(server->sighup_source);
        server->sighup_source = NULL;
    }
    if (server->config) {
        woodland_config_destroy(server->config);
        server->config = NULL;
    }
    if (server->request_set_shape.link.prev) {
        wl_list_remove(&server->request_set_shape.link);
    }
    if (server->new_output_broadcast.link.prev) {
        wl_list_remove(&server->new_output_broadcast.link);
    }
    woodland_touch_finish(server);
    woodland_cursor_finish_events(server);
#if WOODLAND_HAVE_XWAYLAND
    woodland_xwayland_finish(server);
#endif
    woodland_selfcheck_finish(server);
    woodland_ipc_finish(server);
    woodland_seat_finish_debug_keyboard(server);
    /* 协议层摘掉挂在 cursor/seat/output_layout 上的监听器，
     * 必须早于这些对象被销毁 */
    woodland_protocol_finish(server);
    woodland_capture_finish(server);
    woodland_shell_finish(server);
    woodland_ssd_finish();
    woodland_layer_finish(server);
    woodland_workspace_finish(server);
    /*
     * 专用容器在 scene 根被整棵销毁之前显式收尾（与初始化严格逆序：
     * privileged_overlay 先建的后销毁）。判空 + 置 NULL，幂等。
     */
    if (server->privileged_overlay_tree) {
        wlr_scene_node_destroy(&server->privileged_overlay_tree->node);
        server->privileged_overlay_tree = NULL;
    }
    if (server->snap_mask_tree) {
        wlr_scene_node_destroy(&server->snap_mask_tree->node);
        server->snap_mask_tree = NULL;
    }
    woodland_ime_finish(server);
    woodland_session_lock_finish(server);
    woodland_seat_finish(server);
    woodland_cursor_finish(server);
    woodland_magnifier_finish(server);
    woodland_output_finish(server);
    if (server->scene) {
        wlr_scene_node_destroy(&server->scene->tree.node);
        server->scene = NULL;
    }
    /* 还没跑的恢复 idle 必须先取消：server 正在拆，回调再碰它就是 UAF */
    if (server->renderer_recovery_idle) {
        wl_event_source_remove(server->renderer_recovery_idle);
        server->renderer_recovery_idle = NULL;
        server->renderer_recovery_pending = false;
    }
    if (server->renderer_lost.link.prev) {
        wl_list_remove(&server->renderer_lost.link);
        wl_list_init(&server->renderer_lost.link);
    }
    /* 先 renderer 后 allocator：renderer 的监听拆 swapchain 时
     * 还引用 allocator 的 buffer（与 reset 恢复同一顺序） */
    if (server->renderer) {
        wlr_renderer_destroy(server->renderer);
        server->renderer = NULL;
    }
    if (server->allocator) {
        wlr_allocator_destroy(server->allocator);
        server->allocator = NULL;
    }
    if (server->backend) {
        wlr_backend_destroy(server->backend);
        server->backend = NULL;
    }
    if (server->display) {
        wl_display_destroy(server->display);
        server->display = NULL;
    }
}
