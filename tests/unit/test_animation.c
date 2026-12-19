// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "anim.h"
#include "woodland_config.h"

#define EPS 1e-6

static void test_ease_endpoints(void)
{
    struct woodland_anim_curve curves[4] = {
        {.kind = WOODLAND_ANIM_EASE_OUT_CUBIC},
        {.kind = WOODLAND_ANIM_EASE_IN_OUT_CUBIC},
        {.kind = WOODLAND_ANIM_LINEAR},
        {.kind = WOODLAND_ANIM_CUBIC_BEZIER, .x1 = 0.25, .y1 = 0.1, .x2 = 0.25, .y2 = 1.0},
    };
    for (int i = 0; i < 4; i++) {
        assert(fabs(woodland_anim_ease(&curves[i], 0.0)) < EPS);
        assert(fabs(woodland_anim_ease(&curves[i], 1.0) - 1.0) < EPS);
        /* 越界先夹取 */
        assert(fabs(woodland_anim_ease(&curves[i], -1.0)) < EPS);
        assert(fabs(woodland_anim_ease(&curves[i], 2.0) - 1.0) < EPS);
        /* 单调不减 */
        double prev = 0.0;
        for (int k = 1; k <= 100; k++) {
            double v = woodland_anim_ease(&curves[i], k / 100.0);
            assert(v + EPS >= prev);
            prev = v;
        }
    }
    struct woodland_anim_curve lin = {.kind = WOODLAND_ANIM_LINEAR};
    assert(fabs(woodland_anim_ease(&lin, 0.5) - 0.5) < EPS);
    /* ease-out-cubic(0.5) = 0.875 */
    assert(fabs(woodland_anim_ease_out_cubic(0.5) - 0.875) < EPS);
    /* NULL 曲线退回 ease-out-cubic */
    assert(fabs(woodland_anim_ease(NULL, 0.5) - 0.875) < EPS);
}

static void test_curve_parse(void)
{
    struct woodland_anim_curve c = {.kind = WOODLAND_ANIM_LINEAR};
    assert(woodland_anim_curve_parse("ease-out-cubic", &c));
    assert(c.kind == WOODLAND_ANIM_EASE_OUT_CUBIC);
    assert(woodland_anim_curve_parse("ease-in-out-cubic", &c));
    assert(c.kind == WOODLAND_ANIM_EASE_IN_OUT_CUBIC);
    assert(woodland_anim_curve_parse("linear", &c));
    assert(c.kind == WOODLAND_ANIM_LINEAR);
    assert(woodland_anim_curve_parse("cubic-bezier(0.25, 0.1, 0.25, 1)", &c));
    assert(c.kind == WOODLAND_ANIM_CUBIC_BEZIER);
    assert(fabs(c.x1 - 0.25) < EPS && fabs(c.y2 - 1.0) < EPS);
    /* x 控制点夹到 [0,1] */
    assert(woodland_anim_curve_parse("cubic-bezier(-1, 0, 5, 1)", &c));
    assert(c.x1 == 0.0 && c.x2 == 1.0);

    /* 非法输入不改 *out */
    struct woodland_anim_curve keep = {.kind = WOODLAND_ANIM_LINEAR};
    c = keep;
    assert(!woodland_anim_curve_parse("bounce", &c));
    assert(!woodland_anim_curve_parse("cubic-bezier(1,2,3)", &c));
    assert(!woodland_anim_curve_parse("cubic-bezier(1,2,3,4) junk", &c));
    assert(!woodland_anim_curve_parse(NULL, &c));
    assert(c.kind == WOODLAND_ANIM_LINEAR);
}

static void test_tween_basic(void)
{
    struct woodland_anim_curve lin = {.kind = WOODLAND_ANIM_LINEAR};
    struct woodland_anim_tween tw;
    woodland_anim_tween_init(&tw, 0.0);
    assert(!tw.running && tw.current == 0.0);

    woodland_anim_tween_begin(&tw, 100.0, 200, 1000);
    assert(tw.running && tw.current == 0.0);

    assert(woodland_anim_tween_tick(&tw, &lin, 1100));
    assert(fabs(tw.current - 50.0) < EPS);

    /* 掉帧：直接跳到超时，落到 target 且停止 */
    assert(!woodland_anim_tween_tick(&tw, &lin, 5000));
    assert(tw.current == 100.0 && !tw.running);
    /* 停止后 tick 无副作用 */
    assert(!woodland_anim_tween_tick(&tw, &lin, 6000));
    assert(tw.current == 100.0);
}

static void test_tween_instant(void)
{
    struct woodland_anim_tween tw;
    woodland_anim_tween_init(&tw, 5.0);
    /* duration 0 = 瞬间完成（对应 enabled=false / duration_ms=0 的回退语义） */
    woodland_anim_tween_begin(&tw, 9.0, 0, 0);
    assert(!tw.running && tw.current == 9.0);
    /* from == target 不起动画 */
    woodland_anim_tween_begin(&tw, 9.0, 100, 0);
    assert(!tw.running && tw.current == 9.0);
}

