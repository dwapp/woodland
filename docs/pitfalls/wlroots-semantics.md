# wlroots 语义与时序陷阱

本文档总结在 Woodland 开发与扩展协议过程中，因 wlroots 内部实现细节、信号分发机制以及 Wayland 核心时序约束所引发的典型陷阱。

---

## 1. 信号分发与对象生命周期

### `wlr_idle_inhibitor_v1` 先发射 destroy 信号，后从链表中移除
- **现象**：当最后一个空闲抑制器（idle inhibitor）关闭时，合成器的空闲状态机未能恢复，显示器超时后永久不灭屏。
- **原因**：在 wlroots 的 `types/wlr_idle_inhibit_v1.c` 中，`idle_inhibitor_v1_destroy()` 的执行次序为：
  ```c
  wl_signal_emit_mutable(&inhibitor->events.destroy, inhibitor);
  wl_list_remove(&inhibitor->link);
  ```
  在 destroy 信号回调被触发的瞬间，该 inhibitor 尚未从 `manager->inhibitors` 链表中解绑。若直接通过 `wl_list_empty(&manager->inhibitors)` 判断是否已无抑制器，条件判定将永远为 false。
- **解决规则**：聚合状态时应维护合成器自有的 inhibitor 链表，或使用 `wl_list_length(&manager->inhibitors) > 1` 判定（参考 `src/protocol/idle.c`）。回归测试见 `meson test -C build smoke-idle-inhibit`。

### `wl_signal` 监听器按注册顺序同步调用，顺序即行为
- **现象**：跨 surface 移动光标时，相对光标位移（relative pointer）的第一帧增量丢失，或被误发给刚刚失去焦点的旧 surface。
- **原因**：在 `server->cursor->events.motion` 信号上，协议层（发射 relative-pointer）与 shell（更新指针焦点）均注册了回调。若协议层的回调先于 shell 回调注册，分发相对位移时使用的依然是旧的焦点目标。
- **解决规则**：
  1. `woodland_cursor_init_events()` 必须严格在 `woodland_protocol_init()` 之前完成注册（见 `src/server/server.c`）。
  2. 新输出的热插拔补广播监听器必须注册在 `handle_new_output` 之后。
  3. **禁止直接手写 `wl_signal_add`**：新监听器一律通过 `woodland_listener_connect()`（`util/listener.h`）进行连接，确保监听器名称与注册序号进入调试账本，可通过 `wctl get_listeners` 随时审查。

### 协议扩展对象严禁在 destroy 回调中反查 `struct woodland_view *`
- **现象**：客户端关闭窗口时合成器发生偶发性 Use-After-Free 或段错误。
- **原因**：客户端在销毁 toplevel 表面时，挂在 `xdg_toplevel->events.destroy` 或 `xwayland_surface->events.destroy` 上的监听器执行顺序取决于注册时机。Shell 层在窗口创建阶段（`new_toplevel`）最先注册监听器，并在其 destroy 回调中执行了 `view_destroy(view)` 释放了视图结构体。协议层后续注册的 destroy 监听器被唤醒时，`woodland_view` 内存已被释放。
- **解决规则**：协议层上下文（如 decoration、foreign-toplevel 等）中的 destroy 回调只能清理自身状态、解除监听器（`wl_list_remove`）并将指针置 NULL，**绝对不许解引用 view**（参考 `src/protocol/decoration.c:context_handle_toplevel_destroy()`）。

---

## 2. 输出与显示配置管理（wlr-output-management）

### `output-management` 的 test 请求严禁产生任何副作用
- **现象**：使用 `wlr-randr --dryrun` 测试显示器位置调整后，虽然未执行应用，但屏幕实际显示位置发生了错乱。
- **原因**：协议规范要求 `test` 请求仅校验新配置硬件与后端是否支持，不得修改当前运行状态。若在 test 阶段直接调用了 `wlr_output_layout_add/remove`，等于提前修改了合成器的逻辑布局。
- **解决规则**：test 仅调用 `wlr_backend_test()` 校验；真正的布局变更必须在 `commit` 成功后才可执行。多输出配置必须使用 `wlr_backend_test()` + `wlr_backend_commit()` 进行整体验证与提交，严禁逐个调用 `wlr_output_commit_state()`（后者在中途输出失败时无法原子回滚）。

