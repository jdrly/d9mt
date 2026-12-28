#!/usr/bin/env python3
"""merge-statecache.py: pack recorded state caches into one read-only seed (D9MT_STATE_CACHE_SEED).

    merge-statecache.py -o <seed.d9mtstate> [--max <n>] [--shaders <list>] <cache.d9mtstate>...

The seed is for the swtor app profile (dynamicVertexStride, docs/state-cache.md §2): inputs recorded
before that field, or without it, are converted as d9mt converts a player's file. The same inputs
give the same bytes, in any order: nothing of when, how often or where they were recorded stays.

  --max <n>          keep n pipelines: those in the most inputs, then the most used
  --shaders <list>   keep pipelines whose D3D9 shaders are all in this file (a SHA-1 per line, #
                     comments)

The seed's firstUseMs is each pipeline's rank, by its earliest first use: the order d9mt prewarms
unused seed entries in. A damaged or cut input, or one with another key signature, is an error and
writes nothing. Entries no draw used and entries d9mt would reject are left out and counted.
"""
import argparse
import pathlib
import struct
import sys

HEADER, ENTRY, STATE = 64, 384, 304
STATIC_SIGNATURE, SIGNATURE = 0xfe527ecd960909b5, 0x5c03de80f775bb40   # RenderPsoKey::signature()
CHECKED_HEADER = struct.Struct('<8s4IQI20x')
HEAD = struct.Struct('<4B3I')           # origins, link, flags, lastSession, sessionsUsed, firstUseMs
SHAS, STATE_AT, RESERVED = 16, 56, 360  # in an entry, after its check

# driver/backend/mtl_pso_key.h: the key without its two cookies
ATTR = struct.Struct('<IHBB')           # format, offset, buffer, pad
LAYOUT = struct.Struct('<HBB')          # stride, step function, buffer
COLOR = struct.Struct('<I8B')           # format, blend, write mask, rgb src/dst/op, alpha src/dst/op
LAYOUTS, COUNTS, COLORS, TAIL = 160, 240, 244, 292
SLOTS, FIRST_BUFFER, NULL_STREAM, PER_VERTEX = 20, 3, 19, 1
ATTR_SIZE = {53: 2, 3: 4, 9: 4, 12: 4, 16: 4, 19: 4, 22: 4, 25: 4, 28: 4, 40: 4, 41: 4, 42: 4,
             18: 8, 21: 8, 24: 8, 27: 8, 29: 8, 30: 12, 31: 16}
NOT_BLENDABLE = {0, 13, 23, 53}
COLOR_FORMATS = NOT_BLENDABLE | {10, 20, 25, 30, 32, 40, 42, 43, 55, 60, 62, 65, 70, 71, 72, 80, 81,
                                 90, 92, 94, 105, 110, 112, 115, 125}


class Bad(Exception):
    pass


def fnv1a(data):
    h = 0xcbf29ce484222325
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
    return h


def records(at, layout, state, count):
    return [layout.unpack_from(state, at + i * layout.size) for i in range(count)]


def state_valid(state):
    """backend::psoStateValid()"""
    attrs, layouts, dynamic = struct.unpack_from('<BBH', state, COUNTS)
    colors, samples, topology, a2c, depth, stencil = struct.unpack_from('<4B2I', state, TAIL)
    if attrs > SLOTS or layouts > SLOTS or colors > 4:
        return False
    buffers, seen = set(), 0
    for stride, step, buffer in records(LAYOUTS, LAYOUT, state, layouts):
        if not FIRST_BUFFER <= buffer <= NULL_STREAM or buffer in buffers:
            return False
        buffers.add(buffer)
        bit = 1 << (buffer - FIRST_BUFFER) if buffer < NULL_STREAM else 0
        if dynamic & bit:
            if stride or step != PER_VERTEX:
                return False
            seen |= bit
        elif not stride:
            return False
    if seen != dynamic:
        return False
    if any(f not in ATTR_SIZE or buffer not in buffers
           for f, _, buffer, _ in records(0, ATTR, state, attrs)):
        return False
    for f, blend, mask, *ops in records(COLORS, COLOR, state, colors):
        if f not in COLOR_FORMATS or blend > 1 or mask > 15 or (blend and f in NOT_BLENDABLE):
            return False
        if max(ops[0], ops[1], ops[3], ops[4]) > 18 or max(ops[2], ops[5]) > 4:
            return False
    return samples in (1, 2, 4, 8) and not topology and a2c <= 1 and not depth and not stencil


def make_strides_dynamic(state):
    """backend::psoMakeStridesDynamic(): the converted state, or None."""
    attr_count, layout_count, dynamic = struct.unpack_from('<BBH', state, COUNTS)
    if dynamic or not state_valid(state):
        return None
    sizes = {}
    for f, offset, buffer, pad in records(0, ATTR, state, attr_count):
        end = offset + ATTR_SIZE[f]
        if pad or end > 0xffff:
            return None
        sizes[buffer] = max(sizes.get(buffer, 0), end)
    out = bytearray(state)
    if attr_count < SLOTS:
        for i, (stride, step, buffer) in enumerate(records(LAYOUTS, LAYOUT, state, layout_count)):
            if buffer < NULL_STREAM and step == PER_VERTEX and 0 < sizes.get(buffer, 0) <= stride:
                dynamic |= 1 << (buffer - FIRST_BUFFER)
                LAYOUT.pack_into(out, LAYOUTS + i * LAYOUT.size, 0, step, buffer)
        struct.pack_into('<H', out, COUNTS + 2, dynamic)
    return bytes(out) if state_valid(out) else None


