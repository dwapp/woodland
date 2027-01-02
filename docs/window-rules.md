# 窗口规则（Window Rules）设计与实施规格

> 状态：**P0 已实现**（数据模型 + 纯计算引擎 + view 接线 + 可观测性；TOML
> 解析器与 `remember` 模式未做）  
> 目标：建立一套与配置格式解耦的窗口规则引擎。第一版用 `config.h` 静态初始化 C 结构体，未来叠加 TOML 解析，**匹配、策略合并、窗口状态管理代码一行不改**。  
> 适用范围：woodland 主仓 `src/`、`include/`、`tests/`。

---

## 实现状态（2026-12-12）

已落地：

| 组件 | 文件 | 说明 |
| --- | --- | --- |
| 数据模型 | `include/window_rules.h` | `enum woodland_tri`、`struct woodland_window_rule`、`struct woodland_view_policy`、`WOODLAND_RULE_DEFAULT` |
| glob 匹配 | `src/rules/matcher.c` | 手写大小写不敏感 `*` `?` `[seq]`，两指针回溯，不受 locale 影响 |
| 求值与合并 | `src/rules/rules.c` | 逐属性 priority 合并；同 priority 靠前者赢（`>` 而非 `>=`） |
| 零依赖库 | `src/rules/meson.build` | `link_with: []`，`test_window_rules` 只链它，作为分层哨兵 |
| view 接入 | `src/shell/rule_apply.c` | `woodland_rule_evaluate_view()`，在 `woodland_view_map()` 里早于 `place_initial` |
| 策略消费者 | `src/layout/layout.c`、`src/shell/shell.c`、`src/shell/toplevel_state.c` | `wants_tiling` / `view_wants_ssd` / `set_maximized` / `set_fullscreen` / `set_minimized` / `set_always_on_top` |
| 可观测 | `src/ipc/commands.c` | views 导出 `policy_*`（三态字符串）、`rules_matched`、`rules_matched_count` |

未做（见正文各节）：`remember` / `dynamic` / `force` 模式、
`skip_taskbar` 的实际生效路径（xdg-shell 无此请求，正确接缝是
`wants_foreign_toplevel()`，属 P1）、`geometry` 一次性动作的应用。

TOML 来源（`[[window_rule]]`）已接入：

| 组件 | 文件 | 说明 |
| --- | --- | --- |
| 行号 | `src/config/toml.{c,h}` | `toml_node.line` / `toml_table.line`；按行切分改用 `next_line()`（`strtok_r` 吞空行会让行号偏小），顺带修了 CRLF 文件被拒绝 |
| 解析 | `src/config/rules_parse.c` | 绕开 `toml_get_*`，直接查 `type`；类型/枚举/越界错误带行号，**整条丢弃**；未知键只打 INFO；校验复用 `woodland_rule_set_validate` |
| 存储 | `include/woodland_config.h` | `window_rules`（`woodland_rule_owned`，字符串池）+ 摊平数组 `flat_rules` |
| 切换 | `src/config/apply.c` | 先 `server->config = new`，再重建 `rule_set`，最后销毁旧 config（顺序反了会悬空）；已映射窗口重求值，一次性动作不重放 |

未做：`[general] window_rules_source` 的 A/B 开关、`window_rules_version`、内联表写法（`match_app_id = { glob = ... }`）、`tools/check-rules.sh`。

待办（评审遗留，按优先级）：

- [x] **TOML 加载路径调用 `woodland_rule_set_validate()`**：已在 `rules_parse.c` 逐条校验。
  跨条检查（目前只有重名）还没有接：现在是逐条各校验一次，重名要在整份规则收齐后再对
  `flat_rules` 整体校验一次。
- [ ] **晚到重求值 vs `apply = INITIAL`**：用户手动改过的状态（如取消最大化）不应被晚到的 tag /
  WM_CLASS 变化重新应用。方案：view 上加 `uint32_t rule_overridden` 位掩码（按
  `WOODLAND_POLICY_PROP_*` 编号），在 action 层置位（规则自己的 apply 直接调 setter，不经过
  action 层，不会误标），重求值时 policy 照常更新、apply 跳过已覆盖的属性，explain 标出
  `overridden by user`。DYNAMIC / FORCE 模式可复用（FORCE 忽略掩码，DYNAMIC 在条件不再满足时清位）。
- [x] **同时要求 maximized 与 fullscreen**：退出全屏后回到最大化。
  `presentation.restore_mode` 在进入全屏时记下来源（MAXIMIZED / NORMAL），
  退出全屏（`set_fullscreen(false)`）按它还原；规则同时命中两者时先最大化再全屏。
- [ ] **glob 的大小写**：`glob_match_ci` 一律不区分大小写，所以 `match.tag` 的 `glob` 与 `is`
  行为不同（`is` 区分大小写，与 app_id 一致）。应给 glob 加大小写参数，单独开 PR；在此之前以
  本条为准：**glob 不区分大小写**。
- [ ] 一次性效果（geometry / center / workspace / output）未参与 priority 合并。
- [ ] privileged-overlay 在非锁屏状态下也被设为不可聚焦，比 DoD 要求的更严。
- [ ] snap-mask 跨工作区常驻的行为需要对照 treeland 确认。
- [ ] 同优先级时"前者赢"的语义尚未写进用户文档。

单测：`tests/unit/test_window_rules.c`（17 组用例）。它抓出过两个真 bug：
glob 的 `[seq]` 漏掉区间首字符、`match_one` 漏检查 `enabled`。

---

## 0. 结论摘要（先看这个）

| 问题            | 结论                                                                                                                                                      |
| ------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 现有代码有规则系统吗？   | 没有。`view->tag` 注释明写"窗口规则还没做"，`woodland_config` 无 rules 段，`view_is_tiling()` / `view_wants_ssd()` 里没有规则判据。                                               |
| 需要引入 TOML 库吗？ | **不需要**。仓库已有自研 `src/config/toml.c`，支持 `[[数组表]]`、行号错误、类型查询，足够表达规则。                                                                                       |
| 引擎放哪个库？       | 纯计算的 `rules_lib`（`src/rules/`）**不链 shell**；应用器 `src/shell/rule_apply.c` 进 `shell_lib`。规则结构体定义在 `include/window_rules.h`，不依赖任何解析器。                       |
| 数据放哪？         | 规则数组挂在 `struct woodland_config` 上（`struct wl_list window_rules`），和 `output_rules` 完全同构。调整 `struct woodland_config` 不需要新的"配置来源"概念。                       |
| 与现有架构的接缝在哪？   | 三处：①`woodland_view_map()` 里 `place_initial` 之前；②`woodland_layout_view_wants_tiling()` 里加一条判据；③`woodland_action_run()` 新增 `WOODLAND_ACTION_SOURCE_RULE`。 |
| 第一版砍掉什么？      | `remember` 模式、`regex` 操作符、`WM_WINDOW_ROLE`、`opacity`（当前无渲染消费方）、`none`/`any` 嵌套组合，以及规则驱动的动态撤销（改为"启动期快照 + 重启生效"）。                                         |
| 最大风险          | 把匹配逻辑写进 `shell.c`/`focus.c`/`layout.c` 的回调里，形成第二套状态真值。本设计用"策略快照"（`struct woodland_view_policy`）把这条线钉死。                                                  |

---

## 1. 当前项目架构分析

### 1.1 窗口对象：唯一真值在 `struct woodland_view`

`include/view.h` 的四维状态分区是本次设计的全部读写基础：

| 维度               | 成员                                                          | 写入口                                                           | 备注                                           |
| ---------------- | ----------------------------------------------------------- | ------------------------------------------------------------- | -------------------------------------------- |
| Lifecycle        | `mapped` / `placed` / `destroying`                          | `woodland_view_map()` / `woodland_view_mark_placed()`         | `placed` 与 `mapped` 分离，`placed` 在下一次 map 时保持 |
| Presentation     | `presentation.mode` / `.restore_mode` / `.minimized` / `.restore_geometry` | `woodland_view_set_mode()` 及派生函数                              | `set_maximized/fullscreen` 最终都调 `set_mode`   |
| Focus            | `activated` / `attention`                                   | `woodland_view_set_activated()`                               | X11 没有可回读字段，必须缓存                             |
| Placement & Snap | `workspace` / `always_on_top` / `snapped_edges` / `outputs` | `move_to_workspace/move_to_output/set_snap/set_always_on_top` | `workspace` 允许 map 前预设                       |

元数据缓存：`title`、`app_id`、`tag`、`parent`、`deco_csd`、`ssd_overrides`、`effect`（blur region）、`dde_shell`。**X11 的 `class` / `window_type` / `skip_taskbar` / `override_redirect` 没有缓存到 view 上**，只能在 `view->xwayland_surface` 上实时读。

### 1.2 双后端统一

`enum woodland_view_type { XDG, XWAYLAND }` 加访问器 `woodland_view_surface/content_box/request_size/close/from_surface`，规则引擎只需要这两类 + `type` 就能做后端相关的匹配。

X11 元数据就绪时序（`src/xwayland/xwayland.c`）：

- `xwl_new_view` 末尾 → `set_title(xsurface->title)` + `set_app_id(instance ?: class)`
- `xwl_set_class` → 重算 `app_id`
- `xwl_set_window_type` → `xwl_update_deco` + `update_taskbar_presence`
- `xwl_set_override_redirect` 变 true → unmap、摘 listener、转 unmanaged

也就是说 **X11 窗口在 map 那一刻，`app_id` 和 `title` 已经就位**，但 `class` / `window_type` 可能晚到（`WM_CLASS` 在 XCreateWindow 之后才设，X 客户端常见）。

### 1.3 事件流

三条 `wl_signal`（`include/woodland.h:227-229`），全部 `data = struct woodland_view *`：

```c
struct wl_signal view_mapped;   /* 已放置、已聚焦、已建 SSD */
struct wl_signal view_unmapped; /* unmap 或即将销毁（先发这条再 free） */
struct wl_signal view_changed;  /* 标题 / app_id / 状态位 / 父窗 / 所属输出变化 */
```

并且 `view_changed` 的覆盖面比注释更广，已核实：

| 触发点                             | 是否 emit `view_changed`                            |
| ------------------------------- | ------------------------------------------------- |
| `woodland_view_set_title()`     | 是（`toplevel_state.c:124`）                         |
| `woodland_view_set_app_id()`    | 是（`:152`）                                         |
| `woodland_view_set_parent()`    | 是（`:164`）                                         |
| `woodland_view_set_activated()` | 是（`view_state.c:672/793`，`changed` 为真时）           |
| `woodland_view_set_mode()` 等    | 是（经 `view_project_presentation` 的 `emit_changed`） |
| `woodland_view_set_tag()`       | **否**（`toplevel_state.c:127-135`，只赋值不广播）          |

**`set_tag` 不广播是一个必须补的洞**——它是 DDE 生态里最常用的一类匹配键（`privileged-overlay` / `snap-mask` / `im-panel`），见 `docs/layer-scope-and-tag-special-cases.md`。

### 1.4 map 的精确顺序（`shell.c:372` 起）

```c
view->mapped = true;
/* 工作区：parent 继承 → 已预设(placed && workspace) → 光标所在输出的活动工作区 */
reparent 到 workspace->tree
wl_list_insert(&server->views, &view->link)
dde_shell->init_view(view)
woodland_view_restack(view)
woodland_trace_add("map", ...)
if (!view->placed) { mark_placed(view); woodland_view_place_initial(view); }   ← 规则必须在这之前
if (view->workspace) woodland_workspace_layout_arrange(view->workspace);      ← 成员表在此重建
if (!view->ssd && view_wants_ssd(view)) woodland_ssd_create(view);
if (active) woodland_focus_view(view, true);
...
woodland_signal_emit(&server->view_mapped, view);
```

注释明确：`arrange` 排在 SSD 之前"因为 arrange 会重建成员表并对齐装饰状态"。**结论：规则的应用必须整体前置到 `place_initial` 之前**，否则 `place_initial` 已经按默认策略摆完，`arrange` 已经按默认判据重建过成员表，规则只能事后纠正，叠加两套 trace 和两次 configure。


### 1.5 状态写入口（规则唯一允许触碰的 API）

| 意图        | 函数                                                      | 语义要点                                                                       |
| --------- | ------------------------------------------------------- | -------------------------------------------------------------------------- |
| 设几何（外框）   | `woodland_view_apply_outer_geometry(view, &box)`        | 外框减 SSD margins 得内容尺寸，下发 configure，重算 outputs                              |
| 设模式       | `woodland_view_set_mode/maximized/fullscreen`           | 三者互斥；`MAXIMIZED/FULLSCREEN` 与 `snapped_edges` 严格互斥；自动 `relayout_workspace` |
| 设工作区      | `woodland_view_move_to_workspace(view, ws, true)`       | **未映射时只记 `view->workspace = target` 直接 return**——天然支持规则 map 前生效            |
| 设输出       | `woodland_view_move_to_output(view, wo)`                | 未 mapped 返回 `REJECTED`                                                     |
| 设装饰       | `woodland_view_sync_layout_decoration(view)`            | 幂等，先判 `want_ssd` 与 `scheduled_mode` 再动                                     |
| 置顶/最小化/激活 | `set_always_on_top` / `set_minimized` / `set_activated` | 各自投影到协议与 SSD                                                               |
| 贴边        | `woodland_view_set_snap(view, edges, NULL)`             | 与 mode 互斥                                                                  |
| 关闭        | `woodland_view_close(view)`                             | 走协议，异步                                                                     |

**更高一层的统一入口**是 `woodland_action_run(server, &req)`（`include/action.h` + `src/shell/action.c`）。它已经有 `action_resolve_view`（空 view 取焦点）、`NO_VIEW/NO_WORKSPACE/UNSUPPORTED/REJECTED` 四值返回、以及 `woodland_trace_add` 记账。规则应用期的产物应当表达成 `struct woodland_action_request` 序列。


### 1.6 布局与规则的冲突（最关键的一条）

```c
/* src/layout/layout.c:180 */
static bool layout_view_wants_tiling(view, workspace, require_mapped)
{
    if (view->workspace && view->workspace != workspace) return false;
    if (view->destroying || !view->scene_tree) return false;
    if (require_mapped && !view->mapped) return false;
    if (view->presentation.mode != WOODLAND_VIEW_MODE_NORMAL) return false;
    if (view->presentation.minimized || view->snapped_edges != 0) return false;
    if (view->parent != NULL || view->override_redirect) return false;
    if (布局是 stacking) return false;
    return true;
}
```

而：

```c
/* src/shell/placement.c:808 */
bool woodland_view_is_floating(const struct woodland_view *view)
{
    return view->presentation.mode == WOODLAND_VIEW_MODE_NORMAL && view->snapped_edges == 0;
}
```

