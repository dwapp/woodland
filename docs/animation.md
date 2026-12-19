# 窗口动画与过渡系统设计

本文档定义 Woodland 的窗口动画/过渡系统：先按项目的轻量定位筛选"什么值得做"，
再给出"架构怎么落"的具体设计。当前阶段只产出文档与代码锚点，不落地实现。

参考实现：`reference/mango`（纯 C + wlroots + scenefx 薄封装）、`reference/umbriel`
（C++23 + in-tree `umbrielfx`）、`reference/kylin-wayland-compositor`（下称 KYWC，
纯 C、自研 scene 与 render pass）。

---

## 1. 背景与定位

`docs/background-effect.md` §8 已做过结论：Woodland 的特效渲染层面与 mango 基本齐平
（模糊、圆角、阴影、预模糊缓存都有），**真正的差距是没有任何窗口动画系统**——开场、
关闭、最大化、布局重排、工作区切换全是瞬间跳变。

但"补齐动画"不等于"照抄 mango/umbriel"。三大核心目标第一条是
"朴素特效（性能优先，克制简洁）"，所以本设计的第一性问题不是"如何做全"，而是
"哪些动画值得为它付出每帧重绘与一条新的状态机"。

衡量标准（三条，按优先级）：

1. **观感收益 / 成本比**：一次动画是否做得动（一屏全重绘）且用户真的看得见。
2. **不破坏现有不变量**：`view->presentation.mode`、`restore_geometry`、
   `apply_outer_geometry` 的唯一几何落点、selfcheck 断言都必须继续成立。
3. **静止零成本**：没有动画在跑时，不得比现在多提交一帧
   （`woodland_output_commit()` 的 `wlr_scene_output_needs_frame()` 门控不能被绕过）。

---

## 2. 非目标（明确不做）

这些在 mango/umbriel/KYWC 里都有，但在 Woodland 定位下不划算或风险过高，直接排除：

| 事项 | 为什么不入本期 |
| --- | --- |
| overview/曝光相机动画（多工作区缩放运行时重新排版、飞入飞出） | 需要整套"临时相机变换 + 全工作区同时可见"，会打破"一个 workspace 一棵 tree、非激活 set_enabled(false)"的核心结构；Woodland 已有 `multitask_view` 承担总览职能，另有入口，不抢 |
| 拖拽物理（带速度、惯性的甩动、橡皮筋回弹） | 交互期每帧几何都在变，物理模型与 `interactive.c` 的绝对定位语义冲突；且需连续采样指针速度，收益主要在"手感"，与"克制简洁"不符 |
| spring / 过冲用于平铺逻辑几何 | 平铺格子的 `logical` 几何是布局的唯一权威，过冲会让 window box 短暂超出格子，破坏 `layout_ops` 的边界不变量与 selfcheck |
| shader slot / 自定义着色器过渡 | 需要 scenefx 之外的自建 render pass（KYWC 的 `effect_chain` 那套），与"scenefx 只做模糊圆角阴影"的分层约定冲突 |
| layer-shell 图层动画（panel/dock 滑入滑出） | 协议方（quickshell/noctalia）自己就在动画；合成器再套一层会双重动画并抢 damage 预算 |
| scratchpad/对话框 dim、聚焦窗口背景压暗 | 非必需装饰，且全屏 dim 意味着每帧整屏混合，是该名单里最贵的一项 |
| 快照式关闭动画（关窗时保留画面继续淡出） | 上游 wlroots 0.21-dev 与 scenefx 0.5 **都没有** `wlr_scene_tree_snapshot`（mango 自研），需要自造一套 buffer 共享 + 节点克隆，且 rect/shadow/blur 的克隆都不可靠；一期不做，二期评估（见 §9.2） |

注意：这里的"不做"**只针对当期范围**。二期若要补，落点在 §9.2，不需要推翻本文的任何架构结论——`anim_layer` 的托管模型本来就是为快照预留的。

---

## 3. 值得做的清单（按优先级）

### P0：窗口开关的淡入淡出（opacity only）

- **观感收益最大、实现最便宜**：不改变任何几何，只改 alpha。
- 完整链路已存在：`wlr_scene_node_for_each_buffer()`（`wlr_scene.h:421`）遍历节点下
  全部 buffer，`wlr_scene_buffer_set_opacity()`（`:850`）逐 buffer 设值。仓库里
  `view_card.c:746`、`window_switcher.c:632` 已在用同款接口，不需要新依赖。
- 不需要快照：map 时从 0→1；unmap 时先不销毁场景树，1→0 结束后再走既有清理。
- 不叠乘 `[appearance] window_opacity`：上游 `treeland` 仅落盘并经 `treeland-appearance-v1`
  广播给客户端，不在合成器侧强行压低窗口 alpha；若只在动画期间叠乘，客户端重绘后内容会
  回到 1.0 而 SSD/特效仍停在低透明度。

### P1：几何补间（最大化/还原/平铺重排/贴边）

- 复用唯一几何落点 `woodland_view_apply_outer_geometry()`（`src/shell/placement.c:925`）。
- 只补间**外框**（x/y/w/h 一起插值），内容尺寸仍由 `woodland_view_request_size()`
  按动画末值一次性发给客户端——即"客户端只收到一次 configure，画面由合成器拉伸到中间值"。
  这样避免 60fps 的 configure 风暴，也避免 X11 与 xdg 两条路径产生不同的中途状态。
- 拉伸靠 scenefx 已有的 `wlr_scene_buffer_set_dest_size()`（`scenefx/types/wlr_scene.h:838`）
  逐 buffer 设置，与 `set_position` 在同一个 tick 里成对更新；不需要新接口。
- **全屏不参与补间**：全屏切到/切出直接跳变（`WOODLAND_VIEW_MODE_FULLSCREEN`），
  避免"全屏画面被逐帧拉伸"这种最刺眼的观感，也避开全屏自己那套 layer/top-layer
  可见性联动。

