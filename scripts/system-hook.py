#!/usr/bin/python3
"""Install or remove pacman PostTransaction hooks and cached bundle for Vitro."""
import argparse
import os
from pathlib import Path
import shutil
import stat
import sys
import tempfile

STATE = Path('/var/lib/omarchy-dock-overlay')
HOOKS_DIR = Path('/etc/pacman.d/hooks')
DOCK_HOOK_NAME = '99-vitro-dock.hook'
VITRO_HOOK_NAME = '99-vitro-hyprland.hook'
LEGACY_HOOK_NAMES = ('99-omarchy-dock.hook', '99-omarchy-dock-vitro.hook')


def plain_path(path):
    """Reject symlinks in target path and ancestors."""
    path = Path(os.path.abspath(path))
    for part in (path, *path.parents):
        if part.is_symlink():
            raise ValueError(f'Refusing symlink: {part}')
    return path


def atomic_write(path, data, mode=0o644):
    plain_path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix='.' + path.name + '-', dir=path.parent)
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
            os.fchmod(stream.fileno(), mode)
        os.replace(tmp, path)
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def copy_tree_clean(src, dst):
    """Copy plain files/directories from src to dst, ignoring caches/git/build outputs."""
    src = plain_path(src)
    if not src.is_dir():
        return
    dst.mkdir(parents=True, exist_ok=True)
    for root, dirs, files in os.walk(src, followlinks=False):
        dirs[:] = [d for d in dirs if d not in ('__pycache__', '.git', 'build', 'out')]
        rel = Path(root).relative_to(src)
        target_dir = dst / rel
        target_dir.mkdir(parents=True, exist_ok=True)
        os.chmod(target_dir, 0o755)
        for name in files:
            if name.endswith('.pyc'):
                continue
            sp = Path(root) / name
            if sp.is_symlink() or not sp.is_file():
                continue
            dp = target_dir / name
            mode = 0o755 if (stat.S_IMODE(sp.stat().st_mode) & 0o111) else 0o644
            atomic_write(dp, sp.read_bytes(), mode)


def sync_bundle(bundle, state):
    """Persist a verified root-owned copy of the bundle under state/bundle."""
    bundle = plain_path(bundle)
    state = plain_path(state)
    state.mkdir(mode=0o755, parents=True, exist_ok=True)
    os.chmod(state, 0o755)

    dest = state / 'bundle'
    if dest.is_symlink():
        raise ValueError(f'Refusing symlink: {dest}')
    staging = Path(tempfile.mkdtemp(prefix='.bundle-stage-', dir=state))
    old = state / '.bundle-old'
    try:
        os.chmod(staging, 0o755)
        for fname in ('VERSION', 'variants.json'):
            sp = bundle / fname
            if sp.is_file() and not sp.is_symlink():
                atomic_write(staging / fname, sp.read_bytes(), 0o644)
        scripts_dst = staging / 'scripts'
        scripts_dst.mkdir(mode=0o755, parents=True, exist_ok=True)
        for sname in ('apply.py', 'post-upgrade.sh'):
            sp = bundle / 'scripts' / sname
            if not sp.is_file() or sp.is_symlink():
                raise ValueError(f'Missing bundle script: {sp}')
            atomic_write(scripts_dst / sname, sp.read_bytes(), 0o755)
        copy_tree_clean(bundle / 'variants', staging / 'variants')
        if (bundle / 'vitro').is_dir():
            copy_tree_clean(bundle / 'vitro', staging / 'vitro')

        if old.exists():
            shutil.rmtree(old)
        if dest.exists():
            os.rename(dest, old)
        os.rename(staging, dest)
        if old.exists():
            shutil.rmtree(old)
    except BaseException:
        if old.exists() and not dest.exists():
            os.rename(old, dest)
        if staging.exists():
            shutil.rmtree(staging, ignore_errors=True)
        raise
    return dest


