output_lib = static_library('woodland-output', ['output.c', 'output_config.c'],
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server],
  link_with: [output_config_core_lib, trace_lib, util_lib, magnifier_lib, anim_lib])
