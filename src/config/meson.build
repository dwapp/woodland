config_lib = static_library('woodland-config', [
    'config.c',
    'toml.c',
    'apply.c',
    'appearance_persist.c',
    'rules_parse.c',
  ],
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server, xkbcommon],
  link_with: [magnifier_lib, anim_lib, rules_lib])
