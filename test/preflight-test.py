#!/usr/bin/env python3
"""Exercise the real preflight with canned IOKit and process observations; no hardware."""
import os
import pathlib
import plistlib
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(os.environ.get('PREFLIGHT_TEST_ROOT', pathlib.Path(__file__).resolve().parents[1]))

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
        stub('pgrep', 'case "$2" in *SystemExtensions*) echo 4321 ;; esac')
        stub('ps', 'case "$1" in -p) echo "Mon Nov 23 00:00:00 2026" ;; esac')
        stub('date', 'case "$1" in -j) echo 200 ;; -r) echo fixture-time ;; *) /bin/date "$@" ;; esac')
        stub('sysctl', 'echo "{ sec = 50, usec = 0 }"')
        stub('pmset', 'exit 0')
        (self.d / 'dart').write_text('')
        self.env = dict(os.environ, PATH=str(self.bin) + ':' + os.environ['PATH'], FIXTURE=str(self.d),
                        ICUDA_STATE_DIR=str(self.d / 'state'), HOME=str(self.d), TMPDIR=str(self.d))
        self.env.pop('DART_STALE', None)
        self.env.pop('DEXT_SEEN', None)
        self.state = self.d / 'state'
        self.state.mkdir()
    def run_preflight(self):
        return subprocess.run(['sh', str(ROOT / 'tools/preflight.sh')], env=self.env, text=True,
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    def record(self, epoch=200):
        (self.state / 'dext-seen').write_text(f'newest={epoch}\nboot=50\n')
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
