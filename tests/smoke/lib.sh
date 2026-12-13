#!/usr/bin/env sh
# 冒烟测试的公共外壳：失败时把现场落盘，而不是只吐一行断言。
#
# 为什么需要：断言失败的那一行（"expected 2 replies, got 0"）只能说明结果，
# 说明不了原因。上一次 nc 假失败就是被这行误导的。有现场之后，排查的人
# （或 AI）拿到的是合成器日志 + 那一刻的完整状态 + 决策轨迹。
#
# 用法：
#   . "$(dirname "$0")/lib.sh"     # 或显式路径
#   smoke_init ipc                 # 装 trap、确定落盘目录
#   smoke_cleanup() { ... }        # 可选：自己的收尾，dump 之后才调用
#
# 脚本自己设置、lib 只读的变量（有就收集，没有就跳过）：
#   BIN          合成器二进制
#   WCTL         wctl 二进制（有它才能收集 JSON 状态）
#   SOCK         调试 socket 路径
#   SMOKE_LOG    合成器日志文件
#   SMOKE_FLAGS  启动参数（写进 meta.txt，方便复现）
#
# 落盘位置：$MESON_BUILD_ROOT/meson-logs/smoke/<名字>/（不在 meson 下跑时
# 退化成 ./meson-logs/smoke/<名字>/）。meson 的 testlog.txt 就在旁边，
# 一次失败的产物集中在一处，不用去 /tmp 里翻已经被删掉的目录。

SMOKE_DUMPED=0
SMOKE_EXITING=0
SMOKE_COMP_PID=""
SMOKE_CFG_DIR=""
SMOKE_HOME_DIR=""

# 脚本可以覆盖它；默认什么也不做
smoke_cleanup() {
    :
}

smoke_init() {
    SMOKE_NAME="${1:-smoke}"
    # 冒烟测试只针对合成器本身：默认不拉起 woodland-shortcutd。它会 acquire
    # 全局快捷键管理器（协议只允许一个持有者）并把默认键位注册进去，
    # "binding_count == 0"、occupied、last_outcome 这些断言全被它带偏。
    # 专测自动启动的 run_shortcutd_smoke.sh 会自己覆盖这个变量。
    : "${WOODLAND_SHORTCUTD:=off}"
    export WOODLAND_SHORTCUTD
    if [ -n "${MESON_BUILD_ROOT:-}" ]; then
        SMOKE_DIR="$MESON_BUILD_ROOT/meson-logs/smoke/$SMOKE_NAME"
    else
        SMOKE_DIR="$PWD/meson-logs/smoke/$SMOKE_NAME"
    fi
    # 上一轮的产物必须清掉，否则会把旧现场当成这次的
    rm -rf "$SMOKE_DIR"
    # 配置查找会沿 $XDG_CONFIG_HOME → $HOME/.config → $XDG_CONFIG_DIRS →
    # /etc/xdg 回退。只把 XDG_CONFIG_HOME 指向空目录挡不住宿主的
    # ~/.config/woodland/config.toml（workspace_count、default_layout 会悄悄
    # 改掉默认行为，smoke-compositor-action 的"10 个工作区"就栽在这里）。
    # 统一隔离 HOME，让所有子进程（合成器、shortcutd、探针）都落在沙箱里。
    SMOKE_HOME_DIR="$(mktemp -d /tmp/woodland-smoke-home-XXXXXX 2>/dev/null || mktemp -d)"
    export HOME="$SMOKE_HOME_DIR"
    if [ -z "${XDG_CONFIG_HOME:-}" ]; then
        SMOKE_CFG_DIR="$(mktemp -d /tmp/woodland-smoke-cfg-XXXXXX 2>/dev/null || mktemp -d)"
        export XDG_CONFIG_HOME="$SMOKE_CFG_DIR"
    fi
    trap '_smoke_exit $?' EXIT
    trap '_smoke_exit 130' INT
    trap '_smoke_exit 143' TERM
}

_smoke_exit() {
    _rc="${1:-0}"
    # INT/TERM 之后还会触发 EXIT，只处理一次
    [ "$SMOKE_EXITING" = 1 ] && return 0
    SMOKE_EXITING=1
    if [ "$_rc" -ne 0 ] && [ "$_rc" -ne 77 ]; then
        smoke_dump "$_rc"
    fi
    smoke_cleanup
    if [ -n "${SMOKE_CFG_DIR:-}" ] && [ -d "$SMOKE_CFG_DIR" ]; then
        rm -rf "$SMOKE_CFG_DIR"
    fi
    if [ -n "${SMOKE_HOME_DIR:-}" ] && [ -d "$SMOKE_HOME_DIR" ]; then
        rm -rf "$SMOKE_HOME_DIR"
    fi
    exit "$_rc"
}

