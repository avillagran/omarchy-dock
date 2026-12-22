#!/usr/bin/python3
"""Unit tests for pacman upgrade persistence hooks, Vitro ABI auto-rebuild, and update notifier."""
import http.server
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import unittest

REPO = Path(__file__).resolve().parent.parent
SYSTEM_HOOK = REPO / 'scripts' / 'system-hook.py'
POST_UPGRADE = REPO / 'scripts' / 'post-upgrade.sh'
UPDATE_NOTIFIER = REPO / 'scripts' / 'update-notifier.sh'
VITRO_INSTALL = REPO / 'scripts' / 'vitro-install.sh'
FIXTURE_460 = REPO / 'tests' / 'fixtures' / '4.6.0'


class PersistenceAndUpdatesTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='omarchy-dock-persist-'))
        self.state = self.tmp / 'state'
        self.hooks = self.tmp / 'hooks'
        self.target = self.tmp / 'dock'
        self.home = self.tmp / 'home'
        self.home.mkdir()
        shutil.copytree(FIXTURE_460, self.target)

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_system_hook_install_check_and_uninstall(self):
        # Check before install writes nothing
        rc = subprocess.run(
            ['python3', str(SYSTEM_HOOK), '--bundle', str(REPO), '--state', str(self.state), '--hooks-dir', str(self.hooks), '--check'],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(rc.returncode, 0, rc.stderr)
        self.assertIn('not yet installed', rc.stdout)
        self.assertFalse(self.hooks.exists())

        # Legacy hooks from pre-1.0 omarchy-dock installs must be cleaned up automatically
        self.hooks.mkdir(parents=True, exist_ok=True)
        legacy_dock = self.hooks / '99-omarchy-dock.hook'
        legacy_vitro = self.hooks / '99-omarchy-dock-vitro.hook'
        legacy_dock.write_text('# legacy\n')
        legacy_vitro.write_text('# legacy\n')

        # Install hooks + cached bundle
        ri = subprocess.run(
            ['python3', str(SYSTEM_HOOK), '--bundle', str(REPO), '--state', str(self.state), '--hooks-dir', str(self.hooks)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(ri.returncode, 0, ri.stderr)
        dock_hook = self.hooks / '99-vitro-dock.hook'
        vitro_hook = self.hooks / '99-vitro-hyprland.hook'
        cached_post = self.state / 'bundle' / 'scripts' / 'post-upgrade.sh'
        self.assertTrue(dock_hook.is_file())
        self.assertTrue(vitro_hook.is_file())
        self.assertFalse(legacy_dock.exists())
        self.assertFalse(legacy_vitro.exists())
        self.assertTrue(cached_post.is_file())
        self.assertIn('usr/share/omarchy/shell/plugins/dock/*', dock_hook.read_text())
        self.assertIn(f'Exec = {cached_post} dock', dock_hook.read_text())
        self.assertIn(f'Exec = {cached_post} hyprland', vitro_hook.read_text())

        # Uninstall cleans hooks and cached bundle
        ru = subprocess.run(
            ['python3', str(SYSTEM_HOOK), '--bundle', str(REPO), '--state', str(self.state), '--hooks-dir', str(self.hooks), '--uninstall'],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(ru.returncode, 0, ru.stderr)
        self.assertFalse(dock_hook.exists())
        self.assertFalse(vitro_hook.exists())
        self.assertFalse((self.state / 'bundle').exists())

    def test_post_upgrade_reapplies_dock_after_pacman_overwrites_to_stock(self):
        # 1. Install overlay + hooks
        r1 = subprocess.run(
            ['python3', str(REPO / 'scripts' / 'apply.py'), '--bundle', str(REPO), '--target', str(self.target), '--state', str(self.state)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(r1.returncode, 0, r1.stderr)
        r2 = subprocess.run(
            ['python3', str(SYSTEM_HOOK), '--bundle', str(REPO), '--state', str(self.state), '--hooks-dir', str(self.hooks)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertTrue((self.target / 'WindowPeek.qml').is_file())

        # 2. Simulate pacman upgrading omarchy: overwrites stock files back to 4.6.0
        for name in ('Dock.qml', 'DockWindow.qml', 'DockModel.js'):
            shutil.copy2(FIXTURE_460 / name, self.target / name)
        (self.target / 'WindowPeek.qml').unlink()
        (self.target / 'WindowIndicator.qml').unlink()

        # 3. Run pacman PostTransaction hook
        restart_log = self.tmp / 'restart.log'
        fake_restart = self.tmp / 'fake-restart.sh'
        fake_restart.write_text(f'#!/bin/sh\necho RESTARTED >> "{restart_log}"\n')
        fake_restart.chmod(0o755)
        env = os.environ.copy()
        env['OMARCHY_DOCK_BUNDLE'] = str(self.state / 'bundle')
        env['OMARCHY_DOCK_STATE'] = str(self.state)
        env['OMARCHY_DOCK_TARGET'] = str(self.target)
        env['OMARCHY_DOCK_RESTART_CMD'] = str(fake_restart)
        rp = subprocess.run(
            ['bash', str(self.state / 'bundle' / 'scripts' / 'post-upgrade.sh'), 'dock'],
            env=env, capture_output=True, text=True, check=False,
        )
        self.assertEqual(rp.returncode, 0, rp.stderr)
        self.assertIn('Installed dock overlay', rp.stdout)
        self.assertTrue((self.target / 'WindowPeek.qml').is_file())
        self.assertTrue((self.target / 'WindowIndicator.qml').is_file())
        self.assertFalse((self.state / 'dock-needs-update').exists())
        self.assertEqual(restart_log.read_text().strip(), 'RESTARTED')

    def test_post_upgrade_incompatible_upstream_keeps_stock_and_notifies(self):
        subprocess.run(
            ['python3', str(SYSTEM_HOOK), '--bundle', str(REPO), '--state', str(self.state), '--hooks-dir', str(self.hooks)],
            check=True, capture_output=True,
        )
        # Replace Dock.qml with an incompatible future upstream version
        (self.target / 'Dock.qml').write_text('// completely rewritten incompatible dock\n')
        notify_log = self.tmp / 'notify.log'
        fake_notify = self.tmp / 'fake-notify.sh'
        fake_notify.write_text(f'#!/bin/sh\nprintf "%s\\n" "$*" >> "{notify_log}"\n')
        fake_notify.chmod(0o755)
        env = os.environ.copy()
        env['OMARCHY_DOCK_BUNDLE'] = str(self.state / 'bundle')
        env['OMARCHY_DOCK_STATE'] = str(self.state)
        env['OMARCHY_DOCK_TARGET'] = str(self.target)
        env['OMARCHY_DOCK_NOTIFY_CMD'] = str(fake_notify)
        rp = subprocess.run(
            ['bash', str(self.state / 'bundle' / 'scripts' / 'post-upgrade.sh'), 'dock'],
            env=env, capture_output=True, text=True, check=False,
        )
        # Must NEVER fail pacman transaction
        self.assertEqual(rp.returncode, 0)
        self.assertEqual((self.target / 'Dock.qml').read_text(), '// completely rewritten incompatible dock\n')
        self.assertTrue((self.state / 'dock-needs-update').is_file())
        self.assertIn('Vitro dock extension needs an update', notify_log.read_text())

    def test_vitro_load_auto_rebuilds_when_hyprland_upgrades(self):
        fakebin = self.tmp / 'bin'
        fakebin.mkdir()
        build_log = self.tmp / 'rebuild.log'
        ver_state = self.tmp / 'hypr.ver'
        ver_state.write_text('0.57.2\n')
        loaded_flag = self.tmp / 'loaded'
        for name, body in {
            'pkg-config': f'#!/bin/sh\nif [ "$1" = "--modversion" ]; then cat "{ver_state}"; fi\nexit 0\n',
            'g++': '#!/bin/sh\nexit 0\n',
            'make': '#!/bin/sh\nexit 0\n',
            'cmake': (
                '#!/bin/sh\n'
                'if [ "$1" = "--build" ]; then\n'
                f'  ver=$(cat "{ver_state}")\n'
                f'  echo "BUILT_$ver" >> "{build_log}"\n'
                '  printf "VITRO_%s" "$ver" > "$2/vitro.so"\n'
                'fi\n'
                'exit 0\n'
            ),
            'hyprctl': (
                '#!/bin/sh\n'
                f'ver=$(cat "{ver_state}")\n'
                'case "$1" in\n'
                '  version) echo "Hyprland $ver built from branch"; exit 0 ;;\n'
                f'  plugin) if [ "$2" = "load" ]; then touch "{loaded_flag}"; fi\n'
                f'          if [ "$2" = "list" ] && [ -f "{loaded_flag}" ]; then echo "Plugin vitro by test"; fi\n'
                '          exit 0 ;;\n'
                '  reload|configerrors) exit 0 ;;\n'
                'esac\nexit 0\n'
            ),
        }.items():
            p = fakebin / name
            p.write_text(body)
            p.chmod(0o755)

        env = os.environ.copy()
        env['HOME'] = str(self.home)
        env['PATH'] = f"{fakebin}:{env.get('PATH', '')}"
        env['HYPRLAND_INSTANCE_SIGNATURE'] = 'test-sig'

        # Initial install at Hyprland 0.57.2
        r1 = subprocess.run(['bash', str(VITRO_INSTALL), '--bundle', str(REPO)], env=env, capture_output=True, text=True)
        self.assertEqual(r1.returncode, 0, r1.stderr)
        so = self.home / '.local' / 'lib' / 'vitro' / 'vitro.so'
        self.assertEqual(so.read_text(), 'VITRO_0.57.2')
        self.assertEqual((self.home / '.local' / 'lib' / 'vitro' / 'hyprland.version').read_text().strip(), '0.57.2')

        # Simulate Hyprland upgrade to 0.58.0 and next login calling vitro-load
        ver_state.write_text('0.58.0\n')
        loaded_flag.unlink(missing_ok=True)
        r2 = subprocess.run([str(self.home / '.local' / 'bin' / 'vitro-load')], env=env, capture_output=True, text=True)
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertEqual(so.read_text(), 'VITRO_0.58.0')
        self.assertEqual((self.home / '.local' / 'lib' / 'vitro' / 'hyprland.version').read_text().strip(), '0.58.0')
        self.assertIn('BUILT_0.58.0', build_log.read_text())

    def test_update_notifier_notifies_once_and_uninstalls_cleanly(self):
        env = os.environ.copy()
        env['HOME'] = str(self.home)
        env['XDG_RUNTIME_DIR'] = str(self.tmp / 'run')

        # Seed legacy omarchy-dock notifier files to verify clean automatic migration
        legacy_bin = self.home / '.local' / 'bin' / 'omarchy-dock-check-update'
        legacy_bin.parent.mkdir(parents=True, exist_ok=True)
        legacy_bin.write_text('#!/bin/sh\n')
        legacy_timer = self.home / '.config' / 'systemd' / 'user' / 'omarchy-dock-update.timer'
        legacy_timer.parent.mkdir(parents=True, exist_ok=True)
        legacy_timer.write_text('[Timer]\n')

        # Install notifier
        ri = subprocess.run(['bash', str(UPDATE_NOTIFIER), '--bundle', str(REPO)], env=env, capture_output=True, text=True)
        self.assertEqual(ri.returncode, 0, ri.stderr)
        check_bin = self.home / '.local' / 'bin' / 'vitro-check-update'
        timer = self.home / '.config' / 'systemd' / 'user' / 'vitro-update.timer'
        self.assertTrue(check_bin.is_file())
        self.assertTrue(timer.is_file())
        self.assertFalse(legacy_bin.exists())
        self.assertFalse(legacy_timer.exists())

        # Start local mock GitHub Releases endpoint
        payload = {'tag_name': 'v9.9.9'}

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                body = json.dumps(payload).encode()
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                pass

        srv = http.server.HTTPServer(('127.0.0.1', 0), Handler)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        try:
            notify_log = self.tmp / 'upd-notify.log'
            fake_notify = self.tmp / 'fake-upd-notify.sh'
            fake_notify.write_text(f'#!/bin/sh\nprintf "%s\\n" "$5" >> "{notify_log}"\n')
            fake_notify.chmod(0o755)
            env['OMARCHY_DOCK_RELEASE_URL'] = f'http://127.0.0.1:{srv.server_port}/latest'
            env['OMARCHY_DOCK_NOTIFY_CMD'] = str(fake_notify)
            env['OMARCHY_DOCK_STATE'] = str(self.state)

            # First check notifies once
            r1 = subprocess.run([str(check_bin)], env=env, capture_output=True, text=True)
            self.assertEqual(r1.returncode, 0, r1.stderr)
            self.assertEqual(len(notify_log.read_text().splitlines()), 1)
            self.assertIn('v9.9.9 available', notify_log.read_text())

            # Second check for same release stays silent (no spam)
            r2 = subprocess.run([str(check_bin)], env=env, capture_output=True, text=True)
            self.assertEqual(r2.returncode, 0, r2.stderr)
            self.assertEqual(len(notify_log.read_text().splitlines()), 1)

            # Same version as installed stays silent even with --force
            payload['tag_name'] = (REPO / 'VERSION').read_text().strip()
            r3 = subprocess.run([str(check_bin), '--force'], env=env, capture_output=True, text=True)
            self.assertEqual(r3.returncode, 0, r3.stderr)
            self.assertIn('Up to date', r3.stdout)
            self.assertEqual(len(notify_log.read_text().splitlines()), 1)
        finally:
            srv.shutdown()
            srv.server_close()

        # Uninstall cleans everything
        ru = subprocess.run(['bash', str(UPDATE_NOTIFIER), '--bundle', str(REPO), '--uninstall'], env=env, capture_output=True, text=True)
        self.assertEqual(ru.returncode, 0, ru.stderr)
        self.assertFalse(check_bin.exists())
        self.assertFalse(timer.exists())


if __name__ == '__main__':
    unittest.main()
