# 放大镜（Magnifier）实现计划

> **状态：已实施归档（2026-01-28 计划，`src/magnifier` 已落地）。**
> 正式设计规格见 [docs/magnifier.md](../magnifier.md)；本文件仅为实现过程的历史记录，勿以此为准。

> **面向 AI 代理的工作者：** 必需子技能：使用 subagent-driven-development（推荐）或 executing-plans 逐任务实现此计划。步骤使用复选框（`- [ ]`）语法来跟踪进度。

**目标：** 在 woodland 里实现整屏放大镜：Win+Plus / Win+Minus 缩放，Win+Esc 或降到 1.0 关闭，可配缩放步进，带平滑 tween。

**架构：** 新增 `src/magnifier` 模块持有会话级放大状态与 tween。放大时，光标所在输出的 `scene_output` 用负偏移表达"视野左上角在布局里的点"，`wlr_output->scale` 设为 `base_scale × zoom`——scale 字段对 scene 构建不可见（scene 视其为输出物理缩放），因此渲染走合成路径、direct scanout 自动失效。tween 不建独立定时器，挂在 `wlr_output` 的 `frame` 事件上，用单调时钟的消逝时间推进，动画结束时补一帧收尾。光标跟随用 `wlr_output_cursor_move` 按同一偏移重放；失焦时立即 `wlr_output_lock_software_cursors` 兜底。

**技术栈：** C11、wlroots 0.20（scenefx 兼容）、wayland-server、xkbcommon、wl_event_loop。

**规格：** 对话确认的需求 + 参考实现 `/home/ut004971@uos/work/vela/compositor/src/a11y.c`、`scene/frame.c`、`docs/renderer.md §3.11`。

## 全局约束

- 纯 C11；新源文件顶部单行 `// SPDX-License-Identifier: GPL-2.0-only`。
- 禁止直接 `#include <wlr/types/wlr_scene.h>`：场景头只能经 `#include "scene.h"`。
- 宏判断必须出现在 `#include "config.h"` 之后。
- `src/magnifier` 不得 include `protocol.h`（layering 规则）；magnifier 依赖方向只能向内。
- 配置键进 `[a11y]` 段：`magnifier_step`（25..400，默认 100，单位 %）、`magnifier_animate`（bool，默认 true）。
- 缩放范围 1.0..16.0；动画时长固定 100ms（在 `MAGNIFIER_ANIM_MS`）。
- 关特效不影响 magnifier：动画开关独立为 `[a11y] magnifier_animate`，不依赖 `[effects].enabled`。
- 每输出 `base_scale` 必须在 `wlr_output->scale` 被放大镜占用时从别处保存/恢复，且必须随 `handle_commit` 的 `last_scale` 闸门保持一致。
- 键位三态：Win+Plus 放大 / Win+Minus 缩小（降到 1.0 即关闭）/ Win+Esc 关闭。

## 审查重点（Review Focus）

1. 输出失焦时的光标渲染：`--debug-ctl`、点阵样本等场景下 xcursor 不在 `output->cursors`，光标会消失；应改为失焦时立即 `wlr_output_lock_software_cursors`。
2. 缩放动画收尾：以 `wlr_output` frame 事件驱动、无定时器，duration 已过但设备不产 frame 时状态必须停在 `zoom_target` 上，不能悬在中间值。
3. 热插拔/销毁：正在放大的输出被拔掉，模块不得持有野指针，且其它输出的 base_scale/光标不得被破坏。
4. 非当前输出回退：放大只作用于光标所在输出，其余输出必须显式回到"普通 scale + 普通 scene_output 位置"。
5. 配置重载：SIGHUP 换掉 `magnifier_step`/`magnifier_animate` 时，只影响下一次缩放/动画，不得打断进行中的动画。

---

### 任务 1：magnifier 模块骨架

**文件：**
- 创建：`include/magnifier.h`
- 创建：`src/magnifier/magnifier.c`
- 创建：`src/magnifier/meson.build`
- 修改：`src/meson.build`（在 `subdir('output')` 之后插入 `subdir('magnifier')`）
- 修改：`src/server/meson.build`（`server_lib` 的 `link_with` 增加 `magnifier_lib`）

- [ ] **步骤 1：创建 `include/magnifier.h`**

