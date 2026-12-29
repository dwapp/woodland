#!/usr/bin/env sh
# treeland-foreign-toplevel-manager-v3 冒烟：起 headless 合成器 + 一个双角色探针
# （既是窗口客户端又是 Dock），断言协议事件与合成器内部状态两边对得上。
#
# 断言的是**状态**而不是渲染：探针打出它收到的 handle 属性快照，wctl 打出
# 合成器认为的窗口状态。两边都查，才能抓到"事件发出去了但这头没照做"
# （只查探针会漏，只查 wctl 会漏"根本没发事件"）。
#
# 用法: sh run_ftl_smoke.sh <woodland 二进制> <ftl_probe> <wctl>
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init foreign_toplevel

BIN="${1:-./build/src/woodland}"
PROBE="${2:-./build/tests/ftl_probe}"
WCTL="${3:-./build/src/wctl/wctl}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$PROBE" ] || { echo "probe not built: $PROBE" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
command -v jq >/dev/null 2>&1 || { echo "jq not found, skip foreign-toplevel smoke" >&2; exit 77; }

unset WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d)"
export XDG_CONFIG_HOME="$XDG_RUNTIME_DIR/config"
mkdir -p "$XDG_CONFIG_HOME"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"
probe_pid=""
SOCK=""
TREE=""
PROBE_OUT=""

smoke_cleanup() {
    if [ -n "$probe_pid" ]; then
        kill -KILL "$probe_pid" 2>/dev/null || true
        probe_pid=""
    fi
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR"
}

smoke_start_compositor --self-check --trace --debug-ctl

wait_view_count() {
    "$WCTL" -s "$SOCK" -t 5000 wait view_count count="$1" >/dev/null 2>&1
}

# 起探针 → 等 OPS_DONE（所有请求都发完并留过处理窗口）→ 抓这一刻的 get_tree
scenario() {
    _name="$1"; shift
    PROBE_OUT="$XDG_RUNTIME_DIR/probe.$_name.log"
    "$PROBE" --hold 4000 "$@" >"$PROBE_OUT" 2>&1 &
    probe_pid=$!
    _i=0
    while [ "$_i" -lt 200 ]; do
        if grep -q '^OPS_DONE' "$PROBE_OUT" 2>/dev/null; then
            break
        fi
        if ! kill -0 "$probe_pid" 2>/dev/null; then
            echo "--- probe output ($_name):" >&2
            cat "$PROBE_OUT" >&2 || true
            smoke_fail "probe exited before OPS_DONE ($_name)"
        fi
        sleep 0.05; _i=$((_i+1))
    done
    grep -q '^OPS_DONE' "$PROBE_OUT" 2>/dev/null || smoke_fail "probe never finished its ops ($_name)"
    wait_view_count 1 || smoke_fail "view did not appear ($_name)"
    TREE="$("$WCTL" -s "$SOCK" get_tree)" || smoke_fail "get_tree failed ($_name)"
}

stop_probe() {
    if [ -n "$probe_pid" ]; then
        kill -TERM "$probe_pid" 2>/dev/null || true
        wait "$probe_pid" 2>/dev/null || true
        probe_pid=""
    fi
    wait_view_count 0 || smoke_fail "previous probe window did not go away"
}

# expect <jq 表达式> <说明>：在 $TREE 上求值
expect() {
    echo "$TREE" | jq -e "$1" >/dev/null || {
        echo "--- get_tree:" >&2
        echo "$TREE" | jq '{toplevel_manager, view: (.views[0] | {id, title, app_id, maximized, minimized, fullscreen, activated, foreign_toplevel})}' >&2 || true
        smoke_fail "$2"
    }
}

# expect_probe <grep 模式> <说明>
expect_probe() {
    grep -q "$1" "$PROBE_OUT" 2>/dev/null || {
        echo "--- probe output:" >&2
        cat "$PROBE_OUT" >&2 || true
        smoke_fail "$2"
    }
}

