# 显示桌面（show-desktop）

> 状态：已实现（`src/shell/show_desktop.c`，接口 `include/show_desktop.h`）
> 相关：`src/shell/toplevel_state.c`（最小化状态）、`src/protocol/compositor_action.c`、`src/protocol/shortcut.c`

## 1. 目标与边界

把当前工作区的窗口临时藏起来，让壁纸与桌面图标露出来；再次触发时**只还原这一次藏的**窗口，并把键盘焦点交回藏之前的那个窗口。

三条刻意选择的边界：

1. **复用最小化状态**，不另开第二份"不可见"真值。
   `presentation.minimized` 仍然唯一，`scene` 节点可见性、`foreign-toplevel` 的 minimized 位、焦点回退、`self_check` 不变量都沿用既有路径。代价：任务栏图标在此期间显示为"已最小化"。
2. **只作用于当前工作区**。切工作区即退出并还原——否则被藏窗口会挂在一个不可见的工作区上，"状态说隐藏、画面却没人管"。
3. **只还原自己藏的**。逐窗口归属记在 `view->show_desktop_hidden`；用户先前手动最小化的窗口不参与，也不会被顺手拉起。

## 2. 哪些窗口会被藏

`show_desktop_candidate()` 的判据，全部满足才算：

- 属于当前工作区、已 map、非 override-redirect；
- 当前没有最小化（已经最小化的窗口不归本功能管）；
- 不是 DDE 壳体（`dde_shell.active && role != NORMAL` 的 overlay / 置顶角色直接跳过）；
- `woodland_view_wants_foreign_toplevel()` 为真（排除 skip_taskbar、utility、dock 预览类窗口）。

layer-shell 的面板、dock、壁纸与桌面图标都不在 `server->views` 里，天然不受影响。

## 3. 状态机

```c
struct woodland_show_desktop {
    bool active;
    uint32_t restore_focus_id;  // 藏之前的焦点窗口 id（不是指针）
    struct wl_listener view_mapped;      // 新窗口出现 -> 还原
    struct wl_listener view_unmapped;    // 被藏的窗口消失 -> 数完收尾
    struct wl_listener workspace_changed; // 切工作区 -> 还原
};
```

- **show**：先数候选、收快照（避免边遍历边改 z 序），记录焦点 id，再逐个 `woodland_view_set_minimized(true)`。没有候选就返回 `false`，什么都不改。
- **hide**：先把 `active` 落下、再逐个还原（还原路径会回调 `note_restored()`，提前清状态让它空转），最后聚焦原焦点；原焦点已销毁/不可聚焦则走 `woodland_focus_fallback()`。
- **自动退出**：
  - 新窗口 map → 还原桌面但**不抢焦点**（焦点归新窗口）；
  - 用户单独恢复某个被藏窗口（任务栏、切换器、`xdg_toplevel.request_minimize(false)`）→ 清标记，全部清完即退出模式；
  - 切工作区 → 还原旧工作区窗口，焦点落到新工作区。
- 窗口在隐藏期间销毁：`view_mapped/view_unmapped` 监听器负责摘标记与收尾，`restore_focus_id` 查不到就回退，不存在悬空指针。

## 4. 入口

| 入口 | 值 | 说明 |
| --- | --- | --- |
| `treeland-compositor-action-v1` | `show_desktop` (15) | `trigger` 直接 toggle |
| `treeland-shortcut-manager-v3` | `show_desktop` (24) | 绑定后由 `shortcutd` 或 shell 触发 |
| `wctl`（需 `--debug-ctl`） | `show_desktop [on\|off\|toggle]` | 省略参数即 toggle |
| `wctl get_tree` | `.show_desktop{available,active,hidden_count,restore_focus}` | 只读观测 |

没有内置默认键位：非 DDE 会话的默认绑定表在 `src/shortcutd/config.c`，DDE 会话由 shell 自己下发动作，避免与 DDE 的 Meta+D 抢键。需要键位时在 `~/.config/woodland/shortcuts.toml` 里自行绑定 `action = "show_desktop"`（`woodland-shortcutd --help` 末尾列出全部动作名）。

无操作时（没有可藏/可还原的窗口）协议回报 `no_view`，`wctl` 回 `ok:false`——不返回"成功但什么都没发生"。

## 5. 验证

- 单测：`tests/unit/test_compositor_action.c`、`tests/unit/test_shortcut.c` 覆盖动作分档。
- 冒烟：`tests/smoke/run_show_desktop_smoke.sh` 用真实 xdg 客户端断言：像素确实回到桌面、`hidden_count`、还原后焦点归位、手动最小化窗口不被拉起、新窗口与切工作区自动退出、协议入口与 `wctl` 到达同一状态、`self_check` 仍成立。

## 6. 明确未做

- 淡入淡出动画：仓库目前没有帧驱动动画层，属独立一版。
- 每个工作区各自记住"显示桌面"态：当前切走即退出。
- DDE 任务栏图标的高亮/状态反馈：走的是 foreign-toplevel 的最小化位，没有额外协议。
