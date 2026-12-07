// SPDX-License-Identifier: GPL-2.0-only
#include "config.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/util/log.h>

#include "magnifier.h"
#include "scene.h"
#include "trace.h"
#include "util/log.h"
#include "woodland.h"

#define MAGNIFIER_ANIM_MS 100.0
#define MAGNIFIER_EPS 0.0005

struct woodland_magnifier {
    struct woodland_server *server;
    bool enabled;
    int step;
    bool animate;
    double zoom;
    double target;
    double from;
    int64_t started_ms;
    bool animating;
    struct woodland_output *zoom_output;
    double view_x;
    double view_y;
    double anchor_x;
    double anchor_y;
};

static struct woodland_magnifier g_magnifier;

static struct woodland_magnifier *magnifier(const struct woodland_server *server)
{
    if (!server) {
        return NULL;
    }
    return &g_magnifier;
}

static double clampd(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static int64_t now_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static double ease_out_cubic(double t)
{
    t = clampd(t, 0.0, 1.0);
    return 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
}

/*
 * 推进一次 tween；动画中返回 true。只改 zoom/animating/enabled 状态，
 * 不做任何场景或输出操作——那些由任务 4 的 magnifier_apply 负责。
 */
static bool magnifier_advance(struct woodland_magnifier *m)
{
    if (!m->animating) {
        return false;
    }
    double elapsed = (now_mono_ms() - m->started_ms) / MAGNIFIER_ANIM_MS;
    double t = clampd(elapsed, 0.0, 1.0);
    double p = ease_out_cubic(t);
    m->zoom = m->from + (m->target - m->from) * p;
    if (elapsed >= 1.0) {
        m->zoom = m->target;
        m->animating = false;
        if (m->zoom <= 1.0 + MAGNIFIER_EPS) {
            m->zoom = 1.0;
            m->enabled = false;
            m->zoom_output = NULL;
        }
    }
    return true;
}

/* 起/收尾一次目标变更：animate 时起 tween，否则立即落点。 */
static void magnifier_start_transition(struct woodland_magnifier *m)
{
    m->from = m->zoom;
    if (m->animate) {
        m->started_ms = now_mono_ms();
        m->animating = true;
    } else {
        m->zoom = m->target;
        m->animating = false;
        if (m->zoom <= 1.0 + MAGNIFIER_EPS) {
            m->zoom = 1.0;
            m->enabled = false;
            m->zoom_output = NULL;
        }
    }
}

void woodland_magnifier_init(struct woodland_server *server)
{
    memset(&g_magnifier, 0, sizeof(g_magnifier));
    g_magnifier.server = server;
    g_magnifier.step = WOODLAND_MAGNIFIER_STEP_DEFAULT;
    g_magnifier.animate = true;
    g_magnifier.zoom = 1.0;
    g_magnifier.target = 1.0;
}

void woodland_magnifier_finish(struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m) {
        return;
    }
    if (m->zoom_output) {
        woodland_magnifier_output_destroyed(server, m->zoom_output);
    }
    memset(&g_magnifier, 0, sizeof(g_magnifier));
    g_magnifier.server = NULL;
}

void woodland_magnifier_apply_config(struct woodland_server *server, int step,
                                     bool animate)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m) {
        return;
    }
    m->step = (int)clampd(step, WOODLAND_MAGNIFIER_STEP_MIN,
                          WOODLAND_MAGNIFIER_STEP_MAX);
    m->animate = animate;
}

void woodland_magnifier_output_destroyed(struct woodland_server *server,
                                         struct woodland_output *output)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m) {
        return;
    }
    if (m->zoom_output == output) {
        m->zoom_output = NULL;
        woodland_trace_add("magnifier", 0, "output destroyed");
    }
}

void woodland_magnifier_zoom(struct woodland_server *server, int direction)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m) {
        return;
    }

    double step = m->step / 100.0;
    double next =
        clampd(m->target + direction * step, 1.0, WOODLAND_MAGNIFIER_ZOOM_MAX);
    if (fabs(next - m->target) < MAGNIFIER_EPS) {
        return;
    }

    /* TODO(任务 4)：开启路径在此锚定视野并切换 zoom_output。 */
    m->enabled = next > 1.0 + MAGNIFIER_EPS;
    m->target = next;
    magnifier_start_transition(m);
}

void woodland_magnifier_close(struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m) {
        return;
    }
    if (m->target <= 1.0 + MAGNIFIER_EPS && !m->animating && !m->enabled) {
        return;
    }
    m->target = 1.0;
    magnifier_start_transition(m);
}

bool woodland_magnifier_active(const struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    return m && m->enabled;
}

double woodland_magnifier_current_zoom(const struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    return m ? m->zoom : 1.0;
}

double woodland_magnifier_target_zoom(const struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    return m ? m->target : 1.0;
}

int woodland_magnifier_step(const struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    return m ? m->step : WOODLAND_MAGNIFIER_STEP_DEFAULT;
}

bool woodland_magnifier_animate(const struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    return m ? m->animate : true;
}

bool woodland_magnifier_tick(struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m) {
        return false;
    }
    if (!m->animating) {
        return false;
    }
    magnifier_advance(m);
    return m->animating;
}
