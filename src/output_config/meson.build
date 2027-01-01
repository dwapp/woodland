# output_config_core 是纯数据叶子模块（同 rules_lib / geometry_lib）：
# 只做 outputs.json / output-uuids.json 的解析与合并，零 link_with。
# 文件 IO、wlr_output 标识、应用到输出留在 src/output/output_config.c。
output_config_core_lib = static_library('woodland-output-config-core',
  ['output_config_core.c'],
  include_directories: woodland_inc,
  dependencies: [wayland_server],
  link_with: [])
