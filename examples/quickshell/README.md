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
| `install.sh` | Checks dependencies and installs the three files below (system-wide under `/usr/local` by default, or `--user`). Writes resolved absolute paths for `woodland` and auto-detected shells into the launcher/desktop entry. |
| `woodland-quickshell-session` | Launcher script: sets the session environment, starts the systemd session target, runs `woodland -s "<shell command>"`, and stops the target when the compositor exits. |
| `woodland-quickshell.desktop` | `wayland-sessions/*.desktop` login-manager entry that runs the launcher. |
| `woodland-session.target` | systemd user session target that binds to `graphical-session.target` and wants `xdg-desktop-autostart.target`. |

## Quick install

From this directory, run the installer. The default is a system-wide install
so the login manager can see the session entry:

```sh
# System-wide (default): /usr/local/bin + /usr/local/share/wayland-sessions
sudo ./install.sh --shell-cmd "dms run"

# Per-user: ~/.local/bin + ~/.local/share/wayland-sessions plus
# ${XDG_CONFIG_HOME:-~/.config}/systemd/user
# Note: many login managers (e.g. SDDM/plasmalogin) do not scan
# ~/.local/share/wayland-sessions, so prefer the system-wide install.
./install.sh --user --shell-cmd "noctalia --daemon"
```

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

System-wide (recommended; login managers such as SDDM/plasmalogin scan
`/usr/local/share/wayland-sessions`, not `~/.local/share/wayland-sessions`):

```sh
sudo install -Dm755 woodland-quickshell-session /usr/local/bin/woodland-quickshell-session
sudo install -Dm644 woodland-quickshell.desktop /usr/local/share/wayland-sessions/woodland-quickshell.desktop
sudo install -Dm644 woodland-session.target /usr/local/lib/systemd/user/woodland-session.target
```

Then log out and select **Woodland (Quickshell)** in your login manager. The
new user manager on the next login picks up `woodland-session.target`; if you
are testing without a full logout, run `systemctl --user daemon-reload` first.

For a per-user install (only useful if your session launcher or display
manager scans user data directories):

```sh
unitdir=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user
install -Dm755 woodland-quickshell-session ~/.local/bin/woodland-quickshell-session
install -Dm644 woodland-quickshell.desktop ~/.local/share/wayland-sessions/woodland-quickshell.desktop
install -Dm644 woodland-session.target "$unitdir/woodland-session.target"

# Display managers rarely include ~/.local/bin in PATH; use an absolute Exec.
sed -i "s|^Exec=.*|Exec=\"$HOME/.local/bin/woodland-quickshell-session\"|" \
    ~/.local/share/wayland-sessions/woodland-quickshell.desktop

systemctl --user daemon-reload
```

The snippet above quotes the launcher path for spaces. If your home path
contains `%` or another character that is special in a desktop entry, prefer
`./install.sh --user`, which applies the full `Exec=`/`TryExec=` escaping.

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