```c
// SPDX-License-Identifier: GPL-2.0-only
#ifndef WOODLAND_MAGNIFIER_H
#define WOODLAND_MAGNIFIER_H

#include <stdbool.h>

struct woodland_server;
struct woodland_output;

/* [a11y] 步进取值边界与默认值（单位 %），config 与 wctl 共用 */
#define WOODLAND_MAGNIFIER_STEP_MIN 25
#define WOODLAND_MAGNIFIER_STEP_MAX 400
#define WOODLAND_MAGNIFIER_STEP_DEFAULT 100
/* 缩放上限 */
#define WOODLAND_MAGNIFIER_ZOOM_MAX 16.0

void woodland_magnifier_init(struct woodland_server *server);
void woodland_magnifier_finish(struct woodland_server *server);

/* 配置热重载：更新 step/animate，不打断进行中的动画 */
void woodland_magnifier_apply_config(struct woodland_server *server, int step, bool animate);

/* Win+Plus/Minus：direction 为 +1/-1。未开启且 +1 时直接开启。 */
void woodland_magnifier_zoom(struct woodland_server *server, int direction);
/* Win+Esc：平滑回到 1.0 并关闭 */
void woodland_magnifier_close(struct woodland_server *server);

/* 输出销毁钩子（output.c 在 free 前调用） */
void woodland_magnifier_output_destroyed(struct woodland_server *server,
                                         struct woodland_output *output);

/* 当前放大状态（wctl 查询用） */
bool woodland_magnifier_active(const struct woodland_server *server);
double woodland_magnifier_current_zoom(const struct woodland_server *server);
double woodland_magnifier_target_zoom(const struct woodland_server *server);
int woodland_magnifier_step(const struct woodland_server *server);
bool woodland_magnifier_animate(const struct woodland_server *server);

#endif /* WOODLAND_MAGNIFIER_H */
```

- [ ] **步骤 2：创建 `src/magnifier/magnifier.c`**

文件顶部 SPDX 行；`#include "config.h"` 之后 `#include "magnifier.h"`、`"scene.h"`、`"woodland.h"`、`"trace.h"`、`"util/log.h"`，以及 `<wlr/types/wlr_output.h>`、`<wlr/types/wlr_output_layout.h>`、`<wlr/types/wlr_cursor.h>`、`<wlr/util/log.h>`、`<math.h>`、`<stdlib.h>`、`<string.h>`、`<wayland-server-core.h>`。

实现内容（本任务先落地结构，动画/光标细节由后续任务完善）：

- `#define MAGNIFIER_ANIM_MS 100.0`
- `#define MAGNIFIER_EPS 0.0005`
- 模块状态 `struct woodland_magnifier { struct woodland_server *server; bool enabled; int step; bool animate; double zoom; double target; double from; int64_t started_ms; bool animating; struct woodland_output *zoom_output; double view_x; double view_y; double anchor_x; double anchor_y; }`，全局 `static struct woodland_magnifier g_magnifier;`
- 内部 `static struct woodland_magnifier *magnifier(struct woodland_server *server)` 判空并返回 `&g_magnifier`（server 为 NULL 时返回 NULL）。
- 内部 `static int64_t now_mono_ms(void)`：`clock_gettime(CLOCK_MONOTONIC)` 换算 ms。
- 内部 `static double clampd(double v, double lo, double hi)`：`v < lo ? lo : (v > hi ? hi : v)`。
- 内部 `static double ease_out_cubic(double t)`：`1 - (1-t)^3`（t 先夹到 [0,1]）。
- `woodland_magnifier_init`：`memset(&g_magnifier, 0, ...)`，`g_magnifier.server = server`，`step = WOODLAND_MAGNIFIER_STEP_DEFAULT`，`animate = true`，`zoom = target = 1.0`。
- `woodland_magnifier_finish`：若有 `zoom_output`，走 `woodland_magnifier_output_destroyed`；`memset` 清空并置 `server = NULL`。
- `woodland_magnifier_apply_config`：`step` 夹到 `[25,400]`；`animate` 直接覆盖；不打断 `animating`。
- `woodland_magnifier_output_destroyed`：若 `zoom_output == output` 则置 NULL 并记录 trace `woodland_trace_add("magnifier", 0, "output destroyed")`。
- 状态 getter：`active` 返回 `enabled`；`current_zoom` 返回 `zoom`；`target_zoom` 返回 `target`；`step` / `animate` 直接返回字段（server NULL 时返回默认/安全值）。

`woodland_magnifier_zoom` 与 `woodland_magnifier_close` 本任务先实现**无动画的立即跳变**（`zoom = target`、`animating = false`），动画在任务 3 接入：zoom 时 `target = clampd(target + direction * step/100.0, 1.0, 16.0)`，等于旧 target 则 return；close 时 `target = 1.0`；`enabled` 在 `target > 1.0` 时为 true。多输出切换/视野计算本任务先留 `TODO`，由任务 4 补齐。

- [ ] **步骤 3：创建 `src/magnifier/meson.build`**

```meson
magnifier_lib = static_library('woodland-magnifier', 'magnifier.c',
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server],
  link_with: [trace_lib])
```

- [ ] **步骤 4：接线 `src/meson.build` 与 `src/server/meson.build`**

`src/meson.build` 在 `subdir('output')` 行之后、`subdir('cursor')` 之前插入 `subdir('magnifier')`；`src/server/meson.build` 的 `server_lib` `link_with` 列表加入 `magnifier_lib`。

- [ ] **步骤 5：编译验证**

运行：`meson compile -C build`
预期：编译通过（含 `-Werror`），无未使用函数/符号告警。

- [ ] **步骤 6：Commit**

