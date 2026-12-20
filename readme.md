# xfce-theme-switcher

Per-workspace light/dark theme switcher for XFCE (and XFCE plus i3). It switches GTK 2/3/4,
XFWM decorations, icon themes, and cursor themes — and optionally Qt 5/6 via
Kvantum — from a tray icon, a global hotkey, or the command line. Every layer can
be shared across workspaces or configured per workspace, and the saved theme is
re-applied automatically when you change workspaces.
Mostly "vibe-coded" using free versions of DeepSeek and Qwen in a single afternoon.

![screenshot](./Screenshot_2026-12-20_20-10-48.png)
![screenshot](./Screenshot_2026-12-20_19-08-16.png)

## Features

- **Independent theme layers**, each with a light and dark value:

  | Layer | Applied via |
  |---|---|
  | GTK 2/3 | `xsettings` → `Net/ThemeName`, `ApplicationPreferDarkTheme` |
  | GTK 4 | `~/.config/gtk-4.0/settings.ini` |
  | GNOME / libadwaita | `org.gnome.desktop.interface` (feeds xdg-desktop-portal-gtk) |
  | XFWM | `xfwm4 /general/theme` |
  | Icons | xsettings + GTK4 + GSettings |
  | Cursors | xsettings + GTK4 + GSettings + `~/.icons/default/index.theme` |
  | Qt 5/6 *(optional)* | Kvantum `kvantum.kvconfig` |

- **Per-workspace or shared** configuration for every layer.
- **Automatic re-apply on workspace change** — libwnck on XFCE, i3ipc on i3.
- **Tray icon reflects the current mode**; menu + middle-click toggle.
- **Global hotkeys** via `xfce4-keyboard-shortcuts` (validated, conflict-aware).
- **Searchable theme picker** that enumerates installed themes — no folder browsing.
- **Single-instance daemon** with a scriptable CLI.

## Requirements

Build tools: a C compiler, `make`, `pkg-config`.

| Purpose | pkg-config name | Debian/Ubuntu | Arch |
|---|---|---|---|
| GTK 3 | `gtk+-3.0` | `libgtk-3-dev` | `gtk3` |
| xfconf | `libxfconf-0` | `libxfconf-0-dev` | `xfconf` |
| GLib/GIO | `gio-2.0` | `libglib2.0-dev` | `glib2` |
| Workspace tracking | `libwnck-3.0` | `libwnck-3-dev` | `libwnck3` |
| SNI tray *(default build)* | `ayatana-appindicator3-0.1` | `libayatana-appindicator3-dev` | `libayatana-appindicator` |
| i3 *(only `USE_I3=1`)* | `i3ipc-glib-1.0` | build from source | `i3ipc-glib` (AUR) |

Runtime: `xfconfd`, `xfsettingsd`, and an SNI-capable systray (xfce4-panel ≥ 4.19
or the Status Notifier plugin). The Ayatana backend falls back to XEmbed when no
SNI host is present.

## Build

```sh
make                 # XFCE build: SNI tray + libwnck tracking
make USE_I3=1        # i3 build: XEmbed tray + i3ipc tracking (wnck fallback)
make USE_KVANTUM=1   # add the Qt 5/6 Kvantum layer (combine with USE_I3 freely)