**修正（P1 实现时）**：一期只补间**位置**，尺寸在第一帧直接到目标值。原因：wlroots
`types/scene/surface.c` 在每次客户端提交时都会 `wlr_scene_buffer_set_dest_size()`，
客户端收到 configure 后立即提交新 buffer，合成器设的拉伸值第一帧就被覆盖；且 `dest_size`
只作用于 surface buffer，SSD 边框/标题栏、阴影、圆角描边不会跟着缩放，中途会错位。
尺寸拉伸移到二期；**默认路径不需要关窗快照**——直接每帧对实时 surface buffer 调
`wlr_scene_buffer_set_dest_size()`，客户端提交新 buffer 后自然顶替（见下方二期草案第 2 点）。
可选的 `wait_for_redraw`（冻结等重绘一次切换）路径例外：它复用的是
`src/shell/view_fade.c` 关窗快照同一套捕获能力（持有快照，而非实时 buffer），
只是生命周期不同——这条在下方草案第 4 点单独说明，不要和默认路径混为一谈。

**锚点**：一期位置补间按外框**左上角**对齐（起始偏移 = 旧左上角 − 新左上角）。尺寸跳变时
任何锚点都只是近似：左上角让最大化的标题栏连贯滑到顶部，代价是还原时小窗口先出现在工作区
左上角；中心对齐则把别扭挪到最大化一端。二期有了尺寸拉伸后改为中心（或标题栏）锚点。

**参考实现（供二期借鉴，未落地）**：

- **Hyprland**：位置与尺寸是两个独立的 `CAnimatedVariable<Vector2D>`（`pos`、`size`），
  各自维护 from/goal，每帧按同一条贝塞尔曲线插值（`value = begun + (goal - begun) * step`）。
  最大化/还原直接把两者的 from/to 设为旧/新几何，角点对齐是插值的自然结果，不单独维护锚点。
  开关窗的 popin 效果是例外：显式按窗口中心计算缩小矩形
  （`goal_pos = pos + (size - goal_size) / 2`），这是真正的中心锚定尺寸动画。
- **Mango**（dwm 式平铺，wlroots）：位置和尺寸用同一个 `wlr_box` 四元组
  （x/y/width/height）、同一个插值因子逐帧线性过渡，`resize()` 时
  `animainit_geom`（起点）= 变化前的渲染位置，终点 = 新 `geom`，一次插值四个分量一起算，
  不区分“先跳尺寸再滑位置”。开窗的 `ANIM_TYPE_ZOOM` 同样按中心显式计算初始矩形，
  与 Hyprland 的 popin 思路一致。
- 两者共同点：真正的尺寸拉伸都不是靠“锚点规则”算出来的，而是位置和尺寸各自（或打包）
  独立插值的副产品；唯独开窗/关窗这种“缩放出现”的场景会额外按中心显式构造起始矩形。
  对 Woodland 二期的启示：`woodland_view_anim_begin_geometry` 的 from/to 矩形结构可以
  直接套用，不需要新设计锚点字段——把现在只插值 x/y 扩展为同时插值 w/h 即可；
  真正的锚点需求只出现在类似开窗弹出的缩放效果上。

**二期设计草案（基于 Umbriel 的生产级实现，第 1/2/3/5 点已落地）**：

Umbriel（`reference/umbriel`）的方案比 Hyprland/Mango 更完整，直接给出可落地的结构。
实际配置表中保留了 `[animation.geometry]` 作为位置补间，新增 `[animation.geometry_resize]`
作为尺寸补间（默认继承 `[animation.geometry]`，可独立覆盖）：

1. **位置与尺寸拆成两条独立时间线**：对应它的 `[animation.windows_move]` /
   `[animation.windows_resize]`。两者可以不同曲线、不同开关，互不依赖——
   `windows_resize` 关闭时位置仍可补间，尺寸直接跳变（就是我们现在的 P1 状态）；
   反之也成立。落地时把 `woodland_view_anim_begin_geometry()` 拆成
   `anim_begin_position()` + `anim_begin_size()` 两个独立的 running/from/to/duration，
   而不是一个结构体里混着两套语义。
   **配置 schema 要跟着拆**：当前只有单个事件表 `[animation.geometry]`
   （`struct woodland_config_animation_event geometry` + 一次
   `anim_parse_event(doc, "animation.geometry", ...)` 调用，`src/config/config.c:547`），
   二期要拆成 `[animation.geometry_move]` / `[animation.geometry_resize]` 两个子表，
   各自独立的 `enabled`/`duration_ms`/`curve`，对应两次 `anim_parse_event` 调用和
   `struct woodland_config_animation` 里两个独立字段，而不是复用同一个 `geometry` 结构体。
2. **尺寸补间 = 拉伸"最新一帧内容"，不等客户端重绘**："A layout-sized view is
   presented at its animated size by stretching its latest committed buffer into
   the presented box (…croppedSourceBox…). There is no second layer: the
   client's redraw at its requested size replaces the stretched frame directly."
   落地上就是每帧用
   `wlr_scene_buffer_set_dest_size()` 把当前 surface buffer（不管是不是最新尺寸）
   往动画插值出的目标框里塞，客户端提交新 buffer 后下一帧自然顶替，不需要额外快照层——
   这与关窗淡出已经做好的快照（`src/shell/view_fade.c`）是两套不同的机制，互不依赖，
   §9.2 "与关窗快照共用能力"这个前提可以去掉了。
