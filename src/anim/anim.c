// SPDX-License-Identifier: GPL-2.0-only
#include <stdint.h>

#include "anim.h"

void woodland_anim_tween_init(struct woodland_anim_tween *tw, double value)
{
    if (!tw) {
        return;
    }
    tw->from = value;
    tw->target = value;
    tw->current = value;
    tw->started_ms = 0;
    tw->duration_ms = 0;
    tw->running = false;
}

void woodland_anim_tween_begin(struct woodland_anim_tween *tw, double target,
                               uint32_t duration_ms, int64_t now_ms)
{
    if (!tw) {
        return;
    }
    /* 从当前渲染值起步：重复 begin / 中途反转都不会跳变 */
    tw->from = tw->current;
    tw->target = target;
    tw->started_ms = now_ms;
    tw->duration_ms = duration_ms;
    if (duration_ms == 0 || tw->from == target) {
        tw->current = target;
        tw->running = false;
        return;
    }
    tw->running = true;
}

bool woodland_anim_tween_tick(struct woodland_anim_tween *tw,
                              const struct woodland_anim_curve *curve, int64_t now_ms)
{
    if (!tw || !tw->running) {
        return false;
    }
    double elapsed = (double)(now_ms - tw->started_ms) / (double)tw->duration_ms;
    if (elapsed >= 1.0) {
        tw->current = tw->target;
        tw->running = false;
        return false;
    }
    double p = woodland_anim_ease(curve, elapsed);
    tw->current = tw->from + (tw->target - tw->from) * p;
    return true;
}