echo "== 窗口 map → handle 出现，属性快照完整 =="
scenario basic
expect '.toplevel_manager.available == true' "protocol family must be advertised"
expect '.toplevel_manager.bindings == 1' "one manager binding"
expect '.toplevel_manager.toplevels == 1' "one tracked toplevel"
expect '.views[0].foreign_toplevel.tracked == true' "the mapped view must be tracked"
expect '.views[0].foreign_toplevel.identifier > 0' "identifier must be assigned"
expect '.views[0].foreign_toplevel.handles == 1' "one handle per binding"
IDENT="$(echo "$TREE" | jq -r '.views[0].foreign_toplevel.identifier')"
expect_probe "^PROPS ident=$IDENT " "probe must see the same identifier as wctl"
expect_probe "^PROPS ident=$IDENT title=ftl-probe " "title must arrive before done"
expect_probe "^PROPS ident=$IDENT title=ftl-probe app=ftl.probe " "app_id must arrive"
# pid 必须是探针自己的进程号：协议里它是"拥有这个窗口的进程"
expect_probe "pid=$probe_pid " "pid must be the client's pid"
# 只有一个输出，且探针绑了 wl_output，所以必须收到一条 output_enter
expect_probe "outputs=1 " "output_enter must be sent for the bound output"
# 新窗口拿到焦点（headless 没有键盘设备，但 activated 是合成器记录的真值）
expect_probe "state=.*activated" "a freshly mapped window is activated"
stop_probe

echo "== bind 晚于 map：补快照 =="
scenario late-bind --late-bind
expect_probe '^TOPLEVEL' "late bind must still emit a toplevel event"
expect_probe '^PROPS' "late bind must send the initial property snapshot"
expect '.views[0].foreign_toplevel.tracked == true' "existing window must be tracked after late bind"
stop_probe

echo "== set_maximized：状态事件 + 合成器真的最大化 =="
scenario maximize max
expect '.views[0].maximized == true' "maximize request must be applied"
expect_probe 'state=.*maximized' "state event must report maximized"
expect '.toplevel_manager.last_request == "set_maximized"' "last request must be recorded"
expect '.toplevel_manager.last_outcome == "applied"' "outcome must be applied"
stop_probe

echo "== set_minimized：窗口隐藏但仍在列表里 =="
scenario minimize min
expect '.views[0].minimized == true' "minimize request must be applied"
expect '.views[0].scene_visible == false' "minimized window must not be drawn"
expect_probe 'state=.*minimized' "state event must report minimized"
stop_probe

echo "== set_fullscreen =="
scenario fullscreen full
expect '.views[0].fullscreen == true' "fullscreen request must be applied"
expect '.toplevel_manager.last_request == "set_fullscreen"' "fullscreen request must be recorded"
# probe 的 full 操作不传 output（NULL）：协议让合成器挑，outcome 必须如实说清
expect '.toplevel_manager.last_outcome == "applied on compositor choice"' \
    "null output must be reported as compositor choice"
expect_probe 'state=.*fullscreen' "state event must report fullscreen"
stop_probe

echo "== set_icon_geometry：只记录，不假装有最小化动画 =="
scenario icon icon 11 12 130 140
expect '.views[0].foreign_toplevel.icon_geometry == [11, 12, 130, 140]' "icon geometry must be recorded"
expect '.toplevel_manager.last_request == "set_icon_geometry"' "icon geometry request must be recorded"
expect '.toplevel_manager.last_outcome == "recorded (no minimize animation)"' \
    "outcome must spell out that nothing is animated"
stop_probe

echo "== activate：只认本合成器的 seat，且能取消最小化并激活 =="
scenario activate min activate
expect '.toplevel_manager.last_request == "activate"' "activate must reach the protocol layer"
expect '.toplevel_manager.last_outcome == "focused"' "activate must focus the view"
expect '.views[0].minimized == false' "activate must unminimize the view"
expect '.views[0].scene_visible == true' "activated view must be visible"
expect '.views[0].activated == true' "activated view must be focused"
expect_probe 'state=.*activated' "state event must report activated after unminimize"
stop_probe

