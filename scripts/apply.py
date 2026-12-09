#!/usr/bin/python3
"""Install a version-matched dock overlay and preserve the previous files."""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import time

FILES = ('Dock.qml', 'DockWindow.qml', 'DockModel.js', 'WindowIndicator.qml', 'WindowPeek.qml')
# Files an older hand-copied overlay may leave behind after a package upgrade.
# The first two are payload files; Halo.qml is unreferenced and is removed.
PACKAGE = ('Dock.qml', 'DockWindow.qml', 'DockModel.js')
STRAYS = ('WindowIndicator.qml', 'WindowPeek.qml')
EXTRAS = ('Halo.qml',)
ALL = FILES + EXTRAS
PATCH_VARIANT = 'patch'
PATCH_FILE = Path('variants/quattro.patch')
TARGET = Path('/usr/share/omarchy/shell/plugins/dock')
STATE = Path('/var/lib/omarchy-dock-overlay')


def digest(data):
    return hashlib.sha256(data).hexdigest() if data is not None else None


def plain_path(path):
    """Reject symlinks in files and ancestors before touching a destination."""
    path = Path(os.path.abspath(path))
    for part in (path, *path.parents):
        if part.is_symlink():
            raise ValueError(f'Refusing symlink: {part}')
    return path


def read_file(path):
    plain_path(path)
    if path.exists() and not path.is_file():
        raise ValueError(f'Not a regular file: {path}')
    return path.read_bytes() if path.exists() else None


def atomic_write(path, data, mode=0o644):
    plain_path(path)
    fd, temporary = tempfile.mkstemp(prefix='.' + path.name + '-', dir=path.parent)
    try:
        with os.fdopen(fd, 'wb') as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
            os.fchmod(stream.fileno(), mode)
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def pacman_owns(path):
    """True when a package owns the path; False when none does or pacman is absent."""
    if shutil.which('pacman') is None:
        return False
    result = subprocess.run(['pacman', '-Qo', str(path)], stdin=subprocess.DEVNULL,
                            capture_output=True, text=True)
    if result.returncode == 0:
        return True
    if 'No package owns' in result.stderr + result.stdout:
        return False
    raise ValueError(f'Cannot determine whether a package owns {path}: {result.stderr.strip()}')


def remove_flat_dir(path):
    """Remove a scratch directory holding only plain files, without recursion."""
    for entry in Path(path).iterdir():
        entry.unlink()
    os.rmdir(path)


def patched_payload(bundle, current, strays):
    """Apply the shipped patch to a scratch copy; return the five patched files."""
    patch_path = plain_path(bundle / PATCH_FILE)
    if not patch_path.is_file():
        raise ValueError('The bundle has no patch for newer builds')
    if shutil.which('patch') is None:
        raise ValueError('The "patch" tool is required for newer builds but is not installed')
    scratch = Path(tempfile.mkdtemp(prefix='omarchy-dock-patch-'))
    try:
        for name in FILES:
            if current[name] is not None and name not in strays:
                (scratch / name).write_bytes(current[name])
        before = sorted(entry.name for entry in scratch.iterdir())
        command = ['patch', '-p1', '-d', str(scratch), '-i', str(patch_path), '--fuzz=0',
                   '--no-backup-if-mismatch', '--batch', '--forward']
        for extra in (['--dry-run'], []):
            result = subprocess.run(command + extra, stdin=subprocess.DEVNULL,
                                    capture_output=True, text=True)
            if result.returncode != 0:
                detail = ' '.join((result.stdout + result.stderr).split())[-300:]
                raise ValueError('The installed dock matches no supported revision and the patch for '
                                 f'newer builds does not apply cleanly ({detail}). Nothing was changed.')
        if sorted(entry.name for entry in scratch.iterdir()) != sorted(FILES):
            raise ValueError('The patch for newer builds produced an unexpected file set. Nothing was changed. '
                             f'(had {before})')
        return {name: read_file(scratch / name) for name in FILES}, digest(patch_path.read_bytes())
    finally:
        remove_flat_dir(scratch)


