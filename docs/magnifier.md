# 无障碍放大镜（Magnifier）

整屏放大镜是 woodland 的无障碍能力：按 Win+Plus / Win+Minus 缩放光标所在输出，
Win+Esc（或缩回 1.0）关闭。它不是"画中画"式局部镜头，而是把当前输出的整个
渲染视野重建为放大视图。

## 设计

### 整屏重建：scene_output 位置 + 渲染期 scale

放大时只动两处：

1. 光标所在输出的 `scene_output` 位置设为"视野左上角在布局坐标里的点"，
   渲染出的 buffer 尺寸不变、内容跟着偏移。
2. `woodland_output_commit` 把 `base × zoom` 写进 pending state 的 scale，交给
   `wlr_scene_output_build_state` 渲染，build 完立刻清掉 `WLR_OUTPUT_STATE_SCALE`
   位，**不提交**到 `wlr_output`。

不能改 `wlr_output->scale`：它会让 `wlr_output_layout` 的 box 缩成 1/zoom、其它输出
位移，客户端收到 scale 变化并重排，`handle_commit` 还会每帧重排 SSD。渲染期缩放
对应 vela renderer 里的 zoom 参数。放大后渲染走合成路径，direct scanout 自动失效。

### frame 驱动 tween（无独立定时器）

动画时长固定 100ms（`MAGNIFIER_ANIM_MS`），推进挂在 `wlr_output` 的
`frame` 事件上：`src/output/output.c` 的 `handle_frame` 每帧调用
`woodland_magnifier_tick`。用单调时钟的消逝时间算进度，没有独立定时器。
动画结束会补一帧收尾，把状态停在 `zoom_target`，不会悬在中间值。

### 光标跟随

放大时把光标指示的那个点保持在屏上同一位置：`move_output_cursors` 用
`(cursor - view) × zoom` 重放硬件光标；失焦输出（`output->cursors` 为空，
如 `--debug-ctl` 或点阵样本）只加一次 `wlr_output_lock_software_cursors`（恢复时解锁），
避免放大后硬件光标消失。

光标移动到视野边缘时"推"视野，语义与 vela 一致：视野先以光标夹取
（`cursor - view_size .. cursor`），再夹到输出盒内。

### 多输出

放大只作用于光标所在输出；其余输出恢复"普通 scene_output 位置"。
光标切到另一个输出时，视野锚到新输出上的光标。正在放大的输出被拔掉时，
模块清空 `zoom_output` 并不再持有野指针。

## 配置

`[a11y]` 段：

```toml
[a11y]
magnifier_step = 100      # 25..400，单位 %，默认 100
magnifier_animate = true  # 平滑 tween 开关，独立于 [effects].enabled
```

配置热重载（SIGHUP）只影响下一次缩放/动画，不打断进行中的动画。

## 键位

| 键位 | 动作 |
| --- | --- |
| Win+Plus / Win+Equal / Win+KP_Add | 放大一步 |
| Win+Minus / Win+KP_Subtract | 缩小一步（降到 1.0 即关闭） |
| Win+Esc | 关闭 |

合成器本身不内置这些键（seat 里没有硬编码），三个入口：

1. **shortcutd 默认键位**：`Meta+Plus`、`Meta+Shift+Plus`（主键盘 "+" 通常要 Shift，
   匹配是 mods 精确相等所以两种都登记）、`Meta+Equal`（免 Shift 的 "="）、`Meta+KP_Add` → `zoom_in`；`Meta+Minus`、
   `Meta+KP_Subtract` → `zoom_out`；`Meta+Esc` → `zoom_reset`。经 `src/shell/action.c` 的
   `WOODLAND_ACTION_MAGNIFIER_*` 执行。
2. **compositor-action 协议**：`treeland-compositor-action-v1` 的 19/20/21
   号动作真接状态机，outcome 为 `zoom`。
3. **wctl**：写命令 `magnifier <in|out|reset|off>`（别名 `zoom`）；
   只读查询 `magnifier`（无参数）输出 `{active, zoom, target, step, animate}`。

## 验证

- 单元：`tests/unit/test_magnifier.c` 覆盖状态机、tween 收敛、真实输出路径
  （headless 输出 + 光标）。
- 冒烟：`tests/smoke/run_magnifier_smoke.sh` 覆盖写命令、shortcutd 键位注入、
  坏参数与不变量。