```bash
git add include/magnifier.h src/magnifier/magnifier.c src/magnifier/meson.build src/meson.build src/server/meson.build
git commit -m "feat(magnifier): add magnifier module skeleton"
```

---

### 任务 2：`[a11y]` 配置段与运行时接入

**文件：**
- 修改：`include/woodland_config.h`（新增 `struct woodland_config_a11y` 与 `struct woodland_config` 字段）
- 修改：`src/config/config.c`（默认值 + `[a11y]` 解析 + JSON 导出）
- 修改：`src/config/apply.c`（新增 apply 分支）
- 修改：`src/server/server.c`（init 时 `woodland_magnifier_init`，finish 时逆序 `finish`）
- 修改：`src/output/output.c`（销毁路径调用 `woodland_magnifier_output_destroyed`）
- 修改：`src/config/meson.build`（link_with 加 `magnifier_lib`）
- 测试：`tests/unit/test_config.c`

- [ ] **步骤 1：编写失败测试（config 解析）**

在 `tests/unit/test_config.c` 的 `test_parse_valid_toml` 的 TOML 字符串里加入：

```toml
[a11y]
magnifier_step = 150
magnifier_animate = false
```

在断言区加入：

```c
assert(cfg->a11y.magnifier_step == 150);
assert(!cfg->a11y.magnifier_animate);
```

再在默认值测试里加入：

```c
assert(cfg->a11y.magnifier_step == WOODLAND_MAGNIFIER_STEP_DEFAULT);
assert(cfg->a11y.magnifier_animate);
```

并在 `tests/unit/meson.build` 的 `test_config` 的 `link_with` 里加 `magnifier_lib`。

- [ ] **步骤 2：运行测试验证失败**

运行：`meson test -C build --suite quick test_config`
预期：编译失败（`struct woodland_config` 无 `a11y` 成员）。

- [ ] **步骤 3：在 `include/woodland_config.h` 增加 a11y 结构**

在 `struct woodland_config_xwayland` 之后（或 cursor 附近）新增：

```c
struct woodland_config_a11y {
    int32_t magnifier_step;      /* [a11y] magnifier_step，25..400，默认 100（%） */
    bool magnifier_animate;      /* [a11y] magnifier_animate，默认 true */
};
```

在 `struct woodland_config` 里新增字段 `struct woodland_config_a11y a11y;`（放在 `xwayland` 之后），并在头文件顶部 include `magnifier.h` 以引用步进常量（或直接把常量写进 woodland_config.h 并在 magnifier.h 复用它——本计划选择 include magnifier.h，`WOODLAND_MAGNIFIER_STEP_DEFAULT` 等由 magnifier.h 提供）。

- [ ] **步骤 4：默认值与解析（`src/config/config.c`）**

`woodland_config_default_init` 中：

```c
config->a11y.magnifier_step = WOODLAND_MAGNIFIER_STEP_DEFAULT;
config->a11y.magnifier_animate = true;
```

`woodland_config_parse_string` 中解析 `[a11y]`：

```c
const struct toml_table *a11y = toml_find_table(doc, "a11y");
if (a11y) {
    int64_t step = toml_get_int(a11y, "magnifier_step", cfg->a11y.magnifier_step);
    if (step >= WOODLAND_MAGNIFIER_STEP_MIN && step <= WOODLAND_MAGNIFIER_STEP_MAX) {
        cfg->a11y.magnifier_step = (int32_t)step;
    }
    cfg->a11y.magnifier_animate =
        toml_get_bool(a11y, "magnifier_animate", cfg->a11y.magnifier_animate);
}
```

`woodland_config_dump_json` 中在 xwayland 段后追加：

```c
woodland_json_obj_key(&root, "a11y");
struct woodland_json_obj ao;
woodland_json_obj_open(&ao, out);
woodland_json_obj_int(&ao, "magnifier_step", config->a11y.magnifier_step);
woodland_json_obj_bool(&ao, "magnifier_animate", config->a11y.magnifier_animate);
woodland_json_obj_close(&ao);
```

- [ ] **步骤 5：apply 接入（`src/config/apply.c`）**

在 `woodland_config_apply` 中 effects/xwayland 分支之后、trace 之前，加入：

```c
bool a11y_changed = !old_config ||
    (new_config->a11y.magnifier_step != old_config->a11y.magnifier_step) ||
    (new_config->a11y.magnifier_animate != old_config->a11y.magnifier_animate);
...
if (a11y_changed) {
    woodland_magnifier_apply_config(server, new_config->a11y.magnifier_step,
                                    new_config->a11y.magnifier_animate);
}
```

（apply.c 顶部补 `#include "magnifier.h"`。）

- [ ] **步骤 6：server 生命周期（`src/server/server.c`）**

`woodland_server_init` 在 `woodland_output_init` 成功后调用 `woodland_magnifier_init(server)`；`woodland_server_finish` 在 `woodland_output_finish(server)` **之前**调用 `woodland_magnifier_finish(server)`。顶部补 `#include "magnifier.h"`。

