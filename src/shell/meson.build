# selfcheck.c 放在 shell 里而不是单独一个库：它和 shell/focus/placement
# 互引用（状态改了才检查），拆出去只会让静态库出现循环依赖。
#
# ../layout/ 也编进来而不是单独一个库：布局写几何要调 placement 的
# woodland_view_apply_outer_geometry()（外框↔内容的换算只该有一份），
# 而 shell 在 map/unmap/输出变化时又要调布局的 arrange —— 双向引用，
# 拆成两个静态库会成环。workspace.c 对布局的引用由最终链接解析，
# 与 shell↔workspace 现有的关系一致。
shell_lib = static_library('woodland-shell',
  ['shell.c', 'view_state.c', 'toplevel_state.c', 'interactive.c', 'cursor.c',
   'action.c', 'focus.c', 'placement.c', 'selfcheck.c', 'snap_preview.c', 'window_menu.c',
   'multitask_view.c', 'view_card.c', 'window_switcher.c', 'show_desktop.c',
   'rule_apply.c', 'view_anim.c', 'view_fade.c',
   'xwayland_scale.c', 'touch.c',
   '../layout/layout.c', '../layout/layout_geometry.c', '../layout/layout_stacking.c',
   '../layout/layout_master.c', '../layout/layout_scrolling.c',
   '../layout/layout_monocle.c'],
  include_directories: woodland_inc,
  dependencies: [scene_deps, wayland_server, pangocairo, cairo],
  # effect_lib：窗口菜单的圆角直接问 woodland_effect_frame_corners()，避免出现
  # "菜单自己再读一遍配置"的第二套算法（effect 只依赖 ssd，不成环）。
  # rules_lib：规则求值/匹配是纯函数层，shell 只消费它的结果（政策快照）。
  link_with: [capture_lib, util_lib, trace_lib, dnd_lib, effect_lib, ui_lib, rules_lib, geometry_lib, layout_calc_lib, anim_lib])