# 从 ipc socket 名反推 wayland display（woodland-wayland-0.sock → wayland-0），
# grim 需要它；拿不到就算了，截图是加分项不是必需项
_smoke_wayland_display() {
    [ -n "${SOCK:-}" ] || return 1
    _base="${SOCK##*/}"
    _base="${_base#woodland-}"
    _base="${_base%.sock}"
    [ -n "$_base" ] || return 1
    printf '%s' "$_base"
}

smoke_dump() {
    _rc="${1:-?}"
    [ "$SMOKE_DUMPED" = 1 ] && return 0
    SMOKE_DUMPED=1
    mkdir -p "$SMOKE_DIR" 2>/dev/null || return 0

    {
        echo "test: $SMOKE_NAME"
        echo "exit: $_rc"
        echo "when: $(date -u '+%Y-%m-%dT%H:%M:%SZ' 2>/dev/null || echo '-')"
        echo "kernel: $(uname -srm 2>/dev/null || echo '-')"
        echo "bin: ${BIN:-'-'}"
        echo "flags: ${SMOKE_FLAGS:-'-'}"
        echo "home: ${HOME:-'-'}"
        echo "config: ${XDG_CONFIG_HOME:-'-'}/woodland/config.toml"
        echo "wctl: ${WCTL:-'-'}"
        echo "socket: ${SOCK:-'-'}"
        echo "log: ${SMOKE_LOG:-'-'}"
    } >"$SMOKE_DIR/meta.txt" 2>/dev/null

    if [ -n "${SMOKE_LOG:-}" ] && [ -f "$SMOKE_LOG" ]; then
        cp "$SMOKE_LOG" "$SMOKE_DIR/compositor.log" 2>/dev/null || :
    fi

    # 状态快照：只读命令，对已经"半坏"的合成器也安全（失败就留个 .err）
    if [ -n "${WCTL:-}" ] && [ -x "${WCTL:-}" ] && [ -n "${SOCK:-}" ] \
            && [ -S "$SOCK" ]; then
        for _cmd in get_tree get_focus self_check get_trace get_listeners \
            dump_scene screenshot; do
            "$WCTL" -s "$SOCK" -t 1000 "$_cmd" \
                >"$SMOKE_DIR/$_cmd.json" 2>"$SMOKE_DIR/$_cmd.err" || :
        done
    fi

    if command -v grim >/dev/null 2>&1; then
        if _display="$(_smoke_wayland_display)"; then
            WAYLAND_DISPLAY="$_display" grim "$SMOKE_DIR/screenshot.png" \
                2>"$SMOKE_DIR/screenshot.err" || :
        fi
    fi

    echo "--- 现场已保存到 $SMOKE_DIR" >&2
}

# 断言失败的统一出口：一行结论 + 日志尾巴 + 现场目录
smoke_fail() {
    echo "FAIL: $*" >&2
    if [ -n "${SMOKE_LOG:-}" ] && [ -f "$SMOKE_LOG" ]; then
        echo "--- compositor log (tail) ---" >&2
        tail -40 "$SMOKE_LOG" >&2 || :
    fi
    smoke_dump 1
    exit 1
}

# 等调试 socket 出现；成功时设置 SOCK。找不到就 smoke_fail。
# 脚本可以自己实现（各脚本的超时不同），这不是强制的。
smoke_wait_socket() {
    _tries="${1:-100}"
    _dir="${XDG_RUNTIME_DIR:-}"
    _i=0
    while [ "$_i" -lt "$_tries" ]; do
        for _f in "$_dir"/woodland-*.sock; do
            [ -S "$_f" ] && SOCK="$_f"
        done
        [ -n "${SOCK:-}" ] && return 0
        sleep 0.05
        _i=$((_i + 1))
    done
    return 1
}

