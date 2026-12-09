// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <time.h>

static void sleep_ms(long ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

#include "magnifier.h"
#include "woodland.h"

#include "harness.h"

#define MAGNIFIER_EPS 0.0005

static void test_state_machine(void)
{
    struct woodland_server server = {0};
    wl_list_init(&server.outputs);
    woodland_magnifier_init(&server);

    /* 初始态：未开启，zoom == 1.0 */
    assert(!woodland_magnifier_active(&server));
    assert(fabs(woodland_magnifier_current_zoom(&server) - 1.0) < MAGNIFIER_EPS);

    /* 步进/动画开关可配置，越界夹到下限 */
    woodland_magnifier_apply_config(&server, 400, false);
    assert(woodland_magnifier_step(&server) == 400);
    assert(!woodland_magnifier_animate(&server));
    woodland_magnifier_apply_config(&server, 10, true);
    assert(woodland_magnifier_step(&server) == WOODLAND_MAGNIFIER_STEP_MIN);
    assert(woodland_magnifier_animate(&server));

    /* animate=false 时立即跳变；step 夹回下限后 +1 步 = 1.25 */
    woodland_magnifier_apply_config(&server, 100, false);
    woodland_magnifier_zoom(&server, +1);
    assert(fabs(woodland_magnifier_current_zoom(&server) - 2.0) < MAGNIFIER_EPS);
    assert(woodland_magnifier_active(&server));

    /* 连续放大到上限后 clamp */
    double zoom;
    do {
        woodland_magnifier_zoom(&server, +1);
        zoom = woodland_magnifier_current_zoom(&server);
    } while (zoom < WOODLAND_MAGNIFIER_ZOOM_MAX - MAGNIFIER_EPS);
    assert(fabs(woodland_magnifier_current_zoom(&server) - WOODLAND_MAGNIFIER_ZOOM_MAX) <
           MAGNIFIER_EPS);

    /* 缩回 1.0 即关闭 */
    woodland_magnifier_apply_config(&server, 100, false);
    int guard = 0;
    while (woodland_magnifier_active(&server) && guard++ < 64) {
        woodland_magnifier_zoom(&server, -1);
    }
    assert(!woodland_magnifier_active(&server));
    assert(fabs(woodland_magnifier_current_zoom(&server) - 1.0) < MAGNIFIER_EPS);

    /* 关闭后 close 幂等 */
    woodland_magnifier_close(&server);
    assert(!woodland_magnifier_active(&server));
    assert(fabs(woodland_magnifier_current_zoom(&server) - 1.0) < MAGNIFIER_EPS);

    woodland_magnifier_finish(&server);
}

static void test_tween_no_immediate_jump(void)
{
    struct woodland_server server = {0};
    wl_list_init(&server.outputs);
    woodland_magnifier_init(&server);

    /* 默认 animate=true：zoom 不立即跳变，只更新 target 并标记开启。
     * 真正的推进由 frame 事件驱动（任务 4 接入），这里验证状态机语义。 */
    woodland_magnifier_zoom(&server, +1);
    assert(woodland_magnifier_active(&server));
    assert(fabs(woodland_magnifier_target_zoom(&server) - 2.0) < MAGNIFIER_EPS);
    assert(fabs(woodland_magnifier_current_zoom(&server) - 1.0) < MAGNIFIER_EPS);

    woodland_magnifier_close(&server);
    assert(fabs(woodland_magnifier_target_zoom(&server) - 1.0) < MAGNIFIER_EPS);
    assert(woodland_magnifier_active(&server)); /* 动画还没走完，仍算开启 */

    woodland_magnifier_finish(&server);
}

static void test_tween_converges_on_tick(void)
{
    struct woodland_server server = {0};
    wl_list_init(&server.outputs);
    woodland_magnifier_init(&server);

    woodland_magnifier_zoom(&server, +1); /* animate=true，目标 2.0 */
    assert(woodland_magnifier_tick(&server)); /* 动画进行中返回 true */
    assert(fabs(woodland_magnifier_current_zoom(&server) - 1.0) < MAGNIFIER_EPS);

    sleep_ms(120); /* 超过 100ms 动画时长 */
    assert(!woodland_magnifier_tick(&server)); /* 完成帧：收尾并结束动画 */
    assert(fabs(woodland_magnifier_current_zoom(&server) - 2.0) < MAGNIFIER_EPS);
    assert(woodland_magnifier_active(&server));

    /* 关闭动画也能在 tick 推进下收敛到 1.0 并关闭 */
    woodland_magnifier_close(&server);
    sleep_ms(120);
    assert(!woodland_magnifier_tick(&server));
    assert(!woodland_magnifier_active(&server));
    assert(fabs(woodland_magnifier_current_zoom(&server) - 1.0) < MAGNIFIER_EPS);

    woodland_magnifier_finish(&server);
}

/* 真输出路径：放大后 scene_output 位置 = 视野左上角，render_scale = base × zoom（wlr_output->scale 不变）。 */
static void test_real_output_viewport(void)
{
    struct woodland_server server = {0};
    struct wlr_output *wlr_out = test_server_init(&server, 1280, 720);
    assert(wlr_out);
    woodland_magnifier_init(&server);
    woodland_magnifier_apply_config(&server, 100, false);

    struct woodland_output *out =
        wl_container_of(server.outputs.next, out, link);
    float base_scale = wlr_out->scale;
    struct wlr_box base_box;
    wlr_output_layout_get_box(server.output_layout, wlr_out, &base_box);

    /* 光标拉到输出中心 */
    double cx = base_box.x + base_box.width / 2.0;
    double cy = base_box.y + base_box.height / 2.0;
    wlr_cursor_warp(server.cursor, NULL, cx, cy);

    woodland_magnifier_zoom(&server, +1); /* animate=false：立即 2.0 */
    assert(woodland_magnifier_active(&server));
    assert(fabs(woodland_magnifier_current_zoom(&server) - 2.0) < MAGNIFIER_EPS);

    /* scene_output 位置 = 视野左上角（cursor - view/2），量级在输出中心左上 */
    assert(out->scene_output->x <= base_box.x + (int)(base_box.width / 2));
    assert(out->scene_output->y <= base_box.y + (int)(base_box.height / 2));
    /* 缩放只在渲染期生效：wlr_output->scale 与布局 box 不变，render_scale = base × 2 */
    assert(fabsf(wlr_out->scale - base_scale) < 0.01f);
    struct wlr_box zoom_box;
    wlr_output_layout_get_box(server.output_layout, wlr_out, &zoom_box);
    assert(zoom_box.width == base_box.width && zoom_box.height == base_box.height);
    float rs = 0.0f;
    assert(woodland_magnifier_render_scale(&server, out, &rs));
    assert(fabsf(rs - base_scale * 2.0f) < 0.01f);

    /* 缩回 1.0：位置回 base_box、缩放回 base */
    woodland_magnifier_zoom(&server, -1);
    assert(!woodland_magnifier_active(&server));
    assert(fabs(woodland_magnifier_current_zoom(&server) - 1.0) < MAGNIFIER_EPS);
    assert(out->scene_output->x == base_box.x);
    assert(out->scene_output->y == base_box.y);
    assert(fabsf(wlr_out->scale - base_scale) < 0.01f);
    assert(!woodland_magnifier_render_scale(&server, out, &rs));

    woodland_magnifier_finish(&server);
    test_server_finish(&server);
}

int main(void)
{
    test_state_machine();
    test_tween_no_immediate_jump();
    test_tween_converges_on_tick();
    test_real_output_viewport();
    printf("test_magnifier: all assertions passed\n");
    return 0;
}
