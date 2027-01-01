# layer-shell scope 与 xdg-toplevel tag 特判设计规格

> 日期：2026-12-06（2026-12-12 更新）
> 状态：**z 轴相关特判（P0）已实现**；其余条目仍为设计待评审
> 参考实现：treeland（`reference/treeland`，Apache-2.0 OR LGPL-3.0-only OR
> GPL-2.0-only OR GPL-3.0-only）；项目内参考副本来自 `reference/treeland` 软链
> 相关文档：[layer-shell.md](layer-shell.md)、[show-desktop.md](show-desktop.md)、
> [treeland-decoration.md](treeland-decoration.md)、
> [xdg-shell-workspaces.md](xdg-shell-workspaces.md)

## 1. 背景与目标

DDE 桌面壳体（dde-shell、dock、桌面图标画布、launchpad、输入法面板）在
treeland 里不是靠 `app_id` 白名单获得特权的，而是靠**客户端自报的两个字符串**：

1. **layer-shell 的 scope/namespace**：桌面画布、大启动器、快速启动器各自用
   一个固定字符串标记自己的 layer surface，合成器据此改写层内 z 序、装饰、
   壁纸 cover 与焦点归属。
2. **xdg-toplevel-tag 的 tag**：`org.deepin.treeland.privileged-overlay`、
   `org.deepin.treeland.snap-mask`、`org.deepin.treeland.im-candidate-panel`
   三个字符串把普通 toplevel 升级为覆盖层、贴边遮罩或输入法候选面板。

woodland 已经接了 `zwlr_layer_shell_v1`（`src/layer/layer.c`）和
`xdg_toplevel_tag_manager_v1`（`src/protocol/window.c`），但**只把 tag 存进
`view->tag` 供 `wctl` 查看，不产生任何行为**；layer surface 的 namespace 同样
只用于 IPC 显示，不参与合成决策。结果是 DDE 壳体在 woodland 上能显示，但
层级、遮挡、列表可见性与输入行为都不符合 treeland 生态预期。

本文目标：给出一套**最小、可验证、分层合规**的实现规格，让 woodland 具备
treeland 对上述两类字符串的核心行为，同时明确哪些 treeland 行为属于
过渡兼容、不应照搬。

## 2. 参考实现调研结论

### 2.1 layer-shell scope

treeland 的常量定义（`reference/treeland/src/surface/surfacewrapper.h:483-485`）：

| scope 字符串 | 判定入口 | treeland 行为 |
| --- | --- | --- |
| `dde-shell/desktop` | `SurfaceWrapper::isDesktop()`（`surfacewrapper.cpp:1659-1661`） | Background 层内 `setZ(1)`，压过第三方壁纸（`shellhandler.cpp:1154-1160`）；显示桌面时作为键盘焦点落点（`showdesktop.cpp:43-69`）；截图可选来源里排除（`modules/capture/capture.cpp:585-590`） |
| `dde-shell/launchpad` | `isLaunchpad()`（`surfacewrapper.cpp:1649-1651`） | Top 层内 `setZ(-1)`（`shellhandler.cpp:1166-1169`）；`setCoverEnabled(true)` 画壁纸 cover（`surfaceprotocolcontroller.cpp:258-259`）；专用全屏动画/特效等级（`surfacewrapper.cpp:249-256, 2127-2132`） |
| `dde-shell/quick-launchpad` | `isQuickLaunchpad()`（`surfacewrapper.cpp:1654-1656`） | Top 层内 `setZ(-1)`；旧 personalization 的 `NoTitleBar` 仍保留 SSD 边框的 **COMPAT**（`surfaceprotocolcontroller.cpp:225-235`，注释明确“TODO：dde-shell 迁移到新 decoration 协议后连同旧协议一起删”） |

来源字段：waylib 读取的是 dde-wlroots 的 `wlr_layer_surface_v1.scope`
（`reference/treeland/waylib/src/server/protocols/wlayersurface.cpp:397-400`）。

### 2.2 xdg-toplevel tag

