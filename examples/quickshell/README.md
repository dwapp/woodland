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
| `install.sh` | Checks dependencies and installs the three files below (system-wide under `/usr/local` by default, or `--user`). |
| `woodland-quickshell-session` | Launcher script: sets the session environment, starts the systemd session target, and `exec`s `woodland -s "<shell command>"`. |
| `woodland-quickshell.desktop` | `wayland-sessions/*.desktop` login-manager entry that runs the launcher. |
| `woodland-session.target` | systemd user session target that binds to `graphical-session.target` and wants `xdg-desktop-autostart.target`. |

## Quick install

From this directory, run the installer. The default is a system-wide install
so the login manager can see the session entry:

```sh
# System-wide (default): /usr/local/bin + /usr/local/share/wayland-sessions
sudo ./install.sh --shell-cmd "dms run"

# Per-user: ~/.local/bin + ~/.local/share/wayland-sessions
# Note: many login managers (e.g. SDDM/plasmalogin) do not scan
# ~/.local/share/wayland-sessions, so prefer the system-wide install.
./install.sh --user --shell-cmd "noctalia --daemon"
```

The installer checks for `woodland`, the chosen shell executable, and the
basic install tools (`awk`, `chmod`, `dirname`, `id`, `install`). If
`--shell-cmd` is omitted, it uses `WOODLAND_SHELL_CMD`, otherwise it
auto-detects the first available shell in this order: `dms run`,
`noctalia --daemon`, `qs`, `quickshell`. It patches `Exec=`/`TryExec=` to absolute
paths. See `./install.sh --help` for all options.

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

The script also exports `XDG_CURRENT_DESKTOP=woodland`,
`XDG_SESSION_DESKTOP=woodland`, and `DESKTOP_SESSION=woodland` (when not
already set by the login manager). This keeps the session out of the DDE
branch, so Woodland auto-starts `woodland-shortcutd` and its default global
shortcuts such as `Alt+Tab`. For input methods it sets the fcitx5 variables
`QT_IM_MODULES="wayland;fcitx"`, `QT_IM_MODULE=fcitx`,
`SDL_IM_MODULE=fcitx`, and `XMODIFIERS=@im=fcitx`; edit those lines if you
use a different input method framework.

### systemd user session integration

Once the compositor has created `WAYLAND_DISPLAY` and `DISPLAY`, the launcher
imports the session environment into the systemd user manager (via
`dbus-update-activation-environment --systemd`, or `systemctl --user
import-environment` as a fallback), including the input-method variables, and
starts `woodland-session.target` in the background. That target binds to `graphical-session.target` and wants
`xdg-desktop-autostart.target`, so systemd's XDG autostart generator starts
entries such as `/etc/xdg/autostart/org.fcitx.Fcitx5.desktop`. This also makes
DMS recognize that systemd owns autostart (`dms autostart status --json` reports
`"controller":"systemd"`) instead of DMS launching entries itself.

If the systemd user manager is unavailable or `woodland-session.target` is not
installed, the launcher falls back to starting `fcitx5 -d --replace` directly
when `fcitx5` is found in `PATH`. Remove that fallback block if you manage
fcitx5 separately.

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
install -Dm755 woodland-quickshell-session ~/.local/bin/woodland-quickshell-session
install -Dm644 woodland-quickshell.desktop ~/.local/share/wayland-sessions/woodland-quickshell.desktop
install -Dm644 woodland-session.target ~/.config/systemd/user/woodland-session.target

# Display managers rarely include ~/.local/bin in PATH; use an absolute Exec.
sed -i "s|^Exec=.*|Exec=$HOME/.local/bin/woodland-quickshell-session|" \
    ~/.local/share/wayland-sessions/woodland-quickshell.desktop

systemctl --user daemon-reload
```

If the login manager's `PATH` does not include the directory containing
`woodland`, update `TryExec=` to an absolute path (for example
`/usr/local/bin/woodland`).

If you use a different shell command, either edit the launcher or add an
override, for example:

```sh
export WOODLAND_SHELL_CMD="dms run"
woodland-quickshell-session
```

## 3. Troubleshooting

- Test the launch chain from a TTY before logging in:
  `WOODLAND_SHELL_CMD="noctalia --daemon" ./woodland-quickshell-session`.
- In a systemd-integrated session, check `systemctl --user is-active
  woodland-session.target xdg-desktop-autostart.target` and
  `dms autostart status --json`. If `woodland-session.target` is not loaded,
  run `systemctl --user daemon-reload` and retry.
- Inspect the running session with `wctl get_tree | jq` and
  `wctl get_focus | jq` (or `wctl dump_scene | jq` for layer-shell surfaces);
  see the main [`AGENTS.md`](../../AGENTS.md) for `wctl` usage.
- If the compositor starts but the shell does not, check the compositor log
  by running the launcher in a foreground TTY. Make sure the command is
  reachable from the login environment's `PATH`.