**`is_floating()` 不看布局成员表。** 所以：

- 在 **stacking 工作区**下，`wants_tiling` 恒 false，规则 `floating = true` 天然满足，不需要任何额外代码。
- 在 **master/scrolling/monocle 工作区**下，规则 `floating = true` 必须往 `layout_view_wants_tiling()` 里加一条"策略要求浮动"的判据，否则 `arange` 会直接接管几何，用户的浮动窗口被排成平铺。改 `is_floating()` 是不够的。

同一处还决定了：`woodland_layout_view_is_tiled()`（"是否真的在成员表里"）是 SSD 画不画、margins 是否为 0、是否忽略 move/resize 的唯一真值。规则改 decoration 时必须**在成员表重建之后**才准确——所以 map 内的注入点必须在 `arrange` 之前，让 `arrange` 内部的重建读到新策略。

### 1.7 已有配置系统

- `struct woodland_config`（`include/woodland_config.h`），`wl_list output_rules` 是现成的"规则链表"同构物。
- 加载链路：`woodland_config_load()` → `resolve_path()`（`$XDG_CONFIG_HOME/woodland/config.toml` → `~/.config/woodland/config.toml` → NULL）→ `parse_string()` → `default_init()` 兜底。
- 热重载：`woodland_config_reload()` 两阶段——Phase 1 只 `toml_parse` + `toml_free` 做语法校验（失败就保留旧配置并 `wlr_log`），Phase 2 才解析并 `woodland_config_apply()`。
- 容错哲学：认不出的枚举名、非法颜色、越界数值**一律当没写**（保留默认），不报错不退出。例如 `border_width` 不在 `[0,50)` 就丢弃，`parse_color` 失败就不置 `*_specified`。
- 废弃键先例：`[decorations] font/titlebar_height` 已迁走，读到就打 `WLR_INFO` 说明并忽略（`config.c:329`）。**这是规则 schema 版本演进的现成模板。**

### 1.8 内置 TOML 能力边界（决定 schema 长什么样）

已逐行核实：

| 能力              | 现状                                                                                    |
| --------------- | ------------------------------------------------------------------------------------- |
| `[name]` 表      | 支持，表名是**整串字面量**                                                                       |
| `[[name]]` 数组表  | 支持，`is_array_elem = true`，同一名字多次出现 → 链表相邻节点                                           |
| `[a.b]` 分层      | **不支持**，`toml_find_table(doc, "input.touchpad")` 只是精确匹配字面量 `"input.touchpad"`         |
| 内联表 `k = {a=1}` | 需核实解析器是否走 `TOML_TABLE` 分支；**设计上不使用**                                                  |
| 错误信息            | `set_err()` 已带 `line %d: %s`                                                          |
| 类型查询            | `toml_get()` 返回 `struct toml_value *`，带 `type` → **未知字段诊断可以实现**（遍历 `table->nodes` 对表） |
| 类型不符            | `toml_get_int()` 静默返回 default，无诊断                                                     |

最后一条对"显式 false vs 未设置"是致命的：`toml_get_bool(tbl, "floating", false)` 无法区分"键不存在"和"写了 false"。必须用 `toml_get()` 判 `NULL`，或判 `v->type == TOML_BOOL`。

### 1.9 调试设施

`src/ipc/commands.c` 的 `ipc_commands[]` 表一条记录同时承担"名字匹配（含别名）/ help 文档 / handler 分派"三件事。字段文档是 `struct ipc_field_doc { name, type, desc }` 数组，`IPC_FIELDS_LEN()` 算长度。新增命令只改这张表。

`get_tree` 的 `views[]` 已经导出了 `id/kind/z/title/app_id/tag/workspace/mode/tiled/activated/outer/content/deco{...}/ssd{...}`——**规则解释器所需的大部分输入已经在 JSON 里了**。

`woodland_trace_add(what, view_id, fmt, ...)` 是环形缓冲记账入口，`what` 是权威标签。

### 1.10 构建分层

```
src/meson.build 顺序：
  util → ui → trace → magnifier → output → cursor → dnd → capture
  → ssd → effect → shell → seat → workspace → layer → xwayland
  → ipc → protocol → config → ime → session_lock → server → wctl
```

`shell_lib` 已经合并了 `../layout/*.c`，注释说明"布局写几何要调 placement 的 apply_outer_geometry，而 shell 在 map/unmap/输出变化时要调 arrange —— 双向引用，拆成两个静态库会成环"。

`config_lib` 只链 `magnifier_lib`，**不链 shell**。`shell_lib` 不链 `config_lib`（config 通过 `server->config` 结构体访问）。

这个方向决定了：**规则引擎如果只做纯计算（输入 `struct woodland_view *` 的只读字段 + 规则数组，输出策略结构体），可以独立成 `rules_lib` 且谁都不链**；一旦它要调 `woodland_view_set_*`，就必须进 `shell_lib`。

---

## 2. 设计目标与约束

### 2.1 第一版必须解决（P0）

1. **静态初始化**：`static const struct woodland_window_rule my_rules[] = {...}` 可编译，不需要任何分配器、不需要运行时构造。
2. **三态语义**：每个可写属性必须能表达"未设置 / true / false"。未设置 ≠ false。
3. **确定性合并**：给定同一组规则和同一窗口状态，结果唯一且可解释——能回答"哪个属性最终来自哪条规则"。
4. **匹配键**：`app_id`、`title`、`tag`、X11 `class`/`instance`、`type`（xdg/xwayland）、`parent`（有/无 + parent.app_id）、`floating`、`fullscreen`、`maximized`、`minimized`、`workspace`、`output`。
5. **操作符**：`is`（精确）、`glob`（通配，大小写不敏感）。够用且无运行时风险。
6. **效果**：`floating`、`maximized`、`fullscreen`、`position`(x,y)、`size`(w,h)、`center`、`workspace`、`output`、`decoration`(server/client/none)、`always_on_top`、`skip_taskbar`、`minimized`。
7. **应用时机**：初次映射（first map）一次。
8. **可调试**：`wctl rules list` / `rules explain <id>` / `window inspect <id>`，能回答"匹配了哪几条、哪条赢了哪个属性、为什么别的没生效"。

### 2.2 明确定义"第一版不做"及理由

| 不做                        | 理由                                                                                                                     |
| ------------------------- | ---------------------------------------------------------------------------------------------------------------------- |
| `regex` 操作符               | 通配已覆盖 99% 场景（labwc 只支持 glob）。正则需要编译缓存、需要处理病态回溯，第一版引入等于给自己开一个 DoS 面。**保留 `enum` 值占位，解析时报"unsupported operator"便于后续加。**  |
| `all` / `any` / `none` 嵌套 | AND 是默认语义；OR 可以用两条同名不同 match 的规则表达（同一属性后者覆盖前者）。嵌套表达式需要 AST + 分配器，与"静态初始化"目标直接冲突。**真正的解法是"多条规则 + 优先级"，不是"单条规则的布尔表达式"。** |
| `remember`（记忆用户最后几何）      | 需要持久化 + 窗口身份识别 + 与 `restore_geometry` 语义打架。`presentation.restore_geometry` 已经被最大化/全屏占用。                                |
| `dynamic`（持续重应用）          | 与用户手动操作形成"我改你又改回去"的循环，需要一套"用户已接管"标记，成本远超收益。                                                                            |
| `force`（用户无法覆盖）           | 同样需要拦截层（在 `set_*` 里判规则），会污染所有写入口。                                                                                      |
| `opacity`                 | `appearance.window_opacity` 在 `woodland_config.h:180` 的注释里明写"无消费方"。规则先于渲染能力落地没有意义。                                     |
| `WM_WINDOW_ROLE`          | `wlr_xwayland_surface` 不暴露，需自行 `xcb_get_property`。第一版用 `class`/`instance` + `title` glob 已足够区分。                        |
| 用户手动修改后恢复                 | 见 §4.6，采用"启动期一次性应用"的因果模型，不做撤销。                                                                                         |

### 2.3 硬约束

- 纯 C23，无运行时、无脚本、无 GC。
- 引擎不依赖 `src/config/toml.h`——**头文件里不得出现 `toml_*`**。
- 规则匹配不得出现在 `shell.c` / `focus.c` / `layout.c` / `placement.c` 的回调里，只能通过 `rules_lib` 的公开函数。
- 每个新源文件顶部 `// SPDX-License-Identifier: GPL-2.0-only`。
- 保持 diff 最小，不顺手格式化。

---

## 3. Window Rule 数据模型

### 3.1 命名与放置

```
include/window_rules.h        规则数据结构 + 引擎 API（无解析器依赖）
src/rules/rules.c             匹配 + 合并（纯计算，可被单测直接链）
src/rules/matcher.c           glob 匹配、字段取值
src/shell/rule_apply.c        策略 → action/写入口（进 shell_lib）
src/config/config.c           新增 parse_window_rules()（阶段 2 用）
```

### 3.2 三态属性类型

```c
// include/window_rules.h
#ifndef WOODLAND_WINDOW_RULES_H
#define WOODLAND_WINDOW_RULES_H

#include <stdbool.h>
#include <stdint.h>

/*
 * 三态布尔：规则必须能区分"没提到这个属性"和"明确要求它为 false"。
 *
 * 这是整个规则系统最容易写错的地方。用 int 而不是 bool，是因为
 * 静态初始化写成 `.floating = WOODLAND_TRI_UNSET` 比 `.floating_set = false,
 * .floating = false` 少一行、也不会漏写 "_set" 导致半初始化。
 */
enum woodland_tri {
    WOODLAND_TRI_UNSET = 0, /* 规则没提到这个属性 */
    WOODLAND_TRI_FALSE = 1, /* 明确要求关闭 */
    WOODLAND_TRI_TRUE = 2,  /* 明确要求开启 */
};

struct woodland_tri_decode {
    bool set;
    bool value;
};

static inline struct woodland_tri_decode woodland_tri_decode(enum woodland_tri t)
{
    return (struct woodland_tri_decode){
        .set = (t != WOODLAND_TRI_UNSET),
        .value = (t == WOODLAND_TRI_TRUE),
    };
}
#endif
```

**为什么不用 `bool specified` + `bool value` 两字段**：静态数组里手写两字段容易漏；且 `memcmp` 比较规则、`wctl` 序列化都要多一层判断。`enum` 单字段，`UNSET=0` 是零值，`calloc` 出来的规则天然是"全未设置"，正好符合"零值 = 无约束"的不变量。

### 3.3 可选数值

同一个问题，尺寸/位置/工作区都是"必须有值才能用"。直接用 `bool *_set` 伴随字段——现有代码已经满地都是这个惯例（`placement_specified`、`snap_preview_color_specified`、`ssd.colors_specified`、`appearance.accent_set`）。保持一致比引入新抽象重要。

```c
/* -1 / 0 都不是好的哨兵：x 可以是负的（多输出布局里左屏是负数），
 * width 可以是 0（某些客户端合法）。所以一律配一个 *_set 位。 */
struct woodland_rule_geometry {
    bool x_set;
    int32_t x;
    bool y_set;
    int32_t y;
    bool width_set;
    int32_t width;  /* 外框宽（含 SSD 边距），与 apply_outer_geometry 同语义 */
    bool height_set;
    int32_t height;
};
```

**`width/height` 用"外框"语义**，与 `woodland_view_apply_outer_geometry()` 入参一致。若用内容尺寸，调用方每次都要自己做 margins 换算，而这套换算"只该有一份"（`shell/meson.build` 注释原话）。


### 3.4 Match 条件

```c
enum woodland_rule_match_op {
    WOODLAND_MATCH_NONE = 0,   /* 该字段未参与匹配 */
    WOODLAND_MATCH_IS,         /* 精确相等；对 X11 class/instance 大小写不敏感 */
    WOODLAND_MATCH_GLOB,       /* shell 通配：* ? [seq]，大小写不敏感 */
};

struct woodland_rule_match_string {
    enum woodland_rule_match_op op;
    const char *value;         /* 必须指向静态字符串或规则集的稳定存储 */
};

enum woodland_rule_type {
    WOODLAND_RULE_TYPE_NONE = 0,      /* 不按后端过滤 */
    WOODLAND_RULE_TYPE_XDG = 1,
    WOODLAND_RULE_TYPE_XWAYLAND = 2,
};

enum woodland_rule_parent {
    WOODLAND_RULE_PARENT_ANY = 0,     /* 不看父子关系 */
    WOODLAND_RULE_PARENT_REQUIRED = 1,/* 必须有父窗口（对话框/工具窗） */
    WOODLAND_RULE_PARENT_FORBIDDEN = 2,/* 必须没有父窗口（顶层主窗） */
};

struct woodland_rule_match {
    /*
     * app_id 口径统一：Wayland 取 `view->app_id`；X11 取 `view->app_id`
     * （= WM_CLASS 的 instance，见 xwayland.c 的 xwl_set_class）。这个口径
     * 与 labwc 的 identifier、woodland 现有的 foreign-toplevel 上报完全一致，
     * 不为规则另立一套。
     */
    struct woodland_rule_match_string app_id;
    struct woodland_rule_match_string title;
    struct woodland_rule_match_string tag;        /* xdg-toplevel-tag */
    /* X11 专用；Wayland 窗口上这两个条件视为"不匹配"（不是"跳过"） */
    struct woodland_rule_match_string x11_class;
    struct woodland_rule_match_string x11_instance;

    enum woodland_rule_type type;
    enum woodland_rule_parent parent;
    /* has_parent 已经由 parent 表达，parent.app_id 是附加条件 */
    struct woodland_rule_match_string parent_app_id;
    bool parent_app_id_requires_parent; /* 写了 parent_app_id 就自动置真 */

    /* 状态条件。三者都是三态：UNSET = 不提这个条件 */
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;

    char *workspace_name; /* NULL = 不限；匹配工作区名（"1".."N"），见 §15.1 */
};
```

**为什么 `x11_class` 在 Wayland 窗口上判"不匹配"而不是"跳过"**：如果一个规则写了 `x11_class = "Steam"`，它对 Wayland 窗口就不该生效；如果跳过这个条件，`type` 又是 NONE，规则会命中所有 Wayland 窗口。判不匹配是唯一安全的选择。

**"属性不存在" vs "属性为空"**：

- `app_id` 为 NULL（Wayland 握手期、X11 还没设 WM_CLASS）→ 所有非 NONE 的 app_id 条件**判不匹配**（不跳过）。这是"未就绪不可信"。
- `app_id` 为空串 `""` → 按字符串比较，`is ""` 能命中，`glob "*"` 也能命中（`*` 匹配空串）。
- 设计上**不区分**这两者，因为区分需要一个"就绪"标志位，而现在 `view->app_id` 没有。第一版靠"map 前元数据已就位"这个事实保证（§3.7），X11 的 `class` 晚到用 `view_changed` 重算覆盖（§7.3）。