| tag 字符串 | 判定位置 | treeland 行为 |
| --- | --- | --- |
| `org.deepin.treeland.privileged-overlay` | `shellhandler.cpp:68, 563-605` | 移入独立容器（z=200，高于锁屏及其弹层，`rootsurfacecontainer.h:63`），设 `PrivilegedOverlay` role，禁用动画，跳过 switcher/dock 预览/多任务；只在 `dde` 系统会话中允许锁屏期间继续渲染（`sessionscene.cpp:46-54`） |
| `org.deepin.treeland.snap-mask` | `shellhandler.cpp:69, 905-925` | 独立容器（z=180），跳过三个列表、禁用动画，禁止最大化/平铺/缩放（`surfacewrapper.cpp:1412, 3561-3581, 3625-3639`），不作为吸附目标（`snaphandler.cpp:80-82`） |
| `org.deepin.treeland.im-candidate-panel` | `imcandidatepanelmanager.cpp:26-27, 126-153` | 强制 popup 容器、无装饰、`NoFocus`、`acceptKeyboardFocus=false`、移出窗口管理、禁用动画；XWayland 侧另有 `_DEEPIN_IM_CANDIDATE_PANEL` atom |

三个 tag 走同一条优先级链：`privileged-overlay → im-candidate-panel → snap-mask`
（`shellhandler.cpp:546-560`）。tag 变化时撤销旧状态、应用新状态，不是一次性标记。

### 2.3 识别方式的特点（必须写进安全边界）

- 两类字符串都是**客户端自报**，treeland **不按 app-id、pid、credential 校验**：
  `isDDEUserClient()` 只判断客户端是否连在 `dde` 全局 socket 上
  （`sessionmanager.cpp:572-585`），且只用于壁纸协议过滤；tag/scope 本身没有认证。
- woodland 是单用户 session 合成器，没有 `dde` 哨兵会话。因此**不能照搬
  “系统会话才豁免锁屏”这一条**，否则任何客户端都能靠 tag 抬高自己。
- tag 与 scope 都可在运行中变化（tag 有 `set_tag` 请求，layer surface 的
  namespace 在 `get_layer_surface` 时固定），实现必须支持撤销与回滚。

### 2.4 明确不照搬的过渡项

- dde-shell v1 的锁屏/活动通知/多任务/摆位全局：已 DEPRECATED，正在删除。
- quick-launchpad 的 personalization COMPAT：woodland 未实现 personalization v1，
  无此副作用需要保留；将来接 `treeland-decoration` 时也不要引入。
- treeland 的专用窗口动画（LaunchpadAnimation 等）：woodland 当前无窗口动画
  状态机，不在本文范围；只保留静态层级/cover 语义。
- “显示桌面把焦点交给 desktop 层”：与 [show-desktop.md](show-desktop.md)
  已定的“交回藏之前的窗口”不变量冲突，降级为可选阶段（见 §10）。

## 3. woodland 现状与差距

| 能力 | 当前实现 | 差距 |
| --- | --- | --- |
| layer surface namespace | upstream wlroots 0.20.2 的 `get_layer_surface` 带 `namespace` 参数并存到 `wlr_layer_surface_v1.namespace`；IPC 用它显示（`src/ipc/commands.c:771-782, 912-913`） | `src/layer/layer.c` 完全不读 namespace，无分类与行为 |
| xdg-toplevel tag | `src/protocol/window.c` 调 `woodland_view_set_tag()` 存字符串，`wctl get_tree` 可见（`src/ipc/commands.c`） | 只存不用；无分类、无场景树/焦点/列表联动 |
| DDE shell role | `src/protocol/dde_shell.c` + `woodland_view_sync_dde_role()`，层级 `NORMAL/ALWAYS_ON_TOP/OVERLAY`（`enum woodland_view_layer`，`include/view.h`） | 没有 treeland 的 `PrivilegedOverlay` 层，也没有 snap-mask 层 |
| 场景树 | 每输出 `layer_tree[4]`、`workspace_root`（bottom/top 之间）、`popup_tree`、`snap_preview.tree`、`session_lock` 每输出一棵树建在 `scene->tree` 根下 | 无 privileged-overlay / snap-mask 专用容器 |
| 列表过滤 | skip 位已在 `multitask_view.c`、`window_switcher.c`、`show_desktop.c`、`toplevel_state.c` 消费，但都读 `view->dde_shell.skip_flags`（仅在 dde-shell 绑定时有效） | tag 触发的跳过无法复用 |
| 焦点门 | `view_focusable_ex()` 只看 `dde_shell.accept_keyboard_focus`（`src/shell/focus.c`） | tag 类窗口无法拒焦点 |