- [ ] **步骤 7：输出销毁钩子（`src/output/output.c`）**

在输出销毁路径中、`free(output)` 之前调用 `woodland_magnifier_output_destroyed(server, output)`（server 从 `output->server` 取）；顶部补 `#include "magnifier.h"`。

- [ ] **步骤 8：链接接线（`src/config/meson.build`）**

`config_lib` 的 `link_with` 增加 `magnifier_lib`（若 config_lib 已有 link_with 列表则追加）。

- [ ] **步骤 9：运行测试验证通过**

运行：`meson compile -C build && meson test -C build --suite quick test_config`
预期：PASS。

- [ ] **步骤 10：Commit**

```bash
git add include/woodland_config.h src/config/config.c src/config/apply.c src/config/meson.build src/server/server.c src/output/output.c tests/unit/test_config.c tests/unit/meson.build
git commit -m "feat(magnifier): add [a11y] config and runtime wiring"
```

---

### 任务 3：平滑 tween 与缩放核心

**文件：**
- 修改：`src/magnifier/magnifier.c`
- 测试：`tests/unit/test_magnifier.c`
- 修改：`tests/unit/meson.build`

- [ ] **步骤 1：编写失败测试**

`tests/unit/test_magnifier.c`：用栈上 `struct woodland_server server = {0};` 初始化 `wl_list_init(&server.outputs)`，调 `woodland_magnifier_init(&server)`，然后验证：

1. `magnifier_active(&server)` 初始 false、`current_zoom == 1.0`。
2. `woodland_magnifier_apply_config(&server, 400, false)` 之后 `step()==400`、`animate()==false`。
3. `woodland_magnifier_apply_config(&server, 10, true)` 之后 `step()==WOODLAND_MAGNIFIER_STEP_MIN`（越界夹到下限）。
4. `woodland_magnifier_zoom(&server, +1)` 在 `animate=false` 下立即 `current_zoom==2.0 && active()`。
5. 连续 `zoom(+1)` 到上限后 `current_zoom==16.0`（clamp）。
6. `woodland_magnifier_zoom(&server, -1)` 到 `current_zoom < 1.0 + MAGNIFIER_EPS` 时 `!active()` 且 `current_zoom==1.0`。
7. `woodland_magnifier_close(&server)` 后 `!active() && current_zoom==1.0`。

不涉及真实 wlr_output / 动画帧：本任务测试聚焦纯状态机；tween 的数学（`ease_out_cubic` 边界）用 `current_zoom` 在 `animate=false` 下的取值间接覆盖。

- [ ] **步骤 2：运行测试验证失败**

运行：`meson test -C build --suite quick test_magnifier`
预期：FAIL（目标不存在 / 符号未定义）。

- [ ] **步骤 3：实现 tween 状态推进**

在 `src/magnifier/magnifier.c` 里实现（模块状态见任务 1）：

- `woodland_magnifier_zoom(server, direction)`：
  - `struct woodland_magnifier *m = magnifier(server); if (!m) return;`
  - `double step = m->step / 100.0;`
  - `double next = clampd(m->target + direction * step, 1.0, WOODLAND_MAGNIFIER_ZOOM_MAX);`
  - `if (fabs(next - m->target) < MAGNIFIER_EPS) return;`
  - 若 `!m->enabled && next > 1.0`：进入开启路径——`m->enabled = true;`（视野锚定细节在任务 4）。
  - `m->target = next; m->from = m->zoom;`
  - 若 `m->animate`：`m->started_ms = now_mono_ms(); m->animating = true;` 并 `wlr_output_schedule_frame(当前输出)`（当前输出查找函数先返回第一个启用输出，任务 4 完善）；否则 `m->zoom = m->target; m->animating = false;`。
  - `if (m->zoom <= 1.0 + MAGNIFIER_EPS && m->target <= 1.0 + MAGNIFIER_EPS) { m->enabled = false; m->zoom = 1.0; m->zoom_output = NULL; }`
- `woodland_magnifier_close(server)`：`m->target = 1.0; m->from = m->zoom;` 走与 zoom 相同的动画/立即分支；动画结束后置 `enabled=false`。
- 内部 `static bool magnifier_advance(struct woodland_magnifier *m)`：
  - 若 `!m->animating` 返回 false。
  - `double elapsed = (now_mono_ms() - m->started_ms) / MAGNIFIER_ANIM_MS;`
  - `double t = clampd(elapsed, 0.0, 1.0); double p = ease_out_cubic(t);`
  - `m->zoom = m->from + (m->target - m->from) * p;`
  - `if (elapsed >= 1.0) { m->zoom = m->target; m->animating = false; if (m->zoom <= 1.0 + MAGNIFIER_EPS) { m->zoom = 1.0; m->enabled = false; m->zoom_output = NULL; } }`
  - 返回 true。

本任务先不接 frame 事件，仅让数学函数存在并被状态机使用；任务 4 把 `magnifier_advance` 挂到 frame 事件。

- [ ] **步骤 4：运行测试验证通过**

