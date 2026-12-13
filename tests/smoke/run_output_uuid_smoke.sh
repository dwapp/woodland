#!/usr/bin/env sh
# treeland-output-uuid 冒烟：双 headless 输出下断言
#   1. 探针经 wl_output 与 head 两个入口取到的 uuid 集合一致、格式合法、互不相同；
#   2. wctl get_tree 的 outputs[].uuid 与探针结果一致（协议面与内部状态对得上）；
#   3. 重启合成器（同一 XDG_CONFIG_HOME）后 uuid 集合不变（output-uuids.json 持久化）。
#
# 用法: sh run_output_uuid_smoke.sh <woodland 二进制> <output_uuid_probe> <wctl>
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init output_uuid

BIN="${1:-./build/src/woodland}"
PROBE="${2:-./build/tests/output_uuid_probe}"
WCTL="${3:-./build/src/wctl/wctl}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$PROBE" ] || { echo "probe not built: $PROBE" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
command -v jq >/dev/null 2>&1 || { echo "jq not found, skip output-uuid smoke" >&2; exit 77; }

unset WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d)"
export XDG_CONFIG_HOME="$XDG_RUNTIME_DIR/config"
mkdir -p "$XDG_CONFIG_HOME"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=2

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"

smoke_cleanup() {
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR"
}

run_probe() {
    "$PROBE" 2>"$XDG_RUNTIME_DIR/probe.err" | grep '^UUID ' | awk '{print $2}' | sort
}

smoke_start_compositor --self-check --trace

first="$(run_probe)" || smoke_fail "probe failed on first run: $(cat "$XDG_RUNTIME_DIR/probe.err")"
[ -n "$first" ] || smoke_fail "probe printed no uuids on first run"
count="$(printf '%s\n' "$first" | wc -l)"
[ "$count" -eq 2 ] || smoke_fail "expected 2 uuids, got $count: $first"

# wctl 侧的 uuid 集合必须与探针一致
wctl_uuids="$("$WCTL" -s "$SOCK" -t 5000 get_tree | jq -r '.outputs[].uuid' | sort)"
[ "$wctl_uuids" = "$first" ] || smoke_fail "wctl uuids differ from probe: wctl=$wctl_uuids probe=$first"

# 重启后 uuid 必须稳住（output-uuids.json 已落盘）
smoke_stop_compositor
smoke_start_compositor --self-check --trace

second="$(run_probe)" || smoke_fail "probe failed after restart: $(cat "$XDG_RUNTIME_DIR/probe.err")"
[ "$second" = "$first" ] || smoke_fail "uuids changed across restart: before=$first after=$second"

echo "output-uuid smoke ok: $first"