3. **装饰跟手**：SSD 边框/标题栏/阴影/圆角裁切框要跟着**尺寸时间线**的插值系数走
   （位置和尺寸拆开后不存在统一的 factor，装饰只认尺寸那条），不能只缩放 surface 内容——
   这是我们 P1 踩过的坑，二期必须显式处理。落点是 `ssd_layout()`（`src/ssd/ssd.c:697`），
   它是当前唯一的 SSD 几何入口：标题栏/按钮/图标已经是预渲染好的 `scene_buffer`
   （`wlr_scene_buffer_set_dest_size()` 固定像素大小，不是每帧用 Cairo/Pango 重新排版文字），
   所以“跟手”要做的是在动画期间把 `ssd_layout()` 的输入外框换成当前插值值，
   让这些既有 buffer 节点跟着重新定位/缩放，而不是重新渲染标题文字——
   成本模型和 Umbriel 直接重画 chrome 不同，不要在实现时才发现文字每帧重排的开销。
4. **可选的 `wait_for_redraw` 策略**：平铺重排这种多窗口场景，与其让每个窗口
   各自拉伸、中途互相穿插错位，不如冻结全部相关窗口在起始帧，等全部窗口都已按新尺寸
   提交后一帧切换到位，跳过过渡态。这个模式**和默认拉伸路径互斥、且需要持有的快照**，
   不是默认拉伸之外平白多出的开关：
   - Umbriel 里 `waitForRedraw` 只在对应的 `windows_resize` 动画**本身关闭**时生效
     （`waitsForClient(enabled)` 本质是 `waitForRedraw && !(animationEnabled && resizeEnabled)`，
     `src/config/config.h:898`）——它是“尺寸不插值时，怎么避免中间丑陋的裁切/拉伸旧帧”的
     兜底方案，不能和逐帧拉伸同时打开。放进 `[animation.geometry_resize]` 子表而不是
     顶层 `[animation.geometry]`。
   - 冻结用的不是实时 buffer，而是**持有的快照**，与关窗淡出同一类型
     （`captureHeldSnapshot()` 返回 `CloseSnapshotId`，`src/view/view_animation.cpp:1113`）——
     这条路径要复用 `view_fade.c` 的 buffer 捕获能力，不是“两者完全独立”。
   - **必须有超时上限**：Umbriel 用 `kRedrawWaitMs = 150.0`（`src/server/server.h:122`），
     超时后强制切换，没来得及重绘的窗口继续用旧帧拉伸追上——否则遇到卡顿或无响应的
     客户端会永久卡在起始帧。
   - **判断“已重绘”不能要求精确等于请求尺寸**：接受客户端自选尺寸（终端按整字符格调整、
     resize increment 对齐等），条件是“提交的 buffer 尺寸相对旧值发生了变化”或者
     “完全等于请求值”，两者满足其一即可（对应 `settleTiledSizeRequest()` 的
     `exact || changed` 判断，`src/view/view_animation.cpp:698`），而不是严格相等。
   - **新建窗口要一并延后出现**：冻结期间新开的窗口不能先出现在冻结画面上，
     需要对应 `deferTiledOpening()`（`src/view/view_animation.cpp:632`）的延后机制。
   - Umbriel 里鼠标拖拽缩放平铺窗口也会走这条 held-switch 路径
     （`Cursor::processResizeTile()`），这与第 5 点“Woodland 交互拖拽必须瞬时”
     是**主动的分歧**，不是照搬 Umbriel：Woodland 二期不打算让鼠标缩放走冻结模式。
5. **交互式拖拽缩放排除在外**：`View::presentsCommittedSize` 生效时（抓取过程中，
   或浮动窗口等待客户端应答时）完全不做拉伸，直接按真实提交内容的尺寸裁切显示，
   只有最大化/还原/平铺重排这类程序化变化才走拉伸动画——这和我们现有 P1
   "拖动过程中必须瞬时"的边界是一致的，二期不应该打破它。Umbriel 自己在鼠标拖拽
   缩放平铺窗口时会走第 4 点的 held-switch（见上），Woodland **不跟进这一条**，
   保持拖拽缩放全程瞬时，是相对 Umbriel 的主动简化，不是遗漏。
6. **收尾保证**：动画名义上结束时，如果客户端还没真正提交新尺寸的 buffer，
   继续拉伸旧内容直到真实 buffer 到位，而不是无条件在 duration 结束的那一刻
   切换显示——避免"动画走完但窗口内容还是旧的"的空窗。判断“到位”同样不要求精确
   等于目标尺寸，而是 configure serial 已确认 + buffer 尺寸相对旧值已变化（同第 4 点
   `settleTiledSizeRequest` 的 `exact || changed` 标准），接受终端这类自选尺寸的客户端
   （对应 Umbriel `completeLayoutMotion` 持有端点直到该条件满足）。

这六点里，1/2/3 是尺寸拉伸本身要做的，4/5/6 是容易漏掉、决定观感是否稳的边界情况。
建议落地顺序：先做 1+2+3（基本尺寸拉伸能跑），再补 6（收尾保证，避免 flaky），
4 和 5 可以放到验收打磨阶段。

### P2：最小化/还原的消失与出现

- 与 P0 同一条路径（`view_sync_scene_visibility` 控制 `set_enabled`），只是在
  disable 之前先跑一次 1→0；还原时 0→1 再 enable。
- `show_desktop` 复用最小化状态，因此自动搭车，不需要单独实现。

### P3：工作区切换的位移过渡（可选，默认关）

- 现状是 `src/workspace/workspace.c:622-640` 的裸开关：旧树 `set_enabled(false)`，
  新树 `set_enabled(true)`。
- 做法：切换时两棵树同时可见，各自给 `ws->tree->node` 一个水平位移补间，结束后
  再把旧树关掉。收益明显但成本最高（两屏同时绘制 + 全屏 damage），故默认关闭，
  且只给普通工作区切换用，不进 overview。

---

## 4. 架构设计

### 4.1 驱动模型：复用 output frame，不引入独立定时器

Woodland 已有唯一先例——放大镜（`docs/magnifier.md`）：用单调时钟的消逝时间算进度，
推进挂在 `wlr_output.events.frame` 上，无独立定时器。动画系统完全沿用：

