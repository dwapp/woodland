#!/usr/bin/env sh
# xdg-toplevel-tag 的整条链：tag → tag_kind → 专用场景树 → z 序 → 焦点。
#
# 覆盖三条只有真实客户端走得到的路径（单测里的 fake server 覆盖不到）：
#   1. 设 tag：窗口被搬进专用树，且不再可聚焦（get_tree 的 tag_kind /
#      special_layer / get_focus 一起变）；
#   2. 撤销 tag 后焦点回落：tag 窗口不可聚焦，焦点留在它身上键盘输入就全丢；
#   3. 撤销 tag 的 z 序：reparent 会把节点插到目标树末尾（= 顶层），
#      若不按层收敛，一个普通窗口会压过同树的 always_on_top 窗口。
#
# 用法: sh run_tag_smoke.sh <woodland> <wctl> <tag_probe> <dde_shell_probe>
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init tag

BIN="${1:-./build/src/woodland}"
WCTL="${2:-./build/src/wctl/wctl}"
PROBE="${3-./build/tests/tag_probe}" # 空串 = 探针缺失（SKIP），所以用 ${N-} 而不是 ${N:-}
DDE="${4-./build/tests/dde_shell_probe}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
# 探针由 meson 按依赖是否齐全决定能不能编出来；缺了就传空串，这里按 SKIP 处理，
# 而不是当失败（也不是悄悄不注册）。
[ -n "$PROBE" ] && [ -x "$PROBE" ] || { echo "tag_probe unavailable, skip tag smoke" >&2; exit 77; }
[ -n "$DDE" ] && [ -x "$DDE" ] || { echo "dde_shell_probe unavailable, skip tag smoke" >&2; exit 77; }

command -v jq >/dev/null 2>&1 || {
    echo "jq not found, skip tag smoke" >&2
    exit 77
}

unset WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d)"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"

pids=""
smoke_cleanup() {
    for p in $pids; do
        kill "$p" 2>/dev/null || true
    done
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR"
}

w() { "$WCTL" -s "$SOCK" "$@" 2>&1 || true; }
tree() { w get_tree; }
view_by_app() { tree | jq -c --arg a "$1" '.views[] | select(.app_id == $a)'; }

# 等某个 app_id 的窗口出现并满足某个 jq 条件（协议事件 → view → 场景树有延迟）
wait_view() {
    _app="$1"
    _cond="$2"
    _n=0
    while [ "$_n" -lt 80 ]; do
        _v="$(view_by_app "$_app")"
        if [ -n "$_v" ] && echo "$_v" | jq -e "$_cond" >/dev/null 2>&1; then
            printf '%s' "$_v"
            return 0
        fi
        _n=$((_n + 1))
        sleep 0.1
    done
    printf '%s' "$(view_by_app "$_app")"
    return 1
}

smoke_start_compositor --self-check --trace

# ---------- 基线：一个 always_on_top 窗口 ----------
# 它是 z 序断言的参照物：撤销 tag 的普通窗口绝不能压过它。
"$DDE" --mapped 2 0 0 0 1 20000 >"$XDG_RUNTIME_DIR/aot.log" 2>&1 &
pids="$pids $!"
"$WCTL" -s "$SOCK" -t 8000 wait view_mapped >/dev/null || smoke_fail "aot client never mapped"

AOT="$(tree | jq -c '.views[0]')"
[ -n "$AOT" ] || smoke_fail "no view in get_tree"
AOT_APP="$(echo "$AOT" | jq -r '.app_id')"
echo "$AOT" | jq -e '.always_on_top == true' >/dev/null \
    || smoke_fail "dde_shell role 2 should give always_on_top (app_id=$AOT_APP)"

# ---------- 设 tag：搬进专用树 + 不可聚焦 ----------
# 探针在 map 之后才设 tag，所以这一步同时覆盖"tag 晚于 first_map 到达"。
"$PROBE" --app-id org.woodland.tag.overlay \
         --tag org.deepin.treeland.privileged-overlay \
         --hold 20000 >"$XDG_RUNTIME_DIR/probe.log" 2>&1 &