**关键可行性结论**：上游 wlroots 0.20.2 已把 layer-shell 的 `namespace` 暴露为
`wlr_layer_surface_v1.namespace`（`subprojects/wlroots/include/wlr/types/wlr_layer_shell_v1.h`），
不必新增私有协议即可实现 scope。treeland 的 `scope` 来自其定制 dde-wlroots，
与本字段是否逐字等价需实测确认（见 §10 开放问题 Q1）。

## 4. 设计

### 4.1 scope 识别与数据模型（`include/layer.h` / `src/layer/layer.c`）

```c
enum woodland_layer_scope {
    WOODLAND_LAYER_SCOPE_NONE = 0,
    WOODLAND_LAYER_SCOPE_DESKTOP,
    WOODLAND_LAYER_SCOPE_LAUNCHPAD,
    WOODLAND_LAYER_SCOPE_QUICK_LAUNCHPAD,
};

enum woodland_layer_scope woodland_layer_scope_from_namespace(const char *ns);
enum woodland_layer_scope woodland_layer_scope(const struct wlr_layer_surface_v1 *ls);

struct woodland_layer_surface {
    /* ...existing fields... */
    enum woodland_layer_scope scope; /* get_layer_surface 时固定 */
};
```

- 解析放在 `src/layer/layer.c`（下层模块），**不 include 协议公共头（`protocol_*.h`）**，
  避免 shell/protocol 反向依赖。
- 在 `new_layer_surface` 创建 `woodland_layer_surface` 时一次性赋值；namespace
  协议上不可变，不需要 listener。
- 纯字符串比较，未知值一律 `NONE`，与 treeland 的“不匹配就走默认路径”一致。

### 4.2 scope 行为与层内 z 序

wlroots scene 节点**没有数值 z**（只有 `raise_to_top` / `lower_to_bottom` /
`place_above` / `place_below`），treeland 的 `setZ(±1)` 必须用节点顺序表达：

| scope | 宿主 tree | 规则 | 触发时机 |
| --- | --- | --- | --- |
| `desktop` | `output->layer_tree[BACKGROUND]` | `wlr_scene_node_raise_to_top(&ls->scene_layer_surface->node)`，保证桌面图标画布在第三方壁纸之上 | map、同 tree 兄弟 map/unmap、`woodland_layer_arrange()` |
| `launchpad` / `quick-launchpad` | `output->layer_tree[TOP]` | `wlr_scene_node_lower_to_bottom(...)`，位于其他 Top 面板之下 | 同上 |

- 抽成 `woodland_layer_apply_scope_z(server, output)`：遍历该输出的两棵 tree，
  先把所有 scope 节点归位，再幂等重排；从 map/unmap/arrange 统一调用。
  这一步是必需的：新 dock 在 launchpad 之后 map 时，单纯一次 `lower_to_bottom`
  会被新兄弟盖住。
- `launchpad` cover：在 `scene_layer_surface` 的 tree 下加一个背景 rect，位置/
  尺寸跟随 layer surface configure；首版用 appearance 背景色/壁纸主色即可，
  纹理壁纸留待单独版本（见 §10 Q3）。
- `quick-launchpad` 只做 z 序；COMPAT 装饰分支不实现（§2.4）。

### 4.3 tag 分类与数据模型（`include/view.h` / `src/shell/toplevel_state.c`）

```c
enum woodland_view_tag_kind {
    WOODLAND_VIEW_TAG_NONE = 0,
    WOODLAND_VIEW_TAG_PRIVILEGED_OVERLAY,
    WOODLAND_VIEW_TAG_SNAP_MASK,
    WOODLAND_VIEW_TAG_IM_CANDIDATE_PANEL,
};

struct woodland_view {
    /* ... */
    char *tag;                          /* 原始字符串，wctl 可见 */
    enum woodland_view_tag_kind tag_kind;
};
```