```
wlr_output.events.frame
  └─ handle_frame()            src/output/output.c:191
       ├─ woodland_magnifier_tick_output()   现有
       ├─ woodland_animation_tick(server, output)   ← 新增，并列
       └─ woodland_output_commit()
            └─ if (!wlr_scene_output_needs_frame(...)) return true;   ← 静止零成本
```

关键约束（照抄 `woodland_magnifier_tick_output()` 的多输出守卫）：**一个 tween 只能被
一个 output 的 frame 推进**，否则同一进度会被多个输出各推一次，动画跑得越快输出越多。
动画自身记录"驱动输出"，其余输出的 frame 只负责把 damage 提交出去。

### 4.2 双几何：逻辑（目标）vs 渲染（当前值）

mango 的双几何与 KYWC 的三通道 mask 本质是同一件事：几何有两个值。Woodland 的最小
版本只需要在 view 上多一个结构：

```c
/* include/animation.h（拟） */
struct woodland_anim_geometry {
    struct wlr_box current;      /* 渲染用的外框，场景节点按它摆 */
    struct wlr_box from;         /* 起始值 */
    struct wlr_box target;       /* 目标值 = apply_outer_geometry 收到的那一个 */
    int64_t started_ms;
    uint32_t duration_ms;
    bool running;
};

struct woodland_anim_state {
    struct woodland_anim_geometry outer;   /* P1 */
    float opacity, opacity_from, opacity_target;  /* P0 / P2 */
    bool opacity_running;
    struct woodland_output *driver;        /* 谁在推进 tween */
};
```

实际实现时把 float/bool 字段收在一起省 padding，这里按可读性展开。

`woodland_view` 内嵌一个 `struct woodland_anim_state anim;`（按值内嵌，与
`view->effect` 同风格，避免额外分配与判空）。

**头文件归属（`check-layering.sh` 已核）**：`include/view.h` 会被 `shell/` 与
`protocol/` 同时包含，而 `LAYER_DIRS` 要求 `src/shell`、`src/protocol` 只能通过
`server` 钩子拿协议数据。所以 `include/animation.h` 必须是**纯数据结构头**：
只前向声明 `struct woodland_output`，不 include `woodland.h`、不 include 任何
项目内头，只允许 `<stdbool.h>`/`<stdint.h>` 与 wlroots 的 `output_layout.h`。
并且要把 `anim` **加进** `tools/check-layering.sh` 的 `LAYER_DIRS`
（`util ui trace anim output …`），让"`anim` 不碰协议"这条自动被守住，
否则新模块天然处于规则空白区。

**语义边界（硬规矩）**：`view->presentation.mode`、`restore_geometry`、
`workspace->layout` 记录的几何永远是**逻辑值**；`anim.outer.current` 只是渲染中间值，
任何"读窗口在哪"的代码（IPC `get_tree` 的 `outer`、selfcheck、贴边吸附、X11
configure 位置）都继续读逻辑值。这条不守，会出现"窗口在动画中途被 selfcheck 判为
错位"和"拖拽起点算错"两类连带 bug。

**修正（P1 实现时）**：仓库里没有独立存放的逻辑位置，`woodland_view_outer_box()`
等 60 余处直接读 `scene_tree->node.x/y`。因此不在 view 上另存逻辑几何，而是给窗口加一层
**`root_tree` 父节点**：`scene_tree` 挂在它下面，`node.x/y` 永远是逻辑值，读取方一处不改；
动画只改 `root_tree` 的偏移与各 buffer 的 `dest_size`。代价是“整体节点”操作（reparent、
raise/lower/place、set_enabled、父节点判断、销毁）必须改用 `woodland_view_root_node()`，
由 `tools/check-layering.sh` 的 grep 规则守住。输入命中测试与 popup 定位在动画期间跟随
渲染位置（点到的就是看到的）。X11 configure 读 `scene_tree->node.x/y`，天然是逻辑值，
§7 那条特殊处理不再需要。

### 4.3 几何落点：在 `apply_outer_geometry` 分叉

```c
void woodland_view_apply_outer_geometry(struct woodland_view *view, const struct wlr_box *box)
{
    /* 新增：逻辑值立刻记账，渲染值交给动画 */
    if (woodland_animation_should_animate(view, box)) {
        woodland_animation_begin_outer(view, box);  /* 内部从 current 起补间 */
        return;                                     /* 由 tick 逐帧调 _apply_now */
    }
    woodland_view_apply_outer_geometry_now(view, box);   /* 现有函数体，改名 */
}
```

`_now` 即当前实现原文（SSD margins 校正 → `set_position` → `request_size` →
`update_outputs`）。（已按 §4.2 修正）`_now` 只在开始时以目标值调用一次（逻辑位置与 configure 立即到位），tick 每帧只更新 `root_tree` 偏移与 `dest_size`，不再调 `_now`。

`begin_outer()` **不改任何既有几何记账**：`presentation.restore_geometry` 仍由既有的
`view_capture_restore_geometry()`（`src/shell/view_state.c`）在进入 MAXIMIZED 前抓取，
动画只消费它、不改它；`outer.target` 是动画自己的副本。这样"窗口该恢复到哪里"这类
既有语义在动画前后完全一致。

注意三点：

1. `shell_view_apply_geometry()`（`src/shell/view_state.c:126`，5 个调用点）是拖动期的
   直接落点，**不参与动画**。拖动/取消拖动/VT 恢复必须瞬时，否则手感变成豆腐。
   所以 `should_animate()` 要能识别交互上下文（点击抓取进行中、session inactive 等）
   并直接返回 false。
2. 平铺布局重排在 `arrange` 里逐个 `apply_outer_geometry`，天然整批补间。但 stacking
   布局的 `arrange` 是 no-op，不受影响。
3. `anim.outer.current` 在窗口首次 map 时初始化为 `box`（不补间），否则开场会从
   (0,0,0,0) 飞出来。这一条也顺带说明：**open 动画只能做 opacity，不能做几何**——
   窗口还没有"上一位置"，没有可插值的起点。

