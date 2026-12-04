#!/usr/bin/env sh
# 显示桌面（show-desktop）冒烟：用真实 xdg 客户端验证
#   1. 只藏当前工作区的普通窗口，藏完屏幕像素确实变回桌面；
#   2. 还原只拉起"本次藏的"，用户自己最小化的窗口不被顺手恢复；
#   3. 单个恢复会立即退出模式，下次 toggle 藏起已恢复的窗口而不是弹起其余最小化窗口；
#   4. 焦点回到藏之前那个窗口；
#   5. 新窗口出现 / 切工作区会自动退出该模式；
#   6. wctl 与 treeland-compositor-action(15) 两个入口都到达同一份状态。
#
# 用法: sh run_show_desktop_smoke.sh <woodland> <simple_ssd> <action_probe> <wctl>
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init show_desktop

BIN="${1:-./build/src/woodland}"
CLIENT="${2:-./build/tests/simple_ssd}"
PROBE="${3:-./build/tests/action_probe}"
WCTL="${4:-./build/src/wctl/wctl}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$CLIENT" ] || { echo "client not found: $CLIENT" >&2; exit 125; }
[ -x "$PROBE" ] || { echo "action_probe not found: $PROBE" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
command -v jq >/dev/null 2>&1 || { echo "jq not found, skip show-desktop smoke" >&2; exit 77; }

unset WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d)"
export XDG_CONFIG_HOME="$XDG_RUNTIME_DIR/config"
export XDG_DATA_HOME="$XDG_RUNTIME_DIR/data"
mkdir -p "$XDG_CONFIG_HOME/woodland" "$XDG_DATA_HOME"

export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1
SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"

client1=""
client2=""
third=""
smoke_cleanup() {
    smoke_stop_pid "$third" 10
    smoke_stop_pid "$client2" 10
    smoke_stop_pid "$client1" 10
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR"
}

smoke_start_compositor --debug-ctl --self-check --trace

wctl_cmd() {
    "$WCTL" -s "$SOCK" -t 3000 "$@"
}
tree() {
    wctl_cmd get_tree || smoke_fail "get_tree failed"
}
# 单个窗口的字段断言：hidden/minimized 是这条用例的全部证据
expect_view() {
    _id="$1" _min="$2" _tree="$(tree)"
    printf '%s' "$_tree" | jq -e --argjson id "$_id" --argjson min "$_min" \
        '[.views[] | select(.id == $id) | .minimized] == [$min]' >/dev/null \
        || smoke_fail "view $_id minimized != $_min: $_tree"
}

"$CLIENT" --title desk-one >"$XDG_RUNTIME_DIR/client1.log" 2>&1 &
client1=$!
wctl_cmd wait view_count count=1 >/dev/null || smoke_fail "first client never mapped"

"$CLIENT" --title desk-two >"$XDG_RUNTIME_DIR/client2.log" 2>&1 &
client2=$!
wctl_cmd wait view_count count=2 >/dev/null || smoke_fail "second client never mapped"

ID1="$(tree | jq '.views[] | select(.title == "desk-one") | .id')"
ID2="$(tree | jq '.views[] | select(.title == "desk-two") | .id')"
[ -n "$ID1" ] && [ -n "$ID2" ] || smoke_fail "clients did not report titles"
FOCUS="$(tree | jq '.focus.view')"
[ "$FOCUS" = "$ID2" ] || smoke_fail "expected newest window focused, got $FOCUS"

# 采样窗口内容中心：藏起来之后这里应回到桌面（壁纸/背景）颜色
PX="$(tree | jq ".views[] | select(.id == $ID2) | .outer[0] + ((.outer[2] / 2) | floor)")"
PY="$(tree | jq ".views[] | select(.id == $ID2) | .outer[1] + ((.outer[3] / 2) | floor)")"
sample() {
    wctl_cmd pixel "$PX" "$PY" | jq -r '.hex' || smoke_fail "pixel sample failed"
}

# 未处于显示桌面时 off：如实报 not active
wctl_cmd show_desktop off | jq -e '.ok == false and (.error | contains("not active"))' >/dev/null \
    || smoke_fail "inactive 'show_desktop off' must report not active"

BEFORE="$(sample)"
echo "== 显示桌面（wctl 入口）=="
wctl_cmd show_desktop on | jq -e '.ok == true' >/dev/null || smoke_fail "show_desktop on failed"
T="$(tree)"
printf '%s' "$T" | jq -e --argjson f "$ID2" \
    '.show_desktop.active == true
     and .show_desktop.hidden_count == 2
     and .show_desktop.restore_focus == $f' >/dev/null \
    || smoke_fail "unexpected state after show: $T"
expect_view "$ID1" true
expect_view "$ID2" true
AFTER="$(sample)"
[ "$AFTER" != "$BEFORE" ] || smoke_fail "desktop still shows the window pixel ($AFTER)"

# 已经处于该模式时再 on：如实报错，不假装成功
wctl_cmd show_desktop on | jq -e '.ok == false and (.error | contains("already active"))' >/dev/null \
    || smoke_fail "repeated 'show_desktop on' must report already active"

echo "== 还原并回到原焦点 =="
wctl_cmd show_desktop off | jq -e '.ok == true' >/dev/null || smoke_fail "show_desktop off failed"
T="$(tree)"
printf '%s' "$T" | jq -e --argjson id2 "$ID2" \
    '.show_desktop.active == false
     and .show_desktop.hidden_count == 0
     and .show_desktop.restore_focus == 0
     and .focus.view == $id2' >/dev/null \
    || smoke_fail "unexpected state after restore: $T"