static void test_tween_reverse_no_jump(void)
{
    struct woodland_anim_curve lin = {.kind = WOODLAND_ANIM_LINEAR};
    struct woodland_anim_tween tw;
    woodland_anim_tween_init(&tw, 0.0);
    woodland_anim_tween_begin(&tw, 100.0, 100, 0);
    assert(woodland_anim_tween_tick(&tw, &lin, 40));
    double mid = tw.current;
    assert(fabs(mid - 40.0) < EPS);

    /* 中途反转（如最大化途中立刻还原）：from 取当前值，不跳变 */
    woodland_anim_tween_begin(&tw, 0.0, 100, 40);
    assert(tw.from == mid && tw.current == mid && tw.target == 0.0);
    assert(woodland_anim_tween_tick(&tw, &lin, 90));
    assert(fabs(tw.current - 20.0) < EPS);
    assert(!woodland_anim_tween_tick(&tw, &lin, 200));
    assert(tw.current == 0.0);
}

/* 缓动本身允许过冲（y 控制点可超出 [0,1]），所以写进场景前必须 clamp——
 * wlr_scene_buffer_set_opacity 断言 [0,1]（review #141）。这里只证明"会过冲"这个前提；
 * clamp 本身在 src/shell/view_anim.c，依赖场景，由 CI 的 ASan/断言构建间接覆盖。 */
static void test_overshoot_curve(void)
{
    struct woodland_anim_curve c;
    assert(woodland_anim_curve_parse("cubic-bezier(0.34, 1.56, 0.64, 1)", &c));
    double peak = 0.0;
    for (int k = 1; k < 100; k++) {
        double v = woodland_anim_ease(&c, k / 100.0);
        if (v > peak) {
            peak = v;
        }
    }
    assert(peak > 1.0);
    /* 端点仍精确 */
    assert(woodland_anim_ease(&c, 0.0) == 0.0 && woodland_anim_ease(&c, 1.0) == 1.0);
    /* 夹取辅助函数把过冲压回 [0,1] */
    assert(woodland_anim_clamp(peak, 0.0, 1.0) == 1.0);
}

static void test_config_defaults(void)
{
    struct woodland_config cfg;
    woodland_config_default_init(&cfg);
    assert(cfg.animation.enabled);
    assert(cfg.animation.duration_ms == 160);
    assert(cfg.animation.curve.kind == WOODLAND_ANIM_EASE_OUT_CUBIC);
    assert(cfg.animation.open.enabled && cfg.animation.open.duration_ms == 120);
    assert(cfg.animation.close.enabled && cfg.animation.close.duration_ms == 140);
    assert(cfg.animation.minimize.enabled && cfg.animation.minimize.duration_ms == 140);
    assert(cfg.animation.geometry.enabled && cfg.animation.geometry.duration_ms == 180);
    assert(cfg.animation.geometry_resize.enabled &&
           cfg.animation.geometry_resize.duration_ms == 180);
    assert(cfg.animation.geometry_resize_curve.kind == cfg.animation.geometry_curve.kind);
    /* P3 默认关 */
    assert(!cfg.animation.workspace.enabled);

    /* [animation.geometry] 单独配置时 resize 自动继承；显式子表可独立覆盖 */
    const char *inherit_toml = "[animation.geometry]\nenabled = true\nduration_ms = 240\ncurve = \"linear\"\n";
    struct woodland_config *inherited =
        woodland_config_parse_string(inherit_toml, strlen(inherit_toml), "test.toml");
    assert(inherited);
    assert(inherited->animation.geometry.duration_ms == 240);
    assert(inherited->animation.geometry_resize.enabled);
    assert(inherited->animation.geometry_resize.duration_ms == 240);
    assert(inherited->animation.geometry_resize_curve.kind == WOODLAND_ANIM_LINEAR);
    woodland_config_destroy(inherited);

    const char *override_toml =
        "[animation.geometry]\nenabled = true\nduration_ms = 240\n"
        "[animation.geometry_resize]\nenabled = false\nduration_ms = 90\ncurve = \"ease-in-out-cubic\"\n";
    struct woodland_config *overridden =
        woodland_config_parse_string(override_toml, strlen(override_toml), "test.toml");
    assert(overridden);
    assert(overridden->animation.geometry.enabled &&
           overridden->animation.geometry.duration_ms == 240);
    assert(!overridden->animation.geometry_resize.enabled &&
           overridden->animation.geometry_resize.duration_ms == 90);
    assert(overridden->animation.geometry_resize_curve.kind == WOODLAND_ANIM_EASE_IN_OUT_CUBIC);
    woodland_config_destroy(overridden);
}

int main(void)
{
    test_ease_endpoints();
    test_curve_parse();
    test_tween_basic();
    test_tween_instant();
    test_tween_reverse_no_jump();
    test_overshoot_curve();
    test_config_defaults();
    printf("animation: ok\n");
    return 0;
}