echo "== dock preview：show 渲染为列表 popover =="
scenario dock show
expect '.toplevel_manager.contexts == 1' "dock preview context must exist"
expect '.toplevel_manager.dock_preview == "rendered"' "dock preview must report 'rendered'"
expect '.toplevel_manager.last_dock_request == "show"' "show must be recorded"
"$WCTL" -s "$SOCK" get_trace | jq -e '
    [.entries[] | select(.what == "ftl" and (.detail | contains("popover rendered")))] | length >= 1
' >/dev/null || smoke_fail "trace must spell out that the popover is rendered"
stop_probe

echo "== show_list：v2 请求，与 show 同一列表呈现 =="
scenario dock show-list
expect '.toplevel_manager.last_dock_request == "show_list"' "show_list must be recorded"
expect '.toplevel_manager.dock_preview == "rendered"' "show_list must render the popover"
stop_probe

echo "== show_tooltip_surface：没有提交内容的 surface 静默忽略 =="
scenario tooltip tooltip-empty
expect '.toplevel_manager.last_dock_request == "show_tooltip"' "tooltip request must be recorded"
"$WCTL" -s "$SOCK" get_trace | jq -e '
    [.entries[] | select(.what == "ftl" and (.detail | contains("no committed buffer")))] | length >= 1
' >/dev/null || smoke_fail "a tooltip without committed content must be ignored, and traced as such"
stop_probe

echo "== show_tooltip_surface：有 buffer 的 surface 真实渲染 =="
scenario tooltip tooltip
expect_probe '^TOOLTIP_SENT' "tooltip with a buffer must be sent"
expect '.toplevel_manager.last_dock_request == "show_tooltip"' "tooltip request must be recorded"
expect '.toplevel_manager.dock_preview == "rendered"' "tooltip must render the popover"
stop_probe

echo "== tooltip surface 销毁后再 close：不能 double-free 崩溃 =="
scenario tooltip tooltip-close
expect_probe '^TOOLTIP_CLOSE_SENT' "tooltip-close must be sent"
expect '.toplevel_manager.last_dock_request == "close"' "dock close must be recorded"
expect '.toplevel_manager.dock_preview != "rendered"' "popover must be gone after close"
# 合成器还活着、自检通过 = 没有在 close 路径上崩溃
"$WCTL" -s "$SOCK" self_check | jq -e '.ok == true' >/dev/null \
    || smoke_fail "compositor crashed or self_check failed after tooltip-close"
stop_probe

echo "== tooltip surface 销毁（不 close）：owner 同步释放 =="
scenario tooltip-destroy tooltip-destroy
expect_probe '^TOOLTIP_DESTROYED' "tooltip-destroy op must run"
expect '.toplevel_manager.dock_preview != "rendered"' "popover must be gone after tooltip destroy"
# 全程没有 pointer_move：owner 不能等 motion 兜底
expect '.toplevel_manager.dock_preview_owner == false' "owner must be released on tooltip destroy"
expect '.toplevel_manager.dock_preview_pointer_inside == false' "inside flag must clear with owner"
stop_probe

echo "== enter/leave：指针进出预览区发事件，矩形外 motion 不被吞 =="
scenario dock-enter show
expect '.toplevel_manager.dock_preview == "rendered"' "preview must render"
expect '.toplevel_manager.dock_preview_rows == 1' "one row expected"
PX=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_x')
PY=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_y')
PW=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_width')
PH=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_height')
"$WCTL" -s "$SOCK" pointer_move $((PX + PW / 2)) $((PY + PH / 2)) >/dev/null
sleep 0.3
expect_probe '^PREVIEW_ENTER' "pointer entering preview must send enter"
TREE=$("$WCTL" -s "$SOCK" get_tree)
expect '.toplevel_manager.dock_preview_pointer_inside == true' "inside flag must be set"
"$WCTL" -s "$SOCK" pointer_move 1270 700 >/dev/null
sleep 0.3
expect_probe '^PREVIEW_LEAVE' "pointer leaving preview must send leave"
TREE=$("$WCTL" -s "$SOCK" get_tree)
expect '.toplevel_manager.dock_preview_pointer_inside == false' "inside flag must clear"
stop_probe

