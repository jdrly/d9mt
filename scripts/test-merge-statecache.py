#!/usr/bin/env python3
"""Tests of merge-statecache.py on synthetic entries. With a C++ compiler, also compares it with
the driver's own parser and conversion (driver/mtl/mtl_state_cache_core.cpp)."""
import importlib.util
import os
import pathlib
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

SCRIPT = pathlib.Path(__file__).with_name('merge-statecache.py')
spec = importlib.util.spec_from_file_location('merge', SCRIPT)
merge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(merge)

FLOAT3, FLOAT4 = 30, 31
CORE_MAIN = r'''
#include <cstdio>
#include <iterator>
#include <fstream>
#include "backend/mtl_pso_key.h"
#include "mtl/mtl_state_cache_core.h"
using namespace dxvk;
int main(int, char** argv) {
  std::ifstream f(argv[1], std::ios::binary);
  const std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), { });
  const uint64_t fixed = std::strtoull(argv[2], nullptr, 16), dynamic = std::strtoull(argv[3], nullptr, 16);
  statecache::StrideMigration m;
  m.from = fixed;
  std::vector<statecache::Entry> entries;
  statecache::parse(data.data(), data.size(), dynamic, entries, &m);
  statecache::Database db;
  for (const auto& e : entries) {
    if (e.sessionsUsed && backend::psoStateValid(e.key))
      db.merge(e);
  }
  for (const auto& e : db.entries()) {
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&e);
    for (size_t i = 0; i < sizeof(e) - sizeof(e.reserved); i++) {
      if (i < 3 || i >= 16)
        std::printf("%02x", p[i]);
    }
    std::printf(" %u %u\n", e.sessionsUsed, e.firstUseMs);
  }
}
'''


def state(attrs=((FLOAT3, 0, 3), (FLOAT4, 12, 3)), layouts=((28, 1, 3),), dynamic=0, color=80, samples=1, pad=0):
    s = bytearray(merge.STATE)
    for i, a in enumerate(attrs):
        merge.ATTR.pack_into(s, 8 * i, *a, pad)
    for i, l in enumerate(layouts):
        merge.LAYOUT.pack_into(s, merge.LAYOUTS + 4 * i, *l)
    struct.pack_into('<BBH', s, merge.COUNTS, len(attrs), len(layouts), dynamic)
    for i in range(4):
        merge.COLOR.pack_into(s, merge.COLORS + 12 * i, 0 if i else color, 0, 15, 1, 0, 0, 1, 0, 0)
    struct.pack_into('<4B', s, merge.TAIL, 1, samples, 0, 0)
    return bytes(s)


def entry(shader=1, key=None, used=3, first=500, session=9, flags=0, reserved=0, head=(1, 1, 1)):
    shas = struct.pack('<I16xI16x', shader, shader + 1000)
    return (merge.HEAD.pack(*head, flags, session, used, first) + shas + (key or state())
            + bytes([reserved]) + bytes(15))


def cache(entries, signature=merge.STATIC_SIGNATURE, session=9):
    head = merge.CHECKED_HEADER.pack(b'D9MTSTC\0', 1, 64, 384, len(entries), signature, session)
    out = head + struct.pack('<Q', merge.fnv1a(head))
    return out + b''.join(struct.pack('<Q', merge.fnv1a(e)) + e for e in entries)


def sha(shader):
    return struct.pack('<I16x', shader).hex()


