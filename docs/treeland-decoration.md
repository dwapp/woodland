# treeland-decoration-unstable-v1 支持设计规格

> 日期：2026-11-05（2026-12-27 更新至代码现状）
> 状态：已实现（协议语义完整；支持 `xdg_toplevel` SSD、`layer-shell` 与
> `xdg_popup`；CSD 窗口忽略渲染；圆角、阴影及 layer/popup 边框在 `-Deffects=enabled`
> 下由 `[effects] enabled` 控制，见 §4）
> 参考实现：treeland `src/modules/decoration/decorationmanagerinterfacev1.cpp`
> （Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only）
> 协议定义：`treeland-protocols/public/treeland-decoration-unstable-v1.xml`（MIT）

## 1. 背景与目标

treeland 生态里，客户端（尤其是 dde-shell 系的标题栏、面板、启动器与弹出菜单实现）
会通过 `treeland_decoration_manager_v1` 拿一个 per-surface 的
`treeland_decoration_context_v1`，按表面微调**合成器画的**装饰：圆角、阴影、边框、
标题栏可见性。toplevel 典型用法是"半 CSD 半 SSD"——保留合成器的边框/圆角/阴影，
把标题栏藏掉，自己在窗口内容里画一条；layer surface 与 xdg popup 则按需显式启用
圆角、外描边与阴影（默认保持直角、无边框、无阴影，与 treeland
`docs/window-decoration-matrix.md` 对齐）。

woodland 的目标是协议兼容 treeland 生态，所以这个协议必须接。本项目已有的
SSD（`src/ssd/`）覆盖 toplevel 的边框（scene rect 宽度 + 颜色）与标题栏
（`include/ssd.h` 的边距/命中/排版都从 `ssd_titlebar_height()` 派生）；圆角、阴影
以及 layer/popup 的无标题栏装饰由 `src/effect/effect.c` 基于 scenefx 渲染。

## 2. 非目标（显式砍掉）

