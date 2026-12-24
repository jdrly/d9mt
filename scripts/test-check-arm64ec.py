#!/usr/bin/env python3
"""test-check-arm64ec.py: scripts/check-arm64ec.py passes an ARM64EC DLL with its bridge and fails on
each fault it looks for, in the DLL and in the bridge. The DLLs are small images made here: headers,
one section, a load config, an import and an export table."""
import pathlib
import struct
import subprocess
import sys
import tempfile

CHECK = pathlib.Path(__file__).resolve().parent / 'check-arm64ec.py'
BASE = 0x1000  # the section's address
fails = 0


def dll(chpe=True, imports=None, exports=(), builtin=True):
    """An x86_64 PE32+ image. imports: {dll: names}. chpe: does the load config have CHPE metadata?
    builtin: does it carry Wine's marker?"""
    body = bytearray(0x140)  # the load config
    struct.pack_into('<I', body, 0, 0x140)
    struct.pack_into('<Q', body, 0xC8, 0x180001000 if chpe else 0)

    def add(data):
        body.extend(b'\0' * (-len(body) % 8))
        body.extend(data)
        return BASE + len(body) - len(data)

    descriptors = b''
    for name, names in (imports or {}).items():
        thunks = add(struct.pack(f'<{len(names) + 1}Q', *[add(b'\0\0' + n.encode() + b'\0') for n in names], 0))
        descriptors += struct.pack('<5I', thunks, 0, 0, add(name.encode() + b'\0'), thunks)
    import_rva = add(descriptors + bytes(20)) if descriptors else 0
    names = add(struct.pack(f'<{len(exports)}I', *[add(n.encode() + b'\0') for n in exports])) if exports else 0
    export_rva = add(struct.pack('<10I', 0, 0, 0, 0, 1, len(exports), len(exports), 0, names, 0)) if exports else 0

    directories = [(0, 0)] * 16
    directories[0], directories[1], directories[10] = (export_rva, 40), (import_rva, 40), (BASE, 0x140)
    optional = bytearray(112)
    struct.pack_into('<H', optional, 0, 0x20B)
    struct.pack_into('<I', optional, 108, 16)
    optional += b''.join(struct.pack('<II', *d) for d in directories)
    header = b'MZ'.ljust(0x3C, b'\0') + struct.pack('<I', 0x60)
    header += (b'Wine builtin DLL' if builtin else b'').ljust(0x20, b'\0') + b'PE\0\0'
    header += struct.pack('<HHIIIHH', 0x8664, 1, 0, 0, 0, len(optional), 0x2022) + optional
    header += struct.pack('<8sIIIIIIHHI', b'.rdata', len(body), BASE, len(body), 0x400, 0, 0, 0, 0, 0)
    return header.ljust(0x400, b'\0') + bytes(body)


def check(name, want, *images):
    """want: a part of the error, None if the images are fine."""
    global fails
    with tempfile.TemporaryDirectory() as tmp:
        paths = [pathlib.Path(tmp) / n for n in ('d3d9.dll', 'd9mtmetal.dll')][:len(images)]
        for path, image in zip(paths, images):
            path.write_bytes(image)
        p = subprocess.run([sys.executable, '-I', CHECK, *paths], capture_output=True, text=True)
    ok = p.returncode == 0 if want is None else p.returncode == 1 and want in p.stderr
    fails += not ok
    print(f'  {name}: {"ok" if ok else f"FAIL (exit {p.returncode}, want {want!r})"}')
    if not ok:
        print(p.stdout + p.stderr)


USES = {'d9mtmetal.dll': ['a', 'b'], 'KERNEL32.dll': ['Sleep']}
DRIVER, BRIDGE = dll(imports=USES), dll(imports={'ntdll.dll': ['x']}, exports=['a', 'b', 'c'])
check('a DLL alone', None, DRIVER)
check('a DLL and its bridge', None, DRIVER, BRIDGE)
check('a DLL without CHPE metadata', 'd3d9.dll: no CHPE metadata', dll(chpe=False, imports=USES), BRIDGE)
check('a bridge without CHPE metadata', 'd9mtmetal.dll: no CHPE metadata', DRIVER,
      dll(chpe=False, exports=['a', 'b', 'c']))
check('a DLL that imports winemetal.dll', 'd3d9.dll: imports winemetal.dll', dll(imports={'winemetal.dll': ['a']}))
check('a bridge that imports winemetal.dll', 'd9mtmetal.dll: imports winemetal.dll', DRIVER,
      dll(imports={'winemetal.dll': ['a']}, exports=['a', 'b']))
check('a DLL that imports nothing from the bridge', 'd3d9.dll: imports nothing', BRIDGE, BRIDGE)
check('a bridge without an export the DLL needs', 'd9mtmetal.dll does not export b', DRIVER, dll(exports=['a']))
check('a bridge without the builtin marker', 'd9mtmetal.dll: no Wine builtin marker', DRIVER,
      dll(exports=['a', 'b'], builtin=False))
check('a bridge that is no PE image', 'd9mtmetal.dll: not a PE image', DRIVER, b'MZ'.ljust(0x100, b'\0'))
print(f'[check-arm64ec] {fails} failure(s)')
sys.exit(1 if fails else 0)
