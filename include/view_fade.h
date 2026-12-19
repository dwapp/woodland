// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_VIEW_FADE_H
#define WOODLAND_VIEW_FADE_H

#include <stdbool.h>

struct woodland_server;
struct woodland_output;
struct woodland_view;

/*
 * 关闭淡出（docs/animation.md §4.4 / §9.2）。
 *
 * 窗口 unmap 时内容节点会先被 wlroots 关掉，所以必须在那之前给窗口拍一张
 * “快照”：遍历 root_tree 下所有 buffer 节点，紧挨源 root_tree 上方挂在同一
 * 父节点（root->parent）下新建 wlr_scene_buffer 并共享同一个 wlr_buffer（不拷像素），
 * 以保留置顶窗口等既有层级顺序。淡出项只持有自己的场景树，绝不反查 view——view 在 unmap/destroy 后照样会被释放。
 *
 * 只复制 buffer 节点：shadow / blur / rect 的克隆都不可靠，淡出里不带。
 * 快照节点不接收输入（point_accepts_input 恒假），不会截获点击。
 */

/* 窗口即将 unmap、内容仍完整时调用；动画关闭/窗口不可见/尺寸为 0 时什么都不做。 */
void woodland_view_fade_close_begin(struct woodland_view *view);

/* output frame 入口：推进该输出认领的淡出，返回是否还有淡出在跑。 */
bool woodland_fade_tick(struct woodland_server *server, struct woodland_output *output);

/* 是否有淡出在跑（commit 期据此抑制 direct scanout）。 */
bool woodland_fade_active(const struct woodland_server *server);

/* output 释放前：清掉指向它的 driver。 */
void woodland_fade_output_destroyed(struct woodland_server *server, struct woodland_output *output);

#endif /* WOODLAND_VIEW_FADE_H */