- `woodland_view_set_tag()`（`src/shell/toplevel_state.c:127-137`）在拷贝字符串
  后同时更新 `tag_kind`，并调用 `woodland_view_sync_special_state(view)`。
- 分类函数放在 shell 下层模块，`src/protocol/window.c` 只负责把事件翻译为
  `woodland_view_set_tag()`，与现有 dde-shell 的“协议层写 view 状态、shell 层
  消费”模式一致。
- 扩展 `enum woodland_view_layer`（`include/view.h:51-56`）增加
  `SNAP_MASK` 与 `PRIVILEGED_OVERLAY`（数值大于 `OVERLAY`），
  `woodland_view_get_layer()`（`src/shell/focus.c:267-286`）按 `tag_kind` 优先返回。
  这样 `view_raise_node()` 的“高层级窗口压住低层级窗口”逻辑无需重写。

### 4.4 tag 行为

| tag | 场景树 | 层级/焦点 | 列表 | 其他 |
| --- | --- | --- | --- | --- |
| `privileged-overlay` | reparent 到 `server->privileged_overlay_tree`（高于 session-lock 树与 popup 树） | `PRIVILEGED_OVERLAY`；`view_focusable_ex()` 返回 false；不参与工作区隐藏 | 跳过 switcher / dock 预览 / multitask | 锁屏时仍可渲染，但 `woodland_focus_view()` 的 locked 早退必须保留；不撤回用户 `always_on_top` |
| `snap-mask` | reparent 到 `server->snap_mask_tree`（低于 privileged-overlay） | `SNAP_MASK`；不可聚焦 | 跳过三个列表 | `woodland_view_set_mode()` 拒绝 MAXIMIZED/TILING；`woodland_view_set_snap()` 拒绝/`snap` 不作为目标；`isResizable/isMaximizable` 为 false |
| `im-candidate-panel` | reparent 到 `server->popup_tree`（与 dde-shell 的“popup container”对齐） | 不可聚焦：`view_focusable_ex()` 对 `tag_kind == IM_CANDIDATE_PANEL` 返回 false，与 dde-shell 的 `accept_keyboard_focus=false` 走同一道门 | 从 foreign-toplevel 移除 | 无装饰：SSD 创建时跳过；不参与 Alt+Tab |

- tag 撤销/改变时：`woodland_view_sync_special_state()` 先把节点 reparent 回
  `view->workspace` 对应 tree，清掉 `tag_kind` 派生状态，再按新 `tag_kind`
  应用；必须幂等，tag 重复设置同一值不重排。
- 与 dde-shell role 同时存在时，`tag_kind` 优先；role 的双向同步照旧，
  `PrivilegedOverlay` 不回写协议（对齐 treeland `shellhandler.cpp:1295-1299`）。
- 列表跳过统一走新增的 `view->listing_skip` 位（`src/shell/toplevel_state.c`
  求值，dde-shell 与 tag 两个来源共同写入），三个消费者改读该位；
  这样不用把 tag 状态塞进 `dde_shell.skip_flags` 伪装成协议状态。

### 4.5 场景树顺序与生命周期

- 在 `woodland_server` 增加两棵树：`privileged_overlay_tree`、`snap_mask_tree`。
- 创建顺序在 server 初始化阶段完成；session-lock 每次为输出建树时
  （`src/session_lock/session_lock.c:184-189` 已有 `raise_to_top`），必须保证
  `privileged_overlay_tree` 仍在其上方——建议在同一处显式
  `wlr_scene_node_raise_to_top(&server->privileged_overlay_tree->node)`，
  并把该不变量加入 `self_check`。
- 销毁顺序与初始化严格逆序：先 `wlr_scene_node_destroy()` 两个专用树，再销毁
  session-lock / popup / 其他树；每个指针判空后置 NULL（AGENTS.md 资源纪律）。

### 4.6 安全边界（与 treeland 的差异）

1. **tag 不自动等于特权**：`privileged-overlay` 会让窗口渲染在锁屏之上，这是
   本设计里最危险的一条。默认策略建议：仅当客户端不是沙箱客户端
   （`wlr_security_context_manager_v1_lookup_client()` 无结果或非沙箱）时生效；
   `xdg_toplevel_tag_manager_v1` 当前在 `security_context.c:100` 的 allowlist 中，
   沙箱客户端可以自报 tag，必须显式挡住提权路径。
