# Vitro

A native Hyprland 3D window-management suite and live Dock extension for **Omarchy** — bringing 3D Switcher, interactive 10-workspace Overview, Desktop Widgets, Show Desktop, 8 custom Grab/Drag effects, Magnetic Snap, HDR color management, and live Dock window previews, all surviving system upgrades automatically.

![Live previews and the size control](https://github.com/avillagran/vitro/releases/download/v0.1.0/after.png)

[Watch the dock demo](https://github.com/avillagran/vitro/releases/download/v0.1.0/dock-demo.mp4) · [Upstream dock PR](https://github.com/omacom/omarchy/pull/18712)

## Install (one-liner)

```bash
curl -fsSL https://raw.githubusercontent.com/avillagran/vitro/main/install.sh | bash
```

Run from a terminal in your Omarchy desktop session. The installer downloads a pinned source archive, verifies its SHA-256, installs the reversible Omarchy Dock extension and `pacman` upgrade hooks (asking for `sudo` only for that transaction), builds and loads the Vitro Hyprland plugin against your installed Hyprland headers, enables lightweight release notifications, and restarts the Omarchy shell.

### Options

```bash
# Dry-run compatibility and build dependency check (changes nothing)
curl -fsSL https://raw.githubusercontent.com/avillagran/vitro/main/install.sh | bash -s -- --check

# Uninstall everything cleanly (restores original stock dock and removes hooks/timers)
curl -fsSL https://raw.githubusercontent.com/avillagran/vitro/main/install.sh | bash -s -- --uninstall
```

## What's included

Every install includes both the **Vitro Hyprland plugin** and the **Omarchy Dock extension**:

### Vitro (Hyprland plugin)

- **3D Window Switcher** (`Alt+Tab` / `Alt+Shift+Tab`, or 3-finger swipe down): live 3D previews in four styles (`Noria`, `Reel`, `Cradle`, `Sounding`), close with `X`, plus hover-only Desktop/Pin capsule controls.
- **3D Workspace Overview** (`Super+Alt+O`, or 3-finger swipe up): interactive 3D overview with up to 10 workspaces (occupied + empty glass drop targets), smooth 3D card transitions on scroll, dedicated bottom **Desktop** bar for desktop-anchored widgets, pinned widgets visible across all workspace previews, and maximized-window support.
- **Desktop Widgets**: drop any window onto the desktop (`D`, top edge, or hover badge) and lift it back anytime; scroll the mouse wheel on the empty desktop to switch workspaces (`1..10`).
- **Show Desktop** (`Super+Alt+D`, or 4-finger pinch / vertical swipe): `Thumbs` (3D live spines along screen edges) and `Edges` (perimeter peek).
- **Window Drag Effects & Magnetic Snap**: 8 interactive grab/drag effects (`Glass`, `Cloth`, `Accordion`, `Echoes`, `Emulsion`, `Deck`, `Peel`, `Threads`) plus `Tilt` and `Off`.
- **HDR & 10-bit/FP16 Native:** preserves input framebuffer `DRMFormat` and `imageDescription` across off-screen FBOs and snapshots.
- **Live Settings Panel** (`Super+Alt+,`): tweak switcher style, look, labels, overview, drag effects (`Windows → Drag fx`), and gestures live.
- **Glance & Reset**: `Super+Alt+Z` toggles a compact remembered floating size; `Super+Alt+R` resets all transforms.

### Omarchy Dock extension

- One slanted indicator segment per window, up to six; minimized windows are dimmed.
- Hover an app to browse its live windows; the selected preview highlights its indicator.
- Click a preview to focus its window; middle-click to close it.
- Stay over the previews for five seconds to reveal the size slider (45%–175%, limited by the screen, persisted between sessions).
- Motion follows Omarchy's animation setting.

## System upgrade persistence & update notifications

- **Automatic `pacman` PostTransaction hooks** (`/etc/pacman.d/hooks/99-vitro-dock.hook` and `99-vitro-hyprland.hook`): whenever `omarchy-update` / `pacman -Syu` upgrades `/usr/share/omarchy/shell/plugins/dock/*`, Vitro automatically re-applies the dock extension from the verified cached bundle under `/var/lib/omarchy-dock-overlay/bundle/` and restarts the shell. If an incompatible upstream change ever prevents a clean patch, the stock dock stays intact and you get a desktop notification to update Vitro.
- **Automatic Hyprland ABI rebuild:** `vitro-load` tracks the Hyprland version `vitro.so` was built against (`~/.local/lib/vitro/hyprland.version`) and automatically rebuilds `vitro.so` from cached sources (`~/.local/share/vitro/src-bundle/`) whenever Hyprland upgrades.
- **Release notifications:** a lightweight `systemd --user` timer (`vitro-update.timer`, 60 s after login and every 12 h) checks GitHub Releases and sends a desktop notification once when a newer version of Vitro is available (manual check: `~/.local/bin/vitro-check-update --force`).

## Requirements & supported Omarchy builds

- **Build dependencies:** `base-devel`, `cmake`, `pkgconf`, and the Hyprland/Wayland development headers shipped with Omarchy (`sudo pacman -S --needed base-devel cmake pkgconf`).
- **Supported Omarchy dock builds:**
  - Omarchy `4.5.0`, `4.6.0-rc1`, `4.6.0-rc2`, `4.6.0` / `4.6.1`, `quattro` (`cb80d8026`), and newer builds where `variants/quattro.patch` applies cleanly with `--fuzz=0`.
  - Compatibility is checked against exact SHA-256 hashes (x86_64 and aarch64 share the same QML sources). Unrecognized or locally edited dock files are never overwritten.

## Uninstall

```bash
curl -fsSL https://raw.githubusercontent.com/avillagran/vitro/main/install.sh | bash -s -- --uninstall
```

Restores the exact stock dock files present before the first managed install, removes `/etc/pacman.d/hooks/99-vitro-*.hook` and `/var/lib/omarchy-dock-overlay/bundle`, unloads `vitro.so`, removes `~/.local/lib/vitro/`, `~/.local/bin/vitro-load`, `~/.local/bin/vitro-check-update`, `vitro-update.{service,timer}`, `~/.local/share/vitro/`, and `~/.config/hypr/vitro-autoload.lua`, strips the managed block from `~/.config/hypr/bindings.lua`, and removes `~/.config/hypr/vitro.lua` only if it is still the unmodified installer default.

## Inspect or install locally

```bash
git clone https://github.com/avillagran/vitro.git
cd vitro
./scripts/install-local.sh --check
./scripts/install-local.sh
./scripts/install-local.sh --uninstall
```

## Development & tests

```bash
bash -n install.sh scripts/install-local.sh scripts/vitro-install.sh scripts/post-upgrade.sh scripts/update-notifier.sh
python3 -m unittest discover -s tests -v
```

`tests/fixtures/` holds the stock dock files of each supported build. Tests run in isolated temporary directories and do not modify your desktop.

## License

- Dock extension and installer tooling: based on [Omarchy](https://github.com/omacom/omarchy) under the MIT license ([LICENSE](LICENSE)).
- Vitro Hyprland plugin (`vitro/`): MIT license ([vitro/LICENSE](vitro/LICENSE)).