### 3.5 Effects

```c
enum woodland_rule_decoration {
    WOODLAND_RULE_DECO_UNSET = 0,
    WOODLAND_RULE_DECO_SERVER = 1, /* 强制 SSD：相当于 deco_csd = false */
    WOODLAND_RULE_DECO_CLIENT = 2, /* 强制 CSD：相当于 deco_csd = true */
    WOODLAND_RULE_DECO_NONE = 3,   /* 不画任何装饰（P0 之外，见 §11） */
};

struct woodland_rule_effects {
    /* ---- 持续属性（每次策略求值都参与合并）---- */
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;
    enum woodland_tri always_on_top;
    enum woodland_tri skip_taskbar;
    enum woodland_rule_decoration decoration;

    /* ---- 一次性动作（只在 first map 求值，不进持续快照）---- */
    struct woodland_rule_geometry geometry; /* position / size 分开也能表达 */
    bool center;                            /* 居中：仅在未给 x/y 时生效 */
    char *workspace_name;                   /* 目标工作区名（"1".."N"），见 §15.1 */
    char *output_name;                      /* 目标输出名 */
};
```

**关键区分**：

- **持续属性**进入 `struct woodland_view_policy`，代表"这个窗口应该处于什么状态"，随状态变化重新求值。
- **一次性动作**只在 `first_map` 事件求值，产生 `struct woodland_action_request` 立即执行一次，执行完就不再有"应该"的概念。这样 `position` 不会在每次 relayout 时把用户拖走的窗口拽回来。

`center` 与 `geometry.x/y` 冲突时：**显式 x/y 优先**，`center` 只补缺。这与 `place_initial` 内部的"给了 position_hint 就不居中"逻辑同向。


### 3.6 规则本体

<span style="color:rgb(69, 176, 118)">docs/layer-scope-and-tag-special-cases.md</span>  
 

`enabled` 用 `bool` 而不是 `enum tri`：规则本身的"启用/禁用"是二值的，没有"未设置"的语义——不写就是启用。静态初始化时漏写 `enabled` 会导致规则被静默关掉，这是个真实的坑。

**解法**：提供 `WOODLAND_RULE_DEFAULT` 宏 + 设计检查器（§10.3）在编译期/单测里断言"所有内置规则的 `enabled` 与 `events` 都已显式初始化"。

```c
#define WOODLAND_RULE_DEFAULT                                        \
    {                                                                \
        .enabled = true,                                             \
        .events = WOODLAND_RULE_ON_FIRST_MAP,                        \
        .apply = WOODLAND_RULE_APPLY_INITIAL,                        \
    }
```

### 3.7 应用模式

```c
enum woodland_rule_apply {
    WOODLAND_RULE_APPLY_INITIAL = 0, /* 只在 first map 应用一次 */
    WOODLAND_RULE_APPLY_DYNAMIC,     /* 保留：状态变化时重算（第一版不支持） */
    WOODLAND_RULE_APPLY_FORCE,       /* 保留：阻止用户覆盖（第一版不支持） */
    WOODLAND_RULE_APPLY_REMEMBER,    /* 保留：记住用户最终几何（第一版不支持） */
};
```

**为什么第一版只做 `INITIAL`**：

| 模式         | 与用户手动操作的冲突                                                  | 成本                     |
| ---------- | ----------------------------------------------------------- | ---------------------- |
| `INITIAL`  | 无。只在那一次 map 时刻决策，之后一切归用户                                    | 一次性，可测                 |
| `DYNAMIC`  | 用户在运行期改，下次属性变化又被规则改回去 → 需要"用户已接管"标记集，且要定义"接管"的粒度（按属性？按窗口？）  | 需要新的 view 字段 + 所有写入口检查 |
| `FORCE`    | 同上，且用户永远改不了，需要 UI 反馈解释为什么点了没反应                              | 需要拦截层 + 拒绝理由链路         |
| `REMEMBER` | 与 `restore_geometry`（已被 max/fullscreen 占用）语义重叠；需要持久化文件与窗口身份 | 持久化 + 身份识别             |

`REMEMBER` 的持久化尤其与本设计的一个原则冲突：`server->config` 是**只读来源**，`apply.c` 的注释明确"文件是持久化来源，协议只改此刻"。让规则回写 config 会破坏这条。

### 3.8 内存所有权与生命周期

三阶段各有明确的所有权模型：

| 阶段                 | 存储                                                                 | 所有权                      | 释放                                  |
| ------------------ | ------------------------------------------------------------------ | ------------------------ | ----------------------------------- |
| 阶段 1：`config.h` 静态 | `.rodata` 中的 `static const struct woodland_window_rule[]`          | 编译期，永不释放                 | 无                                   |
| 阶段 2：TOML          | `woodland_config.window_rules` 的 `wl_list`，每节点 `calloc` + `strdup` | `struct woodland_config` | `woodland_config_destroy()` 遍历 free |
| 阶段 3：编译后规则集        | `struct woodland_rule_set`，一次性构建                                   | `rules_lib`              | `woodland_rule_set_finish()`        |

**字符串一律 `const char *`，引擎从不 `free`、从不修改、从不接管入参所有权。** 这与 `woodland_view_set_title()` 的"重分配 + 广播，不接管入参所有权"完全同向。阶段 2 的 `strdup` 责任在解析器，阶段 1 是字面量。

规则集结构：

```c
struct woodland_rule_set {
    /*
     * rules 指向的数组由谁拥有，由构建方式决定：
     *   - 静态配置：指向 .rodata 的数组，count 由 ARRAY_LEN 算出
     *   - TOML 配置：指向 config 里 wl_list 摊平出来的 calloc 数组
     * 引擎只读，不 free。
     */
    const struct woodland_window_rule *rules;
    size_t count;
    /* 编译期算好的"最大 priority"，用于合并时一次确定遍历顺序 */
    int32_t priority_min;
    int32_t priority_max;
};
```

---

## 4. 规则引擎架构


### 4.1 模块划分与职责

```
            ┌──────────────────────────┐
            │ 配置来源（彼此独立）      │
            │  A. config.h 静态数组     │   ← 第一版
            │  B. TOML → woodland_config│   ← 第二版
            └────────────┬─────────────┘
                         │ 都是 const struct woodland_window_rule[]
                         ▼
            ┌──────────────────────────┐
            │ struct woodland_rule_set │   ← 唯一的引擎输入
            └────────────┬─────────────┘
                         ▼
   ┌────────────────────────────────────────────┐
   │ rules_lib（纯计算，不链 shell / 不链 config）│
   │  matcher : match_rule(view, rule) → bool    │
   │  engine  : evaluate(view, set) → policy     │
   └────────────────────┬───────────────────────┘
                        │ struct woodland_view_policy
                        ▼
   ┌────────────────────────────────────────────┐
   │ src/shell/rule_apply.c（进 shell_lib）       │
   │  resolve → action request 序列              │
   │  apply   → woodland_action_run() / 写入口   │
   └────────────────────┬───────────────────────┘
                        ▼
             窗口状态（view_state / placement / layout / ssd）
```

对应任务书期望的模块命名：

| 期望名                  | 落点                                                 | 说明                          |
| -------------------- | -------------------------------------------------- | --------------------------- |
| WindowMetadata       | `struct woodland_rule_view_info`                   | 只读快照，一次求值构造一次，避免重复跨模块取字段    |
| WindowRule           | `struct woodland_window_rule`                      | 见 §3.6                      |
| WindowMatcher        | `src/rules/matcher.c`：`woodland_rule_match_view()` | 单规则判定，纯函数                   |
| WindowRuleEngine     | `src/rules/rules.c`：`woodland_rule_evaluate()`     | 遍历 + 合并，纯函数                 |
| WindowPolicy         | `struct woodland_view_policy`                      | 合并结果，逐属性带来源                 |
| WindowPolicyResolver | 同上（resolve 是 evaluate 的一部分）                        | **不另立模块**——拆开只会多一层"谁先谁后"的疑问 |
| WindowPolicyApplier  | `src/shell/rule_apply.c`                           | 策略 → action 请求              |

**故意合并 Resolver 与 Engine**：任务是"按属性独立算优先级，取赢家"。这本质上是一次遍历 + 一个 per-property 的 `best_priority[]` 数组，拆成两个模块只会让"engine 负责什么"变模糊。

### 4.2 WindowMetadata 快照

```c
// include/window_rules.h
struct woodland_rule_view_info {
    /* 后端 */
    bool is_xwayland;
    /* 元数据 */
    const char *app_id;    /* 可能为 NULL */
    const char *title;     /* 可能为 NULL */
    const char *tag;       /* 可能为 NULL */
    const char *x11_class;    /* 仅 X11，可能为 NULL */
    const char *x11_instance; /* 仅 X11，可能为 NULL */

    /* 关系 */
    bool has_parent;
    const char *parent_app_id;

    /* 状态 */
    bool floating;   /* 由调用方给出，见 §4.3 */
    bool maximized;
    bool fullscreen;
    bool minimized;
    const char *workspace_name; /* 工作区名，不是 id，见 §15.1 */
};
```

这个结构体**不 include `view.h`**，只收 `const char *` 和 bool。好处：

1. `rules_lib` 可以只链 `util_lib`，单测里能手工构造任意组合，不需要 `test_server_init()`。
2. 未来接 layer-shell、treeland 别的对象时，只要能填出这个结构体就能复用引擎。

填充函数放在 `src/shell/rule_apply.c`（因为只有它能看到 `view->xwayland_surface`）：

```c
static void rule_info_from_view(struct woodland_rule_view_info *info,
                                const struct woodland_view *view, ...);
```


### 4.3 `floating` 条件从哪里取

这是本次设计里最容易出错的一个语义点。三处"floating"含义不同：

| 概念                                    | 真值来源                                            |
| ------------------------------------- | ----------------------------------------------- |
| `woodland_view_is_floating()`         | `mode == NORMAL && snapped_edges == 0`，**不看布局** |
| `woodland_layout_view_wants_tiling()` | 看布局模式 + 一堆状态，**才是"是否被平铺"**                      |
| `woodland_layout_view_is_tiled()`     | **是否真的在成员表里**，延迟到 `arrange` 之后才准                |

规则匹配里的 `floating` 条件，语义应该是"用户看到的：窗口是否是自由浮动的"，即 **`!woodland_layout_view_wants_tiling(view, workspace)`**。这样：

- stacking 工作区里所有窗口都 `floating = true`（符合直觉）
- master 工作区里的非成员窗口 `floating = true`
- 规则写了 `floating = true` 的窗口，在 master 工作区下匹配到之后，`wants_tiling` 变成 false（规则本身参与判定，见 §4.3.1），于是自洽

而在 `first_map` 时刻 `arrange` 还没跑，`wants_tiling` 用的是 `require_mapped=true` 分支——此时 `view->mapped == true`（`map()` 第一行就置了），所以没问题。

#### 4.3.1 会自指的悖论与解法

"`floating` 条件" 和 "`floating` 效果" 是同名字段，会产生自指：规则 R 说"if floating then force floating"，求值时 `floating` 取决于 R 是否命中，R 是否命中又取决于 `floating`……

**解法：条件和效果的 `floating` 语义分离。**

- **条件** `match.floating` 只读"布局判据的当前结论"（`!wants_tiling(view, ws)`），**不读规则效果**。
- **效果** `effects.floating` 写进 `view->policy.floating`，而 `wants_tiling()` 读 `view->policy.floating`。

于是 `wants_tiling` 里加的那一条判据读的是**已求值的策略**，不是重新跑匹配。时序上：`first_map` 求值 → 写 policy → `arrange` 读 policy。**单向，无自指。**

代价是"规则对 floating 的改变不会触发该规则本身的重匹配"——这正是我们想要的（`INITIAL` 模式的定义）。

`wants_tiling()` 里的新判据：

```c
/* src/layout/layout.c，加在 mode 检查之后 */
if (view->policy.floating == WOODLAND_TRI_TRUE) {
    return false; /* 规则声明浮动：不进成员表 */
}
```

注意是 `TRI_TRUE` 判等，不是 `!UNSET`。`TRI_FALSE`（规则强制平铺）不在这里处理——它要走 `arrange` 后主动 `add`，属于 P1（见 §11）。


### 4.4 策略结构体（合并结果）

```c
// include/window_rules.h

/* 逐属性记录"这个值来自哪条规则"，是 rules explain 的全部数据来源 */
struct woodland_policy_source {
    int32_t rule_index;   /* -1 = 没有规则提供，来自默认值 */
    int32_t priority;
};

struct woodland_view_policy {
    /* 三态属性 */
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;
    enum woodland_tri always_on_top;
    enum woodland_tri skip_taskbar;
    enum woodland_rule_decoration decoration;

    /* 来源（与上面一一对应）。用定长数组避免为 6 个字段写 6 个成员 */
    struct woodland_policy_source source[WOODLAND_POLICY_PROP_COUNT];

    /* 命中的规则索引列表（用于 explain；上限防止恶意配置撑爆内存） */
    int32_t matched[WOODLAND_POLICY_MAX_MATCHED];
    size_t matched_count;
    /* 第一条命中的规则（= 最低优先级中的第一条），用于快速判定"有没有规则" */
    bool any_matched;
};

enum woodland_policy_prop {
    WOODLAND_POLICY_PROP_FLOATING = 0,
    WOODLAND_POLICY_PROP_MAXIMIZED,
    WOODLAND_POLICY_PROP_FULLSCREEN,
    WOODLAND_POLICY_PROP_MINIMIZED,
    WOODLAND_POLICY_PROP_ALWAYS_ON_TOP,
    WOODLAND_POLICY_PROP_SKIP_TASKBAR,
    WOODLAND_POLICY_PROP_DECORATION,
    WOODLAND_POLICY_PROP_COUNT,
};

#define WOODLAND_POLICY_MAX_MATCHED 16
```

`source[]` 用定长数组 + enum 下标，避免"加一个属性要改三处（结构体成员 / 合并代码 / 解释代码）"。合并代码可以写成基于 enum 的循环。

存到 view 上：

```c
/* include/view.h，放在 Placement & Snap 区 */
/*
 * 规则引擎算出的策略快照。零值 = 没有任何规则命中 = 全部走默认。
 *
 * 它存在的唯一理由：让 wants_tiling() / view_wants_ssd() / place_initial()
 * 这类"到处被问"的判据有一个稳定、可解释、可 wctl 导出的输入，而不是让
 * 它们各自重跑一遍匹配。求值只在 first_map 与 reload 发生，代价可忽略。
 */
struct woodland_view_policy policy;
```

### 4.5 计算流程

