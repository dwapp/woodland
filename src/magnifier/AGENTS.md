# src/magnifier 模块指南

无障碍放大镜：整屏缩放光标所在输出，视野跟随光标，Win+Plus / Win+Minus / Win+Esc 控制。

## 职责与边界

- 持有会话级放大状态与 tween（`struct woodland_magnifier`，模块内单例 `g_magnifier`）。
- 只依赖 `include/magnifier.h`、`include/scene.h`、`include/woodland.h`、`include/trace.h`、
  `include/output.h` 与 wlroots 类型头。**不得** include `protocol.h`；协议/shortcut/ipc 通过
  `magnifier.h` 的公开函数（`zoom`/`close`/getter）驱动它。
- 场景头只经 `#include "scene.h"`，禁止直接 include `<wlr/types/wlr_scene.h>`。

## 核心机制

- **整屏重建**：放大时把光标所在输出的 `scene_output` 位置设为视野左上角
  （布局坐标）；缩放倍率在 `woodland_output_commit` 里经 pending state 的 scale 交给
  `build_state` 渲染，随后摘掉 `WLR_OUTPUT_STATE_SCALE` 位，**不提交**。
  放大后渲染走合成路径，direct scanout 自动失效。
- **不改 `wlr_output->scale`**：改它会让 `wlr_output_layout` 的 box 缩小、其它输出位移，
  客户端收到 scale 变化并重排，`output.c` 的 `handle_commit` 还会每帧重排 SSD。
  渲染期缩放（对应 vela 的 renderer 级 zoom）避免这一切。
- **frame 驱动 tween**：`woodland_magnifier_tick` 挂在 `wlr_output` frame 事件上
  （`src/output/output.c` 的 `handle_frame` 每帧调用），用单调时钟消逝时间推进；
  动画 100ms，结束时补一帧收尾停在 `zoom_target`。
- **光标跟随**：`move_output_cursors` 用 `(cursor - view) × zoom` 重放硬件光标；
  失焦输出（`output->cursors` 为空）只加一次软件光标锁，恢复时解锁。
- **多输出**：只放大光标所在输出；其余输出恢复普通 scene_output 位置。
  光标切输出时视野锚到新输出的光标；正在放大的输出被拔掉时清空 `zoom_output`。

## 关键不变量

- `zoom == 1.0` 等价于关闭态（`enabled == false`），`zoom_output` 必须为 NULL。
- 所有对外函数对空 `server` / 空 `outputs` 链表必须 NULL-safe（单元测试用栈上
  `struct woodland_server {0}` + `wl_list_init(&server.outputs)`）。
- 配置热重载只更新 `step`/`animate`，不打断进行中的动画。
- 轨迹标签统一用 `"magnifier"`（见 `include/trace.h` 权威清单），detail 只写
  决策依据（`from/target/zoom/animating`）。
