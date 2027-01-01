# Woodland

Woodland is a lightweight, general-purpose Wayland compositor built for efficiency and simplicity.

## Goals

1. **Treeland Ecosystem & DDE**: Compatible with the treeland ecosystem, capable of running the Deepin Desktop Environment (DDE) with standard single-user session support and unadorned visual effects.
2. **Modern & Lightweight Desktops**: First-class support for running Noctalia, Quickshell-based shells, and LXQt.
3. **Target Platforms**: Prioritizes deepin and Arch Linux distributions.

## Running a Session

Woodland ships only the compositor binary and deliberately installs no session
entry points, because every desktop environment needs a different launch chain.

### DDE

Running DDE on Woodland requires two companion packages:

- [`woodland-dde-session`](https://github.com/dwapp/woodland-dde-session) — DDE
  session integration: login-manager entries (including a debug session), the
  `woodland-session` wrapper around `dde-session`, and the systemd user units
  hooked into `dde-session-pre.target`.
- [`woodland-dde-lock`](https://github.com/dwapp/woodland-dde-lock) — DDE
  lock-screen integration.

Install both packages, then select **Woodland** in your login manager.

### Quickshell-based shells

Quickshell-based shells (Noctalia and friends) do not provide a Woodland
session, and Woodland does not ship one either. Write your own session entry —
a `wayland-sessions/*.desktop` file or a systemd user service — that starts
`woodland` and then launches the shell. Copy-and-edit examples (session entry,
launcher script, systemd user session target, and installer) are in
[`examples/quickshell/`](examples/quickshell/README.md).

## Development Status

This project is developed with AI assistance, primarily utilizing **Gemini 3.8 Flash** and **DeepSeek V4.1 Flash**.

Woodland is actively under development and is **not recommended for production use**.

## License

GPL-2.0-only
