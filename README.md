# Omarchy Dock previews

Live window previews and small slanted window indicators for Omarchy's floating-workspace dock.

![Live previews and the size control](https://github.com/avillagran/omarchy-dock/releases/download/v0.1.0/after.png)

[Watch the demo](https://github.com/avillagran/omarchy-dock/releases/download/v0.1.0/dock-demo.mp4) · [Upstream PR](https://github.com/omacom/omarchy/pull/18712)

- One indicator segment per window, up to six; minimized windows are dimmed.
- Hover an app to browse its live windows. The selected preview highlights its indicator.
- Click a preview to focus its window; middle-click to close it.
- Stay over the previews for five seconds to reveal the size slider: beside a horizontal dock or below a vertical dock. Resize from 45% to 175%, limited by the screen, and keep the setting between sessions.
- Motion follows Omarchy's animation setting.

## Install

```bash
curl -fsSL https://raw.githubusercontent.com/avillagran/omarchy-dock/v0.2.2/install.sh | bash
```

Run from a terminal in your Omarchy desktop session. The installer downloads a pinned source archive, verifies its SHA-256, and asks for sudo only to apply the file transaction. The shell restarts afterward.

This is a source overlay for the built-in dock, not a marketplace plugin. It replaces five files (and removes an unowned leftover `Halo.qml`) under `/usr/share/omarchy/shell/plugins/dock` and keeps their previous contents under `/var/lib/omarchy-dock-overlay`. It does not change your pins or dock position. Omarchy package upgrades may replace the overlay. Reinstall only when the installer recognizes the package revision; it stops on unrecognized or locally edited dock files.

Supported builds:

- Omarchy 4.5.0 (`ac2690cd7`)
- Omarchy 4.6.0-rc1 (the packaged `4.6.0rc1` dock, tag `v4.6.0-rc1`, `745271ccd`)
- Omarchy 4.6.0-rc2 and quattro as of `e785eec3a` (tag `v4.6.0-rc2`, `c3bc97e5a`)
- quattro as of `cb80d8026`
- Newer quattro builds, when the bundled patch (`variants/quattro.patch`) applies cleanly to the installed files. The installer applies it to a scratch copy first with `patch --dry-run --fuzz=0` (offsets are fine, fuzz is not). If anything fails to apply, nothing is changed.

Compatibility is checked against the actual file hashes, not just the package version or CPU architecture. x86_64 and aarch64 use the same QML sources. `--check` tells you which path would be used (an exact build or the patch) or why the installer refuses. The patch path needs the `patch` tool (part of `base-devel`).

Leftovers of an older hand-copied overlay (`WindowIndicator.qml`, `WindowPeek.qml` and the unused `Halo.qml`) are common after a package upgrade. When the three package files are recognized and no package owns the leftovers (`pacman -Qo`), the installer backs them up into the receipt directory first; `Halo.qml` is then removed, and the other two are replaced. Uninstall puts them back as they were. Leftovers that a package owns stop the install.

If a package upgrade already replaced the overlay with stock files, the old receipt is stale: `--check` says so, install archives the receipt and its backups into `archive-<timestamp>/` under `/var/lib/omarchy-dock-overlay` (moved, never deleted) before a fresh install, and `--uninstall` archives them and reports the dock is already stock without restoring old backups. Files that match neither the receipt nor a known stock set are treated as local edits and refused.

The standard clone API does not expose the dock's app library and configuration access on these revisions, so this preview release uses an explicit, reversible overlay rather than a partially functioning third-party clone.

## Uninstall

```bash
curl -fsSL https://raw.githubusercontent.com/avillagran/omarchy-dock/v0.2.2/install.sh | bash -s -- --uninstall
```

This restores the exact files present before the first managed installation. If an Omarchy update or local edit has changed any managed file, uninstall stops rather than overwriting it. Backups remain available for inspection.

If you already installed an experimental copy of these exact sources by hand, that copy becomes the rollback baseline. To return to the stock dock after that, reinstall the Omarchy package instead.

## Inspect or install locally

```bash
git clone https://github.com/avillagran/omarchy-dock.git
cd omarchy-dock
./scripts/install-local.sh --check
./scripts/install-local.sh
./scripts/install-local.sh --uninstall
```

The source variants are in `variants/`; their original and installed file hashes are in `variants.json`, and `variants/quattro.patch` is the fallback for newer quattro builds. The receipt records the before and after hashes, so uninstall restores the exact previous files and refuses if any of them changed since. `scripts/apply.py` validates the complete transaction before changing the dock. It rejects symlinks and preserves package updates, supports upgrades without replacing the original backup, and rolls back if a write fails.

## Development

```bash
python3 -m unittest discover -s tests -v
```

`tests/fixtures/` holds the stock dock files of each supported build, used as realistic originals. Tests use small retained fixture directories under `~/.cache/omarchy-dock-tests` (or `$TMPDIR`) and never recursively remove trees. No live desktop is changed by these tests.

The code is based on [Omarchy](https://github.com/omacom/omarchy), under its MIT license. The upstream contribution contains the dock changes only; this repository adds distribution and rollback tooling.
