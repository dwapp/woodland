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
# 淡入拉到 600ms，给采样留出足够宽的窗口；同时打开阴影以验证局部 damage 下无残影
printf '[effects]\nshadow = true\n[animation]\nenabled = true\n[animation.open]\nenabled = true\nduration_ms = 600\n[animation.geometry]\nenabled = true\nduration_ms = 600\n[animation.close]\nenabled = true\nduration_ms = 600\n' \
    > "$XDG_CONFIG_HOME/woodland/config.toml"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"
client_pid=""
mono_a_pid=""
mono_b_pid=""

smoke_cleanup() {
    smoke_stop_pid "$mono_b_pid" 10
    mono_b_pid=""
    smoke_stop_pid "$mono_a_pid" 10
    mono_a_pid=""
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
outer_x="$(echo "$TREE" | jq -r '.views[0].outer[0]')"
border_hex="$(echo "$TREE" | jq -r '.views[0].ssd.palette.border_active')"
BG_INIT="$("$WCTL" -s "$SOCK" pixel 5 5 | jq -r '.hex')" || smoke_fail "bg pixel failed"

echo "== 2. right after map: client content and SSD border not yet opaque (fading in) =="
PX_EARLY="$("$WCTL" -s "$SOCK" pixel "$((content_x + 125))" "$((content_y + 125))")" \
    || smoke_fail "early pixel failed: ${PX_EARLY:-}"
if [ "$(echo "$PX_EARLY" | jq -r '.hex')" = "#333333" ]; then
    smoke_fail "client already fully opaque right after map; fade-in not running: $PX_EARLY"
fi
if [ "$outer_x" -lt "$content_x" ]; then
    PX_B_EARLY="$("$WCTL" -s "$SOCK" pixel "$outer_x" "$((content_y + 125))")" \
        || smoke_fail "early border pixel failed: ${PX_B_EARLY:-}"
    if [ "$(echo "$PX_B_EARLY" | jq -r '.hex')" = "$border_hex" ]; then
        smoke_fail "SSD border already fully opaque right after map: $PX_B_EARLY"
    fi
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
# simple_ssd 固定提交 250x250 buffer：anim_offset 因整除截断会早于 600ms 归零，
# 这里轮询确认 resize 补间也真正结束并复位（不再继续拉伸铺满输出）
_i=0
while :; do
    PX_STRETCH="$("$WCTL" -s "$SOCK" pixel "$((mx + 400))" "$((my + 200))" 2>&1 || true)"
    [ "$(echo "$PX_STRETCH" | jq -r '.hex // empty' 2>/dev/null)" != "#333333" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "client stayed stretched after resize tween finished: $PX_STRETCH"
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
# 局部 damage 下旧最大化区域不能留下残影（等待 resize 补间也收尾）
_i=0
while :; do
    PX_OLD="$("$WCTL" -s "$SOCK" pixel "$((mx + 5))" "$((my + 5))" 2>&1 || true)"
    [ "$(echo "$PX_OLD" | jq -r '.hex // empty' 2>/dev/null)" = "$BG_INIT" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "stale pixels left after unmaximize: $PX_OLD (bg=$BG_INIT)"
    sleep 0.05
done

echo "== 6. minimize: window and SSD border fade out, then hide =="
outer_x_r="$(echo "$TREE3" | jq -r '.views[0].outer[0]')"
"$WCTL" -s "$SOCK" minimize "$ID" 1 | jq -e '.ok == true' >/dev/null || smoke_fail "minimize failed"
_i=0
while :; do
    PX_M="$("$WCTL" -s "$SOCK" pixel "$((rx + 125))" "$((ry + 125))" 2>&1 || true)"
    [ "$(echo "$PX_M" | jq -r '.hex // empty' 2>/dev/null)" = "$BG_INIT" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "minimized window never cleared to $BG_INIT: $PX_M"
    sleep 0.05
done
if [ "$outer_x_r" -lt "$rx" ]; then
    _i=0
    while :; do
        PX_BM="$("$WCTL" -s "$SOCK" pixel "$outer_x_r" "$((ry + 125))" 2>&1 || true)"
        [ "$(echo "$PX_BM" | jq -r '.hex // empty' 2>/dev/null)" = "$BG_INIT" ] && break
        _i=$((_i + 1))
        [ "$_i" -lt 100 ] || smoke_fail "SSD border residue after minimize: $PX_BM (bg=$BG_INIT)"
        sleep 0.05
    done
fi
if [ "$outer_x_r" -ge 8 ]; then
    _i=0
    while :; do
        PX_SH="$("$WCTL" -s "$SOCK" pixel "$((outer_x_r - 8))" "$((ry + 125))" 2>&1 || true)"
        [ "$(echo "$PX_SH" | jq -r '.hex // empty' 2>/dev/null)" = "$BG_INIT" ] && break
        _i=$((_i + 1))
        [ "$_i" -lt 100 ] || smoke_fail "shadow residue outside window after minimize: $PX_SH (bg=$BG_INIT)"
        sleep 0.05
    done
fi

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
if [ "$outer_x_r" -lt "$rx" ]; then
    _i=0
    while :; do
        PX_BR="$("$WCTL" -s "$SOCK" pixel "$outer_x_r" "$((ry + 125))" 2>&1 || true)"
        [ "$(echo "$PX_BR" | jq -r '.hex // empty' 2>/dev/null)" = "$border_hex" ] && break
        _i=$((_i + 1))
        [ "$_i" -lt 100 ] || smoke_fail "SSD border never restored to $border_hex: $PX_BR"
        sleep 0.05
    done
fi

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

echo "== 10. monocle close: snapshot stays above incoming tile =="
"$WCTL" -s "$SOCK" layout monocle | jq -e '.ok == true' >/dev/null || smoke_fail "layout monocle failed"
"$CLIENT" --close-on-request --app-id org.woodland.mono-a --color 22aa22 >"$XDG_RUNTIME_DIR/mono_a.log" 2>&1 &
mono_a_pid=$!
MAP_A="$("$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.mono-a)" \
    || smoke_fail "wait mono-a failed: ${MAP_A:-}"
echo "$MAP_A" | jq -e '.ok == true and .matched == true' >/dev/null \
    || smoke_fail "unexpected wait mono-a result: $MAP_A"
TREE_A="$("$WCTL" -s "$SOCK" get_tree)" || smoke_fail "get_tree mono-a failed"
mx="$(echo "$TREE_A" | jq -r '.views[] | select(.app_id == "org.woodland.mono-a") | .content[0]')"
my="$(echo "$TREE_A" | jq -r '.views[] | select(.app_id == "org.woodland.mono-a") | .content[1]')"
_i=0
while :; do
    PX_MA="$("$WCTL" -s "$SOCK" pixel "$((mx + 125))" "$((my + 125))" 2>&1 || true)"
    [ "$(echo "$PX_MA" | jq -r '.hex // empty' 2>/dev/null)" = "#22aa22" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "mono-a never became opaque: $PX_MA"
    sleep 0.05
done

"$CLIENT" --close-on-request --app-id org.woodland.mono-b --color aa2222 >"$XDG_RUNTIME_DIR/mono_b.log" 2>&1 &
mono_b_pid=$!
MAP_B="$("$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.mono-b)" \
    || smoke_fail "wait mono-b failed: ${MAP_B:-}"
echo "$MAP_B" | jq -e '.ok == true and .matched == true' >/dev/null \
    || smoke_fail "unexpected wait mono-b result: $MAP_B"
_i=0
while :; do
    PX_MB="$("$WCTL" -s "$SOCK" pixel "$((mx + 125))" "$((my + 125))" 2>&1 || true)"
    [ "$(echo "$PX_MB" | jq -r '.hex // empty' 2>/dev/null)" = "#aa2222" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "mono-b never became opaque: $PX_MB"
    sleep 0.05
done

TREE_AB="$("$WCTL" -s "$SOCK" get_tree)" || smoke_fail "get_tree mono-ab failed"
ID_A="$(echo "$TREE_AB" | jq -r '.views[] | select(.app_id == "org.woodland.mono-a") | .id')"
ID_B="$(echo "$TREE_AB" | jq -r '.views[] | select(.app_id == "org.woodland.mono-b") | .id')"
"$WCTL" -s "$SOCK" close "$ID_B" | jq -e '.ok == true' >/dev/null || smoke_fail "close mono-b failed"
_i=0
while :; do
    "$WCTL" -s "$SOCK" get_tree | jq -e '.views | length == 1' >/dev/null && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "mono-b never disappeared after close"
    sleep 0.02
done
# 关闭后接替窗口 A 被 monocle 抬升，但 B 的快照必须仍压在 A 之上淡出
PX_MC="$("$WCTL" -s "$SOCK" pixel "$((mx + 125))" "$((my + 125))")" || smoke_fail "pixel failed: ${PX_MC:-}"
MONO_CLOSE_HEX="$(echo "$PX_MC" | jq -r '.hex')"
[ "$MONO_CLOSE_HEX" != "#22aa22" ] \
    || smoke_fail "monocle replacement covered close snapshot immediately: $PX_MC"
_i=0
while :; do
    PX_MC="$("$WCTL" -s "$SOCK" pixel "$((mx + 125))" "$((my + 125))" 2>&1 || true)"
    [ "$(echo "$PX_MC" | jq -r '.hex // empty' 2>/dev/null)" = "#22aa22" ] && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "monocle fade-out never revealed mono-a: $PX_MC"
    sleep 0.05
done
"$WCTL" -s "$SOCK" close "$ID_A" | jq -e '.ok == true' >/dev/null || smoke_fail "close mono-a failed"
_i=0
while :; do
    "$WCTL" -s "$SOCK" get_tree | jq -e '.views | length == 0' >/dev/null && break
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "mono-a never disappeared after close"
    sleep 0.02
done

echo "== 11. invariants =="
"$WCTL" -s "$SOCK" self_check | jq -e '.ok == true' >/dev/null \
    || smoke_fail "self_check failed after fade-in"
"$WCTL" -s "$SOCK" ping | jq -e '.ok == true' >/dev/null \
    || smoke_fail "compositor stopped answering"

echo "OK"
