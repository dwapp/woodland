# 无障碍放大镜（Magnifier）

整屏放大镜是 woodland 的无障碍能力：按 Win+Plus / Win+Minus 缩放光标所在输出，
Win+Esc（或缩回 1.0）关闭。它不是"画中画"式局部镜头，而是把当前输出的整个
渲染视野重建为放大视图。

## 设计

### 整屏重建：scene_output 位置 + scale 字段

放大时只动两处：

1. 光标所在输出的 `scene_output` 位置设为"视野左上角在布局坐标里的点"
   （负偏移 / 普通偏移），渲染出的 buffer 尺寸不变、内容跟着偏移。
2. 该输出的 `wlr_output->scale` 设为 `base_scale × zoom`。

`wlr_output->scale` 对 wlr_scene 而言是"输出物理缩放"，scene 把它当作渲染参数，
不参与节点几何。放大后渲染走合成路径，direct scanout 因为放大后的 scale 与
buffer 尺寸不再 1:1 而自动失效——这正是我们要的效果：放大镜不需要 scanout。

`base_scale` 是放大镜占用 `wlr_output->scale` 之前的普通缩放（来自配置
`[output] scale`）。它在开启时保存，关闭/切输出/输出销毁时恢复，且与
`src/output/output.c` 的 `handle_commit` 里 `last_scale` 闸门保持一致。

### frame 驱动 tween（无独立定时器）

动画时长固定 100ms（`MAGNIFIER_ANIM_MS`），推进挂在 `wlr_output` 的
`frame` 事件上：`src/output/output.c` 的 `handle_frame` 每帧调用
`woodland_magnifier_tick`。用单调时钟的消逝时间算进度，没有独立定时器。
动画结束会补一帧收尾，把状态停在 `zoom_target`，不会悬在中间值。

### 光标跟随

放大时把光标指示的那个点保持在屏上同一位置：`move_output_cursors` 用
`(cursor - view) × zoom` 重放硬件光标；失焦输出（`output->cursors` 为空，
如 `--debug-ctl` 或点阵样本）立即 `wlr_output_lock_software_cursors`，
避免放大后硬件光标消失。

光标移动到视野边缘时"推"视野，语义与 vela 一致：视野先以光标夹取
（`cursor - view_size .. cursor`），再夹到输出盒内。

### 多输出

放大只作用于光标所在输出；其余输出恢复"普通 scale + 普通 scene_output 位置"。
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
| Win+Plus / Win+KP_Add | 放大一步 |
| Win+Minus / Win+KP_Subtract | 缩小一步（降到 1.0 即关闭） |
| Win+Esc | 关闭 |

四个入口：

1. **内置键位**：`src/seat/seat.c` 直接处理，锁屏前生效、优先于协议绑定。
2. **shortcutd 默认键位**：`Meta+Plus` / `Meta+Minus` / `Meta+Esc` 映射到
   `zoom_in` / `zoom_out` / `zoom_reset`，经 `src/shell/action.c` 的
   `WOODLAND_ACTION_MAGNIFIER_*` 执行。
3. **compositor-action 协议**：`treeland-compositor-action-v1` 的 19/20/21
   号动作真接状态机，outcome 为 `zoom`。
4. **wctl**：写命令 `magnifier <in|out|reset|off>`（别名 `zoom`）；
   只读查询 `magnifier`（无参数）输出 `{active, zoom, target, step, animate}`。

## 验证

- 单元：`tests/unit/test_magnifier.c` 覆盖状态机、tween 收敛、真实输出路径
  （headless 输出 + 光标）。
- 冒烟：`tests/smoke/run_magnifier_smoke.sh` 覆盖写命令、seat 键位注入、
  坏参数与不变量。
