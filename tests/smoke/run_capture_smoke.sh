#!/usr/bin/env sh
# 端到端验证截图链路：headless woodland + simple_ssd（fallback weston-simple-shm），
# 用自带的 wltop 读窗口列表（ext-foreign-toplevel-list-v1），
# 用 grim 抓整屏（zwlr_screencopy_v1 / ext-image-copy-capture-v1）、
# 区域、以及按 identifier 抓单个窗口（ext-foreign-toplevel-image-capture-source-v1）。
#
# 当 simple_ssd、wctl、python3 均可用时，额外验证：
#   - 独立场景隔离：目标窗口被异色窗口完全遮挡时，录屏仍只含目标窗口原色
#   - 最小化捕获：目标窗口最小化后抓帧不黑屏、不挂起、颜色与尺寸正确
#   - 非活动工作区捕获：切走工作区后抓帧仍正常返回目标窗口内容
#
# 用法:
#   sh run_capture_smoke.sh --basic <woodland> [wltop] [simple_ssd]
#   sh run_capture_smoke.sh --isolation <woodland> [wltop] [wctl] [simple_ssd]
#   （无模式参数时保持兼容：传 >=4 个参数跑 --isolation，否则跑 --basic）
set -eu

MODE=""
case "${1:-}" in
    --basic)
        MODE=basic
        shift
        ;;
    --isolation)
        MODE=isolation
        shift
        ;;
    *)
        if [ "$#" -ge 4 ]; then
            MODE=isolation
        else
            MODE=basic
        fi
        ;;
esac

. "$(dirname "$0")/lib.sh"
if [ "$MODE" = "isolation" ]; then
    smoke_init capture_isolation
else
    smoke_init capture
fi

BIN="${1:-./build/src/woodland}"
WLTOP="${2:-./build/tests/wltop}"
if [ "$MODE" = "isolation" ]; then
    WCTL="${3:-./build/tests/wctl}"
    SIMPLE_SSD="${4:-./build/tests/simple_ssd}"
else
    WCTL=""
    SIMPLE_SSD="${3:-./build/tests/simple_ssd}"
fi
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }

for tool in grim file; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "$tool not found, skip capture smoke" >&2
        exit 77
    }
done
# toplevel 列举客户端：优先用 meson 传进来的仓库自带 wltop；手动调用时允许
# 退回 PATH 里的 wltop，最后才是外部 lswt（兼容旧的调用方式）。
if [ -x "$WLTOP" ]; then
    TOPLEVEL_TOOL="$WLTOP"
elif command -v wltop >/dev/null 2>&1; then
    TOPLEVEL_TOOL="$(command -v wltop)"
elif command -v lswt >/dev/null 2>&1; then
    TOPLEVEL_TOOL="$(command -v lswt)"
else
    echo "wltop (or lswt) not found, skip capture smoke" >&2
    exit 77
fi

if [ "$MODE" = "isolation" ]; then
    if [ -z "$SIMPLE_SSD" ] || [ ! -x "$SIMPLE_SSD" ]; then
        echo "simple_ssd not found, skip capture-isolation smoke" >&2
        exit 77
    fi
    if [ -z "$WCTL" ] || [ ! -x "$WCTL" ]; then
        echo "wctl not found, skip capture-isolation smoke" >&2
        exit 77
    fi
    for tool in jq python3; do
        command -v "$tool" >/dev/null 2>&1 || {
            echo "$tool not found, skip capture-isolation smoke" >&2
            exit 77
        }
    done
    HAVE_ISOLATION=1
    CLIENT_CMD="$SIMPLE_SSD"
    CLIENT_MATCH=org.woodland.cap-target
else
    HAVE_ISOLATION=0
    if [ -n "$SIMPLE_SSD" ] && [ -x "$SIMPLE_SSD" ]; then
        CLIENT_CMD="$SIMPLE_SSD"
        CLIENT_MATCH=org.woodland.simple-ssd
    elif command -v weston-simple-shm >/dev/null 2>&1; then
        CLIENT_CMD=weston-simple-shm
        CLIENT_MATCH=org.freedesktop.weston.simple-shm
    else
        echo "neither simple_ssd nor weston-simple-shm available, skip capture smoke" >&2
        exit 77
    fi
fi

unset WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d)"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1
WORK="$(mktemp -d)"

