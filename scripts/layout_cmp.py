#!/usr/bin/env python3
"""layout_cmp.py: the structs that cross the bridge have one memory layout on every 64-bit target.

    layout_cmp.py [-x c|c++] [<header>...]     default: every header of the bridge's ABI

The PE side is built for x86_64 or ARM64EC Windows (long is 32 bits), the unix side for x86_64 or
arm64 macOS (long is 64 bits), and a unix call passes a pointer to a struct as it is. clang dumps
the layout of every struct and union for each target; size, alignment and each field's offset, name
and type must match. -x says how to read the headers; without it a .hh, .hpp or .hxx is C++ and any
other header is C. CLANG names the compiler (default: clang). No target headers are needed,
so a header that includes the C++ standard library can't be checked as C++. clang 18 crashes on the
body of a class template, which fails the check; clang 23 doesn't.
"""
import os
import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
HEADERS = ['bridge/winemetal_thunks.h', 'bridge/airconv_thunks.h', 'bridge/d9mtair_thunks.h', 'airlib/d9mtair.h']
# target: is its long 64 bits wide?
TARGETS = {
    'x86_64-w64-windows-gnu': False,
    'arm64ec-w64-windows-gnu': False,
    'x86_64-apple-macosx26.0': True,
    'arm64-apple-macosx27.0': True,
}
CXX_SUFFIXES = {'.hh', '.hpp', '.hxx'}


def layouts(target, header, lang):
    """{record: its dump, with each long spelled as the type of its width}"""
    p = subprocess.run(
        [os.environ.get('CLANG', 'clang'), f'--target={target}', f'-x{lang}', '-ffreestanding', '-fsyntax-only',
         f'-I{ROOT}/bridge', f'-I{ROOT}/airlib', '-Xclang', '-fdump-record-layouts-complete',
         '-Xclang', '-fdump-record-layouts-canonical', str(header)], capture_output=True, text=True)
    if p.returncode:
        sys.exit(f'FATAL: clang can\'t compile {header} for {target}:\n{p.stderr}')
    res = {}
    for block in p.stdout.split('*** Dumping AST Record Layout')[1:]:
        block = block.strip('\n')
        if TARGETS[target]:  # before the name is read: a template's has its arguments
            block = re.sub(r'\blong( long)?\b', 'long long', block)
        name = re.match(r'\s*0 \| (.*)', block)[1]
        if re.search('__va_list|__NSConstantString|__stddef_max_align_t', name):  # clang's own
            continue
        # an unnamed record's name holds its header's path and line, which are the same everywhere
        res[name] = block
    return res


def compare(header, lang):
    """The records of the header that differ between targets, and how many it has."""
    dumps = {t: layouts(t, header, lang) for t in TARGETS}
    ref, *others = TARGETS
    names = set().union(*dumps.values())
    bad = 0
    for name in sorted(names):
        for t in others:
            a, b = dumps[ref].get(name), dumps[t].get(name)
            if a != b:
                bad += 1
                print(f'{header}: {name} differs\n--- {ref}\n{a}\n--- {t}\n{b}')
    return bad, len(names)


def main(argv):
    lang = None
    if argv[:1] == ['-x']:
        lang = argv[1] if len(argv) > 1 else None
        if lang not in ('c', 'c++'):
            sys.exit('usage: layout_cmp.py [-x c|c++] [<header>...]')
        argv = argv[2:]
    failed = 0
    for h in argv or [ROOT / h for h in HEADERS]:
        bad, n = compare(h, lang or ('c++' if pathlib.Path(h).suffix in CXX_SUFFIXES else 'c'))
        if n == 0:
            print(f'{h}: no records found')
        print(f'{h}: {n} records, {bad} difference(s) across {len(TARGETS)} targets')
        failed += bad + (n == 0)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
