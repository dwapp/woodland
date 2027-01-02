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

cfg_home=${XDG_CONFIG_HOME:-$HOME/.config}
data_home=${XDG_DATA_HOME:-$HOME/.local/share}
dest=$cfg_home/xdg-desktop-portal/woodland-portals.conf

dest_same=0
dest_differs=0
other_found=0

for path in \
	"$dest" \
	"$data_home/xdg-desktop-portal/woodland-portals.conf" \
	/etc/xdg/xdg-desktop-portal/woodland-portals.conf \
	/usr/local/share/xdg-desktop-portal/woodland-portals.conf \
	/usr/share/xdg-desktop-portal/woodland-portals.conf; do
	[ -f "$path" ] || continue
	if cmp -s "$src" "$path"; then
		printf 'Found existing portals config (identical): %s\n' "$path"
		if [ "$path" = "$dest" ]; then
			dest_same=1
		else
			other_found=1
		fi
	else
		printf 'Found existing portals config (different): %s\n' "$path"
		if [ "$path" = "$dest" ]; then
			dest_differs=1
		else
			other_found=1
		fi
	fi
done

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

install -Dm644 "$src" "$dest"
printf 'Installed: %s\n' "$dest"