### 4.4 关闭路径：`unmap` 与 `destroy` 的时序

现状（已核实）：

- `woodland_view_unmap()`（`src/shell/shell.c:522`）：`view_unmapped` 信号 →
  `view_detach_from_desktop()` → **`woodland_ssd_destroy(view)`** → 焦点回退。
  xdg 的 `scene_tree` 由 surface 级联释放，此时树还活着；X11 的树也还活着，直到 destroy。
- `woodland_view_destroy()`（`shell.c:549`）：`destroying=true` → detach → handles →
  capture → ssd → **X11 才 `wlr_scene_node_destroy()`** → `free(view)`。

> **实测结论（2026-12，推翻本节最初设计）**：最初设想"unmap 时把 xdg 的 `scene_tree`
> 摘给 `anim_layer` 继续淡出"**对 xdg 窗口行不通**，已从一期移除。
>
> 原因：`wlr_scene_xdg_surface_create()` 建的树里有一棵 `subsurface_tree`，它在
> `surface->events.unmap` 上执行 `wlr_scene_node_set_enabled(tree, false)`
> （`subprojects/wlroots/types/scene/subsurface_tree.c`，`subsurface_tree_handle_surface_unmap`）。
> Woodland 的 `woodland_view_unmap()` 是在这之后才被调用的，所以此时树"活着"，
> 但**客户端内容已经不渲染**；托管下来的只是一个空壳（加上马上被销毁的 SSD）。
> 冒烟实验里 unmap 到 destroy 只隔 1ms，内容读到的是纯背景。

要让关闭淡出可见，必须在内容被关掉**之前**或**同时**留一份画面，即快照。参考实现：

- **mango**（`reference/mango/src/animation/client.c:init_fadeout_client`、
  `animation/common.c:wlr_scene_tree_snapshot`）：unmap 时先把窗口临时设为可见
  （`snapshot_temp_visible`），再遍历源树，为每个 buffer 节点新建一个 `wlr_scene_buffer`，
  **共享同一个 `wlr_buffer`**（`surface->buffer->base`，不拷像素），复制 dst_size、
  src_box、transform、filter、opacity、corner radii；外包一层带偏移的 wrapper tree，
  挂在专用 `LyrFadeOut` 图层。**shadow 创建后立即禁用，blur 直接跳过**——mango 的
  快照本身也不带阴影与模糊。
- **umbriel**：`Server::animateCloseSnapshot()` / `CloseSnapshot`（`src/server/server.cpp`），
  同样是快照 + 独立淡出生命周期。

待验证（二期实现前必须先查）：unmap 回调里 `surface->buffer` 是否一定仍可读；
SSD 的 rect 节点不在快照内时，标题栏会在 unmap 瞬间消失、只有客户端画面淡出。

仍然成立的约束（二期的快照实现照用）：淡出项只持有自己建的树指针，**绝不反查 view**
（view 在 unmap/destroy 后照样 `free()`，foreign-toplevel 的 closed 语义不能被推迟）；
快照树挂在工作区树之上、`dnd.icons` 之下的专用图层，命中测试时临时关闭该图层
（同 `src/dnd/dnd.c:dnd_surface_at` 的做法），避免淡出中的窗口截获输入。

X11 不适用本节：X11 的树由 `woodland_view_destroy()` 主动销毁。

### 4.5 damage 与 direct scanout

- 动画 tick 不再调用 `wlr_damage_ring_add_whole()`，只调用
  `wlr_output_schedule_frame()` 续帧（与 mango 一致）。节点属性变更
  （位置、缩放 `dest_size`、透明度、SSD rect、阴影、模糊）统一由 wlroots/scenefx
  的 `scene_node_update()` 自动合并旧可见区与新边界并上报局部 damage；实时模糊在
  scenefx 的 `apply_blur_region()` 内自动按采样半径外扩，`output->optimized_blur`
  仅绑定静态背景层，动画期间不受污染。若后续在真实 GPU 上发现圆角/阴影/模糊边缘残影，
  再针对对应外扩区域补显式 damage，而非回退整屏。
- **direct scanout 抑制**：全仓目前**没有任何抑制机制**，唯一相近手法在
  `src/ipc/inspect.c:270`（`wlr_output_lock_attach_render()` 包住
  `wlr_scene_output_build_state()`）。动画期必须照此在
  `woodland_output_commit()` 内、build 之前加锁，否则窗口淡出时可能被 scanout
  直接送上屏幕而看不到中间帧。注意 `magnifier` 的 scale 手法是"build 后摘 SCALE 位"，
  与 lock_attach_render 是两件事，不要混用。
- 另外：`woodland_output_commit()` 现在的 `needs_frame` 早退在**放大镜 scale 处理之前**，
  动画 tick 必须挂在 `handle_frame()` 里、`woodland_output_commit()` **之前**（与
  `woodland_magnifier_tick_output()` 并列），不能塞进 commit 内部——塞进去会在"这一帧
  本来不需要重绘"时直接返回，tween 就永远推不动了。

### 4.6 缓动曲线

- 一期只用 **cubic-bezier**，实现为固定 24 次二分的 `x(t)` 反解（mango 同法），
  预置 `ease-out-cubic`（默认，与放大镜一致）、`ease-in-out-cubic`、
  `linear`，并从配置接受 `cubic-bezier(a,b,c,d)` 字符串。
- **不引入 spring**：umbriel 的 `solveSpringPhysics()` 解析解质量最高，但它需要一套
  `AnimationPhase`（accel/decel/settle）三相位与 `MonotonicEasing` 单调保证；
  对"轻量、克制"的目标是过度设计，而且 spring 的过冲在几何补间上会撞到
  §2 列出的平铺不变量。若将来某事件确实需要回弹，先证明它在 `outer` 通道
  有 1px 级别的 clamp 兜底再加。
