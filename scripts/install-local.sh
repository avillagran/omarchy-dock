#!/bin/bash
set -euo pipefail
bundle=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
command -v python3 >/dev/null

action=()
do_dock=1
do_vitro=1
while (( $# > 0 )); do
  case "$1" in
    --uninstall | --check)
      if (( ${#action[@]} > 0 )) && [[ "${action[0]}" != "$1" ]]; then
        echo 'Cannot combine --check and --uninstall.' >&2
        exit 1
      fi
      action=("$1")
      ;;
    --dock-only) do_vitro=0 ;;
    --vitro-only) do_dock=0 ;;
    *) echo 'Usage: install-local.sh [--check|--uninstall] [--dock-only|--vitro-only]' >&2; exit 1 ;;
  esac
  shift
done
(( do_dock || do_vitro )) || { echo 'Cannot combine --dock-only and --vitro-only.' >&2; exit 1; }

if (( EUID == 0 )); then
  echo 'Run as your desktop user; sudo is used only for the dock file transaction.' >&2
  exit 1
fi

if (( do_dock )); then
  command -v omarchy-restart-shell >/dev/null
  sudo python3 "$bundle/scripts/apply.py" --bundle "$bundle" "${action[@]}"
  sudo python3 "$bundle/scripts/system-hook.py" --bundle "$bundle" "${action[@]}"
fi

if (( do_vitro )) && [[ -d "$bundle/vitro" ]]; then
  bash "$bundle/scripts/vitro-install.sh" --bundle "$bundle" "${action[@]}"
fi

if [[ -f "$bundle/scripts/update-notifier.sh" ]]; then
  if [[ "${action[0]:-}" != --uninstall ]] || (( do_dock && do_vitro )); then
    bash "$bundle/scripts/update-notifier.sh" --bundle "$bundle" "${action[@]}"
  fi
fi

if (( do_dock )) && [[ "${action[0]:-}" != --check ]]; then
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