def dock_hook_content(exec_path):
    return (
        '# Managed by Vitro installer. Safe to remove via --uninstall.\n'
        '[Trigger]\n'
        'Operation = Install\n'
        'Operation = Upgrade\n'
        'Type = Path\n'
        'Target = usr/share/omarchy/shell/plugins/dock/*\n'
        '\n'
        '[Action]\n'
        'Description = Re-applying Vitro dock extension after system upgrade...\n'
        'When = PostTransaction\n'
        f'Exec = {exec_path} dock\n'
    )


def vitro_hook_content(exec_path):
    return (
        '# Managed by Vitro installer. Safe to remove via --uninstall.\n'
        '[Trigger]\n'
        'Operation = Install\n'
        'Operation = Upgrade\n'
        'Type = Package\n'
        'Target = hyprland\n'
        'Target = hyprland-git\n'
        '\n'
        '[Action]\n'
        'Description = Scheduling Vitro rebuild after Hyprland upgrade...\n'
        'When = PostTransaction\n'
        f'Exec = {exec_path} hyprland\n'
    )


def cleanup_legacy_hooks(hooks_dir):
    for name in LEGACY_HOOK_NAMES:
        path = hooks_dir / name
        if path.is_symlink():
            raise ValueError(f'Refusing symlink: {path}')
        if path.exists():
            path.unlink()


def run(bundle, state=STATE, hooks_dir=HOOKS_DIR, uninstall=False, check=False):
    bundle = plain_path(bundle)
    state = plain_path(state)
    hooks_dir = plain_path(hooks_dir)

    dock_hook = hooks_dir / DOCK_HOOK_NAME
    vitro_hook = hooks_dir / VITRO_HOOK_NAME

    if check:
        installed = dock_hook.is_file() and (state / 'bundle' / 'scripts' / 'post-upgrade.sh').is_file()
        status = 'installed' if installed else 'not yet installed'
        print(f'Pacman upgrade hooks: {status}; no files changed.')
        return

    if uninstall:
        removed = []
        for name in (DOCK_HOOK_NAME, VITRO_HOOK_NAME, *LEGACY_HOOK_NAMES):
            path = hooks_dir / name
            if path.is_symlink():
                raise ValueError(f'Refusing symlink: {path}')
            if path.exists():
                path.unlink()
                removed.append(str(path))
        for path in (state / 'dock-needs-update', state / 'hyprland-upgraded'):
            if path.is_symlink():
                raise ValueError(f'Refusing symlink: {path}')
            if path.exists():
                path.unlink()
                removed.append(str(path))
        cached = state / 'bundle'
        if cached.is_symlink():
            raise ValueError(f'Refusing symlink: {cached}')
        if cached.is_dir():
            shutil.rmtree(cached)
            removed.append(str(cached))
        if removed:
            print('Removed Vitro pacman upgrade hooks and cached bundle.')
        else:
            print('No Vitro pacman upgrade hooks installed.')
        return

    cached = sync_bundle(bundle, state)
    exec_path = cached / 'scripts' / 'post-upgrade.sh'
    hooks_dir.mkdir(parents=True, exist_ok=True)
    cleanup_legacy_hooks(hooks_dir)
    atomic_write(dock_hook, dock_hook_content(exec_path).encode(), 0o644)
    atomic_write(vitro_hook, vitro_hook_content(exec_path).encode(), 0o644)
    marker = state / 'dock-needs-update'
    if marker.exists() and not marker.is_symlink():
        marker.unlink()
    print(f'Installed Vitro pacman upgrade hooks in {hooks_dir}.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle', type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument('--state', type=Path, default=STATE)
    parser.add_argument('--hooks-dir', type=Path, default=HOOKS_DIR)
    parser.add_argument('--uninstall', action='store_true')
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    try:
        run(args.bundle, args.state, args.hooks_dir, args.uninstall, args.check)
    except (OSError, ValueError) as error:
        print(f'vitro hook: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