```c
/**
 * 求值：给定窗口元数据快照与规则集，算出最终策略。
 *
 * 纯函数：不碰 server、不碰 view、不做任何 IO。相同输入必然相同输出，
 * 这是它可被单测直接覆盖的原因。
 */
void woodland_rule_evaluate(const struct woodland_rule_set *set,
                           const struct woodland_rule_view_info *info,
                           struct woodland_view_policy *out);
```

内部流程（每个属性独立算赢家）：

```
for prop in [FLOATING, MAXIMIZED, ...]:
    best_priority[prop] = INT32_MIN
    for i, rule in rules:                    // 数组顺序 = 配置书写顺序
        if !rule.enabled: continue
        if !(rule.events & FIRST_MAP): continue
        if !match(rule, info): continue
        // 命中：记录到 matched[]（去重、上限 MAX_MATCHED）
        p = rule.effects.<prop>
        if p == UNSET: continue              // 未设置不参与竞争
        if rule.priority > best_priority[prop]:
            best_priority[prop] = rule.priority
            policy.<prop> = p
            source[prop] = { i, rule.priority }
        // 相等：不更新 → 第一条赢（稳定，可预测）
```

两个嵌套循环但规则数 <100 时开销可忽略。不建索引，理由见 §7.5。


### 4.6 合并规则（完整语义表）

| 情形                                                  | 结果                         | 理由                    |
| --------------------------------------------------- | -------------------------- | --------------------- |
| 多条规则命中同一属性，priority 不同                              | **priority 大的赢**           | 显式可调，符合"用户自定义压默认"     |
| priority 相同                                         | **数组中位置靠前的赢**（`>` 而非 `>=`） | 稳定；且配置书写顺序天然是"先写的更基础" |
| 一条规则设了 `floating = TRI_FALSE`，另一条更高优先级设 `TRI_UNSET` | FALSE 赢                    | UNSET 根本不参与竞争         |
| 所有规则都是 UNSET                                        | 该属性 `UNSET`，行为走合成器默认       | "未设置 ≠ false"         |
| 规则的 match 不再成立                                      | 见下                         |                       |
| 用户手动改了某个属性                                          | 见下                         |                       |

**"规则不再匹配后如何恢复"**——这是 `INITIAL` 模式的因果模型必须说清楚的地方：

本设计采用 **"启动期一次性应用"** 模型：

1. 规则在 `first_map` 那一瞬间求值，结果写入 `view->policy` 并立即执行一次性动作。
2. 之后 `view->policy` **作为常量存在**，不再随元数据变化重新求值（除非 reload）。
3. 用户手动改（`set_maximized(true)`）会覆盖**状态**（`presentation.mode`），但**不改 policy**。

因此语义是：

| 属性                                           | 用户改了之后                                                                  | 是否恢复             |
| -------------------------------------------- | ----------------------------------------------------------------------- | ---------------- |
| 一次性动作（position/size/center/workspace/output） | 与规则无关了                                                                  | 不恢复              |
| `floating`                                   | 用户 tile 了窗口 → `snapped_edges != 0` → `wants_tiling` 为 false，与 policy 无关 | 不恢复              |
| `decoration`                                 | 用户没法手动改（无 UI 入口）                                                        | 保持在 policy 决定的结果 |
| `always_on_top`                              | 用户切了就切了，`view->always_on_top` 变了但 policy 没变                             | 不恢复              |

**关键点：`policy` 是"意图"，`view` 字段是"事实"。** 谁读谁必须清楚：

- `wants_tiling()` 读 `policy.floating`（意图）→ 意图说浮动，就永远不进成员表，尽管用户可能去拖它。这符合"规则声明这个应用是浮动的"直觉。
- `woodland_view_is_floating()` 读事实（`mode` + `snapped_edges`）→ 用于放置决策和窗口菜单可用性，读事实是对的。
- `view_wants_ssd()` 读 `policy.decoration` + 事实（是否 tiled）→ 两者都要。

**"是否记录规则来源便于调试"**：`source[]` 就是答案。`rules explain` 输出"属性 X 来自 rule #3（name=..., priority=10）；rule #1 也设了 X（priority=0），被覆盖"。

### 4.7 不做什么（架构级的负面约束）

1. **不在 `shell.c` 里写 `if (strcmp(view->app_id, "foo") == 0)`。** 这是任务书明确禁止的"散布匹配"。
2. **不在 `view.h` 里加 `struct woodland_window_rule *rules[]`。** 规则数组归 config/rule_set，view 只存**求值结果**（policy）。存指针会让 view 的生命周期依赖 config 的 reload 时机，reload 一次就有悬垂指针风险。
3. **不让 `rules_lib` include `woodland.h`。** 一旦 include，它就被迫理解 `struct woodland_server`，单测成本陡增，且渲染了"引擎需要全局状态"的错误印象。
4. **不在 `set_maximized()` 里判规则。** 那会把规则变成"拦截层"，与 `INITIAL` 模型冲突，且污染所有写入口。

---

## 5. `config.h` 完整设计

### 5.1 设计思路

任务书要求"配置接口应该简洁，不能为了未来 TOML 的兼容性牺牲 C 配置的可读性"。落地策略：

- **不需要"配置源"抽象层**。`config.h` 不是一种"配置来源"，它就是**引擎的输入数据**。用户把 `static const struct woodland_window_rule[]` 交给 `woodland_rule_engine_init(server, rules, ARRAY_LEN(rules))` 即可。
- **结构体字段名与 TOML 键同名**，但 TOML 用扁平 key（`match.app_id` 样式靠字符串约定，不靠解析器分层，见 §6）。两者映射是机械的，不需要两套词汇表。
- **不提供宏 DSL**。用户可以用 `WOODLAND_RULE_DEFAULT` 展开默认值，但没有 `RULE("name", "app_id", ...)` 这类位置参数宏——一旦有了宏，字段加一个就是破坏性变更，且错误信息变成"macro expansion"。


### 5.2 `include/window_rules.h`（可直接使用）

```c
// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口规则：数据模型 + 纯计算引擎。
 *
 * 设计边界（改这个文件前请先读）：
 *   1. 本头文件**不包含任何解析器**（config.h 与 TOML 都在它之上）。
 *   2. 本头文件**不包含 view.h / woodland.h**——引擎只吃
 *      struct woodland_rule_view_info 这个只读快照，这样单元测试可以直接
 *      构造任意窗口组合，不需要拉起 server。
 *   3. 字符串一律 const char *，由调用方保证生命周期；引擎从不 free。
 *   4. 零值 = "无约束"。calloc 出来的规则天然是"全部未设置"。
 */
#ifndef WOODLAND_WINDOW_RULES_H
#define WOODLAND_WINDOW_RULES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ==================== 三态布尔 ==================== */

enum woodland_tri {
    WOODLAND_TRI_UNSET = 0, /* 规则没提到 */
    WOODLAND_TRI_FALSE = 1, /* 明确关闭 */
    WOODLAND_TRI_TRUE = 2,  /* 明确开启 */
};

struct woodland_tri_decode {
    bool set;
    bool value;
};

static inline struct woodland_tri_decode woodland_tri_decode(enum woodland_tri t)
{
    struct woodland_tri_decode d = {.set = (t != WOODLAND_TRI_UNSET),
                                    .value = (t == WOODLAND_TRI_TRUE)};
    return d;
}

/* ==================== 匹配 ==================== */

enum woodland_rule_match_op {
    WOODLAND_MATCH_NONE = 0,
    WOODLAND_MATCH_IS = 1,   /* 精确；X11 class/instance 大小写不敏感 */
    WOODLAND_MATCH_GLOB = 2, /* * ? [seq]；大小写不敏感 */
};

struct woodland_rule_match_string {
    enum woodland_rule_match_op op;
    const char *value;
};

enum woodland_rule_type {
    WOODLAND_RULE_TYPE_ANY = 0,
    WOODLAND_RULE_TYPE_XDG = 1,
    WOODLAND_RULE_TYPE_XWAYLAND = 2,
};

enum woodland_rule_parent {
    WOODLAND_RULE_PARENT_ANY = 0,
    WOODLAND_RULE_PARENT_REQUIRED = 1,  /* 必须有父（对话框/工具窗） */
    WOODLAND_RULE_PARENT_FORBIDDEN = 2, /* 必须无父（顶层主窗） */
};

struct woodland_rule_match {
    struct woodland_rule_match_string app_id;
    struct woodland_rule_match_string title;
    struct woodland_rule_match_string tag;
    struct woodland_rule_match_string x11_class;    /* 仅 X11 */
    struct woodland_rule_match_string x11_instance; /* 仅 X11 */
    struct woodland_rule_match_string parent_app_id;

    enum woodland_rule_type type;
    enum woodland_rule_parent parent;
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;
    const char *workspace_name; /* 工作区名 "1".."N"；NULL = 不限。见 §15.1 */
};

/* ==================== 效果 ==================== */

enum woodland_rule_decoration {
    WOODLAND_RULE_DECO_UNSET = 0,
    WOODLAND_RULE_DECO_SERVER = 1, /* 强制 SSD */
    WOODLAND_RULE_DECO_CLIENT = 2, /* 强制 CSD */
};

/*
 * 外框几何。全 *_set 为 false 时不生效。
 * 尺寸是**外框**（含 SSD 边距），与 woodland_view_apply_outer_geometry 同口径。
 */
struct woodland_rule_geometry {
    bool x_set;
    int32_t x;
    bool y_set;
    int32_t y;
    bool width_set;
    int32_t width;
    bool height_set;
    int32_t height;
};

struct woodland_rule_effects {
    /* 持续属性：写进 view->policy */
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;
    enum woodland_tri always_on_top;
    enum woodland_tri skip_taskbar;
    enum woodland_rule_decoration decoration;

    /* 一次性动作：只在 first map 求值并立刻执行 */
    struct woodland_rule_geometry geometry;
    bool center;           /* 仅在未显式给 x/y 时生效 */
    const char *workspace_name;
    const char *output_name;
};

/* ==================== 规则 ==================== */

enum woodland_rule_event {
    WOODLAND_RULE_ON_FIRST_MAP = 1u << 0,
};

enum woodland_rule_apply {
    WOODLAND_RULE_APPLY_INITIAL = 0,
    /* 以下值第一版不实现，解析到时报错。占位是为了让 TOML 的未知值诊断
     * 能给出"已保留但未实现"而不是"打字错了"。 */
    WOODLAND_RULE_APPLY_DYNAMIC = 1,
    WOODLAND_RULE_APPLY_FORCE = 2,
    WOODLAND_RULE_APPLY_REMEMBER = 3,
};

struct woodland_window_rule {
    const char *name; /* NULL = 匿名，wctl 显示 "#<index>" */
    int32_t priority; /* 大的先赢；范围 [-1000, 1000] */
    bool enabled;
    uint32_t events; /* WOODLAND_RULE_ON_* 位掩码 */
    enum woodland_rule_apply apply;
    struct woodland_rule_match match;
    struct woodland_rule_effects effects;
};

/* 静态初始化的默认值。省略项靠它，避免"漏写 enabled 导致规则静默失效" */
#define WOODLAND_RULE_DEFAULT                                          \
    {                                                                  \
        .enabled = true,                                               \
        .events = WOODLAND_RULE_ON_FIRST_MAP,                          \
        .apply = WOODLAND_RULE_APPLY_INITIAL,                          \
    }

/* ==================== 窗口只读快照 ==================== */

struct woodland_rule_view_info {
    bool is_xwayland;
    const char *app_id;
    const char *title;
    const char *tag;
    const char *x11_class;    /* X11 only */
    const char *x11_instance; /* X11 only */

    bool has_parent;
    const char *parent_app_id;

    bool floating; /* = !woodland_layout_view_wants_tiling() */
    bool maximized;
    bool fullscreen;
    bool minimized;
    const char *workspace_name; /* 见 §15.1：用名字，不用 id */
};

/* ==================== 策略 ==================== */

enum woodland_policy_prop {
    WOODLAND_POLICY_PROP_FLOATING = 0,
    WOODLAND_POLICY_PROP_MAXIMIZED,
    WOODLAND_POLICY_PROP_FULLSCREEN,
    WOODLAND_POLICY_PROP_MINIMIZED,
    WOODLAND_POLICY_PROP_ALWAYS_ON_TOP,
    WOODLAND_POLICY_PROP_SKIP_TASKBAR,
    WOODLAND_POLICY_PROP_DECORATION,
    WOODLAND_POLICY_PROP_COUNT,
};

#define WOODLAND_POLICY_MAX_MATCHED 16

struct woodland_policy_source {
    int32_t rule_index; /* -1 = 无规则提供 */
    int32_t priority;
};

struct woodland_view_policy {
    enum woodland_tri floating;
    enum woodland_tri maximized;
    enum woodland_tri fullscreen;
    enum woodland_tri minimized;
    enum woodland_tri always_on_top;
    enum woodland_tri skip_taskbar;
    enum woodland_rule_decoration decoration;

    struct woodland_policy_source source[WOODLAND_POLICY_PROP_COUNT];

    int32_t matched[WOODLAND_POLICY_MAX_MATCHED];
    size_t matched_count;
    bool any_matched;
};

/* ==================== 规则集 ==================== */

struct woodland_rule_set {
    const struct woodland_window_rule *rules; /* 引擎只读 */
    size_t count;
};

/* ==================== 引擎 API（纯函数） ==================== */

void woodland_rule_set_init(struct woodland_rule_set *set,
                           const struct woodland_window_rule *rules, size_t count);

/**
 * 单条规则的匹配判定。纯函数，可在单测里对任意组合断言。
 *
 * info 里为 NULL 的字段：非 NONE 的对应条件**判不匹配**（不是跳过）。
 * 唯一例外是 parent_app_id：它隐含 parent_required，见实现。
 */
bool woodland_rule_match_one(const struct woodland_window_rule *rule,
                             const struct woodland_rule_view_info *info);

/**
 * 求值：遍历规则集，逐属性算出赢家。
 * out 必须先被清零（或自上次求值后复用——本函数不保留旧值）。
 */
void woodland_rule_evaluate(const struct woodland_rule_set *set,
                           const struct woodland_rule_view_info *info,
                           struct woodland_view_policy *out);

/**
 * 生成给 wctl rules explain 用的人类可读摘要。返回写入的字节数。
 * 只依赖 policy + set，不碰 server，因此能在单测里断言输出。
 */
size_t woodland_rule_explain(const struct woodland_rule_set *set,
                             const struct woodland_rule_view_info *info,
                             const struct woodland_view_policy *policy, char *buf,
                             size_t buflen);

/* 通配匹配（暴露给单测；内部也用它）。大小写不敏感，无递归回溯 */
bool woodland_rule_glob_match(const char *pattern, const char *value);

#endif /* WOODLAND_WINDOW_RULES_H */
```

### 5.3 配置示例（`config.h`）