client_pid=""
cover_pid=""
popup_pid=""
live_popup_pid=""
edge_popup_pid=""

smoke_cleanup() {
    smoke_stop_pid "$edge_popup_pid" 10
    edge_popup_pid=""
    smoke_stop_pid "$live_popup_pid" 10
    live_popup_pid=""
    smoke_stop_pid "$popup_pid" 10
    popup_pid=""
    smoke_stop_pid "$cover_pid" 10
    cover_pid=""
    smoke_stop_pid "$client_pid" 10
    client_pid=""
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR" "$WORK"
}

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"
SMOKE_FLAGS="--debug-ctl"
smoke_start_compositor --debug-ctl
SOCK="$XDG_RUNTIME_DIR/woodland-${WAYLAND_DISPLAY}.sock"

w() { "$WCTL" -s "$SOCK" "$@"; }

png_size() {
    file "$1" | sed -n 's/.*PNG image data, \([0-9][0-9]*\) x \([0-9][0-9]*\),.*/\1 \2/p'
}

wait_identifier() {
    match="$1"
    i=0
    while [ "$i" -lt 50 ]; do
        toplevels="$("$TOPLEVEL_TOOL" -j 2>/dev/null || true)"
        id="$(echo "$toplevels" | python3 -c '
import json, sys
match = sys.argv[1]
try:
    data = json.load(sys.stdin)
except Exception:
    sys.exit(0)
items = data if isinstance(data, list) else data.get("toplevels", [])
for it in items:
    if it.get("app_id") == match:
        print(it.get("identifier", ""))
        break
' "$match" 2>/dev/null || true)"
        if [ -n "$id" ]; then
            printf '%s\n' "$id"
            return 0
        fi
        sleep 0.1; i=$((i+1))
    done
    return 1
}

assert_ppm_pixel_rgb() {
    ppm="$1"
    want_w="$2"
    want_h="$3"
    px="$4"
    py="$5"
    want_hex="$6"
    label="$7"
    python3 - "$ppm" "$want_w" "$want_h" "$px" "$py" "$want_hex" "$label" <<'PY'
import sys

path = sys.argv[1]
want_w, want_h = int(sys.argv[2]), int(sys.argv[3])
px, py = int(sys.argv[4]), int(sys.argv[5])
want_hex = sys.argv[6].lstrip("#")
label = sys.argv[7]
wr, wg, wb = int(want_hex[0:2], 16), int(want_hex[2:4], 16), int(want_hex[4:6], 16)

with open(path, "rb") as f:
    data = f.read()

tokens = []
pos = 0
while len(tokens) < 4:
    while pos < len(data) and data[pos:pos+1].isspace():
        pos += 1
    if data[pos:pos+1] == b"#":
        while pos < len(data) and data[pos:pos+1] != b"\n":
            pos += 1
        continue
    start = pos
    while pos < len(data) and not data[pos:pos+1].isspace():
        pos += 1
    tokens.append(data[start:pos])

if tokens[0] != b"P6":
    sys.exit(f"{label}: expected P6 PPM, got {tokens[0]!r}")
w, h, maxval = int(tokens[1]), int(tokens[2]), int(tokens[3])
if maxval != 255:
    sys.exit(f"{label}: unexpected maxval {maxval}")
if w != want_w or h != want_h:
    sys.exit(f"{label}: size {w}x{h} != expected {want_w}x{want_h}")

pos += 1  # single whitespace after maxval
pixels = data[pos:]
if len(pixels) < w * h * 3:
    sys.exit(f"{label}: truncated PPM payload ({len(pixels)} < {w * h * 3})")

off = (py * w + px) * 3
r, g, b = pixels[off], pixels[off + 1], pixels[off + 2]
tol = 4
if abs(r - wr) > tol or abs(g - wg) > tol or abs(b - wb) > tol:
    sys.exit(f"{label}: pixel ({px},{py}) #{r:02x}{g:02x}{b:02x} != expected #{want_hex} (tol={tol})")
PY
}

assert_ppm_center_rgb() {
    assert_ppm_pixel_rgb "$1" "$2" "$3" "$(( $2 / 2 ))" "$(( $3 / 2 ))" "$4" "$5"
}

# 1) 整屏截图（grim 默认走输出捕获）
grim "$WORK/full.png"
size="$(png_size "$WORK/full.png")"
[ "$size" = "1280 720" ] || {
    echo "full capture size unexpected: '$size' (want 1280 720)" >&2
    exit 1
}