- 进度用单调时钟的消逝时间算（`now_mono_ms()`，与放大镜同款），而不是"每帧 += dt"——
  掉帧不会把动画拖长。

### 4.7 模块划分

新建 `src/anim/`（`src/meson.build` 里插在 `trace` 之后、`magnifier` 之前，因为
`magnifier` 将来要复用它的缓动）：

```meson
anim_lib = static_library('woodland-anim',
  ['anim.c', 'ease.c'],
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server],
  link_with: [trace_lib])
```

依赖方向：`anim` 只依赖 `util`/`scene`/`trace`，**不依赖 `shell`**；`shell` 反过来
调 `woodland_animation_begin_outer()` / `_cancel()`。`anim` 必须同时加进
`tools/check-layering.sh` 的 `LAYER_DIRS`（否则新目录不在任何规则之内，等于白建
边界）；`check_link_direction` 已有的 `shell_lib ⇄ protocol_lib` 两条规则不用动。

同时把 `src/magnifier/magnifier.c` 里的私有 `now_mono_ms()` / `clampd()` /
`ease_out_cubic()` 提取到 `src/anim/`，放大镜改为调用公共版本（行为不变，
`tests/unit/test_magnifier.c` 继续通过即可视为无回归）。注意 `magnifier` 现在
只在 `magnifier_lib` 里 `link_with: [trace_lib]`，改为 `link_with: [trace_lib, anim_lib]`
即可，不能在 `anim` 反向链 `magnifier_lib`。

### 4.8 配置面

新增 `[animation]` 段，照 `[effects]` 的写法（`src/config/config.c` 第 6 段模式：
每键 `toml_get_*` + 显式范围 clamp；默认值在 `woodland_config_default_init()`）：

```toml
[animation]
enabled = true           # 总开关，false 时所有事件瞬间完成
duration_ms = 160        # 默认时长，[0, 1000]
curve = "ease-out-cubic"

[animation.open]         # 开窗淡入（已实现）
enabled = true
duration_ms = 120

[animation.close]        # 关闭淡出，基于快照（已实现）
enabled = true
duration_ms = 140

[animation.minimize]     # 最小化/还原淡出淡入（已实现）
enabled = true
duration_ms = 140

[animation.geometry]     # 最大化/还原/平铺重排：仅位置补间，不拉伸尺寸（已实现）
enabled = true
duration_ms = 180
curve = "ease-out-cubic" # 仅 geometry 有独立曲线，其余事件用 [animation] curve

[animation.workspace]    # P3：能解析，尚无消费方（暂未生效），默认关
enabled = false
duration_ms = 200
```

**配置与实现对照**（与代码保持一致，改一边要改另一边）：

| 配置键 | 消费方 | 状态 |
| --- | --- | --- |
| `[animation] enabled` / `duration_ms` / `curve` | 全部事件入口；`duration_ms` 继承给各事件 | 已生效 |
| `[animation.open]` | `woodland_view_anim_begin_open()` | 已生效 |
| `[animation.close]` | `woodland_view_fade_close_begin()` | 已生效 |
| `[animation.minimize]` | `woodland_view_anim_begin_hide/show()` | 已生效 |
| `[animation.geometry]`（含 `curve`） | `woodland_view_anim_begin_geometry()` | 已生效（仅位置） |
| `[animation.workspace]` | 无 | **暂未生效**（P3 未做） |

`[appearance] window_opacity` 对齐上游 `treeland` 语义，仅落盘并经 `treeland-appearance-v1`
广播给客户端（wctl 标 `recorded_only`），**不**参与窗口动画；静息态窗口内容、SSD 与特效
统一为 `1.0`。

结构体 `struct woodland_config_animation` 放进 `include/woodland_config.h`，
与 `woodland_config_effects` 并列。`enabled=false` 必须在**每一个** `begin_*`
入口生效（"瞬间完成"而非"不处理"），保证关掉开关时行为与今天逐字节一致——
这是回归测试的锚点。

**子表取法（已核）**：`config.c` 现有代码已经用 `toml_find_table(doc, "input.touchpad")`
这种点号路径取嵌套表（`:386`），所以 `[animation.open]` 直接
`toml_find_table(doc, "animation.open")` 即可，不需要手写 TOML 子树下钻。
每个时长的 clamp 建议 `[0, 1000]`，`0` 等价于"该事件不做动画"（与
`enabled=false` 行为一致，避免出现两种"关"的语义）。

---

## 5. 数据流

```
                   逻辑源（唯一权威）
 ┌──────────────────────────────────────────────┐
 │ layout/placement  →  apply_outer_geometry(box)│
 │  set_mode / maximize / snap / restore         │
 │  workspace arrange                            │
 └───────────────┬──────────────────────────────┘
                 │ should_animate?
        ┌────────┴────────┐
        │否               │是
        ▼                 ▼
  apply_outer_geometry_now   animation_begin_outer
  （今日行为）                 │  target=box, from=current
                              ▼
                   ┌──────────────────────┐
                   │  anim_layer（场景顶） │  ← 关闭动画的托管树
                   └──────────┬───────────┘
                              │ output frame
                              ▼
                   animation_tick(server, output)
                     ├─ 推进 outer.current → apply_outer_geometry_now
                     ├─ 推进 opacity → for_each_buffer → set_opacity
                     ├─ damage_ring_add_whole + schedule_frame
                     └─ 完成？落 target，摘记，driver=NULL
```

---

## 6. 测试策略

沿用仓库现有三条腿，与 `test_magnifier.c` / `run_magnifier_smoke.sh` 同构。

### 6.1 单元测试（`tests/unit/test_animation.c`）

