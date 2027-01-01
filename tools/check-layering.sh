#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-2.0-only
#
# 可执行的依赖方向检查。
#
# AGENTS.md 里写了 shell_lib 不得反向链接 protocol_lib、shell 通过 server 钩子
# 访问协议层。这些约束以前只靠评审，现在在 CI 里跑一遍：违反时直接点名文件和
# 行号。协议层的动作执行已开始收敛到 shell 的 action 层，因此 shortcut 适配器
# 也按文件级规则禁止再 include 窗口/浮层的 UI 头；compositor-action、foreign-toplevel、
# IPC ctl 也已接入 action，同样按文件/目录级规则收紧。
#
# 用法：check-layering.sh [仓库根目录]
#
# 不给参数就查本脚本所在的仓库；给参数则查那棵树——tests/layering/ 用它对着
# 最小夹具跑「该红的必须红」，否则这个脚本本身没人回归（它坏掉时 CI 依旧绿）。
set -eu

if [ "$#" -gt 0 ]; then
    REPO_ROOT="$(cd "$1" && pwd)"
else
    REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
fi
cd "$REPO_ROOT"

fail=0
rules=0

report_hit() {
    printf 'layering: %s\n' "$1" >&2
    if [ -n "$2" ]; then
        printf '%s\n' "$2" >&2
    fi
}

# check_scope <path> <header> <reason>
#
# path 可以是目录（递归扫 *.c/*.h）或单个文件。include 判定用正则而不是字面量：
# 字面量 `#include "x.h"` 会被 `#include  "x.h"`（多一个空格）静默绕过，而这
# 类守卫一旦能被绕过就等于没有。
check_scope() {
    scope="$1"
    header="$2"
    reason="$3"
    rules=$((rules + 1))
    # 目标被改名/删除时规则会静默变成 "passed"；守卫停止守卫比报红更糟。
    if [ ! -e "$scope" ]; then
        report_hit "$scope：检查目标不存在，这条规则已失效" ""
        fail=1
        return
    fi
    hits=$(grep -REn --include='*.c' --include='*.h' \
        "#include[[:space:]]*\"$header\"" "$scope" 2>/dev/null || true)
    if [ -n "$hits" ]; then
        report_hit "$scope 不得直接 include \"$header\"：$reason" "$hits"
        fail=1
    fi
}

# 协议公共头按关注点拆成了 protocol_*.h；守卫必须按同一模式拦，
# 否则拆完后只挡旧的 protocol.h 等于没挡。
# check_protocol_scope <path> <reason>
check_protocol_scope() {
    scope="$1"
    reason="$2"
    rules=$((rules + 1))
    if [ ! -e "$scope" ]; then
        report_hit "$scope：检查目标不存在，这条规则已失效" ""
        fail=1
        return
    fi
    hits=$(grep -REn --include='*.c' --include='*.h' \
        "#include[[:space:]]*\"protocol(_[A-Za-z0-9_]+)?\.h\"" "$scope" 2>/dev/null || true)
    if [ -n "$hits" ]; then
        report_hit "$scope 不得直接 include 协议公共头（protocol*.h）：$reason" "$hits"
        fail=1
    fi
}

# check_scope_headers <path> <reason> <header>...
check_scope_headers() {
    scope="$1"
    reason="$2"
    shift 2
    for header in "$@"; do
        check_scope "$scope" "$header" "$reason"
    done
}

# check_allowed_includes <path> <reason> <allowed_ere>
#
# 白名单式 include 检查：适用于零依赖纯计算/纯数据叶子模块（同时覆盖源码与公共头）。
# 捕获所有 #include（包括 "..." 与 <...>），不在白名单内的全部报错。
check_allowed_includes() {
    scope="$1"
    reason="$2"
    allowed="$3"
    rules=$((rules + 1))
    if [ ! -e "$scope" ]; then
        report_hit "$scope：检查目标不存在，这条规则已失效" ""
        fail=1
        return
    fi
    hits=$(grep -REn --include='*.c' --include='*.h' \
        '^[[:space:]]*#[[:space:]]*include([[:space:]]|["<])' "$scope" 2>/dev/null \
        | grep -Ev "^([^:]+:){1,2}[[:space:]]*#[[:space:]]*include[[:space:]]*($allowed)[[:space:]]*(//.*|/\*.*\*/)?[[:space:]]*$" \
        || true)
    if [ -n "$hits" ]; then
        report_hit "$scope 包含白名单之外的头文件：$reason" "$hits"
        fail=1
    fi
}

