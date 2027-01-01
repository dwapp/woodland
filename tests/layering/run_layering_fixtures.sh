#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-2.0-only
#
# check-layering.sh 的自测。
#
# 守卫脚本没有测试，等于「守卫是否有效」全靠运气：改一次实现（把 sed 换成 awk、
# 把目录清单从 for 列表改成数组、给 include 判定换条正则）就可能悄悄失去作用，
# 而 CI 依旧是绿的。这里用一棵最小夹具树，逐条钉住「该红的必须红、该绿的必须绿」。
set -eu

HERE="$(cd "$(dirname "$0")" && pwd)"
CHECK="$(cd "$HERE/../.." && pwd)/tools/check-layering.sh"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT INT TERM

failures=0

# make_tree <dir>：最小可检查树。
#
# 只放规则要扫的那几个落点，不追求与真实仓库同构——同构就没法单独改一处来造
# 违规。两个 meson.build 的块必须能被括号深度截出来，否则脚本会以「规则已失效」
# 退出，这条本身也是被测行为（见最后一个用例）。
make_tree() {
    dir="$1"
    rm -rf "$dir"
    mkdir -p "$dir/src/ui" "$dir/src/layer" "$dir/src/util" \
             "$dir/src/trace" "$dir/src/anim" "$dir/src/output" "$dir/src/cursor" "$dir/src/dnd" \
             "$dir/src/capture" "$dir/src/ssd" "$dir/src/effect" "$dir/src/workspace" \
             "$dir/src/ime" "$dir/src/session_lock" "$dir/src/output_config" "$dir/src/geometry" \
             "$dir/src/layout_calc" "$dir/src/toplevel_diff" \
             "$dir/include/util" "$dir/src/shell" "$dir/src/protocol"
    printf '// clean\n#include "ui.h"\n' > "$dir/src/ui/ui.c"
    printf '// clean\n#include "util/surface.h"\n' > "$dir/src/layer/layer.c"
    printf '// clean\n#include "util/env.h"\n' > "$dir/src/util/env.c"
    printf '// clean\n#include "action.h"\n' > "$dir/src/protocol/shortcut.c"
    printf '// clean\n#include "output_config_core.h"\n' > "$dir/src/output_config/output_config_core.c"
    printf '// clean\n#include <stdbool.h>\n#include <wayland-server-protocol.h>\n' > "$dir/include/output_config_core.h"
    printf '// clean\n#include "geometry.h"\n' > "$dir/src/geometry/geometry.c"
    printf '// clean\n#include <stdbool.h>\n#include <wlr/util/box.h>\n' > "$dir/include/geometry.h"
    printf '// clean\n#include "layout_calc.h"\n' > "$dir/src/layout_calc/layout_calc.c"
    printf '// clean\n#include <stdbool.h>\n#include <wlr/util/box.h>\n' > "$dir/include/layout_calc.h"
    printf '// clean\n#include "toplevel_diff.h"\n' > "$dir/src/toplevel_diff/toplevel_diff.c"
    printf '// clean\n#include <stdbool.h>\n#include <stddef.h>\n' > "$dir/include/toplevel_diff.h"
    mkdir -p "$dir/src/ipc"
    printf '// clean\n#include "action.h"\n' > "$dir/src/ipc/ctl.c"
    printf '// clean\n' > "$dir/include/ssd.h"
    printf '// clean\n' > "$dir/include/util/surface.h"
    printf '%s\n' \
        "shell_lib = static_library('woodland-shell'," \
        "  ['shell.c']," \
        "  include_directories: woodland_inc," \
        "  link_with: [util_lib, ui_lib])" > "$dir/src/shell/meson.build"
    printf '%s\n' \
        "protocol_lib = static_library('woodland-protocol'," \
        "  ['protocol.c']," \
        "  include_directories: woodland_inc," \
        "  link_with: [trace_lib])" > "$dir/src/protocol/meson.build"
}

# expect <name> <want_rc> <grep pattern> <dir>
expect() {
    name="$1"
    want="$2"
    pattern="$3"
    dir="$4"
    set +e
    out=$("$CHECK" "$dir" 2>&1)
    rc=$?
    set -e
    if [ "$rc" -eq "$want" ] && printf '%s\n' "$out" | grep -q -- "$pattern"; then
        echo "ok   $name"
        return
    fi
    echo "FAIL $name: want rc=$want and output matching '$pattern', got rc=$rc" >&2
    printf '%s\n' "$out" | sed -n '1,4p' >&2
    failures=$((failures + 1))
}

