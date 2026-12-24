#!/usr/bin/env python3
"""Checks of scripts/check-switches.py on planted trees."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name('check-switches.py')
spec = importlib.util.spec_from_file_location('check_switches', SCRIPT)
check_switches = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(check_switches)


class CheckSwitches(unittest.TestCase):
    def run_check(self, planted='', folder='driver', drop=None):
        with tempfile.TemporaryDirectory() as d:
            for name in check_switches.FOLDERS:
                (Path(d) / name / 'sub').mkdir(parents=True)
            listed = ''.join(f'getenv("{n}");\n' for n in sorted(check_switches.ALLOWED) if n != drop)
            (Path(d) / 'driver' / 'listed.cpp').write_text(listed)
            (Path(d) / folder / 'sub' / 'planted.h').write_text(planted)
            return subprocess.run([sys.executable, '-I', str(SCRIPT), d], text=True, capture_output=True)

    def test_listed_switches_pass(self):
        r = self.run_check('// D9MT_SPECULATIVE_KNOB in a comment\nlog("D9MT_SPECULATIVE_KNOB is gone");\n')
        self.assertEqual(r.returncode, 0, r.stdout)

    def test_unlisted_switch_fails(self):
        for folder in check_switches.FOLDERS:
            for read in ('std::getenv("D9MT_SPECULATIVE_KNOB")',
                         'env::getEnvVar( "D9MT_SPECULATIVE_KNOB" )',
                         'GetEnvironmentVariableW(L"D9MT_SPECULATIVE_KNOB", buf, 4)',
                         'readSwitch(\n  "D9MT_SPECULATIVE_KNOB")'):
                with self.subTest(folder=folder, read=read):
                    r = self.run_check(read + ';\n', folder)
                    self.assertEqual(r.returncode, 1, r.stdout)
                    self.assertIn(f'{folder}/sub/planted.h:', r.stdout)
                    self.assertIn("D9MT_SPECULATIVE_KNOB isn't in ALLOWED", r.stdout)

    def test_stale_entry_fails(self):
        r = self.run_check(drop='D9MT_PROFILE')
        self.assertEqual(r.returncode, 1, r.stdout)
        self.assertIn('ALLOWED lists D9MT_PROFILE, which nothing reads', r.stdout)


if __name__ == '__main__':
    unittest.main()