# 等 Wayland socket 出现（跳过 .lock）；成功时设置并导出 WAYLAND_DISPLAY。
smoke_wait_wayland() {
    _tries="${1:-100}"
    _dir="${XDG_RUNTIME_DIR:-}"
    _i=0
    while [ "$_i" -lt "$_tries" ]; do
        for _f in "$_dir"/wayland-*; do
            if [ -S "$_f" ]; then
                WAYLAND_DISPLAY="${_f##*/}"
                export WAYLAND_DISPLAY
                return 0
            fi
        done
        sleep 0.05
        _i=$((_i + 1))
    done
    return 1
}

# 优雅停止一个进程：先 SIGTERM 轮询退出，超时再 SIGKILL。
smoke_stop_pid() {
    _pid="${1:-}"
    _tries="${2:-50}"
    [ -n "$_pid" ] || return 0
    kill -TERM "$_pid" 2>/dev/null || true
    _i=0
    while kill -0 "$_pid" 2>/dev/null && [ "$_i" -lt "$_tries" ]; do
        sleep 0.1
        _i=$((_i + 1))
    done
    kill -KILL "$_pid" 2>/dev/null || true
    wait "$_pid" 2>/dev/null || true
}

# 隔离配置文件的绝对路径，供各脚本给合成器传 --config/-c。
# 始终落在当前 XDG_CONFIG_HOME（脚本自己设的临时目录优先），确保即使宿主
# ~/.config/woodland/config.toml 存在也不会被回退读到。文件不存在时建一个
# 空文件：woodland_config_resolve_path() 对可读的 override 直接用它，测试拿到
# 的就是内置默认值。需要自定义配置的用例写同一个路径即可（见 bg-effect）。
smoke_config_path() {
    _smoke_cfg_home="${XDG_CONFIG_HOME:-${SMOKE_CFG_DIR:-}}"
    [ -n "$_smoke_cfg_home" ] || _smoke_cfg_home="$SMOKE_HOME_DIR"
    _smoke_cfg="$_smoke_cfg_home/woodland/config.toml"
    mkdir -p "${_smoke_cfg%/*}" 2>/dev/null || :
    # 配置不存在时给默认内容:关掉窗口动画。多数冒烟在窗口 map 后立刻采样像素
    # (show-desktop、assert、multitask 等),淡入过渡帧会让它们读到中间色。
    # 真正要测动画的脚本(run_animation_smoke.sh)自己写配置,不受此默认影响;
    # 需要别的配置的脚本照旧写同一路径即可(文件已存在就不再写默认内容)。
    [ -e "$_smoke_cfg" ] || printf '[animation]\nenabled = false\n' >"$_smoke_cfg" 2>/dev/null || :
    printf '%s\n' "$_smoke_cfg"
}

# 拉起 headless woodland 并等 Wayland/IPC 两个 socket 就绪。
# 调用方需提前设好 $BIN、$XDG_RUNTIME_DIR、$SMOKE_LOG。
# 未显式给出 -c/--config 时自动钉住隔离配置文件，不再依赖环境变量回退。
smoke_start_compositor() {
    SOCK=""
    unset WAYLAND_DISPLAY
    if [ -z "${XDG_CONFIG_HOME:-}" ] && [ -n "${XDG_RUNTIME_DIR:-}" ]; then
        export XDG_CONFIG_HOME="$XDG_RUNTIME_DIR/config"
    fi
    _cfg="$(smoke_config_path)"
    _cfg_given=0
    for _arg in "$@"; do
        case "$_arg" in
            -c*|--config*) _cfg_given=1 ;;
        esac
    done
    if [ "$_cfg_given" -eq 0 ]; then
        set -- -c "$_cfg" "$@"
    fi
    SMOKE_FLAGS="$*"
    "$BIN" "$@" >"$SMOKE_LOG" 2>&1 &
    SMOKE_COMP_PID=$!
    smoke_wait_wayland 100 || smoke_fail "wayland socket did not appear"
    smoke_wait_socket 100 || smoke_fail "debug socket did not appear"
}

smoke_stop_compositor() {
    if [ -n "${SMOKE_COMP_PID:-}" ]; then
        smoke_stop_pid "$SMOKE_COMP_PID"
        SMOKE_COMP_PID=""
    fi
    SOCK=""
    unset WAYLAND_DISPLAY
    if [ -n "${XDG_RUNTIME_DIR:-}" ]; then
        rm -f "$XDG_RUNTIME_DIR"/woodland-*.sock "$XDG_RUNTIME_DIR"/wayland-*
    fi
}
