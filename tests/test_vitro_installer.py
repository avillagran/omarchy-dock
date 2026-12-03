#!/usr/bin/python3
"""Unit tests for the Vitro installer hook (bindings wiring, autoload, uninstall)."""
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parent.parent
SCRIPT = REPO / 'scripts' / 'vitro-install.sh'


class VitroInstallerTests(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix='vitro-inst-test-'))
        self.home = self.tmp / 'home'
        self.home.mkdir()
        self.fakebin = self.tmp / 'bin'
        self.fakebin.mkdir()
        # Fake cmake / pkg-config / g++ / make / hyprctl so tests run fast & offline
        for name, body in {
            'pkg-config': '#!/bin/sh\nif [ "$1" = "--modversion" ]; then echo 0.57.2; fi\nexit 0\n',
            'g++': '#!/bin/sh\nexit 0\n',
            'make': '#!/bin/sh\nexit 0\n',
            'cmake': (
                '#!/bin/sh\n'
                'if [ "$1" = "--build" ]; then\n'
                '  printf "FAKE_VITRO_SO" > "$2/vitro.so"\n'
                'fi\n'
                'exit 0\n'
            ),
            'hyprctl': '#!/bin/sh\nexit 1\n',
        }.items():
            p = self.fakebin / name
            p.write_text(body)
            p.chmod(0o755)
        self.env = os.environ.copy()
        self.env['HOME'] = str(self.home)
        self.env['PATH'] = f"{self.fakebin}:{self.env.get('PATH', '')}"
        self.env.pop('HYPRLAND_INSTANCE_SIGNATURE', None)
        self.env['XDG_RUNTIME_DIR'] = str(self.tmp / 'run')

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_script(self, *args):
        return subprocess.run(
            ['bash', str(SCRIPT), *args],
            env=self.env,
            capture_output=True,
            text=True,
            check=False,
        )

    def test_check_succeeds_without_writing_files(self):
        r = self.run_script('--check')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('Compatible Vitro build environment', r.stdout)
        self.assertFalse((self.home / '.local').exists())
        self.assertFalse((self.home / '.config').exists())

    def test_install_is_idempotent_and_uninstall_is_clean(self):
        r1 = self.run_script()
        self.assertEqual(r1.returncode, 0, r1.stderr)
        so = self.home / '.local' / 'lib' / 'vitro' / 'vitro.so'
        load_bin = self.home / '.local' / 'bin' / 'vitro-load'
        autoload = self.home / '.config' / 'hypr' / 'vitro-autoload.lua'
        user_lua = self.home / '.config' / 'hypr' / 'vitro.lua'
        bindings = self.home / '.config' / 'hypr' / 'bindings.lua'

        self.assertTrue(so.is_file())
        self.assertEqual(so.read_text(), 'FAKE_VITRO_SO')
        self.assertTrue(load_bin.is_file())
        self.assertNotIn('Work/vitro-plugin', load_bin.read_text())
        self.assertTrue(autoload.is_file())
        self.assertIn('hyprland.start', autoload.read_text())
        self.assertNotIn('hl.plugin.load', autoload.read_text())
        self.assertNotIn('__vitro_cfg_loaded', autoload.read_text())
        self.assertTrue(user_lua.is_file())
        self.assertNotIn('__vitro_cfg_loaded', user_lua.read_text())
        self.assertIn('vitro-autoload.lua', bindings.read_text())

        # Second install must not duplicate the managed block
        r2 = self.run_script()
        self.assertEqual(r2.returncode, 0, r2.stderr)
        self.assertEqual(bindings.read_text().count('BEGIN VITRO'), 1)

        # Uninstall removes managed files and strips managed block
        ru = self.run_script('--uninstall')
        self.assertEqual(ru.returncode, 0, ru.stderr)
        self.assertFalse(so.exists())
        self.assertFalse(load_bin.exists())
        self.assertFalse(autoload.exists())
        self.assertFalse(user_lua.exists())
        self.assertNotIn('BEGIN VITRO', bindings.read_text())

    def test_preserves_custom_vitro_lua_and_upgrades_existing_binding(self):
        hypr = self.home / '.config' / 'hypr'
        hypr.mkdir(parents=True)
        user_lua = hypr / 'vitro.lua'
        user_lua.write_text('-- My personal custom vitro.lua\n')
        bindings = hypr / 'bindings.lua'
        bindings.write_text('-- existing\ndofile(os.getenv("HOME") .. "/.config/hypr/vitro.lua")\n')

        r = self.run_script()
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(user_lua.read_text(), '-- My personal custom vitro.lua\n')
        btxt = bindings.read_text()
        self.assertIn('vitro-autoload.lua', btxt)
        self.assertNotIn('/.config/hypr/vitro.lua', btxt)

        # Uninstall preserves custom user vitro.lua
        ru = self.run_script('--uninstall')
        self.assertEqual(ru.returncode, 0, ru.stderr)
        self.assertTrue(user_lua.is_file())
        self.assertEqual(user_lua.read_text(), '-- My personal custom vitro.lua\n')

    def test_version_mismatch_warns_clearly_and_completes_install(self):
        # Running Hyprland 0.56.2 while pkg-config headers are 0.57.2
        hyprctl = self.fakebin / 'hyprctl'
        hyprctl.write_text(
            '#!/bin/sh\n'
            'case "$1" in\n'
            '  version) echo "Hyprland 0.56.2 built from branch v0.56.2"; exit 0 ;;\n'
            '  plugin)\n'
            '    if [ "$2" = "load" ]; then echo "Plugin could not be loaded: undefined symbol"; exit 0; fi\n'
            '    if [ "$2" = "list" ]; then echo ""; exit 0; fi\n'
            '    exit 0 ;;\n'
            '  *) exit 0 ;;\n'
            'esac\n'
        )
        hyprctl.chmod(0o755)
        self.env['HYPRLAND_INSTANCE_SIGNATURE'] = 'fake_sig'

        rc = self.run_script('--check')
        self.assertEqual(rc.returncode, 0, rc.stderr)
        self.assertIn('running Hyprland is 0.56.2 while installed headers are 0.57.2', rc.stdout)

        ri = self.run_script()
        self.assertEqual(ri.returncode, 0, ri.stderr)
        self.assertIn('built for Hyprland 0.57.2, but the running session is 0.56.2', ri.stderr)
        self.assertIn('will autoload after Hyprland restarts', ri.stdout)

    def test_same_version_load_failure_is_not_swallowed(self):
        hyprctl = self.fakebin / 'hyprctl'
        hyprctl.write_text(
            '#!/bin/sh\n'
            'case "$1" in\n'
            '  version) echo "Hyprland 0.57.2 built from branch v0.57.2"; exit 0 ;;\n'
            '  plugin)\n'
            '    if [ "$2" = "load" ]; then echo "Plugin could not be loaded: ABI mismatch"; exit 0; fi\n'
            '    if [ "$2" = "list" ]; then echo ""; exit 0; fi\n'
            '    exit 0 ;;\n'
            '  *) exit 0 ;;\n'
            'esac\n'
        )
        hyprctl.chmod(0o755)
        self.env['HYPRLAND_INSTANCE_SIGNATURE'] = 'fake_sig'

        ri = self.run_script()
        self.assertNotEqual(ri.returncode, 0)
        self.assertIn('Failed to load Vitro plugin', ri.stderr)
        self.assertIn('ABI mismatch', ri.stderr)


if __name__ == '__main__':
    unittest.main()
