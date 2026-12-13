server_lib = static_library('woodland-server', 'server.c',
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server, systemd_deps],
  link_with: [magnifier_lib, anim_lib])
