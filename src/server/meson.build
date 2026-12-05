cc = meson.get_compiler('c')
dl_dep = cc.find_library('dl', required: false)

server_lib = static_library('woodland-server', ['server.c', 'scene_guard.c'],
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server, systemd_deps, dl_dep],
  link_with: [magnifier_lib])
