session_lock_lib = static_library('woodland-session-lock',
  'session_lock.c',
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server],
  link_with: [dnd_lib, layer_lib])