### apply 的 `succeeded` 事件必须先于新一轮 `configuration` + `done`
- **现象**：执行显示配置切换后，客户端（如 kanshi、wdisplays）陷入循环震荡，误认为合成器又产生了一轮外部配置变更。
- **原因**：协议规范明确指出：“若配置变更，变更事件必须紧跟在 `succeeded` 之后”。在 `apply_layout()` 内部修改 `wlr_output_layout` 会触发布局变更信号，而该信号上挂有配置广播逻辑。若在写布局前未抑制广播，客户端会先收到新 configuration 事件，后收到本次请求的 succeeded 事件。
- **解决规则**：`server->proto->output->applying` 标志位的抑制范围必须持续覆盖至 `wlr_output_configuration_v1_send_succeeded()` 发送完毕，之后再统一触发补发广播。
- **拔除输出的处理**：输出被拔除时，已通过 `--off` 禁用的输出并不在 layout 树中，销毁它不会触发 layout change 信号。必须通过 `server->output_removed` 专用信号向协议层显式推送新一轮配置广播。

---

## 3. 全局缩放（Scale）刷新入口收敛

### 缩放变更的影响范围与统一刷新入口
- **影响范围**：缩放变化不仅影响输出渲染，还深度联动四个关键子系统：
  1. 光标主题不同 scale 的加载（`wlr_xcursor_manager_load`）。
  2. scenefx 的圆角与模糊缓存重置。
  3. 服务端装饰（SSD）按钮与标题缓存（cairo device scale 改变，图标缓存失效）。
  4. X11 窗口输出缩放滤波（根据当前所在输出的 scale 选择 nearest 或 bilinear）。
- **触发路径的离散性**：修改 scale 存在三条**完全不相交**的代码路径：
  - 后端直接发起的 `request_state`（例如从其他 TTY 切换回本合成器）。
  - `wlr-output-management` 协议发起的 apply（走 `wlr_backend_commit`，不触发 `request_state`）。
  - SIGHUP 配置重载修改了配置文件的 `[[output]] scale`。
- **解决方案与闸门机制**：
  上述三条路径在物理渲染上最终均汇聚于 `wlr_output.events.commit`。因此，在 `src/output/output.c` 中通过 `handle_commit()` 监听器比对 `output->last_scale`，仅在 scale 确实变更时统一调用 `woodland_output_refresh_all()`。
  - **关键约束**：commit 事件每帧都会触发，`output->last_scale` 的变更检测闸门**绝对不能省略**，否则会导致每一帧都重建全屏所有窗口的 SSD 缓存。
  - **X11 覆盖式窗口（unmanaged）**：不受 `server->views` 链表管理，在 `woodland_output_refresh_all()` 中必须显式调用 `server->hooks.xwayland->refresh_unmanaged_filters` 触发联动重刷。

---

## 4. Xwayland 双管道 IPC 竞态与 Map 信号

### Xwayland 的 X11 / Wayland 双 Socket 竞态导致 `wlr_surface_map()` 遗漏
- **现象**：在 CI 或高负载/检测工具下（尤其开启 ASan / UBSan 时），X11 窗口偶发（或稳定）无法上屏，`wctl get_tree` 查不到已 mapped 的 X11 视图，`smoke-xwindow-control` 冒烟超时失败。
- **原因**：
  Xwayland 同时与合成器建立 X11 协议连接与 Wayland 协议连接，两者运行于不同的 UNIX socket 管道：
  1. X11 客户端调用 `XMapWindow` 后，wlroots XWM 收到 `MapRequest` 并向 Xwayland 发送 `xcb_map_window`。
  2. Xwayland 在 Wayland socket 上创建 `wl_surface`，并由客户端提交首帧 buffer（`wl_surface.attach` + `wl_surface.commit`）。
  3. Xwayland 在 X11 socket 上发送 `WL_SURFACE_SERIAL` / `WL_SURFACE_ID` client message。
  
  在 wlroots 内部（`xwayland/xwm.c`）：
  - wlroots 仅在 `xwayland_surface_associate()` 时才将 `xsurface->surface_commit` 挂接到 `surface->events.commit`，并在回调 `xwayland_surface_handle_commit()` 中调用 `wlr_surface_map(surface)`。
  - 若 Wayland socket 上的首帧 commit 早于 X11 socket 上的 associate 处理到达，该 commit 发生时 wlroots 尚未挂接 `surface_commit` 监听器，从而错过了调用 `wlr_surface_map()` 的时机。
  - wlroots 的 `xwayland_surface_associate()` 本身遗漏了对已有 buffer 的检查（未检查 `wlr_surface_has_buffer(surface)`）。
  - X11 客户端在窗口 map/expose 前通常不会渲染新一帧，导致不会产生后续 commit。`surface->mapped` 永久为 false，wlroots 永远不会发射 `surface->events.map`。