echo "== press/release 匹配：滑到别的控件松手不误触发，被吞的 press 对称吞 release =="
scenario dock-press show
expect '.toplevel_manager.dock_preview == "rendered"' "preview must render"
expect '.toplevel_manager.dock_preview_rows == 1' "one row expected"
PX=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_x')
PY=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_y')
PW=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_width')
# 行几何与 dock_preview.c 常量对齐：padding 6、行高 30、关闭按钮靠右 24 宽
ROW_Y=$((PY + 6 + 15))
BODY_X=$((PX + 40))
CLOSE_X=$((PX + PW - 6 - 12))
# 窗口内容中心：预览矩形外、探针窗口内（对照组点击落点）
CX=$(echo "$TREE" | jq -r '.views[0].content[0]')
CY=$(echo "$TREE" | jq -r '.views[0].content[1]')
CW=$(echo "$TREE" | jq -r '.views[0].content[2]')
CH=$(echo "$TREE" | jq -r '.views[0].content[3]')
OUT_X=$((CX + CW / 2))
OUT_Y=$((CY + CH / 2))
# 1) 按住行标题滑到关闭按钮松手：不得关窗
"$WCTL" -s "$SOCK" pointer_move "$BODY_X" "$ROW_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left press >/dev/null
"$WCTL" -s "$SOCK" pointer_move "$CLOSE_X" "$ROW_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left release >/dev/null
sleep 0.3
if grep -q '^CLOSE' "$PROBE_OUT"; then
    smoke_fail "press on row body, release on close button must not close the window"
fi
wait_view_count 1 || smoke_fail "window must survive press-body/release-close"
# 2) 按住关闭按钮滑回行标题松手：不得关窗
"$WCTL" -s "$SOCK" pointer_move "$CLOSE_X" "$ROW_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left press >/dev/null
"$WCTL" -s "$SOCK" pointer_move "$BODY_X" "$ROW_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left release >/dev/null
sleep 0.3
if grep -q '^CLOSE' "$PROBE_OUT"; then
    smoke_fail "press on close button, release on row body must not close the window"
fi
wait_view_count 1 || smoke_fail "window must survive press-close/release-body"
# 3) 被 popover 消费的 press，release 在预览外松手也不得漏给窗口客户端
"$WCTL" -s "$SOCK" pointer_move "$BODY_X" "$ROW_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left press >/dev/null
"$WCTL" -s "$SOCK" pointer_move "$OUT_X" "$OUT_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left release >/dev/null
sleep 0.3
if grep -q '^POINTER_BUTTON' "$PROBE_OUT"; then
    cat "$PROBE_OUT" >&2
    smoke_fail "consumed press must consume its release (no button event may leak to the client)"
fi
# 4) 对照组：预览外正常点击，press/release 都应到达窗口客户端
"$WCTL" -s "$SOCK" pointer_button left press >/dev/null
"$WCTL" -s "$SOCK" pointer_button left release >/dev/null
sleep 0.3
expect_probe '^POINTER_BUTTON .*state=pressed' "click outside preview must reach the client (press)"
expect_probe '^POINTER_BUTTON .*state=released' "click outside preview must reach the client (release)"
stop_probe

