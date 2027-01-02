# Quickshell-based shells on Woodland

Woodland ships only the compositor and `woodland-shortcutd`; it does not
install a session entry. Quickshell-based shells (Noctalia,
DankMaterialShell, your own `~/.config/quickshell/*` config, etc.) likewise
do not provide a Woodland session. This directory contains copy-and-edit
templates that start Woodland and then launch your shell.

Nothing here is installed by `meson install`. Copy the files and adjust the
paths and shell command for your system.

| File | Purpose |
| --- | --- |
| `install.sh` | Checks dependencies and installs the session launcher, desktop entry, and systemd user session target system-wide under `/usr/local` (requires root). Writes resolved absolute paths for `woodland` and auto-detected shells into the launcher/desktop entry. |
| `install-portals-conf.sh` | Installs `woodland-portals.conf` into `~/.config/xdg-desktop-portal/` (or `$XDG_CONFIG_HOME/xdg-desktop-portal/`). Reports existing copies in home, `XDG_CONFIG_DIRS`, `XDG_DATA_DIRS`, and portal's build-time `/etc/xdg-desktop-portal` and `/usr/share/xdg-desktop-portal` directories with whether they match the template, and asks before overwriting a differing user config. Runs as the user and requires no root. |
| `woodland-quickshell-session` | Launcher script: sets the session environment, starts the systemd session target, runs `woodland -s "<shell command>"`, and stops the target when the compositor exits. |
| `woodland-quickshell.desktop` | `wayland-sessions/*.desktop` login-manager entry that runs the launcher. |
| `woodland-session.target` | systemd user session target that binds to `graphical-session.target` and wants `xdg-desktop-autostart.target`. |
| `woodland-portals.conf` | xdg-desktop-portal backend selection for `XDG_CURRENT_DESKTOP=woodland`: prefer `wlr`, falling back to `gtk` for portals that `wlr` does not implement. |

## Quick install

From this directory, run the installers:

```sh
# Session files (requires root): /usr/local/bin,
# /usr/local/share/wayland-sessions, /usr/local/lib/systemd/user
sudo ./install.sh --shell-cmd "dms run"

# Portal config (run as the user): ~/.config/xdg-desktop-portal
./install-portals-conf.sh
```

`install.sh` does not support `--user`: login managers do not scan home
directories for `wayland-sessions` entries. Portal configuration is separate
because it is per-user config and belongs under `$XDG_CONFIG_HOME`.

The installer requires `woodland` and the basic install tools (`awk`, `chmod`,
`dirname`, `id`, `install`, `mktemp`, `mv`, `rm`). If `--shell-cmd` is omitted,
it uses `WOODLAND_SHELL_CMD`; otherwise it auto-detects the first available
shell in this order: `dms run`, `noctalia --daemon`, `qs`, `quickshell`, and
writes its resolved absolute path into the launcher.

Explicit `--shell-cmd` / `WOODLAND_SHELL_CMD` values are kept as shell source
and checked with `sh -n`; the executable is not looked up at install time, so
make sure it is reachable from the login environment's `PATH` (or use an
absolute path in the command). The installer writes the resolved absolute path
of `woodland` into the launcher, and writes escaped absolute `Exec=`/`TryExec=`
values into the desktop entry. See `./install.sh --help` for all options.

The manual steps below remain available if you prefer to install the files
yourself.

## 1. Pick your shell command

`woodland -s COMMAND` runs `COMMAND` through `sh -c` after the Wayland and
X11 sockets are ready, so the shell inherits `WAYLAND_DISPLAY` and `DISPLAY`.
The launcher defaults to `noctalia --daemon`; override it by editing
`shell_cmd` in the script or by exporting `WOODLAND_SHELL_CMD`.

Common values:

| Shell | Command |
| --- | --- |
| Noctalia | `noctalia --daemon` |
| DankMaterialShell | `dms run` |
| Any Quickshell config | `qs -c <config-name>` (for `~/.config/quickshell/<config-name>/shell.qml`) |
| Quickshell config by path | `qs -p /path/to/shell.qml` |

The script unconditionally exports `XDG_CURRENT_DESKTOP=woodland`,
`XDG_SESSION_DESKTOP=woodland`, and `DESKTOP_SESSION=woodland`. This keeps the
session out of the DDE branch even when launched manually from an inherited
DDE environment, so Woodland auto-starts `woodland-shortcutd` and its default
global shortcuts such as `Alt+Tab`. For input methods it sets the fcitx5 variables
`QT_IM_MODULES="wayland;fcitx"`, `QT_IM_MODULE=fcitx`,
`SDL_IM_MODULE=fcitx`, and `XMODIFIERS=@im=fcitx`; edit those lines if you
use a different input method framework.

