#!/usr/bin/env python3
"""check-arm64-bridge.py: a d9mtmetal.so is an arm64 bridge that loads in an arm64 Wine.

    check-arm64-bridge.py <d9mtmetal.so> <directory with the engine's ntdll.so and winemac.so> <AIR codegen id>

build-bridge.sh links with -undefined dynamic_lookup, so a misspelled or missing function links and
fails only in the game. Each symbol the bridge looks up at load time must be an export of the
engine's ntdll.so, and winemac.so must export macdrv_functions, which the bridge finds with dlsym.
Reads the files itself, so it needs no Apple tool. codesign checks the signature, not this script.
"""
import os
import re
import struct
import sys

CPU_ARM64, MH_DYLIB = 0x0100000C, 6
LC_SYMTAB, LC_ID_DYLIB, LC_RPATH, LC_BUILD_VERSION = 0x2, 0xD, 0x8000001C, 0x32
LC_LOADS = (0xC, 0x80000018, 0x8000001F, 0x80000023)  # LOAD, LOAD_WEAK, REEXPORT, LOAD_UPWARD
N_STAB, N_PEXT, N_TYPE, N_EXT = 0xE0, 0x10, 0x0E, 0x01
DYNAMIC_LOOKUP = 0xFE  # the library ordinal in n_desc
MACOS_MAX = (27, 0)  # build-bridge.sh's MACOS_MIN for arm64
ENTRIES = {'___wine_unix_call_funcs', '___wine_unix_call_wow64_funcs'}


class Dylib:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.d = d = f.read()
        if d[:4] != struct.pack('<I', 0xFEEDFACF):
            raise ValueError('not a thin 64-bit Mach-O file')
        cpu, _, kind, ncmds = struct.unpack_from('<IIII', d, 4)
        if cpu != CPU_ARM64 or kind != MH_DYLIB:
            raise ValueError(f'CPU type {cpu:#x}, file type {kind}: not an arm64 dylib')
        self.id, self.loads, self.rpaths, self.macos = None, [], [], None
        self.exports, self.lookups = set(), set()
        at = 32
        for _ in range(ncmds):
            cmd, size = struct.unpack_from('<II', d, at)
            if size < 8:
                raise ValueError('a load command without a size')
            if cmd == LC_ID_DYLIB:
                self.id = self.text(at + struct.unpack_from('<I', d, at + 8)[0])
            elif cmd in LC_LOADS:
                self.loads.append(self.text(at + struct.unpack_from('<I', d, at + 8)[0]))
            elif cmd == LC_RPATH:
                self.rpaths.append(self.text(at + struct.unpack_from('<I', d, at + 8)[0]))
            elif cmd == LC_BUILD_VERSION:
                platform, version = struct.unpack_from('<II', d, at + 8)
                self.macos = (version >> 16, version >> 8 & 0xFF) if platform == 1 else None
            elif cmd == LC_SYMTAB:
                self.symbols(*struct.unpack_from('<III', d, at + 8))
            at += size

    def text(self, at):
        return self.d[at:self.d.index(b'\0', at)].decode()

    def symbols(self, table, count, strings):
        for i in range(count):
            name, kind, _, desc, _ = struct.unpack_from('<IBBHQ', self.d, table + 16 * i)
            if kind & N_STAB or not kind & N_EXT:
                continue
            if kind & N_TYPE:
                if not kind & N_PEXT:
                    self.exports.add(self.text(strings + name))
            elif desc >> 8 == DYNAMIC_LOOKUP:
                self.lookups.add(self.text(strings + name))


def load(path):
    try:
        return Dylib(path)
    except (ValueError, struct.error) as e:
        raise ValueError(f'{path}: {e}') from e


def check(path, engine, air_id):
    so = load(path)
    ntdll, winemac = (load(os.path.join(engine, name)) for name in ('ntdll.so', 'winemac.so'))
    ids = re.findall(rb'D9MT-AIR-CODEGEN-ID ([0-9a-f]{64})\0', so.d)
    foreign = [p for p in so.loads if not p.startswith(('/usr/lib/', '/System/Library/'))]
    missing = sorted(so.lookups - ntdll.exports)
    for bad, text in (
            (so.id != '@rpath/d9mtmetal.so', f'install name {so.id}, want @rpath/d9mtmetal.so'),
            (so.macos is None or so.macos > MACOS_MAX, f'built for macOS {so.macos}, want {MACOS_MAX} or older'),
            (foreign, f'loads {", ".join(foreign)}: only macOS has to be there'),
            (so.rpaths, f'has run paths: {", ".join(so.rpaths)}'),
            (not ENTRIES <= so.exports, f'does not export {", ".join(sorted(ENTRIES - so.exports))}'),
            (missing, f"looks up {', '.join(missing)}, not in the engine's ntdll.so"),
            ('_macdrv_functions' not in winemac.exports, "the engine's winemac.so does not export macdrv_functions"),
            (ids != [air_id.encode()], f'carries the AIR codegen ids {ids}, want {air_id}')):
        if bad:
            raise ValueError(f'{path}: {text}')
    print(f'  {os.path.basename(path)}: arm64, macOS {so.macos[0]}.{so.macos[1]}, {len(so.loads)} system libraries, '
          f'from ntdll.so: {", ".join(sorted(so.lookups)) or "nothing"}; AIR codegen {air_id}')


if len(sys.argv) != 4 or not re.fullmatch('[0-9a-f]{64}', sys.argv[3]):
    sys.exit('usage: check-arm64-bridge.py <d9mtmetal.so> <engine library directory> <AIR codegen id>')
try:
    check(*sys.argv[1:])
except (OSError, ValueError) as e:
    sys.exit(f'FATAL: {e}')
