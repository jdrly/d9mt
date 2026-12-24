#!/usr/bin/env python3
"""test-layout-cmp.py: the bridge's structs pass scripts/layout_cmp.py, and it fails on each kind of
field that changes between targets, on a record only some targets have, and on a header without any.
The C++ cases do the same for what only a C++ header has."""
import pathlib
import subprocess
import sys
import tempfile

CMP = pathlib.Path(__file__).resolve().parent / 'layout_cmp.py'
fails = 0


def check(name, want, *headers):
    global fails
    p = subprocess.run([sys.executable, '-I', CMP, *headers], capture_output=True, text=True)
    ok = p.returncode == want and 'FATAL' not in p.stderr  # a header that doesn't compile also exits 1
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
# clang 18, which CI has, crashes on the body of a class template, so these specialize one
# instead. Its name holds the argument as written: __SIZE_TYPE__ is another type on Windows and macOS.
CXX_CASES = [
    ('C++: a base class, a template and a namespace', 0,
     '#include <stdint.h>\nnamespace n { struct b { uint32_t a; }; template<class T> struct v;\n'
     'template<> struct v<uint64_t> { uint64_t x; }; }\n'
     'struct s : n::b { n::v<uint64_t> c; enum class e : uint8_t { x } d; };'),
    ('C++: a template of size_t', 0,
     'template<class T> struct v;\ntemplate<> struct v<__SIZE_TYPE__> { __SIZE_TYPE__ x; };\nstruct s { v<__SIZE_TYPE__> a; };'),
    ('C++: a long in a base class', 1, 'struct b { long a; }; struct s : b { int c; };'),
    ('C++: a long in a template', 1,
     'template<class T> struct v;\ntemplate<> struct v<long> { long x; };\nstruct s { v<long> a; int b; };'),
]
with tempfile.TemporaryDirectory() as tmp:
    for i, (name, want, text) in enumerate(CASES + CXX_CASES):
        h = pathlib.Path(tmp) / (f'{i}.h' if i < len(CASES) else f'{i}.hpp')
        h.write_text(text + '\n')
        check(name, want, h)
    h = pathlib.Path(tmp) / 'cxx.h'
    h.write_text(CXX_CASES[-1][2] + '\n')
    check(f'{CXX_CASES[-1][0]}, in a .h with -x c++', 1, '-x', 'c++', h)
print(f'[layout-cmp] {fails} failure(s)')
sys.exit(1 if fails else 0)
