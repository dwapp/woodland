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

    m->target = next;
    m->from = m->zoom;
    /* TODO(任务 4)：开启路径在此锚定视野并切换 zoom_output。 */
    m->enabled = m->target > 1.0 + MAGNIFIER_EPS;

    /* TODO(任务 3)：animate 为 true 时起 tween；本任务先立即跳变。 */
    m->zoom = m->target;
    m->animating = false;
}

void woodland_magnifier_close(struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m) {
        return;
    }
    m->target = 1.0;
    m->from = m->zoom;
    m->zoom = 1.0;
    m->animating = false;
    m->enabled = false;
    m->zoom_output = NULL;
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