# 1. 干净树必须绿
make_tree "$WORK/t"
expect "干净树" 0 "layering check passed" "$WORK/t"

# 2. 新模块也要在清单里：src/ui 是后加的模块，最容易被漏掉
make_tree "$WORK/t"
printf '#include "protocol.h"\n' >> "$WORK/t/src/ui/ui.c"
expect "src/ui 直接 include protocol.h" 1 "src/ui 不得直接 include" "$WORK/t"

# 3. 公共头才是传播路径：include/ssd.h 一被污染，所有使用方静默继承
make_tree "$WORK/t"
printf '#include "protocol.h"\n' >> "$WORK/t/include/ssd.h"
expect "公共头 include protocol.h" 1 "include/ssd.h 不得直接 include" "$WORK/t"

# 3b. 拆分后的协议公共头同样禁止：拆完只挡 protocol.h 等于没挡
make_tree "$WORK/t"
printf '#include "protocol_security_context.h"\n' >> "$WORK/t/src/ui/ui.c"
expect "src/ui 直接 include protocol_*.h" 1 "src/ui 不得直接 include" "$WORK/t"

make_tree "$WORK/t"
printf '#include "protocol_shortcut.h"\n' >> "$WORK/t/include/ssd.h"
expect "公共头 include protocol_*.h" 1 "include/ssd.h 不得直接 include" "$WORK/t"

# 4. 写法变体：两个空格的 include 不能被字面量 grep 放过
make_tree "$WORK/t"
printf '#include  "protocol.h"\n' >> "$WORK/t/src/layer/layer.c"
expect "双空格 include 变体" 1 "src/layer 不得直接 include" "$WORK/t"

# 5. shell_lib 真链 protocol_lib
make_tree "$WORK/t"
printf '%s\n' \
    "shell_lib = static_library('woodland-shell'," \
    "  ['shell.c']," \
    "  link_with: [util_lib, protocol_lib])" > "$WORK/t/src/shell/meson.build"
expect "shell_lib 链接 protocol_lib" 1 "shell_lib 不得 link_with protocol_lib" "$WORK/t"

# 6. 反方向同样要拦
make_tree "$WORK/t"
printf '%s\n' \
    "protocol_lib = static_library('woodland-protocol'," \
    "  ['protocol.c']," \
    "  link_with: [trace_lib, shell_lib])" > "$WORK/t/src/protocol/meson.build"
expect "protocol_lib 链接 shell_lib" 1 "protocol_lib 不得 link_with shell_lib" "$WORK/t"

# 7. 块截取不能跑到 EOF：末尾追加一个与 shell_lib 无关、但链了 protocol_lib 的库，
#    必须绿（曾经会误报成 shell_lib 违规）
make_tree "$WORK/t"
cat >> "$WORK/t/src/shell/meson.build" <<'MESON'

foo_lib = static_library('foo',
  ['foo.c'],
  link_with: [protocol_lib])
MESON
expect "无关库链 protocol_lib（不应误报）" 0 "layering check passed" "$WORK/t"

# 8. 规则锚点消失时必须吵：守卫停止守卫比守卫报红更糟，因为 CI 还是绿的
make_tree "$WORK/t"
printf '%s\n' \
    "shelllib = static_library('woodland-shell'," \
    "  ['shell.c']," \
    "  link_with: [util_lib])" > "$WORK/t/src/shell/meson.build"
expect "锚点改名 -> 规则失效" 1 "规则已失效" "$WORK/t"

# 9. 协议层不得再把窗口菜单 UI 头拖进来：动作执行必须走 action 层
make_tree "$WORK/t"
printf '#include "window_menu.h"\n' >> "$WORK/t/src/protocol/shortcut.c"
expect "protocol include 窗口菜单头" 1 "src/protocol 不得直接 include" "$WORK/t"