2. **锁屏焦点不豁免**：即使 privileged-overlay 可见，`woodland_focus_view()` 的
   locked 早退、`woodland_seat_focus_surface()` 的 locked 早退保持不变。
3. **可关闭**：配置项 `[compat] dde_special_tags`（默认按发行版构建策略决定），
   关闭时 tag 只记录不生效，方便非 DDE 桌面与回归测试。
4. **scope 不涉及提权**：namespace 只影响层内顺序与 cover，不改变跨层关系，
   不做客户端校验。

### 4.7 可观测性

- `wctl get_tree`：view 增加 `tag_kind`、`listing_skip`、`special_layer`；
  layer surface 增加 `scope`（与既有 `namespace` 并列，便于核对 Q1）。
- `wctl dump_scene`：确认专用树存在、节点父节点正确、层内顺序正确。
- `wctl pixel` / `wctl screenshot --dump-ppm`：验证桌面画布压过壁纸、启动器
  cover 位于图标下方。
- `trace`：新增 `what = "scope"` / `"tag"`，`detail` 写旧值→新值、view/layer id、
  是否因安全检查被拒（对齐 `include/trace.h` 的标签约定）。
- `self_check`：新增不变量
  `special_tree_parent`（privileged-overlay/snap-mask 节点父节点正确）、
  `scope_z_order`（desktop 在 background 顶层、launchpad 在 top 底层）、
  `tag_focus`（tag 类窗口不可聚焦）。

## 5. 模块边界（CI 分层红线）

- `src/layer/layer.c` 只 include `layer.h` + `output.h` + `woodland.h`，**不 include
  协议公共头（`protocol_*.h`）**；scope 解析留在 layer 模块。
- `src/protocol/window.c` 只调用 `woodland_view_set_tag()` / `woodland_action_run()`，
  不直接操作 scene 节点或 session-lock。
- `src/shell/*` 消费 `view->tag_kind` / `layer_scope()`，不反向 include 协议公共头。
- 新增枚举放 `include/layer.h` / `include/view.h`（下层可见），不放 `include/protocol_*.h`。
- 完成后跑 `./tools/check-layering.sh` 与 `./tools/verify.sh --quick`。

## 6. 测试策略

1. **单元测试**（扩展现有用例）
   - `tests/unit/test_layer.c`：`woodland_layer_scope_from_namespace()` 对三个字符串、
     空串、未知串、大小写变体的返回值；层内顺序重排幂等性。
   - `tests/unit/test_dde_shell.c` / `test_view_state.c`：tag 分类、tag 撤销回滚、
     与 dde role 同时存在时的优先级、`listing_skip` 位。
   - `tests/unit/test_selfcheck.c`：三条新不变量在正常/异常构造下都给出预期结果。
2. **冒烟测试**（扩展 `tests/smoke/run_protocol_smoke.sh`）
   - 用现有 wayland-client 探针建 layer surface，分别传三个 namespace，
     `wctl get_tree` 断言 `scope` 与节点顺序。
   - 用 `xdg_toplevel_tag_manager_v1` 探针设置/清除三个 tag，断言 `tag_kind`、
     `get_focus` 不落到 tag 窗口、`dump_scene` 中父节点正确。
3. **验证脚本**：`./tools/verify.sh --quick`（effects / no-effects 双构建）、
   `meson test -C build --suite quick`；涉及 scene 节点顺序的断言在两种构建下都跑。

## 7. 验收标准（DoD）

- [x] 三个 scope 字符串被正确解析，且 `wctl get_tree` 可见
      （`layer_surfaces[].scope`）。
- [x] desktop 在 background 层内压过其他背景 surface；launchpad/quick-launchpad
      在 top 层内位于其他面板之下；新兄弟 map 后不破坏该顺序。
- [x] 三个 tag 字符串被正确分类；撤销后回到普通窗口的父节点、层级与可聚焦性。
      （`wctl get_tree` 导出 `tag_kind` / `special_layer`。）
- [ ] privileged-overlay 在锁屏可见时不抢键盘焦点；沙箱客户端的该 tag 被拒绝
      且有 trace 记录。（前半已做：三者均 `focusable = false`；后半属 §4.6.1，
      未做。）
