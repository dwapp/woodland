# treeland 系协议的代码生成 + 协议族编组。
#
# XML 是本仓库内的只读副本（protocols/treeland/，MIT），不用系统安装的
# treeland-protocols：CI 里没有那个包，靠系统路径会让这些协议在 CI 上编不出来。
# 同步办法见 protocols/treeland/README.md。
wayland_scanner = find_program('wayland-scanner', native: true)
treeland_xml_dir = meson.project_source_root() / 'protocols' / 'treeland'

# ext-background-effect-v1 还是 staging，拿系统 wayland-protocols 里的那份。
# 1.41 起才有这个协议；机器上太老就直接 configure 失败，别留个"编出来没有
# 模糊能力位"的哑构建。
wayland_protos = dependency('wayland-protocols', version: '>=1.41')
wp_datadir = wayland_protos.get_variable('pkgdatadir')
bg_effect_xml = wp_datadir / 'staging' / 'ext-background-effect' / 'ext-background-effect-v1.xml'

proto_srcs = []
foreach p : [['treeland-decoration-unstable-v1', 'treeland-decoration'],
             ['treeland-wallpaper-shell-unstable-v1', 'treeland-wallpaper-shell'],
             ['treeland-wallpaper-manager-unstable-v1', 'treeland-wallpaper-manager'],
             ['treeland-compositor-action-unstable-v1', 'treeland-compositor-action'],
             ['treeland-appearance-unstable-v1', 'treeland-appearance'],
             ['treeland-appearance-manager-unstable-v1', 'treeland-appearance-manager'],
             ['treeland-shortcut-manager-unstable-v3', 'treeland-shortcut-manager'],
             ['treeland-foreign-toplevel-manager-unstable-v3', 'treeland-foreign-toplevel-manager'],
             ['treeland-xwindow-control-unstable-v1', 'treeland-xwindow-control'],
             ['treeland-remote-subsurface-unstable-v1', 'treeland-remote-subsurface'],
             ['treeland-dde-shell-unstable-v2', 'treeland-dde-shell'],
             ['treeland-wine-window-management-unstable-v1', 'treeland-wine-window-management'],
             ['treeland-wine-window-state-unstable-v1', 'treeland-wine-window-state'],
             ['treeland-output-uuid-unstable-v1', 'treeland-output-uuid'],
             ['treeland-output-uuid-head-unstable-v1', 'treeland-output-uuid-head']]
  proto_xml = treeland_xml_dir / (p[0] + '.xml')
  # 服务端只需要 header + 接口表：server-header 给实现用的函数声明，
  # private-code 给 wl_interface 定义（客户端桩代码一概不生成）
  proto_srcs += custom_target(p[1] + '-server-header',
    input: proto_xml, output: p[0] + '-protocol.h',
    command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
  proto_srcs += custom_target(p[1] + '-server-code',
    input: proto_xml, output: p[0] + '-protocol.c',
    command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach

# 同一套生成规则套在系统 XML 上（前缀不同，避免和 treeland 那份撞名）
proto_srcs += custom_target('background-effect-server-header',
  input: bg_effect_xml, output: 'ext-background-effect-v1-protocol.h',
  command: [wayland_scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
proto_srcs += custom_target('background-effect-server-code',
  input: bg_effect_xml, output: 'ext-background-effect-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

xdg_shell_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
proto_srcs += custom_target('xdg-shell-server-code',
  input: xdg_shell_xml, output: 'xdg-shell-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

# treeland-output-uuid-head 的 get_uuid 以 zwlr_output_head_v1 为参数，
# 生成的接口表引用 zwlr_output_head_v1_interface；wlroots 不导出该符号，
# 必须自己生成一份 private-code 才能链接。XML 用仓库内副本（理由与同步
# 办法见 protocols/wlr/README.md），只需要接口表，不生成服务端头文件。
wlr_output_mgmt_xml = meson.project_source_root() / 'protocols' / 'wlr' / 'wlr-output-management-unstable-v1.xml'
proto_srcs += custom_target('wlr-output-management-server-code',
  input: wlr_output_mgmt_xml, output: 'wlr-output-management-unstable-v1-protocol.c',
  command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])

protocol_lib = static_library('woodland-protocol',
  'protocol.c',
  'idle.c',
  'output.c',
  'input.c',
  'window.c',
  'drm_lease.c',
  'decoration.c',
  'background_effect.c',
  'wallpaper.c',
  'wallpaper_config.c',
  'compositor_action.c',
  'appearance.c',
  'shortcut.c',
  'foreign_toplevel.c',
  'dock_preview.c',
  'tearing.c',
  'security_context.c',
  'xwindow_control.c',
  'remote_subsurface.c',
  'dde_shell.c',
  'wine_window_management.c',
  'wine_window_state.c',
  'output_uuid.c',
  proto_srcs,
  # '.'：生成的头文件落在 build/src/protocol/，就近取
  include_directories: [woodland_inc, include_directories('.')],
  dependencies: [scene_deps, wayland_server, wayland_protos, pangocairo, cairo],
  link_with: [toplevel_diff_lib, trace_lib, effect_lib])
