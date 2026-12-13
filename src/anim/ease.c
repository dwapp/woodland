// SPDX-License-Identifier: GPL-2.0-only
#define _POSIX_C_SOURCE 200809L
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "anim.h"

int64_t woodland_anim_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

double woodland_anim_clamp(double v, double lo, double hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

double woodland_anim_ease_out_cubic(double t)
{
    t = woodland_anim_clamp(t, 0.0, 1.0);
    return 1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t);
}

static double ease_in_out_cubic(double t)
{
    t = woodland_anim_clamp(t, 0.0, 1.0);
    if (t < 0.5) {
        return 4.0 * t * t * t;
    }
    double u = -2.0 * t + 2.0;
    return 1.0 - u * u * u / 2.0;
}

/* 一维 bezier：P0=0, P1=a, P2=b, P3=1 */
static double bezier_at(double a, double b, double s)
{
    double u = 1.0 - s;
    return 3.0 * u * u * s * a + 3.0 * u * s * s * b + s * s * s;
}

/* 固定 24 次二分反解 x(s)=t（x1/x2 夹在 [0,1]，x(s) 单调），再取 y(s)。 */
static double cubic_bezier(const struct woodland_anim_curve *c, double t)
{
    t = woodland_anim_clamp(t, 0.0, 1.0);
    double lo = 0.0, hi = 1.0, s = t;
    for (int i = 0; i < 24; i++) {
        s = (lo + hi) * 0.5;
        if (bezier_at(c->x1, c->x2, s) < t) {
            lo = s;
        } else {
            hi = s;
        }
    }
    return bezier_at(c->y1, c->y2, s);
}

double woodland_anim_ease(const struct woodland_anim_curve *curve, double t)
{
    t = woodland_anim_clamp(t, 0.0, 1.0);
    if (t <= 0.0) {
        return 0.0;
    }
    if (t >= 1.0) {
        return 1.0;
    }
    if (!curve) {
        return woodland_anim_ease_out_cubic(t);
    }
    switch (curve->kind) {
    case WOODLAND_ANIM_LINEAR:
        return t;
    case WOODLAND_ANIM_EASE_IN_OUT_CUBIC:
        return ease_in_out_cubic(t);
    case WOODLAND_ANIM_CUBIC_BEZIER:
        return cubic_bezier(curve, t);
    case WOODLAND_ANIM_EASE_OUT_CUBIC:
    default:
        return woodland_anim_ease_out_cubic(t);
    }
}

bool woodland_anim_curve_parse(const char *text, struct woodland_anim_curve *out)
{
    if (!text || !out) {
        return false;
    }
    struct woodland_anim_curve c = {0};
    if (strcmp(text, "ease-out-cubic") == 0) {
        c.kind = WOODLAND_ANIM_EASE_OUT_CUBIC;
    } else if (strcmp(text, "ease-in-out-cubic") == 0) {
        c.kind = WOODLAND_ANIM_EASE_IN_OUT_CUBIC;
    } else if (strcmp(text, "linear") == 0) {
        c.kind = WOODLAND_ANIM_LINEAR;
    } else {
        double a, b, d, e;
        int n = 0;
        if (sscanf(text, " cubic-bezier ( %lf , %lf , %lf , %lf ) %n", &a, &b, &d, &e, &n) != 4 ||
            text[n] != '\0' || !isfinite(a) || !isfinite(b) || !isfinite(d) || !isfinite(e)) {
            return false;
        }
        c.kind = WOODLAND_ANIM_CUBIC_BEZIER;
        c.x1 = woodland_anim_clamp(a, 0.0, 1.0);
        c.y1 = woodland_anim_clamp(b, -2.0, 2.0);
        c.x2 = woodland_anim_clamp(d, 0.0, 1.0);
        c.y2 = woodland_anim_clamp(e, -2.0, 2.0);
    }
    *out = c;
    return true;
}
