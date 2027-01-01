# 工作区布局与平铺几何规格

> 日期：2026-12-06
> 状态：已实现（stacking / master / scrolling / monocle）
> 参考语义：mango 的 `scroller`、`monocle`、焦点列定位、列/区权重归一化与
> smartgaps；接口与生命周期为 woodland 自有设计。

## 1. 目标与边界

每个工作区独立选择布局。`stacking` 保持既有浮动行为，`master`、`scrolling`
与 `monocle` 接管普通 toplevel 的几何；切换布局不改变窗口归属。

布局层只回答两个问题：

1. 哪些窗口归当前布局管？
2. 这些窗口应占哪个外框、发送哪些 tiled 边？

以下不属于布局层：场景树 Z 序、键盘焦点、工作区激活、贴边吸附预览、
全屏/最大化投影。布局不能直接移动场景节点来"模拟"几何，必须走
`woodland_view_apply_outer_geometry()`，让场景位置、客户端 configure 与
输出归属保持一致。

非目标：

- 不做 tab 组、dwindle、交互式拖边调比例；monocle 只实现窗口重叠与焦点
  轮换，不实现 mango 的 tab bar 合并。
- 不做 launch token 预留或 per-workspace 布局持久化。
- shortcut 协议适配器尚未翻译 `LAYOUT_SET` / `LAYOUT_FOCUS_DIR`，运行时入口
  是 `wctl`，默认值入口是配置。
- X11 没有 tiled 协议状态，只通过布局几何表达。

## 2. 模块结构

```text
include/layout.h          对外接口、模式枚举、成员结构
src/layout/layout.c       生命周期、成员同步、统一排布入口
src/layout/layout_internal.h  几何算法共享工具
src/layout/layout_geometry.c  workarea、尺寸夹取、外框下发
src/layout/layout_stacking.c no-op 真布局
src/layout/layout_master.c   master/stack 两区
src/layout/layout_scrolling.c 横向列与焦点视口
src/layout/layout_monocle.c  全区域重叠与焦点轮换
```

`src/shell/meson.build` 把这些源文件编入 `shell_lib`，而不是另建循环依赖
placement 的静态库。

## 3. `layout_ops` 接口

```c
struct woodland_layout_ops {
    const char *name;
    enum woodland_layout_mode mode;
    void (*arrange)(struct woodland_layout *, const struct wlr_box *area);
    void (*attach)(struct woodland_layout *, struct woodland_layout_member *);
    void (*detach)(struct woodland_layout *, struct woodland_layout_member *);
    struct woodland_view *(*neighbor)(struct woodland_layout *,
                                       struct woodland_view *,
                                       bool horizontal, bool forward);
    bool (*resize_primary)(struct woodland_layout *, double delta);
};
```

只有 `arrange` 必需。`attach` 在成员入表时调用；切换布局时，保留下来的成员
也会重新 `attach`，例如 master → scrolling 必须分配列号。`detach` 在成员
移除前调用。master/scrolling 的方向导航到边界返回 `NULL`，不绕回；monocle
没有空间方向，按成员表顺序首尾相接。

`woodland_layout_arrange()` 的顺序固定：

1. `sync_members()` 重建成员表，撤销离开者的客户端 tiled 状态；
2. `sync_layout_decoration()` 对齐 SSD、margins 与 xdg-decoration 协商；
3. 获取输出可用区；输出未启用或无可用区时不算几何；
4. 调用 `ops->arrange()`。

`stacking` 的成员表恒空，`arrange` 是真正的 no-op，而不是一个绕过布局层的
特判分支。所有窗口在 stacking 下都按浮动路径处理。

## 4. 成员资格

普通窗口同时满足以下条件才参与平铺：

- 已 map、未销毁、场景树存在；
- 属于该工作区；
- 呈现模式为 NORMAL，未最小化；
- 没有贴边；
- 不是 transient，也不是 override-redirect。

最大化/全屏由 `view_state` 投影到输出，贴边由 snap 管，最小化窗口不显示，
transient 跟随父窗口，override-redirect 没有装饰和焦点。它们与布局争几何
会产生互相覆盖，因此统一排除。

预判与运行期使用同一套排除规则，只有 map 要求不同：

- `woodland_layout_view_is_tiled()`：查成员表，是运行期真值；
- `woodland_layout_view_wants_tiling()`：要求已 map；
- `woodland_layout_view_would_tile()`：不要求已 map，用于 initial commit 协商。

initial commit 时 `view->workspace` 可能仍为 NULL，`would_tile` 允许调用方
给出目标工作区；一旦已有归属且不同，立即拒绝。

成员增删、状态变化、unmap/destroy、跨工作区迁移、输出换绑、焦点进入
scrolling 成员都会触发布局重排。monocle 的所有成员几何相同，焦点切换只由
`woodland_focus_view()` 提升 Z 序（包括 `raise=false` 的焦点回退路径），不再发
configure；切入该布局或激活该工作区时也会主动补齐一次。unmap/destroy 必须先摘
成员、摘 `server->views` 并清 `mapped`，再重排原工作区，避免把正在销毁的
窗口加回来。

