# Examples

These are copy-and-edit templates, not artifacts installed by Woodland. The
core package deliberately installs only the compositor binaries and leaves
session integration to the user or a companion package. Files in this
directory are licensed under the MIT license, as indicated by their SPDX
headers.

- [quickshell/](quickshell/README.md) — run a Quickshell-based shell (Noctalia,
  DankMaterialShell, or any Quickshell config) on Woodland, with a launcher
  script, a `wayland-sessions/*.desktop` entry, a systemd user session target,
  a `woodland-portals.conf` that prefers `xdg-desktop-portal-wlr` with a gtk
  fallback (installed per-user by `install-portals-conf.sh`),
  and an `install.sh` that installs the session files system-wide.
