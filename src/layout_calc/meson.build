# layout_calc 是纯计算叶子模块（同 rules_lib / geometry_lib）：
# 只做布局算术（加权行切分、master 两区切分、scrolling 列定位），零 link_with。
layout_calc_lib = static_library('woodland-layout-calc',
  ['layout_calc.c'],
  include_directories: woodland_inc,
  # 只取 wlroots/pixman 的头路径（wlr/util/box.h、edges.h），不链任何 wlroots 库
  dependencies: [wlroots.partial_dependency(compile_args: true, includes: true)],
  link_with: [])