echo "== press 被消费后预览隐藏：release 不得漏给窗口客户端 =="
scenario dock-press-hide show-close-delayed 2000
expect '.toplevel_manager.dock_preview == "rendered"' "preview must render"
PX=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_x')
PY=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_y')
ROW_Y=$((PY + 6 + 15))
BODY_X=$((PX + 40))
CX=$(echo "$TREE" | jq -r '.views[0].content[0]')
CY=$(echo "$TREE" | jq -r '.views[0].content[1]')
CW=$(echo "$TREE" | jq -r '.views[0].content[2]')
CH=$(echo "$TREE" | jq -r '.views[0].content[3]')
OUT_X=$((CX + CW / 2))
OUT_Y=$((CY + CH / 2))
# 按住行（press 被 popover 消费），等探针定时 close 把预览收起
"$WCTL" -s "$SOCK" pointer_move "$BODY_X" "$ROW_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left press >/dev/null
_i=0
while [ "$_i" -lt 100 ]; do
    TREE=$("$WCTL" -s "$SOCK" get_tree)
    [ "$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview')" != "rendered" ] && break
    sleep 0.05; _i=$((_i+1))
done
expect '.toplevel_manager.dock_preview != "rendered"' "preview must hide after delayed close"
expect '.toplevel_manager.dock_preview_owner == false' "owner must be released on close"
# 预览已隐藏，此时在窗口上松手：release 仍归 popover 收尾，不得漏给客户端
"$WCTL" -s "$SOCK" pointer_move "$OUT_X" "$OUT_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left release >/dev/null
sleep 0.3
if grep -q '^POINTER_BUTTON' "$PROBE_OUT"; then
    cat "$PROBE_OUT" >&2
    smoke_fail "release after preview hid must not leak to the client (unmatched release)"
fi
# 对照组：随后正常点击，press/release 都应到达
"$WCTL" -s "$SOCK" pointer_button left press >/dev/null
"$WCTL" -s "$SOCK" pointer_button left release >/dev/null
sleep 0.3
expect_probe '^POINTER_BUTTON .*state=pressed' "click after hidden preview must reach the client (press)"
expect_probe '^POINTER_BUTTON .*state=released' "click after hidden preview must reach the client (release)"
stop_probe

echo "== press 被消费后 release 永不到达：下一次点击不得丢 release =="
# 模拟 release 被快捷键捕获吃掉/设备拔掉：按住行（press 被 popover
# 消费）、预览定时 close 隐藏后不松手，直接在窗口上再 press+release。
# 新 press 开启新配对，残留记账不得误吞这次点击的 release。
scenario dock-press-stale show-close-delayed 2000
expect '.toplevel_manager.dock_preview == "rendered"' "preview must render"
PX=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_x')
PY=$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview_y')
ROW_Y=$((PY + 6 + 15))
BODY_X=$((PX + 40))
CX=$(echo "$TREE" | jq -r '.views[0].content[0]')
CY=$(echo "$TREE" | jq -r '.views[0].content[1]')
CW=$(echo "$TREE" | jq -r '.views[0].content[2]')
CH=$(echo "$TREE" | jq -r '.views[0].content[3]')
OUT_X=$((CX + CW / 2))
OUT_Y=$((CY + CH / 2))
"$WCTL" -s "$SOCK" pointer_move "$BODY_X" "$ROW_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left press >/dev/null
_i=0
while [ "$_i" -lt 100 ]; do
    TREE=$("$WCTL" -s "$SOCK" get_tree)
    [ "$(echo "$TREE" | jq -r '.toplevel_manager.dock_preview')" != "rendered" ] && break
    sleep 0.05; _i=$((_i+1))
done
expect '.toplevel_manager.dock_preview != "rendered"' "preview must hide after delayed close"
# 不补 release（上一对的 release 永不到达），直接在窗口上新点击
"$WCTL" -s "$SOCK" pointer_move "$OUT_X" "$OUT_Y" >/dev/null
"$WCTL" -s "$SOCK" pointer_button left press >/dev/null
"$WCTL" -s "$SOCK" pointer_button left release >/dev/null
sleep 0.3
expect_probe '^POINTER_BUTTON .*state=pressed' "click after missed release must reach the client (press)"
expect_probe '^POINTER_BUTTON .*state=released' "stale consumed press must not swallow the next click release"
stop_probe

