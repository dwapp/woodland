# headless 合成器骨架：多个 UI/状态机测试共用同一套初始化与逆序销毁。
# 各测试仍可以在这个骨架上加自己的工作区/视图，不改变 harness 的职责。
test_harness_src = files('harness.c')

test_log = executable('test_log', 'test_log.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: util_lib)
test('log', test_log, suite: ['unit', 'quick'])

# 窗口规则引擎的纯计算层。刻意只链 rules_lib：引擎不碰 scene / server，
# 哪天有人往 src/rules 里塞了运行时依赖，这里会第一个链接失败——分层哨兵。
test_window_rules = executable('test_window_rules', 'test_window_rules.c',
  include_directories: woodland_inc,
  link_with: rules_lib)
test('window_rules', test_window_rules, suite: ['unit', 'quick'])

# 摆位/约束/贴边的纯几何层。刻意只链 geometry_lib，不带 harness / scene / server：
# 这些计算不该需要起 display 才能测，谁往 src/geometry 里塞运行时依赖会第一个链接失败。
test_geometry = executable('test_geometry', 'test_geometry.c',
  include_directories: woodland_inc,
  dependencies: [wlroots.partial_dependency(compile_args: true, includes: true)],
  link_with: geometry_lib)
test('geometry', test_geometry, suite: ['unit', 'quick'])

# 布局纯算术层（加权行切分 / master 两区 / scrolling 列定位）。刻意只链
# layout_calc_lib，不带 harness / scene / server，保证算术保持零依赖。
test_layout_calc = executable('test_layout_calc', 'test_layout_calc.c',
  include_directories: woodland_inc,
  dependencies: [wlroots.partial_dependency(compile_args: true, includes: true)],
  link_with: layout_calc_lib)
test('layout_calc', test_layout_calc, suite: ['unit', 'quick'])

test_output = executable('test_output', 'test_output.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [output_lib, session_lock_lib, cursor_lib, shell_lib, layer_lib, ssd_lib, effect_lib, workspace_lib, capture_lib, util_lib])
test('output', test_output, suite: ['unit', 'quick'])

# outputs.json / output-uuids.json 的纯解析与合并。只链 output_config_core_lib：
# 喂 JSON 文本即可断言，不碰文件系统/display。
test_output_config_core = executable('test_output_config_core', 'test_output_config_core.c',
  dependencies: [wayland_server],
  include_directories: woodland_inc,
  link_with: output_config_core_lib)
test('output_config_core', test_output_config_core, suite: ['unit', 'quick'])

test_output_config = executable('test_output_config', 'test_output_config.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [output_lib, session_lock_lib, cursor_lib, shell_lib, layer_lib, ssd_lib, effect_lib, workspace_lib, capture_lib, util_lib])
test('output_config', test_output_config, suite: ['unit', 'quick'])

test_cursor = executable('test_cursor', 'test_cursor.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [cursor_lib, util_lib])
test('cursor', test_cursor, suite: ['unit', 'quick'])

sc_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-shortcut-manager-unstable-v3.xml'
test_seat_srcs = ['test_seat.c']
test_seat_deps = [scene_deps, wayland_server, xkbcommon]
test_seat_c_args = []
if wayland_client_dep.found() and wayland_scanner.found() and fs.exists(sc_xml)
  test_seat_deps += wayland_client_dep
  test_seat_c_args += ['-DTEST_SEAT_HAS_SHORTCUT_CLIENT=1']
  test_seat_srcs += custom_target('test-seat-shortcut-client-header',
    input: sc_xml,
    output: 'test-seat-treeland-shortcut-manager-unstable-v3-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  test_seat_srcs += custom_target('test-seat-shortcut-client-code',
    input: sc_xml,
    output: 'test-seat-treeland-shortcut-manager-unstable-v3-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endif

test_seat = executable('test_seat', test_seat_srcs,
  c_args: test_seat_c_args,
  dependencies: test_seat_deps,
  include_directories: woodland_inc,
  # seat.c 现在会调 protocol 层的 idle / 快捷键抑制钩子
  link_with: [cursor_lib, output_lib, shell_lib, seat_lib, session_lock_lib, ime_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, protocol_lib, util_lib])
test('seat', test_seat, suite: ['unit', 'quick'])

test_workspace = executable('test_workspace', ['test_workspace.c', test_harness_src],
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  # workspace 切换会回调焦点回退（focus.c 在 shell_lib 里）
  link_with: [output_lib, cursor_lib, shell_lib, workspace_lib, ssd_lib, effect_lib, layer_lib, seat_lib, session_lock_lib, ime_lib, capture_lib, util_lib])
test('workspace', test_workspace, suite: ['unit', 'quick'])

test_layout = executable('test_layout', ['test_layout.c', test_harness_src],
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  # 布局编在 shell_lib 里（几何应用走 placement），workspace 提供每工作区实例
  link_with: [output_lib, cursor_lib, shell_lib, workspace_lib, ssd_lib, effect_lib, layer_lib, seat_lib, session_lock_lib, ime_lib, capture_lib, util_lib])
test('layout', test_layout, suite: ['unit', 'quick'])

test_view = executable('test_view', 'test_view.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [output_lib, cursor_lib, shell_lib, layer_lib, ssd_lib, effect_lib, workspace_lib, session_lock_lib, capture_lib, util_lib] + xwayland_libs)
test('view', test_view, suite: ['unit', 'quick'])

test_view_state = executable('test_view_state', 'test_view_state.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [output_lib, cursor_lib, shell_lib, layer_lib, ssd_lib, effect_lib, workspace_lib, session_lock_lib, capture_lib, util_lib] + xwayland_libs)
test('view_state', test_view_state, suite: ['unit', 'quick'])

test_layer = executable('test_layer', 'test_layer.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [output_lib, cursor_lib, layer_lib, shell_lib, seat_lib, session_lock_lib, ime_lib, workspace_lib, ssd_lib, effect_lib, util_lib])
test('layer', test_layer, suite: ['unit', 'quick'])

test_ssd = executable('test_ssd', 'test_ssd.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [ssd_lib, effect_lib, cursor_lib, shell_lib, output_lib, layer_lib, workspace_lib, session_lock_lib, capture_lib, util_lib])
test('ssd', test_ssd, suite: ['unit', 'quick'])

# 圆角/模糊的"意图 → 参数"换算：不建 compositor，两种构建都要过
test_effect = executable('test_effect', 'test_effect.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  # effect_lib 在前：它引用 ssd_lib 的标题栏判定，静态库要按这个顺序解符号
  link_with: [effect_lib, ssd_lib, config_lib, cursor_lib, shell_lib, output_lib, layer_lib, workspace_lib, session_lock_lib, capture_lib, util_lib])
test('effect', test_effect, suite: ['unit', 'quick'])

test_placement = executable('test_placement', 'test_placement.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [output_lib, cursor_lib, shell_lib, ssd_lib, effect_lib, workspace_lib, layer_lib, session_lock_lib, capture_lib, util_lib])
test('placement', test_placement, suite: ['unit', 'quick'])

test_focus = executable('test_focus', 'test_focus.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [output_lib, cursor_lib, shell_lib, ssd_lib, effect_lib, workspace_lib, layer_lib, session_lock_lib, capture_lib, util_lib])
test('focus', test_focus, suite: ['unit', 'quick'])

test_capture = executable('test_capture', 'test_capture.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [capture_lib, util_lib])
test('capture', test_capture, suite: ['unit', 'quick'])

test_json = executable('test_json', 'test_json.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: util_lib)
test('json', test_json, suite: ['unit', 'quick'])

# selfcheck.c 编译在 shell_lib 里（和 focus/placement 同处），
# 所以这里链 shell_lib 而不是单独的库
test_selfcheck = executable('test_selfcheck', 'test_selfcheck.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [output_lib, cursor_lib, shell_lib, ssd_lib, effect_lib, workspace_lib, layer_lib,
              session_lock_lib, capture_lib, util_lib])
test('selfcheck', test_selfcheck, suite: ['unit', 'quick'])

# trace 是叶子模块（只链 util），所以这里单独链它，不用把 shell/output 拖进来
test_trace = executable('test_trace', 'test_trace.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [trace_lib, util_lib])
test('trace', test_trace, suite: ['unit', 'quick'])

# listener 同样是 util 叶子模块
test_listener = executable('test_listener', 'test_listener.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: util_lib)
test('listener', test_listener, suite: ['unit', 'quick'])

test_drm_lease = executable('test_drm_lease', 'test_drm_lease.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [protocol_lib, output_lib, cursor_lib, shell_lib, seat_lib, session_lock_lib, ime_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, util_lib])
test('drm_lease', test_drm_lease, suite: ['unit', 'quick'])

test_pointer_constraints = executable('test_pointer_constraints', 'test_pointer_constraints.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [cursor_lib, protocol_lib, output_lib, shell_lib, seat_lib, session_lock_lib, ime_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, util_lib])
test('pointer_constraints', test_pointer_constraints, suite: ['unit', 'quick'])

if wayland_client_dep.found()
  test_syncobj = executable('test_syncobj', 'test_syncobj.c',
    dependencies: [scene_deps, wayland_server, wayland_client_dep],
    include_directories: woodland_inc,
    link_with: [protocol_lib, output_lib, cursor_lib, shell_lib, seat_lib, session_lock_lib, ime_lib, workspace_lib, layer_lib, ssd_lib, capture_lib, util_lib])
  test('syncobj', test_syncobj, suite: ['unit', 'quick'])
endif
sec_ctx_xml = wp_datadir / 'staging' / 'security-context' / 'security-context-v1.xml'
test_sec_ctx_srcs = ['test_security_context.c']
test_sec_ctx_deps = [scene_deps, wayland_server]
test_sec_ctx_c_args = []
if wayland_client_dep.found() and wayland_scanner.found() and wp_datadir != '' and fs.exists(sec_ctx_xml)
  test_sec_ctx_deps += wayland_client_dep
  test_sec_ctx_c_args += ['-DTEST_HAS_SECURITY_CONTEXT_CLIENT=1']
  test_sec_ctx_srcs += custom_target('security-context-client-header',
    input: sec_ctx_xml,
    output: 'security-context-v1-client-protocol.h',
    command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  test_sec_ctx_srcs += custom_target('security-context-client-code',
    input: sec_ctx_xml,
    output: 'security-context-v1-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endif

test_security_context = executable('test_security_context', test_sec_ctx_srcs,
  c_args: test_sec_ctx_c_args,
  dependencies: test_sec_ctx_deps,
  include_directories: woodland_inc,
  link_with: [protocol_lib] + xwayland_libs + [output_lib, cursor_lib, shell_lib, seat_lib, session_lock_lib, ime_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, util_lib, trace_lib, ipc_lib])
test('security_context', test_security_context, suite: ['unit', 'quick'])


test_config = executable('test_config', 'test_config.c',
  dependencies: [scene_deps, wayland_server, xkbcommon],
  include_directories: woodland_inc,
  link_with: [config_lib, util_lib, trace_lib, output_lib, cursor_lib, shell_lib, seat_lib, session_lock_lib, ime_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, ipc_lib, protocol_lib, magnifier_lib, anim_lib])
test('config', test_config, suite: ['unit', 'quick'])

# treeland-compositor-action 的动作表 / 工作区映射：纯逻辑，不建 display。
# protocol_lib 里的 compositor_action.c.o 会拉入 workspace 切换、trace 和
# wlroots 日志符号，所以链接列表跟 test_workspace 一样长。
test_compositor_action = executable('test_compositor_action', 'test_compositor_action.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [protocol_lib, workspace_lib, trace_lib, util_lib, shell_lib,
              output_lib, cursor_lib, layer_lib, ssd_lib, effect_lib, seat_lib,
              session_lock_lib, ime_lib, capture_lib])
test('compositor_action', test_compositor_action, suite: ['unit', 'quick'])

# treeland-appearance / -manager：set_* 分档表、越界裁剪、字体描述串的拆分合成。
# 纯逻辑，不建 display；裁剪上界来自 cursor.h / ssd.h，字体串解析在 ssd_lib
# （pango），所以链接列表跟 test_compositor_action 一样长。
test_appearance = executable('test_appearance', 'test_appearance.c',
  dependencies: [scene_deps, wayland_server, cairo, pangocairo],
  include_directories: woodland_inc,
  link_with: [protocol_lib, workspace_lib, trace_lib, util_lib, shell_lib,
              output_lib, cursor_lib, layer_lib, ssd_lib, effect_lib, seat_lib,
              session_lock_lib, ime_lib, capture_lib])
test('appearance', test_appearance, suite: ['unit', 'quick'])

# treeland-foreign-toplevel-manager-v3 的纯逻辑：state 数组编码 + 属性差量。
# 刻意只链 toplevel_diff_lib，不带 harness / scene / server，保证纯计算层
# 保持零运行时依赖。
test_foreign_toplevel = executable('test_foreign_toplevel', 'test_foreign_toplevel.c',
  include_directories: woodland_inc,
  link_with: toplevel_diff_lib)
test('foreign_toplevel', test_foreign_toplevel, suite: ['unit', 'quick'])

# treeland-xwindow-control-v1：fixed 取整、目标坐标饱和、状态默认值。
# 纯逻辑，不建 display；xwindow_control.c.o 会经 security_context.c.o 拉入
# wlroots 的 security-context / global-filter 符号，链接列表跟
# test_compositor_action 一样长。
test_xwindow_control = executable('test_xwindow_control', 'test_xwindow_control.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [protocol_lib, workspace_lib, trace_lib, util_lib, shell_lib,
              output_lib, cursor_lib, layer_lib, ssd_lib, effect_lib, seat_lib,
              session_lock_lib, ime_lib, capture_lib])
test('xwindow_control', test_xwindow_control, suite: ['unit', 'quick'])

# treeland-shortcut-manager-v3：PortableText 解析 / 有效性 / 匹配 / 动作分档。
# 纯逻辑，但 shortcut.c.o 会拉入窗口与工作区动作，链接列表跟
# test_compositor_action 一样长；xkbcommon 只被本测试直接用到。
test_shortcut = executable('test_shortcut', 'test_shortcut.c',
  dependencies: [scene_deps, wayland_server, xkbcommon],
  include_directories: woodland_inc,
  link_with: [protocol_lib, workspace_lib, trace_lib, util_lib, shell_lib,
              output_lib, cursor_lib, layer_lib, ssd_lib, effect_lib, seat_lib,
              session_lock_lib, ime_lib, capture_lib, ipc_lib])
test('shortcut', test_shortcut, suite: ['unit', 'quick'])

vk_xml = meson.project_source_root() + '/subprojects/wlroots/protocol/virtual-keyboard-unstable-v1.xml'
im_xml = meson.project_source_root() + '/subprojects/wlroots/protocol/input-method-unstable-v2.xml'

test_ime_srcs = ['test_ime.c']
test_ime_deps = [scene_deps, wayland_server, xkbcommon]
if wayland_client_dep.found() and wayland_scanner.found()
  test_ime_deps += wayland_client_dep
  foreach p : [[vk_xml, 'virtual-keyboard-unstable-v1'],
               [im_xml, 'input-method-unstable-v2']]
    test_ime_srcs += custom_target(p[1] + '-client-header',
      output: p[1] + '-client-protocol.h',
      command: [wayland_scanner, 'client-header', p[0], '@OUTPUT@'])
    test_ime_srcs += custom_target(p[1] + '-client-code',
      output: p[1] + '-protocol.c',
      command: [wayland_scanner, 'private-code', p[0], '@OUTPUT@'])
  endforeach
endif

test_ime = executable('test_ime', test_ime_srcs,
  dependencies: test_ime_deps,
  include_directories: woodland_inc,
  link_with: [ime_lib, seat_lib, session_lock_lib, cursor_lib, output_lib, shell_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, protocol_lib, util_lib])
test('ime', test_ime, suite: ['unit', 'quick'])

if wayland_client_dep.found() and wayland_scanner.found()
  vp_xml = meson.project_source_root() + '/subprojects/wlroots/protocol/wlr-virtual-pointer-unstable-v1.xml'
  test_vp_srcs = [
    'test_virtual_pointer.c',
    custom_target('wlr-virtual-pointer-unstable-v1-client-header',
      output: 'wlr-virtual-pointer-unstable-v1-client-protocol.h',
      command: [wayland_scanner, 'client-header', vp_xml, '@OUTPUT@']),
    custom_target('wlr-virtual-pointer-unstable-v1-client-code',
      output: 'wlr-virtual-pointer-unstable-v1-protocol.c',
      command: [wayland_scanner, 'private-code', vp_xml, '@OUTPUT@']),
  ]
  test_virtual_pointer = executable('test_virtual_pointer', test_vp_srcs,
    dependencies: [scene_deps, wayland_server, wayland_client_dep],
    include_directories: woodland_inc,
    link_with: [seat_lib, cursor_lib, output_lib, shell_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, protocol_lib, ime_lib, session_lock_lib, util_lib])
  test('virtual_pointer', test_virtual_pointer, suite: ['unit', 'quick'])
endif

if wayland_client_dep.found() and wayland_scanner.found() and wp_datadir != ''
  session_lock_xml = wp_datadir / 'staging' / 'ext-session-lock' / 'ext-session-lock-v1.xml'
  if fs.exists(session_lock_xml)
    test_session_lock_srcs = ['test_session_lock.c']
    test_session_lock_srcs += custom_target('ext-session-lock-v1-client-header',
      output: 'ext-session-lock-v1-client-protocol.h',
      command: [wayland_scanner, 'client-header', session_lock_xml, '@OUTPUT@'])
    test_session_lock_srcs += custom_target('ext-session-lock-v1-client-code',
      output: 'ext-session-lock-v1-protocol.c',
      command: [wayland_scanner, 'private-code', session_lock_xml, '@OUTPUT@'])

    fontconfig_dep = dependency('fontconfig', required: false)
    test_session_lock = executable('test_session_lock', test_session_lock_srcs,
      dependencies: [scene_deps, wayland_server, wayland_client_dep, xkbcommon, fontconfig_dep, cairo, pangocairo],
      include_directories: woodland_inc,
      link_with: [session_lock_lib, output_lib, cursor_lib, shell_lib, seat_lib, ime_lib, protocol_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, util_lib])
    test('session_lock', test_session_lock, suite: ['unit', 'quick'])
  endif
endif

if wayland_client_dep.found() and wayland_scanner.found()
  gamma_xml = meson.project_source_root() + '/subprojects/wlroots/protocol/wlr-gamma-control-unstable-v1.xml'
  if fs.exists(gamma_xml)
    test_gamma_control_srcs = ['test_gamma_control.c']
    test_gamma_control_srcs += custom_target('wlr-gamma-control-unstable-v1-client-header',
      output: 'wlr-gamma-control-unstable-v1-client-protocol.h',
      command: [wayland_scanner, 'client-header', gamma_xml, '@OUTPUT@'])
    test_gamma_control_srcs += custom_target('wlr-gamma-control-unstable-v1-client-code',
      output: 'wlr-gamma-control-unstable-v1-protocol.c',
      command: [wayland_scanner, 'private-code', gamma_xml, '@OUTPUT@'])

    test_gamma_control = executable('test_gamma_control', test_gamma_control_srcs,
      dependencies: [scene_deps, wayland_server, wayland_client_dep],
      include_directories: woodland_inc,
      link_with: [protocol_lib, output_lib, cursor_lib, shell_lib, seat_lib, ime_lib, session_lock_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, util_lib])
    test('gamma_control', test_gamma_control, suite: ['unit', 'quick'])
  endif

if wayland_client_dep.found() and wayland_scanner.found() and wp_datadir != ''
  tearing_xml = wp_datadir / 'staging' / 'tearing-control' / 'tearing-control-v1.xml'
  if fs.exists(tearing_xml)
    test_tearing_srcs = ['test_tearing.c']
    test_tearing_srcs += custom_target('tearing-control-v1-client-header',
      output: 'tearing-control-v1-client-protocol.h',
      command: [wayland_scanner, 'client-header', tearing_xml, '@OUTPUT@'])
    test_tearing_srcs += custom_target('tearing-control-v1-client-code',
      output: 'tearing-control-v1-protocol.c',
      command: [wayland_scanner, 'private-code', tearing_xml, '@OUTPUT@'])

    test_tearing = executable('test_tearing', test_tearing_srcs,
      dependencies: [scene_deps, wayland_server, wayland_client_dep],
      include_directories: [woodland_inc, include_directories('../../src/protocol')],
      link_with: [protocol_lib, output_lib, cursor_lib, shell_lib, seat_lib, ime_lib, session_lock_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, util_lib, config_lib, trace_lib])
    test('tearing', test_tearing, suite: ['unit', 'quick'])
  endif
endif
endif

if wayland_client_dep.found() and wayland_scanner.found() and wp_datadir != ''
  xdg_shell_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
  if fs.exists(xdg_shell_xml)
    test_popup_srcs = ['test_popup.c']
    test_popup_srcs += custom_target('test-popup-xdg-shell-client-header',
      output: 'test-popup-xdg-shell-client-protocol.h',
      command: [wayland_scanner, 'client-header', xdg_shell_xml, '@OUTPUT@'])
    test_popup_srcs += custom_target('test-popup-xdg-shell-client-code',
      output: 'test-popup-xdg-shell-protocol.c',
      command: [wayland_scanner, 'private-code', xdg_shell_xml, '@OUTPUT@'])

    test_popup = executable('test_popup', test_popup_srcs,
      dependencies: [scene_deps, wayland_server, wayland_client_dep, xkbcommon],
      include_directories: woodland_inc,
      link_with: [protocol_lib, shell_lib, layer_lib, output_lib, cursor_lib, seat_lib, ime_lib, ssd_lib, effect_lib, workspace_lib, session_lock_lib, capture_lib, util_lib, config_lib, trace_lib, dnd_lib] + xwayland_libs)
    test('popup', test_popup, suite: ['unit', 'quick'])

    test_xdg_shell_srcs = ['test_xdg_shell.c']
    test_xdg_shell_srcs += custom_target('test-xdg-shell-client-header',
      output: 'test-xdg-shell-client-protocol.h',
      command: [wayland_scanner, 'client-header', xdg_shell_xml, '@OUTPUT@'])
    test_xdg_shell_srcs += custom_target('test-xdg-shell-client-code',
      output: 'test-xdg-shell-protocol.c',
      command: [wayland_scanner, 'private-code', xdg_shell_xml, '@OUTPUT@'])

    xdg_deco_xml = wp_datadir / 'unstable' / 'xdg-decoration' / 'xdg-decoration-unstable-v1.xml'
    layer_shell_xml = meson.project_source_root() / 'protocols' / 'tests' / 'wlr-layer-shell-unstable-v1.xml'
    if fs.exists(xdg_deco_xml) and fs.exists(layer_shell_xml)
      test_xdg_shell_srcs += custom_target('test-xdg-deco-client-header',
        output: 'test-xdg-deco-client-protocol.h',
        command: [wayland_scanner, 'client-header', xdg_deco_xml, '@OUTPUT@'])
      test_xdg_shell_srcs += custom_target('test-xdg-deco-client-code',
        output: 'test-xdg-deco-protocol.c',
        command: [wayland_scanner, 'private-code', xdg_deco_xml, '@OUTPUT@'])
      test_xdg_shell_srcs += custom_target('test-xdg-layer-shell-client-header',
        output: 'test-xdg-layer-shell-client-protocol.h',
        command: [wayland_scanner, 'client-header', layer_shell_xml, '@OUTPUT@'])
      test_xdg_shell_srcs += custom_target('test-xdg-layer-shell-client-code',
        output: 'test-xdg-layer-shell-protocol.c',
        command: [wayland_scanner, 'private-code', layer_shell_xml, '@OUTPUT@'])
      system_bell_xml = wp_datadir / 'staging' / 'xdg-system-bell' / 'xdg-system-bell-v1.xml'
      if fs.exists(system_bell_xml)
        test_xdg_shell_srcs += custom_target('test-xdg-system-bell-client-header',
          output: 'test-xdg-system-bell-client-protocol.h',
          command: [wayland_scanner, 'client-header', system_bell_xml, '@OUTPUT@'])
        test_xdg_shell_srcs += custom_target('test-xdg-system-bell-client-code',
          output: 'test-xdg-system-bell-protocol.c',
          command: [wayland_scanner, 'private-code', system_bell_xml, '@OUTPUT@'])
      endif

      test_xdg_shell = executable('test_xdg_shell', test_xdg_shell_srcs,
        dependencies: [scene_deps, wayland_server, wayland_client_dep, xkbcommon, cairo, pangocairo],
        include_directories: woodland_inc,
        link_with: [protocol_lib, shell_lib, layer_lib, output_lib, cursor_lib, seat_lib, ime_lib, ssd_lib, effect_lib, workspace_lib, session_lock_lib, capture_lib, util_lib, config_lib, trace_lib, dnd_lib] + xwayland_libs)
      test('xdg_shell', test_xdg_shell, suite: ['unit', 'quick'])
    endif

    remote_subsurface_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-remote-subsurface-unstable-v1.xml'
    if fs.exists(remote_subsurface_xml)
      test_remote_subsurface_srcs = ['test_remote_subsurface.c']
      test_remote_subsurface_srcs += custom_target('test-remote-subsurface-client-header',
        output: 'test-remote-subsurface-client-protocol.h',
        command: [wayland_scanner, 'client-header', remote_subsurface_xml, '@OUTPUT@'])
      test_remote_subsurface_srcs += custom_target('test-remote-subsurface-client-code',
        output: 'test-remote-subsurface-protocol.c',
        command: [wayland_scanner, 'private-code', remote_subsurface_xml, '@OUTPUT@'])
      test_remote_subsurface_srcs += custom_target('test-remote-subsurface-xdg-shell-client-header',
        output: 'test-remote-subsurface-xdg-shell-client-protocol.h',
        command: [wayland_scanner, 'client-header', xdg_shell_xml, '@OUTPUT@'])
      test_remote_subsurface_srcs += custom_target('test-remote-subsurface-xdg-shell-client-code',
        output: 'test-remote-subsurface-xdg-shell-protocol.c',
        command: [wayland_scanner, 'private-code', xdg_shell_xml, '@OUTPUT@'])

      test_remote_subsurface = executable('test_remote_subsurface', test_remote_subsurface_srcs,
        dependencies: [scene_deps, wayland_server, wayland_client_dep, xkbcommon],
        include_directories: woodland_inc,
        link_with: [protocol_lib, shell_lib, layer_lib, output_lib, cursor_lib, seat_lib, ime_lib, ssd_lib, effect_lib, workspace_lib, session_lock_lib, capture_lib, util_lib, config_lib, trace_lib, dnd_lib] + xwayland_libs)
      test('remote_subsurface', test_remote_subsurface, suite: ['unit', 'quick'])
    endif
  endif
endif

# dnd 同样是叶子模块（scene + trace）。真拖拽没法 headless 驱动，这里只
# 驱动状态机：图标树的开关/置顶、空图标、重复 destroy。
test_dnd = executable('test_dnd', 'test_dnd.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [dnd_lib, trace_lib, util_lib])
test('dnd', test_dnd, suite: ['unit', 'quick'])
test_action = executable('test_action', ['test_action.c', test_harness_src],
  dependencies: [scene_deps, wayland_server, pangocairo, cairo, xkbcommon],
  include_directories: woodland_inc,
  link_with: [shell_lib, output_lib, cursor_lib, workspace_lib, ssd_lib, effect_lib, layer_lib, session_lock_lib, capture_lib, util_lib, trace_lib, dnd_lib] + xwayland_libs)
test('action', test_action, suite: ['unit', 'quick'])

test_window_menu = executable('test_window_menu', ['test_window_menu.c', test_harness_src],
  dependencies: [scene_deps, wayland_server, pangocairo, cairo, xkbcommon],
  include_directories: woodland_inc,
  link_with: [shell_lib, output_lib, cursor_lib, workspace_lib, ssd_lib, effect_lib, layer_lib, session_lock_lib, capture_lib, util_lib, trace_lib, dnd_lib] + xwayland_libs)
test('window_menu', test_window_menu, suite: ['unit', 'quick'])

test_multitask_view = executable('test_multitask_view',
  ['test_multitask_view.c', test_harness_src],
  dependencies: [scene_deps, wayland_server, pangocairo, cairo, xkbcommon],
  include_directories: woodland_inc,
  link_with: [shell_lib, output_lib, cursor_lib, workspace_lib, ssd_lib, effect_lib, layer_lib, session_lock_lib, capture_lib, util_lib, trace_lib, dnd_lib] + xwayland_libs)
test('multitask_view', test_multitask_view, suite: ['unit', 'quick'])

# Alt+Tab 切换器：下标轮转、候选快照、中途掉窗口。要真 scene（面板是 cairo
# 画的 buffer），所以依赖列表跟 test_window_menu 一样。
test_window_switcher = executable('test_window_switcher',
  ['test_window_switcher.c', test_harness_src],
  dependencies: [scene_deps, wayland_server, pangocairo, cairo, xkbcommon],
  include_directories: woodland_inc,
  link_with: [shell_lib, output_lib, cursor_lib, workspace_lib, ssd_lib, effect_lib, layer_lib, session_lock_lib, capture_lib, util_lib, trace_lib, dnd_lib] + xwayland_libs)
test('window_switcher', test_window_switcher, suite: ['unit', 'quick'])

# 显示桌面：候选过滤、无焦点级联、部分恢复、跨区迁出、切工作区、锁屏与模态清理
test_show_desktop = executable('test_show_desktop', 'test_show_desktop.c',
  dependencies: [scene_deps, wayland_server, pangocairo, cairo, xkbcommon],
  include_directories: woodland_inc,
  link_with: [shell_lib, output_lib, cursor_lib, workspace_lib, ssd_lib, effect_lib, layer_lib, session_lock_lib, capture_lib, util_lib, trace_lib, dnd_lib] + xwayland_libs)
test('show_desktop', test_show_desktop, suite: ['unit', 'quick'])

# 环境探测：只是字符串判断，但 woodland_desktop_is_dde() 决定合成器要不要
# 在会话里拉 woodland-shortcutd（判错会抢走 DDE 的全局快捷键）。
test_env = executable('test_env', 'test_env.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: util_lib)
test('env', test_env, suite: ['unit', 'quick'])

# woodland-shortcutd 的配置层与命令启动器：不连 display，只测"用户写了什么、
# 我们打算注册什么、命令怎么起"。协议交互由 smoke-shortcutd 覆盖。
test_shortcutd_config = executable('test_shortcutd_config', 'test_shortcutd_config.c',
  include_directories: woodland_inc,
  link_with: shortcutd_core_lib)
test('shortcutd_config', test_shortcutd_config, suite: ['unit', 'quick'])

test_shortcutd_spawn = executable('test_shortcutd_spawn', 'test_shortcutd_spawn.c',
  include_directories: woodland_inc,
  link_with: shortcutd_core_lib)
test('shortcutd_spawn', test_shortcutd_spawn, suite: ['unit', 'quick'])

test_ipc = executable('test_ipc', 'test_ipc.c',
  dependencies: [scene_deps, wayland_server, xkbcommon, cairo, pangocairo],
  include_directories: [woodland_inc, include_directories('../../src/ipc')],
  link_with: [ipc_lib, util_lib, trace_lib, shell_lib, output_lib, workspace_lib,
              ssd_lib, effect_lib, cursor_lib, layer_lib, seat_lib, session_lock_lib,
              ime_lib, capture_lib, config_lib, protocol_lib, dnd_lib] + xwayland_libs)
test('ipc', test_ipc, suite: ['unit', 'quick'])

test_dde_shell = executable('test_dde_shell', 'test_dde_shell.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [protocol_lib, util_lib, trace_lib, effect_lib, shell_lib, output_lib, cursor_lib,
              workspace_lib, ssd_lib, layer_lib, session_lock_lib, capture_lib, dnd_lib] + xwayland_libs)
test('dde_shell', test_dde_shell, suite: ['unit', 'quick'])

test_wine_protocols = executable('test_wine_protocols', 'test_wine_protocols.c',
  dependencies: [scene_deps, wayland_server],
  include_directories: [woodland_inc, include_directories('../../src/protocol')],
  link_with: [protocol_lib, util_lib, trace_lib, effect_lib, shell_lib, output_lib, cursor_lib,
              workspace_lib, ssd_lib, layer_lib, session_lock_lib, capture_lib, dnd_lib] + xwayland_libs)
test('wine_protocols', test_wine_protocols, suite: ['unit', 'quick'])

test_magnifier = executable('test_magnifier', ['test_magnifier.c', test_harness_src],
  dependencies: [scene_deps, wayland_server],
  include_directories: woodland_inc,
  link_with: [magnifier_lib, anim_lib, output_lib, cursor_lib, session_lock_lib, layer_lib, shell_lib, ssd_lib, effect_lib, workspace_lib, capture_lib, util_lib, trace_lib, dnd_lib])
test('magnifier', test_magnifier, suite: ['unit', 'quick'])

# 动画公共层：缓动曲线、补间状态机（含中途反转不跳变）与 [animation] 默认值。
# anim 是纯数据叶子层，只需再链 config_lib 读默认值。
test_animation = executable('test_animation', 'test_animation.c',
  dependencies: [scene_deps, wayland_server, xkbcommon],
  include_directories: woodland_inc,
  link_with: [anim_lib, config_lib, util_lib, trace_lib, output_lib, cursor_lib, shell_lib, seat_lib, session_lock_lib, ime_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, ipc_lib, protocol_lib, magnifier_lib])
test('animation', test_animation, suite: ['unit', 'quick'])

# xdg_toplevel_icon_manager_v1：优先/回退策略、像素格式转换、缩放、缓存隔离与真实客户端协议闭环
test_toplevel_icon_srcs = ['test_toplevel_icon.c']
test_toplevel_icon_deps = [scene_deps, wayland_server, cairo, xkbcommon]
test_toplevel_icon_c_args = []
if wayland_client_dep.found() and wayland_scanner.found() and wp_datadir != ''
  ti_xml = wp_datadir / 'staging' / 'xdg-toplevel-icon' / 'xdg-toplevel-icon-v1.xml'
  ti_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
  if fs.exists(ti_xml) and fs.exists(ti_xdg_xml)
    test_toplevel_icon_srcs += custom_target('test-toplevel-icon-client-header',
      input: ti_xml,
      output: 'xdg-toplevel-icon-v1-client-protocol.h',
      command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
    test_toplevel_icon_srcs += custom_target('test-toplevel-icon-client-code',
      input: ti_xml,
      output: 'xdg-toplevel-icon-v1-protocol.c',
      command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
    test_toplevel_icon_srcs += custom_target('test-toplevel-icon-xdg-shell-client-header',
      input: ti_xdg_xml,
      output: 'test-toplevel-icon-xdg-shell-client-protocol.h',
      command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
    test_toplevel_icon_srcs += custom_target('test-toplevel-icon-xdg-shell-client-code',
      input: ti_xdg_xml,
      output: 'test-toplevel-icon-xdg-shell-protocol.c',
      command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
    test_toplevel_icon_deps += [wayland_client_dep]
    test_toplevel_icon_c_args += ['-DTEST_HAS_TOPLEVEL_ICON_CLIENT']
  endif
endif
test_toplevel_icon = executable('test_toplevel_icon', test_toplevel_icon_srcs,
  c_args: test_toplevel_icon_c_args,
  dependencies: test_toplevel_icon_deps,
  include_directories: woodland_inc,
  link_with: [protocol_lib, shell_lib, layer_lib, output_lib, cursor_lib, seat_lib, ime_lib,
              ssd_lib, effect_lib, workspace_lib, session_lock_lib, capture_lib, util_lib,
              config_lib, trace_lib, dnd_lib] + xwayland_libs)
test('toplevel_icon', test_toplevel_icon, suite: ['unit', 'quick'])

# zxdg_exporter_v2 / zxdg_importer_v2：跨客户端 transient 父子映射、工作区跟随、Z 序与销毁解绑
test_xdg_foreign_srcs = ['test_xdg_foreign.c']
test_xdg_foreign_deps = [scene_deps, wayland_server, xkbcommon]
test_xdg_foreign_c_args = []
if wayland_client_dep.found() and wayland_scanner.found() and wp_datadir != ''
  xf_xml = wp_datadir / 'unstable' / 'xdg-foreign' / 'xdg-foreign-unstable-v2.xml'
  xf_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
  if fs.exists(xf_xml) and fs.exists(xf_xdg_xml)
    test_xdg_foreign_srcs += custom_target('test-xdg-foreign-v2-client-header',
      input: xf_xml,
      output: 'test-xdg-foreign-v2-client-protocol.h',
      command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
    test_xdg_foreign_srcs += custom_target('test-xdg-foreign-v2-client-code',
      input: xf_xml,
      output: 'test-xdg-foreign-v2-protocol.c',
      command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
    test_xdg_foreign_srcs += custom_target('test-xdg-foreign-xdg-shell-client-header',
      input: xf_xdg_xml,
      output: 'test-xdg-foreign-xdg-shell-client-protocol.h',
      command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
    test_xdg_foreign_srcs += custom_target('test-xdg-foreign-xdg-shell-client-code',
      input: xf_xdg_xml,
      output: 'test-xdg-foreign-xdg-shell-protocol.c',
      command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
    test_xdg_foreign_deps += [wayland_client_dep]
    test_xdg_foreign_c_args += ['-DTEST_HAS_XDG_FOREIGN_CLIENT']
  endif
endif
test_xdg_foreign = executable('test_xdg_foreign', test_xdg_foreign_srcs,
  c_args: test_xdg_foreign_c_args,
  dependencies: test_xdg_foreign_deps,
  include_directories: woodland_inc,
  link_with: [protocol_lib, shell_lib, layer_lib, output_lib, cursor_lib, seat_lib, ime_lib,
              ssd_lib, effect_lib, workspace_lib, session_lock_lib, capture_lib, util_lib,
              config_lib, trace_lib, dnd_lib] + xwayland_libs)
test('xdg_foreign', test_xdg_foreign, suite: ['unit', 'quick'])

# 纯 libc TOML 解析器护栏与语料回放测试（与 shortcutd_core_lib 同源，不链 -lm）
test_toml = executable('test_toml', ['test_toml.c', '../../src/config/toml.c'],
  include_directories: include_directories('../../src/config'))
test('toml', test_toml,
  args: [meson.project_source_root() / 'tests' / 'corpus' / 'toml'],
  suite: ['unit', 'quick'])