class Merge(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        self.root = pathlib.Path(self.dir.name)
        self.out = self.root / 'seed.d9mtstate'

    def run_tool(self, *files, args=()):
        paths = []
        for i, data in enumerate(files):
            paths.append(self.root / ('in%d.d9mtstate' % i))
            paths[-1].write_bytes(data)
        self.out.unlink(missing_ok=True)
        return subprocess.run([sys.executable, '-I', str(SCRIPT), '-o', str(self.out), *args, *map(str, paths)],
                              text=True, capture_output=True)

    def seed(self, *files, args=()):
        r = self.run_tool(*files, args=args)
        self.assertEqual(r.returncode, 0, r.stderr)
        return self.out.read_bytes()

    def rows(self, seed):
        return [seed[i + 8:i + merge.ENTRY] for i in range(merge.HEADER, len(seed), merge.ENTRY)]

    def order(self, seed):
        return [struct.unpack_from('<I', e, merge.SHAS)[0] for e in self.rows(seed)]

    def test_deterministic(self):
        a = cache([entry(1, first=300), entry(2, first=100), entry(3, first=200)])
        b = cache([entry(3, first=50, session=70, used=9), entry(4, first=400)], session=70)
        seed = self.seed(a, b)
        self.assertEqual(seed, self.seed(b, a))
        self.assertEqual(self.order(seed), [3, 2, 1, 4])
        for rank, e in enumerate(self.rows(seed)):
            self.assertEqual(merge.HEAD.unpack_from(e), (1, 1, 1, 0, 1, 1, rank))
            self.assertFalse(any(e[merge.RESERVED:]))
        self.assertEqual(seed, self.seed(seed))   # a seed packs to itself

    def test_padding(self):
        dirty = entry(1, state(layouts=((0, 1, 3),), dynamic=1, pad=7), flags=5, reserved=9)
        clean = entry(1, state(layouts=((0, 1, 3),), dynamic=1))
        self.assertEqual(self.seed(cache([dirty], merge.SIGNATURE)), self.seed(cache([clean], merge.SIGNATURE)))

    def test_converts(self):
        def key(stride, step=1):
            return state(layouts=((stride, step, 3),))
        seed = self.seed(cache([entry(1, key(s)) for s in (28, 32, 64)]),
                         cache([entry(1, state(layouts=((0, 1, 3),), dynamic=1))], merge.SIGNATURE))
        self.assertEqual([e[merge.STATE_AT:merge.RESERVED] for e in self.rows(seed)],
                         [state(layouts=((0, 1, 3),), dynamic=1)])
        # A stride below the vertex size, constant and instance data stay as they are.
        for k in (key(27), key(28, 0), key(28, 2)):
            self.assertEqual(self.rows(self.seed(cache([entry(1, k)])))[0][merge.STATE_AT:merge.RESERVED], k)

    def test_cap_and_shaders(self):
        a = cache([entry(1, first=1), entry(2, first=900), entry(3, first=5, used=8), entry(4, first=2)])
        b = cache([entry(2, first=800)])
        self.assertEqual(self.order(self.seed(a, b, args=('--max', '2'))), [3, 2])
        allowed = self.root / 'shaders.txt'
        allowed.write_text('# kept\n%s\n%s # the pixel shader\n%s\n' % (sha(4), sha(1004).upper(), sha(1)))
        self.assertEqual(self.order(self.seed(a, args=('--shaders', str(allowed)))), [4])
        allowed.write_text('nonsense\n')
        self.assertNotEqual(self.run_tool(a, args=('--shaders', str(allowed))).returncode, 0)
        self.assertNotEqual(self.run_tool(a, args=('--max', '0')).returncode, 0)

    def test_left_out(self):
        bad = [entry(1, used=0), entry(2, state(samples=3)), entry(3, flags=1), entry(4, reserved=1),
               entry(5, head=(2, 1, 1)), entry(6, state(pad=1)), entry(7, state(((FLOAT4, 0xfff8, 3),)))]
        r = self.run_tool(cache(bad + [entry(8)]))
        self.assertIn('1 pipelines, 7 entries left out', r.stdout)
        self.assertEqual(self.order(self.out.read_bytes()), [8])

    def test_rejected(self):
        good = cache([entry(1), entry(2)])

        def damaged(at):
            data = bytearray(good)
            data[at] ^= 1
            return bytes(data)
        cases = {
            'bad header check': damaged(20), 'entry 1: bad check': damaged(64 + 384 + 200),
            'format version': damaged(8), 'not a state cache file': damaged(0),
            'key signature': cache([entry(1)], merge.SIGNATURE ^ 1), 'not 2 entries': good[:-1],
        }
        for message, data in cases.items():
            with self.subTest(message):
                r = self.run_tool(good, data)
                self.assertEqual(r.returncode, 1)
                self.assertIn(message, r.stderr)
                self.assertFalse(self.out.exists())

    def test_header_size_named(self):
        data = bytearray(cache([entry(1)]))
        struct.pack_into('<I', data, 12, 72)
        self.assertIn('header of 72 bytes', self.run_tool(bytes(data)).stderr)

    def test_unwritable_output(self):
        self.out = self.root / 'missing' / 'seed.d9mtstate'
        r = self.run_tool(cache([entry(1)]))
        self.assertEqual(r.returncode, 1)
        self.assertIn('merge-statecache: %s: ' % self.out, r.stderr)
        self.assertNotIn('Traceback', r.stderr)

    def random_state(self, rng):
        buffers = rng.sample([3, 4, 18, 19], rng.randint(1, 3))
        count = 20 if rng.random() < 0.05 else rng.randint(1, 5)
        attrs = [(rng.choice(list(merge.ATTR_SIZE)), 4 * rng.randrange(5), rng.choice(buffers)) for _ in range(count)]
        s = bytearray(state(attrs, [(rng.choice((1, 4, 12, 16, 20, 24, 32, 40)), rng.choice((1, 1, 1, 0, 2)), b)
                                    for b in buffers]))
        if rng.random() < 0.4:   # mostly something the driver rejects
            s[rng.choice((rng.randrange(len(s)), rng.randrange(merge.LAYOUTS, merge.LAYOUTS + 12),
                          rng.randrange(merge.COUNTS, len(s))))] = rng.randrange(256)
        return bytes(s)

    def test_like_the_driver(self):
        cxx = os.environ.get('CXX') or shutil.which('clang++') or shutil.which('g++')
        if not cxx:
            self.skipTest('no C++ compiler')
        driver = SCRIPT.parent.parent / 'driver'
        main, tool = self.root / 'main.cpp', self.root / 'core'
        main.write_text(CORE_MAIN)
        subprocess.run([cxx, '-std=c++17', '-O1', '-I', str(driver), str(main),
                        str(driver / 'mtl/mtl_state_cache_core.cpp'), '-o', str(tool)], check=True)

        rng = random.Random(5)
        rows = [entry(rng.randrange(3), self.random_state(rng), used=rng.randrange(4), first=rng.randrange(1000),
                      head=rng.choice(((1, 1, 1), (1, 1, 0), (2, 2, 0), (1, 0, 0), (2, 1, 1))))
                for _ in range(3000)]
        rows += [entry(1, key, used=2, first=i) for i, key in
                 enumerate(state(((FLOAT3, 0, 3),), ((stride, 1, 3),)) for stride in range(1, 40))]
        converted = [entry(7, merge.make_strides_dynamic(e[merge.STATE_AT:merge.RESERVED])) for e in rows
                     if merge.make_strides_dynamic(e[merge.STATE_AT:merge.RESERVED])]
        for name, data in (('static', cache(rows)), ('dynamic', cache(rows + converted, merge.SIGNATURE))):
            with self.subTest(name):
                path = self.root / 'in.d9mtstate'
                path.write_bytes(data)
                r = subprocess.run([str(tool), str(path), '%x' % merge.STATIC_SIGNATURE, '%x' % merge.SIGNATURE],
                                   text=True, capture_output=True, check=True)
                want = {}
                for line in r.stdout.splitlines():
                    identity, used, first = line.split()
                    identity = bytearray.fromhex(identity)
                    identity[43 + 7:43 + merge.LAYOUTS:8] = bytes(merge.SLOTS)   # padding, which d9mt keeps
                    old = want.get(bytes(identity), (0, int(first)))
                    want[bytes(identity)] = max(old[0], int(used)), min(old[1], int(first))
                found, lost = merge.read_cache(data)
                self.assertGreater(len(want), 500)
                self.assertGreater(lost, 500)
                self.assertEqual(found, want)


if __name__ == '__main__':
    unittest.main()
