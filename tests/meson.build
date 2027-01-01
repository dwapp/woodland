if get_option('test').enabled()
  add_test_setup('default',
    env: {'XDG_CONFIG_HOME': meson.current_build_dir() / 'isolated-config'},
    is_default: true)

  fs = import('fs')
  wayland_client_dep = dependency('wayland-client', required: false)
  # wl_fixed_from_double() 是 wayland-util.h 里的 inline 函数，内部调 round()；
  # 只链 wayland-client 的探针在 --no-undefined 的工具链上会缺 libm 符号。
  math_dep = meson.get_compiler('c').find_library('m', required: false)
  wp_dep = dependency('wayland-protocols', required: false)
  wayland_scanner = find_program('wayland-scanner', required: false)
  wp_datadir = ''
  if wp_dep.found()
    wp_datadir = wp_dep.get_variable(pkgconfig: 'pkgdatadir', internal: 'pkgdatadir')
  endif
  subdir('unit')

  # 分层检查脚本的自测：用一棵最小夹具树钉住「该红的必须红、该绿的必须绿」。
  # 规则本身退化时 CI 依旧是绿的，所以这条得跟着脚本一起进 CI（脚本一改就回归）。
  test('layering-fixtures',
       find_program('sh'),
       args: [meson.current_source_dir() / 'layering' / 'run_layering_fixtures.sh'],
       suite: ['unit', 'quick'])

  # wltop：仓库自带的 toplevel 列举客户端，取代外部 lswt（capture/xwayland
  # 冒烟要用它读 ext-foreign-toplevel-list-v1，拿到 app_id 与 identifier）。
  # 过去这两个用例因本机没装 lswt 而 SKIP；自带客户端后不再依赖发行版打包。
  ext_ftl_xml = wp_datadir / 'staging' / 'ext-foreign-toplevel-list' / 'ext-foreign-toplevel-list-v1.xml'
  wltop_bin = disabler()
  wltop_arg = []
  wltop_path = ''
  if wayland_client_dep.found() and wp_dep.found() and wayland_scanner.found() and fs.exists(ext_ftl_xml)
    wltop_bin = executable('wltop',
      [
        'smoke/wltop.c',
        custom_target('wltop-ext-ftl-client-header',
          input: ext_ftl_xml,
          output: 'ext-foreign-toplevel-list-v1-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('wltop-ext-ftl-client-code',
          input: ext_ftl_xml,
          output: 'ext-foreign-toplevel-list-v1-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      ],
      dependencies: [wayland_client_dep])
    wltop_arg = [wltop_bin.full_path()]
    wltop_path = wltop_bin.full_path()
  endif

  # Xwayland 冒烟用的小客户端：建一个 override-redirect 窗口
  xcb_dep = dependency('xcb', required: false)
  xoverride_bin = disabler()
  if xcb_dep.found()
    xoverride_bin = executable('xoverride', 'smoke/xoverride.c',
                               dependencies: [xcb_dep])
  endif

  # 三个冒烟测试都要起一个真实的合成器进程；并发跑时本环境（pixman + 受限
  # /dev/shm）会以 SIGBUS 随机挂掉（未改动的 main 上同样复现），因此串行。
  test('smoke-headless',
       find_program('sh'),
       args: [meson.current_source_dir() / 'smoke' / 'run_headless.sh',
              woodland_bin.full_path()],
       suite: ['smoke', 'quick'],
       is_parallel: false)
  test('smoke-protocol',
       find_program('sh'),
       args: [meson.current_source_dir() / 'smoke' / 'run_protocol_smoke.sh',
              woodland_bin.full_path()],
       suite: ['smoke'],
       is_parallel: false)

  # 拖拽：start_drag 必须被回应。拒绝路径可以 headless 驱动（serial 无效），
  # 真正的按下→拖→投放不行——serial 必须来自真实的 pointer button press。
  if wayland_client_dep.found()
    dnd_probe = executable('dnd_probe', 'smoke/dnd_probe.c',
                           dependencies: [wayland_client_dep])
    test('smoke-dnd',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_dnd_smoke.sh',
                woodland_bin.full_path(),
                dnd_probe.full_path(),
                wctl_bin.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 60)
  endif
  # 调试接口（wctl）：只断言状态，不数像素
  # 依赖 simple_ssd 客户端（显式请求 SERVER_SIDE SSD）

  capture_client_args = []

  # output-management：test 不许有副作用、apply 必须生效、多 head 必须可见。
  # 依赖 wlr-randr（没有则脚本自己 skip）。
  test('smoke-output-mgmt',
       find_program('sh'),
       args: [meson.current_source_dir() / 'smoke' / 'run_output_mgmt_smoke.sh',
              woodland_bin.full_path(),
              wctl_bin.full_path()],
       suite: ['smoke'],
       is_parallel: false,
       timeout: 60)

  # idle-inhibit 的聚合回归（"最后一个抑制器销毁后 idle 必须恢复"）。
  # 需要 wayland-client 与 wayland-protocols 里的两份 xml：缺任何一样就
  # 不构建探针、不注册测试，免得把构建搞挂。
  if wayland_client_dep.found() and wp_dep.found() and wayland_scanner.found()
    idle_inhibit_xml = wp_datadir / 'unstable' / 'idle-inhibit' / 'idle-inhibit-unstable-v1.xml'
    idle_notify_xml = wp_datadir / 'staging' / 'ext-idle-notify' / 'ext-idle-notify-v1.xml'

    idle_probe_srcs = ['smoke/idle_probe.c']
    foreach p : [[idle_inhibit_xml, 'idle-inhibit-unstable-v1'],
                 [idle_notify_xml, 'ext-idle-notify-v1']]
      idle_probe_srcs += custom_target(p[1] + '-client-header',
        input: p[0], output: p[1] + '-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
      idle_probe_srcs += custom_target(p[1] + '-client-code',
        input: p[0], output: p[1] + '-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
    endforeach

    idle_probe = executable('idle_probe', idle_probe_srcs,
                            dependencies: [wayland_client_dep])
    test('smoke-idle-inhibit',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_idle_smoke.sh',
                woodland_bin.full_path(),
                idle_probe.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 60)
  endif

  # treeland 壁纸协议（manager / notifier / shell）。XML 用的是仓库内副本
  # （protocols/treeland/），所以不像上面几项那样依赖系统里装了对应的包。
  # 另外要 ext-workspace 的客户端头：切工作区没法用键盘（headless 没设备），
  # 只能走这一个协议；它来自 wayland-protocols，缺了就不注册这个测试。
  wp_shell_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-wallpaper-shell-unstable-v1.xml'
  wp_manager_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-wallpaper-manager-unstable-v1.xml'
  ext_workspace_xml = wp_datadir / 'staging' / 'ext-workspace' / 'ext-workspace-v1.xml'

  if wayland_client_dep.found() and wayland_scanner.found() and fs.exists(ext_workspace_xml)
    wp_probe_srcs = ['smoke/wallpaper_probe.c']
    foreach p : [[wp_shell_xml, 'treeland-wallpaper-shell-unstable-v1'],
                 [wp_manager_xml, 'treeland-wallpaper-manager-unstable-v1'],
                 [ext_workspace_xml, 'ext-workspace-v1']]
      wp_probe_srcs += custom_target(p[1] + '-client-header',
        input: p[0], output: p[1] + '-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
      wp_probe_srcs += custom_target(p[1] + '-client-code',
        input: p[0], output: p[1] + '-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
    endforeach

    wallpaper_probe = executable('wallpaper_probe', wp_probe_srcs,
                                 dependencies: [wayland_client_dep])
    test('smoke-wallpaper',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_wallpaper_smoke.sh',
                woodland_bin.full_path(),
                wallpaper_probe.full_path(),
                wctl_bin.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 60)
  endif

  # treeland-compositor-action：bind / trigger / destroy + 工作区动作接线。
  # 探针只需要仓库内 XML 和 wayland-client，不依赖系统 wayland-protocols；
  # 缺依赖就不构建探针、不注册测试，免得把构建搞挂。
  action_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-compositor-action-unstable-v1.xml'
  if wayland_client_dep.found() and wayland_scanner.found() and fs.exists(action_xml)
    action_probe_srcs = [
      'smoke/action_probe.c',
      custom_target('treeland-compositor-action-client-header',
        input: action_xml,
        output: 'treeland-compositor-action-unstable-v1-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('treeland-compositor-action-client-code',
        input: action_xml,
        output: 'treeland-compositor-action-unstable-v1-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
    ]

    action_probe = executable('action_probe', action_probe_srcs,
                               dependencies: [wayland_client_dep])
    test('smoke-compositor-action',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_action_smoke.sh',
                woodland_bin.full_path(),
                action_probe.full_path(),
                wctl_bin.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 90)
  endif

  # treeland-shortcut-manager-v3：acquire 独占、bind_failure、upsert、手势
  # 只登记、capture 的失败与取消。探针要一个真正 map 的 toplevel 来拿键盘
  # 焦点，所以除仓库内 XML 外还要系统 wayland-protocols 的 xdg-shell；
  # 缺依赖就不注册，免得把构建搞挂。
  shortcut_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-shortcut-manager-unstable-v3.xml'
  shortcut_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
  if wayland_client_dep.found() and wp_dep.found() and wayland_scanner.found() and fs.exists(shortcut_xml) and fs.exists(shortcut_xdg_xml)
    shortcut_probe_srcs = [
      'smoke/shortcut_probe.c',
      custom_target('shortcut-manager-client-header',
        input: shortcut_xml,
        output: 'treeland-shortcut-manager-unstable-v3-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('shortcut-manager-client-code',
        input: shortcut_xml,
        output: 'treeland-shortcut-manager-unstable-v3-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      # 前缀与 deco_probe 的 xdg-shell 目标错开：同一个 build 目录里
      # custom_target 的输出名不能重复。
      custom_target('shortcut-xdg-shell-client-header',
        input: shortcut_xdg_xml,
        output: 'shortcut-xdg-shell-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('shortcut-xdg-shell-client-code',
        input: shortcut_xdg_xml,
        output: 'shortcut-xdg-shell-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
    ]

    shortcut_probe = executable('shortcut_probe', shortcut_probe_srcs,
                                dependencies: [wayland_client_dep])
    test('smoke-shortcut',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_shortcut_smoke.sh',
                woodland_bin.full_path(),
                shortcut_probe.full_path(),
                wctl_bin.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 120)
  endif

  # woodland-shortcutd：非 DDE 会话里由合成器自动拉起、绑定条数与配置一致、
  # 第二个实例撞 occupied、DDE 会话里不启动。不需要额外的探针——被测的就是
  # 真实的 woodland-shortcutd 二进制，通过 wctl 看合成器侧的状态。
  test('smoke-shortcutd',
       find_program('sh'),
       args: [meson.current_source_dir() / 'smoke' / 'run_shortcutd_smoke.sh',
              woodland_bin.full_path(),
              shortcutd_bin.full_path(),
              wctl_bin.full_path()],
       suite: ['smoke'],
       is_parallel: false,
       timeout: 120)

  # treeland-foreign-toplevel-manager-v3：窗口列表、handle 请求回灌、dock
  # preview 的校验路径。探针要建一个真 xdg 窗口（窗口列表里得有窗口），
  # 所以除仓库内 XML 外还要系统 wayland-protocols 的 xdg-shell；缺依赖就
  # 不注册，免得把构建搞挂。
  ftl_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-foreign-toplevel-manager-unstable-v3.xml'
  ftl_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
  if wayland_client_dep.found() and wp_dep.found() and wayland_scanner.found() and fs.exists(ftl_xml) and fs.exists(ftl_xdg_xml)
    ftl_probe_srcs = [
      'smoke/ftl_probe.c',
      custom_target('ftl-manager-client-header',
        input: ftl_xml,
        output: 'treeland-foreign-toplevel-manager-unstable-v3-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('ftl-manager-client-code',
        input: ftl_xml,
        output: 'treeland-foreign-toplevel-manager-unstable-v3-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      # 前缀与 deco_probe 的 xdg-shell 目标错开：同一个 build 目录里
      # custom_target 的输出名不能重复。
      custom_target('ftl-xdg-shell-client-header',
        input: ftl_xdg_xml,
        output: 'ftl-xdg-shell-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('ftl-xdg-shell-client-code',
        input: ftl_xdg_xml,
        output: 'ftl-xdg-shell-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
    ]

    ftl_probe = executable('ftl_probe', ftl_probe_srcs,
                           dependencies: [wayland_client_dep])
    test('smoke-foreign-toplevel',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_ftl_smoke.sh',
                woodland_bin.full_path(),
                ftl_probe.full_path(),
                wctl_bin.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 150)
  endif
  # wp-security-context-v1：沙箱注册、特权过滤与上下文属性注入冒烟。
  sec_ctx_xml = wp_datadir / 'staging' / 'security-context' / 'security-context-v1.xml'
  sec_ctx_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
  if wayland_client_dep.found() and wp_dep.found() and wayland_scanner.found() and fs.exists(sec_ctx_xml) and fs.exists(sec_ctx_xdg_xml)
    sec_ctx_probe_srcs = [
      'smoke/sec_ctx_probe.c',
      custom_target('sec-ctx-probe-header',
        input: sec_ctx_xml,
        output: 'sec-ctx-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('sec-ctx-probe-code',
        input: sec_ctx_xml,
        output: 'sec-ctx-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      custom_target('sec-ctx-xdg-shell-client-header',
        input: sec_ctx_xdg_xml,
        output: 'sec-ctx-xdg-shell-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('sec-ctx-xdg-shell-client-code',
        input: sec_ctx_xdg_xml,
        output: 'sec-ctx-xdg-shell-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
    ]

    sec_ctx_probe = executable('sec_ctx_probe', sec_ctx_probe_srcs,
                               dependencies: [wayland_client_dep])
    test('smoke-security-context',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_sec_ctx_smoke.sh',
                woodland_bin.full_path(),
                sec_ctx_probe.full_path(),
                wctl_bin.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 60)
  endif

  # treeland-xwindow-control-v1：bind / destroy / 每条请求的 wl_callback.done、
  # 失败路径如实记账，以及（有 Xwayland + xoverride 时）按 wid 真摆位。
  # 探针要建一个 mapped 的 xdg toplevel 当 anchor，所以除仓库内 XML 外还要
  # 系统 wayland-protocols 的 xdg-shell；custom_target 输出名加前缀避免和
  # deco/ftl/shortcut 探针的 xdg-shell 目标撞名。
  xwindow_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-xwindow-control-unstable-v1.xml'
  xwindow_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
  if wayland_client_dep.found() and wp_dep.found() and wayland_scanner.found() and fs.exists(xwindow_xml) and fs.exists(xwindow_xdg_xml)
    xwindow_probe_srcs = [
      'smoke/xwindow_probe.c',
      custom_target('xwindow-control-client-header',
        input: xwindow_xml,
        output: 'treeland-xwindow-control-unstable-v1-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('xwindow-control-client-code',
        input: xwindow_xml,
        output: 'treeland-xwindow-control-unstable-v1-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      custom_target('xwindow-xdg-shell-client-header',
        input: xwindow_xdg_xml,
        output: 'xwindow-xdg-shell-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('xwindow-xdg-shell-client-code',
        input: xwindow_xdg_xml,
        output: 'xwindow-xdg-shell-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
    ]
    xwindow_probe = executable('xwindow_probe', xwindow_probe_srcs,
                               dependencies: [wayland_client_dep, math_dep])
    # xcb 没装时 xoverride_bin 是 disabler，脚本会跳过真 X11 摆位那一段
    xwindow_xoverride = ''
    if not is_disabler(xoverride_bin)
      xwindow_xoverride = xoverride_bin.full_path()
    endif
    test('smoke-xwindow-control',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_xwindow_smoke.sh',
                woodland_bin.full_path(),
                xwindow_probe.full_path(),
                wctl_bin.full_path(),
                xwindow_xoverride],
         suite: ['smoke', 'xwayland'],
         is_parallel: false,
         timeout: 120)
  endif

  # treeland-dde-shell-unstable-v2
  # smoke-tag 需要 dde_shell_probe 提供 always_on_top 基线窗口；缺依赖时保持 disabler，
  # 对应的测试直接不注册，而不是让 configure 失败。
  dde_shell_probe_bin = disabler()
  dde_shell_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-dde-shell-unstable-v2.xml'
  if wayland_client_dep.found() and wayland_scanner.found() and fs.exists(dde_shell_xml) and wp_datadir != ''
    dde_shell_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
    if fs.exists(dde_shell_xdg_xml)
      dde_shell_probe_srcs = [
        'smoke/dde_shell_probe.c',
        custom_target('dde-shell-client-header',
          input: dde_shell_xml,
          output: 'treeland-dde-shell-unstable-v2-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('dde-shell-client-code',
          input: dde_shell_xml,
          output: 'treeland-dde-shell-unstable-v2-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
        custom_target('dde-shell-xdg-shell-client-header',
          input: dde_shell_xdg_xml,
          output: 'dde-shell-xdg-shell-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('dde-shell-xdg-shell-client-code',
          input: dde_shell_xdg_xml,
          output: 'dde-shell-xdg-shell-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      ]
      dde_shell_probe = executable('dde_shell_probe', dde_shell_probe_srcs,
                                   dependencies: [wayland_client_dep])
      dde_shell_probe_bin = dde_shell_probe
      test('smoke-dde-shell',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_dde_shell_smoke.sh',
                  woodland_bin.full_path(),
                  dde_shell_probe.full_path(),
                  wctl_bin.full_path()],
           suite: ['smoke'],
           is_parallel: false,
           timeout: 90)
    endif
  endif

  # treeland-wine-window-management-unstable-v1 & treeland-wine-window-state-unstable-v1
  wine_wm_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-wine-window-management-unstable-v1.xml'
  wine_ws_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-wine-window-state-unstable-v1.xml'
  if wayland_client_dep.found() and wayland_scanner.found() and fs.exists(wine_wm_xml) and fs.exists(wine_ws_xml) and wp_datadir != ''
    wine_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
    if fs.exists(wine_xdg_xml)
      wine_probe_srcs = [
        'smoke/wine_probe.c',
        custom_target('wine-wm-client-header',
          input: wine_wm_xml,
          output: 'treeland-wine-window-management-unstable-v1-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('wine-wm-client-code',
          input: wine_wm_xml,
          output: 'treeland-wine-window-management-unstable-v1-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
        custom_target('wine-ws-client-header',
          input: wine_ws_xml,
          output: 'treeland-wine-window-state-unstable-v1-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('wine-ws-client-code',
          input: wine_ws_xml,
          output: 'treeland-wine-window-state-unstable-v1-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
        custom_target('wine-xdg-shell-client-header',
          input: wine_xdg_xml,
          output: 'wine-xdg-shell-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('wine-xdg-shell-client-code',
          input: wine_xdg_xml,
          output: 'wine-xdg-shell-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      ]
      wine_probe = executable('wine_probe', wine_probe_srcs,
                              dependencies: [wayland_client_dep])
      test('smoke-wine',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_wine_smoke.sh',
                  woodland_bin.full_path(),
                  wine_probe.full_path(),
                  wctl_bin.full_path()],
           suite: ['smoke'],
           is_parallel: false,
           timeout: 90)
    endif
  endif


  # output-management 的事件顺序回归（apply 的 succeeded 必须先于新一轮
  # configuration + done）。协议 xml 属于 wlr-protocols（不在
  # wayland-protocols 里），只认系统安装位置：wrap 内的 wlroots 属于嵌套
  # 子项目，meson 不许跨子项目取文件。找不到就不注册这个测试。
  fs = import('fs')
  om_xml = '/usr/share/wlr-protocols/unstable/wlr-output-management-unstable-v1.xml'
  if fs.exists(om_xml) and wayland_client_dep.found() and wayland_scanner.found()
    om_probe_srcs = ['smoke/output_mgmt_probe.c',
      custom_target('wlr-output-management-client-header',
        input: om_xml, output: 'wlr-output-management-unstable-v1-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('wlr-output-management-client-code',
        input: om_xml, output: 'wlr-output-management-unstable-v1-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
    ]
    om_probe = executable('output_mgmt_probe', om_probe_srcs,
                          dependencies: [wayland_client_dep, math_dep])
    test('smoke-output-mgmt-order',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_output_mgmt_order_smoke.sh',
                woodland_bin.full_path(),
                om_probe.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 60)
  endif

  # treeland-output-uuid(+head)：双入口 uuid 一致性与重启持久化。
  # wlr-output-management 的 xml 同上只认系统 wlr-protocols；uuid 两份
  # xml 是仓库内副本。缺任一就不注册。
  uuid_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-output-uuid-unstable-v1.xml'
  uuid_head_xml = meson.project_source_root() / 'protocols' / 'treeland' / 'treeland-output-uuid-head-unstable-v1.xml'
  if fs.exists(om_xml) and fs.exists(uuid_xml) and fs.exists(uuid_head_xml) and wayland_client_dep.found() and wayland_scanner.found()
    uuid_probe_srcs = ['smoke/output_uuid_probe.c',
      custom_target('output-uuid-client-header',
        input: uuid_xml, output: 'treeland-output-uuid-unstable-v1-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('output-uuid-client-code',
        input: uuid_xml, output: 'treeland-output-uuid-unstable-v1-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      custom_target('output-uuid-head-client-header',
        input: uuid_head_xml, output: 'treeland-output-uuid-head-unstable-v1-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('output-uuid-head-client-code',
        input: uuid_head_xml, output: 'treeland-output-uuid-head-unstable-v1-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      # 前缀与 output_mgmt_probe 的 wlr-output-management 目标错开：
      # 同一个 build 目录里 custom_target 的输出名不能重复。
      custom_target('uuid-wlr-output-management-client-header',
        input: om_xml, output: 'uuid-wlr-output-management-client-protocol.h',
        command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
      custom_target('uuid-wlr-output-management-client-code',
        input: om_xml, output: 'uuid-wlr-output-management-unstable-v1-protocol.c',
        command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
    ]
    uuid_probe = executable('output_uuid_probe', uuid_probe_srcs,
                            dependencies: [wayland_client_dep])
    test('smoke-output-uuid',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_output_uuid_smoke.sh',
                woodland_bin.full_path(),
                uuid_probe.full_path(),
                wctl_bin.full_path()],
         suite: ['smoke'],
         is_parallel: false,
         timeout: 90)
  endif

  if not is_disabler(xoverride_bin) and get_option('xwayland').allowed()
    test('smoke-xwayland',
         find_program('sh'),
         args: [meson.current_source_dir() / 'smoke' / 'run_xwayland_smoke.sh',
                woodland_bin.full_path(),
                xoverride_bin.full_path(),
                # 标题栏底色的期望值由合成器自报（ssd.palette），脚本不再抄常量
                wctl_bin.full_path()] + wltop_arg,
         suite: ['smoke', 'xwayland'],
         is_parallel: false,
         timeout: 90)
  endif

  # treeland-decoration：客户端探针 + wctl 断言（边距/覆盖值/协议错误）。
  # 需要 wayland-client、wayland-protocols 里的 xdg-shell / xdg-decoration，
  # 以及仓库自带的 treeland XML；缺任何一样就不注册，免得把构建搞挂。
  if wayland_client_dep.found() and wp_dep.found() and wayland_scanner.found()
    deco_probe_srcs = ['smoke/deco_probe.c']
    deco_xmls = [
      [wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml', 'xdg-shell'],
      [wp_datadir / 'unstable' / 'xdg-decoration' / 'xdg-decoration-unstable-v1.xml',
       'xdg-decoration-unstable-v1'],
      [meson.project_source_root() / 'protocols' / 'treeland' /
       'treeland-decoration-unstable-v1.xml', 'treeland-decoration-unstable-v1'],
      [wp_datadir / 'staging' / 'ext-background-effect' / 'ext-background-effect-v1.xml',
       'ext-background-effect-v1'],
      # layer surface 也能用 ext-background-effect（面板/Dock），探针 --layer 走这条。
      # 用仓库里的副本：Meson 不让 tests/ 引用嵌套子项目里的文件。
      [meson.project_source_root() / 'protocols' / 'tests' /
       'wlr-layer-shell-unstable-v1.xml', 'wlr-layer-shell-unstable-v1'],
    ]
    deco_xml_ok = true
    foreach p : deco_xmls
      if not fs.exists(p[0])
        deco_xml_ok = false
      endif
    endforeach
    if deco_xml_ok
      foreach p : deco_xmls
        deco_probe_srcs += custom_target(p[1] + '-client-header',
          input: p[0], output: p[1] + '-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
        deco_probe_srcs += custom_target(p[1] + '-client-code',
          input: p[0], output: p[1] + '-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
      endforeach
      deco_probe = executable('deco_probe', deco_probe_srcs,
                              dependencies: [wayland_client_dep])

      simple_ssd_srcs = [
        'smoke/simple_ssd.c',
        custom_target('simple-ssd-xdg-shell-header',
          input: wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml',
          output: 'simple-ssd-xdg-shell-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('simple-ssd-xdg-shell-code',
          input: wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml',
          output: 'simple-ssd-xdg-shell-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
        custom_target('simple-ssd-deco-header',
          input: wp_datadir / 'unstable' / 'xdg-decoration' / 'xdg-decoration-unstable-v1.xml',
          output: 'simple-ssd-xdg-decoration-unstable-v1-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('simple-ssd-deco-code',
          input: wp_datadir / 'unstable' / 'xdg-decoration' / 'xdg-decoration-unstable-v1.xml',
          output: 'simple-ssd-xdg-decoration-unstable-v1-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
      ]
      simple_ssd_bin = executable('simple_ssd', simple_ssd_srcs,
                                  dependencies: [wayland_client_dep])
      capture_client_args = [simple_ssd_bin.full_path()]

      test('smoke-decoration',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_deco_smoke.sh',
                  woodland_bin.full_path(),
                  deco_probe.full_path(),
                  wctl_bin.full_path()],
           suite: ['smoke', 'needs-gpu'],
           is_parallel: false,
           timeout: 90)
      # ext-background-effect：blur region 的双缓冲/裁剪/撤除。同一个探针，
      # 调试接口（wctl）：只断言状态，不数像素
      # 使用 simple_ssd 客户端验证 SSD 状态
      test('smoke-ipc',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_ipc_smoke.sh',
                  woodland_bin.full_path(),
                  wctl_bin.full_path(),
                  simple_ssd_bin.full_path()],
           suite: ['smoke', 'quick'],
           is_parallel: false,
           timeout: 60)

      # --debug-ctl 写命令：默认拒绝 + 开启后 move/maximize/focus/workspace/指针
      test('smoke-debug-ctl',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_debug_ctl_smoke.sh',
                  woodland_bin.full_path(),
                  wctl_bin.full_path(),
                  simple_ssd_bin.full_path()],
           suite: ['smoke', 'quick'],
           is_parallel: false,
           timeout: 90)

      # GPU reset 恢复骨架：wctl gpu_reset 模拟 lost（连发两次验合并），
      # headless 软件渲染下断言 recoveries 计数与合成器存活；带
      # wltop/simple_ssd 时再验窗口捕获源跨恢复复用（恢复前后各抓一次）
      test('smoke-gpu-reset',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_gpu_reset_smoke.sh',
                  woodland_bin.full_path(),
                  wctl_bin.full_path(),
                  wltop_path] + capture_client_args,
           suite: ['smoke', 'quick'],
           is_parallel: false,
           timeout: 60)

      # xdg-toplevel-tag：tag 特判的整条链（专用场景树归属、z 序、焦点回落）。
      # 探针在 map **之后**设/清 tag——这正是"tag 晚于 first_map 到达"的路径，
      # 也是规则重求值与 set_tag 收敛逻辑唯一能被真实客户端走到的入口。
      # 缺依赖（协议 XML、dde_shell_probe）时 tag_probe 编不出来：测试仍然注册，
      # 路径传空串，脚本识别后 exit 77，meson 显示为 SKIP。直接不注册的话，
      # 结果看起来全绿，覆盖悄悄少了一块。
      tag_probe_path = ''
      tag_xml = wp_datadir / 'staging' / 'xdg-toplevel-tag' / 'xdg-toplevel-tag-v1.xml'
      if fs.exists(tag_xml)
        tag_probe_srcs = [
          'smoke/tag_probe.c',
          custom_target('tag-probe-xdg-shell-header',
            input: wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml',
            output: 'tag-probe-xdg-shell-client-protocol.h',
            command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
          custom_target('tag-probe-xdg-shell-code',
            input: wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml',
            output: 'tag-probe-xdg-shell-protocol.c',
            command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
          custom_target('tag-probe-tag-header',
            input: tag_xml,
            output: 'xdg-toplevel-tag-v1-client-protocol.h',
            command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
          custom_target('tag-probe-tag-code',
            input: tag_xml,
            output: 'xdg-toplevel-tag-v1-protocol.c',
            command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
        ]
        tag_probe_bin = executable('tag_probe', tag_probe_srcs,
                                   dependencies: [wayland_client_dep])
        tag_probe_path = tag_probe_bin.full_path()
      endif
      tag_dde_path = is_disabler(dde_shell_probe_bin) ? '' : dde_shell_probe_bin.full_path()
      test('smoke-tag',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_tag_smoke.sh',
                  woodland_bin.full_path(),
                  wctl_bin.full_path(),
                  tag_probe_path,
                  tag_dde_path],
           suite: ['smoke', 'quick'],
           is_parallel: false,
           timeout: 90)

      # xdg-toplevel-icon-v1：preferred sizes + 客户端像素图标渲染到 SSD 标题栏 + 清除回退。
      icon_probe_path = ''
      icon_xml = wp_datadir / 'staging' / 'xdg-toplevel-icon' / 'xdg-toplevel-icon-v1.xml'
      icon_xdg_xml = wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml'
      icon_deco_xml = wp_datadir / 'unstable' / 'xdg-decoration' / 'xdg-decoration-unstable-v1.xml'
      if fs.exists(icon_xml) and fs.exists(icon_xdg_xml) and fs.exists(icon_deco_xml)
        icon_probe_srcs = [
          'smoke/icon_probe.c',
          custom_target('icon-probe-xdg-shell-header',
            input: icon_xdg_xml,
            output: 'icon-probe-xdg-shell-client-protocol.h',
            command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
          custom_target('icon-probe-xdg-shell-code',
            input: icon_xdg_xml,
            output: 'icon-probe-xdg-shell-protocol.c',
            command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
          custom_target('icon-probe-deco-header',
            input: icon_deco_xml,
            output: 'icon-probe-xdg-decoration-unstable-v1-client-protocol.h',
            command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
          custom_target('icon-probe-deco-code',
            input: icon_deco_xml,
            output: 'icon-probe-xdg-decoration-unstable-v1-protocol.c',
            command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
          custom_target('icon-probe-icon-header',
            input: icon_xml,
            output: 'icon-probe-xdg-toplevel-icon-v1-client-protocol.h',
            command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
          custom_target('icon-probe-icon-code',
            input: icon_xml,
            output: 'icon-probe-xdg-toplevel-icon-v1-protocol.c',
            command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
        ]
        icon_probe_bin = executable('icon_probe', icon_probe_srcs,
                                    dependencies: [wayland_client_dep])
        icon_probe_path = icon_probe_bin.full_path()
      endif
      test('smoke-icon',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_icon_smoke.sh',
                  woodland_bin.full_path(),
                  wctl_bin.full_path(),
                  icon_probe_path],
           suite: ['smoke', 'quick'],
           is_parallel: false,
           timeout: 90)

      # 无障碍放大镜：写命令 + seat 键位路径
      test('smoke-magnifier',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_magnifier_smoke.sh',
                  woodland_bin.full_path(),
                  wctl_bin.full_path()],
           suite: ['smoke'],
           is_parallel: false,
           timeout: 60)

      # 无头屏幕结构化断言：wctl pixel / screenshot --region / wait
      test('smoke-assert',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_assert_smoke.sh',
                  woodland_bin.full_path(),
                  wctl_bin.full_path(),
                  simple_ssd_bin.full_path()],
           suite: ['smoke', 'quick'],
           is_parallel: false,
           timeout: 60)

      # 窗口动画：开窗淡入（端点断言，不抓中途帧）
      test('smoke-animation',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_animation_smoke.sh',
                  woodland_bin.full_path(),
                  wctl_bin.full_path(),
                  simple_ssd_bin.full_path()],
           suite: ['smoke', 'quick'],
           is_parallel: false,
           timeout: 60)

      if fs.exists(action_xml)
        test('smoke-multitask',
             find_program('sh'),
             args: [meson.current_source_dir() / 'smoke' / 'run_multitask_smoke.sh',
                    woodland_bin.full_path(),
                    simple_ssd_bin.full_path(),
                    action_probe.full_path(),
                    wctl_bin.full_path()],
             suite: ['smoke', 'needs-gpu'],
             is_parallel: false,
             timeout: 60)

        # 显示桌面：真实客户端窗口的隐藏/按记录还原/焦点回归，以及新窗口与
        # 切工作区的自动退出；wctl 与 treeland-compositor-action(15) 都走一遍。
        test('smoke-show-desktop',
             find_program('sh'),
             args: [meson.current_source_dir() / 'smoke' / 'run_show_desktop_smoke.sh',
                    woodland_bin.full_path(),
                    simple_ssd_bin.full_path(),
                    action_probe.full_path(),
                    wctl_bin.full_path()],
             suite: ['smoke'],
             is_parallel: false,
             timeout: 90)
      endif

      # Alt+Tab 切换器：探针开三个窗口 + 一块虚拟键盘，发 Alt↓ Tab↓ Tab↑ Alt↑，
      # 用 get_focus / get_tree 断言"面板开了、高亮谁、松手后焦点落到谁"。
      # 这是唯一能验证"按键真的走到切换器"的用例——单测只覆盖选择逻辑。
      switcher_probe_srcs = [
        'smoke/switcher_probe.c',
        custom_target('switcher-xdg-shell-header',
          input: wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml',
          output: 'switcher-xdg-shell-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
        custom_target('switcher-xdg-shell-code',
          input: wp_datadir / 'stable' / 'xdg-shell' / 'xdg-shell.xml',
          output: 'switcher-xdg-shell-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
        # 虚拟键盘的 XML 在 wlroots 子项目里。**只能当命令行参数传**：写成
        # input: 会被 meson 的沙箱拦下（"Tried to grab file ... from a nested
        # subproject"，tests/ 不许引用子项目里的文件）。tests/unit 里的
        # test_ime 也是这么绕的。
        custom_target('switcher-vk-header',
          output: 'switcher-virtual-keyboard-unstable-v1-client-protocol.h',
          command: [wayland_scanner, 'client-header',
                    meson.project_source_root() / 'subprojects' / 'wlroots' / 'protocol' /
                    'virtual-keyboard-unstable-v1.xml', '@OUTPUT@']),
        custom_target('switcher-vk-code',
          output: 'switcher-virtual-keyboard-unstable-v1-protocol.c',
          command: [wayland_scanner, 'private-code',
                    meson.project_source_root() / 'subprojects' / 'wlroots' / 'protocol' /
                    'virtual-keyboard-unstable-v1.xml', '@OUTPUT@']),
      ]
      switcher_probe = executable('switcher_probe', switcher_probe_srcs,
                                  dependencies: [wayland_client_dep, xkbcommon])
      test('smoke-switcher',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_switcher_smoke.sh',
                  woodland_bin.full_path(),
                  switcher_probe.full_path(),
                  wctl_bin.full_path()],
           suite: ['smoke'],
           is_parallel: false,
           timeout: 60)

      # 多走一遍 blur 参数；脚本按 [effects] 配置跑"开"和"关"两遍。
      test('smoke-bg-effect',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_bg_effect_smoke.sh',
                  woodland_bin.full_path(),
                  deco_probe.full_path(),
                  wctl_bin.full_path()],
           suite: ['smoke', 'needs-gpu'],
           is_parallel: false,
           timeout: 90)

      # treeland-appearance / -manager：bind 即推送、set_* 广播、越界 clamp、
      # 枚举外值忽略、只记录项不假装生效；再借 deco_probe 的顶层窗口确认
      # 标题栏高度真的改到了 SSD 边距上（不是只改了配置）。
      appearance_probe_srcs = ['smoke/appearance_probe.c']
      foreach p : [[meson.project_source_root() / 'protocols' / 'treeland' /
                    'treeland-appearance-unstable-v1.xml', 'treeland-appearance-unstable-v1'],
                   [meson.project_source_root() / 'protocols' / 'treeland' /
                    'treeland-appearance-manager-unstable-v1.xml',
                    'treeland-appearance-manager-unstable-v1']]
        appearance_probe_srcs += custom_target(p[1] + '-client-header',
          input: p[0], output: p[1] + '-client-protocol.h',
          command: [wayland_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
        appearance_probe_srcs += custom_target(p[1] + '-client-code',
          input: p[0], output: p[1] + '-protocol.c',
          command: [wayland_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
      endforeach
      appearance_probe = executable('appearance_probe', appearance_probe_srcs,
                                    dependencies: [wayland_client_dep, math_dep])
      test('smoke-appearance',
           find_program('sh'),
           args: [meson.current_source_dir() / 'smoke' / 'run_appearance_smoke.sh',
                  woodland_bin.full_path(),
                  appearance_probe.full_path(),
                  wctl_bin.full_path(),
                  deco_probe.full_path()],
           suite: ['smoke'],
           is_parallel: false,
           timeout: 90)
    endif
  endif

  test('smoke-capture',
       find_program('sh'),
       args: [meson.current_source_dir() / 'smoke' / 'run_capture_smoke.sh',
              '--basic',
              woodland_bin.full_path(),
              wltop_path] + capture_client_args,
       suite: ['smoke'],
       is_parallel: false,
       timeout: 60)

  test('smoke-capture-isolation',
       find_program('sh'),
       args: [meson.current_source_dir() / 'smoke' / 'run_capture_smoke.sh',
              '--isolation',
              woodland_bin.full_path(),
              wltop_path,
              wctl_bin.full_path()] + capture_client_args,
       suite: ['smoke'],
       is_parallel: false,
       timeout: 60)
endif
