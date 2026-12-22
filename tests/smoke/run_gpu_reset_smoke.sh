#!/usr/bin/env sh
# GPU reset 恢复冒烟（headless 模拟，不测真实驱动 reset）：
#   1. 不带 --debug-ctl：gpu_reset 必须被拒绝，recoveries 不变
#   2. 带 --debug-ctl：gpu_reset 连发两次 lost 必须合并成一次恢复
#      （ping.renderer_recoveries 只 +1），合成器存活且状态可查；
#      再触发一次应再 +1（监听已重挂到新 renderer）
#
# 用法: sh run_gpu_reset_smoke.sh <woodland 二进制> <wctl 二进制>
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init gpu_reset

BIN="${1:-./build/src/woodland}"
WCTL="${2:-./build/src/wctl/wctl}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
command -v jq >/dev/null 2>&1 || { echo "jq not found, skip" >&2; exit 77; }

unset WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_DESKTOP DESKTOP_SESSION
export XDG_RUNTIME_DIR="$(mktemp -d)"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1
# headless 无 DRM 节点时走软件渲染，保证 renderer 可重建
export WLR_RENDERER_ALLOW_SOFTWARE=1

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"

smoke_cleanup() {
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR"
}

w() { "$WCTL" -s "$SOCK" "$@" 2>&1 || true; }

recoveries() {
    w ping | jq -r '.renderer_recoveries // -1'
}

wait_recoveries() {
    _want="$1"
    _i=0
    while [ "$_i" -lt 100 ]; do
        [ "$(recoveries)" = "$_want" ] && return 0
        _i=$((_i + 1))
        sleep 0.1
    done
    return 1
}

echo "== gpu_reset rejected without --debug-ctl =="
smoke_start_compositor
w gpu_reset | jq -e '.ok == false' >/dev/null \
    || smoke_fail "gpu_reset should be rejected without --debug-ctl"
[ "$(recoveries)" = "0" ] || smoke_fail "recoveries changed without --debug-ctl"
smoke_stop_compositor

echo "== gpu_reset coalesces double lost into one recovery =="
smoke_start_compositor --debug-ctl
[ "$(recoveries)" = "0" ] || smoke_fail "recoveries should start at 0"
w gpu_reset | jq -e '.ok == true' >/dev/null || smoke_fail "gpu_reset not scheduled"
wait_recoveries 1 || smoke_fail "recovery did not complete exactly once"
w ping | jq -e '.ok == true' >/dev/null || smoke_fail "compositor died after recovery"
w get_tree | jq -e '.ok == true and (.outputs | length) == 1' >/dev/null \
    || smoke_fail "get_tree broken after recovery"

echo "== second gpu_reset recovers again (listener re-armed) =="
w gpu_reset | jq -e '.ok == true' >/dev/null || smoke_fail "second gpu_reset not scheduled"
wait_recoveries 2 || smoke_fail "second recovery did not complete"
w self_check | jq -e '.ok == true' >/dev/null || smoke_fail "self_check after recovery"

echo "gpu_reset smoke ok"
