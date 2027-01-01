// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_CAPTURE_H
#define WOODLAND_CAPTURE_H

#include <stdbool.h>

struct woodland_server;
struct woodland_view;
struct wlr_allocator;
struct wlr_renderer;
struct wlr_xdg_popup;

/**
 * 创建截图/录屏协议：
 * - zwlr_screencopy_manager_v1（grim 等老客户端用）
 * - ext_image_copy_capture_manager_v1（新的截图协议本体）
 * - ext_output_image_capture_source_manager_v1（按输出取源）
 * - ext_foreign_toplevel_image_capture_source_manager_v1（按窗口取源）
 *
 * 只有「按窗口取源」需要合成器参与：客户端请求某个 toplevel 的源时，
 * 由 handle_toplevel_capture_request() 建场景节点捕获源并 accept。
 */
bool woodland_capture_init(struct woodland_server *server);

/** 注销监听器；global 随 display 销毁。 */
void woodland_capture_finish(struct woodland_server *server);

/** GPU reset 恢复/回滚时，为所有视图独立捕获场景的私有输出重新绑定 allocator 与 renderer。 */
bool woodland_capture_reinit_render(struct woodland_server *server,
                                    struct wlr_allocator *allocator,
                                    struct wlr_renderer *renderer);

/** 同步 XDG 视图在独立捕获场景中的几何裁剪（xdg->geometry 变更或初建捕获树时调用）。 */
void woodland_capture_view_sync_clip(struct woodland_view *view);

/** 同步 Xwayland 视图在独立捕获场景中的逻辑目标尺寸与缩放滤镜（与 view->scene_surface 一致）。 */
void woodland_capture_view_sync_xwayland(struct woodland_view *view);

/** 新建 XDG popup 时若所属视图已建独立捕获场景，同步挂入镜像节点（支持嵌套）。 */
void woodland_capture_popup_attach(struct woodland_view *view,
                                   struct wlr_xdg_popup *popup);

/** 视图销毁或解绑 surface 时调用：销毁独立捕获场景/捕获源并清理活跃会话监听。 */
void woodland_capture_view_finish(struct woodland_view *view);

#endif