- 纯函数层：缓动曲线在 `t=0/0.5/1` 的返回值、`cubic-bezier` 反解单调性、越界 clamp。
- 状态机层（不建 backend，`struct woodland_server server = {0}`）：`begin_outer` 后
  `current == from`、`tick` 推进、`elapsed >= duration` 后 `current == target` 且
  `running == false`；`enabled=false` 时 `begin_outer` 直接落 target。
- 多条 tween 并存/同一 view 重复 `begin_outer` 时以新 target 为终点、`from` 取当前
  `current`（不跳变）——这是最容易写错的语义，必须有断言。方向反转（最大化途中立刻
  还原）也走这条路径，加上"中途反转后 `current` 不跳变"的用例。

### 6.2 冒烟测试（`tests/smoke/run_animation_smoke.sh` + `animation_probe.c`）

headless 下用 `--debug-ctl` 驱动，配合 `wctl`：

- `wctl move`/`wctl resize` 触发补间，中途 `wctl screenshot --region` 采样中心像素，
  断言"中途存在 alpha 介于两端之间的帧"（用 `--expect` 匹配容差，取色规范照
  `docs/pitfalls/testing-and-ci.md` 的像素断言章节）。
- `wctl wait` 等 `outer` 几何收敛到目标（新增一个 `wctl wait geometry` 条件，
  或直接轮询 `get_tree` 的 `outer`，避免脚本 `sleep`）。
- 关闭动画：开一个窗口 → `wctl close` → 断言进程不崩、view 从 `get_tree` 立即消失
  （逻辑语义不因动画推迟），且事后 `self_check` 通过。

### 6.3 分层与回归

- `./tools/check-layering.sh` 必须仍通过（`anim` 不反向依赖 `shell`）。
- `./tools/verify.sh` 双构建（effects + no-effects）：**`-Deffects=false` 时动画必须
  仍然可用**（opacity 与几何都不依赖 scenefx），这也是本设计把动画放在
  `effects` 开关之外的理由。

---

## 7. 已知限制

- **客户端内容在几何补间期被拉伸**：因为只在起点发一次 configure，中途是合成器
  用 `wlr_scene_buffer_set_dest_size()` 缩放的画面。观感上等价于"窗口在飞的过程中
  内容被压扁"。把 `geometry` 时长压在 200ms 内可接受（mango 同样如此）；不接受就要
  每帧 configure，代价更大，不做。
- **X11 窗口的 configure 位置**：`woodland_view_request_size()`（`src/shell/shell.c:113`）
  对 X11 走 `wlr_xwayland_surface_configure()`，位置取 `scene_tree->node.x/y`
  （int16 clamp、`native_resolution` 时换算物理像素）。动画中该值是渲染值，可能让
  X11 应用看到中间坐标。一期做法：动画期改用逻辑目标值发 configure（在
  `begin_outer` 里缓存 `outer.target` 的 content 几何，交给
  `woodland_view_request_size()` 的 X11 分支读），否则 X11 应用会在动画里被"拽"两次。
- **关闭动画与异步释放**：`capture_fade` 之后 view 仍会被 `free()`，动画只持树指针；
  若客户端同步 destroy surface（xdg），树会先消失，淡出直接中断（接受，不补帧）。
- **多输出**：tween 只由一个 output 推进（照放大镜的守卫）；跨输出移动的窗口在动画中
  可能只在驱动输出上被刷新，另一个输出下一帧才追平。P1 阶段可接受。
- **首帧无起点**：open 不做几何补间（见 §4.3 第 3 条），所以"窗口从哪飞出来"这种效果
  本期没有；要做得先有 place 规则的起点语义（对应能力缺口里的"窗口规则"，不在本文范围）。

---

## 8. 与参考项目的对照

| 维度 | mango | umbriel | KYWC | **Woodland（本设计）** |
| --- | --- | --- | --- | --- |
| 驱动 | output frame（全局 flush） | 帧驱动 + 三相位 | `output_schedule_frame` + 沿父链 damage 上抛 | output frame，**单 output 守卫**（照 magnifier） |
| 几何模型 | 逻辑/渲染双几何 | 双几何 + 单调 easing | `animtr` 三通道 mask（position/alpha/angle） | 双几何，仅 `outer` 一个通道 + 独立 opacity |
| 缓动 | cubic-bezier 二分 24 次 | spring 解析解 + cubic-bezier 字符串 | Newton-Raphson 8 次 + 二分回退 | cubic-bezier 二分 24 次，**不引入 spring** |
| 关闭动画 | 自研 `wlr_scene_tree_snapshot()`（共享 buffer，rect 分支被注释掉、blur 跳过） | 快照 + 淡出 | 快照 | **快照淡出**（已实现，不持有 view） |
| damage | 每帧整屏 | 局部 | 沿父链上抛后合并 | 每帧整屏（局部化二期） |
| scanout 抑制 | 有 | 有 | 有 | **需新增**（`lock_attach_render`，全仓唯一相近手法在 `inspect.c:270`） |
| 开关 | 配置 + 事件级 | 配置 + 事件级 | 配置 | `[animation]` 总开关 + 每事件子表，**`enabled=false` 行为逐字节回退** |

结论：Woodland 应当拿 mango 的"帧驱动 + 双几何 + cubic-bezier"这套骨架（它本来就是
同技术栈同定位的最小实现），拒绝 umbriel 的 spring 与三相位、拒绝 KYWC 的自建
render pass；关闭动画先走"淡出"而非"快照"，这是唯一一处主动落后于三者、但能换来
"不持有 view"这条关键安全性的取舍。

---

## 9. 分阶段落地

### 9.1 一期（实际落地范围）

已完成：

1. `src/anim/` 骨架：`ease.c`（曲线）+ `anim.c`（标量补间），从 magnifier 提取公共时钟与缓动。
2. `[animation]` 配置段 + `enabled=false` / `duration_ms=0` 的瞬间完成语义。
3. **开窗淡入**（P0 的一半）：map 后 0→1（静息态统一 `1.0`，不叠乘 `window_opacity`）；
   `woodland_animation_tick()` 经 `server->hooks.animation` 挂到 `handle_frame()`
   （位于 `woodland_output_commit()` 之前），动画期加 `lock_attach_render` 抑制 scanout。
