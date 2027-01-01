# IPC 模块智能体指南

## 1. 模块职责与核心文件

`src/ipc` 负责为 `wctl` 调试工具提供 Unix Domain Socket 通信与 JSON 协议分发：
- `src/ipc/ipc.c`：Socket 创建（`$XDG_RUNTIME_DIR/woodland-<socket>.sock`）、客户端连接管理与文本行解析。
- `src/ipc/commands.c`：只读查询命令（`get_tree`、`get_focus`、`dump_scene`、`get_trace`、`self_check`、`pixel`、`screenshot` 等）及命令表 `ipc_commands`（匹配、别名、handler、help 共用一张表）。
- `src/ipc/inspect.c`：渲染像素与区域统计断言（`pixel`、`screenshot`、`--output`、`--dump-ppm` 采样与场景归因）。
- `src/ipc/wait.c`：结构化事件/状态/像素等待引擎（`wait` 命令与同步/异步求值）。
- `src/ipc/config_schema.c`：`config_schema` 命令的内嵌 JSON Schema（draft-07）字符串。手工维护，改动 `src/config/config.c` 的表/键/枚举解析时必须同步。
- `src/ipc/ctl.c`：受控写操作实现（`focus_view`、`move`、`resize`、`maximize`、`fullscreen`、`pointer_move`、`key`、`inject_key` 等）。

## 2. 关键硬约束

1. **默认只读安全策略**：
   - IPC 调试接口默认仅允许只读查询；写控制命令及副作用参数（`--dump-ppm`、headless 虚拟键盘 `key`）必须显式在合成器启动时传入 `--debug-ctl` 才开放，未开启时必须安全拒绝（返回 `ok: false`）且不改动任何系统状态。`reload_config` 也算写命令：它会把文件里的缩放/触摸板配置重新落到在线设备上。
2. **命令表唯一事实源**：
   - 新增或调整命令时只改 `src/ipc/commands.c` 的 `ipc_commands`：命令匹配（含别名）、handler 与 `wctl help` 的输出来自同一行。不要再单独维护 dispatch 链或文档表。
3. **协议格式规范**：
   - 交互严格遵循“一行命令请求、一行完整 JSON 响应”（换行符结尾）。`wctl` 单条请求上限为 1022 字节（含换行 `request[1024]`），服务端单行读取上限见 `IPC_MAX_LINE`。
   - `include/ipc.h` 中的 `WOODLAND_IPC_SCHEMA_VERSION` 是协议版本号唯一事实源，由 `get_tree` 与 `help` 顶层 `schema_version` 字段导出；仅在破坏性变更（删除/重命名字段、改变字段类型或既有语义）时递增，纯新增字段保持不变。
4. **统一走状态机入口**：
   - 窗口状态/工作区命令走 `include/action.h` 的 `woodland_action_run()`（如 maximize/fullscreen/minimize/always_on_top/close/focus_view/workspace/show_desktop/magnifier）；`move`/`resize` 这类绝对几何原语仍由 ctl 直接实现。写命令严禁直接修改视图内部字段，并在 `--trace` 中记录标签为 `action`、detail 以 `debug-ctl` 开头的决策轨迹。

## 3. 相关文档

- 陷阱与工具指南：[docs/pitfalls/debugging.md](../../docs/pitfalls/debugging.md)