- [ ] snap-mask 窗口不可最大化/平铺、不进入三个列表、不作为吸附目标。
      （已做：不参与平铺、`wants_foreign_toplevel() = false`；列表跳过与吸附
      目标见 §4.5，未做。）
- [x] `check-layering.sh`、`verify.sh --quick`、`meson test --suite quick` 全绿，
      无新增 SKIP（54/54，effects 与 no-effects 双向均绿）。

## 7.1 已实现的 z 轴特判（P0，2026-12-12）

本节记录 z 轴相关部分落地到了哪些文件，方便评审时按图索骥。规则/策略的
完整数据模型见 [window-rules.md](window-rules.md)。

| 关注点 | 落点 |
| --- | --- |
| 三态合并的数据模型 | `include/window_rules.h`（`enum woodland_tri` / `struct woodland_view_policy`） |
| 纯计算引擎（零依赖，可单测） | `src/rules/matcher.c`、`src/rules/rules.c`（`rules_lib`） |
| 引擎接入 view | `src/shell/rule_apply.c`（`woodland_rule_evaluate_view`） |
| 求值时机 | `src/shell/shell.c` 的 `woodland_view_map()`，早于 `place_initial` |
| tag → 分类 | `src/shell/toplevel_state.c` 的 `woodland_view_tag_kind_from_string()` |
| tag → 层级 | `src/shell/focus.c` 的 `woodland_view_get_layer()` |
| tag → 场景树 reparent | `src/shell/focus.c` 的 `woodland_view_sync_special_state()` |
| 两棵专用树的生命周期 | `src/server/server.c`（建）/ `src/layer/layer.c`（`woodland_server_raise_special_trees`）/ `src/server/server.c`（销毁） |
| 锁屏之上保持覆盖层 | `src/session_lock/session_lock.c` |
| layer scope 解析 | `src/layer/layer.c` 的 `woodland_layer_scope_from_namespace()` |
| 层内 z 序重排 | `src/layer/layer.c` 的 `reorder_layer_by_scope()` / `woodland_layer_apply_scope_z()` |
| 不变量自检 | `src/shell/selfcheck.c` 的 `check_special_trees`（`special_trees_consistent`） |
| 可观测性 | `src/ipc/commands.c`：views 加 `tag_kind`/`special_layer`/`policy_*`；新增 `layer_surfaces[]` |

scene 根 z 序不变量（本次建立，`test_layer` 与 `special_trees_consistent` 双向守护）：

```
background < bottom < bottom-layer ... < overlay
           < popup_tree < snap_mask_tree < privileged_overlay_tree
```

`im_candidate_panel` 不单独建树，reparent 到 `popup_tree` 即可——它的语义就是
"跟随当前输入焦点的浮层"，物理上必须在 popup 之上、任何框架层之下。

## 8. 开放问题与风险

- **Q1（必须先验证）**：dde-shell 传入的 layer-shell `namespace` 是否就是
  `dde-shell/desktop` 等三个字符串？treeland 读的是 dde-wlroots 的 `scope` 字段，
  本设计假定它对应上游 `namespace`。验证办法：在 DDE 会话启动 woodland，
  `wctl get_tree | jq '.layers[] | {namespace}'` 对照；若不一致，需新增私有
  “set scope” 协议，本文 §4.1 的解析入口改成协议回调，其余设计不变。
- **Q2**：`privileged-overlay` 的安全策略选择（仅非沙箱 / 配置白名单 / 完全关闭）
  需产品决策；默认不能“谁都能自报”。
- **Q3**：launchpad cover 首版用纯色还是壁纸纹理；纹理需要复用
  `wallpaper.c` 的 surface，跨模块依赖要单独评估。
- **Q4**：显示桌面焦点移交、tag 类窗口的动画/特效差异属于后续阶段，
  本文不承诺；如要补，需先修订 [show-desktop.md](show-desktop.md) 的还原不变量。
- **风险**：层内顺序在 layer surface destroy / 输出热插拔时可能回退；
  `node_destroy` 是主清理点，重排函数必须容忍节点已失效（先判空）。
