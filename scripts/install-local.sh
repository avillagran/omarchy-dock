#!/bin/bash
set -euo pipefail
bundle=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
command -v python3 >/dev/null
command -v omarchy-restart-shell >/dev/null
case "${1:-}" in
  '') action=() ;;
  --uninstall | --check) action=("$1") ;;
  *) echo 'Usage: install-local.sh [--uninstall|--check]' >&2; exit 1 ;;
esac
(( $# <= 1 )) || exit 1
if (( EUID == 0 )); then
  echo 'Run as your desktop user; sudo is used only for the file transaction.' >&2
  exit 1
fi
sudo python3 "$bundle/scripts/apply.py" --bundle "$bundle" "${action[@]}"
if [[ ${1:-} != --check ]]; then
  # A busy shell can take longer to exit than the restart waits for, and the
  # fresh one then refuses to start beside it, leaving no shell at all.
  # Retry until a shell is running again.
  shell_running() { sleep 3; pgrep -f 'quickshell .*-p [^ ]*/shell$' >/dev/null; }
  for attempt in 1 2 3; do
    omarchy-restart-shell && shell_running && exit 0
    shell_running && exit 0
    echo "Shell restart attempt $attempt left no shell running; retrying." >&2
    sleep 5
  done
  echo 'The Omarchy shell is not running; start it with: omarchy-restart-shell' >&2
  exit 1
fi