# 公共头是真正的传播路径：include/ssd.h 一旦 include protocol*.h，所有 include
# 它的模块就静默继承了整条协议依赖，而 src/ 里的 grep 永远看不到。所以同一批
# 模块的公开头按同样规则再扫一遍。每个模块算一条规则（include/<dir>.h 与
# include/<dir>/*.h 合起来算），没有公开头的模块跳过。
check_public_headers() {
    dir="$1"
    rules=$((rules + 1))
    for header in "include/$dir.h" include/"$dir"/*.h; do
        [ -f "$header" ] || continue
        hits=$(grep -En '#include[[:space:]]*"protocol(_[A-Za-z0-9_]+)?\.h"' "$header" 2>/dev/null || true)
        if [ -n "$hits" ]; then
            report_hit "$header 不得直接 include 协议公共头（protocol*.h）：公共头会把协议依赖传给所有使用方" \
                "$hits"
            fail=1
        fi
    done
}

# 下层模块只能通过公开 API / server 钩子工作，不能把协议头拖进来。
# 例外：src/seat 是键盘输入到全局快捷键的转发链，src/ipc 是调试查询层，
# 两者按设计直接调用协议公共头。
LAYER_DIRS="util ui trace anim output cursor dnd capture ssd effect workspace ime
session_lock layer shell"

for dir in $LAYER_DIRS; do
    check_protocol_scope "src/$dir" \
        "本层不依赖协议实现；需要协议数据时用 server 上的钩子"
    check_public_headers "$dir"
done

# 协议层不能碰 shell 的私有头（公开的窗口/工作区 API 是允许的）。
check_scope src/protocol shell_internal.h "协议层不能依赖 shell 内部状态"

# 协议适配器只做协议状态翻译；动作执行走 include/action.h。窗口菜单/多任务/
# 显示桌面/切换器/卡片的头都会把 UI 实现拖进 protocol，必须从这一层消失。
check_scope_headers src/protocol \
    "协议适配器只读状态；动作执行走 woodland_action_run()" \
    window_menu.h multitask_view.h show_desktop.h window_switcher.h \
    view_card.h placement.h

# 协议适配器与 IPC ctl 的动作执行都已收敛到 action 层：协议层不得再直接碰焦点/\
# 放大镜/显示桌面的实现头；ctl 写命令不得再直接调用显示桌面/放大镜。
check_scope_headers src/protocol \
    "焦点/放大镜/显示桌面的执行走 woodland_action_run()" \
    focus.h magnifier.h show_desktop.h
check_scope_headers src/ipc/ctl.c \
    "IPC ctl 写命令走 woodland_action_run()" \
    magnifier.h show_desktop.h window_menu.h multitask_view.h window_switcher.h placement.h

# output_config_core 是零依赖纯数据层：源码与公共头都只允许白名单内的头文件。
check_allowed_includes include/output_config_core.h \
    "output_config_core 是纯数据叶子层；IO 与 wlr_output 访问留在 src/output/output_config.c" \
    '<(stdbool|stddef|stdint)\.h>|<wayland-server-protocol\.h>'
check_allowed_includes src/output_config \
    "output_config_core 是纯数据叶子层；IO 与 wlr_output 访问留在 src/output/output_config.c" \
    '"output_config_core\.h"|<(stdbool|stddef|stdint|stdio|stdlib|string|limits)\.h>|<wayland-server-protocol\.h>'

# geometry 是零依赖纯计算层（同 rules_lib）：源码与公共头都只允许白名单内的头文件，
# 否则未列出的运行时头或尖括号写法会绕过检查、单测又得起 display 才能跑。
check_allowed_includes include/geometry.h \
    "geometry 是纯计算叶子层，只吃 wlr_box；运行时状态留在 shell/placement.c" \
    '<(stdbool|stddef|stdint|limits)\.h>|<wlr/util/(box|edges)\.h>'
check_allowed_includes src/geometry \
    "geometry 是纯计算叶子层，只吃 wlr_box；运行时状态留在 shell/placement.c" \
    '"geometry\.h"|<(stdbool|stddef|stdint|limits|stdlib|string|math)\.h>|<wlr/util/(box|edges)\.h>'

# layout_calc 是零依赖纯算术叶子层（同 rules_lib / geometry_lib）：源码与公共头
# 只允许白名单内的头文件，运行时状态留在 src/layout/。
check_allowed_includes include/layout_calc.h \
    "layout_calc 是纯算术叶子层，只吃 wlr_box 与标量；成员表与 apply 留在 src/layout/" \
    '<(stdbool|stddef|stdint)\.h>|<wlr/util/(box|edges)\.h>'
check_allowed_includes src/layout_calc \
    "layout_calc 是纯算术叶子层，只吃 wlr_box 与标量；成员表与 apply 留在 src/layout/" \
    '"layout_calc\.h"|<(stdbool|stddef|stdint|stdlib|limits|math)\.h>|<wlr/util/(box|edges)\.h>'

# toplevel_diff 是 foreign-toplevel 的纯计算叶子层（同 layout_calc_lib）：
# 只做 state 编码与属性差量，协议对象与 wl_resource 解析留在 src/protocol/。
check_allowed_includes include/toplevel_diff.h \
    "toplevel_diff 是纯计算叶子层；协议对象与 wl_resource 解析留在 src/protocol/foreign_toplevel.c" \
    '<(stdbool|stddef|stdint)\.h>'
check_allowed_includes src/toplevel_diff \
    "toplevel_diff 是纯计算叶子层；协议对象与 wl_resource 解析留在 src/protocol/foreign_toplevel.c" \
    '"toplevel_diff\.h"|<(stdbool|stddef|stdint|stdlib|string)\.h>'

# meson_block <file> <libvar>：按括号深度截出 "<libvar> = static_library(...)" 整块。
#
# 不能用 `sed -n '/A/,/^)/p'`：本仓的 link_with 行以 `])` 收在同一行，没有任何
# 一行以 `)` 开头，那个区间会一路跑到 EOF——在文件末尾追加一个与目标库无关、
# 但链了禁用库的库，就会被误报成目标库违规（实测过）。
meson_block() {
    awk -v pat="$2 = static_library" '
        started && /^[[:space:]]*#/ { next }
        index($0, pat) { started = 1 }
        started {
            print
            code = $0
            sub(/#.*/, "", code)
            depth += gsub(/\(/, "(", code) - gsub(/\)/, ")", code)
            if (depth == 0) { exit }
        }
    ' "$1"
}

