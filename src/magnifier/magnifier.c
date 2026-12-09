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
#include "output.h"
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
    bool sw_cursor_locked; /* 已对 zoom_output 加过软件光标锁 */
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
 * 不做任何场景或输出操作——那些由 magnifier_apply 负责。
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
        }
    }
    return true;
}

/* 光标所在输出；找不到时取第一个启用输出，都没有返回 NULL。 */
static struct woodland_output *magnifier_cursor_output(struct woodland_server *server)
{
    if (!server || !server->outputs.next) {
        return NULL;
    }
    struct woodland_output *fallback = NULL;
    struct woodland_output *output;
    wl_list_for_each(output, &server->outputs, link)
    {
        if (!output->wlr_output || !output->wlr_output->enabled || !output->scene_output ||
            output->destroying) {
            continue;
        }
        if (!fallback) {
            fallback = output;
        }
        if (server->output_layout && server->cursor) {
            struct wlr_output *at =
                wlr_output_layout_output_at(server->output_layout, server->cursor->x,
                                            server->cursor->y);
            if (at == output->wlr_output) {
                return output;
            }
        }
    }
    return fallback;
}

static struct wlr_box output_box(struct woodland_server *server, struct woodland_output *output)
{
    struct wlr_box box = {0};
    if (server->output_layout) {
        wlr_output_layout_get_box(server->output_layout, output->wlr_output, &box);
    }
    return box;
}

/*
 * 移动输出上的硬件光标。放大时这些坐标是"光标指示点被看到的位置"。
 * 失焦输出（链表里没有 output cursor）立即锁软件光标，避免放大后
 * 硬件光标消失。
 */
static void move_output_cursors(struct woodland_magnifier *m, struct woodland_output *output,
                                double x, double y)
{
    if (!output || !output->wlr_output) {
        return;
    }
    struct wlr_output_cursor *c;
    wl_list_for_each(c, &output->wlr_output->cursors, link)
    {
        wlr_output_cursor_move(c, x, y);
    }
    /* 只锁一次：lock 是计数的，每帧重复 lock 会让关闭时解不干净 */
    if (!m->sw_cursor_locked && wl_list_empty(&output->wlr_output->cursors)) {
        wlr_output_lock_software_cursors(output->wlr_output, true);
        m->sw_cursor_locked = true;
    }
}

/*
 * 同步视野/缩放/光标到场景。每帧（或每次 zoom 目标变化）调用。
 *
 * 只有光标所在输出被放大：它的 scene_output 位置设为视野左上角
 * （布局坐标），缩放只在渲染期生效（woodland_magnifier_render_scale），不改 wlr_output->scale；其余输出恢复普通位置。
 */
static void magnifier_apply(struct woodland_magnifier *m)
{
    struct woodland_server *server = m->server;
    if (!server || !server->outputs.next) {
        return;
    }

    struct woodland_output *out = magnifier_cursor_output(server);
    bool zoomed = m->zoom > 1.0 + MAGNIFIER_EPS;

    /* 不再放大旧输出（关闭，或切到别的输出）：恢复它的缩放与 scene 位置。 */
    if (m->zoom_output && (!zoomed || m->zoom_output != out)) {
        struct wlr_box box = output_box(server, m->zoom_output);
        wlr_scene_output_set_position(m->zoom_output->scene_output, box.x, box.y);
        wlr_damage_ring_add_whole(&m->zoom_output->scene_output->damage_ring);
        move_output_cursors(m, m->zoom_output, server->cursor->x - box.x,
                            server->cursor->y - box.y);
        if (m->sw_cursor_locked) {
            wlr_output_lock_software_cursors(m->zoom_output->wlr_output, false);
            m->sw_cursor_locked = false;
        }
        m->zoom_output = NULL;
    }

    if (!zoomed) {
        return;
    }
    if (!out) {
        return;
    }

    if (out != m->zoom_output) {
        /* 光标切到了别的输出：视野锚到光标，记下这个输出的普通缩放。 */
        m->zoom_output = out;
        struct wlr_box box = output_box(server, out);
        m->view_x = box.x + (server->cursor->x - box.x) / m->zoom;
        m->view_y = box.y + (server->cursor->y - box.y) / m->zoom;
        m->anchor_x = server->cursor->x - box.x;
        m->anchor_y = server->cursor->y - box.y;
    }

    /* 当前输出：把视野以光标为中心夹取，光标指示点保持“不动”。 */
    struct wlr_box box = output_box(server, out);
    double w = box.width / m->zoom;
    double h = box.height / m->zoom;
    m->view_x = clampd(m->view_x, server->cursor->x - w, server->cursor->x);
    m->view_y = clampd(m->view_y, server->cursor->y - h, server->cursor->y);
    m->view_x = clampd(m->view_x, box.x, box.x + box.width - w);
    m->view_y = clampd(m->view_y, box.y, box.y + box.height - h);

    wlr_scene_output_set_position(out->scene_output, (int)round(m->view_x),
                                  (int)round(m->view_y));
    wlr_damage_ring_add_whole(&out->scene_output->damage_ring);
    move_output_cursors(m, out, (server->cursor->x - m->view_x) * m->zoom,
                        (server->cursor->y - m->view_y) * m->zoom);
    wlr_output_schedule_frame(out->wlr_output);

    /* 动画期间光标下锚点保持静止（与 vela 一致）。 */
    if (m->animating) {
        m->anchor_x = (server->cursor->x - m->view_x) * m->zoom;
        m->anchor_y = (server->cursor->y - m->view_y) * m->zoom;
    }
}

