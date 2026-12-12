# Shell 模块智能体指南

## 1. 模块职责与核心文件

`src/shell` 是窗口管理（Window Management）的核心子系统：
- `src/shell/shell.c`：xdg-shell 协议对接、四维模型 **Lifecycle** 维度写入口（创建、map 前工作区/placed 语义、统一桌面卸载 `view_detach_from_desktop`、`destroying` 重入保护）及跨层信号分发（`view_mapped`、`view_unmapped`、`view_changed`）。
- `src/shell/view_state.c`：四维模型核心状态写入口与统一投影：
  - **Presentation**（`mode` 与 `minimized` 正交、`restore_geometry` 记忆，统一投影至 Scene/协议/FT/SSD/Effects/顶层 Layer Shell）；
  - **Focus 激活/注意**（`woodland_view_set_activated` 三态统一同步、`woodland_view_set_attention`）；
  - **Placement / Snap 迁移与边界**（`woodland_view_move_to_workspace`、`woodland_view_move_to_output`、`woodland_view_set_always_on_top`、`woodland_view_sync_dde_role`、`woodland_view_set_snap`、`woodland_view_clear_snap`，保持 `mode != NORMAL` 与 `snapped_edges` 互斥，`WLR_EDGE_TOP` 转入 `MAXIMIZED` 而不残留 `snapped_edges`）。
- `src/shell/focus.c`：聚焦策略、焦点回退、Z 序堆叠与模态对话框接管。
- `src/shell/toplevel_state.c`：窗口元信息（`title`/`app_id`/`tag`/`parent`）、协议请求监听器、foreign-toplevel 句柄生命周期与输出归属跟踪。
- `src/shell/placement.c`：新窗口初始摆位策略、外框几何与贴边吸附几何计算。
- `src/shell/interactive.c`：交互式移动与缩放状态机。
- `src/shell/snap_preview.c`：半屏与四角贴边预览矩形、防抖定时器与吸附应用。
- `src/shell/window_switcher.c`：Alt+Tab 快速切换器（候选列表、z 序遍历、面板渲染与状态机）。
- `src/shell/show_desktop.c`：显示桌面（当前工作区普通窗口临时最小化、按记录还原、焦点交回）。
- `src/shell/window_menu.c`：窗口标题栏右键上下文菜单。
- `src/shell/action.c`：合成器动作层（最大化/最小化/全屏/关闭/移动/缩放/窗口菜单/工作区/贴边/多任务/显示桌面/置顶/聚焦）。协议适配器、菜单、seat、IPC 只构造 `woodland_action_request`，执行集中在这里。
- `src/shell/multitask_view.c`：多任务总览的工作区栏、网格布局、选中/悬停/拖拽索引与开关/输入状态机。
- `src/shell/view_card.c`：单窗口预览卡片（标题栏、图标、实时缩略图、关闭按钮、选中/悬停态）与 surface commit 标脏；不依赖多任务视图，后续 Alt+Tab、任务栏预览可复用。

## 2. 关键硬约束

1. **场景节点相对坐标**：
   - 场景节点坐标始终相对于父节点。计算窗口内容或 SSD 偏移时，只能累加子节点偏移；切勿重复加上 `view->scene_tree` 自身的 `x/y`。
2. **贴边预览判据**：
   - 吸附半屏判定**仅看光标是否撞击工作区边沿**（`woodland_snap_determine_edges()`），严禁恢复窗口外框碰边判定。跨屏接缝必须保持 200ms 防抖，且定时器到期时二次校验抓取状态。
3. **切换器候选机制**：
   - 切换器遍历所有工作区可用窗口，**最小化窗口不剔除**（以 `(已最小化)` 标记展示），确认切换时执行恢复并聚焦。
   - 同 app 变体（`begin_same_app()` / `taskswitch_sameapp_next|prev`）在这份候选上再按 `app_id` 压紧一次；**过滤后只剩自己一个就不开面板并返回 false**（协议据此不吞键），`app_id` 为空视为判断不了同 app。
4. **跨层信号发射规范**：
   - 发射 `view_mapped`、`view_unmapped`、`view_changed` 信号时必须调用 `woodland_signal_emit()` 辅助函数，防止空指针崩溃。
5. **显示桌面只借用最小化状态**：
   - 逐窗口归属记在 `view->show_desktop_hidden`，**不要**另开一套"不可见"标志去动 scene 节点，否则任务栏、切换器与 `self_check` 的不变量会分裂成两份真相。凡把窗口从最小化恢复的地方都必须经过 `woodland_view_set_minimized()`——那里负责在单独恢复时摘除归属标记并退出显示桌面模式。
6. **预览卡片职责边界**：
   - `multitask_view.c` 只负责工作区栏、网格布局与选中/悬停/拖拽索引；卡片的场景子树、cairo 绘制、缩略图采集和 surface 监听集中在 `view_card.c`。不要把 surface watcher 或卡片绘制再塞回多任务视图，否则 Alt+Tab / 任务栏预览无法复用。
7. **动作统一入口**：
   - 窗口状态、工作区、浮层开关等动作统一走 `include/action.h` + `src/shell/action.c`。菜单/seat/协议适配器只做“协议枚举/source → `woodland_action_request`”的映射，不要重新在调用方直接 `woodland_view_set_*` / `woodland_workspace_switch` 拼一套执行逻辑；否则菜单、快捷键、foreign-toplevel 的行为会再次分叉。

## 3. 相关文档

- 架构设计：[docs/xdg-shell-workspaces.md](../../docs/xdg-shell-workspaces.md)
- 切换器设计：[docs/window-switcher.md](../../docs/window-switcher.md)
- 显示桌面：[docs/show-desktop.md](../../docs/show-desktop.md)
- 陷阱参考：[docs/pitfalls/protocol-implementations.md](../../docs/pitfalls/protocol-implementations.md)（贴边预览与切换器探针细节）
