#!/usr/bin/env sh
# 无障碍放大镜冒烟：
#   1. wctl magnifier 只读查询初始状态
#   2. --debug-ctl 写命令 magnifier in/out/off 驱动缩放并断言状态收敛
#   3. debug 虚拟键盘注入 Win+KP_Add 走 shortcutd 注册的键位路径（真实按键语义）
#   4. 坏参数明确报错、合成器不崩、不变量保持
#
# 用法: sh run_magnifier_smoke.sh <woodland 二进制> <wctl 二进制>
set -eu

. "$(dirname "$0")/lib.sh"
smoke_init magnifier

BIN="${1:-./build/src/woodland}"
WCTL="${2:-./build/src/wctl/wctl}"
[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 125; }
[ -x "$WCTL" ] || { echo "wctl not found: $WCTL" >&2; exit 125; }
command -v jq >/dev/null 2>&1 || { echo "jq not found, skip" >&2; exit 77; }

unset WAYLAND_DISPLAY
export XDG_RUNTIME_DIR="$(mktemp -d)"
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1

SMOKE_LOG="$XDG_RUNTIME_DIR/woodland.log"

smoke_cleanup() {
    smoke_stop_compositor
    rm -rf "$XDG_RUNTIME_DIR"
}

# wctl 在 ok=false 时退出码为 1：这里要读响应，不能被 set -e 吃掉
w() { "$WCTL" -s "$SOCK" "$@" 2>&1 || true; }

# 放大镜状态收敛轮询。第一个参数是 jq 表达式，成立即返回 0。
wait_magnifier() {
    _expr="$1"
    _i=0
    while [ "$_i" -lt 100 ]; do
        if w magnifier | jq -e "$_expr" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.05
        _i=$((_i + 1))
    done
    smoke_fail "magnifier state did not satisfy: $_expr — $(w magnifier | jq -c .)"
}

# ---------- 1. 只读查询与写命令驱动 ----------
echo "== magnifier write command path =="
# 冒烟关心的是状态机/键位路径收敛，动画进度归单元测试（test_magnifier）管；
# 这里关掉 tween，让 zoom in/out 立即落点，避免靠 GPU 调度 frame 推进动画
# 带来的偶发超时。
mkdir -p "$XDG_CONFIG_HOME/woodland"
cat >"$(smoke_config_path)" <<EOF
[a11y]
magnifier_animate = false
[animation]
enabled = false
EOF
# 键位由 woodland-shortcutd 经协议注册（合成器不再内置），所以这个实例要让它拉起；
# lib.sh 默认关掉它，unset 才走默认拉起。
unset WOODLAND_SHORTCUTD
smoke_start_compositor --debug-ctl --trace

# 自动拉起是异步的：等放大镜默认绑定落进协议绑定列表再按键
_i=0
until w get_tree | jq -e '[.shortcut_manager.bindings[].key] | index("Meta+KP_Add") != null' >/dev/null 2>&1; do
    _i=$((_i + 1))
    [ "$_i" -lt 100 ] || smoke_fail "shortcutd did not register magnifier keys: $(w get_tree | jq -c '.shortcut_manager')"
    sleep 0.05
done

w magnifier | jq -e '.ok == true and .active == false and .zoom == 1.0' >/dev/null \
    || smoke_fail "initial magnifier state wrong: $(w magnifier | jq -c .)"

# 放大一步到 2.0（动画 100ms，轮询等收敛）
w magnifier in | jq -e '.ok == true' >/dev/null || smoke_fail "magnifier in failed"
wait_magnifier '.active == true and .zoom > 1.5'

# 缩回 1.0 即关闭
w magnifier out | jq -e '.ok == true' >/dev/null || smoke_fail "magnifier out failed"
wait_magnifier '.active == false and .zoom <= 1.0'

# off 是 reset 的别名，关闭态下幂等
w magnifier off | jq -e '.ok == true' >/dev/null || smoke_fail "magnifier off failed"
wait_magnifier '.active == false and .zoom <= 1.0'

# zoom 是 magnifier 的别名
w zoom in | jq -e '.ok == true' >/dev/null || smoke_fail "zoom in failed"
wait_magnifier '.active == true and .zoom > 1.5'
w zoom reset | jq -e '.ok == true' >/dev/null || smoke_fail "zoom reset failed"
wait_magnifier '.active == false and .zoom <= 1.0'

# 坏参数：明确报错、不改状态
w magnifier side | jq -e '.ok == false' >/dev/null || smoke_fail "bad magnifier mode should fail"
w magnifier | jq -e '.active == false and .zoom <= 1.0' >/dev/null \
    || smoke_fail "bad magnifier mode changed state"

# ---------- 2. shortcutd 注册的键位（debug 虚拟键盘） ----------
echo "== Win+KP_Add via seat =="
# 125 = KEY_LEFTMETA，78 = KEY_KPPLUS（不依赖 shift，键符稳定）
w key 125 press | jq -e '.ok == true' >/dev/null || smoke_fail "Win press failed"
w key 78 tap | jq -e '.ok == true' >/dev/null || smoke_fail "KP_Add tap failed"
w key 125 release | jq -e '.ok == true' >/dev/null || smoke_fail "Win release failed"
wait_magnifier '.active == true and .zoom > 1.5'

# Win+KP_Subtract（74）缩小回 1.0 并关闭
w key 125 press | jq -e '.ok == true' >/dev/null || smoke_fail "Win press failed"
w key 74 tap | jq -e '.ok == true' >/dev/null || smoke_fail "KP_Subtract tap failed"
w key 125 release | jq -e '.ok == true' >/dev/null || smoke_fail "Win release failed"
wait_magnifier '.active == false and .zoom <= 1.0'

# Win+Esc（1）关闭：先放大再关
w magnifier in | jq -e '.ok == true' >/dev/null || smoke_fail "magnifier in failed"
wait_magnifier '.active == true and .zoom > 1.5'
w key 125 press | jq -e '.ok == true' >/dev/null || smoke_fail "Win press failed"
w key 1 tap | jq -e '.ok == true' >/dev/null || smoke_fail "Esc tap failed"
w key 125 release | jq -e '.ok == true' >/dev/null || smoke_fail "Win release failed"
wait_magnifier '.active == false and .zoom <= 1.0'

# ---------- 3. 收尾不变量 ----------
echo "== self_check =="
w self_check | jq -e '.ok == true' >/dev/null || smoke_fail "self_check failed after magnifier smoke"
w ping | jq -e '.ok == true' >/dev/null || smoke_fail "compositor stopped answering"

echo "OK"
