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
--user to install under \$HOME/.local and
\${XDG_CONFIG_HOME:-\$HOME/.config}/systemd/user instead (many display
managers do not scan ~/.local/share/wayland-sessions).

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

resolve_exec() {
	_resolved=$(command -v "$1") || return 1
	case $_resolved in
		/*) printf '%s' "$_resolved" ;;
		*) return 1 ;;
	esac
}

# Quote one shell word. Paths without special characters stay readable.
shell_word() {
	case $1 in
		''|*[!A-Za-z0-9_./+-]*)
			QUOTE_VALUE=$1 awk 'BEGIN {
				s = ENVIRON["QUOTE_VALUE"]
				gsub(/\047/, "\047\\\047\047", s)
				printf "\047%s\047", s
			}'
			;;
		*)
			printf '%s' "$1"
			;;
	esac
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

for tool in awk chmod dirname id install mktemp mv rm; do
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

woodland_path=$(resolve_exec woodland) ||
	die "woodland not found in PATH; install Woodland or add it to PATH"

if [ -z "$shell_cmd" ]; then
	if shell_path=$(resolve_exec dms); then
		shell_cmd="$(shell_word "$shell_path") run"
	elif shell_path=$(resolve_exec noctalia); then
		shell_cmd="$(shell_word "$shell_path") --daemon"
	elif shell_path=$(resolve_exec qs); then
		shell_cmd="$(shell_word "$shell_path")"
	elif shell_path=$(resolve_exec quickshell); then
		shell_cmd="$(shell_word "$shell_path")"
	else
		die "no Quickshell-based shell found (tried dms, noctalia, qs, quickshell); pass --shell-cmd CMD or set WOODLAND_SHELL_CMD"
	fi
fi

nl='
'
case $shell_cmd in
	*"$nl"*) die "--shell-cmd must be a single line" ;;
esac
case $shell_cmd in
	*[![:space:]]*) ;;
	*) die "--shell-cmd must not be empty" ;;
esac
sh -n -c "$shell_cmd" 2>/dev/null ||
	die "--shell-cmd is not valid POSIX sh syntax"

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
	unitdir=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user
fi

install -d "$bindir" "$sessiondir" "$unitdir"

launcher_tmp=
desktop_tmp=
target_tmp=
cleanup() {
	status=$?
	trap - EXIT HUP INT TERM
	for tmp in "$launcher_tmp" "$desktop_tmp" "$target_tmp"; do
		[ -z "$tmp" ] || rm -f -- "$tmp"
	done
	exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

launcher=$bindir/woodland-quickshell-session
launcher_tmp=$(mktemp "$bindir/.woodland-quickshell-session.XXXXXX")
CMD=$shell_cmd WOODLAND_BIN=$woodland_path awk '
function sq(s) {
	gsub(/\047/, "\047\\\047\047", s)
	return "\047" s "\047"
}
/^[[:space:]]*shell_cmd="noctalia --daemon"[[:space:]]*$/ {
	match($0, /^[[:space:]]*/)
	print substr($0, RSTART, RLENGTH) "shell_cmd=" sq(ENVIRON["CMD"])
	next
}
/^[[:space:]]*woodland_bin=woodland[[:space:]]*$/ {
	match($0, /^[[:space:]]*/)
	print substr($0, RSTART, RLENGTH) "woodland_bin=" sq(ENVIRON["WOODLAND_BIN"])
	next
}
{ print }
' "$src_dir/woodland-quickshell-session" >"$launcher_tmp"
chmod 0755 "$launcher_tmp"
mv -f -- "$launcher_tmp" "$launcher"
launcher_tmp=

desktop=$sessiondir/woodland-quickshell.desktop
desktop_tmp=$(mktemp "$sessiondir/.woodland-quickshell.desktop.XXXXXX")
EXEC=$launcher TRYEXEC=$woodland_path awk '
function exec_arg(s,   i, c, out, bs, dq, bq, dl) {
	# The stock Plasmalogin wayland-session helper passes Exec through
	# exec $@; keep ordinary paths unquoted for that compatibility path.
	if (s ~ /^[A-Za-z0-9_\.\/+-]+$/)
		return s
	bs = sprintf("%c", 92)
	dq = sprintf("%c", 34)
	bq = sprintf("%c", 96)
	dl = sprintf("%c", 36)
	out = dq
	for (i = 1; i <= length(s); i++) {
		c = substr(s, i, 1)
		if (c == "%")
			out = out "%%"
		else if (c == bs)
			out = out bs bs bs bs
		else if (c == dq || c == bq || c == dl)
			out = out bs bs c
		else
			out = out c
	}
	return out dq
}
function keyfile_escape(s,   i, c, out, bs) {
	bs = sprintf("%c", 92)
	out = ""
	for (i = 1; i <= length(s); i++) {
		c = substr(s, i, 1)
		if (c == bs)
			out = out bs bs
		else
			out = out c
	}
	return out
}
/^Exec=/ { print "Exec=" exec_arg(ENVIRON["EXEC"]); next }
/^TryExec=/ { print "TryExec=" keyfile_escape(ENVIRON["TRYEXEC"]); next }
{ print }
' "$src_dir/woodland-quickshell.desktop" >"$desktop_tmp"
chmod 0644 "$desktop_tmp"
mv -f -- "$desktop_tmp" "$desktop"
desktop_tmp=

target=$unitdir/woodland-session.target
target_tmp=$(mktemp "$unitdir/.woodland-session.target.XXXXXX")
awk '{ print }' "$src_dir/woodland-session.target" >"$target_tmp"
chmod 0644 "$target_tmp"
mv -f -- "$target_tmp" "$target"
target_tmp=

printf 'Installed:\n  %s\n  %s\n  %s\n' "$launcher" "$desktop" "$target"
printf 'Default shell command: %s\n' "$shell_cmd"
printf '\nLog out and select "Woodland (Quickshell)" in your login manager.\n'
printf 'If the session is already running, run "systemctl --user daemon-reload"\n'
printf 'or log out to load the new systemd user target.\n'
