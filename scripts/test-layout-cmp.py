#!/usr/bin/env python3
"""test-layout-cmp.py: the bridge's structs pass scripts/layout_cmp.py, and it fails on each kind of
field that changes between targets, on a record only some targets have, and on a header without any."""
import pathlib
import subprocess
import sys
import tempfile

CMP = pathlib.Path(__file__).resolve().parent / 'layout_cmp.py'
fails = 0


def check(name, want, *headers):
    global fails
    p = subprocess.run([sys.executable, '-I', CMP, *headers], capture_output=True, text=True)
    ok = p.returncode == want
    fails += not ok
    print(f'  {name}: {"ok" if ok else f"FAIL (exit {p.returncode}, want {want})"}')
    if not ok or not headers:
        print(p.stdout + p.stderr)


check("the bridge's headers", 0)
CASES = [
    ('fixed-width fields, a pointer and size_t', 0,
     '#include <stddef.h>\n#include <stdint.h>\nstruct s { uint32_t a; void *p; size_t n; uint64_t b : 40; };'),
    ('a long that moves the next field', 1, 'struct s { long a; int b; };'),
    ('a long in the padding at the end', 1, 'struct s { void *p; long a; };'),
    ('a long in an unnamed member', 1, 'struct s { union { long a; void *p; }; };'),
    ('a wchar_t', 1, '#include <stddef.h>\nstruct s { void *p; wchar_t c; };'),
    ('a field for one target', 1, 'struct s { int a;\n#ifdef __arm64ec__\nint b;\n#endif\n};'),
    ('a record for one target', 1, 'struct s { int a; };\n#ifdef __APPLE__\nstruct t { int a; };\n#endif'),
    ('no records', 1, 'typedef int t;'),
]
with tempfile.TemporaryDirectory() as tmp:
    for i, (name, want, text) in enumerate(CASES):
        h = pathlib.Path(tmp) / f'{i}.h'
        h.write_text(text + '\n')
        check(name, want, h)
print(f'[layout-cmp] {fails} failure(s)')
sys.exit(1 if fails else 0)
