#!/bin/bash
# Pacman PostTransaction handler for Omarchy Dock & Vitro.
# Always exits 0 so system package upgrades are never aborted.
set -uo pipefail

mode="${1:-dock}"
bundle="${OMARCHY_DOCK_BUNDLE:-$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)}"
state="${OMARCHY_DOCK_STATE:-/var/lib/omarchy-dock-overlay}"
target="${OMARCHY_DOCK_TARGET:-/usr/share/omarchy/shell/plugins/dock}"
needs_update_file="$state/dock-needs-update"
hypr_upgraded_file="$state/hyprland-upgraded"

# Deliver a desktop notification to active graphical user sessions (best-effort, non-blocking).
notify_active_users() {
  local urgency="$1"
  local title="$2"
  local body="$3"
  if [[ -n "${OMARCHY_DOCK_NOTIFY_CMD:-}" ]]; then
    "$OMARCHY_DOCK_NOTIFY_CMD" -a "Omarchy Dock" -u "$urgency" "$title" "$body" >/dev/null 2>&1 || true
    return 0
  fi
  command -v notify-send >/dev/null 2>&1 || return 0
  local run_dir uid user bus
  for run_dir in /run/user/*; do
    [[ -d "$run_dir" ]] || continue
    uid="${run_dir##*/}"
    [[ "$uid" =~ ^[0-9]+$ ]] && (( uid >= 1000 )) || continue
    bus="$run_dir/bus"
    [[ -S "$bus" ]] || continue
    user=$(id -nu "$uid" 2>/dev/null || true)
    [[ -n "$user" ]] || continue
    if command -v runuser >/dev/null 2>&1; then
      timeout 3 runuser -u "$user" -- env \
        XDG_RUNTIME_DIR="$run_dir" \
        DBUS_SESSION_BUS_ADDRESS="unix:path=$bus" \
        notify-send -a "Omarchy Dock" -u "$urgency" "$title" "$body" >/dev/null 2>&1 || true
    fi
  done
}

# Restart the Omarchy shell for active desktop user sessions (best-effort, non-blocking).
restart_active_shells() {
  if [[ -n "${OMARCHY_DOCK_RESTART_CMD:-}" ]]; then
    "$OMARCHY_DOCK_RESTART_CMD" >/dev/null 2>&1 || true
    return 0
  fi
  command -v omarchy-restart-shell >/dev/null 2>&1 || return 0
  command -v runuser >/dev/null 2>&1 || return 0
  local run_dir uid user bus wl sock
  for run_dir in /run/user/*; do
    [[ -d "$run_dir" ]] || continue
    uid="${run_dir##*/}"
    [[ "$uid" =~ ^[0-9]+$ ]] && (( uid >= 1000 )) || continue
    bus="$run_dir/bus"
    [[ -S "$bus" ]] || continue
    wl=""
    for sock in "$run_dir"/wayland-*; do
      [[ -S "$sock" ]] || continue
      wl="${sock##*/}"
      break
    done
    [[ -n "$wl" ]] || continue
    user=$(id -nu "$uid" 2>/dev/null || true)
    [[ -n "$user" ]] || continue
    pgrep -u "$uid" -f 'quickshell .*-p [^ ]*/shell$' >/dev/null 2>&1 || continue
    timeout 10 runuser -u "$user" -- env \
      XDG_RUNTIME_DIR="$run_dir" \
      DBUS_SESSION_BUS_ADDRESS="unix:path=$bus" \
      WAYLAND_DISPLAY="$wl" \
      omarchy-restart-shell >/dev/null 2>&1 || true
  done
}

case "$mode" in
  dock)
    if [[ ! -f "$bundle/scripts/apply.py" ]]; then
      echo "omarchy-dock: cached bundle missing ($bundle); skipping re-apply." >&2
      exit 0
    fi
    out=$(python3 "$bundle/scripts/apply.py" --bundle "$bundle" --target "$target" --state "$state" 2>&1)
    rc=$?
    if (( rc == 0 )); then
      rm -f "$needs_update_file"
      echo "omarchy-dock: $out"
      restart_active_shells
    else
      mkdir -p "$state"
      printf '%s\n' "$out" >"$needs_update_file"
      chmod 0644 "$needs_update_file"
      echo "omarchy-dock: stock dock kept intact (overlay needs update): $out" >&2
      notify_active_users normal \
        "Omarchy Dock needs an update" \
        "The system update changed Omarchy's dock. Run the omarchy-dock installer to update."
    fi
    ;;
  hyprland)
    mkdir -p "$state"
    ver=$(pkg-config --modversion hyprland 2>/dev/null || echo unknown)
    printf '%s\n' "$ver" >"$hypr_upgraded_file"
    chmod 0644 "$hypr_upgraded_file"
    echo "omarchy-dock: Hyprland updated to $ver; Vitro will rebuild automatically on next session start."
    notify_active_users low \
      "Hyprland upgraded ($ver)" \
      "Vitro will rebuild automatically the next time Hyprland starts."
    ;;
  *)
    echo "Usage: post-upgrade.sh <dock|hyprland>" >&2
    ;;
esac
exit 0
