# rules 是纯计算叶子模块：只吃 include/window_rules.h 的数据模型，
# **零 link_with**。谁链它都不会成环，单测也能直接构造输入。
#
# 反过来它不许链 shell / config / view / protocol：一旦链上，"规则引擎"
# 就变成了"必须拉起 server 才能测"的东西，而这个纯函数层正是设计与测试
# 的落点（同一套引擎将来要复用给 TOML 配置）。
rules_lib = static_library('woodland-rules',
  ['matcher.c', 'rules.c'],
  include_directories: woodland_inc,
  dependencies: [wayland_server],  # 仅为一个标准头路径；不链任何 wlroots 库
  link_with: [])
