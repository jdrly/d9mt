#!/usr/bin/env python3
"""check-arm64ec.py: a DLL is an ARM64EC image that uses the d9mtmetal bridge.

    check-arm64ec.py <dll> [<bridge dll>]

ARM64EC images carry x86_64's machine number; the load config's CHPE metadata pointer is what tells
them apart. A DLL that imports the bridge must import d9mtmetal.dll, never winemetal.dll (the x86
builds' bridge). <bridge dll> must pass the same checks, export each name <dll> imports from it and
carry Wine's builtin marker (make-builtin.py), without which Wine doesn't load d9mtmetal.so for it.
"""
import os
import struct
import sys

CHPE_METADATA = 0xC8  # IMAGE_LOAD_CONFIG_DIRECTORY64.CHPEMetadataPointer


class Pe:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.d = f.read()
        pe = self.u32(0x3C)
        if self.d[:2] != b'MZ' or self.d[pe:pe + 4] != b'PE\0\0':
            raise ValueError('not a PE image')
        self.machine, nsect = struct.unpack_from('<HH', self.d, pe + 4)
        self.opt = pe + 24
        if self.machine != 0x8664 or struct.unpack_from('<H', self.d, self.opt)[0] != 0x20B:
            raise ValueError(f'machine {self.machine:#x} is not x86_64 (ARM64EC images say x86_64)')
        table = self.opt + struct.unpack_from('<H', self.d, pe + 20)[0]
        self.sections = [struct.unpack_from('<IIII', self.d, table + 40 * i + 8) for i in range(nsect)]

    def u32(self, off):
        return struct.unpack_from('<I', self.d, off)[0]

    def u64(self, off):
        return struct.unpack_from('<Q', self.d, off)[0]

    def off(self, rva):
        for vsize, va, rawsize, raw in self.sections:
            if va <= rva < va + min(vsize, rawsize):
                return raw + rva - va
        raise ValueError(f'RVA {rva:#x} is in no section')

    def name(self, rva):
        start = self.off(rva)
        return self.d[start:self.d.index(b'\0', start)].decode('ascii')

    def directory(self, index):
        """File offset of a data directory, None if the image has none."""
        if index >= self.u32(self.opt + 108):
            return None
        rva = self.u32(self.opt + 112 + 8 * index)
        return self.off(rva) if rva else None

    def is_builtin(self):
        return self.d[0x40:0x51] == b'Wine builtin DLL\0'

    def has_chpe(self):
        cfg = self.directory(10)
        return cfg is not None and self.u32(cfg) >= CHPE_METADATA + 8 and self.u64(cfg + CHPE_METADATA) != 0

    def exports(self):
        exp = self.directory(0)
        if exp is None:
            return set()
        names = self.off(self.u32(exp + 32)) if self.u32(exp + 24) else 0
        return {self.name(self.u32(names + 4 * i)) for i in range(self.u32(exp + 24))}

    def imports(self):
        """{dll name in lower case: names imported from it}"""
        res, desc = {}, self.directory(1)
        while desc is not None and self.u32(desc + 12):
            names = res.setdefault(self.name(self.u32(desc + 12)).lower(), set())
            thunk = self.off(self.u32(desc) or self.u32(desc + 16))
            while self.u64(thunk):
                if not self.u64(thunk) >> 63:  # else by ordinal
                    names.add(self.name(self.u32(thunk) + 2))
                thunk += 8
            desc += 20
        return res


def load(path):
    """The exports of an ARM64EC image, what it imports from d9mtmetal.dll, and if it's a Wine builtin."""
    try:
        pe = Pe(path)
        if not pe.has_chpe():
            raise ValueError('no CHPE metadata: an x86_64 image, not ARM64EC')
        imports = pe.imports()
        if 'winemetal.dll' in imports:
            raise ValueError("imports winemetal.dll, the x86 builds' bridge")
        return pe.exports(), imports.get('d9mtmetal.dll', set()), pe.is_builtin()
    except (ValueError, struct.error) as e:
        raise ValueError(f'{path}: {e}') from e


def check(path, bridge):
    exports, used, _ = load(path)
    if bridge:
        bridge_exports, _, builtin = load(bridge)
        if not builtin:
            raise ValueError(f"{bridge}: no Wine builtin marker")
        if not used:
            raise ValueError(f'{path}: imports nothing from d9mtmetal.dll')
        missing = sorted(used - bridge_exports)
        if missing:
            raise ValueError(f'{bridge} does not export {", ".join(missing)}')
    print(f'  {os.path.basename(path)}: ARM64EC, {len(exports)} exports, '
          f'{len(used)} imports from d9mtmetal.dll')


if len(sys.argv) not in (2, 3):
    sys.exit('usage: check-arm64ec.py <dll> [<bridge dll>]')
try:
    check(sys.argv[1], sys.argv[2] if len(sys.argv) == 3 else None)
except (OSError, ValueError) as e:
    sys.exit(f'FATAL: {e}')
