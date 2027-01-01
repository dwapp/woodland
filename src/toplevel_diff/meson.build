# toplevel_diff 是纯计算叶子模块（同 layout_calc_lib / geometry_lib）：
# 只做 foreign-toplevel 的 state 编码与属性差量，零 link_with。
toplevel_diff_lib = static_library('woodland-toplevel-diff',
  ['toplevel_diff.c'],
  include_directories: woodland_inc,
  dependencies: [],
  link_with: [])
