#!/bin/bash
# Install, check, or uninstall the user-level Vitro update notifier (migrating any legacy omarchy-dock timer).
set -euo pipefail

bundle=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
action="install"
while (( $# > 0 )); do
  case "$1" in
    --check) action="check" ;;
    --uninstall) action="uninstall" ;;
    --bundle) shift; bundle="$1" ;;
    *) echo "Usage: update-notifier.sh [--check|--uninstall] [--bundle DIR]" >&2; exit 1 ;;
  esac
  shift
done

home_dir="${HOME:?HOME must be set}"
bin_dir="$home_dir/.local/bin"
share_dir="$home_dir/.local/share/vitro"
cache_dir="$home_dir/.cache/vitro"
systemd_dir="$home_dir/.config/systemd/user"
check_bin="$bin_dir/vitro-check-update"
version_file="$share_dir/version"
service_file="$systemd_dir/vitro-update.service"
timer_file="$systemd_dir/vitro-update.timer"

# Legacy paths from pre-1.0 omarchy-dock installs (cleaned up automatically)
legacy_check_bin="$bin_dir/omarchy-dock-check-update"
legacy_share_dir="$home_dir/.local/share/omarchy-dock"
legacy_cache_dir="$home_dir/.cache/omarchy-dock"
legacy_service="$systemd_dir/omarchy-dock-update.service"
legacy_timer="$systemd_dir/omarchy-dock-update.timer"

has_user_systemd() {
  command -v systemctl >/dev/null 2>&1 && [[ -n "${XDG_RUNTIME_DIR:-}" && -S "${XDG_RUNTIME_DIR}/systemd/private" ]]
}

cleanup_legacy() {
  if has_user_systemd; then
    systemctl --user disable --now omarchy-dock-update.timer >/dev/null 2>&1 || true
  fi
  rm -f "$legacy_check_bin" "$legacy_service" "$legacy_timer" "$legacy_share_dir/version" "$legacy_cache_dir/notified-version"
  rmdir "$legacy_cache_dir" 2>/dev/null || true
  rmdir "$legacy_share_dir" 2>/dev/null || true
}

installed_version="unknown"
if [[ -f "$bundle/VERSION" ]]; then
  installed_version=$(tr -d '[:space:]' <"$bundle/VERSION")
fi

if [[ "$action" == "check" ]]; then
  if [[ -x "$check_bin" && -f "$timer_file" ]]; then
    echo "Update notifier: installed ($(cat "$version_file" 2>/dev/null || echo unknown)); no files changed."
  else
    echo "Update notifier: not yet installed ($installed_version available in bundle); no files changed."
  fi
  exit 0
fi

if [[ "$action" == "uninstall" ]]; then
  if has_user_systemd; then
    systemctl --user disable --now vitro-update.timer >/dev/null 2>&1 || true
  fi
  cleanup_legacy
  if has_user_systemd; then
    systemctl --user daemon-reload >/dev/null 2>&1 || true
  fi
  rm -f "$check_bin" "$version_file" "$service_file" "$timer_file" "$cache_dir/notified-version"
  rmdir "$cache_dir" 2>/dev/null || true
  rmdir "$share_dir" 2>/dev/null || true
  echo "Removed Vitro update notifier."
  exit 0
fi

cleanup_legacy
mkdir -p "$bin_dir" "$share_dir" "$systemd_dir"
printf '%s\n' "$installed_version" >"$version_file"
chmod 0644 "$version_file"

tmp=$(mktemp "$bin_dir/.vitro-check-update.XXXXXX")
cat >"$tmp" <<'EOF'
#!/usr/bin/python3
"""Check GitHub Releases for a newer Vitro version and notify once."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import urllib.error
import urllib.request

DEFAULT_URL = 'https://api.github.com/repos/avillagran/vitro/releases/latest'
INSTALL_CMD = 'curl -fsSL https://raw.githubusercontent.com/avillagran/vitro/main/install.sh | bash'


def parse_semver(tag):
    m = re.match(r'^\s*v?(\d+)\.(\d+)\.(\d+)(?:[-+].*)?\s*$', str(tag or ''))
    if not m:
        return None
    return tuple(int(g) for g in m.groups())


def send_notification(title, body, urgency='normal'):
    cmd = os.environ.get('OMARCHY_DOCK_NOTIFY_CMD') or shutil.which('notify-send')
    if not cmd:
        return False
    try:
        subprocess.run(
            [cmd, '-a', 'Vitro', '-u', urgency, title, body],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            timeout=5,
            check=False,
        )
        return True
    except OSError:
        return False


def main():
    force = '--force' in sys.argv[1:]
    home = Path(os.environ.get('HOME', str(Path.home())))
    version_path = home / '.local' / 'share' / 'vitro' / 'version'
    cache_dir = home / '.cache' / 'vitro'
    notified_path = cache_dir / 'notified-version'
    state_dir = Path(os.environ.get('OMARCHY_DOCK_STATE', '/var/lib/omarchy-dock-overlay'))
    needs_update = state_dir / 'dock-needs-update'

    installed = version_path.read_text(encoding='utf-8').strip() if version_path.is_file() else ''
    installed_v = parse_semver(installed)

    if needs_update.is_file():
        send_notification(
            'Vitro dock extension needs an update',
            f'A system upgrade changed Omarchy dock files.\nUpdate: {INSTALL_CMD}',
            urgency='normal',
        )
        if force:
            print('dock-needs-update marker present')

    url = os.environ.get('OMARCHY_DOCK_RELEASE_URL', DEFAULT_URL)
    req = urllib.request.Request(
        url,
        headers={
            'Accept': 'application/vnd.github+json',
            'User-Agent': 'vitro-update-check',
        },
    )
    try:
        with urllib.request.urlopen(req, timeout=8) as resp:
            data = json.loads(resp.read().decode('utf-8'))
    except (OSError, ValueError, urllib.error.URLError):
        if force:
            print('Unable to reach release endpoint (offline or error).')
        return 0

    latest = str(data.get('tag_name') or '').strip()
    latest_v = parse_semver(latest)
    if not latest_v:
        return 0

    if installed_v and latest_v <= installed_v:
        if force:
            print(f'Up to date ({installed}).')
        return 0

    already = notified_path.read_text(encoding='utf-8').strip() if notified_path.is_file() else ''
    if not force and already == latest:
        return 0

    title = f'Vitro {latest} available'
    body = f'Installed: {installed or "unknown"}\nUpdate: {INSTALL_CMD}'
    send_notification(title, body, urgency='normal')
    cache_dir.mkdir(parents=True, exist_ok=True)
    notified_path.write_text(latest + '\n', encoding='utf-8')
    if force:
        print(f'Update available: {installed or "unknown"} -> {latest}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
EOF
chmod 0755 "$tmp"
mv -f "$tmp" "$check_bin"

cat >"$service_file" <<'EOF'
[Unit]
Description=Check for Vitro updates
After=network-online.target graphical-session.target

[Service]
Type=oneshot
ExecStart=%h/.local/bin/vitro-check-update
EOF
chmod 0644 "$service_file"

cat >"$timer_file" <<'EOF'
[Unit]
Description=Periodic update check for Vitro

[Timer]
OnStartupSec=60s
OnUnitActiveSec=12h
Persistent=true

[Install]
WantedBy=timers.target
EOF
chmod 0644 "$timer_file"

if has_user_systemd; then
  systemctl --user daemon-reload >/dev/null 2>&1 || true
  systemctl --user enable --now vitro-update.timer >/dev/null 2>&1 || true
fi

echo "Installed Vitro update notifier ($installed_version)."