运行：`meson compile -C build && meson test -C build --suite quick test_magnifier`
预期：PASS。

- [ ] **步骤 5：Commit**

```bash
git add src/magnifier/magnifier.c tests/unit/test_magnifier.c tests/unit/meson.build
git commit -m "feat(magnifier): add zoom tween state machine"
```

---

### 任务 4：frame 驱动动画与视野/光标跟随

**文件：**
- 修改：`src/magnifier/magnifier.c`
- 修改：`src/output/output.c`（frame handler 每帧调用 `woodland_magnifier_tick`，并暴露 `woodland_magnifier_schedule` 到 output commit）
- 修改：`include/magnifier.h`（新增 `tick` / 内部辅助声明）
- 测试：`tests/unit/test_magnifier.c`（补真实输出路径）

- [ ] **步骤 1：新增 `woodland_magnifier_tick` 声明**

`include/magnifier.h` 增补：

```c
/* output frame handler 每帧调用：推进 tween，动画中返回 true */
bool woodland_magnifier_tick(struct woodland_server *server);
/* 视野/光标已变后请求当前输出再出一帧 */
void woodland_magnifier_schedule(struct woodland_server *server);
```

- [ ] **步骤 2：实现视野计算与光标跟随（`magnifier.c`）**

内部辅助：

- `static struct woodland_output *magnifier_cursor_output(struct woodland_server *server)`：遍历 `server->outputs`，用 `wlr_output_layout_output_at(server->output_layout, server->cursor->x, server->cursor->y)` 找光标所在输出；找不到取第一个 enabled 输出；都没有返回 NULL。
- `static struct wlr_box output_box(struct woodland_output *output)`：用 `wlr_output_layout_get_box(server->output_layout, output->wlr_output)` 得到布局坐标盒。
- `static double output_base_scale(struct woodland_output *output)`：`output->wlr_output->scale / m->zoom`（放大占用 scale 期间，`wlr_output->scale == base_scale × zoom`；未放大时等于 `wlr_output->scale`）。
- `static void magnifier_apply(struct woodland_magnifier *m)`：
  - 找到 `out = magnifier_cursor_output(server)`。
  - 对每个输出 `o`：若 `o != out`，把它恢复：`wlr_scene_output_set_position(o->scene_output, base_box.x, base_box.y)`（base_box 为 layout box 位置，即普通状态下的 scene_output 位置）；若其 `wlr_output->scale` 仍是放大值则提交恢复 scale；并 `move_output_cursors(o, cursor->x - box.x, cursor->y - box.y)`。
  - 对 `out`：计算 `view_w = box.width / zoom`、`view_h = box.height / zoom`；`view_x/y` 以光标夹取（vela 语义）：`view_x = clampd(view_x, cursor->x - view_w, cursor->x)`，再 `clampd(view_x, box.x, box.x + box.width - view_w)`（y 同理）。
  - `wlr_scene_output_set_position(out->scene_output, (int)round(view_x), (int)round(view_y))`。
  - `out->wlr_output->scale = base_scale * zoom`（直接写字段）。
  - `move_output_cursors(out, (cursor->x - view_x) * zoom, (cursor->y - view_y) * zoom)`。
  - `wlr_damage_ring_add_whole(&out->scene_output->damage_ring)`。
  - `wlr_output_schedule_frame(out->wlr_output)`。
- `move_output_cursors(output, x, y)`：遍历 `output->wlr_output->cursors` 调 `wlr_output_cursor_move(c, x, y)`；若链表空（失焦）则 `wlr_output_lock_software_cursors(output->wlr_output, true)`。
- `magnifier_apply` 每次进入都先按 base_box 同步各输出 scene_output 位置，避免纯位移（`wlr-randr --pos`）后放大镜用陈旧坐标。

在 `woodland_magnifier_zoom`/`close` 里：当 `animate == false` 时立即 `zoom = target` 后调用 `magnifier_apply(m)`；当 `animate == true` 时调用 `magnifier_schedule(server)` 起帧。

- [ ] **步骤 3：实现 `tick` 与 `schedule`**

`woodland_magnifier_schedule(server)`：`magnifier_apply(m)` 后 `wlr_output_schedule_frame(...)`（若 `m->animating`）。

`woodland_magnifier_tick(server)`：

```c
if (!m || !m->animating) return false;
magnifier_advance(m);
magnifier_apply(m);
return m->animating;
```

其中 `magnifier_advance` 即任务 3 的推进函数；每帧都调 `magnifier_apply` 使视野随 zoom 同步收敛。

- [ ] **步骤 4：output frame 每帧 tick（`src/output/output.c`）**

`handle_frame` 开头（session 守卫之后）加：

```c
woodland_magnifier_tick(output->server);
```

顶部补 `#include "magnifier.h"`。

- [ ] **步骤 5：运行测试验证通过（headless 骨架）**

`test_magnifier.c` 扩展：用 `test_server_init` 建 headless 输出与 cursor（见 tests/unit/harness.h），然后：

