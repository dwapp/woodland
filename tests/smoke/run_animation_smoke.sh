#!/usr/bin/env sh
# SPDX-License-Identifier: GPL-2.0-only
# 窗口动画冒烟：开窗淡入、位置补间、最小化/还原淡出淡入。
#   1. [animation] 开启、淡入拉长到 600ms：map 之后立刻采样，客户端画面还没出现
#      （alpha≈0，读到的是背景色）
#   2. 轮询等待：像素最终收敛为客户端颜色（淡入结束，alpha 回到 1）
#   3. self_check 通过、合成器仍在应答
#
# 不去抓"中途半透明帧"：headless 下 frame 调度时序不稳，会引入偶发失败；
# 两端确定的端点 + 单元测试里的补间曲线断言已足够锚定行为。
#
# 用法: sh run_animation_smoke.sh <woodland> <wctl> <simple_ssd>
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init animation

BIN="${1:-./build/src/woodland}"
WCTL="${2:-./build/src/wctl/wctl}"
CLIENT="${3:-./build/tests/simple_ssd}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
[ -x "$CLIENT" ] || { echo "client not found: $CLIENT" >&2; exit 125; }
command -v jq >/dev/null 2>&1 || { echo "jq not found, skip animation smoke" >&2; exit 77; }

unset WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d)"
export XDG_CONFIG_HOME="$XDG_RUNTIME_DIR/config"
export HOME="$XDG_RUNTIME_DIR"
mkdir -p "$XDG_CONFIG_HOME/woodland"
# 淡入拉到 600ms，给采样留出足够宽的窗口
printf '[animation]\nenabled = true\n[animation.open]\nenabled = true\nduration_ms = 600\n[animation.geometry]\nenabled = true\nduration_ms = 600\n[animation.close]\nenabled = true\nduration_ms = 600\n' \
    > "$XDG_CONFIG_HOME/woodland/config.toml"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"
client_pid=""

smoke_cleanup() {
    smoke_stop_pid "$client_pid" 10
    client_pid=""
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR"
}

smoke_start_compositor --debug-ctl --self-check --trace

"$CLIENT" --close-on-request >"$XDG_RUNTIME_DIR/client.log" 2>&1 &
client_pid=$!

echo "== 1. wait view_mapped =="
MAP_RES="$("$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.simple-ssd)" \
    || smoke_fail "wait view_mapped failed: ${MAP_RES:-}"
echo "$MAP_RES" | jq -e '.ok == true and .matched == true' >/dev/null \
    || smoke_fail "unexpected wait view_mapped result: $MAP_RES"

TREE="$("$WCTL" -s "$SOCK" get_tree)" || smoke_fail "get_tree failed"
content_x="$(echo "$TREE" | jq -r '.views[0].content[0]')"
content_y="$(echo "$TREE" | jq -r '.views[0].content[1]')"

echo "== 2. right after map: client content not yet visible (fading in) =="
PX_EARLY="$("$WCTL" -s "$SOCK" pixel "$((content_x + 125))" "$((content_y + 125))")" \
    || smoke_fail "early pixel failed: ${PX_EARLY:-}"
if [ "$(echo "$PX_EARLY" | jq -r '.hex')" = "#333333" ]; then
    smoke_fail "client already fully opaque right after map; fade-in not running: $PX_EARLY"
fi

echo "== 3. fade-in converges to the client colour =="
_i=0
while :; do
    PX_LATE="$("$WCTL" -s "$SOCK" pixel "$((content_x + 125))" "$((content_y + 125))" 2>&1 || true)"
    if [ "$(echo "$PX_LATE" | jq -r '.hex // empty' 2>/dev/null)" = "#333333" ]; then
        break
    fi
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "fade-in never converged to #333333: $PX_LATE"
    sleep 0.05
done

echo "== 4. maximize: logical geometry jumps, rendering slides =="
ID="$("$WCTL" -s "$SOCK" get_tree | jq -r '.views[0].id')"
"$WCTL" -s "$SOCK" maximize "$ID" 1 | jq -e '.ok == true' >/dev/null || smoke_fail "maximize failed"
TREE2="$("$WCTL" -s "$SOCK" get_tree)" || smoke_fail "get_tree after maximize failed"
echo "$TREE2" | jq -e '.views[0].maximized == true' >/dev/null || smoke_fail "not maximized"
# 逻辑几何立刻是目标值（§4.2）；动画期间 self_check 不能报错位
"$WCTL" -s "$SOCK" self_check | jq -e '.ok == true' >/dev/null \
    || smoke_fail "self_check failed during geometry animation"
mx="$(echo "$TREE2" | jq -r '.views[0].content[0]')"
my="$(echo "$TREE2" | jq -r '.views[0].content[1]')"
PX_G="$("$WCTL" -s "$SOCK" pixel "$((mx + 5))" "$((my + 5))")" || smoke_fail "pixel failed: ${PX_G:-}"
if [ "$(echo "$PX_G" | jq -r '.hex')" = "#333333" ]; then
    smoke_fail "window already at target right after maximize; geometry tween not running: $PX_G"
