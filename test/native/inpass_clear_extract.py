#!/usr/bin/env python3
"""inpass_clear_extract.py: cut MtlContextImpl's in-pass depth/stencil clear and shader-sampling
helpers out of mtl_context_record.cpp by their method names for test/native/inpass_clear_test.cpp.

    inpass_clear_extract.py <mtl_context_record.cpp> <out dir>

Writes <out dir>/inpass_clear.inc. Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

METHODS = (
    'shaderTextureSlots',
    'drawSamplesImage',
    'closeIfDrawingSamplesDs',
    'clearDepthStencilInPass',
    'rectClearPso',
    'drawRectClear',
    'rejectInpassClear',
    'noteClear',
    'noteSampledClears',
)


def fail(msg):
    print(f'inpass_clear_extract: {msg}', file=sys.stderr)
    sys.exit(2)


def extract_method(src, name):
    anchor = ' MtlContextImpl::' + name + '('
    if src.count(anchor) != 1:
        fail(f'no unique definition of {name} (found {src.count(anchor)})')
    start = src.rindex('\n', 0, src.index(anchor))
    end = src.index('\n  }', start)
    return src[start:end].replace('MtlContextImpl::', '') + '\n  }\n'


def main():
    if len(sys.argv) != 3:
        fail('usage: inpass_clear_extract.py <mtl_context_record.cpp> <out dir>')
    src = pathlib.Path(sys.argv[1]).read_text()
    body = ''.join(extract_method(src, name) for name in METHODS)
    out = pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    (out / 'inpass_clear.inc').write_text(body)


if __name__ == '__main__':
    main()