- 把光标 warp 到输出中心（`wlr_cursor_warp(server.cursor, NULL, cx, cy)`）。
- `woodland_magnifier_zoom(&server, +1)` 且 `animate=false`：断言 `out->scene_output->x/y` 为视野左上角（`(int)round(cx - box.width/2.0/zoom)` 量级）、`out->wlr_output->scale == base_scale * 2.0`。
- `woodland_magnifier_zoom(&server, -1)` 回 1.0：断言 `out->scene_output` 位置回到 base_box、scale 回到 base_scale。

运行：`meson compile -C build && meson test -C build --suite quick test_magnifier`
预期：PASS。

- [ ] **步骤 6：Commit**

```bash
git add include/magnifier.h src/magnifier/magnifier.c src/output/output.c tests/unit/test_magnifier.c
git commit -m "feat(magnifier): frame-driven tween with viewport and cursor follow"
```

---

### 任务 5：内置键位与 seat 转发

**文件：**
- 修改：`src/seat/seat.c`（按键分发，magnifier 优先于协议绑定）
- 修改：`src/seat/meson.build`（link_with 加 `magnifier_lib`）
- 测试：`tests/unit/test_seat.c`（如需）与 `tests/unit/meson.build`

- [ ] **步骤 1：按键判定辅助（`seat.c`）**

在 `keyboard_handle_key` 中，`modifiers` 计算之后、锁屏判定之前，插入 magnifier 分支。需要：

- `#include "magnifier.h"`（seat.c 顶部）。
- 用 `xkb_state_mod_name_is_active(wlr_keyboard->xkb_state, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_DEPRESSED)` 判定 Win 是否按下（比 `WLR_MODIFIER_LOGO` 位更贴合 xkb 状态）。
- 只处理 `WL_KEYBOARD_KEY_STATE_PRESSED`：`XKB_KEY_plus` / `XKB_KEY_KP_Add` → `woodland_magnifier_zoom(server, +1)`；`XKB_KEY_minus` / `XKB_KEY_KP_Subtract` → `woodland_magnifier_zoom(server, -1)`；`XKB_KEY_Escape` → `woodland_magnifier_close(server)`。
- 命中后 `seat_swallow_key_press(server, event->keycode); return;`（与 VT/快捷键同套孤儿 release 语义）。

- [ ] **步骤 2：链接 `magnifier_lib`（`src/seat/meson.build`）**

`seat_lib` 的 `link_with` 追加 `magnifier_lib`。

- [ ] **步骤 3：编译验证**

运行：`meson compile -C build`
预期：PASS（无未使用告警）。

- [ ] **步骤 4：Commit**

```bash
git add src/seat/seat.c src/seat/meson.build
git commit -m "feat(magnifier): wire Win+Plus/Minus/Escape in seat"
```

---

### 任务 6：shortcutd 默认键位（Meta+Plus/Minus/Esc）

**文件：**
- 修改：`src/shortcutd/config.c`（默认表加三条 action 条目）
- 修改：`src/protocol/shortcut.c`（`shortcut_build_request` 增加 zoom_in/out/reset 映射）
- 测试：`tests/unit/test_shortcutd_config.c`、`tests/unit/test_shortcut.c`（如有）

- [ ] **步骤 1：编写失败测试**

在 `tests/unit/test_shortcutd_config.c`（或对应配置测试）中构造默认配置并断言：

```c
assert(wsd_action_from_name("zoom_in", &a));
assert(wsd_action_from_name("zoom_out", &a));
assert(wsd_action_from_name("zoom_reset", &a));
```

并验证默认表里存在 `Meta+Plus`、`Meta+Minus`、`Meta+Esc`（用 `wsd_config_has_key` 或遍历 `wsd_defaults`）。

- [ ] **步骤 2：运行测试验证失败**

运行：`meson test -C build --suite quick test_shortcutd_config`
预期：FAIL。

- [ ] **步骤 3：shortcutd 默认表加条目（`src/shortcutd/config.c`）**

在 `wsd_defaults` 数组里（窗口/工作区之后、音量之前）加入：

```c
{"Meta+Plus", WSD_FLAG_PRESS, WSD_ACTION_ZOOM_IN, NULL},
{"Meta+Minus", WSD_FLAG_PRESS, WSD_ACTION_ZOOM_OUT, NULL},
{"Meta+Esc", WSD_FLAG_PRESS, WSD_ACTION_ZOOM_RESET, NULL},
```

（`WSD_ACTION_ZOOM_*` 枚举已存在，值为 40/41/42。）

- [ ] **步骤 4：shortcut 协议映射 zoom（`src/protocol/shortcut.c`）**

`shortcut_build_request` 的 switch 中，`TREELAND_SHORTCUT_MANAGER_V3_ACTION_TASKSWITCH_SAMEAPP_PREV` 之后、`default` 之前加入：