# 9b. 协议层不得直接 include 焦点头；ctl 不得直接 include 放大镜/显示桌面头
make_tree "$WORK/t"
printf '#include "focus.h"\n' >> "$WORK/t/src/protocol/shortcut.c"
expect "protocol include focus.h" 1 "src/protocol 不得直接 include \"focus.h\"" "$WORK/t"
make_tree "$WORK/t"
printf '#include "show_desktop.h"\n' >> "$WORK/t/src/ipc/ctl.c"
expect "ctl include show_desktop.h" 1 "src/ipc/ctl.c 不得直接 include" "$WORK/t"
make_tree "$WORK/t"
printf '#include "magnifier.h"\n' >> "$WORK/t/src/ipc/ctl.c"
expect "ctl include magnifier.h" 1 "src/ipc/ctl.c 不得直接 include" "$WORK/t"

# 9c. geometry 纯计算层白名单（覆盖源码、未列举头、尖括号与公共头）
make_tree "$WORK/t"
printf '#include "view.h"\n' >> "$WORK/t/src/geometry/geometry.c"
expect "geometry include view.h" 1 "src/geometry 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include "ssd.h"\n' >> "$WORK/t/src/geometry/geometry.c"
expect "geometry include ssd.h" 1 "src/geometry 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include <placement.h>\n' >> "$WORK/t/src/geometry/geometry.c"
expect "geometry include <placement.h>" 1 "src/geometry 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include "placement.h"\n' >> "$WORK/t/include/geometry.h"
expect "geometry.h include placement.h" 1 "include/geometry.h 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
rm -f "$WORK/t/include/geometry.h"
expect "geometry.h 缺失 -> 规则失效" 1 "规则已失效" "$WORK/t"

# 9d. output_config_core 纯数据层白名单（覆盖源码、尖括号与公共头）
make_tree "$WORK/t"
printf '#include "output.h"\n' >> "$WORK/t/src/output_config/output_config_core.c"
expect "output_config_core include output.h" 1 "src/output_config 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include <output.h>\n' >> "$WORK/t/src/output_config/output_config_core.c"
expect "output_config_core include <output.h>" 1 "src/output_config 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include "output_config.h"\n' >> "$WORK/t/include/output_config_core.h"
expect "output_config_core.h include output_config.h" 1 "include/output_config_core.h 包含白名单之外的头文件" "$WORK/t"

# 9e. layout_calc 纯算术层白名单（覆盖源码、尖括号、公共头与缺失）
make_tree "$WORK/t"
printf '#include "view.h"\n' >> "$WORK/t/src/layout_calc/layout_calc.c"
expect "layout_calc include view.h" 1 "src/layout_calc 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include <layout.h>\n' >> "$WORK/t/src/layout_calc/layout_calc.c"
expect "layout_calc include <layout.h>" 1 "src/layout_calc 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include "layout.h"\n' >> "$WORK/t/include/layout_calc.h"
expect "layout_calc.h include layout.h" 1 "include/layout_calc.h 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
rm -f "$WORK/t/include/layout_calc.h"
expect "layout_calc.h 缺失 -> 规则失效" 1 "规则已失效" "$WORK/t"

# 9f. toplevel_diff 纯计算层白名单（覆盖源码、尖括号、公共头与缺失）
make_tree "$WORK/t"
printf '#include "view.h"\n' >> "$WORK/t/src/toplevel_diff/toplevel_diff.c"
expect "toplevel_diff include view.h" 1 "src/toplevel_diff 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include <protocol.h>\n' >> "$WORK/t/src/toplevel_diff/toplevel_diff.c"
expect "toplevel_diff include <protocol.h>" 1 "src/toplevel_diff 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
printf '#include "protocol.h"\n' >> "$WORK/t/include/toplevel_diff.h"
expect "toplevel_diff.h include protocol.h" 1 "include/toplevel_diff.h 包含白名单之外的头文件" "$WORK/t"
make_tree "$WORK/t"
rm -f "$WORK/t/include/toplevel_diff.h"
expect "toplevel_diff.h 缺失 -> 规则失效" 1 "规则已失效" "$WORK/t"

# 10. 规则目标消失后必须报"规则失效"，不能静默变绿
make_tree "$WORK/t"
rm -rf "$WORK/t/src/protocol"
expect "protocol 目录缺失 -> 规则失效" 1 "规则已失效" "$WORK/t"

if [ "$failures" -ne 0 ]; then
    echo "layering fixture test failed: $failures case(s)" >&2
    exit 1
fi

echo "layering fixture test passed"
