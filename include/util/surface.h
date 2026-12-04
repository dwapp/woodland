// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_UTIL_SURFACE_H
#define WOODLAND_UTIL_SURFACE_H

/*
 * surface 父链回溯。放在 util 而不是 protocol.h：图层命中、特效模糊与
 * 光标表面判定都要用它，但这些模块不该为了一个纯 surface 查询把整个协议
 * 头拖进来。
 */

struct wlr_surface;

/**
 * 若 surface 持有 treeland_remote_subsurface_v1 角色，返回其父 wlr_surface；
 * 否则返回 NULL。对任意 surface 安全调用。
 */
struct wlr_surface *woodland_remote_subsurface_parent(struct wlr_surface *surface);

/**
 * 沿着原生 wl_subsurface 与 treeland_remote_subsurface_v1 父链一路回溯到最顶层
 * 根 wlr_surface（带环保护）。surface 为 NULL 时返回 NULL。
 */
struct wlr_surface *woodland_surface_get_root_surface(struct wlr_surface *surface);

#endif /* WOODLAND_UTIL_SURFACE_H */