# geometry 是纯计算叶子模块（同 rules_lib 的模式）：只吃 wlr_box，**零 link_with**。
# 单测直接链它即可，不需要起 display。不许链 shell / view / scene。
geometry_lib = static_library('woodland-geometry',
  ['geometry.c'],
  include_directories: woodland_inc,
  # 只取 wlroots/pixman 的头路径（wlr/util/box.h），不链任何 wlroots 库
  dependencies: [wlroots.partial_dependency(compile_args: true, includes: true)],
  link_with: [])