一个贴近本仓真实场景（DDE + 常用应用）的示例：

```c
// SPDX-License-Identifier: GPL-2.0-only
/*
 * 窗口规则（静态配置版）。
 *
 * 这是引擎的**输入数据**，不是引擎的一部分：删掉这个文件、换成一个 TOML
 * 解析出来的数组，引擎与 shell 侧的应用代码一行都不用改。
 */
#include "window_rules.h"

static const struct woodland_window_rule woodland_builtin_window_rules[] = {
    /*
     * 1. 面板类：固定位置、置顶、不进任务栏。
     *    tag 优先于 app_id：dde-shell 的浮层靠 tag 区分，app_id 全都一样。
     */
    {
        .name = "dde-panel",
        .priority = 100,
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .apply = WOODLAND_RULE_APPLY_INITIAL,
        .match = {
            .tag = {.op = WOODLAND_MATCH_IS, .value = "privileged-overlay"},
        },
        .effects = {
            .floating = WOODLAND_TRI_TRUE,
            .always_on_top = WOODLAND_TRI_TRUE,
            .skip_taskbar = WOODLAND_TRI_TRUE,
        },
    },

    /* 2. 输入法候选窗：浮动、不抢焦点以外什么都不做，但必须不进平铺 */
    {
        .name = "im-panel",
        .priority = 90,
        /* 省略 .enabled / .events / .apply：这三项没写就是"启用 / first-map / initial"。
         * 注意这是本设计**唯一**允许省略的地方——数值与匹配条件省略 = 不生效，
         * 而 enabled 省略的语义已由 WOODLAND_RULE_DEFAULT 的约定固化，并在
         * tools/check-rules.sh 与单测里断言。 */
        .match = {
            .tag = {.op = WOODLAND_MATCH_IS, .value = "im-panel"},
            .floating = WOODLAND_TRI_UNSET,
        },
        .effects = {.floating = WOODLAND_TRI_TRUE},
    },

    /* 3. 文件管理器：默认窗口 1200x800 居中 */
    {
        .name = "file-manager",
        .priority = 50,
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .apply = WOODLAND_RULE_APPLY_INITIAL,
        .match = {
            .app_id = {.op = WOODLAND_MATCH_GLOB, .value = "*nautilus*"},
            .parent = WOODLAND_RULE_PARENT_FORBIDDEN,
        },
        .effects = {
            .geometry = {.width_set = true, .width = 1200, .height_set = true, .height = 800},
            .center = true,
        },
    },

    /*
     * 4. 同样的尺寸规则覆盖 PCManFM-Qt（DDE 默认）
     *    priority 更高，所以和规则 3 的尺寸冲突时这条赢。
     */
    {
        .name = "file-manager-pcmanfm",
        .priority = 60,
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .apply = WOODLAND_RULE_APPLY_INITIAL,
        .match = {
            .app_id = {.op = WOODLAND_MATCH_IS, .value = "pcmanfm-qt"},
        },
        .effects = {
            .geometry = {.width_set = true, .width = 1000, .height_set = true, .height = 700},
            .center = true,
        },
    },

    /* 5. X11 游戏：全屏、无装饰。x11_class 与 app_id(instance) 双条件 AND */
    {
        .name = "games-fullscreen",
        .priority = 70,
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .apply = WOODLAND_RULE_APPLY_INITIAL,
        .match = {
            .type = WOODLAND_RULE_TYPE_XWAYLAND,
            .x11_class = {.op = WOODLAND_MATCH_GLOB, .value = "steam_app_*"},
        },
        .effects = {
            .fullscreen = WOODLAND_TRI_TRUE,
            .decoration = WOODLAND_RULE_DECO_NONE,
        },
    },

    /* 6. 所有 X11 对话框：只要父窗口存在就不平铺 */
    {
        .name = "x11-dialogs-float",
        .priority = 10,
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .apply = WOODLAND_RULE_APPLY_INITIAL,
        .match = {
            .type = WOODLAND_RULE_TYPE_XWAYLAND,
            .parent = WOODLAND_RULE_PARENT_REQUIRED,
        },
        .effects = {.floating = WOODLAND_TRI_TRUE},
    },

    /*
     * 7. 显式"强制平铺"的例子。注意这只在 stacking 之外才有意义，
     *    且第一版不主动把窗口塞进成员表（见文档 §11 的 P1）。
     */
    {
        .name = "eterm-always-tiled",
        .priority = 20,
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .apply = WOODLAND_RULE_APPLY_INITIAL,
        .match = {
            .app_id = {.op = WOODLAND_MATCH_IS, .value = "X-terminal-emulator"},
        },
        .effects = {.floating = WOODLAND_TRI_FALSE},
    },

    /*
     * 8. 截图工具：落到第二个工作区
     *    workspace_name 是用户看到的编号（"1".."N"），**不是 workspace->id**。
     *    理由见文档 §15.1：id 里含运行时 serial（ws-<group serial>-<n>），
     *    跨重启会变，用它配置会在重启后静默失效。
     */
    {
        .name = "flameshot-to-second-ws",
        .priority = 30,
        .enabled = true,
        .events = WOODLAND_RULE_ON_FIRST_MAP,
        .apply = WOODLAND_RULE_APPLY_INITIAL,
        .match = {
            .app_id = {.op = WOODLAND_MATCH_GLOB, .value = "org.flameshot.*"},
        },
        .effects = {
            .floating = WOODLAND_TRI_TRUE,
            .workspace_name = "2",
            /* 多输出时再加 .output_name = "DP-1" 消歧：每个组都有工作区 "2" */
        },
    },
};

/*
 * 交给引擎的唯一入口。sizeof 除 sizeof 是数组长度，不手数成员个数——
 * 漏写 count 是个真实的坑，而这个写法让"加一条规则忘了改 count"不可能发生。
 */
#define BUILTIN_WINDOW_RULES                                                   \
    (&(struct woodland_rule_set){                                              \
        .rules = woodland_builtin_window_rules,                                \
        .count = sizeof(woodland_builtin_window_rules) /                       \
                 sizeof(woodland_builtin_window_rules[0]),                     \
    })
```

**这个示例刻意覆盖了几个易错点**，作为可执行的设计文档：

- 规则 2 省略了三项"默认值"（体现可读性），同时在注释里明确这是唯一豁免。
- 规则 3/4 演示了同属性冲突与 priority 解决（用户知道 1000 会比 1200 生效）。
- 规则 5 演示了 `type + x11_class` 的 AND。
- 规则 7 演示了"显式 false 不等于未设置"。
- 规则 8 演示了 `workspace_name` 用**名字**而非 id（id 跨重启不稳定，见 §15.1）。

### 5.4 编译期与加载期检查

静态数组无法在编译期做完整校验，所以分三层：

| 层   | 手段                             | 能抓什么                                                                                                                          |
| --- | ------------------------------ | ----------------------------------------------------------------------------------------------------------------------------- |
| 编译期 | `_Static_assert`               | 结构体大小变化（`sizeof(struct woodland_window_rule) == 预期` 或用 `offsetof` 断言关键字段偏移不变）。**只用于 ABI/布局保护，不用于内容校验**                        |
| 编译期 | 枚举值检查                          | `.floating = 3` 会因类型不匹配告警（`-Wenum-conversion`，本仓 `-Werror`）                                                                   |
| 加载期 | `woodland_rule_set_validate()` | `op != NONE` 但 `value == NULL`；`priority` 越界；`events == 0`；`apply` 超出已实现范围；`workspace_name`/`output_name` 在同一规则里与 `center` 冲突 |

```c
/**
 * 校验规则集。返回 false 时 *err 指向静态描述（不分配），仅用于日志。
 * 静态配置与 TOML 配置共用这个函数——这是"两个来源共享一个模型"的直接体现。
 */
bool woodland_rule_set_validate(const struct woodland_rule_set *set, const char **err);

/**
 * 校验并一次性过滤：把 enabled=false、events 不含 FIRST_MAP 的规则剔除。
 * 不分配内存：原地利用连续有效前缀（const 指针数组），引擎只读 count。
 */
size_t woodland_rule_set_compact(const struct woodland_rule_set *set,
                                 const struct woodland_window_rule **out, size_t cap);
```

**不做的检查**：字符串生命周期、glob 模式的合法性（非法模式在匹配时按"不匹配"处理，不报错——与现有容错哲学一致）。

### 5.5 数组长度获取

统一 `ARRAY_LEN`，仓库已有 `IPC_FIELDS_LEN` 这种写法。建议在 `include/util/` 或 `window_rules.h` 里放：

```c
#define WOODLAND_ARRAY_LEN(arr) (sizeof(arr) / sizeof((arr)[0]))
```

不用 `#define count n` 或手工常量。

### 5.6 避免头文件多重定义

- 头文件只有 `struct` 定义、`enum`、`static inline`、`#define`。**没有任何 `extern` 全局变量**。
- 规则数组本身是 `static const`，定义在 `.c` 或用户自己的 `config.h` 里，**不在头文件里定义**。
- 如果将来要在 `src/config/` 提供内置默认规则表，则定义一个 `const struct woodland_window_rule woodland_default_window_rules[]` 在 `.c` 里，头文件里 `extern` 声明，并提供 `woodland_default_rule_set()` 返回 `struct woodland_rule_set`（值返回，无分配）。

---

## 6. TOML Schema 设计

### 6.1 约束回顾

内置解析器不支持 `[a.b]` 分层。所以 schema 必须用**扁平 key** 或**两级数组表**。

选**两层 `[[规则]]` + 扁平 key**：`[[window_rule]]` 里所有键都写成 `match_app_id` / `effect_floating` 这种带前缀的扁平名。不用 `match.app_id`，因为点号在内置解析器里不是分隔符——`match.app_id = "x"` 会被当做一个名叫 `match.app_id` 的键，虽然 `toml_get(tbl, "match.app_id")` 恰好能取到，但**这是巧合而非契约**，且未来换上游 TOML 库就会断。

**写成 `match_app_id` 是显式的、可移植的、换解析器也不用改语义。**

### 6.2 配置文件示例

```toml
# ~/.config/woodland/config.toml
# 窗口规则。数组中越靠后 = 越晚写 = 同优先级时后者赢（但优先用 priority）。
# 详见 docs/window-rules.md。

[[window_rule]]
name = "dde-panel"
priority = 100
match_tag = "privileged-overlay"
effect_floating = true
effect_always_on_top = true
effect_skip_taskbar = true

[[window_rule]]
name = "file-manager"
priority = 50
# 限定顶层主窗，避免也命中"另存为"对话框
match_parent = "forbidden"
# glob 需要显式声明：默认是精确匹配
match_app_id = { glob = "*nautilus*" }
effect_width = 1200
effect_height = 800
effect_center = true

[[window_rule]]
name = "games-fullscreen"
priority = 70
match_type = "xwayland"
match_x11_class = { glob = "steam_app_*" }
effect_fullscreen = true
effect_decoration = "none"

[[window_rule]]
name = "flameshot-to-second-ws"
priority = 30
match_app_id = { glob = "org.flameshot.*" }
effect_floating = true
# 工作区用**名字**（"1".."N"），不是 workspace->id —— id 含运行时 serial，
# 跨重启会变，见 §15.1
effect_workspace = "2"

[[window_rule]]
name = "float-x11-dialogs"
priority = 10
match_type = "xwayland"
match_parent = "required"
effect_floating = true

# 内联表写法用不了时的等价分解（内置解析器不支持内联表就退化成两条键）：
#   match_app_id_op = "glob"
#   match_app_id = "*nautilus*"
```

**为什么 `match_app_id = { glob = "..." }` 需要一个退路**：§1.8 记录到解析器对 `k = {a=1}` 的支持未确认。设计上提供两条等价路径：

1. 内联表（若解析器支持）
2. `match_app_id_op` + `match_app_id` 两键（一定支持）

**第一版实现第二条**，第二条是权威 schema；内联表若确认支持，再加为语法糖，两键形式永远保留。

### 6.3 字段定义表

| TOML 键                           | 类型        | 三态/可选                 | 对应 C 字段                          | 说明                                       |
| -------------------------------- | --------- | --------------------- | -------------------------------- | ---------------------------------------- |
| `name`                           | string    | 可选                    | `.name`                          | 缺省为 `#<index>`                           |
| `priority`                       | int       | 可选，默认 0               | `.priority`                      | 钳制 [-1000, 1000]，越界丢弃                    |
| `enabled`                        | bool      | 可选，默认 true            | `.enabled`                       |                                          |
| `events`                         | string 数组 | 可选，默认 `["first_map"]` | `.events`                        | 目前只认 `first_map`                         |
| `apply`                          | string    | 可选，默认 `"initial"`     | `.apply`                         | `dynamic`/`force`/`remember` → 报"已保留未实现" |
| **匹配**                           |           |                       |                                  |                                          |
| `match_app_id`                   | string    | 可选                    | `.match.app_id.value`            | 配合 `match_app_id_op`                     |
| `match_app_id_op`                | string    | 可选，默认 `"is"`          | `.match.app_id.op`               | `is`/`glob`                              |
| `match_app_id_glob`              | bool      | 可选                    | 同上的语法糖                           | `true` 等价 `_op = "glob"`                 |
| `match_title` / `_op`            | 同上        |                       | `.match.title`                   |                                          |
| `match_tag` / `_op`              | 同上        |                       | `.match.tag`                     |                                          |
| `match_x11_class` / `_op`        | 同上        |                       | `.match.x11_class`               | Wayland 窗口上判不匹配                          |
| `match_x11_instance` / `_op`     | 同上        |                       | `.match.x11_instance`            |                                          |
| `match_x11_role` / `_op`         | 同上        |                       | `.match.x11_role`                | Wayland 窗口上判不匹配；`WM_WINDOW_ROLE`，晚到属性同 class |
| `match_parent_app_id` / `_op`    | 同上        |                       | `.match.parent_app_id`           | 隐含 `parent = required`                   |
| `match_type`                     | string    | 可选                    | `.match.type`                    | `any`/`xdg`/`xwayland`                   |
| `match_parent`                   | string    | 可选                    | `.match.parent`                  | `any`/`required`/`forbidden`             |
| `match_floating`                 | bool      | 三态                    | `.match.floating`                | 键不存在 = UNSET                             |
| `match_maximized`                | bool      | 三态                    | `.match.maximized`               |                                          |
| `match_fullscreen`               | bool      | 三态                    | `.match.fullscreen`              |                                          |
| `match_minimized`                | bool      | 三态                    | `.match.minimized`               |                                          |
| `match_workspace`                | string    | 可选                    | `.match.workspace_name`          | 工作区名 `"1"`..`"N"`，见 §15.1                |
| **效果（持续）**                       |           |                       |                                  |                                          |
| `effect_floating`                | bool      | 三态                    | `.effects.floating`              |                                          |
| `effect_maximized`               | bool      | 三态                    | `.effects.maximized`             |                                          |
| `effect_fullscreen`              | bool      | 三态                    | `.effects.fullscreen`            |                                          |
| `effect_minimized`               | bool      | 三态                    | `.effects.minimized`             |                                          |
| `effect_always_on_top`           | bool      | 三态                    | `.effects.always_on_top`         |                                          |
| `effect_skip_taskbar`            | bool      | 三态                    | `.effects.skip_taskbar`          |                                          |
| `effect_decoration`              | string    | 三态                    | `.effects.decoration`            | `unset`/`server`/`client`/`none`         |
| **效果（一次性）**                      |           |                       |                                  |                                          |
| `effect_x` / `effect_y`          | int       | 可选                    | `.effects.geometry.x/y`          | 外框语义（无 SSD 时即内容）                         |
| `effect_width` / `effect_height` | int       | 可选                    | `.effects.geometry.width/height` | 外框宽高                                     |
| `effect_center`                  | bool      | 可选                    | `.effects.center`                | 显式 x/y 时被忽略                              |
| `effect_workspace`               | string    | 可选                    | `.effects.workspace_name`        | 工作区名，多输出时配 `effect_output`               |
| `effect_output`                  | string    | 可选                    | `.effects.output_name`           |                                          |