def head_valid(vs, ps, linked):
    """statecache::entryValid()"""
    return vs in (1, 2) and ps <= 2 and linked <= 1 and not (linked and (vs != 1 or ps != 1))


def read_cache(data):
    """{identity: (sessionsUsed, firstUseMs)} of a file's usable entries, and how many it lost."""
    if len(data) < HEADER or data[:8] != b'D9MTSTC\0':
        raise Bad('not a state cache file')
    _, version, header, entry, count, signature, _ = CHECKED_HEADER.unpack_from(data)
    if (version, header, entry) != (1, HEADER, ENTRY):
        raise Bad('format version %d, header of %d bytes, entries of %d bytes' % (version, header, entry))
    if struct.unpack_from('<Q', data, 56)[0] != fnv1a(data[:56]):
        raise Bad('bad header check')
    if signature not in (SIGNATURE, STATIC_SIGNATURE):
        raise Bad('key signature %016x' % signature)
    if len(data) != HEADER + count * ENTRY:
        raise Bad('%d bytes, not %d entries' % (len(data), count))

    found, lost = {}, 0
    for i in range(count):
        at = HEADER + i * ENTRY
        e = data[at + 8:at + ENTRY]
        if struct.unpack_from('<Q', data, at)[0] != fnv1a(e):
            raise Bad('entry %d: bad check' % i)
        vs, ps, linked, flags, _, used, first = HEAD.unpack_from(e)
        state = e[STATE_AT:RESERVED]
        if signature == STATIC_SIGNATURE:
            state = None if flags or any(e[RESERVED:]) else make_strides_dynamic(state)
        elif not state_valid(state):
            state = None
        if state is None or not used or not head_valid(vs, ps, linked):
            lost += 1
            continue
        state = bytearray(state)
        for a in range(SLOTS):
            state[a * ATTR.size + 7] = 0   # padding
        identity = bytes((vs, ps, linked)) + e[SHAS:STATE_AT] + bytes(state)
        old = found.get(identity, (0, first))
        found[identity] = max(old[0], used), min(old[1], first)
    return found, lost


def shaders(identity):
    """The SHA-1s of an entry's D3D9 shaders."""
    return {identity[at:at + 20].hex() for origin, at in ((identity[0], 3), (identity[1], 23)) if origin == 1}


def pack(caches, limit=None, allowed=None):
    """The seed's bytes and entry count."""
    merged = {}
    for cache in caches:
        for identity, (used, first) in cache.items():
            files, most, earliest = merged.get(identity, (0, 0, first))
            merged[identity] = files + 1, max(most, used), min(earliest, first)
    if allowed is not None:
        merged = {i: v for i, v in merged.items() if shaders(i) <= allowed}
    keep = sorted(merged, key=lambda i: (-merged[i][0], -merged[i][1], merged[i][2], i))[:limit]
    keep.sort(key=lambda i: (merged[i][2], i))

    head = CHECKED_HEADER.pack(b'D9MTSTC\0', 1, HEADER, ENTRY, len(keep), SIGNATURE, 1)
    out = bytearray(head + struct.pack('<Q', fnv1a(head)))
    for rank, i in enumerate(keep):
        e = HEAD.pack(i[0], i[1], i[2], 0, 1, 1, rank) + i[3:] + bytes(16)
        out += struct.pack('<Q', fnv1a(e)) + e
    return bytes(out), len(keep)


def read_shaders(path):
    out = set()
    for line in path.read_text(encoding='utf-8').splitlines():
        sha = line.split('#', 1)[0].strip().lower()
        if sha:
            if len(sha) != 40 or set(sha) - set('0123456789abcdef'):
                raise Bad('not a SHA-1: %r' % sha)
            out.add(sha)
    return out


def positive(text):
    n = int(text)
    if n < 1:
        raise ValueError(text)
    return n


def main():
    p = argparse.ArgumentParser(description='Pack recorded state caches into one seed for D9MT_STATE_CACHE_SEED.')
    p.add_argument('-o', '--output', required=True, type=pathlib.Path)
    p.add_argument('--max', type=positive, help='pipelines to keep')
    p.add_argument('--shaders', type=pathlib.Path, help='file of allowed shader SHA-1s')
    p.add_argument('inputs', nargs='+', type=pathlib.Path)
    a = p.parse_args()

    caches, path = [], a.shaders
    try:
        allowed = read_shaders(path) if path else None
        for path in a.inputs:
            found, lost = read_cache(path.read_bytes())
            print('%s: %d pipelines, %d entries left out' % (path, len(found), lost))
            caches.append(found)
        seed, count = pack(caches, a.max, allowed)
        path = a.output
        path.write_bytes(seed)
    except (Bad, OSError, UnicodeDecodeError) as e:
        sys.exit('merge-statecache: %s: %s' % (path, e))
    print('%s: %d pipelines, %d bytes' % (a.output, count, len(seed)))


if __name__ == '__main__':
    main()
