#!/usr/bin/env python3
"""Checks of scripts/arm64-prune-list.py on made-up asset lists."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).with_name('arm64-prune-list.py')
PINS = SCRIPT.parent.parent / '.github' / 'protected-pins.txt'


def archive(n):
    return f'd9mt-arm64-{n:040x}.tar.xz'


def assets(count):
    """count archives, 0 the oldest, each with its .sha256."""
    return ''.join(f'2026-01-01T00:{n:02}:00Z\t{100 + 2 * n + i}\t{archive(n)}{suffix}\n'
                   for n in range(count) for i, suffix in enumerate(('', '.sha256')))


class PruneList(unittest.TestCase):
    def run_script(self, listed, pins, published):
        with tempfile.TemporaryDirectory() as d:
            (Path(d) / 'assets').write_text(listed)
            (Path(d) / 'pins').write_text(pins)
            return subprocess.run([sys.executable, '-I', str(SCRIPT), f'{d}/assets', f'{d}/pins', published],
                                  text=True, capture_output=True)

    def test_keeps_the_newest_and_the_pinned(self):
        r = self.run_script(assets(33), f'# why\n{1:040x}\n', archive(32))
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stdout.splitlines(), [f'105 {archive(2)}.sha256', f'104 {archive(2)}',
                                                 f'101 {archive(0)}.sha256', f'100 {archive(0)}'])

    def test_an_abbreviated_pin_counts(self):
        name = 'd9mt-arm64-abcdef1' + '0' * 33 + '.tar.xz'
        listed = f'2025-01-01T00:00:00Z\t1\t{name}\n' + assets(30)
        self.assertEqual(self.run_script(listed, 'abcdef1\n', archive(29)).stdout, '')
        self.assertEqual(self.run_script(listed, 'abcdef2\n', archive(29)).stdout, f'1 {name}\n')

    def test_deletes_nothing_when_unsure(self):
        good, pin = assets(33), 'abcdef1\n'
        for what, listed, pins, published in (
                ('an empty list', '', pin, archive(32)),
                ('a line without a name', good + '2026-01-01T00:00:00Z\t7\t\n', pin, archive(32)),
                ('an error message for a list', good + '{"message": "Bad credentials"}\n', pin, archive(32)),
                ('a list without the new archive', good, pin, archive(33)),
                ('no pins', good, '# none\n', archive(32)),
                ('a pin that is no commit', good, 'abcdef1\nv0.3.0\n', archive(32))):
            with self.subTest(what):
                r = self.run_script(listed, pins, published)
                self.assertNotEqual(r.returncode, 0)
                self.assertEqual(r.stdout, '')

    def test_the_repository_pins_parse(self):
        r = self.run_script(assets(33), PINS.read_text(), archive(32))
        self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == '__main__':
    unittest.main()
