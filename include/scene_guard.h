// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_SCENE_GUARD_H
#define WOODLAND_SCENE_GUARD_H

/*
 * scenefx 给 wlr_scene_buffer 追加了 corners/blur 两个尾字段。若某个
 * wlr_scene_* helper 实际由 libwlroots 提供，它按 wlroots 的大小分配节点，
 * scenefx 再按自己的布局读尾部字段就会越界。Debian/Ubuntu 的
 * -Bsymbolic-functions 会让这种“借用 helper”静默发生，所以启动时显式核对
 * 每个 helper 的模块来源。
 *
 * 返回 NULL 表示通过；否则返回一条可直接写日志的错误说明。
 * 非 effects 构建不链接 scenefx，本函数直接返回 NULL。
 */
const char *woodland_scene_guard_check(void);

#endif /* WOODLAND_SCENE_GUARD_H */
