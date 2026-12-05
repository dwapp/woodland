rsvg_deps = []
if rsvg_dep.found()
  rsvg_deps = [rsvg_dep]
endif

ssd_lib = static_library('ssd',
  'ssd.c',
  'text_buffer.c',
  'icon.c',
  include_directories: woodland_inc,
  # ui_lib：图标也要把 cairo surface 包成 wlr_buffer，用公共实现而不是第四份副本
  # （src/ui 在 src/meson.build 里排在 ssd 之前，不成环）。
  dependencies: [scene_deps, wayland_server, pangocairo, cairo] + rsvg_deps,
  link_with: [ui_lib])
