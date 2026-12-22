#!/bin/bash
# Build, install, autoload, check, or uninstall the Vitro Hyprland plugin.
set -euo pipefail

bundle=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)
src_dir="$bundle/vitro"

action="install"
while (( $# > 0 )); do
  case "$1" in
    --check) action="check" ;;
    --uninstall) action="uninstall" ;;
    --bundle) shift; bundle="$1"; src_dir="$bundle/vitro" ;;
    *) echo "Usage: vitro-install.sh [--check|--uninstall]" >&2; exit 1 ;;
  esac
  shift
done

home_dir="${HOME:?HOME must be set}"
lib_dir="$home_dir/.local/lib/vitro"
bin_dir="$home_dir/.local/bin"
share_dir="$home_dir/.local/share/vitro"
cached_src="$share_dir/src-bundle"
legacy_src="$home_dir/.local/share/omarchy-dock/vitro"
hypr_dir="$home_dir/.config/hypr"
plugin_so="$lib_dir/vitro.so"
hypr_ver_file="$lib_dir/hyprland.version"
load_bin="$bin_dir/vitro-load"
autoload_lua="$hypr_dir/vitro-autoload.lua"
user_lua="$hypr_dir/vitro.lua"
bindings_lua="$hypr_dir/bindings.lua"
default_marker="-- Managed default by omarchy-dock/vitro installer."
begin_mark="-- BEGIN VITRO (managed by vitro installer)"
legacy_begin_mark="-- BEGIN VITRO (managed by omarchy-dock installer)"
end_mark="-- END VITRO"

pkg_deps=(hyprland cairo glesv2 libdrm libinput libudev pixman-1 wayland-server xkbcommon)

detect_hypr_sig() {
  if [[ -n "${HYPRLAND_INSTANCE_SIGNATURE:-}" ]] && hyprctl version >/dev/null 2>&1; then
    printf '%s\n' "$HYPRLAND_INSTANCE_SIGNATURE"
    return 0
  fi
  local runtime_dir="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
  [[ -d "$runtime_dir/hypr" ]] || return 1
  local d
  while IFS= read -r d; do
    [[ -n "$d" ]] || continue
    if timeout 3 env HYPRLAND_INSTANCE_SIGNATURE="$d" hyprctl version >/dev/null 2>&1; then
      printf '%s\n' "$d"
      return 0
    fi
  done < <(ls -1t "$runtime_dir/hypr" 2>/dev/null || true)
  return 1
}

running_hypr_version() {
  local sig="$1"
  HYPRLAND_INSTANCE_SIGNATURE="$sig" hyprctl version 2>/dev/null | sed -n 's/^Hyprland \([^ ]*\).*/\1/p' | head -1
}