- **解决规则（已进上游，本地不再打补丁）**：
  wlroots `c2d20149` 起 `xwayland_surface_associate()` 自己就补上了这个检查（`xwm.c` 中
  `wl_signal_emit_mutable(&xsurface->events.associate, NULL)` 之后紧跟
  `if (wlr_surface_has_buffer(surface)) { wlr_surface_map(surface); }`），并附了
  「X11 / Wayland 两条 socket 之间没有同步」的注释。
  因此原先的 `subprojects/packagefiles/wlroots-xwayland-associate-map.patch` 已随 wlroots
  升级一并删除；**不要因为 `subprojects/wlroots.wrap` 里没有它，就以为这个竞态没被处理**。
  由于 `events.associate` 发射时合成器已挂接 `surface->events.map` 监听器，wlroots 调用
  `wlr_surface_map(surface)` 时发射的 map 信号会正常驱动合成器的 `xwl_map` 流程，合成器端
  无需手动越权调用 `wlr_surface_map()`。

### `wl_event_source_check()` 的回调 mask 恒为 0，XWM 必须据此抽干 libxcb 队列
- **现象**：X11 窗口（`smoke-xwayland` 里的 xterm）拿不到 map / 焦点，窗口列表与像素断言
  超时；合成器日志里看不到错误，X11 客户端本身也不报错。
- **原因**：
  1. libwayland 的 `post_dispatch_check()` 用一个 `ep.events` 恒为 0 的 `struct epoll_event`
     回调所有 check source，fd 适配器 `wl_event_source_fd_dispatch()` 把它翻译成
     **`mask == 0`**，再交给 `wl_event_loop_fd_func_t`。
  2. wlroots 在 `xwm_init()` 里调了 `wl_event_source_check(xwm->event_source)`，所以
     `x11_event_handler()` 被 `mask == 0` 调用是**常态**，不是边角情况。
  3. 旧代码只在 `mask & WL_EVENT_READABLE` 时读事件，check 轮读到 0 条并返回 0
     （`needs_recheck = false`，wayland 不再回调）；若同一轮 epoll 还报了可写，`WRITABLE`
     分支会把 mask 改回 `WL_EVENT_READABLE`，于是 epoll 也不再报这个 fd。
  4. 结果是 xcb 内部队列里的事件要等下一次无关的 X11 事件把 `wm_fd` 顶成可读才被处理。
     而 `xwm.c` 里有二十余处同步 `xcb_*_reply()`，正是事件在内部队列堆积的来源。
- **解决规则**：
  通过 Meson wrap 的 `diff_files` 机制（补丁位于
  `subprojects/packagefiles/wlroots-xwm-check-drain.patch`，在 `subprojects/wlroots.wrap`
  中声明）让 `x11_event_handler()` 在 check 轮也读事件：
  ```diff
  --- a/xwayland/xwm.c
  +++ b/xwayland/xwm.c
  @@ -2261,7 +2261,9 @@ static int x11_event_handler(int fd, uint32_t mask, void *data) {
   	}
   
   	int count = 0;
  -	if (mask & WL_EVENT_READABLE) {
  +	// wl_event_source_check() invokes the callback with mask == 0 to drain
  +	// events already buffered in libxcb after synchronous xcb_*_reply() calls.
  +	if (mask == 0 || (mask & WL_EVENT_READABLE)) {
   		count = read_x11_events(xwm);
   		if (count) {
   			xwm_schedule_flush(xwm);
  ```
  - **`mask == 0` 是承重条件，不许当冗余删掉**：删掉它 check 轮就永远读不到事件，
    上面第 3、4 步的死锁链条会原样回来。
  - 读到事件后返回 `count > 0` 会让 `needs_recheck` 为真，wayland 可能多回调一轮，
    下一轮读到 0 才收敛——这是预期代价，不是 bug。
  - 判据：**只要给 wlroots 的 fd source 挂过 `wl_event_source_check()`，回调里就必须
    处理 `mask == 0`**。`src/` 里目前没有直接调用 `wl_event_source_check()`，但子项目
    wlroots 内部有；改这类代码时先 `grep -rn wl_event_source_check subprojects/wlroots/`。


