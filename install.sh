#!/bin/bash
# Download and verify the immutable source bundle before requesting sudo.
set -euo pipefail
revision=92fa092464984cb2cb2ead7995634f901908b321
checksum=3a5aa460eb62e8f12fdb2b278e93e98c9e67e0220a81fa2b858a429f692623a5
do_dock=1
do_vitro=1
action=""
for arg in "$@"; do
  case "$arg" in
    --check | --uninstall)
      [[ -z "$action" || "$action" == "$arg" ]] || { echo 'Cannot combine --check and --uninstall.' >&2; exit 1; }
      action="$arg"
      ;;
    --dock-only) do_vitro=0 ;;
    --vitro-only) do_dock=0 ;;
    *) echo 'Usage: install.sh [--check|--uninstall] [--dock-only|--vitro-only]' >&2; exit 1 ;;
  esac
done
(( do_dock || do_vitro )) || { echo 'Cannot combine --dock-only and --vitro-only.' >&2; exit 1; }
for dependency in curl tar sha256sum python3; do
  command -v "$dependency" >/dev/null || { echo "Missing dependency: $dependency" >&2; exit 1; }
done
if (( do_dock )); then
  command -v sudo >/dev/null || { echo 'Missing dependency: sudo' >&2; exit 1; }
  command -v omarchy-restart-shell >/dev/null || { echo 'Run inside an Omarchy desktop session.' >&2; exit 1; }
fi
cache=${XDG_CACHE_HOME:-$HOME/.cache}/omarchy-dock
mkdir -p "$cache"
work=$(mktemp -d "$cache/install.XXXXXXXX")
curl -fLsS --retry 2 "https://codeload.github.com/avillagran/omarchy-dock/tar.gz/$revision" -o "$work/source.tar.gz"
if ! printf '%s  %s\n' "$checksum" "$work/source.tar.gz" | sha256sum --check --status; then
  echo 'Archive checksum mismatch; nothing was installed.' >&2
  exit 1
fi
# GitHub's immutable archive has one top-level directory. Keep the verified
# cache for inspection rather than recursively deleting a downloaded tree.
tar -xzf "$work/source.tar.gz" -C "$work" --strip-components=1 --no-same-owner --no-same-permissions
exec bash "$work/scripts/install-local.sh" "$@"