```c
case TREELAND_SHORTCUT_MANAGER_V3_ACTION_ZOOM_IN:
    req->action = WOODLAND_ACTION_MAGNIFIER_ZOOM_IN;
    return true;
case TREELAND_SHORTCUT_MANAGER_V3_ACTION_ZOOM_OUT:
    req->action = WOODLAND_ACTION_MAGNIFIER_ZOOM_OUT;
    return true;
case TREELAND_SHORTCUT_MANAGER_V3_ACTION_ZOOM_RESET:
    req->action = WOODLAND_ACTION_MAGNIFIER_RESET;
    return true;
```

（`WOODLAND_ACTION_MAGNIFIER_*` 由任务 7 的 action 层新增；若任务 7 尚未落地，本步骤先只写 `shortcut_build_request` 的 case 分支，等任务 7 定义枚举后编译。）

- [ ] **步骤 5：运行测试验证通过**

运行：`meson compile -C build && meson test -C build --suite quick test_shortcutd_config`
预期：PASS。

- [ ] **步骤 6：Commit**

```bash
git add src/shortcutd/config.c src/protocol/shortcut.c tests/unit/test_shortcutd_config.c
git commit -m "feat(magnifier): add Meta+Plus/Minus/Esc shortcutd defaults"
```

---

### 任务 7：action 层与 compositor-action / wctl 接入

**文件：**
- 修改：`include/action.h`（新增三个动作枚举）
- 修改：`src/shell/action.c`（或 action 实现所在文件——用 `grep woodland_action_run src/` 定位）执行分支
- 修改：`src/protocol/compositor_action.c`（zoom_in/out/reset 真接线）
- 修改：`src/ipc/ctl.c`（`magnifier` / `zoom` 写命令）
- 修改：`include/protocol.h`（如需导出 zoom 状态）
- 测试：`tests/unit/test_compositor_action.c`

- [ ] **步骤 1：定位 action 实现文件**

运行：`grep -rn "woodland_action_run" src/ --include=*.c`
预期：找到 `src/shell/action.c`（若在别的文件，本任务相应调整路径）。

- [ ] **步骤 2：action 枚举与执行**

`include/action.h` 的 `enum woodland_action` 末尾（`WOODLAND_ACTION_WINDOW_SWITCHER` 之后）加入：

```c
    /* 无障碍缩放（magnifier） */
    WOODLAND_ACTION_MAGNIFIER_ZOOM_IN,
    WOODLAND_ACTION_MAGNIFIER_ZOOM_OUT,
    WOODLAND_ACTION_MAGNIFIER_RESET,
```

action 实现文件里，`woodland_action_run` 的 switch 加入：

```c
    case WOODLAND_ACTION_MAGNIFIER_ZOOM_IN:
        woodland_magnifier_zoom(server, +1);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_MAGNIFIER_ZOOM_OUT:
        woodland_magnifier_zoom(server, -1);
        return WOODLAND_ACTION_OK;
    case WOODLAND_ACTION_MAGNIFIER_RESET:
        woodland_magnifier_close(server);
        return WOODLAND_ACTION_OK;
```

（顶部补 `#include "magnifier.h"`。）

- [ ] **步骤 3：compositor-action 真接线（`src/protocol/compositor_action.c`）**

`woodland_protocol_action_classify` 对 19/20/21 返回新的 `WOODLAND_PROTO_ACTION_ZOOM` 类（`include/protocol.h` 增枚举）；`action_handle_trigger` 的 switch 对该类映射到 action 层的 `WOODLAND_ACTION_MAGNIFIER_*`，outcome 用新 `OUTCOME_ZOOM`（outcome_names 表加 `"zoom"`）。移除 `unsupported_names` 里对应三条，并同步 `ACTION_UNSUPPORTED_MIN` 从 19 改为 22（`TOGGLE_FPS_DISPLAY`）。

- [ ] **步骤 4：wctl 写命令（`src/ipc/ctl.c`）**

`ctl_docs` 追加：

```c
{"magnifier", "magnifier <in|out|reset|off>",
 "zoom in / out / reset the accessibility magnifier (same as Win+Plus/Minus/Esc)"},
{"zoom", "zoom <in|out|reset|off>", "alias for magnifier"},
```

`woodland_ipc_ctl_dispatch` 里在 `show_desktop` 之后加入 `magnifier`/`zoom` 分发到新的 `ctl_magnifier`（解析第一个 token，`in`→`+1`、`out`→`-1`、`reset`/`off`→close；其余参数报错）。

- [ ] **步骤 5：测试**

`tests/unit/test_compositor_action.c` 扩展：

- `test_classify` 中 19/20/21 的期望改为 `WOODLAND_PROTO_ACTION_ZOOM`，22..30 仍为 UNSUPPORTED。
- 新增纯逻辑断言：`woodland_protocol_action_zoom_direction(action)`（若需要暴露方向解析）——可选，按实现最小化处理。

- [ ] **步骤 6：运行测试验证通过**

运行：`meson compile -C build && meson test -C build --suite quick test_compositor_action`
预期：PASS。

- [ ] **步骤 7：Commit**

