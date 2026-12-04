#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-2.0-only
#
# 可执行的依赖方向检查。
#
# AGENTS.md 里写了 shell_lib 不得反向链接 protocol_lib、shell 通过 server 钩子
# 访问协议层。这些约束以前只靠评审，现在在 CI 里跑一遍：违反时直接点名文件和
# 行号。规则只覆盖已经稳定的边界，协议层调用 shell 状态机这类待重构的双向
# 耦合不在这里一刀切（见后续 action 层工作）。
set -eu

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

fail=0
rules=0

report_hit() {
    printf 'layering: %s\n' "$1" >&2
    printf '%s\n' "$2" >&2
}

# check_include <dir> <header> <reason>
check_include() {
    dir="$1"
    header="$2"
    reason="$3"
    rules=$((rules + 1))
    hits=$(grep -RIn --include='*.c' --include='*.h' \
        "#include \"$header\"" "src/$dir" 2>/dev/null || true)
    if [ -n "$hits" ]; then
        report_hit "src/$dir 不得直接 include \"$header\"：$reason" "$hits"
        fail=1
    fi
}

# 下层模块只能通过公开 API / server 钩子工作，不能把协议头拖进来。
# 例外：src/seat 是键盘输入到全局快捷键的转发链，src/ipc 是调试查询层，
# 两者按设计直接调用 protocol.h。
for dir in util trace output cursor dnd capture ssd effect workspace ime \
           session_lock layer shell; do
    check_include "$dir" protocol.h \
        "本层不依赖协议实现；需要协议数据时用 server 上的钩子"
done

# 协议层不能碰 shell 的私有头（公开的窗口/工作区 API 是允许的，待 action
# 层收敛后再收紧）。
check_include protocol shell_internal.h "协议层不能依赖 shell 内部状态"

# Meson 的静态库链接方向：两边都查，任何一个方向出现反向链接都会把
# "shell_lib 单测可以不链 protocol_lib"这个前提悄悄破坏掉。
rules=$((rules + 1))
if sed -n '/shell_lib = static_library/,/^)/p' src/shell/meson.build | grep -q 'protocol_lib'; then
    report_hit "src/shell/meson.build：shell_lib 不得 link_with protocol_lib" \
        "$(sed -n '/shell_lib = static_library/,/^)/p' src/shell/meson.build)"
    fail=1
fi

rules=$((rules + 1))
if sed -n '/protocol_lib = static_library/,/^)/p' src/protocol/meson.build | grep -q 'shell_lib'; then
    report_hit "src/protocol/meson.build：protocol_lib 不得 link_with shell_lib" \
        "$(sed -n '/protocol_lib = static_library/,/^)/p' src/protocol/meson.build)"
    fail=1
fi

if [ "$fail" -ne 0 ]; then
    echo "layering check failed" >&2
    exit 1
fi

echo "layering check passed ($rules rules)"