### 6.4 类型校验与错误报告

内置解析器在 `toml_get_*` 上"类型不符返回默认"，**这对规则是危险的**：用户写了 `effect_floating = "yes"`，会被静默当 UNSET，规则无声失效。

所以解析器必须**绕过 `toml_get_*`，直接用 `toml_get()` + 检查 `v->type`**：

```c
/*
 * 三态布尔取值的唯一正确写法。
 *
 * 不能用 toml_get_bool(t, key, false)：它把"键不存在"和"写了 false"变成
 * 同一个值，而这两者在规则里含义完全相反。
 */
static bool toml_rule_tri(const struct toml_table *tbl, const char *key,
                         enum woodland_tri *out, const char **err)
{
    const struct toml_value *v = toml_get(tbl, key);
    if (!v) {
        *out = WOODLAND_TRI_UNSET;
        return true;
    }
    if (v->type != TOML_BOOL) {
        *err = "expected bool";
        return false;
    }
    *out = v->b ? WOODLAND_TRI_TRUE : WOODLAND_TRI_FALSE;
    return true;
}
```

错误报告形如：

```
woodland: config.toml:42: [[window_rule]] #2 ("games-fullscreen"): effect_fullscreen: expected bool, got string
```

行号来自 `set_err()` 的 `line %d`。**但 `[[window_rule]]` 的每条记录行号需要解析器暴露**——现有 `set_err` 只在语法错误时记录行号，语义错误（键存在但类型错）没有行号。**这是阶段 2 必须给 `toml.c` 加的一个小能力**：`struct toml_node` 加 `int line`，`toml_table` 加 `int line`。四处赋值，无行为变化，diff 极小。

### 6.5 未知字段与版本不兼容

```c
/*
 * 未知键诊断：把表里出现的所有键与白名单对一遍。
 *
 * 为什么值得做：用户在 config.toml 里写错一个键名（effect_floatng），
 * 如果没有诊断，症状是"规则不生效"，排查成本极高。现有 output_rules
 * 没有这个诊断，但那个段只有 10 个键；窗口规则有 30+ 个键，性质不同。
 */
static const char *const window_rule_keys[] = { "name", "priority", ..., NULL };
```

未知键 → `wlr_log(WLR_INFO, "... unknown key \"%s\" (typo?) ...")`，**不拒绝配置**。这与现有"废弃键打日志并忽略"的先例一致。

版本字段：

```toml
# 可选，目前只有 1。将来不兼容时升版，旧版本读到新版本直接拒绝并提示。
window_rules_version = 1
```

放在 `[general]` 旁边或顶层根表（`toml_doc->root`）。**缺失视为 1**。

### 6.6 热重载

复用 `woodland_config_reload()` 的两阶段模型，只是 Phase 2 的 apply 多一步：

```
Phase 1: toml_parse + toml_free       —— 语法错误 → 保留旧配置
Phase 2: parse 全部（含规则）
         woodland_rule_set_validate()  —— 语义错误 → 保留旧配置（新增，比现在更严格）
         woodland_config_apply()
             ├─ 非规则部分照旧
             └─ 规则部分：替换 server->rule_set，
                并对每个已 map 的 view 重新求值 + 应用
```

**"全部校验通过才替换"** 是关键。现有 apply 是"边解析边改"，对规则不适用——半套规则比旧规则更危险。

对已存在窗口重算：新规则对新窗口按 first-map 语义，对已存在窗口按"仅 P0 属性（decoration/floating/always_on_top）重应用，一次性动作不重放"。理由：热重载后把已经摆好的窗口全挪一遍是糟糕的用户体验。

---

## 7. TOML Parser 技术选型

### 7.1 候选核实

| 项目                         | 仓库                                  | 许可证                                         | 状态                                       | 结论     |
| -------------------------- | ----------------------------------- | ------------------------------------------- | ---------------------------------------- | ------ |
| **内置 `src/config/toml.c`** | 本仓                                  | GPL-2.0-only                                | 653 行，已是唯一 TOML 来源，覆盖本仓全部配置需求            | **推荐** |
| tomlc99                    | `https://github.com/cktan/tomlc99`  | MIT                                         | 单文件 C99，完整 TOML 1.0，维护低频（近年主要是 issue/小修） | 备选     |
| tomlc17                    | `https://github.com/skeeto/tomlc17` | **Unlicense / 0BSD-like（public domain 声明）** | 单头文件，C17，作者 skeeto，2024 起的新项目，活跃但年轻      | 备选     |
| toml++ (C++)               | —                                   | MIT                                         | 排除：本仓禁止 C++                              |        |

**注意 tomlc17 的许可证与命名**：它由 skeeto（Chris Wellons）在 2024 年发布，是 "TOML in C17"，public domain 声明，与 tomlc99 是不同血统的两套 API。两者都不带 schema 校验、都需要自己做未知字段诊断。**关键事实：它们解决的问题（完整 TOML 1.0 解析）并不是本仓的瓶颈——本仓已有解析器，缺的是行级语义错误定位，而那是一个 10 行改动。**

### 7.2 明确推荐：复用内置解析器

理由按强度排序：

1. **不重复同一件事**。仓库已经有 `toml.c`，再引入第二个 TOML 库意味着 `config.toml` 有两套解析器，同一个文件读两次、错误信息两种格式、`subprojects/` 多一个依赖。这与 `AGENTS.md` 的"保持 diff 最小""依赖锁定"直接冲突。
2. **许可证兼容但审计成本真实**：MIT/Public Domain 与 GPL-2.0 兼容，但 vendored 的第三方单文件仍要走一遍审计，而它带来的收益（`[a.b]` 分层）**对我们的 schema 没有用**——§6 已经确定用扁平 key。
3. **错误格式统一**。现有 `set_err` 已带 `line %d`，只要给 `toml_node` / `toml_table` 加 `line` 字段，就能得到和现有配置完全一致的错误格式。两个库的错误格式都不兼容现有 `wlr_log` 风格。
4. **体积**：`toml.c` 653 行，tomlc99 约 1800 行，tomlc17 约 1000 行。对于一个只读扁平键的项目，前者足够。

**唯一需要接受的不便**：文件里有几处"空的字符串键"。看现有配置解析：

```c
if (toml_get_string(ssd, "active_title_color", NULL))
```

已经是 NULL 哨兵风格，规则解析器照抄即可。

### 7.3 如果未来确实要换

迁移路径已经预留：`src/config/toml.c` 只需要提供 `toml_parse/free/find_table/next_table/get` 五个函数。换成 tomlc99/tomlc17 时，写一个 200 行的适配层把这五个函数映射过去，**`parse_window_rules()` 与引擎一行不改**。所以现在选内置是**低成本、可逆**的决策。

---

## 8. 从 `config.h` 迁移到 TOML 的方案

### 8.1 哪些代码完全不用改

| 文件                                                        | 为什么不用改                                                    |
| --------------------------------------------------------- | --------------------------------------------------------- |
| `include/window_rules.h`                                  | 引擎输入是 `const struct woodland_window_rule *` + count，与来源无关 |
| `src/rules/matcher.c`                                     | 只吃 `view_info` + `rule`                                   |
| `src/rules/rules.c`                                       | 只吃 `rule_set` + `view_info`                               |
| `src/shell/rule_apply.c`                                  | 只吃 `policy` + `view`                                      |
| `src/shell/shell.c`                                       | 只调 `rule_apply`，不知道规则从哪来                                  |
| `src/layout/layout.c`（新增那一行判据）                            | 读 `view->policy.floating`                                 |
| `include/view.h`（`struct woodland_view_policy policy`）    | 与来源无关                                                     |
| `src/ipc/commands.c` 的 `rules explain` / `window inspect` | 读 policy 与 rule_set                                       |
| `tests/unit/test_window_rules.c`                          | 构造规则数组，与来源无关                                              |

**这是本设计的核心验收点**：阶段 2 的 diff 只能出现在 `src/config/`（`config.c` 加 `parse_window_rules`、`toml.c/h` 加 `line`、`apply.c` 加规则替换）+ 一个开关（决定用哪个来源）。引擎目录 `src/rules/` 应该 **零 diff**。

### 8.2 新增模块

| 新增                                                                        | 职责                                           | 行数估计             |
| ------------------------------------------------------------------------- | -------------------------------------------- | ---------------- |
| `src/config/rules_parse.c`                                                | `toml_doc` → `wl_list<woodland_window_rule>` | ~450             |
| `src/config/config.c` 中 `struct woodland_config` 加 `wl_list window_rules` | 承载                                           | ~15 + destroy 遍历 |
| `src/config/apply.c` 中规则段替换 + 重应用                                         | 热重载                                          | ~60              |
| `src/config/toml.{c,h}`                                                   | `toml_node.line` / `toml_table.line`         | ~10              |
| `tools/check-rules.sh`                                                    | 静态配置的自检（见 §10.3）                             | ~60              |

### 8.3 `woodland_config` 的扩展

```c
/* include/woodland_config.h */
enum woodland_rule_source {
    WOODLAND_RULE_SOURCE_BUILTIN = 0, /* config.h 静态数组 */
    WOODLAND_RULE_SOURCE_TOML = 1,    /* 文件解析结果 */
};

struct woodland_config {
    ...
    /*
     * 窗口规则。与 output_rules 同构：wl_list + 每条独立 calloc。
     * 空链表（长度 0）表示"配置里没有规则"，此时引擎退回
     * woodland_rule_source = BUILTIN 的内置表。
     *
     * 用链表而不是摊平数组，是因为 wl_list 与 output_rules 的
     * 生命周期/释放/遍历代码完全复用；引擎入口前一次性摊平。
     */
    struct wl_list window_rules; /* struct woodland_rule_owned.link */
    enum woodland_rule_source rule_source;
};
```

`struct woodland_rule_owned` 包一层：

```c
struct woodland_rule_owned {
    struct wl_list link;
    struct woodland_window_rule rule; /* 内部指针指向紧随其后的字符串区 */
    /* 字符串池：把所有 strdup 的结果记下来，destroy 时统一 free */
    char **strings;
    size_t nstrings;
};
```

**为什么不是"结构体里直接 strdup 字符串，destroy 时逐字段 free"**：字段有 20+ 个可空 `const char *`，逐字段 free 极易漏（`match.parent_app_id`、`effects.workspace_name`、`effects.output_name`…）。字符串池只有一个循环。

### 8.4 摊平与切换

```c
// src/config/apply.c
static void rule_set_from_config(struct woodland_server *server,
                                 const struct woodland_config *cfg)
{
    /* 摊平到一次性数组。所有权仍在 cfg，rule_set 只借 */
    ...
    woodland_rule_set_init(&server->rule_set, flat, cfg->nwindow_rules);
}
```

`server->rule_set` 是 `struct woodland_rule_set`（值），`rules` 指向的数组生命周期必须 ≥ `server`。两种来源的处理：

- **BUILTIN**：指向 `.rodata`，天然满足。
- **TOML**：指向 `config` 里摊平的 `calloc` 数组，`config` 在 `woodland_config_apply()` 里替换后，旧 config 会在替换完成后 `destroy`。所以**摊平发生在 apply 内部，且新 config 已经就位之后**。

这个顺序很容易写反（先摊平再替换，就会拿到旧数组）。因此摊平的样板是：

```
new_cfg = ... 解析完成
woodland_config_apply(server, new_cfg):
    old_cfg = server->config
    server->config = new_cfg          ← 先切换
    ... 其他差量副作用 ...
    rule_rebuild(server)              ← 再摊平（读 new_cfg）
    if (old_cfg) woodland_config_destroy(old_cfg)
```

### 8.5 防止引擎依赖解析器内部结构

三条硬措施：

1. **`include/window_rules.h` 的 include 列表里禁止出现 `toml.h`**。可以在 `tools/check-layering.sh` 里加一条 grep 规则：`include/window_rules.h` 与 `src/rules/*` 不得出现 `toml` 字样。
2. **`src/rules/meson.build` 的 `link_with` 只能是 `[](空) 或 util_lib`**，永不链 `config_lib`。静态库不链它，符号层面就不可能在 `src/rules/` 里调 `toml_*`。`check-layering.sh` 加一条断言。
3. 规则数组摊平放在 `src/config/`，`src/rules/` 里**没有任何 alloc**。引擎是"只读 + 栈上数组"。

这三条组合起来，即使有人手动改代码想引入依赖，也会在编译或 CI 阶段炸掉。

---

## 9. 生命周期与性能

### 9.1 触发点

| 时机                                                                             | 是否求值                    | 理由                                                           |
| ------------------------------------------------------------------------------ | ----------------------- | ------------------------------------------------------------ |
| **first map**（`woodland_view_map`，`place_initial` 之前）                          | **是**，且这是唯一 P0 求值点      | 此时 workspace / parent / app_id / title / tag 都已就位（§1.2、§1.4） |
| metadata changed（`set_app_id` / `set_title` / `set_class` / `set_window_type`） | **仅在"尚未 scored"时求值**。见下 | X11 客户端常在 map 后才设 WM_CLASS；如果 map 时 `app_id` 为空导致规则未命中，需要补救  |
| mapped 之后                                                                      | 否                       | 已求值过                                                         |
| state changed（max/fullscreen/minimized/focus）                                  | 否                       | policy 是"意图"，状态是"事实"，二者独立（§4.6）                              |
| config reloaded                                                                | 是（仅持续属性）                | §6.6                                                         |
| destroyed                                                                      | 否                       | policy 内嵌在 view，随 view free                                  |