## 5. 四种布局的几何

### 5.1 Master

前 `master_count` 个成员进入左侧主区，其余进入右侧从区；只有一区时该区占满
可用区。两区都存在时，主区宽度由 `master_fraction` 决定，限制在 0.1–0.9；
从区过窄时至少保留可用区四分之一。区内成员纵向按权重分行，整数余数给最后
一行，保证总高度闭合。

### 5.2 Scrolling

每个新成员默认开新列，列宽由 `column_width` 决定。以焦点成员所在列为视口
中心，左右列相对它推导，因此列间距不会因前方列被夹窄而漂移。只有一列时
smartgaps 生效。列内成员纵向按权重堆叠。

焦点落到另一个成员时立即重排，使新焦点列进入视口。没有焦点时退回第一列。

### 5.3 Monocle

所有成员都拿到同一份工作区可用区外框，四边均发送 tiled 状态；合成器不隐藏
成员，而是由焦点层保证当前焦点窗口位于 Z 序最上层，即使调用方传了
`raise=false`。因此焦点切换没有 configure 往返，也不会出现新窗口从旧几何跳到整块可用区的
一帧。尺寸仍经过客户端 min/max 夹取；最小尺寸大于可用区时贴左上，右侧/底部
允许被裁。

方向导航不区分横纵：forward 沿成员表切到下一个，backward 切到上一个，首尾
相接；只有一个成员或来源不在成员表时返回 `NULL`。它不是 fullscreen 或
maximized，layer-shell 的 exclusive zone 仍然生效。

### 5.4 权重与上限

新成员的 `weight = 0` 表示未设置。排布时，未设置成员取"已有正权重的平均
值"，而不是恒定 1.0。归一化只在局部数组里计算，不写回成员；否则自动补的
值会污染下一次平均值，无法区分用户调过的比例和布局补的比例。

成员数组动态分配，没有 64 窗口硬上限。分配失败时保留旧几何并记录错误，
不发布半初始化成员。

### 5.5 退出平铺与浮动恢复

`scrolling` 允许非焦点列部分或完全落在视口外；直接清空成员表会留下屏幕外
窗口、丢失原浮动几何，且 SSD 重建后标题栏会被顶出可用区上沿。参考 umbriel
的 `FloatingGeometry`，退出平铺回到浮动状态统一按如下机制处理：

- **独立浮动快照（`view->layout_float_restore`）**：不复用
  `presentation.restore_geometry`（避免干扰最大化/全屏不变量），独立保存
  `pos_frac_x/y`（外框左上角相对工作区可用区的归一化比例，跨分辨率/换输出
  仍有效）与 `content_width/height`（内容尺寸）。
  - 从 `stacking` 切入平铺布局、浮动窗口迁入平铺工作区、或规则把浮动窗口
    改为平铺前，调用 `woodland_layout_remember_float()` 记下快照；
  - 平铺布局之间互切（`master ↔ scrolling ↔ monocle`）**不覆盖**已有快照；
  - 平铺工作区首次 map 窗口时，调用 `woodland_layout_remember_natural_size()`
    仅记录客户端自然内容尺寸（`has_pos = false`）。
- **严格顺序与输出归属**：退回 `stacking` 时固定为「快照成员及其 `target`
  外框 → 清空成员表并撤销 `tiled`/`constrained` → `layout_sync_decorations()`
  重建 SSD（确保 `margins` 已是浮动态）→ 按**工作区绑定输出**的可用区
  `woodland_layout_work_area()` 恢复几何」。绝不使用 `woodland_output_for_view()`，
  防止多屏下 `scrolling` 溢出到邻屏的窗口被拉去错误显示器。
- **两趟分级还原（`set_mode(STACKING)`）**：
  - **Pass 1a（有浮动历史 `has_pos`）**：按 `pos_frac` 与记忆尺寸还原外框并
    `woodland_box_constrain()` 夹入可用区；
  - **Pass 1b（无历史且双轴各 ≥ 50% 在可用区内）**：优先处理焦点窗（使
    `monocle` 下焦点窗独占居中位），其余无历史重叠窗顺延至 Pass 2；尺寸按自然
    尺寸还原，若无则从满屏轴（≥ 90%）收敛至 80%，再夹入可用区并避开已有原点
    冲突；
  - **Pass 2（视口外或发生原点碰撞的窗口）**：按当前 `placement_policy`
    （`autoplace` 或 `cascade` 避让已有原点）错开收回可用区，避免屏幕外多窗
    叠死在左右边缘。级联避让采用零堆分配的实时原点检测，超过 8 步后沿平移
    对角线网格展开，确保大量同尺寸窗口仍能落到互不重叠的坐标。最后若焦点窗口
    可见则 `woodland_view_raise()` 保持其在最顶层。
