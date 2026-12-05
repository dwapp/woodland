#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-2.0-only
#
# 可执行的依赖方向检查。
#
# AGENTS.md 里写了 shell_lib 不得反向链接 protocol_lib、shell 通过 server 钩子
# 访问协议层。这些约束以前只靠评审，现在在 CI 里跑一遍：违反时直接点名文件和
# 行号。规则只覆盖已经稳定的边界，协议层调用 shell 状态机这类待重构的双向
# 耦合不在这里一刀切（见后续 action 层工作）。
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
    hits=$(grep -REn --include='*.c' --include='*.h' \
        "#include[[:space:]]*\"$header\"" "$scope" 2>/dev/null || true)
    if [ -n "$hits" ]; then
        report_hit "$scope 不得直接 include \"$header\"：$reason" "$hits"
        fail=1
    fi
}

# 公共头是真正的传播路径：include/ssd.h 一旦 include protocol.h，所有 include
# 它的模块就静默继承了整条协议依赖，而 src/ 里的 grep 永远看不到。所以同一批
# 模块的公开头按同样规则再扫一遍。每个模块算一条规则（include/<dir>.h 与
# include/<dir>/*.h 合起来算），没有公开头的模块跳过。
check_public_headers() {
    dir="$1"
    rules=$((rules + 1))
    for header in "include/$dir.h" include/"$dir"/*.h; do
        [ -f "$header" ] || continue
        hits=$(grep -En '#include[[:space:]]*"protocol\.h"' "$header" 2>/dev/null || true)
        if [ -n "$hits" ]; then
            report_hit "$header 不得直接 include \"protocol.h\"：公共头会把协议依赖传给所有使用方" \
                "$hits"
            fail=1
        fi
    done
}

# 下层模块只能通过公开 API / server 钩子工作，不能把协议头拖进来。
# 例外：src/seat 是键盘输入到全局快捷键的转发链，src/ipc 是调试查询层，
# 两者按设计直接调用 protocol.h。
LAYER_DIRS="util ui trace output cursor dnd capture ssd effect workspace ime
session_lock layer shell"

for dir in $LAYER_DIRS; do
    check_scope "src/$dir" protocol.h \
        "本层不依赖协议实现；需要协议数据时用 server 上的钩子"
    check_public_headers "$dir"
done

# 协议层不能碰 shell 的私有头（公开的窗口/工作区 API 是允许的，待 action
# 层收敛后再收紧）。
check_scope protocol shell_internal.h "协议层不能依赖 shell 内部状态"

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

if [ "$fail" -ne 0 ]; then
    echo "layering check failed" >&2
    exit 1
fi

echo "layering check passed ($rules rules)"
