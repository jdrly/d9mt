#!/usr/bin/env python3
"""Cut the front end's CS emitters out of the driver for test/native/cs_profile_test.cpp.

    cs_profile_extract.py <driver dir> <out dir>

Writes <out dir>/device.inc (EmitCs, EmitCsCmd, FlushCsChunk and InjectCs of d3d9/d3d9_device.h, EmitCsChunk
(as DispatchCsChunk) and InjectCsChunk of d3d9/d3d9_device.cpp) and <out dir>/initializer.inc (EmitCs of d3d9/d3d9_initializer.h).
Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys


def fail(msg):
    print(f'cs_profile_extract: {msg}', file=sys.stderr)
    sys.exit(2)


def block(path, anchor, close):
    text = path.read_text()
    if text.count(anchor) != 1:
        fail(f'{path.name}: {anchor!r} found {text.count(anchor)} times')
    start = text.index(anchor)
    end = text.index(close, start) + len(close)
    line = text.count('\n', 0, start) + 1
    return f'#line {line} "{path.resolve()}"\n' + text[start:end]


def main():
    if len(sys.argv) != 3:
        fail('usage: cs_profile_extract.py <driver dir> <out dir>')
    d3d9, out = pathlib.Path(sys.argv[1]) / 'd3d9', pathlib.Path(sys.argv[2])
    header, source = d3d9 / 'd3d9_device.h', d3d9 / 'd3d9_device.cpp'
    body = ''.join(block(header, a, '\n    }\n') for a in (
        '    template<CsFamily Family, bool AllowFlush = true, typename Cmd>\n    void EmitCs(',
        '    template<CsFamily Family, typename M, bool AllowFlush = true, typename Cmd>\n',
        '    void FlushCsChunk(', '    template<CsFamily Family, typename Fn>\n    void InjectCs('))
    body += ''.join(block(source, a, '\n  }\n') for a in (
        '  void D3D9DeviceEx::EmitCsChunk(', '  void D3D9DeviceEx::InjectCsChunk(')).replace(
            'D3D9DeviceEx::EmitCsChunk', 'DispatchCsChunk').replace('D3D9DeviceEx::', '')
    out.mkdir(parents=True, exist_ok=True)
    (out / 'device.inc').write_text(body)
    (out / 'initializer.inc').write_text(block(
        d3d9 / 'd3d9_initializer.h', '    template<CsFamily Family, typename Cmd>\n    void EmitCs(', '\n    }\n'))


if __name__ == '__main__':
    main()
