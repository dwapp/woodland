project('woodland', 'c',
  version: '0.1.0',
  license: 'GPL-2.0-only',
  meson_version: '>=1.3',
  default_options: [
    'c_std=' + (meson.version().version_compare('>=1.4.0') ? 'c23,c11' : 'c11'),
    'warning_level=2',
    'werror=true',
  ],
)

add_project_arguments([
  '-DWLR_USE_UNSTABLE',
  '-D_POSIX_C_SOURCE=200809L',
], language: 'c')

# wlroots（锁定 0.21.x，必须先于 scenefx 解析以确保 subproject override 正常生效；
# 否则 scenefx 内部 dependency 会先命中系统 wlroots 导致后续 override 异常）
wlroots_version = ['>=0.21.0', '<0.22.0']
wlroots_sub = subproject('wlroots', default_options: ['examples=false', 'tests=false'],
                         required: false, version: wlroots_version)
wlroots = dependency('wlroots-0.21', version: wlroots_version,
                     fallback: 'wlroots')

# wlroots 作为子项目构建时，wayland-scanner 生成的协议头落在
# build/subprojects/wlroots/protocol/，而它的 declare_dependency 只导出
# include/ —— wlr/types/wlr_layer_shell_v1.h 里是 #include "wlr-layer-
# shell-unstable-v1-protocol.h"，靠同目录/-I 找不到就编译失败。
# 系统安装的 wlroots 把协议头装进 /usr/include，所以只有 fallback 才需要补。
if wlroots_sub.found() and wlroots.type_name() == 'internal'
  wlroots = declare_dependency(
    dependencies: wlroots,
    include_directories: include_directories('subprojects/wlroots/protocol'),
  )
endif

# scenefx must match wlroots' build source: both subprojects or both system
# libs. Mixing them (wlroots subproject + system scenefx) reverses the link
# order and the shared wlr_scene_* symbols bind to wlroots' smaller struct,
# so scenefx's set_blur_data writes OOB and crashes on first output.
scenefx_version = ''
scenefx_source = ''
if get_option('effects').enabled() and wlroots.type_name() == 'internal'
  scenefx_sub = subproject('scenefx', default_options: ['examples=false'])
  scenefx = scenefx_sub.get_variable('scenefx')
  scenefx_version = scenefx_sub.get_variable('version')
  scenefx_source = 'subproject'
else
  scenefx = dependency('scenefx-0.5', required: get_option('effects'))
  if scenefx.found()
    scenefx_version = scenefx.version()
    scenefx_source = scenefx.type_name() == 'internal' ? 'subproject' : 'system'
  endif
endif

wayland_server = dependency('wayland-server')
# woodland-shortcutd 是同一个 libwayland 包里的客户端库，装 wayland-server
# 的地方必然有它
wayland_client = dependency('wayland-client')
xkbcommon = dependency('xkbcommon')
# 触摸板 tap / 自然滚动 / 加速配置（wlroots 的 libinput 后端本来就依赖它）
libinput_dep = dependency('libinput')
pangocairo = dependency('pangocairo')
cairo = dependency('cairo')
# sd_notify / sd_listen_fds（socket activation + Type=notify 就绪报告）。
# 只在 user session 的 systemd 场景有意义，headless 冒烟下是空操作。
# 默认强制依赖；-Dsystemd=disabled 可完全去除 libsystemd 依赖（无 systemd 的
# 发行版/嵌入式场景），对应 WOODLAND_HAVE_SYSTEMD 宏为 0。
libsystemd_dep = dependency('libsystemd', required: get_option('systemd'))
# server 目标的依赖列表用这个变量：systemd 关闭时它是空的，避免把
# not-found 的 dependency 塞进 static_library 导致链接报错。
systemd_deps = []
if libsystemd_dep.found()
  systemd_deps = [libsystemd_dep]
endif
rsvg_dep = dependency('librsvg-2.0', version: '>=2.52', required: false)
# Xwayland：依赖只提供 Xwayland 可执行文件路径（wlroots 编译期读取）。
# 代码始终参与编译（view 访问器里要引用 wlroots 的 xwayland API），
# -Dxwayland=disabled 只表示运行时不创建 Xwayland、不接 X 客户端。
xwayland_dep = dependency('xwayland', required: false)
cc = meson.get_compiler('c')
have_effects = get_option('effects').enabled() and scenefx.found()
conf_data = configuration_data()
conf_data.set_quoted('WOODLAND_VERSION', meson.project_version())
conf_data.set10('WOODLAND_HAVE_XWAYLAND',
                get_option('xwayland').allowed())

conf_data.set10('WOODLAND_HAVE_EFFECTS', have_effects)
conf_data.set10('WOODLAND_HAVE_LIBRSVG', rsvg_dep.found())
conf_data.set10('WOODLAND_HAVE_SYSTEMD', libsystemd_dep.found())
conf_data.set_quoted('WOODLAND_WLROOTS_SOURCE',
                     wlroots.type_name() == 'internal' ? 'subproject' : 'system')
conf_data.set_quoted('WOODLAND_SCENEFX_VERSION',
                     have_effects ? scenefx_version : '')
conf_data.set_quoted('WOODLAND_SCENEFX_SOURCE',
                     have_effects ? scenefx_source : '')
conf_data.set_quoted('WOODLAND_BUILD_TYPE', get_option('buildtype'))
conf_data.set_quoted('WOODLAND_BUILD_OPT', get_option('optimization'))
conf_data.set_quoted('WOODLAND_BUILD_C_STD', get_option('c_std'))
conf_data.set_quoted('WOODLAND_BUILD_SANITIZE', get_option('b_sanitize'))
conf_data.set10('WOODLAND_BUILD_LTO', get_option('b_lto'))
conf_data.set_quoted('WOODLAND_BUILD_C_ARGS', ' '.join(get_option('c_args')))
conf_data.set_quoted('WOODLAND_COMPILER_ID', cc.get_id())
conf_data.set_quoted('WOODLAND_COMPILER_VERSION', cc.version())
conf_data.set_quoted('WOODLAND_LINKER_ID', cc.get_linker_id())
conf_data.set_quoted('WOODLAND_HOST_SYSTEM', host_machine.system())
conf_data.set_quoted('WOODLAND_HOST_CPU', host_machine.cpu_family())
# 合成器启动快捷键客户端时按这个路径找可执行文件（见 server.c）
conf_data.set_quoted('WOODLAND_BINDIR', get_option('prefix') / get_option('bindir'))
configure_file(output: 'config.h', configuration: conf_data)

# scene 走哪套实现由 effects 决定：scenefx 换掉 wlroots 的 scene 与 renderer，
# 两边的符号同名，链接顺序决定谁生效——scenefx 必须排在 wlroots 之前。
# 需要 scene 的模块统一依赖 scene_deps，不要在各自的 meson.build 里写死 wlroots。
scene_deps = [wlroots]
if have_effects
  scene_deps = [scenefx, wlroots]
endif

subdir('include')
subdir('src')
subdir('tests')
subdir('man')
