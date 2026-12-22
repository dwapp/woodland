#!/usr/bin/env sh
# GPU reset 恢复冒烟（headless 模拟，不测真实驱动 reset）：
#   1. 不带 --debug-ctl：gpu_reset 必须被拒绝，recoveries 不变
#   2. 带 --debug-ctl：gpu_reset 连发两次 lost 必须合并成一次恢复
#      （ping.renderer_recoveries 只 +1），合成器存活且状态可查；
#      再触发一次应再 +1（监听已重挂到新 renderer）
#   3. gpu_reset 带多余参数必须被拒绝且不触发恢复
#   4. 窗口捕获源跨恢复复用：恢复前抓一次窗口（源缓存在 view 上），
#      恢复后再抓同一窗口必须成功——捕获私有输出若没跟随重绑
#      renderer/allocator，这里会踩已释放的旧一对（缺 grim/wltop/
#      客户端时跳过这一段，不影响其余断言）
#
# 用法: sh run_gpu_reset_smoke.sh <woodland 二进制> <wctl 二进制> [wltop 二进制] [simple_ssd 二进制]
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init gpu_reset

BIN="${1:-./build/src/woodland}"
WCTL="${2:-./build/src/wctl/wctl}"
WLTOP="${3:-}"
CLIENT="${4:-}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
command -v jq >/dev/null 2>&1 || { echo "jq not found, skip" >&2; exit 77; }

unset WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_DESKTOP DESKTOP_SESSION
export XDG_RUNTIME_DIR="$(mktemp -d)"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1
# headless 无 DRM 节点时走软件渲染，保证 renderer 可重建
export WLR_RENDERER_ALLOW_SOFTWARE=1

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"
WORK="$(mktemp -d)"
client_pid=""

smoke_cleanup() {
    smoke_stop_pid "$client_pid" 10
    client_pid=""
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR" "$WORK"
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

echo "== gpu_reset rejects unexpected arguments =="
w gpu_reset --help | jq -e '.ok == false' >/dev/null \
    || smoke_fail "gpu_reset with extra args should be rejected"
[ "$(recoveries)" = "0" ] || smoke_fail "recoveries changed on rejected gpu_reset"

# 窗口捕获跨恢复：先抓一次让捕获源缓存在 view 上
identifier=""
# grim -T（按 toplevel identifier 抓窗口）是较新版本才有的选项，老 grim 跳过本段
if command -v grim >/dev/null 2>&1 && grim -h 2>&1 | grep -q -- '-T' \
    && command -v file >/dev/null 2>&1 \
    && [ -n "$WLTOP" ] && [ -x "$WLTOP" ] \
    && [ -n "$CLIENT" ] && [ -x "$CLIENT" ]; then
    "$CLIENT" >"$WORK/client.log" 2>&1 &
    client_pid=$!
    i=0
    while [ "$i" -lt 50 ]; do
        toplevels="$("$WLTOP" -j 2>/dev/null || true)"
        identifier="$(echo "$toplevels" \
            | sed -n 's/.*"identifier": "\([^"]*\)".*/\1/p' | head -1)"
        [ -n "$identifier" ] && break
        sleep 0.1; i=$((i + 1))
    done
    if [ -n "$identifier" ]; then
        echo "== window capture before recovery (caches capture source) =="
        grim -T "$identifier" "$WORK/before.png" \
            || smoke_fail "window capture before recovery failed"
        file "$WORK/before.png" | grep -q "PNG image data" \
            || smoke_fail "window capture before recovery not a PNG"
    else
        echo "wltop listed no toplevel, skip capture-across-recovery segment" >&2
    fi
else
    echo "grim/file/wltop/client unavailable, skip capture-across-recovery segment" >&2
fi

w gpu_reset | jq -e '.ok == true' >/dev/null || smoke_fail "gpu_reset not scheduled"
wait_recoveries 1 || smoke_fail "recovery did not complete exactly once"
w ping | jq -e '.ok == true' >/dev/null || smoke_fail "compositor died after recovery"
w get_tree | jq -e '.ok == true and (.outputs | length) == 1' >/dev/null \
    || smoke_fail "get_tree broken after recovery"

if [ -n "$identifier" ]; then
    echo "== window capture after recovery (reuses cached source) =="
    grim -T "$identifier" "$WORK/after.png" \
        || smoke_fail "window capture after recovery failed"
    file "$WORK/after.png" | grep -q "PNG image data" \
        || smoke_fail "window capture after recovery not a PNG"
    w ping | jq -e '.ok == true' >/dev/null \
        || smoke_fail "compositor died on capture after recovery"
fi

echo "== second gpu_reset recovers again (listener re-armed) =="
w gpu_reset | jq -e '.ok == true' >/dev/null || smoke_fail "second gpu_reset not scheduled"
wait_recoveries 2 || smoke_fail "second recovery did not complete"
w self_check | jq -e '.ok == true' >/dev/null || smoke_fail "self_check after recovery"

echo "gpu_reset smoke ok"
