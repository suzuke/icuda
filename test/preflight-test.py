#!/usr/bin/env python3
"""Exercise the real preflight with canned IOKit and process observations; no hardware."""
import os
import pathlib
import plistlib
import re
import shutil
import subprocess
import tempfile
import time
import unittest

ROOT = pathlib.Path(os.environ.get('PREFLIGHT_TEST_ROOT', pathlib.Path(__file__).resolve().parents[1]))
BUILD = pathlib.Path(os.environ.get('PREFLIGHT_TEST_BUILD', ROOT / 'build')).resolve()

class Preflight(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix='icuda-preflight-test-')
        self.addCleanup(self.tmp.cleanup)
        self.d = pathlib.Path(self.tmp.name)
        self.bin = self.d / 'bin'
        self.bin.mkdir()
        def stub(name, text):
            p = self.bin / name
            p.write_text('#!/bin/sh\n' + text + '\n')
            p.chmod(0o755)
        node = {'vendor-id': (0x10de).to_bytes(4, 'little'), 'device-id': (0x2544).to_bytes(4, 'little'),
                'class-code': (0x030000).to_bytes(4, 'little'), 'IOPCIResourced': True,
                'IOPCIExpressLinkStatus': 0x2044, 'IOPCIExpressLinkCapabilities': 1 << 20}
        (self.d / 'pci.plist').write_bytes(plistlib.dumps([node]))
        stub('ioreg', 'case "$1" in -a) cat "$FIXTURE/pci.plist" ;; *) cat "$FIXTURE/dart" ;; esac')
        stub('system_profiler', 'exit 0')
        stub('pgrep', 'case "$2" in *SystemExtensions*) cat "$FIXTURE/dext-pids" ;; esac')
        (self.d / 'dext-pids').write_text('4321\n')
        stub('ps', 'case "$1" in -p) echo "Mon Nov 23 00:00:00 2026" ;; esac')
        stub('date', 'case "$1" in -j) echo 200 ;; -r) echo fixture-time ;; *) /bin/date "$@" ;; esac')
        stub('sysctl', 'echo "{ sec = 50, usec = 0 }"')
        stub('pmset', 'exit 0')
        (self.d / 'dart').write_text('')
        self.env = dict(os.environ, PATH=str(self.bin) + ':' + os.environ['PATH'], FIXTURE=str(self.d),
                        ICUDA_STATE_DIR=str(self.d / 'state'), HOME=str(self.d), TMPDIR=str(self.d))
        self.env.pop('DART_STALE', None)
        self.env.pop('DEXT_SEEN', None)
        self.env.pop('XDG_CACHE_HOME', None)
        self.state = self.d / 'state'
        self.state.mkdir()
    def run_preflight(self):
        return subprocess.run(['sh', str(ROOT / 'tools/preflight.sh')], env=self.env, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    def record(self, epoch=200):
        (self.state / 'dext-seen').write_text(f'newest={epoch}\nboot=50\n')
    def test_clear_dart_override_keeps_default_record(self):
        default = self.d / 'Library/Application Support/icuda/dext-seen'
        default.parent.mkdir(parents=True)
        default.write_text('default record must survive\n')
        other = self.d / 'other'
        other.mkdir()
        snapshot, adjacent = other / 'dart-stale', other / 'dext-seen'
        snapshot.write_text('snapshot\n')
        adjacent.write_text('adjacent record\n')
        env = dict(self.env, DART_STALE=str(snapshot))
        env.pop('ICUDA_STATE_DIR')
        r = subprocess.run(['sh', str(ROOT / 'tools/dart-stale.sh'), '--clear'], env=env, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertTrue(default.exists(), 'the default-location record was deleted')
        self.assertEqual(default.read_text(), 'default record must survive\n')
        self.assertFalse(snapshot.exists())
        self.assertFalse(adjacent.exists())
    def test_preflight_dart_override_uses_adjacent_record(self):
        default = self.d / 'Library/Application Support/icuda/dext-seen'
        default.parent.mkdir(parents=True)
        default.write_text('newest=200\nboot=50\n')
        other = self.d / 'other'
        other.mkdir()
        (other / 'dext-seen').write_text('newest=100\nboot=50\n')
        self.env.pop('ICUDA_STATE_DIR')
        self.env['DART_STALE'] = str(other / 'dart-stale')
        r = self.run_preflight()
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('a new dext instance since the record', r.stdout)
        self.assertIn('VERDICT: ABORT', r.stdout)
        self.assertEqual(default.read_text(), 'newest=200\nboot=50\n')
    def test_first_record_unwritable_aborts(self):
        self.state.chmod(0o500)
        self.addCleanup(self.state.chmod, 0o700)
        r = self.run_preflight()
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('cannot record dext instance', r.stdout)
        self.assertIn('VERDICT: ABORT', r.stdout)
        self.assertNotIn('recorded (first sighting)', r.stdout)
        self.assertFalse((self.state / 'dext-seen').exists())
    def test_selftest_never_probes_system(self):
        for name in ('ioreg', 'system_profiler', 'pgrep', 'ps', 'sysctl', 'pmset', 'log'):
            program = self.bin / name
            body = 'cat "$FIXTURE/pci.plist"' if name == 'ioreg' else 'exit 0'
            program.write_text(f'#!/bin/sh\necho {name} >> "$FIXTURE/system-called"\n{body}\n')
            program.chmod(0o755)
        r = subprocess.run(['sh', str(ROOT / 'tools/preflight.sh'), '--selftest'], env=self.env, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn('preflight --selftest: dart_verdict OK on all 8 combinations', r.stdout)
        self.assertIn('dextcount_verdict OK on 6 (5 or more REFUSES)', r.stdout)
        self.assertFalse((self.d / 'system-called').exists(), 'selftest inspected OS state')
        self.assertEqual(list(self.state.iterdir()), [])
    def test_sentinel_checks_user_caches_only(self):
        script = self.d / 'checkout/tools/tinygpu-sentinel.sh'
        script.parent.mkdir(parents=True)
        shutil.copy2(ROOT / 'tools/tinygpu-sentinel.sh', script)
        xdg = self.d / 'xdg'
        pin = 'c0d024f9ff0e1dc8fdf217f255da7101d91e8323'
        for cache in (xdg / 'tinygrad', self.d / 'Library/Caches/tinygrad'):
            downloads = cache / 'downloads'
            downloads.mkdir(parents=True)
            (downloads / f'TinyGPU_{pin}.zip').touch()
        env = dict(self.env, XDG_CACHE_HOME=str(xdg))
        r = subprocess.run(['sh', str(script), 'check'], env=env, text=True,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertEqual(r.stdout.count('present:'), 2, r.stdout)
        self.assertNotIn(str(script.parent.parent / '.cache'), r.stdout)
    def test_first_sighting_notice_is_in_card_log(self):
        fake_preflight = self.d / 'fake-preflight.sh'
        fake_preflight.write_text('#!/bin/sh\necho "   no dext record exists at fixture; first sighting will be recorded"\necho "   dext instances: 1, recorded (first sighting)"\necho "VERDICT: OK to proceed"\n')
        model = self.d / 'model.gguf'
        model.touch()
        firmware = self.d / 'firmware'
        (firmware / 'nvidia').mkdir(parents=True)
        env = {k: v for k, v in self.env.items() if not k.startswith(('KC_', 'ICUDAD_', 'MB_'))}
        env.update(ICUDA_BUILD=str(BUILD), MACUDA='/nonexistent', KC_MODEL=str(model), KC_FAKE_CLIENT=str(BUILD / 'card_fakeclient'),
                   KC_PREFLIGHT=str(fake_preflight), KC_SERVER_PGREP='^icuda-test-no-such-server$',
                   KC_GPU_PGREP='^icuda-test-no-such-gpu$', KC_LOGROOT=str(self.d / 'logs'), KC_KERNLOG='0',
                   KC_TEST_FW_DIR=str(firmware),
                   ICUDAD_REAL_CARD_OK='1', ICUDAD_REAL_READONLY_OK='1')
        r = subprocess.run(['bash', str(ROOT / 'test/card/kill-client.sh'), '--owner-present', '--foreground'],
                           env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
        private = re.search(r'icudad socket (/tmp/icuda-card\.[A-Za-z0-9]{6})/icudad\.sock', r.stdout)
        if private:
            self.addCleanup(pathlib.Path(private.group(1)).rmdir)
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('no TinyGPU server process matches', r.stdout)
        self.assertIn('preflight: no dext record exists at fixture', r.stdout)
    def test_upstream_loss_names_installed_and_worktree_clear(self):
        server, listen = self.d / 'server.sock', self.d / 'proxy.sock'
        def stop(proc):
            if proc.poll() is None:
                proc.kill()
            proc.wait(timeout=10)
        def wait_socket(path, proc):
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                if path.exists():
                    return
                if proc.poll() is not None:
                    self.fail(f'{proc.args} exited before {path} appeared')
                time.sleep(.05)
            self.fail(f'{path} did not appear')
        with (self.d / 'mock.log').open('w') as mock_log, (self.d / 'proxy.log').open('w') as proxy_log:
            mock = subprocess.Popen([str(BUILD / 'mock_tg'), '--listen', str(server)], env=self.env,
                                    stdout=mock_log, stderr=subprocess.STDOUT)
            self.addCleanup(stop, mock)
            wait_socket(server, mock)
            proxy = subprocess.Popen([str(BUILD / 'icudad'), '--listen', str(listen), '--upstream', str(server)],
                                     env=self.env, stdout=proxy_log, stderr=subprocess.STDOUT)
            self.addCleanup(stop, proxy)
            wait_socket(listen, proxy)
            mock.kill()
            mock.wait(timeout=10)
            proxy.wait(timeout=20)
        text = (self.d / 'proxy.log').read_text()
        self.assertIn('upstream lost', text)
        self.assertIn('ICUDA_BMCLEAR_REAL_OK=1 "$HOME/.local/libexec/icuda/icuda-bmclear" --real', text)
        self.assertIn('ICUDA_BMCLEAR_REAL_OK=1 ./build/icuda-bmclear --real', text)
    def test_stale_snapshot(self):
        self.record()
        line = '"pci-dart-error-data" = <abcd>'
        (self.d / 'dart').write_text(line + '\n')
        (self.state / 'dart-stale').write_text('why=fixture\n' + line + '\n')
        r = self.run_preflight()
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn('byte-identical to the snapshot: stale', r.stdout)
        self.assertIn('VERDICT: OK', r.stdout)
    def test_new_dart_fault(self):
        self.record()
        (self.d / 'dart').write_text('"pci-dart-error-data" = <abcd>\n')
        (self.state / 'dart-stale').write_text('"pci-dart-error-data" = <beef>\n')
        r = self.run_preflight()
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('VERDICT: ABORT - do not touch the GPU [new DART error data]', r.stdout)
    def test_disappeared_dart_snapshot(self):
        self.record()
        (self.state / 'dart-stale').write_text('when=fixture\n"pci-dart-error-data" = <abcd>\n')
        r = self.run_preflight()
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('nub re-enumerated since the DART snapshot', r.stdout)
        self.assertIn('VERDICT: ABORT', r.stdout)
    def set_dext_count(self, n):
        (self.d / 'dext-pids').write_text(''.join(f'{4321 + i}\n' for i in range(n)))
    def test_dext_count_single_has_no_warning(self):
        self.record()
        r = self.run_preflight()
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertNotIn('leftover', r.stdout)
        self.assertIn('VERDICT: OK', r.stdout)
    def test_dext_count_leftovers_warn(self):
        self.record()
        self.set_dext_count(3)
        r = self.run_preflight()
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn('WARNING: 2 leftover dext instances in this boot', r.stdout)
        self.assertIn('reboot before replugging', r.stdout)
        self.assertIn('VERDICT: OK', r.stdout)
    def test_dext_count_many_aborts(self):
        self.record()
        self.set_dext_count(5)
        r = self.run_preflight()
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('VERDICT: ABORT', r.stdout)
        self.assertIn('5 dext instances in this boot: reboot the Mac before any GPU step or replug', r.stdout)
        self.assertIn('dart-stale.sh --clear cannot clear it', r.stdout)
    def test_dext_count_aborts_without_record(self):
        self.set_dext_count(5)
        r = self.run_preflight()
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('5 dext instances in this boot', r.stdout)
    def test_changed_dext(self):
        self.record(100)
        r = self.run_preflight()
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('a new dext instance since the record', r.stdout)
        self.assertIn('VERDICT: ABORT', r.stdout)
    def test_missing_record_first_sighting(self):
        r = self.run_preflight()
        self.assertEqual(r.returncode, 0, r.stdout)
        self.assertIn('no dext record exists', r.stdout)
        self.assertIn('first sighting', r.stdout)
        self.assertIn('newest=200', (self.state / 'dext-seen').read_text())
        self.assertIn('VERDICT: OK', r.stdout)

if __name__ == '__main__':
    unittest.main(verbosity=2)
