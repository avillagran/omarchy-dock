# Omarchy Dock & Vitro

Live window previews and slanted window indicators for Omarchy's dock, bundled with **Vitro** — a native Hyprland plugin adding a 3D window switcher, workspace overview, desktop widgets, Show Desktop, magnetic window snap, and grab/drag effects.

![Live previews and the size control](https://github.com/avillagran/omarchy-dock/releases/download/v0.1.0/after.png)

[Watch the dock demo](https://github.com/avillagran/omarchy-dock/releases/download/v0.1.0/dock-demo.mp4) · [Upstream dock PR](https://github.com/omacom/omarchy/pull/18712)

## Install (one-liner)

```bash
curl -fsSL https://raw.githubusercontent.com/avillagran/omarchy-dock/main/install.sh | bash
```

Run from a terminal in your Omarchy desktop session. The installer downloads a pinned source archive, verifies its SHA-256, applies the reversible dock overlay (asking for `sudo` only for that transaction), installs automatic `pacman` upgrade hooks so updates never erase the dock overlay, builds and loads Vitro against your installed Hyprland headers, enables lightweight release notifications, and restarts the Omarchy shell.

### Options

Pass flags after `bash -s --`:

```bash
# Dry-run compatibility and build dependency check (changes nothing)
curl -fsSL https://raw.githubusercontent.com/avillagran/omarchy-dock/main/install.sh | bash -s -- --check

# Install only the dock overlay or only Vitro
curl -fsSL https://raw.githubusercontent.com/avillagran/omarchy-dock/main/install.sh | bash -s -- --dock-only
curl -fsSL https://raw.githubusercontent.com/avillagran/omarchy-dock/main/install.sh | bash -s -- --vitro-only

# Uninstall everything cleanly
curl -fsSL https://raw.githubusercontent.com/avillagran/omarchy-dock/main/install.sh | bash -s -- --uninstall
```

You can also combine `--uninstall` or `--check` with `--dock-only` or `--vitro-only`.

## What's included

### Omarchy Dock previews

- One indicator segment per window, up to six; minimized windows are dimmed.
- Hover an app to browse its live windows; the selected preview highlights its indicator.
- Click a preview to focus its window; middle-click to close it.
- Stay over the previews for five seconds to reveal the size slider (45%–175%, limited by the screen, persisted between sessions).
- Motion follows Omarchy's animation setting.

### Vitro (Hyprland plugin)

- **3D Window Switcher** (`Alt+Tab` / `Alt+Shift+Tab`, or 3-finger swipe down): live 3D previews in four styles (`Noria`, `Reel`, `Cradle`, `Sounding`), close with `X`, plus hover-only Desktop/Pin capsule controls.
- **3D Overview** (`Super+Alt+O`, or 3-finger swipe up): interactive workspace overview with hover-only Desktop/Pin controls (`D` / `P`).
- **Desktop Widgets**: drop any window onto the desktop (`D` or hover badge) and lift it back anytime.
- **Show Desktop** (`Super+Alt+D`, or 4-finger pinch / vertical swipe): `Thumbs` (3D live spines along screen edges) and `Edges` (perimeter peek).
- **Window Drag Effects & Magnetic Snap**: 8 interactive grab/drag effects (`Glass`, `Cloth`, `Accordion`, `Echoes`, `Emulsion`, `Deck`, `Peel`, `Threads`) plus `Tilt` and `Off`.
- **Live Settings Panel** (`Super+Alt+,`): tweak switcher style, look, labels, overview, drag effects (`Windows → Drag fx`), and gestures live.
- **Glance & Reset**: `Super+Alt+Z` toggles a compact remembered floating size; `Super+Alt+R` resets all transforms.

## Requirements & how it works

### Dock overlay

This is a reversible source overlay for the built-in dock under `/usr/share/omarchy/shell/plugins/dock` (backups and receipts live under `/var/lib/omarchy-dock-overlay`). It does not change your pins or dock position.

Supported Omarchy builds:

- Omarchy 4.5.0 (`ac2690cd7`)
- Omarchy 4.6.0-rc1 (`745271ccd`)
- Omarchy 4.6.0-rc2 and quattro as of `e785eec3a` (`c3bc97e5a`)
- Omarchy 4.6.0 (`omarchy 4.6.0-1`)
- quattro as of `cb80d8026`
- Newer quattro / 4.6.0-rc3+ builds where `variants/quattro.patch` applies cleanly with `patch --dry-run --fuzz=0` (requires `patch` from `base-devel`).

Compatibility is checked against actual file hashes (x86_64 and aarch64 share the same QML sources). Unrecognized or locally edited dock files are left untouched. Stale receipts left behind by an Omarchy package upgrade are automatically archived under `/var/lib/omarchy-dock-overlay/archive-<timestamp>/` before reinstalling or uninstalling.

### Automatic persistence across system updates & update notifications

- **Pacman PostTransaction hooks** (`/etc/pacman.d/hooks/99-omarchy-dock.hook` and `99-omarchy-dock-vitro.hook`): whenever `omarchy` updates the dock files, the cached verified bundle under `/var/lib/omarchy-dock-overlay/bundle/` automatically re-applies the overlay (leaving the stock dock untouched and sending a notification if an upstream change requires a newer release).
- **Vitro automatic ABI rebuild:** `vitro-load` tracks the Hyprland version `vitro.so` was built against (`~/.local/lib/vitro/hyprland.version`) and automatically rebuilds `vitro.so` from cached sources when Hyprland upgrades.
- **Release notifications:** a lightweight `systemd --user` timer (`omarchy-dock-update.timer`, 60 s after login and every 12 h) checks GitHub Releases and sends a desktop notification once when a newer version is available.

### Vitro plugin

Vitro is compiled locally against your installed Hyprland headers so its ABI always matches your system:

- Build dependencies: `base-devel`, `cmake`, `pkgconf`, and the Hyprland/Wayland development headers shipped with Omarchy (`sudo pacman -S --needed base-devel cmake pkgconf`).
- Installed files (all user-local, no `sudo` required):
  - `~/.local/lib/vitro/vitro.so`
  - `~/.local/bin/vitro-load`
  - `~/.config/hypr/vitro-autoload.lua` (loads Vitro asynchronously on `hyprland.start`)
  - `~/.config/hypr/vitro.lua` (default config and keybindings; preserved on `--uninstall` if you customize it)
  - A managed `BEGIN VITRO` / `END VITRO` block in `~/.config/hypr/bindings.lua`
- If your `hyprland` package was upgraded since you logged in, Vitro builds against the newer headers and will autoload automatically on your next login or reboot.

## Uninstall

```bash
curl -fsSL https://raw.githubusercontent.com/avillagran/omarchy-dock/main/install.sh | bash -s -- --uninstall
```

- **Dock & hooks**: restores the exact files present before the first managed installation and removes `/etc/pacman.d/hooks/99-omarchy-dock*.hook` and `/var/lib/omarchy-dock-overlay/bundle`.
- **Vitro & notifier**: unloads `vitro.so`, removes `~/.local/lib/vitro/`, `~/.local/bin/vitro-load`, `~/.local/bin/omarchy-dock-check-update`, the `omarchy-dock-update.{service,timer}` user units, `~/.local/share/omarchy-dock/`, and `~/.config/hypr/vitro-autoload.lua`, strips the managed block from `~/.config/hypr/bindings.lua`, and removes `~/.config/hypr/vitro.lua` only if it is still the unmodified installer default.

## Inspect or install locally

```bash
git clone https://github.com/avillagran/omarchy-dock.git
cd omarchy-dock
./scripts/install-local.sh --check
./scripts/install-local.sh
./scripts/install-local.sh --uninstall
```

## Development & tests

```bash
bash -n install.sh scripts/install-local.sh scripts/vitro-install.sh
python3 -m unittest discover -s tests -v
```

`tests/fixtures/` holds the stock dock files of each supported build. Tests run in isolated temporary directories and do not modify your desktop.

## License

- Dock overlay and installer tooling: based on [Omarchy](https://github.com/omacom/omarchy) under the MIT license ([LICENSE](LICENSE)).
- Vitro plugin (`vitro/`): MIT license ([vitro/LICENSE](vitro/LICENSE)).
