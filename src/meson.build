subdir('util')
# rules 是零依赖的纯计算层（匹配 + 合并），要排在所有消费它的模块之前；
# 它不链任何东西，所以放多早都不会成环。
subdir('rules')
# output_config 的纯数据层（解析/合并/格式校验，零依赖），output 消费它
subdir('output_config')
# geometry 同样是零依赖纯计算层（摆位/约束/贴边），shell 消费它
subdir('geometry')
# layout_calc 是布局纯算术叶子层（行切分/master 两区/scrolling 列定位），shell 消费它
subdir('layout_calc')
# toplevel_diff 是 foreign-toplevel 纯计算叶子层（state 编码/属性差量），protocol 消费它
subdir('toplevel_diff')
# ui 只依赖 cairo/wlroots，给 menu / switcher / multitask 等自绘浮层共用
subdir('ui')
# trace 只依赖 util，要排在所有会写轨迹的模块之前
subdir('trace')
# anim 是纯数据/纯函数叶子层(缓动 + 时钟 + 补间),magnifier 复用它的缓动,
# 所以排在 trace 之后、magnifier 之前。
subdir('anim')
subdir('magnifier')
subdir('output')
subdir('cursor')
# dnd 排在 seat / shell 之前：那两个都要反着调它（seat 起监听器，
# shell 的光标层拿 active 做守卫），而它只依赖 scene 与 trace。
subdir('dnd')
subdir('capture')
# ssd / effect 排在 shell 之前：窗口菜单的圆角直接问
# woodland_effect_frame_corners()，不再自己读一遍配置（两套算法必然分叉）。
# effect 只依赖 ssd（读标题栏可见性/矩形），两者都不依赖 shell，挪上来不成环。
subdir('ssd')
subdir('effect')
subdir('shell')
subdir('seat')
subdir('workspace')
subdir('layer')
# -Dxwayland=disabled 会同时关掉 wlroots 子项目的 xwayland 支持，
# 此时 shell 里的 X11 分支也一并编译掉，不能引用 xwayland 符号
xwayland_libs = []
if get_option('xwayland').allowed()
  subdir('xwayland')
  xwayland_libs = [woodland_xwayland_lib]
endif
subdir('ipc')
subdir('protocol')
subdir('config')
subdir('ime')
subdir('session_lock')
subdir('server')
subdir('wctl')
# 客户端侧：非 DDE 会话下由合成器自动启动（见 src/server/server.c）
subdir('shortcutd')

version_h = vcs_tag(
  input: 'version.h.in',
  output: 'version.h',
  command: ['git', 'describe', '--tags', '--always', '--dirty', '--long'],
  fallback: 'unknown',
)

woodland_bin = executable('woodland',
  ['main.c', version_h],
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server],
  install: true,
  install_rpath: get_option('prefix') / get_option('libdir'),
  link_with: [server_lib, config_lib, ime_lib, session_lock_lib, util_lib, trace_lib, output_lib, cursor_lib, dnd_lib, shell_lib, seat_lib, workspace_lib, layer_lib, ssd_lib, effect_lib, capture_lib, ipc_lib, protocol_lib] + xwayland_libs)
