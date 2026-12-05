# 合成器自绘 UI 的公共件：cairo surface → wlr_buffer 包装、locale 判定。
# 只依赖 cairo/wlroots，不依赖 shell/ssd，任何画浮层的模块都可以链。
ui_lib = static_library('woodland-ui',
  'ui.c',
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server, cairo])
