#!/usr/bin/env python3
"""test-check-arm64-bridge.py: scripts/check-arm64-bridge.py passes an arm64 bridge and fails on each
fault it looks for. The libraries are made here: a header, load commands and a symbol table."""
import pathlib
import struct
import subprocess
import sys
import tempfile

CHECK = pathlib.Path(__file__).resolve().parent / 'check-arm64-bridge.py'
ID = 'ab' * 32
SYSTEM = ('/usr/lib/libSystem.B.dylib', '/System/Library/Frameworks/Metal.framework/Versions/A/Metal')
ENTRIES = ('___wine_unix_call_funcs', '___wine_unix_call_wow64_funcs')
fails = 0


def dylib(name='@rpath/d9mtmetal.so', cpu=0x0100000C, subtype=0, flags=0x80, macos=27 << 16, loads=SYSTEM, rpath=None, exports=ENTRIES,
          hidden=(), lookups=('_NtSetEvent',), bound=1, air_id=ID):
    def path_command(cmd, header, path):
        text = path.encode() + b'\0'
        text += bytes(-len(text) % 8)
        return struct.pack('<III', cmd, header + len(text), header) + bytes(header - 12) + text

    commands = [path_command(0xD, 24, name), struct.pack('<6I', 0x32, 24, 1, macos, macos, 0)]
    commands += [path_command(0x80000018 if i else 0xC, 24, p) for i, p in enumerate(loads)]
    if rpath:
        commands.append(path_command(0x8000001C, 16, rpath))
    symbols = [(s, 0x0F, 0) for s in exports] + [(s, 0x1F, 0) for s in hidden]
    symbols += [(s, 0x01, 0xFE00) for s in lookups] + [('_malloc', 0x01, bound << 8)]
    table = 32 + sum(map(len, commands)) + 24
    strings, entries = b'\0', b''
    for symbol, kind, desc in symbols:
        entries += struct.pack('<IBBHQ', len(strings), kind, 0, desc, 0)
        strings += symbol.encode() + b'\0'
    commands.append(struct.pack('<6I', 0x2, 24, table, len(symbols), table + len(entries), len(strings)))
    header = struct.pack('<8I', 0xFEEDFACF, cpu, subtype, 6, len(commands), sum(map(len, commands)), flags, 0)
    marker = f'D9MT-AIR-CODEGEN-ID {air_id}\0'.encode() if air_id else b''
    return header + b''.join(commands) + entries + strings + marker


NTDLL = dylib('@rpath/ntdll.so', exports=['_NtSetEvent'], hidden=['_hidden'], air_id=None)
WINEMAC = dylib('@rpath/winemac.so', exports=['_macdrv_functions'], air_id=None)


def check(name, want, so, winemac=WINEMAC):
    """want: a part of the error, None if the library is fine."""
    global fails
    with tempfile.TemporaryDirectory() as tmp:
        for file, image in (('d9mtmetal.so', so), ('ntdll.so', NTDLL), ('winemac.so', winemac)):
            pathlib.Path(tmp, file).write_bytes(image)
        p = subprocess.run([sys.executable, '-I', CHECK, f'{tmp}/d9mtmetal.so', tmp, ID], capture_output=True, text=True)
    ok = p.returncode == 0 if want is None else p.returncode == 1 and want in p.stderr
    fails += not ok
    print(f'  {name}: {"ok" if ok else f"FAIL (exit {p.returncode}, want {want!r})"}')
    if not ok:
        print(p.stdout + p.stderr)


check('a good bridge', None, dylib())
check('an x86_64 library', 'not an arm64 dylib', dylib(cpu=0x01000007))
check('an arm64e library', 'subtype 0x80000002', dylib(subtype=0x80000002))
check('a flat namespace', 'a flat namespace', dylib(flags=0))
check('a symbol of a library it does not load', 'binds _malloc to no library', dylib(bound=3))
check('a symbol of the main program', 'binds _malloc to no library', dylib(bound=0xFF))
check('a universal file', 'not a thin 64-bit Mach-O', b'\xca\xfe\xba\xbe' + dylib())
check("the x86_64 bridge's name", 'install name @rpath/winemetal.so', dylib('@rpath/winemetal.so'))
check('a too new deployment target', 'built for macOS (27, 0, 1)', dylib(macos=27 << 16 | 1))
check("a library of the runner's", 'loads /opt/homebrew/lib/libzstd.1.dylib',
      dylib(loads=(*SYSTEM, '/opt/homebrew/lib/libzstd.1.dylib')))
check('a run path', 'has run paths: /Users/runner', dylib(rpath='/Users/runner/lib'))
check('no call table', 'does not export ___wine_unix_call_wow64_funcs', dylib(exports=ENTRIES[:1]))
check('a hidden call table', 'does not export ___wine_unix_call_wow64_funcs',
      dylib(exports=ENTRIES[:1], hidden=ENTRIES[1:]))
check('a function ntdll.so lacks', 'looks up _NtNope,', dylib(lookups=('_NtSetEvent', '_NtNope')))
check('a function ntdll.so hides', 'looks up _hidden,', dylib(lookups=('_hidden',)))
check('a winemac.so without the hook', 'does not export macdrv_functions', dylib(), dylib(exports=()))
check("another build's AIR codegen id", 'carries the AIR codegen ids', dylib(air_id='cd' * 32))
check('no AIR codegen id', 'carries the AIR codegen ids []', dylib(air_id=None))
print(f'[check-arm64-bridge] {fails} failure(s)')
sys.exit(1 if fails else 0)