# 2) 区域截图
grim -g "0,0 200x150" "$WORK/region.png"
size="$(png_size "$WORK/region.png")"
[ "$size" = "200 150" ] || {
    echo "region capture size unexpected: '$size' (want 200 150)" >&2
    exit 1
}

if [ "$HAVE_ISOLATION" -eq 0 ]; then
    "$CLIENT_CMD" >"$WORK/client.log" 2>&1 &
    client_pid=$!

    toplevels=""
    i=0
    while [ "$i" -lt 50 ]; do
        toplevels="$("$TOPLEVEL_TOOL" -j 2>/dev/null || true)"
        echo "$toplevels" | grep -q "$CLIENT_MATCH" && break
        sleep 0.1; i=$((i+1))
    done
    echo "$toplevels" | grep -q "$CLIENT_MATCH" || {
        echo "wltop did not list $CLIENT_MATCH toplevel:" >&2
        echo "$toplevels" >&2
        exit 1
    }

    identifier="$(echo "$toplevels" \
        | sed -n 's/.*"identifier": "\([^"]*\)".*/\1/p' | head -1)"
    if [ -z "$identifier" ]; then
        echo "no toplevel identifier in wltop output" >&2
        exit 1
    fi
    grim -T "$identifier" "$WORK/toplevel.png"
    size="$(png_size "$WORK/toplevel.png")"
    if [ -z "$size" ]; then
        echo "toplevel capture did not produce a PNG" >&2
        exit 1
    fi
    tw="${size% *}"
    th="${size#* }"
    [ "$tw" -lt 1280 ] && [ "$th" -lt 720 ] || {
        echo "toplevel capture size unexpected: '$size'" >&2
        exit 1
    }
    echo "capture smoke OK: screencopy 1280x720 + region 200x150 + toplevel ${tw}x${th}"
    exit 0
fi

# 3) 独立捕获场景回归测试：
#    a. 目标窗口（绿色 #10e020）普通按窗口抓取
#    b. 上层覆盖红色窗口（#e01020）验证桌面确实被遮挡，但窗口录屏仍为绿色
#    c. 最小化目标窗口后抓帧仍为绿色 250x250
#    d. 切到非活动工作区后抓帧仍为绿色 250x250
"$SIMPLE_SSD" --title cap-target --app-id org.woodland.cap-target --color 10e020 \
    >"$WORK/target.log" 2>&1 &
client_pid=$!

"$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.cap-target >/dev/null \
    || smoke_fail "target view did not map"
view_a="$(w get_tree | jq -r '.views[] | select(.app_id == "org.woodland.cap-target") | .id' | head -1)"
[ -n "$view_a" ] || smoke_fail "target view id missing"

identifier_a="$(wait_identifier org.woodland.cap-target)" \
    || smoke_fail "wltop did not list org.woodland.cap-target"

w move "$view_a" 100 100 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "move target failed"

grim -T "$identifier_a" "$WORK/toplevel.png"
size="$(png_size "$WORK/toplevel.png")"
[ "$size" = "250 250" ] || smoke_fail "plain toplevel PNG size '$size' != '250 250'"

timeout 10 grim -T "$identifier_a" -t ppm "$WORK/plain.ppm" \
    || smoke_fail "plain toplevel PPM capture failed"
assert_ppm_center_rgb "$WORK/plain.ppm" 250 250 10e020 "plain toplevel capture"

# 遮挡测试：把红色窗口摆在完全相同位置并抬到最前
"$SIMPLE_SSD" --title cap-cover --app-id org.woodland.cap-cover --color e01020 \
    >"$WORK/cover.log" 2>&1 &
cover_pid=$!

"$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.cap-cover >/dev/null \
    || smoke_fail "cover view did not map"
view_b="$(w get_tree | jq -r '.views[] | select(.app_id == "org.woodland.cap-cover") | .id' | head -1)"
[ -n "$view_b" ] || smoke_fail "cover view id missing"

w move "$view_b" 100 100 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "move cover failed"
w focus_view "$view_b" | jq -e '.ok == true' >/dev/null \
    || smoke_fail "focus cover failed"

"$WCTL" -s "$SOCK" -t 5000 wait pixel x=225 y=225 hex=#e01020 >/dev/null \
    || smoke_fail "cover did not occlude target on desktop at (225,225)"

timeout 10 grim -T "$identifier_a" -t ppm "$WORK/occluded.ppm" \
    || smoke_fail "occluded toplevel PPM capture failed"
assert_ppm_center_rgb "$WORK/occluded.ppm" 250 250 10e020 "occluded toplevel capture"

# 最小化测试
w minimize "$view_a" 1 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "minimize target failed"
"$WCTL" -s "$SOCK" -t 5000 wait view_mapped id="$view_a" minimized=true >/dev/null \
    || smoke_fail "target did not reach minimized state"

timeout 10 grim -T "$identifier_a" -t ppm "$WORK/minimized.ppm" \
    || smoke_fail "minimized toplevel PPM capture failed"
assert_ppm_center_rgb "$WORK/minimized.ppm" 250 250 10e020 "minimized toplevel capture"

# 非活动工作区测试
w minimize "$view_a" 0 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "unminimize target failed"
"$WCTL" -s "$SOCK" -t 5000 wait view_mapped id="$view_a" minimized=false >/dev/null \
    || smoke_fail "target did not leave minimized state"
w workspace 2 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "switch to workspace 2 failed"
"$WCTL" -s "$SOCK" -t 5000 wait workspace name=2 >/dev/null \
    || smoke_fail "workspace 2 did not activate"

timeout 10 grim -T "$identifier_a" -t ppm "$WORK/inactive_ws.ppm" \
    || smoke_fail "inactive-workspace toplevel PPM capture failed"
assert_ppm_center_rgb "$WORK/inactive_ws.ppm" 250 250 10e020 "inactive-workspace toplevel capture"

# 切回工作区 1 做 popup 镜像测试
w workspace 1 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "switch back to workspace 1 failed"
"$WCTL" -s "$SOCK" -t 5000 wait workspace name=1 >/dev/null \
    || smoke_fail "workspace 1 did not activate"

# e. 惰性挂接：捕获开始前已打开的一级与二级嵌套 popup
"$SIMPLE_SSD" --title cap-popup --app-id org.woodland.cap-popup \
    --color 10e020 --popup-color 2060f0 --nested-popup-color f0d010 \
    >"$WORK/popup.log" 2>&1 &
popup_pid=$!

"$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.cap-popup >/dev/null \
    || smoke_fail "popup view did not map"
view_c="$(w get_tree | jq -r '.views[] | select(.app_id == "org.woodland.cap-popup") | .id' | head -1)"
[ -n "$view_c" ] || smoke_fail "popup view id missing"
identifier_c="$(wait_identifier org.woodland.cap-popup)" \
    || smoke_fail "wltop did not list org.woodland.cap-popup"

w move "$view_c" 400 100 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "move popup view failed"
cx="$(w get_tree | jq -r --argjson id "$view_c" '.views[] | select(.id == $id) | .content[0]')"
cy="$(w get_tree | jq -r --argjson id "$view_c" '.views[] | select(.id == $id) | .content[1]')"
"$WCTL" -s "$SOCK" -t 5000 wait pixel x="$((cx + 70))" y="$((cy + 70))" hex=#f0d010 >/dev/null \
    || smoke_fail "nested popup did not appear on desktop"

timeout 10 grim -T "$identifier_c" -t ppm "$WORK/popup_lazy.ppm" \
    || smoke_fail "lazy popup toplevel PPM capture failed"
assert_ppm_pixel_rgb "$WORK/popup_lazy.ppm" 250 250 200 200 10e020 "lazy popup toplevel bg"
assert_ppm_pixel_rgb "$WORK/popup_lazy.ppm" 250 250 30 30 2060f0 "lazy popup level-1"
assert_ppm_pixel_rgb "$WORK/popup_lazy.ppm" 250 250 70 70 f0d010 "lazy popup level-2 nested"

# f. 动态挂接：capture_scene 建立后再打开一级与二级嵌套 popup
"$SIMPLE_SSD" --title cap-live-popup --app-id org.woodland.cap-live-popup \
    --color 10e020 --popup-color 2060f0 --nested-popup-color f0d010 --popup-on-usr1 \
    >"$WORK/live_popup.log" 2>&1 &
live_popup_pid=$!

"$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.cap-live-popup >/dev/null \
    || smoke_fail "live-popup view did not map"
view_d="$(w get_tree | jq -r '.views[] | select(.app_id == "org.woodland.cap-live-popup") | .id' | head -1)"
[ -n "$view_d" ] || smoke_fail "live-popup view id missing"
identifier_d="$(wait_identifier org.woodland.cap-live-popup)" \
    || smoke_fail "wltop did not list org.woodland.cap-live-popup"

w move "$view_d" 700 100 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "move live-popup view failed"
dx="$(w get_tree | jq -r --argjson id "$view_d" '.views[] | select(.id == $id) | .content[0]')"
dy="$(w get_tree | jq -r --argjson id "$view_d" '.views[] | select(.id == $id) | .content[1]')"

timeout 10 grim -T "$identifier_d" -t ppm "$WORK/popup_before.ppm" \
    || smoke_fail "pre-popup toplevel PPM capture failed"
assert_ppm_pixel_rgb "$WORK/popup_before.ppm" 250 250 70 70 10e020 "pre-popup toplevel bg"

kill -USR1 "$live_popup_pid"
"$WCTL" -s "$SOCK" -t 5000 wait pixel x="$((dx + 70))" y="$((dy + 70))" hex=#f0d010 >/dev/null \
    || smoke_fail "live nested popup did not appear on desktop"

timeout 10 grim -T "$identifier_d" -t ppm "$WORK/popup_live.ppm" \
    || smoke_fail "live popup toplevel PPM capture failed"
assert_ppm_pixel_rgb "$WORK/popup_live.ppm" 250 250 200 200 10e020 "live popup toplevel bg"
assert_ppm_pixel_rgb "$WORK/popup_live.ppm" 250 250 30 30 2060f0 "live popup level-1"
assert_ppm_pixel_rgb "$WORK/popup_live.ppm" 250 250 70 70 f0d010 "live popup level-2 nested"

# g. 紧贴窗口外侧边界打开的 popup：超出原 250x250 边界后捕获尺寸须扩至 330x250
"$SIMPLE_SSD" --title cap-edge-popup --app-id org.woodland.cap-edge-popup \
    --color 10e020 --popup-color 2060f0 --popup-pos 250 0 --popup-on-usr1 \
    >"$WORK/edge_popup.log" 2>&1 &
edge_popup_pid=$!

"$WCTL" -s "$SOCK" -t 5000 wait view_mapped app_id=org.woodland.cap-edge-popup >/dev/null \
    || smoke_fail "edge-popup view did not map"
view_e="$(w get_tree | jq -r '.views[] | select(.app_id == "org.woodland.cap-edge-popup") | .id' | head -1)"
[ -n "$view_e" ] || smoke_fail "edge-popup view id missing"
identifier_e="$(wait_identifier org.woodland.cap-edge-popup)" \
    || smoke_fail "wltop did not list org.woodland.cap-edge-popup"

w move "$view_e" 500 250 | jq -e '.ok == true' >/dev/null \
    || smoke_fail "move edge-popup view failed"
ex="$(w get_tree | jq -r --argjson id "$view_e" '.views[] | select(.id == $id) | .content[0]')"
ey="$(w get_tree | jq -r --argjson id "$view_e" '.views[] | select(.id == $id) | .content[1]')"

timeout 10 grim -T "$identifier_e" -t ppm "$WORK/edge_before.ppm" \
    || smoke_fail "pre-edge-popup toplevel PPM capture failed"
assert_ppm_pixel_rgb "$WORK/edge_before.ppm" 250 250 125 125 10e020 "pre-edge-popup toplevel bg"

kill -USR1 "$edge_popup_pid"
"$WCTL" -s "$SOCK" -t 5000 wait pixel x="$((ex + 280))" y="$((ey + 40))" hex=#2060f0 >/dev/null \
    || smoke_fail "edge-outside popup did not appear on desktop"

timeout 10 grim -T "$identifier_e" -t ppm "$WORK/edge_after.ppm" \
    || smoke_fail "edge-outside popup toplevel PPM capture failed"
assert_ppm_pixel_rgb "$WORK/edge_after.ppm" 330 250 125 125 10e020 "edge-outside popup toplevel bg"
assert_ppm_pixel_rgb "$WORK/edge_after.ppm" 330 250 280 40 2060f0 "edge-outside popup pixels"

echo "capture-isolation smoke OK: plain/occluded/minimized/inactive-ws/popup-lazy/popup-live/popup-edge-expand"