fi
_i=0
while :; do
    PX_G="$("$WCTL" -s "$SOCK" pixel "$((mx + 5))" "$((my + 5))" 2>&1 || true)"
    [ "$(echo "$PX_G" | jq -r '.hex // empty' 2>/dev/null)" = "#333333" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "geometry tween never reached target: $PX_G"
    sleep 0.05
done

# 像素到位不代表 tween 结束：先等最大化的偏移归零，否则残留偏移会让还原断言假通过
_i=0
while :; do
    OFF="$("$WCTL" -s "$SOCK" get_tree | jq -c '.views[0].anim_offset')"
    [ "$OFF" = "[0,0]" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "maximize tween never settled: $OFF"
    sleep 0.05
done

echo "== 5. unmaximize: restore also slides =="
"$WCTL" -s "$SOCK" maximize "$ID" 0 | jq -e '.ok == true' >/dev/null || smoke_fail "unmaximize failed"
TREE3="$("$WCTL" -s "$SOCK" get_tree)" || smoke_fail "get_tree after restore failed"
echo "$TREE3" | jq -e '.views[0].maximized == false' >/dev/null || smoke_fail "not restored"
"$WCTL" -s "$SOCK" self_check | jq -e '.ok == true' >/dev/null \
    || smoke_fail "self_check failed during restore animation"
rx="$(echo "$TREE3" | jq -r '.views[0].content[0]')"
ry="$(echo "$TREE3" | jq -r '.views[0].content[1]')"
PX_R="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))")" || smoke_fail "pixel failed: ${PX_R:-}"
# 还原后目标点被最大化窗口盖着，像素不能区分；直接断言渲染偏移非零后收敛到 0
echo "$TREE3" | jq -e '.views[0].anim_offset != [0,0]' >/dev/null \
    || smoke_fail "restore tween not running: $(echo "$TREE3" | jq -c '.views[0].anim_offset')"
_i=0
while :; do
    OFF="$("$WCTL" -s "$SOCK" get_tree | jq -c '.views[0].anim_offset')"
    [ "$OFF" = "[0,0]" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "restore tween never settled: $OFF"
    sleep 0.05
done

echo "== 6. minimize: window stays visible while fading out, then hides =="
"$WCTL" -s "$SOCK" minimize "$ID" 1 | jq -e '.ok == true' >/dev/null || smoke_fail "minimize failed"
_i=0
while :; do
    PX_M="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))" 2>&1 || true)"
    [ "$(echo "$PX_M" | jq -r '.hex // empty' 2>/dev/null)" != "#333333" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "minimized window never disappeared: $PX_M"
    sleep 0.05
done

echo "== 7. restore: fades back in =="
"$WCTL" -s "$SOCK" minimize "$ID" 0 | jq -e '.ok == true' >/dev/null || smoke_fail "restore failed"
_i=0
while :; do
    PX_M="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))" 2>&1 || true)"
    [ "$(echo "$PX_M" | jq -r '.hex // empty' 2>/dev/null)" = "#333333" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "restored window never became opaque: $PX_M"
    sleep 0.05
done

echo "== 8. show_desktop under a still pointer: no focus left on the hidden window =="
"$WCTL" -s "$SOCK" pointer_move "$((rx + 125))" "$((ry + 125))" | jq -e '.ok == true' >/dev/null \
    || smoke_fail "pointer_move failed"
"$WCTL" -s "$SOCK" get_focus | jq -e --argjson id "$ID" '.pointer_view == $id' >/dev/null \
    || smoke_fail "pointer focus did not land on the window"
"$WCTL" -s "$SOCK" show_desktop on | jq -e '.ok == true' >/dev/null || smoke_fail "show_desktop on failed"
_i=0
while :; do
    PX_M="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))" 2>&1 || true)"
    [ "$(echo "$PX_M" | jq -r '.hex // empty' 2>/dev/null)" != "#333333" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "show_desktop window never disappeared: $PX_M"
    sleep 0.05
done
# 淡出结束后窗口已隐藏：静止光标下不能还把指针焦点留给它
_i=0
while :; do
    "$WCTL" -s "$SOCK" get_focus | jq -e '.pointer_view == null' >/dev/null && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "pointer focus stuck on hidden window"
    sleep 0.05
done
"$WCTL" -s "$SOCK" show_desktop off | jq -e '.ok == true' >/dev/null || smoke_fail "show_desktop off failed"
_i=0
while :; do
    PX_M="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))" 2>&1 || true)"
    [ "$(echo "$PX_M" | jq -r '.hex // empty' 2>/dev/null)" = "#333333" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "show_desktop restored window never became opaque: $PX_M"
    sleep 0.05
done

echo "== 9. close: snapshot fades out after the view is gone =="
"$WCTL" -s "$SOCK" close "$ID" | jq -e '.ok == true' >/dev/null || smoke_fail "close failed"
_i=0
while :; do
    "$WCTL" -s "$SOCK" get_tree | jq -e '.views | length == 0' >/dev/null && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "view never disappeared after close"
    sleep 0.02
done
# 逻辑上窗口已不存在，但快照还在淡出：此刻采样应还不是背景色
PX_C="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))")" || smoke_fail "pixel failed: ${PX_C:-}"
CLOSE_FIRST="$(echo "$PX_C" | jq -r '.hex')"
_i=0
while :; do
    PX_C="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))" 2>&1 || true)"
    BG="$(echo "$PX_C" | jq -r '.hex // empty' 2>/dev/null)"
    # 淡出结束的标志：连续两次读数一致且不再是窗口色
    sleep 0.1
    PX_C2="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))" 2>&1 || true)"
    [ "$BG" = "$(echo "$PX_C2" | jq -r '.hex // empty' 2>/dev/null)" ] && [ "$BG" != "#333333" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 50 ] || smoke_fail "fade-out never settled: $PX_C2"
done
[ "$CLOSE_FIRST" != "$BG" ] || smoke_fail "no snapshot frame after close (first=$CLOSE_FIRST bg=$BG)"

echo "== 10. invariants =="
"$WCTL" -s "$SOCK" self_check | jq -e '.ok == true' >/dev/null \
    || smoke_fail "self_check failed after fade-in"
"$WCTL" -s "$SOCK" ping | jq -e '.ok == true' >/dev/null \
    || smoke_fail "compositor stopped answering"

echo "OK"