echo "== 重复 identifier：去重成一行 =="
scenario dock-dup show-dup
expect '.toplevel_manager.dock_preview == "rendered"' "dup preview must render"
expect '.toplevel_manager.dock_preview_rows == 1' "duplicate identifiers must dedupe to one row"
stop_probe

echo "== 重复 identifier 后 unmap：摘干净不 UAF =="
# unmap 后 view_count 语义不确定，不走 scenario() 的等待，手动起探针
PROBE_OUT="$XDG_RUNTIME_DIR/probe.dock-dup-unmap.log"
"$PROBE" --hold 4000 show-dup-unmap >"$PROBE_OUT" 2>&1 &
probe_pid=$!
_i=0
while [ "$_i" -lt 200 ]; do
    grep -q '^OPS_DONE' "$PROBE_OUT" 2>/dev/null && break
    sleep 0.05; _i=$((_i+1))
done
TREE=$("$WCTL" -s "$SOCK" get_tree)
expect_probe '^DUP_UNMAPPED' "dup-unmap op must run"
expect '.toplevel_manager.dock_preview != "rendered"' "popover must hide after unmap"
# 摘空收起 popover 时 owner 必须同步释放，不等下一次 motion 兜底：
# 这里全程没有 pointer_move，owner/inside 仍须已清
expect '.toplevel_manager.dock_preview_owner == false' "owner must be released when rows empty out"
expect '.toplevel_manager.dock_preview_pointer_inside == false' "inside flag must clear with owner"
"$WCTL" -s "$SOCK" self_check | jq -e '.ok == true' >/dev/null \
    || smoke_fail "compositor crashed or self_check failed after dup-unmap"
# 窗口已 unmap，stop_probe 的 view_count 等待按 0 走
stop_probe

echo "== close：请求转发给客户端 =="
scenario close close
expect_probe '^CLOSE' "client must receive xdg_toplevel.close"
expect '.toplevel_manager.last_request == "close"' "close request must be recorded"
stop_probe

echo "== stop：finished 之后不再发 toplevel =="
scenario stop stop
expect_probe '^FINISHED' "stop must produce finished"
stop_probe

echo "== 第二个 context：context_already_exists =="
DUP_OUT="$XDG_RUNTIME_DIR/probe.dup.log"
rc=0
"$PROBE" dup-context >"$DUP_OUT" 2>&1 || rc=$?
[ "$rc" = 3 ] || {
    echo "--- probe output (dup):" >&2
    cat "$DUP_OUT" >&2 || true
    smoke_fail "duplicate dock preview context must be rejected (rc=$rc)"
}
grep -q '^PROTOCOL_ERROR 1 treeland_foreign_toplevel_manager_v3' "$DUP_OUT" \
    || smoke_fail "expected context_already_exists (error 1), got: $(cat "$DUP_OUT")"
wait_view_count 0 || smoke_fail "dup probe window did not go away"

echo "== 决策轨迹与不变量 =="
"$WCTL" -s "$SOCK" get_trace | jq -e '
    [.entries[] | select(.what == "ftl")] | length >= 10' >/dev/null \
    || smoke_fail "ftl trace entries missing"
"$WCTL" -s "$SOCK" get_trace | jq -e '
    [.entries[] | select(.what == "ftl" and (.detail | startswith("toplevel closed")))] | length >= 3' >/dev/null \
    || smoke_fail "every window that went away must produce a 'closed' trace"
"$WCTL" -s "$SOCK" self_check | jq -e '.ok == true' >/dev/null \
    || smoke_fail "self_check failed after foreign-toplevel traffic"

echo "foreign-toplevel smoke passed"