```bash
git add include/action.h src/shell/action.c src/protocol/compositor_action.c src/ipc/ctl.c include/protocol.h tests/unit/test_compositor_action.c
git commit -m "feat(magnifier): wire compositor-action and wctl commands"
```

---

### 任务 8：wctl 只读查询与决策轨迹

**文件：**
- 修改：`src/ipc/commands.c`（`get_tree` 或新增 `get_magnifier` 只读命令）
- 修改：`src/ipc/inspect.c`（如需）
- 修改：`src/magnifier/magnifier.c`（轨迹埋点 `magnifier`）
- 修改：`include/trace.h`（权威标签清单加 `magnifier`）

- [ ] **步骤 1：trace 标签**

`include/trace.h` 的 what 权威清单注释与 `src/trace/trace.c` 注释中追加 `magnifier`。`magnifier.c` 的 zoom/open/close/output_destroyed 处用 `woodland_trace_add("magnifier", 0, "...")` 记录（detail 写 `from=.. target=.. zoom=.. animating=..` 决策依据）。

- [ ] **步骤 2：wctl 查询**

`src/ipc/commands.c` 的 `ipc_commands` 表新增：

```c
{"magnifier", "magnifier", "obj", "magnifier state: active, zoom, target, step, animate"}
```

handler 输出：

```json
{"active":bool,"zoom":double,"target":double,"step":int,"animate":bool}
```

（数值取 `woodland_magnifier_*` getter。）

- [ ] **步骤 3：编译验证**

运行：`meson compile -C build`
预期：PASS。

- [ ] **步骤 4：Commit**

```bash
git add src/ipc/commands.c src/magnifier/magnifier.c include/trace.h src/trace/trace.c
git commit -m "feat(magnifier): expose state via wctl and trace"
```

---

### 任务 9：冒烟测试与文档

**文件：**
- 创建：`tests/smoke/run_magnifier_smoke.sh`
- 修改：`tests/meson.build`（注册 smoke 测试）
- 修改：`docs/README.md`（或新增 `docs/magnifier.md` 并挂链接）
- 修改：`AGENTS.md` 模块分层表（加 `src/magnifier/` 行）与陷阱文档（可选）

- [ ] **步骤 1：冒烟脚本**

`tests/smoke/run_magnifier_smoke.sh`：

1. 起 headless woodland（复用 `run_headless.sh` 的模式，`WOODLAND_SHORTCUTD=off`）。
2. `wctl magnifier` 初始断言 `active=false, zoom=1.0`。
3. 通过 `--debug-ctl` 的 `wctl key` 注入 Win+Plus（真实虚拟键盘按键，linux keycode），`wctl wait` 等 `magnifier.active=true && magnifier.zoom>1.0`。
4. 注入 Win+Minus 到 `zoom<=1.0`，断言 `active=false`。
5. 若环境支持，`wctl screenshot --expect` 做一次像素烟测（可选，标记 SKIP 需按现有规范）。

脚本遵循现有 `tests/smoke/lib.sh` 的辅助函数与 SKIP 规范。

- [ ] **步骤 2：注册测试（`tests/meson.build`）**

在 smoke 测试段追加：

```meson
test('smoke-magnifier',
     find_program('sh'),
     args: [meson.current_source_dir() / 'smoke' / 'run_magnifier_smoke.sh',
            woodland_bin.full_path()],
     suite: ['smoke'],
     is_parallel: false)
```

- [ ] **步骤 3：运行冒烟**

运行：`meson test -C build --suite smoke smoke-magnifier --print-errorlogs`
预期：PASS（或按规范 SKIP 并说明原因）。

- [ ] **步骤 4：文档**

新建 `docs/magnifier.md`：设计（整屏重建、scale 字段技巧、frame 驱动 tween、光标跟随、多屏、direct scanout 禁用）、配置（`[a11y]`）、键位（Win+Plus/Minus/Esc + shortcutd + compositor-action + wctl）。`docs/README.md` 增链接。`AGENTS.md` 模块分层表加 `src/magnifier/` 一行（附该模块 `src/magnifier/AGENTS.md` 简短指南）。

- [ ] **步骤 5：Commit**

```bash
git add tests/smoke/run_magnifier_smoke.sh tests/meson.build docs/magnifier.md docs/README.md AGENTS.md src/magnifier/AGENTS.md
git commit -m "docs(magnifier): smoke test and design documentation"
```

---

### 任务 10：全量验证

**文件：** 无（仅验证）

- [ ] **步骤 1：双构建验证**

运行：`./tools/verify.sh`
预期：effects 与 no-effects 两套构建均通过，无 `-Werror` 告警。

- [ ] **步骤 2：分层检查**

运行：`./tools/check-layering.sh`
预期：`layering check passed`。

- [ ] **步骤 3：全量测试**

运行：`meson test -C build --print-errorlogs`
预期：全部 PASS 或按规范 SKIP。

- [ ] **步骤 4：Commit（如有验证后修正）**

```bash
git add -A
git commit -m "test(magnifier): full verification pass"
```
