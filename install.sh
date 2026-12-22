#!/bin/bash
# Download and verify the immutable source bundle before requesting sudo.
set -euo pipefail
revision=de002e3c4332a2455192c9e9c1f8a3ed2f4924fa
checksum=c5589b476b15f245215d0ddc7cb8cca4867bd4004d53af428764ccc0f31c6760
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
