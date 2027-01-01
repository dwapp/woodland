#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Check dependencies and install the Woodland + Quickshell session files.
# Run with --help for options.

set -eu
umask 022

prog=${0##*/}

usage() {
	cat <<EOF
Usage: $prog [options]

Install the Woodland + Quickshell session launcher, desktop entry, and
systemd user session target from this directory. Files are installed
system-wide under /usr/local by default, so login managers can see them. Use
--user to install under \$HOME/.local and \$HOME/.config/systemd/user instead
(many display managers do not scan ~/.local/share/wayland-sessions).

Options:
  --system           install system-wide under /usr/local (default; requires root)
  --user             install for the current user under \$HOME/.local
  --shell-cmd CMD    default command run by the launcher
                     (default: \$WOODLAND_SHELL_CMD, else auto-detect
                     dms -> noctalia -> qs -> quickshell)
  -h, --help         show this help

Examples:
  sudo ./install.sh --shell-cmd "dms run"
  ./install.sh --user --shell-cmd "noctalia --daemon"
EOF
}

die() {
	printf '%s: error: %s\n' "$prog" "$*" >&2
	exit 1
}

have() {
	command -v "$1" >/dev/null 2>&1
}

mode=system
shell_cmd=${WOODLAND_SHELL_CMD:-}

while [ $# -gt 0 ]; do
	case $1 in
		--user) mode=user ;;
		--system) mode=system ;;
		--shell-cmd)
			[ $# -ge 2 ] || die "--shell-cmd requires an argument"
			shell_cmd=$2
			shift
			;;
		--shell-cmd=*) shell_cmd=${1#*=} ;;
		-h|--help)
			usage
			exit 0
			;;
		--)
			shift
			break
			;;
		-*) die "unknown option: $1 (try --help)" ;;
		*) die "unexpected argument: $1 (try --help)" ;;
	esac
	shift
done
[ $# -eq 0 ] || die "unexpected argument: $1"

for tool in awk chmod dirname id install; do
	have "$tool" || die "required tool not found: $tool"
done

src_dir=$(CDPATH= cd "$(dirname "$0")" && pwd) ||
	die "cannot locate the directory containing this script"
for file in \
	woodland-quickshell-session \
	woodland-quickshell.desktop \
	woodland-session.target; do
	[ -f "$src_dir/$file" ] || die "missing template: $src_dir/$file"
done

woodland_path=$(command -v woodland) ||
	die "woodland not found in PATH; install Woodland or add it to PATH"
case $woodland_path in
	/*) ;;
	*) die "cannot resolve an absolute path for woodland (got: $woodland_path)" ;;
esac

if [ -z "$shell_cmd" ]; then
	if have dms; then
		shell_cmd="dms run"
	elif have noctalia; then
		shell_cmd="noctalia --daemon"
	elif have qs; then
		shell_cmd="qs"
	elif have quickshell; then
		shell_cmd="quickshell"
	else
		die "no Quickshell-based shell found (tried dms, noctalia, qs, quickshell); pass --shell-cmd CMD or set WOODLAND_SHELL_CMD"
	fi
fi

nl='
'
case $shell_cmd in
	*"$nl"*) die "--shell-cmd must be a single line" ;;
esac
set -f
set -- $shell_cmd
set +f
[ $# -gt 0 ] || die "--shell-cmd must not be empty"
shell_exe=$1
have "$shell_exe" ||
	die "shell executable not found in PATH: $shell_exe (check --shell-cmd / WOODLAND_SHELL_CMD)"

if [ "$mode" = system ]; then
	[ "$(id -u)" -eq 0 ] ||
		die "system install requires root; run with sudo, or pass --user for a per-user install (many display managers do not scan ~/.local/share/wayland-sessions)"
	bindir=/usr/local/bin
	sessiondir=/usr/local/share/wayland-sessions
	unitdir=/usr/local/lib/systemd/user
else
	[ -n "${HOME:-}" ] || die "HOME is not set; cannot determine user install paths"
	bindir=$HOME/.local/bin
	sessiondir=$HOME/.local/share/wayland-sessions
	unitdir=$HOME/.config/systemd/user
fi

install -d "$bindir" "$sessiondir" "$unitdir"

launcher=$bindir/woodland-quickshell-session
CMD=$shell_cmd awk '
BEGIN {
	s = ENVIRON["CMD"]
	gsub(/\047/, "\047\\\047\047", s)
	quoted = "\047" s "\047"
}
/^[[:space:]]*shell_cmd="noctalia --daemon"[[:space:]]*$/ {
	match($0, /^[[:space:]]*/)
	print substr($0, RSTART, RLENGTH) "shell_cmd=" quoted
	next
}
{ print }
' "$src_dir/woodland-quickshell-session" >"$launcher"
chmod 0755 "$launcher"

desktop=$sessiondir/woodland-quickshell.desktop
EXEC=$launcher TRYEXEC=$woodland_path awk '
/^Exec=/ { print "Exec=" ENVIRON["EXEC"]; next }
/^TryExec=/ { print "TryExec=" ENVIRON["TRYEXEC"]; next }
{ print }
' "$src_dir/woodland-quickshell.desktop" >"$desktop"
chmod 0644 "$desktop"

target=$unitdir/woodland-session.target
install -m 0644 "$src_dir/woodland-session.target" "$target"

printf 'Installed:\n  %s\n  %s\n  %s\n' "$launcher" "$desktop" "$target"
printf 'Default shell command: %s\n' "$shell_cmd"
printf '\nLog out and select "Woodland (Quickshell)" in your login manager.\n'
printf 'If the session is already running, run "systemctl --user daemon-reload"\n'
printf 'or log out to load the new systemd user target.\n'
