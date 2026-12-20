#!/usr/bin/env sh
# xdg-toplevel-icon-v1 端到端冒烟：
#   1. 验证客户端收到 preferred icon sizes (16,20,24,32,48) + done；
#   2. 客户端设置 #ff00ff 图标 buffer 后，wctl get_tree 显示
#      icon.source == "client_buffer" && icon.client_buffers == 1，
#      且 SSD 标题栏图标区域实际渲染出 #ff00ff；
#   3. 客户端 set_icon(NULL) 后，icon.source 回退到 fallback/desktop，
#      标题栏图标区域不再是纯 #ff00ff。
#
# 用法: sh run_icon_smoke.sh <woodland> <wctl> <icon_probe>
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init icon

BIN="${1:-./build/src/woodland}"
WCTL="${2:-./build/src/wctl/wctl}"
PROBE="${3-./build/tests/icon_probe}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
[ -n "$PROBE" ] && [ -x "$PROBE" ] || { echo "icon_probe unavailable, skip icon smoke" >&2; exit 77; }
command -v jq >/dev/null 2>&1 || { echo "jq not found, skip icon smoke" >&2; exit 77; }

unset WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d)"
export XDG_CONFIG_HOME="$XDG_RUNTIME_DIR/config"
export HOME="$XDG_RUNTIME_DIR"
mkdir -p "$XDG_CONFIG_HOME/woodland"
printf '[animation]\nenabled = false\n' > "$XDG_CONFIG_HOME/woodland/config.toml"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"
PROBE_LOG="$XDG_RUNTIME_DIR/probe.log"
probe_pid=""

smoke_cleanup() {
    smoke_stop_pid "$probe_pid" 10
    probe_pid=""
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR"
}

smoke_start_compositor --debug-ctl --self-check --trace

"$PROBE" --color ff00ff --icon-size 24 --clear-after-ms 1500 --hold 8000 \
    >"$PROBE_LOG" 2>&1 &
probe_pid=$!

MAP_RES="$("$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.icon-probe)" \
    || smoke_fail "wait view_mapped failed: ${MAP_RES:-}"

# 等待探针打印 READY
i=0
while [ "$i" -lt 50 ]; do
    if grep -q '^READY ' "$PROBE_LOG" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    sleep 0.1
done
READY_LINE="$(grep '^READY ' "$PROBE_LOG" || true)"
[ "$READY_LINE" = "READY sizes=16,20,24,32,48 done=1" ] \
    || smoke_fail "unexpected READY line: '${READY_LINE}'"

TREE="$("$WCTL" -s "$SOCK" get_tree)" || smoke_fail "get_tree failed"
echo "$TREE" | jq -e '.views[0].icon.source == "client_buffer" and .views[0].icon.client_buffers == 1' >/dev/null \
    || smoke_fail "expected client_buffer icon in get_tree: $(echo "$TREE" | jq -c '.views[0].icon')"

outer_x="$(echo "$TREE" | jq -r '.views[0].outer[0]')"
outer_y="$(echo "$TREE" | jq -r '.views[0].outer[1]')"
border_l="$(echo "$TREE" | jq -r '.views[0].ssd.margins[0]')"
margin_t="$(echo "$TREE" | jq -r '.views[0].ssd.margins[1]')"
th=$((margin_t - border_l))
icon_size=$((th - 12))
if [ "$icon_size" -gt 24 ]; then icon_size=24; fi
if [ "$icon_size" -lt 16 ]; then icon_size=16; fi
icon_x=$((outer_x + border_l + 8))
icon_y=$((outer_y + border_l + (th - icon_size) / 2))

# 触发一次重绘等待确保合成器输出了带客户端图标的新帧
SC_SET="$("$WCTL" -s "$SOCK" screenshot --region "${icon_x},${icon_y},${icon_size},${icon_size}" --expect '#ff00ff')" \
    || smoke_fail "screenshot on client icon failed: ${SC_SET:-}"
echo "$SC_SET" | jq -e '.ok == true and .match.ratio_milli == 1000 and .center.hex == "#ff00ff"' >/dev/null \
    || smoke_fail "SSD titlebar icon region did not match #ff00ff: $SC_SET"

# 等待探针清除图标
i=0
while [ "$i" -lt 50 ]; do
    if grep -q '^CLEARED$' "$PROBE_LOG" 2>/dev/null; then
        break
    fi
    i=$((i + 1))
    sleep 0.1
done
grep -q '^CLEARED$' "$PROBE_LOG" || smoke_fail "probe never printed CLEARED"

# 校验已回退
TREE2="$("$WCTL" -s "$SOCK" get_tree)" || smoke_fail "get_tree after clear failed"
echo "$TREE2" | jq -e '(.views[0].icon.source == "fallback" or .views[0].icon.source == "desktop") and .views[0].icon.client_buffers == 0' >/dev/null \
    || smoke_fail "expected fallback/desktop after clear: $(echo "$TREE2" | jq -c '.views[0].icon')"

SC_CLR="$("$WCTL" -s "$SOCK" screenshot --region "${icon_x},${icon_y},${icon_size},${icon_size}" --expect '#ff00ff')" \
    || smoke_fail "screenshot after clear failed: ${SC_CLR:-}"
echo "$SC_CLR" | jq -e '.ok == true and .match.ratio_milli < 500' >/dev/null \
    || smoke_fail "SSD titlebar icon region still matches #ff00ff after clear: $SC_CLR"

echo "icon smoke OK"