### systemd user session integration

Once the compositor has created `WAYLAND_DISPLAY` and `DISPLAY`, the launcher
imports the session environment into the systemd user manager (via
`dbus-update-activation-environment --systemd`, or `systemctl --user
import-environment` as a fallback), including the input-method variables, and
starts `woodland-session.target` synchronously before launching the shell. That
target binds to `graphical-session.target` and wants
`xdg-desktop-autostart.target`, so systemd's XDG autostart generator starts
entries such as
`/etc/xdg/autostart/org.fcitx.Fcitx5.desktop`. This also makes DMS recognize
that systemd owns autostart (`dms autostart status --json` reports
`"controller":"systemd"`) instead of DMS launching entries itself.

When the compositor exits, the launcher stops `woodland-session.target` so the
session's autostart services do not linger in a persistent systemd user
manager. If the systemd user manager is unavailable, `woodland-session.target`
is not installed, or environment import / target activation fails, the launcher
falls back to starting `fcitx5 -d --replace` directly when `fcitx5` is found in
`PATH`. Remove that fallback block if you manage fcitx5 separately.

The systemd target is per-user and assumes one graphical session per user. If
`graphical-session.target` or `xdg-desktop-autostart.target` is already active,
the launcher skips systemd integration and input-method startup rather than
overwriting the existing session's environment. Set
`WOODLAND_DISABLE_SYSTEMD=1` to skip systemd integration explicitly (for
example when testing from a TTY before logging in).

## 2. Install a login-manager session

The `wayland-sessions/*.desktop` entry must be installed system-wide: login
managers such as SDDM/plasmalogin scan `/usr/local/share/wayland-sessions`
or `/usr/share/wayland-sessions`, not `~/.local/share/wayland-sessions`.

```sh
sudo install -Dm755 woodland-quickshell-session /usr/local/bin/woodland-quickshell-session
sudo install -Dm644 woodland-quickshell.desktop /usr/local/share/wayland-sessions/woodland-quickshell.desktop
sudo install -Dm644 woodland-session.target /usr/local/lib/systemd/user/woodland-session.target
```

Then log out and select **Woodland (Quickshell)** in your login manager. The
new user manager on the next login picks up `woodland-session.target`; if you
are testing without a full logout, run `systemctl --user daemon-reload` first.

The portal config is installed separately as user config:

```sh
./install-portals-conf.sh
```

or manually:

```sh
install -Dm644 woodland-portals.conf \
    "${XDG_CONFIG_HOME:-$HOME/.config}/xdg-desktop-portal/woodland-portals.conf"
```

If the login manager's `PATH` does not include the directory containing
`woodland`, edit `woodland_bin=woodland` in the installed launcher to the
absolute path (for example `/usr/local/bin/woodland`), and update `TryExec=` to
that path as well. `./install.sh` already does this for you and also writes the
resolved absolute path for auto-detected shell commands.

If you use a different shell command, either edit the launcher or add an
override, for example:

```sh
export WOODLAND_SHELL_CMD="dms run"
woodland-quickshell-session
```

## 3. Troubleshooting

- Test the launch chain from a TTY before logging in:
  `WOODLAND_DISABLE_SYSTEMD=1 WOODLAND_SHELL_CMD="noctalia --daemon" ./woodland-quickshell-session`.
  Without `WOODLAND_DISABLE_SYSTEMD=1`, the launcher skips systemd integration
  automatically if another graphical session is already active.
- In a systemd-integrated session, check `systemctl --user is-active
  woodland-session.target xdg-desktop-autostart.target` while the session is
  running, and confirm both become inactive after the compositor exits. Check
  `dms autostart status --json`; if `woodland-session.target` is not loaded,
  run `systemctl --user daemon-reload` and retry.
- Inspect the running session with `wctl get_tree | jq` and
  `wctl get_focus | jq` (or `wctl dump_scene | jq` for layer-shell surfaces);
  see the main [`AGENTS.md`](../../AGENTS.md) for `wctl` usage.
- If the compositor starts but the shell does not, check the compositor log
  by running the launcher in a foreground TTY. Make sure the command is
  reachable from the login environment's `PATH`.