4. **P1 位置补间**：`root_tree` 承载渲染偏移，逻辑几何（`scene_tree`）立即到位；尺寸不拉伸（见 §3 P1 修正）。
5. **P2 最小化/还原淡出淡入**：`view_sync_scene_visibility()` 最小化时先跑 1→0，结束后才 `set_enabled(false)`
   （`hide_pending`）；还原时 0→1，淡出中途还原从当前值接着淡入。配置 `[animation.minimize]`。
6. `tests/unit/test_animation.c` + `tests/smoke/run_animation_smoke.sh`（淡入端点断言）。

**未做**（原计划在一期，已推迟）：

- `[animation.workspace]` 配置项能解析，但没有消费方（P3 未做，暂未生效）。
  （`[animation.geometry]` 已由位置补间消费。）

验收口径：`--suite quick` 含新用例通过；`-Deffects=false` 下淡入照常；
`[animation] enabled=false` 下行为与未引入动画系统时一致（`smoke-assert` 即以此配置运行）。

### 9.2 二期

已完成：**关闭淡出（快照）**。`src/shell/view_fade.c`：xdg 在 `pre_unmap`（先于
`wlr_scene_xdg_surface_create` 注册，因此早于 wlroots `subsurface_tree` 关掉内容）、
X11 在 `woodland_view_unmap()` 开头（先于 `woodland_view_anim_cancel()` 以保留滑移偏移），
遍历 `root_tree` 复制非全透明 buffer 节点（常规 buffer 共享 `wlr_buffer`，含 SSD 标题栏 buffer；
显式同步 buffer 先做带 acquire/release fence 的同步离屏像素拷贝，不可用时跳过快照；
不带 shadow/blur/rect），紧挨源 `root_tree` 上方挂在同一父节点（`root->parent`）下
保留既有层级顺序（如置顶窗口），并在 `view_place_in_layer()` 里把同层/高层仍在淡出的快照
作为上限，避免 monocle 关闭焦点交接时接替窗口立刻盖住快照。每个 buffer 从快照时捕获的
`sb->opacity` 按淡出系数递减到 0。快照 buffer 的 `point_accepts_input` 恒假，不截获输入；
淡出项只持树指针，不反查 view。`[animation.close]` 控制开关与时长。
冒烟：`simple_ssd --close-on-request` 触发真实 unmap（含 monocle 双窗叠放用例）。

已完成：**P1 位置/尺寸双时间线与实时拉伸**（草案第 1/2/3/5 点）。`[animation.geometry]`
控制位置、`[animation.geometry_resize]` 控制尺寸（默认继承前者）；统一以**内容宽高**插值，
仅缩放主客户端 surface 与其 Wayland subsurface（跳过 SSD buffer 与 `remote_subsurface`），
同步 SSD 展示尺寸（`layout_w/layout_h`，跳过 Pango 每帧重排并同步 `buttons_hidden`）与
阴影/模糊；补间结束/收尾/取消时统一复位客户端 buffer、SSD 与特效。

仍待做：

- **P1 收尾增强**：草案第 6 点（客户端尚未提交新尺寸 buffer 时继续拉伸到 `exact || changed`）
  与可选的 `wait_for_redraw`（草案第 4 点）。
- **锚点结论（替代原"落地后改中心"待办）**：位置和尺寸拆成独立时间线后，各自仍以
  左上角为插值原点（`dest_size` 本来就是从 buffer 左上角拉伸），角点对齐继续是
  两条时间线插值的自然结果——不单独引入中心/标题栏锚点，避免位置按中心走、
  尺寸按左上角走导致中途角点对不齐（见 §3 P1 的锚点讨论与二期草案第 1 点）。
  这条待办到此结清，不再是"尺寸拉伸之后再决定"的开放问题。
- damage 局部化（按窗口外框 + 模糊影响域）。
- 快照目前不含 shadow/blur/rect，淡出时阴影与纯色边框会先消失；需要时再评估克隆。
- P3 工作区位移过渡转正（让 `[animation.workspace]` 有消费方）。

### 9.3 三期（不承诺）

- 事件级曲线微调（每个事件独立 curve）。
- spring 的可能性（仅在 `outer` 有 clamp 兜底的前提下评估）。

---

## 10. 实现期必须写进 pitfalls 的三条

1. **未激活工作区的窗口不补间**：`woodland_view_set_mode()` 里，平铺窗口回 NORMAL 是
   "布局已接管格子、直接 `view_project_presentation()` 返回、不落几何"；切工作时
   `woodland_layout_arrange(&target->layout)` 又会在**目标工作区树刚
   `set_enabled(true)`** 的同一拍里批量 `apply_outer_geometry`。这两处如果都触发补间，
   会出现"看不见的窗口在后台跑动画"和"切进来时整屏窗口从旧几何飞入"两种情况。
   规则定死：**`should_animate()` 要求 `wlr_scene_node_is_enabled(&view->scene_tree->node)`**，
   不可见的窗口一律瞬时落位。P3 的工作区过渡要动画面，就得自己显式开关这个闸门，
   而不是靠隐式行为。
2. **X11 configure 位置语义**：动画期 `scene_tree->node.x/y` 是渲染值，
   `woodland_view_request_size()` 若照读会把中间坐标发给 X 客户端；
   必须显式改读逻辑目标值。
3. **关闭淡出的树生命周期**：`capture_fade` 只持 `wlr_scene_tree *`，xdg 树随 surface
   级联销毁（`woodland_view_destroy()` 里 xdg 分支根本不调
   `wlr_scene_node_destroy`），必须监听 `node.events.destroy` 并在回调里摘表；
   `anim_layer` 也不得 `raise_to_top` 到 DND 图标之上。
