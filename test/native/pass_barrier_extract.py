#!/usr/bin/env python3
"""pass_barrier_extract.py: cut MtlContextImpl::emitProducerBarrier out of mtl_context_transfer.cpp
by its source anchors, for test/native/pass_barrier_test.cpp (scripts/test-pass-barrier.sh).

    pass_barrier_extract.py <mtl_context_transfer.cpp> <out dir>

Writes <out dir>/emit_producer_barrier.inc: the method's definition as the driver has it.
Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

START = '  void MtlContextImpl::emitProducerBarrier('
END = '  void MtlContextImpl::emitGraphicsBarrier('


def fail(msg):
    print(f'pass_barrier_extract: {msg}', file=sys.stderr)
    sys.exit(2)


def main():
    if len(sys.argv) != 3:
        fail('usage: pass_barrier_extract.py <mtl_context_transfer.cpp> <out dir>')
    src = pathlib.Path(sys.argv[1]).read_text()
    for anchor in (START, END):
        if src.count(anchor) != 1:
            fail(f'anchor {anchor.strip()!r} found {src.count(anchor)} times')
    start = src.index(START)
    end = src.index(END, start)
    body = src[start:end]
    out = pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    (out / 'emit_producer_barrier.inc').write_text(body)


if __name__ == '__main__':
    main()