expect_view "$ID1" false
expect_view "$ID2" false
[ "$(sample)" = "$BEFORE" ] || smoke_fail "window content did not come back"

echo "== 只还原本次藏的：手动最小化的窗口保持最小化 =="
wctl_cmd minimize "$ID1" 1 | jq -e '.ok == true' >/dev/null || smoke_fail "manual minimize failed"
wctl_cmd show_desktop toggle | jq -e '.ok == true' >/dev/null || smoke_fail "toggle(hide) failed"
T="$(tree)"
printf '%s' "$T" | jq -e '.show_desktop.active == true and .show_desktop.hidden_count == 1' >/dev/null \
    || smoke_fail "already-minimized window must not be counted as hidden: $T"
# 用户单独恢复被藏的那个：模式立刻收尾
wctl_cmd minimize "$ID2" 0 | jq -e '.ok == true' >/dev/null || smoke_fail "single restore failed"
T="$(tree)"
printf '%s' "$T" | jq -e '.show_desktop.active == false and .show_desktop.hidden_count == 0' >/dev/null \
    || smoke_fail "single restore did not finish show-desktop: $T"
expect_view "$ID1" true
wctl_cmd minimize "$ID1" 0 | jq -e '.ok == true' >/dev/null || smoke_fail "cleanup restore failed"
expect_view "$ID1" false

echo "== 多窗口部分恢复：退出模式且其余保持最小化 =="
wctl_cmd show_desktop on | jq -e '.ok == true' >/dev/null || smoke_fail "show before partial restore failed"
wctl_cmd minimize "$ID2" 0 | jq -e '.ok == true' >/dev/null || smoke_fail "partial restore failed"
T="$(tree)"
printf '%s' "$T" | jq -e '.show_desktop.active == false and .show_desktop.hidden_count == 0' >/dev/null \
    || smoke_fail "partial restore must end show-desktop: $T"
expect_view "$ID1" true
expect_view "$ID2" false
# 再次 toggle 应藏起桌面上的 ID2，而不把 ID1 拉起
wctl_cmd show_desktop toggle | jq -e '.ok == true' >/dev/null || smoke_fail "toggle after partial restore failed"
T="$(tree)"
printf '%s' "$T" | jq -e '.show_desktop.active == true and .show_desktop.hidden_count == 1' >/dev/null \
    || smoke_fail "unexpected state on toggle after partial restore: $T"
wctl_cmd show_desktop off | jq -e '.ok == true' >/dev/null || smoke_fail "restore after partial restore failed"
expect_view "$ID1" true
expect_view "$ID2" false
wctl_cmd minimize "$ID1" 0 | jq -e '.ok == true' >/dev/null || smoke_fail "restore ID1 failed"
expect_view "$ID1" false

echo "== 新窗口出现自动退出 =="
wctl_cmd show_desktop on | jq -e '.ok == true' >/dev/null || smoke_fail "show before new window failed"
"$CLIENT" --title desk-three >"$XDG_RUNTIME_DIR/client3.log" 2>&1 &
third=$!
wctl_cmd wait view_count count=3 >/dev/null || smoke_fail "third client never mapped"
T="$(tree)"
printf '%s' "$T" | jq -e '.show_desktop.active == false and .show_desktop.hidden_count == 0' >/dev/null \
    || smoke_fail "mapping a new window must end show-desktop: $T"
ID3="$(printf '%s' "$T" | jq '.views[] | select(.title == "desk-three") | .id')"
printf '%s' "$T" | jq -e --argjson id3 "$ID3" '.focus.view == $id3' >/dev/null \
    || smoke_fail "new window should keep focus: $T"
expect_view "$ID1" true
expect_view "$ID2" true
smoke_stop_pid "$third" 10
third=""
wctl_cmd wait view_count count=2 >/dev/null || smoke_fail "third client did not unmap"
wctl_cmd minimize "$ID1" 0 | jq -e '.ok == true' >/dev/null || smoke_fail "restore ID1 after new window failed"
wctl_cmd minimize "$ID2" 0 | jq -e '.ok == true' >/dev/null || smoke_fail "restore ID2 after new window failed"

echo "== 切工作区自动退出 =="
wctl_cmd show_desktop on | jq -e '.ok == true' >/dev/null || smoke_fail "show before workspace switch failed"
wctl_cmd workspace 2 | jq -e '.ok == true' >/dev/null || smoke_fail "workspace switch failed"
T="$(tree)"
printf '%s' "$T" | jq -e '.show_desktop.active == false and .show_desktop.hidden_count == 0' >/dev/null \
    || smoke_fail "workspace switch must end show-desktop: $T"
expect_view "$ID1" false
expect_view "$ID2" false
wctl_cmd workspace 1 | jq -e '.ok == true' >/dev/null || smoke_fail "workspace switch back failed"

echo "== 协议入口（treeland-compositor-action 15）=="
"$PROBE" --trigger 15 || smoke_fail "trigger show_desktop failed"
T="$(tree)"
printf '%s' "$T" | jq -e '.show_desktop.active == true and .compositor_action.last_outcome == "show_desktop"' >/dev/null \
    || smoke_fail "protocol show_desktop did not take effect: $T"
"$PROBE" --trigger 15 || smoke_fail "trigger show_desktop(restore) failed"
T="$(tree)"
printf '%s' "$T" | jq -e '.show_desktop.active == false' >/dev/null \
    || smoke_fail "protocol show_desktop did not restore: $T"

CHECK="$(wctl_cmd self_check)" || smoke_fail "self_check failed"
printf '%s' "$CHECK" | jq -e '.ok == true and .failures == 0' >/dev/null \
    || smoke_fail "self_check broken after show-desktop: $CHECK"

echo "show-desktop smoke passed"
