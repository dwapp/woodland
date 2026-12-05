// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_UTIL_SURFACE_H
#define WOODLAND_UTIL_SURFACE_H

/*
 * surface 父链回溯与 remote subsurface 父链登记。放在 util 而不是 protocol.h：
 * 图层命中、特效模糊与光标表面判定都要用它，但这些模块不该为了一个纯 surface
 * 查询把整个协议头拖进来。
 *
 * 写入侧（set_parent）和读取侧（parent）必须住在一起：addon 是同一个，声明分散
 * 到两个头就没人能一眼看出它们配对。实现都在 src/util/surface.c。
 */

struct wlr_surface;

/**
 * 在 child surface 上登记或清除（parent == NULL）其 remote subsurface 父表面。
 * 随 child wlr_surface 销毁自动清理 addon。
 */
void woodland_remote_subsurface_set_parent(struct wlr_surface *child, struct wlr_surface *parent);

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