**"尚未 scored" 的实现**：`view->policy.any_matched == false` 且 `view->policy.scored == false`。加一个 `bool scored` 到 policy（零值 false）。`first map` 时无条件是 `scored = true`，即使没有任何规则命中——否则"没有规则命中"和"还没求值"无法区分，X11 晚到的 class 每次都会触发求值。

```c
bool woodland_view_policy_needs_reeval(const struct woodland_view *view);
```

### 9.2 父子关系变化

`set_parent()` 会 emit `view_changed`。`match.parent` / `match.parent_app_id` 依赖它。

规则：**父子关系变化不触发重求值**。理由：

- 规范上，`xdg_toplevel.set_parent` 在 map 前就应该发完；X11 的 `WM_TRANSIENT_FOR` 也在 map 前。
- map 后改 parent 的客户端极少，且"按父窗口决定要不要浮动"这种规则在窗口已经显示后再改变行为，属于我们不支持的 `DYNAMIC` 语义。

若用户需要这个能力，是 P1 的 `DYNAMIC` 的附带产物，不在 P0。

### 9.3 focused / fullscreen 变化是否重匹配

**不重匹配。** 这是本设计最有争议但最重要的取舍：

- `match.focused` / `match.fullscreen` 这类条件在实践中几乎只用于"某应用全屏时抑制某些行为"——这类需求更适合写成独立的开关（例如 `effects.skip_taskbar` + 全屏时的其它逻辑），而不是规则。
- 一旦允许状态条件驱动重匹配，就必然引入 `DYNAMIC` 的一整套问题（用户接管、循环触发、trace 噪音）。
- `match.maximized/fullscreen/minimized` 条件保留在数据结构里，但**只在 first_map 时刻求值**——此时它们是"客户端在 map 前请求的状态"，这个语义是确定的、不会循环的。

顺带一个重要收益：`set_mode()` 会 emit `view_changed`。如果规则对状态条件重匹配，`set_mode` → 重匹配 → 新策略要改 mode → `set_mode` → …… 是一个真实的死循环风险。不做重匹配就是最干净的解法。

### 9.4 只重算受影响规则

第一版**不做**。规则数在 <100 量级，`evaluate()` 是一次遍历几十条规则的几十次 strcmp/glob，微秒级，只在 first_map 发生。**按任务要求"不要在第一版就进行没有实际依据的复杂优化"，这明确不做。**

如果将来需要（规则上千条），可行路径（不改接口）：

- 按 `match.type` 分桶（XDG / XWAYLAND / ANY），只扫对应桶
- 按 `match.app_id` 首字符建 26 桶
- 编译后规则集缓存 `match.app_id` 的 hash

三条都只改 `woodland_rule_evaluate()` 内部，不动接口与配置。

### 9.5 避免逐帧执行

结构上不可能：求值只挂在 `view_mapped` 的一次性路径与 reload 上，**不在任何渲染路径（`scene_output` / `frame`）里**。

要守住这条，只需一条 lint：`src/rules/*` 与 `src/shell/rule_apply.c` 不得出现 `wlr_scene_output`、`frame` 字样。`check-layering.sh` 加断言。

### 9.6 正则缓存

不实现正则。若 P1 引入，则**只在 `parse` 阶段编译**（`regex_t` 存进规则），匹配时 `regexec`。绝不"匹配时编译"——那会在每帧/每次匹配分配内存，是最典型的性能坑。

### 9.7 规则多时是否建索引

见 §9.4，第一版不做，路径已留。

---

## 10. 测试计划

### 10.1 单元测试（`tests/unit/test_window_rules.c`）

纯计算，不需要 harness。参考 `test_config.c` 的 `main()` + `assert` 风格：

```c
static void test_tri_semantics(void);
static void test_match_app_id_glob(void);
static void test_match_field_absent_fails(void);   /* app_id == NULL 时不跳过 */
static void test_match_x11_class_on_wayland_fails(void);
static void test_priority_override(void);
static void test_same_priority_first_wins(void);
static void test_unset_does_not_beat_false(void);
static void test_decoration_conflict(void);
static void test_evaluate_is_deterministic(void);   /* 两次求值 memcmp 相等 */
static void test_explain_format(void);
static void test_validate_rejects_null_value(void);
static void test_glob_edge_cases(void);             /* *、?、[a-z]、非法模式 */
```

`test_evaluate_is_deterministic` 值得单独强调：同一 set + 同一 info 求值两次，`memcmp(&p1, &p2, sizeof)` 必须相等。这是"保证确定性与可测试性"的可执行形式。

### 10.2 集成测试（`tests/unit/test_rule_apply.c`，用 harness）

参考 `test_view_state.c` 的 `test_server_init()` / `test_workspace_group_init()`：

```c
static void test_rule_sets_workspace_before_map(void);
    /* 断言：规则里的 workspace_name 在 map 前生效（走 move_to_workspace 的预设分支） */

static void test_rule_floating_blocks_tiling_in_master(void);
    /* 断言：master 工作区下，规则声明 floating 的窗口不进成员表，
     *       woodland_layout_view_is_tiled() == false，SSD 被建立 */

static void test_rule_decoration_overrides_csd(void);
    /* 断言：deco_csd = true 的窗口被规则强制 server → view->ssd != NULL */

static void test_rule_size_center(void);
    /* 断言：outer box 等于配置尺寸，且居中于 workarea */

static void test_rule_reload_recomputes(void);
    /* 断言：reload 后已存在窗口的 always_on_top 跟随新规则 */
```

**注意**：`test_rule_floating_blocks_tiling_in_master` 是本设计最强的回归测试——它正好锁住 §1.6 那个"改 `is_floating()` 不够"的坑。

### 10.3 配置测试

| 测试                                      | 内容                                                                                                 |
| --------------------------------------- | -------------------------------------------------------------------------------------------------- |
| `test_config.c` 扩展                      | `[[window_rule]]` 的解析：三态（键缺失 vs false）、扁平 key、未知键告警、类型错误带行号、priority 钳制                            |
| `tests/unit/test_window_rules_static.c` | 对**内置静态规则表**跑 `woodland_rule_set_validate()`，断言全部合法                                                |
| `tools/check-rules.sh`                  | 静态配置 lint：`enabled`/`events`/`apply` 是否被显式初始化；`op != NONE` 时 `value != NULL`；`priority` 范围。可在 CI 跑 |
| smoke                                   | 起合成器，`wctl rules list` 断言 JSON 形状；`wctl rules explain <id>` 断言包含预期规则名                              |

### 10.4 调试能力（wctl）

四个命令，全部走 `ipc_commands[]` 表（字段文档同步写进 `*_fields[]`，help 自动跟上）：

```c
static const struct ipc_field_doc rules_list_fields[] = {
    {"count", "int", "number of window rules in the active set"},
    {"source", "str", "builtin | toml"},
    {"rules", "obj[]", "per rule: index, name, priority, enabled, events, "
                       "apply, match{...}, has_effects[str[]]"},
};

static const struct ipc_field_doc rules_explain_fields[] = {
    {"view", "int|null", "view id the explanation was computed for"},
    {"matched", "obj[]", "per matched rule: index, name, priority"},
    {"properties", "obj[]",
     "per property: name, value (tri or deco name), "
     "source{rule, name, priority} | null (default):
      floating|maximized|fullscreen|minimized|always_on_top|"
     "skip_taskbar|decoration"},
    {"unmatched_reason", "obj[]",
     "per non-matching rule: index, name, first_failing_condition "
     "(so \"why didn't rule N apply\" has an answer)"},
};

static const struct ipc_field_doc window_inspect_fields[] = {
    {"id", "int", "view id"},
    {"kind", "str", "xdg | x11"},
    {"metadata", "obj", "app_id, title, tag, x11_class, x11_instance, "
                        "has_parent, parent_app_id, workspace, output, "
                        "type, floating, maximized, fullscreen, minimized"},
    {"policy", "obj", "same shape as rules_explain.properties"},
    {"effective", "obj", "the state the compositor actually applied: "
                         "outer, content, mode, decorated, always_on_top, "
                         "tiled, skip_taskbar"},
};
```

**`unmatched_reason` 是本次调试设计的关键增量**：任务书问"为什么其它规则没生效"，只给"命中了哪些"不够，必须给出**第一条失败的匹配条件**。这要求在 `matcher.c` 里让 `woodland_rule_match_one()` 有一个"可诊断"变体：

```c
/* 返回第一个不满足的条件名与值，供 explain 用；返回 NULL 表示全部通过。
 * 与 woodland_rule_match_one() 共用同一套判断——两套判断迟早会分叉，
 * 所以这里是"先在内部算，再给外部取名"。 */
const char *woodland_rule_match_first_failure(const struct woodland_window_rule *rule,
                                              const struct woodland_rule_view_info *info,
                                              char *detail, size_t detail_len);
```

实现上用"先求 first_failure，再看是否为 NULL"作为 `match_one` 的唯一实现，避免两份。

`rules explain` 输出示例：

```json
{
  "view": 7,
  "kind": "xdg",
  "matched": [
    {"index": 0, "name": "dde-panel", "priority": 100},
    {"index": 3, "name": "file-manager", "priority": 50}
  ],
  "properties": [
    {"name": "floating", "value": true,
     "source": {"rule": 0, "name": "dde-panel", "priority": 100}},
    {"name": "decoration", "value": "server", "source": null},
    {"name": "maximized", "value": "unset", "source": null}
  ],
  "unmatched_reason": [
    {"index": 1, "name": "im-panel", "condition": "match_tag",
     "expected": "im-panel", "actual": "privileged-overlay"},
    {"index": 4, "name": "x11-dialogs-float", "condition": "match_type",
     "expected": "xwayland", "actual": "xdg"}
  ]
}
```

这直接回答任务书的四个问题：匹配了哪些（`matched`）、哪个属性来自哪条（`properties[].source`）、为什么别的没生效（`unmatched_reason`）、当前值来自规则还是默认（`source: null` = 默认）。

**第五个问题"是否来自用户手动修改"**：`policy` 不记录这个。答案在 `window inspect` 的 `effective` 段——把 `policy` 与 `effective` 对比，`effective` 偏离 policy 就是用户改过。显式写进 `window inspect` 的字段说明里。

### 10.5 断言与其他

- `--self-check` 加一条不变量：`policy.decoration == SERVER` 的窗口，若未 tiled 且 `!cfg->ssd.enabled`，应记录告警而非断言失败（配置允许冲突）。
- `--trace` 记 `woodland_trace_add("rule", view->id, "hit=%zu top=%s(%d) ...")`，让因果链在 `wctl get_trace` 里可见。

---

## 11. 分阶段实施计划

### P0：引擎 + 静态配置 + 首次映射（不改配置格式）

| #  | 工作                                                 | 文件                                                                                                                             | 依赖   |
| -- | -------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------ | ---- |
| 1  | 数据模型与引擎                                            | `include/window_rules.h`（新建）、`src/rules/{meson.build,matcher.c,rules.c}`（新建）                                                   | —    |
| 2  | 引擎单测                                               | `tests/unit/test_window_rules.c` + meson 注册                                                                                    | 1    |
| 3  | `struct woodland_view_policy policy` + `scored` 标志 | `include/view.h`                                                                                                               | 1    |
| 4  | `wants_tiling` 判据                                  | `src/layout/layout.c`（`layout_view_wants_tiling` 内加一行）                                                                         | 3    |
| 5  | 装饰判据                                               | `src/shell/shell.c`（`view_wants_ssd` 读 policy）                                                                                 | 3    |
| 6  | 应用器                                                | `src/shell/rule_apply.c`（新建）+ `src/shell/meson.build` 加源                                                                       | 1,3  |
| 7  | 注入点                                                | `src/shell/shell.c` `woodland_view_map()` 在 `place_initial` 之前调 `rule_apply_first_map(view)`                                   | 6    |
| 8  | `set_tag` 补广播                                      | `src/shell/toplevel_state.c`（`set_tag` 加 `view_changed`）                                                                       | —    |
| 9  | 静态规则集挂载                                            | `src/server/` 初始化时 `woodland_rule_set_init(&server->rule_set, ...)`；`include/woodland.h` 加 `struct woodland_rule_set rule_set` | 1    |
| 10 | `rules list` / `rules explain` / `window inspect`  | `src/ipc/commands.c`（表 + 3 个 handler + 字段文档）                                                                                   | 1,3  |
| 11 | 集成测试                                               | `tests/unit/test_rule_apply.c`                                                                                                 | 1..9 |

**依赖顺序说明**：第 4、5 条（判据）必须在第 7 条（注入）之前合入，否则中间态是"规则写了但布局/装饰不读"——功能看起来是坏的。建议 4/5/6/7 作为一个 PR 提交，1/2/3 作为前置 PR。

**不改的文件（P0）**：`src/config/*`（除了可能在 `server` 初始化处传 `&server->rule_set`）、`src/protocol/*`、`src/xwayland/*`、`src/seat/*`、`src/workspace/*`。

**P0 验收**：

- `meson test -C build --suite quick` 全绿（含新增三个测试）
- `./tools/verify.sh` 双构建（effects / no-effects）通过
- `wctl rules explain <id>` 对一个被规则命中的窗口输出预期的 `properties` 与 `unmatched_reason`
- master 工作区下规则声明的浮动窗口不参与平铺（`get_tree.views[].tiled == false` 且 `outer` 等于配置尺寸）

### P1：TOML 配置来源

| # | 工作                                                                  | 文件                                                |
| - | ------------------------------------------------------------------- | ------------------------------------------------- |
| 1 | `toml_node.line` / `toml_table.line`                                | `src/config/toml.{c,h}`                           |
| 2 | `[[window_rule]]` 解析（三态、扁平 key、未知键诊断、类型错误带行号）                       | `src/config/rules_parse.c`（新建）                    |
| 3 | `struct woodland_config.window_rules` + destroy                     | `include/woodland_config.h`、`src/config/config.c` |
| 4 | 摊平 + `rule_set` 切换 + 已存在窗口重应用                                       | `src/config/apply.c`                              |
| 5 | `[general] window_rules_source = "builtin" \| "toml"`（可选，用于 A/B 对比） | `src/config/config.c`                             |
| 6 | 配置解析单测（三态、行号、未知键）                                                   | `tests/unit/test_config.c` 扩展                     |
| 7 | 文档 + `rc` 示例                                                        | `docs/window-rules.md` 的 §6 转为"已实现"               |

**P1 的硬性约束（可 CI 断言）**：`src/rules/**` 与 `include/window_rules.h` 在此阶段 **zero diff**。这既是构架正确性的证明，也是评审时的第一检查点。

### P2：扩展（按价值排序）

