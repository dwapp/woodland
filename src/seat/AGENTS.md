# Seat 模块智能体指南

## 1. 模块职责与核心文件

`src/seat` 负责输入设备、Seat 交互状态与控制台会话（VT）管理：
- `src/seat/seat.c`：`wlr_seat` 初始化与管理、键盘/指针/触控设备热插拔、按键分发、XKB 键位转换与 VT 切换逻辑。

- `src/shell/touch.c`（属 shell_lib：它要问菜单/切换器/layer/锁屏，放 seat 会让 seat_lib 反向依赖 shell）：触摸屏。cursor 的 `touch_*` 事件分两路——目标接受 touch 则走 `wlr_seat_touch_notify_*`（落点记 layout→surface 偏移）；落在 SSD/菜单/切换器/桌面/旧客户端上则退化为单指鼠标左键模拟（复用 `woodland_cursor_handle_button`，同一时刻仅一个模拟触点）。触摸屏按 `output_name` 映射输出，布局变化时重映射。
- `src/seat/input_config.c`：把 `[input.touchpad]` 落到 libinput 触摸板设备（tap/自然滚动/加速 + tap 按钮映射、tap-and-drag、drag-lock、disable-while-typing、点击方式、clickfinger 按钮映射、中键模拟、左手模式、滚动方式、发送事件模式）；鼠标、触摸屏、非 libinput 设备不受影响。未写的项不覆盖设备默认值，设备不支持的项只记 DEBUG 日志。**重配语义**：每个设备条目保存上次应用的扩展项快照，从“已配置”变成“未配置”的项会写回 libinput 的 `get_default_*`（删除 `send_events_mode = "disabled"` 后重载能真正恢复输入）；`onbutton`/`scroll_button` 不接受——libinput 触摸板只报 2FG/EDGE，不提供 ON_BUTTON_DOWN。

## 2. 关键硬约束

1. **VT 切换最高优先级**：
   - `Ctrl+Alt+F1..F12` 经 XKB 翻成 `XF86Switch_VT_1..12`，其判定次序排在锁屏和快捷键抑制（shortcuts-inhibit）之前，作为系统逃生通道。
2. **孤儿 Release 事件吞噬**：
   - VT 按键的 press 被合成器消费后，其对应的 release 必须丢弃并记录在 `server->vt_swallowed_keys` 位图中，防止切换回桌面时客户端收到孤立的 release。
3. **Session Inactive 守卫**：
   - 会话非激活时，渲染循环必须跳过 `handle_frame`；输入设备休眠与恢复由 wlroots session 内部自动处理，严禁手动监听 `session_active` 信号。
4. **快捷键转发链**：
   - 键盘事件优先经过合成器自身处理与全局快捷键分发（`woodland_protocol_shortcuts_key`），未消费按键才推送到键盘焦点的客户端。
   - **seat 里没有内置键位表**：`Alt+Tab` / `Alt+F1` / `Alt+S` / `Alt+1..0` 全由 shortcut 客户端（非 DDE 是 `woodland-shortcutd` 默认表，DDE 是 `dde-daemon`）通过 `treeland-shortcut-manager-v3` 注册，命中后走 action 层。加"内置快捷键"要改配置/默认表，不要在 seat 里加 switch。
   - `Alt+Esc`（直接退出合成器）已删除：合成器不提供"一键退出"键位。
   - 注意 `WOODLAND_SHORTCUTD` 环境变量的语义是"指向二进制路径"，`off`/空串才表示关闭；冒烟测试默认把它设成 `off`，要验快捷键的用例必须 `unset` 它并等绑定就绪。

## 3. 相关文档

- 陷阱参考：[docs/pitfalls/protocol-implementations.md](../../docs/pitfalls/protocol-implementations.md)（VT 切换语义与孤儿按键吞噬）

## 4. 触摸注意事项

- seat capabilities 统一经 `woodland_seat_update_capabilities()` 重算（含 touch），不要直接 `wlr_seat_set_capabilities`。
- 触摸设备销毁时必须释放其未抬起的触点（模拟路补发左键 release），否则按键状态会卡住。
- 触摸拖拽（`wlr_seat_start_touch_drag`）尚未接入，见 `docs/clipboard-dnd.md` §9.4。