bool woodland_magnifier_render_scale(const struct woodland_server *server,
                                     const struct woodland_output *output, float *scale)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m || !output || !output->wlr_output || output != m->zoom_output ||
        m->zoom <= 1.0 + MAGNIFIER_EPS) {
        return false;
    }
    *scale = output->wlr_output->scale * (float)m->zoom;
    return true;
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
        m->sw_cursor_locked = false; /* 输出已销毁，锁随之消失 */
        woodland_trace_add("magnifier", 0, "output destroyed");
    }
}

/* 起/收尾一次目标变更：animate 时起 tween，否则立即落点。 */
static void magnifier_start_transition(struct woodland_magnifier *m)
{
    m->from = m->zoom;
    if (m->animate) {
        m->started_ms = now_mono_ms();
        m->animating = true;
        magnifier_apply(m);
        if (m->zoom_output) {
            wlr_output_schedule_frame(m->zoom_output->wlr_output);
        }
    } else {
        m->zoom = m->target;
        m->animating = false;
        if (m->zoom <= 1.0 + MAGNIFIER_EPS) {
            m->zoom = 1.0;
            m->enabled = false;
        }
        magnifier_apply(m);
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

    if (!m->enabled && next > 1.0 + MAGNIFIER_EPS) {
        /* 开启：锚定视野到光标所在输出。 */
        struct woodland_output *out = magnifier_cursor_output(server);
        if (out) {
            m->zoom_output = out;
                struct wlr_box box = output_box(server, out);
            m->view_x = box.x;
            m->view_y = box.y;
            m->anchor_x = server->cursor->x - box.x;
            m->anchor_y = server->cursor->y - box.y;
        }
        m->enabled = true;
    }
    m->target = next;
    woodland_trace_add("magnifier", 0, "zoom dir=%d zoom=%.2f target=%.2f",
                       direction, m->zoom, m->target);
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
    woodland_trace_add("magnifier", 0, "close zoom=%.2f target=1.0",
                       m->zoom);
    magnifier_start_transition(m);
    if (!m->animating) {
        m->zoom = 1.0;
        m->enabled = false;
        m->zoom_output = NULL;
    }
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

bool woodland_magnifier_tick_output(struct woodland_server *server,
                                    const struct woodland_output *output)
{
    struct woodland_magnifier *m = magnifier(server);
    /* 多输出只让放大输出的 frame 推进 tween，避免一个时刻被推进 N 次 */
    if (!m || (m->zoom_output && m->zoom_output != output)) {
        return false;
    }
    return woodland_magnifier_tick(server);
}

bool woodland_magnifier_tick(struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m || !m->animating) {
        return false;
    }
    magnifier_advance(m);
    magnifier_apply(m);
    if (!m->animating) {
        /* 动画收尾：目标 <= 1.0 时关闭。 */
        if (m->zoom <= 1.0 + MAGNIFIER_EPS) {
            m->zoom = 1.0;
            m->enabled = false;
            m->zoom_output = NULL;
        }
    }
    return m->animating;
}

void woodland_magnifier_schedule(struct woodland_server *server)
{
    struct woodland_magnifier *m = magnifier(server);
    if (!m) {
        return;
    }
    magnifier_apply(m);
    if (m->animating && m->zoom_output) {
        wlr_output_schedule_frame(m->zoom_output->wlr_output);
    }
}