check_build_deps() {
  local missing_cmds=()
  local cmd
  for cmd in cmake g++ pkg-config; do
    command -v "$cmd" >/dev/null 2>&1 || missing_cmds+=("$cmd")
  done
  if ! command -v make >/dev/null 2>&1 && ! command -v ninja >/dev/null 2>&1; then
    missing_cmds+=("make")
  fi
  if (( ${#missing_cmds[@]} > 0 )); then
    echo "Missing Vitro build tools: ${missing_cmds[*]}" >&2
    echo "Install with: sudo pacman -S --needed base-devel cmake pkgconf" >&2
    return 1
  fi
  local missing_pkgs=()
  local p
  for p in "${pkg_deps[@]}"; do
    pkg-config --exists "$p" 2>/dev/null || missing_pkgs+=("$p")
  done
  if (( ${#missing_pkgs[@]} > 0 )); then
    echo "Missing Vitro development headers (pkg-config): ${missing_pkgs[*]}" >&2
    echo "Make sure hyprland headers and graphics/input dev packages are installed." >&2
    return 1
  fi
  [[ -f "$src_dir/CMakeLists.txt" ]] || { echo "Missing Vitro sources in $src_dir" >&2; return 1; }
  return 0
}

write_autoload_lua() {
  mkdir -p "$hypr_dir"
  local tmp
  tmp=$(mktemp "$hypr_dir/.vitro-autoload.XXXXXX")
  cat >"$tmp" <<'EOF'
-- Managed by Vitro installer. Safe to remove via --uninstall.
-- Load asynchronously on hyprland.start so Hyprland never calls reloadConfig() re-entrantly
-- inside config parsing (which would deadlock).
local home = os.getenv("HOME") or ""
if hl and hl.on and hl.exec_cmd and not (hl.plugin and hl.plugin.vitro) then
  hl.on("hyprland.start", function()
    hl.exec_cmd(home .. "/.local/bin/vitro-load")
  end)
end
local cfg = home .. "/.config/hypr/vitro.lua"
local cf = io.open(cfg, "rb")
if cf then
  cf:close()
  dofile(cfg)
end
EOF
  chmod 0644 "$tmp"
  mv -f "$tmp" "$autoload_lua"
}

write_vitro_load_bin() {
  mkdir -p "$bin_dir"
  local tmp
  tmp=$(mktemp "$bin_dir/.vitro-load.XXXXXX")
  cat >"$tmp" <<'EOF'
#!/bin/sh
# Load or reload ~/.local/lib/vitro/vitro.so into the active Hyprland session.
# Automatically rebuilds vitro.so if Hyprland upgraded to a new ABI version.
set -eu
if [ -z "${HYPRLAND_INSTANCE_SIGNATURE:-}" ] || ! hyprctl version >/dev/null 2>&1; then
  runtime_dir="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
  if [ -d "$runtime_dir/hypr" ]; then
    for d in $(ls -1t "$runtime_dir/hypr" 2>/dev/null); do
      if HYPRLAND_INSTANCE_SIGNATURE="$d" hyprctl version >/dev/null 2>&1; then
        export HYPRLAND_INSTANCE_SIGNATURE="$d"
        break
      fi
    done
  fi
fi

lib_dir="$HOME/.local/lib/vitro"
target="$lib_dir/vitro.so"
ver_file="$lib_dir/hyprland.version"

rebuild_vitro() {
  src=""
  if [ -f "$HOME/.local/share/vitro/src-bundle/CMakeLists.txt" ]; then
    src="$HOME/.local/share/vitro/src-bundle"
  elif [ -f "/var/lib/omarchy-dock-overlay/bundle/vitro/CMakeLists.txt" ]; then
    src="/var/lib/omarchy-dock-overlay/bundle/vitro"
  elif [ -f "$HOME/.local/share/omarchy-dock/vitro/CMakeLists.txt" ]; then
    src="$HOME/.local/share/omarchy-dock/vitro"
  fi
  [ -n "$src" ] || return 1
  command -v cmake >/dev/null 2>&1 || return 1
  command -v g++ >/dev/null 2>&1 || return 1
  bdir=$(mktemp -d "${TMPDIR:-/tmp}/vitro-rebuild.XXXXXXXX")
  jobs=$(nproc 2>/dev/null || echo 4)
  if cmake -S "$src" -B "$bdir" -DCMAKE_BUILD_TYPE=Release >/dev/null 2>&1 &&
     cmake --build "$bdir" -j"$jobs" >/dev/null 2>&1 &&
     [ -f "$bdir/vitro.so" ]; then
    mkdir -p "$lib_dir"
    tmp_so=$(mktemp "$lib_dir/.vitro.so.XXXXXX")
    cp -f "$bdir/vitro.so" "$tmp_so"
    chmod 0755 "$tmp_so"
    mv -f "$tmp_so" "$target"
    built_now=$(pkg-config --modversion hyprland 2>/dev/null || true)
    [ -n "$built_now" ] && printf '%s\n' "$built_now" >"$ver_file"
    rm -rf "$bdir"
    return 0
  fi
  rm -rf "$bdir"
  return 1
}

running_ver=$(hyprctl version 2>/dev/null | sed -n 's/^Hyprland \([^ ]*\).*/\1/p' | head -1 || true)
built_ver=$(pkg-config --modversion hyprland 2>/dev/null || true)
saved_ver=$(cat "$ver_file" 2>/dev/null || true)

if [ -n "$running_ver" ] && [ -n "$built_ver" ] && [ "$running_ver" = "$built_ver" ] && [ -n "$saved_ver" ] && [ "$saved_ver" != "$built_ver" ]; then
  if rebuild_vitro; then
    if command -v notify-send >/dev/null 2>&1; then
      notify-send -a "Vitro" -u low "Vitro rebuilt for Hyprland $built_ver" "Loaded updated plugin automatically." >/dev/null 2>&1 || true
    fi
  fi
fi

if [ ! -f "$target" ]; then
  target=$(ls -t "$lib_dir"/vitro-*.so 2>/dev/null | head -1 || true)
fi
[ -n "$target" ] && [ -f "$target" ] || { echo "No vitro.so found in $lib_dir" >&2; exit 1; }
for p in "$lib_dir/vitro.so" "$lib_dir"/vitro-*.so; do
  [ -e "$p" ] && hyprctl plugin unload "$p" >/dev/null 2>&1 || true
done
load_out=$(hyprctl plugin load "$target" 2>&1 || true)
if ! hyprctl plugin list 2>/dev/null | grep -qi 'Plugin vitro'; then
  if [ -n "$running_ver" ] && [ -n "$built_ver" ] && [ "$running_ver" != "$built_ver" ]; then
    echo "Vitro was built for Hyprland $built_ver, but the running session is $running_ver." >&2
    echo "Log out and back in (or reboot) to run Hyprland $built_ver; Vitro will autoload automatically." >&2
    exit 75
  fi
  # Last-resort auto-rebuild if the cached .so failed to load against matching headers.
  if [ -n "$running_ver" ] && [ -n "$built_ver" ] && [ "$running_ver" = "$built_ver" ] && rebuild_vitro; then
    load_out=$(hyprctl plugin load "$target" 2>&1 || true)
  fi
fi
if ! hyprctl plugin list 2>/dev/null | grep -qi 'Plugin vitro'; then
  echo "Failed to load Vitro plugin ($target):" >&2
  [ -n "$load_out" ] && printf '%s\n' "$load_out" >&2
  exit 1
fi
hyprctl reload >/dev/null
errs=$(hyprctl configerrors 2>/dev/null || true)
[ -n "$errs" ] && printf '%s\n' "$errs"
echo "vitro loaded: $target"
EOF
  chmod 0755 "$tmp"
  mv -f "$tmp" "$load_bin"
}

wire_bindings() {
  mkdir -p "$hypr_dir"
  python3 - "$bindings_lua" "$begin_mark" "$legacy_begin_mark" "$end_mark" <<'PY'
import os, sys, tempfile
path, begin, legacy_begin, end = sys.argv[1:5]
block = (
    f"{begin}\n"
    'dofile((os.getenv("HOME") or "") .. "/.config/hypr/vitro-autoload.lua")\n'
    f"{end}\n"
)
text = open(path, "r", encoding="utf-8").read() if os.path.exists(path) else ""
lines = text.splitlines(keepends=True)
out = []
inside = False
replaced = False
for line in lines:
    stripped = line.strip()
    if stripped in (begin, legacy_begin):
        inside = True
        if not replaced:
            out.append(block)
            replaced = True
        continue
    if inside:
        if stripped == end:
            inside = False
        continue
    # If an older manual vitro.lua dofile line exists, place our managed autoload block right before it
    # and keep everything idempotent (vitro-autoload.lua guards double execution).
    if not replaced and "/.config/hypr/vitro.lua" in line and not stripped.startswith("--"):
        out.append(block)
        replaced = True
        continue
    out.append(line)
if not replaced:
    if out and not out[-1].endswith("\n"):
        out[-1] += "\n"
    if out and out[-1].strip() != "":
        out.append("\n")
    out.append(block)
new_text = "".join(out)
if new_text != text:
    fd, tmp = tempfile.mkstemp(prefix=".bindings-", dir=os.path.dirname(path))
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(new_text)
    os.chmod(tmp, 0o644)
    os.replace(tmp, path)
PY
}

unwire_bindings() {
  [[ -f "$bindings_lua" ]] || return 0
  python3 - "$bindings_lua" "$begin_mark" "$legacy_begin_mark" "$end_mark" <<'PY'
import os, sys, tempfile
path, begin, legacy_begin, end = sys.argv[1:5]
text = open(path, "r", encoding="utf-8").read()
lines = text.splitlines(keepends=True)
out = []
inside = False
for line in lines:
    s = line.strip()
    if s in (begin, legacy_begin):
        inside = True
        continue
    if inside:
        if s == end:
            inside = False
        continue
    out.append(line)
new_text = "".join(out)
if new_text != text:
    fd, tmp = tempfile.mkstemp(prefix=".bindings-", dir=os.path.dirname(path))
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(new_text)
    os.chmod(tmp, 0o644)
    os.replace(tmp, path)
PY
}

if [[ "$action" == "check" ]]; then
  check_build_deps
  built_ver=$(pkg-config --modversion hyprland 2>/dev/null || echo unknown)
  echo "Compatible Vitro build environment (Hyprland $built_ver); no files changed."
  if sig=$(detect_hypr_sig 2>/dev/null); then
    running_ver=$(running_hypr_version "$sig" || true)
    if [[ -n "$running_ver" && "$built_ver" != "unknown" && "$running_ver" != "$built_ver" ]]; then
      echo "Note: running Hyprland is $running_ver while installed headers are $built_ver; log out and back in after installing."
    fi
  fi
  exit 0
fi

if [[ "$action" == "uninstall" ]]; then
  if sig=$(detect_hypr_sig 2>/dev/null); then
    for p in "$plugin_so" "$lib_dir"/vitro-*.so; do
      [[ -e "$p" ]] && HYPRLAND_INSTANCE_SIGNATURE="$sig" hyprctl plugin unload "$p" >/dev/null 2>&1 || true
    done
  fi
  rm -f "$plugin_so" "$lib_dir"/vitro-*.so "$hypr_ver_file" "$load_bin" "$autoload_lua"
  rm -rf "$cached_src" "$legacy_src"
  rmdir "$lib_dir" 2>/dev/null || true
  rmdir "$share_dir" 2>/dev/null || true
  rmdir "$home_dir/.local/share/omarchy-dock" 2>/dev/null || true
  unwire_bindings
  if [[ -f "$user_lua" ]] && head -n 1 "$user_lua" | grep -Fq -- "$default_marker"; then
    rm -f "$user_lua"
  fi
  if [[ -n "${sig:-}" ]]; then
    HYPRLAND_INSTANCE_SIGNATURE="$sig" hyprctl reload >/dev/null 2>&1 || true
  fi
  echo "Uninstalled Vitro plugin and autoload hook."
  exit 0
fi

# ---- Install
check_build_deps

build_dir=$(mktemp -d "${TMPDIR:-/tmp}/vitro-build.XXXXXXXX")
trap 'rm -rf "$build_dir"' EXIT

jobs=$(nproc 2>/dev/null || echo 4)
echo "Building Vitro plugin against Hyprland $(pkg-config --modversion hyprland 2>/dev/null || echo local)..."
cmake -S "$src_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release >/dev/null
cmake --build "$build_dir" -j"$jobs"

mkdir -p "$lib_dir"
tmp_so=$(mktemp "$lib_dir/.vitro.so.XXXXXX")
cp -f "$build_dir/vitro.so" "$tmp_so"
chmod 0755 "$tmp_so"
mv -f "$tmp_so" "$plugin_so"

built_ver=$(pkg-config --modversion hyprland 2>/dev/null || true)
if [[ -n "$built_ver" ]]; then
  printf '%s\n' "$built_ver" >"$hypr_ver_file"
  chmod 0644 "$hypr_ver_file"
fi

# Cache clean Vitro sources so vitro-load can automatically rebuild after Hyprland upgrades.
mkdir -p "$share_dir"
tmp_src=$(mktemp -d "$share_dir/.vitro-src.XXXXXX")
cp -R "$src_dir/CMakeLists.txt" "$src_dir/default-vitro.lua" "$src_dir/src" "$tmp_src/"
[[ -f "$src_dir/LICENSE" ]] && cp "$src_dir/LICENSE" "$tmp_src/"
rm -rf "$cached_src" "$legacy_src"
mv -f "$tmp_src" "$cached_src"
rmdir "$home_dir/.local/share/omarchy-dock" 2>/dev/null || true

write_vitro_load_bin
write_autoload_lua
if [[ ! -f "$user_lua" ]]; then
  cp "$src_dir/default-vitro.lua" "$user_lua"
  chmod 0644 "$user_lua"
fi
wire_bindings

if sig=$(detect_hypr_sig 2>/dev/null); then
  rc=0
  HYPRLAND_INSTANCE_SIGNATURE="$sig" "$load_bin" || rc=$?
  if (( rc == 75 )); then
    echo "Installed Vitro to $plugin_so (will autoload after Hyprland restarts)."
  elif (( rc != 0 )); then
    exit "$rc"
  fi
else
  echo "Installed Vitro to $plugin_so (autoloads on next Hyprland start)."
fi
