# 纯数据/纯函数层：缓动、单调时钟、补间。不依赖 shell / protocol。
anim_lib = static_library('woodland-anim', ['anim.c', 'ease.c'],
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server])