1. **`effects.skip_taskbar` 真正落地**：`woodland_view_wants_foreign_toplevel()` 加一条 `if (policy.skip_taskbar == TRI_TRUE) return false;`。这是 DDE 面板类应用最需要的，且代码只有一行。
2. **规则强制平铺（`floating = FALSE`）**：~~主动入表~~ 已核实**不需要新代码**。布局里没有"默认浮动"判据，
   `wants_tiling` 对任何普通窗口都为真；`arrange` 按 z 序补进所有想平铺的窗口，map 与晚到重求值
   （`woodland_view_rules_reeval`）之后都会 arrange，所以 FALSE 与 UNSET 行为一致，TRUE 才是特殊的。
   FALSE 不能绕过全屏/最大化/最小化/贴边/子窗口/override-redirect 这些各自有几何归属的状态。
   语义由 `test_layout.c::test_member_exclusions` 钉住。若以后要"强制平铺一个本来被
   `parent != NULL` 排除的对话框"，那是另一个需求，需要显式的 force 语义。
3. **`decoration = none`**：**已实现**。新增 `WOODLAND_RULE_DECO_NONE`，合并载体从 `enum woodland_tri`
   换成 `int`（0 = 未设置），四个取值走同一条通道。SSD 层不是"没有 SSD"——命中测试挂在 SSD 对象上，
   没有对象就没有 resize 抓取区——而是把标题栏高度与边框宽度都折成 0：边距归零、标题栏与边框节点关闭，
   抓取区取 `max(边框, grab_width)`，所以仍是 `grab_width`。协商仍回 SERVER_SIDE，客户端也不画。
   `test_ssd.c` 覆盖边距、标题栏不可拖、四边抓取区、取消规则后恢复。
4. **`regex`**：`parse` 阶段 `regcomp`，`regexec` 匹配。加 `enum` 值即可，接口不变。
5. ~~**`match.x11_role`**：自行 `xcb_get_property` 读 `WM_WINDOW_ROLE`，只在 `xwl_new_view` 时读一次缓存到 view。~~
   **已实现，且比预想的省事**：wlroots 自己在 `xwm.c` 里读 `WM_WINDOW_ROLE` 并缓存到
   `wlr_xwayland_surface->role`，还有 `events.set_role` 信号（晚到属性，WM_CLASS 同理）。
   不需要合成器自己查 xcb property。接入方式与 `x11_class`/`x11_instance` 完全对称：
   `woodland_rule_info_from_view()` 直接读 `xs->role`；新增 `view->set_role` 监听器接到
   `woodland_view_rules_reeval()`（别忘了在 `xwl_destroy` 里 `wl_list_remove` 它——
   第一版漏掉这步，`xwayland_surface_destroy()` 的
   `assert(wl_list_empty(&xsurface->events.set_role.listener_list))` 会直接把合成器带崩，
   冒烟测试当场抓到）。
6. **`DYNAMIC` 模式**：需要"用户已接管"标记集 + 写入口检查。

---

## 12. 第七节 7 个解耦问题的回答

| 问题                                                   | 答案                                                                                                                                                                               |
| ---------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| **是否建立独立的 WindowConfig / RuleSet？**                  | **是，但要区分两个东西**。`struct woodland_rule_set` 是引擎输入（指针 + count），必须独立于 `woodland_config`；而规则的**存储**归 `woodland_config`（与 `output_rules` 同构）。不需要一个叫 `WindowConfig` 的新类型——那是给规则集起第二个名字。 |
| **`config.h` 直接给 WindowRule 数组，还是经 Config Builder？** | **直接给数组**。`woodland_rule_engine_init(server, arr, len)`。不设 Builder：Builder 是为"运行时构造 + 复杂默认值"设计的，而 C 静态初始化已经解决了默认值问题（`WOODLAND_RULE_DEFAULT`）。加 Builder 就是在 C 里模拟 TOML 解析器。       |
| **TOML Parser 是否兼做语义校验？**                            | **只做机械翻译 + 类型校验，不做语义校验**。`rules_parse.c` 负责"TOML 值 → C 字段"并在这里就拒掉类型错误（因为只有它知道行号）。`woodland_rule_set_validate()` 独立存在，静态配置也调它——这是"两个来源共享一个模型"的关键。                                 |
| **是否需要独立的 Config Validator？**                        | **需要，但它是 `rules_lib` 的一个纯函数，不是新模块**。`woodland_rule_set_validate()` 只读数组、只返回 `const char *` 错误串，可以原地复用。**不需要**一个 go through 全部配置的 validator——非规则段的容错哲学是"当没写"，强行引入严格校验会改变现有行为。     |
| **配置数据是否需要复制？**                                      | **不复制规则结构体，只复制字符串**。`struct woodland_window_rule` 是按值放进 `wl_list` 节点的；`const char *` 字段指向字符串池。**绝不做 `memcpy` 深拷贝**——规则是只读的，深拷贝只在需要"每条规则独立可变"时才必要，而我们从不需要改规则。                     |
| **热重载如何保证一致性切换？**                                    | **"全部校验通过才整体替换"**（§6.6）。不复用 `woodland_config_apply` 的"边解析边改"路径给规则部分——规则段走独立的两阶段：先 `parse` 到临时 `wl_list` + `validate`，全过才替换 `server->rule_set` 并重应用已存在窗口。失败则旧规则集**完全不受影响**。       |
| **如何防止 RuleEngine 依赖 TOML Parser 内部结构？**             | 三条硬措施（§8.5）：①`include/window_rules.h` 禁含 `toml.h`；②`src/rules/meson.build` 的 `link_with` 为空，符号层面调不到 `toml_*`；③`tools/check-layering.sh` 加两条 grep 断言。**任一条单独都不够，三条组合才封闭。**        |

---

## 13. 第一节 8 项调研点的逐条回答

| # | 调研点                                                         | 结论                                                                                                                                                                                            |
| - | ----------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| 1 | Window 对象与生命周期                                              | `struct woodland_view`（`include/view.h`），四维状态分区。创建 `server_new_xdg_toplevel`/`xwl_new_view`，map `woodland_view_map`，销毁 `view_detach_from_desktop` → free。`view_mapped/unmapped/changed` 三条信号。 |
| 2 | XDG 与 XWayland 统一                                           | `enum woodland_view_type` + 访问器统一；但 X11 有 `override_redirect`/unmanaged 分支（不进 `server->views`），规则不覆盖 unmanaged。                                                                               |
| 3 | 元数据获取与更新                                                    | `app_id`（X11 = instance）、`title`、`tag` 缓存在 view；`class`/`window_type`/`skip_taskbar` 只能从 `xwayland_surface` 实时读；`WM_WINDOW_ROLE` 未读取（P2）。                                                     |
| 4 | 创建/映射/销毁/状态变化流程                                             | 见 §1.4。规则注入点是 `place_initial` 之前。                                                                                                                                                             |
| 5 | Floating/Fullscreen/Maximized/Workspace/Output/Geometry 的管理 | 全部收口在 `view_state.c`：`set_mode` 互斥管理、`move_to_workspace` 未映射时记预设、`move_to_output` 需 mapped、`apply_outer_geometry` 是几何唯一入口。                                                                    |
| 6 | 是否已有规则/配置/加载机制                                              | **没有规则**。有成熟配置（TOML + 双阶段 reload + 差量 apply）。                                                                                                                                                 |
| 7 | 布局系统与属性修改的关系                                                | 布局是"每工作区属性"，`wants_tiling` 三档判定。**规则强制浮动必须扩 `wants_tiling`，不能只改 `is_floating`。** `is_tiled` 是装饰/margins/move-resize 的唯一真值。                                                                    |
| 8 | 构建系统、测试框架、依赖                                                | meson + 分层静态库（`check-layering.sh` 强制边界）+ `assert`-style 单测 + suite 分层（quick/unit/smoke/xwayland/needs-gpu）+ `harness.h`。                                                                      |

---

## 14. 设计原则自查（对照任务书第十一节）

| 原则                    | 本设计如何满足                                                                                                               |
| --------------------- | --------------------------------------------------------------------------------------------------------------------- |
| 1. 优先复用现有架构           | 规则数组挂 `woodland_config`（同 `output_rules`）；三态沿用 `*_specified` 惯例；应用走 `woodland_action_run`；debug 走 `ipc_commands[]` 表。 |
| 2. 保持 C 简单性           | 只有 struct + enum + 纯函数。无分配（引擎侧）、无全局、无回调、无 Builder、无宏 DSL。                                                             |
| 3. 不引入运行时             | 无脚本、无 GC。                                                                                                             |
| 4. 不为 TOML 过度抽象       | 没有"配置源接口"。`rule_set` 就是输入，谁来填都行。                                                                                      |
| 5. RuleEngine 不依赖配置格式 | 三条硬措施 + P1 的 zero-diff 验收。                                                                                            |
| 6. 不散布匹配逻辑            | 匹配只在 `src/rules/matcher.c`；判据处只读 `policy`。`check-layering.sh` 可加断言。                                                   |
| 7. 策略计算与窗口操作分离        | `evaluate()` 纯函数；`rule_apply.c` 才是操作。**Policy 是意图，view 字段是事实。**                                                       |
| 8. 区分默认/未设置/显式 false  | `enum woodland_tri`，`UNSET = 0` 是零值。                                                                                  |
| 9. 保证确定性与可测试性         | 同优先级 `>` 而非 `>=`；`evaluate` 纯函数；`test_evaluate_is_deterministic` 用 `memcmp` 断言。                                       |
| 10. 能映射到真实代码          | 每个阶段标注了具体文件与函数（§11），不是空中楼阁。                                                                                           |

---

## 15. 开放问题（需要在实现前确认）

### 15.1 `workspace_id` 跨重启不稳定 —— 已核实，必须改设计

`src/workspace/workspace.c:71`：

```c
snprintf(ws->id, sizeof(ws->id), "ws-%u-%u", group->serial,
         ++group->next_workspace_serial);
```

`group->serial` 与 `next_workspace_serial` 都是**运行时计数器**（`workspace_create` 时自增）。这意味着 `workspace->id` 在同一次会话内稳定（`ext_workspace_handle_v1` 需要它稳定），但**跨重启完全不稳定**——第一次启动可能是 `ws-1-1`，第二次是 `ws-3-1`（取决于组创建顺序与热插拔历史）。

**因此 `effect_workspace = "ws2"` 这类配置在重启后会失效，是本设计的真实缺陷。**

三个候选方案：

| 方案                                    | 优点            | 缺点                                                        | 结论               |
| ------------------------------------- | ------------- | --------------------------------------------------------- | ---------------- |
| A. 用 `workspace->name`（`"1"`…`"N"`）   | 跨重启稳定、用户可见、直觉 | 多输出组时不同组有同名工作区（每个组都有 "1"），需要 `output` 一起限定                | **推荐**           |
| B. 用索引（`index`）                       | 稳定            | 与 name 等价但用户不可见，配置不可读                                     | 不采纳              |
| C. 给 workspace 加真正稳定的 `persistent_id` | 最正确           | 要改 `workspace.c` 的 id 生成逻辑，影响 `ext_workspace` 语义，超出规则系统范围 | 留给 workspace 子系统 |

**修正后的 schema**：

```toml
# 单输出/默认组：按名字即可
effect_workspace = "2"

# 多输出：名字 + 输出限定，避免"每个组都有工作区 2"的歧义
effect_workspace = "2"
effect_output = "DP-1"
```

对应的 C 字段改为：

```c
struct woodland_rule_effects {
    ...
    /* 工作区名字（"1".."N"），不是 id。理由见文档 §15.1：id 含运行时
     * serial，跨重启不稳定，用它配置会在重启后静默失效。
     * 多输出时用 effects.output_name 一起限定。 */
    const char *workspace_name;
};
```

`match_workspace` 同理改为 `workspace_name`（匹配那一刻的工作区名字，语义是"这个窗口当前在哪个编号的工作区上"）。

修改落点：§3.4、§3.5、§5.2、§5.3（示例规则 8）、§6.3、§15。

### 15.2 `effect_output` 在 map 时不可用

`woodland_view_move_to_output()`（`view_state.c:801`）在 `!view->mapped` 时返回 `REJECTED`，而 `woodland_view_map()` 第一行就置 `view->mapped = true`。规则在 `place_initial` 之前应用时 `mapped` 已为 true，所以**实际上可用**——但这依赖一个隐含顺序（`mapped = true` 早于规则应用），需要在实现处加注释锁住。

更干净的做法是让 `move_to_output` 支持"未映射时只记预设"（像 `move_to_workspace` 那样）：加一个 `view->pending_output` 字段，map 时消费。这属于 P2 的健壮性改进，P0 可用"靠顺序"的实现并在注释里写明依赖。

### 15.3 `match.floating` 的取值依赖 `mapped = true` 的先后

`first_map` 时 `arrange` 还没跑，`wants_tiling(view, ws)` 走 `require_mapped=true` 分支，需要 `view->mapped == true`。`map()` 里 `mapped = true` 是第一条语句，规则应用在其后（`place_initial` 之前）——**成立，但是顺序依赖**。

必须在 `rule_apply_first_map()` 的调用点写注释：

```c
/*
 * 顺序依赖（改动前务必读）：本调用必须在视图写入 server->views 之后、
 * place_initial 之前、layout_arrange 之前。
 *
 *   - 在 server->views 之后：wants_tiling 会遍历 server->views 判断。
 *   - 在 place_initial 之前：否则规则给的几何会被默认策略覆盖。
 *   - 在 layout_arrange 之前：arrange 会重建成员表，成员表要读到新 policy。
 *   - 在 SSD 创建之前：view_wants_ssd 读 policy.decoration。
 *   - view->mapped 必须已为 true：match.floating 走 require_mapped 分支。
 */
rule_apply_first_map(view);
```

### 15.4 `deco_csd` 与 `policy.decoration` 冲突时谁赢

建议 **policy 赢**：规则是明确的用户意图，`deco_csd` 是客户端请求。

但 `deco_csd` 还用于 `zxdg_decoration` 的答复（`view_decoration_mode()` 只读 `deco_csd`，不看 `view->ssd` 是否存在——见 `shell.c` 的注释）。所以 `rule_apply` 必须**同时**写 `policy.decoration` 与 `deco_csd`，或让 `view_wants_ssd()` 与 `view_decoration_mode()` 都额外读 `policy.decoration`。

**推荐后者**（两处都读 policy），因为写 `deco_csd` 会伪造"客户端请求"，`get_tree.deco_mode` 与 `csd` 字段会给出误导性的值。代价是 `view_decoration_mode()` 多一层判断——可接受。

### 15.5 是否需要 `match.output` / `match.index`

第一版不做。`match.workspace_name` + `effects.output_name` 已能表达"落到哪"，"从哪匹配"的用途窄且与 `INITIAL` 语义冲突（map 时的 output 还没定）。
