#!/bin/sh
# SPDX-License-Identifier: MIT
#
# Install woodland-portals.conf into the user's xdg-desktop-portal config.
# Session files (including wayland-sessions) are installed separately by
# install.sh because login managers do not scan home directories.

set -eu
umask 022

prog=${0##*/}

die() {
	printf '%s: error: %s\n' "$prog" "$*" >&2
	exit 1
}

src_dir=$(CDPATH= cd "$(dirname "$0")" && pwd) ||
	die "cannot locate the directory containing this script"

src=$src_dir/woodland-portals.conf
[ -f "$src" ] || die "missing template: $src"

[ -n "${HOME:-}" ] || die "HOME is not set; cannot determine user config paths"
command -v cmp >/dev/null 2>&1 || die "required tool not found: cmp"

case ${XDG_CONFIG_HOME:-} in
	/*) cfg_home=$XDG_CONFIG_HOME ;;
	*) cfg_home=$HOME/.config ;;
esac
case ${XDG_DATA_HOME:-} in
	/*) data_home=$XDG_DATA_HOME ;;
	*) data_home=$HOME/.local/share ;;
esac

config_dirs=${XDG_CONFIG_DIRS:-/etc/xdg}
data_dirs=${XDG_DATA_DIRS:-/usr/local/share:/usr/share}
dest=$cfg_home/xdg-desktop-portal/woodland-portals.conf

dest_same=0
dest_differs=0
other_found=0
NL='
'
checked=$NL

scan_path() {
	path=$1
	case $checked in
		*"$NL$path$NL"*) return 0 ;;
	esac
	checked=$checked$path$NL
	[ -f "$path" ] || return 0

	cmp_status=0
	cmp -s "$src" "$path" || cmp_status=$?
	case $cmp_status in
		0)
			printf 'Found existing portals config (identical): %s\n' "$path"
			if [ "$path" = "$dest" ]; then
				dest_same=1
			else
				other_found=1
			fi
			;;
		1)
			printf 'Found existing portals config (different): %s\n' "$path"
			if [ "$path" = "$dest" ]; then
				dest_differs=1
			else
				other_found=1
			fi
			;;
		*)
			die "failed to compare $path with $src"
			;;
	esac
}

scan_dir_list() {
	list=$1
	old_ifs=$IFS
	IFS=:
	for dir in $list; do
		case $dir in
			/*) scan_path "$dir/xdg-desktop-portal/woodland-portals.conf" ;;
		esac
	done
	IFS=$old_ifs
}

scan_path "$dest"
scan_path "$data_home/xdg-desktop-portal/woodland-portals.conf"
scan_dir_list "$config_dirs"
scan_path /etc/xdg-desktop-portal/woodland-portals.conf
scan_dir_list "$data_dirs"
scan_path /usr/share/xdg-desktop-portal/woodland-portals.conf

if [ "$dest_same" -eq 1 ]; then
	printf 'Already installed and up to date: %s\n' "$dest"
	exit 0
fi

if [ "$dest_differs" -eq 1 ]; then
	printf 'Existing %s differs from %s.\n' "$dest" "$src"
	if [ ! -t 0 ]; then
		die "refusing to overwrite existing config in non-interactive mode"
	fi
	printf 'Overwrite %s? [y/N] ' "$dest"
	IFS= read -r answer || answer=
	case $answer in
		y|Y|yes|YES) ;;
		*)
			printf 'Aborted; not overwritten.\n'
			exit 1
			;;
	esac
fi

if [ "$other_found" -eq 1 ]; then
	printf 'Note: installing user config at %s (higher priority than existing configs).\n' "$dest"
fi

tmp=
cleanup() {
	status=$?
	trap - EXIT HUP INT TERM
	[ -z "$tmp" ] || rm -f -- "$tmp"
	exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

install -d "$cfg_home/xdg-desktop-portal"
tmp=$(mktemp "$cfg_home/xdg-desktop-portal/.woodland-portals.conf.XXXXXX")
cat "$src" >"$tmp"
chmod 0644 "$tmp"
mv -f -- "$tmp" "$dest"
tmp=
printf 'Installed: %s\n' "$dest"