- **不改装饰模式**。CSD/SSD 的协商归 xdg-decoration（`src/shell/shell.c` 的
  `deco_apply_mode`），本协议只调"已决定的 SSD 长什么样"。平铺布局会强制协商
  为 SERVER_SIDE 且不创建 SSD，见 [layout-ops.md](layout-ops.md#6-平铺装饰与协议协商)；
  此时本协议的 per-view 覆盖值仍保留，但不产生 SSD 节点。
- **CSD 窗口不渲染**。未协商到 `SERVER_SIDE` 的 toplevel（`woodland_view_uses_csd()`）
  上 `set_*` 值照记，但边框、标题栏、圆角、阴影一律不画，且 `deco.rendered` 为空。
- **浮动窗口不改摆放几何；最大化/贴边窗口会重新贴合**。协议采用即时生效模型
  （无 pending/commit）。浮动窗口内容原点不动，边距变化只反映在 `woodland_view_outer_box()`；
  最大化/贴边窗口在标题栏显隐或边框宽度变化后，通过公开入口
  `woodland_view_refit_for_margin_change()` 重算外框与 `configure` 尺寸。
- **layer/popup 不改布局也不加交互区域**。外描边与阴影纯属视觉外扩，不改变
  layer surface 的 `exclusive_zone` / 锚点布局，不添加 resize 抓取区，并静默忽略
  `set_titlebar_mode`。
- **不新增配置项**。四个属性只来自协议，配置里的 `[decorations]` 仍是无覆盖
  时的默认值。
- 圆角与阴影都渲染（见 §4），但只由 `src/effect/effect.c` 画，仍不改几何。
- 不实现"每个窗口多套装饰"或动画过渡。

## 3. 数据模型

### 3.1 覆盖值放 view 上，不放 SSD 里

```c
/* include/ssd.h */
struct woodland_ssd_overrides {
    bool managed;              /* 有存活的 context（wctl 可见） */
    bool titlebar_set; bool titlebar_hidden;
    bool border_set;   int border_width; uint32_t border_rgba; /* 0xRRGGBBAA */
    bool corner_radius_set; int corner_radius;
    bool shadow_set;   int shadow_radius, shadow_dx, shadow_dy; uint32_t shadow_rgba;
};
```

`struct woodland_view` 里按值内嵌一份（`view->ssd_overrides`）。理由：

1. 客户端在 **map 之前**（甚至 xdg-decoration 协商之前）就会建 context 并发
   请求，而 SSD 对象要到 `woodland_view_map()` 才创建；放 view 上，SSD 创建
   时自然读到，都不用"补一次应用"。
2. `woodland_ssd_get_margins()` 在 map 之前就要能算（放置、X11 configure 都
   依赖它），它同样只能读 view。

`ssd.c` 里三个派生函数各读一处，其余全部自动跟随：

| 属性 | 读它的地方 | 效果 |
|---|---|---|
| `titlebar_hidden` | `ssd_titlebar_height()` | 边距 top 归零、标题栏/按钮/图标/文字全隐、命中区域消失 |
| `border_width` | `ssd_border_width()` | 边距、整框描边（外圆角 / 挖空区）、抓取宽度一起变 |
| `border_rgba` | `ssd_get_border_color()` | 激活/非激活同色（协议只给一个颜色） |
| `corner_radius` | `src/effect/effect.c` | buffer 与 SSD frame 的圆角（`[effects] enabled` 时生效） |
| `shadow_*` | `src/effect/effect.c` | 窗口底层 `wlr_scene_shadow` 节点（`[effects] enabled` 时生效） |

### 3.2 layer / popup 覆盖挂在 `wl_surface` addon 上

layer surface 与 `xdg_popup` 没有 SSD，也没有 `struct woodland_view`。`src/effect/effect.c`
用 `struct woodland_surface_deco`（含 `struct wlr_addon` 与 `struct woodland_ssd_overrides`）
挂在 `surface->addons` 上：

- **默认无装饰**：没有 addon 时保持直角、无边框、无阴影（不回退全局
  `[effects] corner_radius`，popup 也不继承父窗口）。
- **按几何框绘制**：边框与阴影落在挂于表面场景树最底层的专用 `deco_tree`
  （`node.data = &surface_deco_tree_tag`）内；单外框 `frame` rect 配 `clipped_region`
  挖空（外圆角 `R+b`、内圆角 `R`），`shadow` 始终沉于 `deco_tree` 最底，且整个
  `deco_tree` 始终位于 `blur` 节点下方。
- **严格角色隔离**：`decoration.c` 禁止 `wl_subsurface` 经
  `woodland_view_from_surface()` 穿透到父 toplevel，严格校验
  `woodland_view_surface(view) == ctx->surface`。

### 3.3 协议对象

```
woodland_proto_decoration
  ├ global: treeland_decoration_manager_v1
  └ contexts: [woodland_deco_context ...]
        ├ resource, surface
        ├ view（可为 NULL，惰性解析，严格校验顶层 surface 相等）
        ├ ov（暂存全部 set_* 覆盖值，role 就绪后整体回放）
        ├ surface_applied（是否已向 effect 模块下发 layer/popup 覆盖）
        ├ inert
        ├ surface_destroy 监听（wl_surface 消失 → inert）
        ├ surface_commit 监听（role 确定后回放一次即摘除）
        └ toplevel_destroy 监听（view 被 free 之前/之后 → 只清指针）
```

### 3.4 模块依赖

`protocol → ssd / effect / view(woodland_view_refit_for_margin_change)`，
**shell 不需要知道这个协议存在**。方向保持单向：协议写 `view->ssd_overrides` 或调用
`woodland_effect_surface_deco_set/clear()`，SSD/effect 各自读取。

## 4. 渲染能力与取舍

协议允许合成器"按自己的策略处理，并把越界值 clamp 到支持的上界"。woodland
的渲染能力是编译期固定的（`-Deffects` 决定 scenefx 是否参与链接，默认开启），
画不画再由 `[effects] enabled` 决定：

| `[effects] enabled` | 场景库 | 圆角 | 阴影 |
|---|---|---|---|
| `true`（默认） | scenefx 0.5（自带 fx_renderer） | 真画 | 真画 |
| `false` | 同一套 scenefx，只是不建节点 | 只记录 | 只记录 |

### 4.1 Surface 角色行为矩阵

| Surface 角色 | 默认状态 | 圆角 | 边框 | 阴影 | `set_titlebar_mode` | `context destroy` |
|---|---|---|---|---|---|---|
| `xdg_toplevel` / X11（SSD） | 配置/全局默认 | 支持 | 支持（进边距） | 支持 | 支持（改边距/命中） | 恢复边框/圆角/阴影，**保留标题栏模式** |
| `xdg_toplevel`（CSD / 未协商 SSD） | 客户端自绘 | 忽略（值照记） | 忽略（值照记） | 忽略（值照记） | 忽略（值照记） | 清 `managed` 与边框/圆角/阴影覆盖 |
| `layer-shell` | 直角、无边框、无阴影 | 支持（同步 blur） | 支持（外扩，不改排他区） | 支持（纯视觉外扩） | 静默忽略 | **完全撤销覆盖**，回到直角无框无阴影 |
| `xdg_popup` | 直角、无边框、无阴影（不继承父窗口） | 支持（按几何框同步 blur） | 支持（外扩，无 resize 区） | 支持（纯视觉外扩） | 静默忽略 | **完全撤销覆盖**，回到直角无框无阴影 |
| `wl_subsurface` | — | 静默忽略 | 静默忽略 | 静默忽略 | 静默忽略 | 不影响父窗口 |

### 4.2 渲染后端与细节

- **圆角**由 `src/effect/effect.c` 落到 scenefx：
  toplevel 内容用 `wlr_scene_buffer_set_corner_radii()`，SSD 用一整圈**圆角描边**
  （见下）。四角怎么分配见 `woodland_effect_corners()`：有标题栏 → 内容上角
  归 0（被标题栏盖住），标题栏自己圆上角；最大化/全屏 → 一律直角。
  半径只来自 `[effects] corner_radius` 或本协议的 per-view 覆盖（layer/popup 仅认
  协议覆盖，不回退全局配置），都 clamp 到 `WOODLAND_SSD_MAX_SIZE`；总开关关掉时按
  0 算。layer/popup 若同时启用 `ext-background-effect-v1` 模糊，blur 节点同步套用
  相同圆角（popup 按 `base->geometry` 计算贴边角）。

  SSD 与 layer/popup 边框都**不能**由四条 1px 细条拼：细条的宽/高只有 1px，圆角半径
  会被 scenefx 按尺寸 clamp 掉，角上要么没有线、要么留一个直角尖角。现在是一个
  覆盖整个外框的 `frame` rect：外圆角 `R+b`、标题栏上角 `R`，再用
  `clipped_region` 挖掉内框（内圆角 `R`），剩下的就是沿弧线等宽的描边。外半径比内半径
  大一个边框厚度才等宽，这条来自 swayfx `sway/desktop/transaction.c`；整框挖空的写法
  来自 mango `src/draw/text-node.c:rect_apply_border()`。`border_width == 0` 时直接
  禁用 `ssd->frame`（无 effects 时禁用四条边框 rect），避免重合挖空产生的渗边与无谓遍历。
  `wctl dump_scene` 的 rect 带 `corners` 与 `clip`（buffer 现也导出 `corners`），
  `smoke-decoration` 断言 `corners == [R+b]*4`、`clip.corners == [R]*4`、且没有残留的
  1px 细条。
- **阴影**由 `src/effect/effect.c` 落到 scenefx 的 `wlr_scene_shadow`：
  带窗口外框挖空区（`clipped_region`），半透明表面底下不画阴影。纯视觉层，
  不计入边距与摆放几何；toplevel 在全屏、最大化、贴边、CSD 或自带 CSD 边距时禁用。
- **参数校验**：越界半径/宽度（> `WOODLAND_SSD_MAX_SIZE`）或无效 `titlebar_mode`
  静默忽略。`shadow radius == 0` 或 `border width == 0` 时按协议忽略其余参数，不再
  校验颜色范围。
- **no-effects 构建（`-Deffects=disabled`）**：layer/popup 的边框、阴影与圆角仅记录
  不建节点（无 scenefx 渲染后端）；toplevel 的边框与标题栏仍照常由 `src/ssd/` 绘制。

"没画"这件事必须能看出来，所以开关两侧都不说谎：

- `wctl get_tree` 的 `deco.rendered` 只列真正改变画面的属性。CSD 窗口上恒为空 `[]`；
  SSD 窗口上特效开着且客户端设置了对应覆盖时列出
  `["border","titlebar","corner_radius","shadow"]`，关掉后或未启用特效构建时只剩
  `["border","titlebar"]`；
- `--trace` 的 `deco` 条目在总开关关掉时写 `recorded (effects disabled)`，
  开着不写这句（否则脚本会以为没生效）；
- 协议里的 `set_*` 完整校验（上界 1000、颜色 [0,255]），与开关无关。

## 5. 生命周期与错误

| 情形 | 行为 |
|---|---|
| `surface` 不属于请求方 | `invalid_surface`（`wl_display.error`） |
| 同一 surface 第二个 context | `already_used` |
| context 早于 role / map 创建 | 请求先暂存 `ctx->ov`，在 `surface->events.commit`（role 就绪即摘除）或下次请求时整体回放 |
| `wl_subsurface` | 严格按 surface 本身匹配，不穿透父窗口，静默忽略 |
| `wl_surface` 销毁 | context 变 inert，请求静默忽略 |
| 视图销毁（toplevel/xsurface destroy） | 只清 `ctx->view`，此后请求是空操作 |
| context `destroy`（toplevel） | 边框/圆角/阴影恢复默认，**标题栏模式保留**，并触发 `woodland_view_refit_for_margin_change()` |
| context `destroy`（layer / popup） | **完全撤销覆盖**（清 addon、毁 `deco_tree`、圆角归零并重算 blur） |

最后一条同 treeland 的取舍：标题栏可见性叠着 xdg-decoration 的协商结果，
context 销毁时盲目恢复会把客户端刚谈下来的 CSD 变成"又长出标题栏"。客户端想
回默认就再发一次 `set_titlebar_mode(show)`。

**关于视图指针的悬挂**：`context_handle_toplevel_destroy()` 与 woodland 自己的
销毁监听器挂在同一个 `wl_signal` 上，而后者注册得更早（`new_toplevel` 时），
所以走到本回调时 view 已经 free 了——回调里**不读 view**，只清指针并摘监听。
摘监听是必须的：信号所属对象正在销毁，留着就是悬挂链表节点。

## 6. 测试

- `tests/unit/test_ssd.c`：覆盖值与几何/命中的关系（隐藏标题栏后 top 只剩
  边框、边框宽度进边距、0 宽 + 隐藏 = 无装饰、最大化下两者叠加、恢复默认）。
- `tests/unit/test_effect.c`：纯函数断言，含 CSD 视图忽略 `treeland-decoration`
  圆角/阴影覆盖。
- `tests/smoke/run_deco_smoke.sh` + `tests/smoke/deco_probe.c`：真客户端 + 真
  合成器，用 `wctl get_tree` 与 `dump_scene`（含 buffer `corners`）断言默认、
  border、隐藏标题栏、半 CSD、零边框、圆角阴影、context 销毁保留标题栏、
  `already_used` 负例、CSD 窗口忽略渲染、layer 圆角/边框/阴影、无 context layer
  保持直角无装饰、layer 圆角同步模糊 + `titlebar` 忽略 + 销毁撤销、以及
  `xdg_popup` 圆角/边框 + 销毁撤销；最后断言 `self_check` 与 `deco` 轨迹。

冒烟里刻意 **不数像素**：隐藏标题栏的效果就是边距变化，`jq '.views[0].ssd.margins'`
比截图可靠，也不会因为字体渲染差异假失败。

`invalid_surface` 那条错误没有进冒烟：它要求"把别人家的 surface 传进来"，而
Wayland 的资源 id 是连接私有的，单个客户端构造不出这种请求（只有伪造/损坏的
客户端能触发），所以只做了代码路径，没有回归用例。

## 7. 验收标准（DoD）

1. `meson test -C build` 全绿，含 `ssd` / `effect` 单测与 `smoke-decoration`。
2. `wctl get_tree` 里能看到 `deco{managed,titlebar,border_width,border_rgba,
   corner_radius,shadow_*,rendered[]}`，CSD 窗口 `rendered` 为空。
3. `set_border(5,...)` 后 `ssd.margins` 从 `[1,33,1,1]` 变 `[5,37,5,5]`。
4. `set_titlebar_mode(hide)` 后 `ssd.margins == [1,1,1,1]`，且内容原点上方
   不再可拖动（单测断言命中为空）。
5. layer / popup 显式设置后渲染圆角/边框/阴影（blur 同步圆角），销毁 context 后
   完全撤销；未设置时保持直角无框无阴影。
6. 同一 surface 第二次 `get_decoration_context` 返回 `already_used`（error 0）。
7. `--self-check` 全程无失败项。