pids="$pids $!"
"$WCTL" -s "$SOCK" -t 8000 wait view_mapped >/dev/null || smoke_fail "tag probe never mapped"

PROBE_VIEW="$(wait_view org.woodland.tag.overlay '.tag_kind == "privileged_overlay"')" \
    || smoke_fail "tag never got classified as privileged_overlay: $PROBE_VIEW"
echo "$PROBE_VIEW" | jq -e '.special_layer == "privileged_overlay_tree"' >/dev/null \
    || smoke_fail "tagged view should be reparented into privileged_overlay_tree"

# ---------- 焦点回落 ----------
# 新窗口 map 时会抢焦点；它是 tag 窗口，焦点必须落在可聚焦的窗口上，
# 而不是悬在一个不可聚焦的窗口上（那会让键盘输入全部丢失）。
FOCUS="$(w get_focus)"
echo "$FOCUS" | jq -e '.ok == true' >/dev/null || smoke_fail "get_focus failed"
# get_focus 的 view 是窗口 id（数字），app_id 要回 get_tree 里查
FOCUSED_ID="$(echo "$FOCUS" | jq -r '.view // empty')"
FOCUSED_APP=""
if [ -n "$FOCUSED_ID" ]; then
    FOCUSED_APP="$(tree | jq -r --argjson id "$FOCUSED_ID" '.views[] | select(.id == $id) | .app_id')"
fi
[ "$FOCUSED_APP" != "org.woodland.tag.overlay" ] \
    || smoke_fail "a privileged_overlay window must not hold keyboard focus"
[ -n "$FOCUSED_APP" ] \
    || smoke_fail "focus should fall back to a focusable window, got none"

# ---------- 撤销 tag：回到工作区树，且 z 序不压过 always_on_top ----------
"$PROBE" --app-id org.woodland.tag.revoked \
         --tag org.deepin.treeland.snap-mask \
         --clear-tag \
         --hold 20000 >"$XDG_RUNTIME_DIR/probe2.log" 2>&1 &
pids="$pids $!"
"$WCTL" -s "$SOCK" -t 8000 wait view_mapped >/dev/null || smoke_fail "second probe never mapped"

REVOKED="$(wait_view org.woodland.tag.revoked '.tag_kind == null')" \
    || smoke_fail "clearing the tag should leave tag_kind null: $REVOKED"
echo "$REVOKED" | jq -e '.special_layer == null' >/dev/null \
    || smoke_fail "revoked view should be back in the workspace tree"
echo "$REVOKED" | jq -e '.mapped == true' >/dev/null \
    || smoke_fail "revoked view should still be mapped"

# z 序：get_tree 的 z 是 server->views 链表下标，链表头是最上层，所以 z 越小越靠上。
# revoked 是普通层，aot 是 always_on_top 层，所以 revoked 的 z 必须大于 aot 的 z。
AOT_Z="$(tree | jq -c --arg a "$AOT_APP" '.views[] | select(.app_id == $a) | .z')"
REVOKED_Z="$(echo "$REVOKED" | jq -r '.z')"
[ -n "$AOT_Z" ] || smoke_fail "aot view disappeared from get_tree"
if [ "$REVOKED_Z" -le "$AOT_Z" ]; then
    smoke_fail "revoked view (z=$REVOKED_Z) must sit below always_on_top (z=$AOT_Z): \
reparent inserted it at the top of the workspace tree without re-converging by layer"
fi

# ---------- self_check 必须全绿 ----------
SC="$(w self_check)"
echo "$SC" | jq -e '.ok == true' >/dev/null \
    || smoke_fail "self_check failed after tag churn: $(echo "$SC" | jq -c '.checks[] | select(.ok == false)')"

echo "tag smoke OK: classify / reparent / focus fallback / revoke z-order all consistent"
