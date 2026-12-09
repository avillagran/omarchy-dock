#!/usr/bin/python3
"""Exercise transactions in retained fixtures; never recursively delete trees."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

REPO = Path(__file__).resolve().parent.parent
spec = importlib.util.spec_from_file_location('overlay', REPO / 'scripts/apply.py')
overlay = importlib.util.module_from_spec(spec)
spec.loader.exec_module(overlay)


class InstallerTests(unittest.TestCase):
    def setUp(self):
        cache = Path(os.environ.get('TMPDIR', Path.home() / '.cache/omarchy-dock-tests'))
        cache.mkdir(parents=True, exist_ok=True)
        self.root = Path(tempfile.mkdtemp(prefix='fixture-', dir=cache))
        self.bundle = self.root / 'bundle'
        self.target = self.root / 'dock'
        self.state = self.root / 'state'
        (self.bundle / 'variants/test').mkdir(parents=True)
        self.target.mkdir()
        self.original = {}
        self.payload = {}
        for i, name in enumerate(overlay.FILES):
            data = ('original ' + name).encode() if i < 3 else None
            self.original[name] = data
            if data is not None:
                (self.target / name).write_bytes(data)
            self.payload[name] = ('new ' + name).encode()
            (self.bundle / 'variants/test' / name).write_bytes(self.payload[name])
        self.manifest()

    def manifest(self):
        (self.bundle / 'variants.json').write_text(json.dumps({'test': {
            'original': {name: overlay.digest(data) for name, data in self.original.items()},
            'payload': {name: overlay.digest(data) for name, data in self.payload.items()},
        }}))

    def run_apply(self, **kwargs):
        overlay.apply(self.bundle, self.target, self.state, **kwargs)

    def contents(self):
        return {name: (self.target / name).read_bytes() if (self.target / name).exists() else None for name in overlay.FILES}

    def test_install_upgrade_and_restore_initial_files(self):
        self.run_apply()
        self.assertEqual(self.contents(), self.payload)
        self.payload['Dock.qml'] = b'upgraded dock'
        (self.bundle / 'variants/test/Dock.qml').write_bytes(self.payload['Dock.qml'])
        self.manifest()
        self.run_apply()
        self.assertEqual(self.contents(), self.payload)
        self.run_apply(uninstall=True)
        self.assertEqual(self.contents(), self.original)

    def test_unknown_version_is_left_untouched(self):
        (self.target / 'Dock.qml').write_bytes(b'new package revision')
        before = self.contents()
        with self.assertRaises(ValueError):
            self.run_apply()
        self.assertEqual(self.contents(), before)
        self.assertFalse((self.state / 'receipt.json').exists())

    def test_damaged_payload_is_rejected_before_install(self):
        (self.bundle / 'variants/test/WindowPeek.qml').write_bytes(b'damaged')
        with self.assertRaises(ValueError):
            self.run_apply()
        self.assertEqual(self.contents(), self.original)

    def test_package_update_is_preserved_on_uninstall(self):
        self.run_apply()
        (self.target / 'Dock.qml').write_bytes(b'package update')
        before = self.contents()
        with self.assertRaises(ValueError):
            self.run_apply(uninstall=True)
        self.assertEqual(self.contents(), before)

    def test_fixture_symlink_is_not_followed(self):
        other = self.root / 'fixture-link-target'
        other.write_bytes(b'leave this alone')
        (self.target / 'WindowPeek.qml').symlink_to(other)
        with self.assertRaises(ValueError):
            self.run_apply()
        self.assertEqual(other.read_bytes(), b'leave this alone')

    def test_failed_transaction_restores_files(self):
        write = overlay.atomic_write
        failed = False

        def fail_once(path, data, mode=0o644):
            nonlocal failed
            if path == self.target / 'DockWindow.qml' and not failed:
                failed = True
                raise OSError('simulated write failure')
            return write(path, data, mode)

        with patch.object(overlay, 'atomic_write', side_effect=fail_once):
            with self.assertRaises(OSError):
                self.run_apply()
        self.assertEqual(self.contents(), self.original)
        self.assertFalse((self.state / 'receipt.json').exists())

    def test_check_does_not_install(self):
        self.run_apply(check=True)
        self.assertEqual(self.contents(), self.original)
        self.assertFalse((self.state / 'receipt.json').exists())


FIXTURES = REPO / 'tests/fixtures'
VARIANTS = json.loads((REPO / 'variants.json').read_text())
UNOWNED = lambda path: False


class RealVariantTests(unittest.TestCase):
    """Run the real bundle against real stock files; fixtures stay in temp directories."""

    def setUp(self):
        cache = Path(os.environ.get('TMPDIR', Path.home() / '.cache/omarchy-dock-tests'))
        cache.mkdir(parents=True, exist_ok=True)
        self.root = Path(tempfile.mkdtemp(prefix='real-', dir=cache))
        self.target = self.root / 'dock'
        self.state = self.root / 'state'
        self.target.mkdir()

    def stock(self, variant, **extra):
        """Lay out a package's dock directory; extra maps names to bytes."""
        for name in (FIXTURES / variant).iterdir():
            (self.target / name.name).write_bytes(name.read_bytes())
        (self.target / 'AppGrid.qml').write_bytes(b'untouched package file')
        for name, data in extra.items():
            (self.target / name).write_bytes(data)

    def snapshot(self):
        return {p.name: p.read_bytes() for p in sorted(self.target.iterdir())}

    def run_apply(self, owner=UNOWNED, **kwargs):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            overlay.apply(REPO, self.target, self.state, owner=owner, **kwargs)
        return out.getvalue()

    def receipt(self):
        return json.loads((self.state / 'receipt.json').read_text())

    def future_quattro(self):
        """A later quattro build: a harmless line added above the patched hunks."""
        self.stock('4.6.0')
        dock = (self.target / 'Dock.qml').read_text()
        (self.target / 'Dock.qml').write_text('// A newer build.\n// More newer build.\n' + dock)

    def test_every_variant_installs_and_restores_real_files(self):
        for variant, spec in VARIANTS.items():
            with self.subTest(variant=variant):
                self.setUp()
                self.stock(variant)
                before = self.snapshot()
                self.assertIn(f'{variant}, exact file match', self.run_apply(check=True))
                self.assertEqual(self.snapshot(), before)
                self.assertIn(f'Installed dock overlay ({variant})', self.run_apply())
                for name in overlay.FILES:
                    self.assertEqual(overlay.digest((self.target / name).read_bytes()), spec['payload'][name])
                self.assertEqual((self.target / 'AppGrid.qml').read_bytes(), before['AppGrid.qml'])
                self.assertEqual(self.receipt()['variant'], variant)
                self.run_apply()  # reinstalling is idempotent
                self.run_apply(uninstall=True)
                self.assertEqual(self.snapshot(), before)

    def test_variants_are_distinct_and_cover_the_documented_builds(self):
        self.assertTrue({'4.5.0', '4.6.0-rc1', '4.6.0-rc2', '4.6.0', 'quattro-cb80d80'} <= set(VARIANTS))
        originals = [json.dumps(spec['original'], sort_keys=True) for spec in VARIANTS.values()]
        self.assertEqual(len(set(originals)), len(originals))

    def test_patch_fallback_installs_and_uninstall_restores_exactly(self):
        self.future_quattro()
        before = self.snapshot()
        output = self.run_apply(check=True)
        self.assertIn('patch', output)
        self.assertIn('applies cleanly', output)
        self.assertEqual(self.snapshot(), before)
        self.assertIn('Installed dock overlay (patch)', self.run_apply())
        dock = (self.target / 'Dock.qml').read_text()
        self.assertIn('// A newer build.', dock)
        self.assertIn('pendingPreviewScale', dock)
        for name in ('WindowIndicator.qml', 'WindowPeek.qml'):
            self.assertEqual((self.target / name).read_bytes(), (REPO / 'variants/4.6.0' / name).read_bytes())
        receipt = self.receipt()
        self.assertEqual(receipt['variant'], 'patch')
        for name in overlay.FILES:
            self.assertEqual(receipt['installed'][name], overlay.digest((self.target / name).read_bytes()))
            self.assertEqual(receipt['original'][name]['sha256'], overlay.digest(before.get(name)))
        self.assertIn('already installed', self.run_apply())
        self.run_apply(uninstall=True)
        self.assertEqual(self.snapshot(), before)

    def test_patch_fallback_uninstall_refuses_after_later_change(self):
        self.future_quattro()
        self.run_apply()
        (self.target / 'DockWindow.qml').write_bytes(b'package update')
        changed = self.snapshot()
        with self.assertRaises(ValueError):
            self.run_apply(uninstall=True)
        self.assertEqual(self.snapshot(), changed)

    def edit_dock(self, old, new):
        dock = (self.target / 'Dock.qml').read_text()
        self.assertEqual(dock.count(old), 1)
        (self.target / 'Dock.qml').write_text(dock.replace(old, new))

    def test_patch_fallback_refuses_a_conflict_and_changes_nothing(self):
        self.stock('quattro-cb80d80')
        # The context line next to the added lines was rewritten upstream.
        self.edit_dock('    pendingPins = null\n  }\n', '    pendingPins = undefined\n  }\n')
        before = self.snapshot()
        for check in (True, False):
            with self.assertRaises(ValueError) as caught:
                self.run_apply(check=check)
            self.assertIn('does not apply cleanly', str(caught.exception))
            self.assertEqual(self.snapshot(), before)
            self.assertFalse(self.state.exists())

    def test_patch_fallback_never_allows_fuzz(self):
        self.stock('quattro-cb80d80')
        # Only the outermost context line differs: patch applies this at fuzz 1.
        self.edit_dock('  onDockConfigChanged: {\n', '  onDockConfigChanged: { // rewritten\n')
        before = self.snapshot()
        with self.assertRaises(ValueError):
            self.run_apply()
        self.assertEqual(self.snapshot(), before)

    def test_patch_fallback_refuses_when_new_files_belong_to_a_package(self):
        self.future_quattro()
        (self.target / 'WindowPeek.qml').write_bytes(b'shipped by a package')
        before = self.snapshot()
        with self.assertRaises(ValueError):
            self.run_apply(owner=lambda path: path.name == 'WindowPeek.qml')
        self.assertEqual(self.snapshot(), before)

    def test_unknown_files_with_no_patch_match_are_refused(self):
        self.stock('quattro-cb80d80')
        (self.target / 'DockModel.js').write_bytes(b'something else entirely')
        before = self.snapshot()
        with self.assertRaises(ValueError):
            self.run_apply()
        self.assertEqual(self.snapshot(), before)

    def test_stray_leftovers_are_backed_up_and_restored(self):
        extra = {'WindowIndicator.qml': b'old indicator', 'WindowPeek.qml': b'old peek', 'Halo.qml': b'old halo'}
        self.stock('4.6.0-rc1', **extra)
        before = self.snapshot()
        output = self.run_apply(check=True)
        self.assertIn('4.6.0-rc1, exact file match', output)
        self.assertIn('Halo.qml', output)
        self.assertEqual(self.snapshot(), before)
        output = self.run_apply()
        self.assertIn('Halo.qml', output)
        self.assertFalse((self.target / 'Halo.qml').exists())
        for name, data in extra.items():
            self.assertEqual((self.state / ('original-' + name)).read_bytes(), data)
        self.assertEqual((self.target / 'WindowPeek.qml').read_bytes(), (REPO / 'variants/4.6.0-rc1/WindowPeek.qml').read_bytes())
        self.run_apply(uninstall=True)
        self.assertEqual(self.snapshot(), before)

    def test_stray_leftovers_with_patch_fallback(self):
        self.future_quattro()
        for name, data in {'WindowIndicator.qml': b'old indicator', 'WindowPeek.qml': b'old peek', 'Halo.qml': b'old halo'}.items():
            (self.target / name).write_bytes(data)
        before = self.snapshot()
        self.assertIn('Installed dock overlay (patch)', self.run_apply())
        self.assertFalse((self.target / 'Halo.qml').exists())
        self.run_apply(uninstall=True)
        self.assertEqual(self.snapshot(), before)

    def test_package_owned_leftovers_stop_the_install(self):
        self.stock('4.6.0-rc1', **{'WindowIndicator.qml': b'packaged'})
        before = self.snapshot()
        with self.assertRaises(ValueError):
            self.run_apply(owner=lambda path: True)
        self.assertEqual(self.snapshot(), before)

    def test_package_owned_halo_is_left_alone(self):
        self.stock('4.6.0-rc1', **{'Halo.qml': b'packaged halo'})
        before = self.snapshot()
        self.run_apply(owner=lambda path: path.name == 'Halo.qml')
        self.assertEqual((self.target / 'Halo.qml').read_bytes(), b'packaged halo')
        self.run_apply(uninstall=True)
        self.assertEqual(self.snapshot(), before)

    def test_ownership_is_asked_for_each_leftover_path(self):
        self.stock('4.6.0-rc1', **{'WindowPeek.qml': b'old', 'Halo.qml': b'halo'})
        asked = []
        self.run_apply(owner=lambda path: asked.append(path) or False)
        self.assertEqual(sorted(path.name for path in asked), ['Halo.qml', 'WindowPeek.qml'])
        self.assertTrue(all(path.parent == self.target for path in asked))

    def test_halo_symlink_is_refused(self):
        self.stock('4.6.0-rc1')
        other = self.root / 'elsewhere'
        other.write_bytes(b'leave this alone')
        (self.target / 'Halo.qml').symlink_to(other)
        with self.assertRaises(ValueError):
            self.run_apply()
        self.assertEqual(other.read_bytes(), b'leave this alone')

    def test_receipt_from_the_first_release_still_uninstalls(self):
        self.stock('4.5.0')
        before = self.snapshot()
        self.run_apply()
        receipt = self.receipt()
        del receipt['original']['Halo.qml'], receipt['installed']['Halo.qml']
        (self.state / 'receipt.json').write_text(json.dumps(receipt))
        self.run_apply(uninstall=True)
        self.assertEqual(self.snapshot(), before)

    def stale_receipt(self, variant='4.6.0-rc1'):
        """An old 4.5.0 overlay, then a package upgrade that restored stock package files."""
        self.stock('4.5.0')
        self.run_apply()
        for name in overlay.PACKAGE:
            (self.target / name).write_bytes((FIXTURES / variant / name).read_bytes())
        (self.target / 'Halo.qml').write_bytes(b'old halo')
        self.old_receipt = (self.state / 'receipt.json').read_bytes()
        return self.snapshot()

    def archives(self):
        return sorted(self.state.glob('archive-*'))

    def test_stale_receipt_check_reports_and_changes_nothing(self):
        before = self.stale_receipt()
        state_before = sorted(p.name for p in self.state.iterdir())
        output = self.run_apply(check=True)
        self.assertIn('previous overlay was replaced by a package update; its receipt will be archived', output)
        self.assertIn('4.6.0-rc1, exact file match', output)
        self.assertEqual(self.snapshot(), before)
        self.assertEqual(sorted(p.name for p in self.state.iterdir()), state_before)

    def test_stale_receipt_is_archived_and_a_fresh_install_follows(self):
        before = self.stale_receipt()
        old_backups = {p.name: p.read_bytes() for p in self.state.glob('original-*')}
        output = self.run_apply()
        self.assertIn('archived', output)
        (archive,) = self.archives()
        self.assertEqual((archive / 'receipt.json').read_bytes(), self.old_receipt)
        self.assertEqual({p.name: p.read_bytes() for p in archive.glob('original-*')}, old_backups)
        self.assertEqual(self.receipt()['variant'], '4.6.0-rc1')
        self.assertFalse((self.target / 'Halo.qml').exists())
        for name in overlay.FILES:
            self.assertEqual((self.target / name).read_bytes(), (REPO / 'variants/4.6.0-rc1' / name).read_bytes())
        # The leftovers are the fresh receipt's baseline, not the archived one's.
        self.assertEqual((self.state / 'original-Halo.qml').read_bytes(), b'old halo')
        self.assertEqual((self.state / 'original-WindowPeek.qml').read_bytes(), before['WindowPeek.qml'])
        self.run_apply(uninstall=True)
        self.assertEqual(self.snapshot(), before)
        self.assertEqual(len(self.archives()), 1)

    def test_stale_receipt_uninstall_archives_and_keeps_package_files(self):
        before = self.stale_receipt()
        output = self.run_apply(uninstall=True)
        self.assertIn('already stock', output)
        self.assertEqual(self.snapshot(), before)
        self.assertFalse((self.state / 'receipt.json').exists())
        self.assertFalse(list(self.state.glob('original-*')))
        (archive,) = self.archives()
        self.assertEqual((archive / 'receipt.json').read_bytes(), self.old_receipt)
        self.assertIn('No managed dock overlay', self.run_apply(uninstall=True))

    def test_stale_receipt_matching_a_patchable_owned_build(self):
        self.stale_receipt('quattro-cb80d80')
        dock = (self.target / 'Dock.qml').read_text()
        (self.target / 'Dock.qml').write_text('// A newer build.\n' + dock)
        owned = lambda path: path.name in overlay.PACKAGE
        self.assertIn('will be archived', self.run_apply(owner=owned, check=True))
        self.run_apply(owner=owned)
        self.assertEqual(self.receipt()['variant'], 'patch')
        self.assertEqual(len(self.archives()), 1)

    def test_changed_files_matching_neither_receipt_nor_stock_are_refused(self):
        self.stale_receipt()
        (self.target / 'Dock.qml').write_bytes(b'a local edit')
        before = self.snapshot()
        state_before = {p.name: p.read_bytes() for p in self.state.iterdir() if p.is_file()}
        for kwargs in ({}, {'check': True}, {'uninstall': True}):
            with self.assertRaises(ValueError):
                self.run_apply(**kwargs)
            self.assertEqual(self.snapshot(), before)
            self.assertEqual({p.name: p.read_bytes() for p in self.state.iterdir() if p.is_file()}, state_before)
            self.assertFalse(self.archives())

    def test_main_stale_uninstall_exits_zero(self):
        self.stale_receipt()
        argv = ['apply.py', '--bundle', str(REPO), '--target', str(self.target), '--state', str(self.state), '--uninstall']
        with patch('sys.argv', argv), contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(overlay.main(), 0)

    def test_main_reports_refusals_on_stderr(self):
        self.stock('quattro-cb80d80')
        (self.target / 'DockModel.js').write_bytes(b'changed')
        err = io.StringIO()
        argv = ['apply.py', '--bundle', str(REPO), '--target', str(self.target), '--state', str(self.state), '--check']
        with patch('sys.argv', argv), contextlib.redirect_stderr(err):
            self.assertEqual(overlay.main(), 1)
        self.assertIn('Nothing was changed', err.getvalue())


if __name__ == '__main__':
    unittest.main()
