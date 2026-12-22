#!/bin/bash
# Download and verify the immutable source bundle before requesting sudo.
set -euo pipefail
revision=9484e127520f08f04946595c69bb2af56215f6f2
checksum=81b31e77b9a10d1032dc304a1072efc003262396cf4a81ed80c56f2a592679f6
action=""
for arg in "$@"; do
  case "$arg" in
    --check | --uninstall)
      [[ -z "$action" || "$action" == "$arg" ]] || { echo 'Cannot combine --check and --uninstall.' >&2; exit 1; }
      action="$arg"
      ;;
    *) echo 'Usage: install.sh [--check|--uninstall]' >&2; exit 1 ;;
  esac
done
for dependency in curl tar sha256sum python3 sudo; do
  command -v "$dependency" >/dev/null || { echo "Missing dependency: $dependency" >&2; exit 1; }
done
command -v omarchy-restart-shell >/dev/null || { echo 'Run inside an Omarchy desktop session.' >&2; exit 1; }
cache=${XDG_CACHE_HOME:-$HOME/.cache}/vitro
mkdir -p "$cache"
work=$(mktemp -d "$cache/install.XXXXXXXX")
curl -fLsS --retry 2 "https://codeload.github.com/avillagran/vitro/tar.gz/$revision" -o "$work/source.tar.gz"
if ! printf '%s  %s\n' "$checksum" "$work/source.tar.gz" | sha256sum --check --status; then
  echo 'Archive checksum mismatch; nothing was installed.' >&2
  exit 1
fi
# GitHub's immutable archive has one top-level directory. Keep the verified
# cache for inspection rather than recursively deleting a downloaded tree.
tar -xzf "$work/source.tar.gz" -C "$work" --strip-components=1 --no-same-owner --no-same-permissions
exec bash "$work/scripts/install-local.sh" "$@"