# check_link_direction <file> <libvar> <forbidden>
#
# 规则本身失效（锚点被重命名/块没解析出来）必须算失败，否则检查会静默变成
# 一句 "passed"——守卫停止守卫，比守卫报红更糟。
check_link_direction() {
    file="$1"
    libvar="$2"
    forbidden="$3"
    rules=$((rules + 1))
    if [ ! -f "$file" ]; then
        report_hit "$file：文件不存在，这条规则已失效" ""
        fail=1
        return
    fi
    block=$(meson_block "$file" "$libvar")
    if [ -z "$block" ]; then
        report_hit "$file：找不到 $libvar = static_library(...) 块，这条规则已失效" ""
        fail=1
        return
    fi
    if printf '%s\n' "$block" | grep -q "$forbidden"; then
        report_hit "$file：$libvar 不得 link_with $forbidden" "$block"
        fail=1
    fi
}

# 两边都查：任何一个方向出现反向链接，都会把"shell_lib 单测可以不链
# protocol_lib"这个前提悄悄破坏掉。
check_link_direction src/shell/meson.build shell_lib protocol_lib
check_link_direction src/protocol/meson.build protocol_lib shell_lib

rules=$((rules + 1))
# 窗口的整体节点是 root_tree（docs/animation.md §4.2）：层级/重挂/启用/父节点判断
# 必须走 woodland_view_root_node()，直接对 view 的 scene_tree 做会让动画层与窗口脱节。
hits=$(grep -REn --include='*.c' --include='*.h' \
    -e 'wlr_scene_node_(reparent|raise_to_top|lower_to_bottom|place_above|place_below|set_enabled)\([^;]*&(view|v|lowest_higher|sib->view)->scene_tree->node' \
    -e '(^|[^a-z_])(view|v)->scene_tree->node\.(parent|enabled)' src || true)
if [ -n "$hits" ]; then
    report_hit "窗口整体节点操作必须用 woodland_view_root_node()" "$hits"
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    echo "layering check failed" >&2
    exit 1
fi

echo "layering check passed ($rules rules)"