def archive_receipt(state):
    """Move a stale receipt and its backups into a timestamped subdirectory; never delete."""
    stamp = time.strftime('%Y%m%dT%H%M%SZ', time.gmtime())
    destination = state / ('archive-' + stamp)
    suffix = 0
    while destination.exists():
        suffix += 1
        destination = state / f'archive-{stamp}-{suffix}'
    destination.mkdir(mode=0o700)
    for entry in sorted(state.iterdir()):
        if entry.name == 'receipt.json' or entry.name.startswith('original-'):
            plain_path(entry)
            os.rename(entry, destination / entry.name)
    return destination


def replaced_by_package(bundle, target, variants, current, owner):
    """True when the package files are stock: an exact known original, or owned and patchable."""
    for spec in variants.values():
        if all(digest(current[name]) == spec['original'][name] for name in PACKAGE):
            return True
    if any(current[name] is None for name in PACKAGE) or not all(owner(target / name) for name in PACKAGE):
        return False
    try:
        patched_payload(bundle, current, {name for name in STRAYS if current[name] is not None})
    except ValueError:
        return False
    return True


def apply(bundle, target=TARGET, state=STATE, uninstall=False, check=False, owner=pacman_owns):
    bundle, target, state = map(plain_path, (bundle, target, state))
    if not target.is_dir():
        raise ValueError(f'Omarchy dock not found: {target}')
    # Keep the lock outside the receipt directory, including across uninstall.
    state.parent.mkdir(parents=True, exist_ok=True)
    lock_path = plain_path(state.parent / (state.name + '.lock'))
    fd = os.open(lock_path, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    with os.fdopen(fd, 'a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        current = {name: read_file(target / name) for name in ALL}
        receipt_raw = read_file(state / 'receipt.json')
        receipt = json.loads(receipt_raw) if receipt_raw is not None else None
        stale = False
        if receipt:
            if set(receipt['installed']) not in (set(FILES), set(ALL)) or set(receipt['original']) != set(receipt['installed']):
                raise ValueError('Invalid installation receipt')
            # Receipts from before leftover handling know only the five files.
            for name in EXTRAS:
                receipt['original'].setdefault(name, {'sha256': None, 'mode': 0o644})
                receipt['installed'].setdefault(name, None)
            if any(digest(current[name]) != receipt['installed'][name] for name in PACKAGE):
                # A package update may have replaced the overlay with stock files; the old
                # receipt is then stale. Anything else is a local edit and stays refused.
                variants = json.loads((bundle / 'variants.json').read_text())
                if not replaced_by_package(bundle, target, variants, current, owner):
                    raise ValueError('A dock file changed since installation and is not a known stock file; '
                                     'refusing to overwrite it. A local edit may have replaced the overlay.')
                stale = True
                receipt = None
        if receipt:
            for name in ALL:
                if digest(current[name]) != receipt['installed'][name]:
                    raise ValueError(f'{name} changed since installation; refusing to overwrite it. '
                                     'A package update or local edit may have replaced the overlay.')
        if stale and uninstall:
            archived = archive_receipt(state)
            print(f'The dock is already stock: the previous overlay was replaced by a package update. '
                  f'Its receipt and backups were archived in {archived}.')
            return
        if uninstall:
            if not receipt:
                print('No managed dock overlay is installed.')
                return
            incoming = {}
            modes = {}
            for name in ALL:
                before = receipt['original'][name]
                incoming[name] = read_file(state / ('original-' + name)) if before['sha256'] else None
                modes[name] = before['mode']
                if digest(incoming[name]) != before['sha256']:
                    raise ValueError(f'Invalid original backup: {name}')
            variant = receipt['variant']
        else:
            variants = json.loads((bundle / 'variants.json').read_text())
            notes = []
            if receipt and receipt['variant'] == PATCH_VARIANT:
                print('The patched dock overlay is already installed; nothing to do.')
                return
            matches = []
            for variant, spec in variants.items():
                expected = receipt['installed'] if receipt else spec['original']
                matched = True
                for name in FILES:
                    value = digest(current[name])
                    if value in (expected[name], spec['payload'][name]):
                        continue
                    # An unowned leftover of an older overlay; ownership is checked below.
                    if not receipt and name in STRAYS and spec['original'][name] is None:
                        continue
                    matched = False
                if matched and (not receipt or variant == receipt['variant']):
                    matches.append(variant)
            if len(matches) > 1 or (receipt and not matches):
                raise ValueError('The installed dock does not match a supported source revision. '
                                 'Nothing was changed. Supported: Omarchy 4.5.0, 4.6.0-rc1, 4.6.0-rc2, 4.6.0 and quattro.')
            # Leftovers of an older overlay that no package owns are backed up and replaced.
            strays = set()
            if not receipt:
                # Only the payload we are about to install is not a leftover; any other copy is.
                payload_hashes = [variants[matches[0]]['payload']] if matches else []
                for name in STRAYS + EXTRAS:
                    if current[name] is None or any(digest(current[name]) == hashes.get(name) for hashes in payload_hashes):
                        continue
                    if owner(target / name):
                        if name in EXTRAS:
                            continue
                        raise ValueError(f'{name} belongs to a package and does not match a supported revision. '
                                         'Nothing was changed.')
                    strays.add(name)
            if matches:
                variant = matches[0]
                spec = variants[variant]
                incoming = {name: read_file(bundle / 'variants' / variant / name) for name in FILES}
                for name in FILES:
                    if incoming[name] is None or digest(incoming[name]) != spec['payload'][name]:
                        raise ValueError(f'Invalid payload checksum: {name}')
                how = f'{variant}, exact file match'
            else:
                incoming, patch_digest = patched_payload(bundle, current, strays & set(STRAYS))
                variant = PATCH_VARIANT
                how = f'patch, {PATCH_FILE.name} applies cleanly to this build'
            for name in EXTRAS:
                # Unreferenced leftovers go; a package-owned file stays untouched.
                incoming[name] = current[name] if current[name] is not None and name not in strays else None
            modes = dict.fromkeys(ALL, 0o644)
            for name in ALL:
                if name in EXTRAS and incoming[name] is not None:
                    modes[name] = stat.S_IMODE((target / name).stat().st_mode)
            for name in sorted(strays):
                notes.append(f'backed up unowned leftover {name}' + ('; it is removed' if name in EXTRAS else '; it is replaced'))
        if check:
            if stale:
                print('Stale receipt: previous overlay was replaced by a package update; its receipt will be archived.')
            print(f'Compatible dock: {how}; no files changed.')
            for note in notes:
                print(f'  would have {note}')
            return
        state.mkdir(mode=0o700, exist_ok=True)
        if stale:
            archived = archive_receipt(state)
            print(f'Previous overlay was replaced by a package update; its receipt and backups were archived in {archived}.')
        if not uninstall and receipt is None:
            original = {}
            for name, data in current.items():
                original[name] = {'sha256': digest(data), 'mode': stat.S_IMODE((target / name).stat().st_mode) if data is not None else 0o644}
                if data is not None:
                    atomic_write(state / ('original-' + name), data, 0o600)
            receipt = {'variant': variant, 'original': original, 'installed': {}}
            if variant == PATCH_VARIANT:
                receipt['patchSha256'] = patch_digest
        previous_modes = {name: stat.S_IMODE((target / name).stat().st_mode) if current[name] is not None else 0o644 for name in ALL}
        try:
            for name, data in incoming.items():
                if data is None:
                    if (target / name).exists():
                        (target / name).unlink()
                else:
                    atomic_write(target / name, data, modes[name])
            if uninstall:
                # Keep backups for inspection; remove only the active receipt.
                (state / 'receipt.json').unlink()
            else:
                receipt['installed'] = {name: digest(data) for name, data in incoming.items()}
                atomic_write(state / 'receipt.json', (json.dumps(receipt, indent=2) + '\n').encode(), 0o600)
        except BaseException:
            for name, data in current.items():
                if data is None:
                    if (target / name).exists():
                        (target / name).unlink()
                else:
                    atomic_write(target / name, data, previous_modes[name])
            raise
        print(('Restored previous dock' if uninstall else 'Installed dock overlay') + f' ({variant}).')
        if not uninstall:
            for note in notes:
                print(f'  {note[0].upper()}{note[1:]}.')
            if notes:
                print(f'  Backups are in {state}.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle', type=Path, default=Path(__file__).resolve().parent.parent)
    parser.add_argument('--target', type=Path, default=TARGET, help='Dock directory (fixture directory for tests)')
    parser.add_argument('--state', type=Path, default=STATE, help='Backup and receipt directory')
    parser.add_argument('--uninstall', action='store_true')
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    try:
        apply(args.bundle, args.target, args.state, args.uninstall, args.check)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f'omarchy-dock: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