- **断屏延迟恢复**：若切换回 `stacking` 时工作区尚无可用输出，`pending_restore`
  与平铺目标外框会保留在视图与布局上（无堆分配），待输出重绑触发
  `woodland_layout_arrange()` 后自动补齐恢复。
- **三条退出入口统一收口**：`woodland_layout_set_mode(..., STACKING)` 走批量
  两趟恢复；`woodland_workspace_move_view()`（迁入 `stacking` 工作区）与
  `woodland_view_rules_reeval()`（规则改为 `floating = true`）走单窗入口
  `woodland_layout_restore_floating_view()`。最大化、全屏、最小化、贴边、
  transient、override-redirect 与 `policy.floating = TRUE` 窗口均不受影响。

## 6. 平铺装饰与协议协商

平铺窗口采用"协议 SSD，实际无装饰"的策略：

- xdg-decoration 协商返回 `SERVER_SIDE`，即使策略位是 CSD，也让客户端撤掉
  自绘标题栏，避免 CSD 白占格子或强制更大的最小尺寸。
- 合成器不创建 SSD，`ssd_get_margins()` 返回全零。
- treeland-decoration 的 per-view 覆盖值仍保存在 view 上，但平铺时不画 SSD；
  客户端内容是否带圆角/阴影仍由特效配置决定。

协商发生在 initial commit，早于 map 和成员入表，因此不能只看成员表。
`view_decoration_mode()` 对未 map 窗口使用 `would_tile()` 预判。所有 SSD
创建/销毁收口到 `woodland_view_sync_layout_decoration()`，由 arrange 在算几何
前统一调用，覆盖 map、切布局、切工作区与状态变化。

`get_tree` 中：

- `csd` 是客户端策略位；
- `deco_mode` 是实际协商口径，平铺窗口为 `server_side`；
- `tiled` 是运行期成员资格；
- `ssd.present` / `ssd.margins` 是合成器实际装饰状态。

## 7. Move / resize 请求管线

平铺成员的几何只能由布局改变。以下入口统一拦截：

- xdg-toplevel `request_move` / `request_resize`；
- X11 `_NET_WM_MOVERESIZE`；
- shortcut/action 触发的交互抓取；
- SSD 边框或标题栏拖拽；
- `wctl move` / `wctl resize`。

共同入口是 `woodland_view_begin_interactive()`，平铺成员直接忽略。拖拽过程
也检查成员资格：最大化/全屏窗口起初允许拖拽，但恢复 NORMAL 后可能重新入
布局，此时必须结束抓取，不能用拖拽覆盖布局新位置。

X11 `ConfigureRequest` 收到平铺窗口的位置/尺寸请求时，不应用请求，但必须用
当前几何回 `ConfigureNotify`，否则 X11 客户端会等待确认而停止重绘。
`wctl` 则明确返回错误，避免调用方误以为修改成功。

从最大化/全屏恢复 NORMAL 时，如果布局已经接管，跳过旧
`restore_geometry` 的应用；其他窗口可能已经改变成员表，旧几何不再有效。

## 8. 配置与运行时接口

```toml
[general]
workspace_count = 4
default_layout = "master"   # stacking / master / scrolling / monocle
```

`default_layout` 用于新建工作区，不追溯修改已有工作区。运行时：

```sh
woodland --debug-ctl
wctl layout master
wctl layout scrolling 2
wctl layout monocle 3
wctl layout stacking 1
```

未知模式与非数字工作区参数会被拒绝。布局配置按工作区独立保存于内存；目前
不写入磁盘，重启后使用 `default_layout`。

## 9. 验证

`tests/unit/test_layout.c` 覆盖模式解析、stacking no-op、master 两区/邻居、
scrolling 列/焦点/邻居、monocle 全区域重叠与循环邻居、平铺布局间往返、
权重归一化不写回、成员排除、65 成员无硬上限、每工作区独立、初始协商预判、
离开成员撤销 tiled、SSD/margins 与请求拦截；`test_config.c` 覆盖
`default_layout="monocle"`。

协议级验证使用 `tests/smoke/deco_probe`：master 下 `tiled=true`、协商为
`server_side`、SSD 不存在且 margins 为零；最大化退出成员表后恢复 SSD，
取消最大化及切回 stacking 后状态按预期往返。monocle 另用两个 `deco_probe`
做过本地手工验证：运行时切换后两个客户端取得同一可用区外框，均不画 SSD，
`focus_view` 与最小化触发的 `raise=false` 焦点回退都会把焦点窗口抬到 Z 序
最上层。

本地基线：

- 单元测试 48/48；
- quick 52/52；
- 全量 70 OK / 2 FAIL / 1 SKIP：两个 FAIL 是宿主 X socket 被占导致的
  `smoke-xwayland` 与 `smoke-xwindow-control`，SKIP 为缺少 wlr-randr 的
  `smoke-output-mgmt`；
- ASan/UBSan 布局用例通过（测试 harness 的 EGL 退出泄漏单独排除）；
- `tools/check-layering.sh` 通过。
