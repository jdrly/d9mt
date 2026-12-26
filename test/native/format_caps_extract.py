#!/usr/bin/env python3
"""Cut the format table, CheckDeviceFormat, supportsFormat and the sampler decoding out of the driver
for test/native/format_caps_test.cpp (scripts/run-native-tests.sh), as the driver has them.

    format_caps_extract.py <driver dir> <out dir>

Writes <out dir>/format_types.inc, format_table.inc, check_format.inc, supports_format.inc,
sampler_decode.inc and sampler_key.inc.
Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys


def fail(msg):
    print(f'format_caps_extract: {msg}', file=sys.stderr)
    sys.exit(2)


def cut(path, start, end):
    src = path.read_text(encoding='utf-8')
    if src.count(start) != 1:
        fail(f'{path.name}: anchor {start.strip()!r} found {src.count(start)} times')
    first = src.index(start)
    last = src.find(end, first)
    if last < 0:
        fail(f'{path.name}: no {end.strip()!r} after {start.strip()!r}')
    line = src.count('\n', 0, first) + 1
    return f'#line {line} "{path.resolve()}"\n{src[first:last]}'


def main():
    if len(sys.argv) != 3:
        fail('usage: format_caps_extract.py <driver dir> <out dir>')
    driver, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    header, table = driver / 'd3d9/d3d9_format.h', driver / 'd3d9/d3d9_format.cpp'
    util, device = driver / 'd3d9/d3d9_util.h', driver / 'd3d9/d3d9_device.cpp'
    parts = {
        'format_types.inc': cut(header, '  enum class D3D9Format : uint32_t {', '  inline D3D9Format EnumerateFormat(')
            + cut(header, '  enum D3D9ConversionFormat : uint32_t {', '  D3D9_FORMAT_BLOCK_SIZE GetFormatAlignedBlockSize('),
        'format_table.inc': cut(table, '  D3D9_MTL_FORMAT_MAPPING ConvertFormatUnfixed(D3D9Format Format) {',
                                '  D3D9_FORMAT_BLOCK_SIZE GetFormatAlignedBlockSize(')
            + cut(table, '  D3D9MtlFormatTable::D3D9MtlFormatTable(',
                  '  const MtlFormatInfo* D3D9MtlFormatTable::GetUnsupportedFormatInfo('),
        'check_format.inc': cut(driver / 'd3d9/d3d9_adapter.cpp', '  HRESULT D3D9Adapter::CheckDeviceFormat(',
                                '  HRESULT D3D9Adapter::CheckDeviceMultiSampleType('),
        'supports_format.inc': cut(driver / 'backend/mtl_device_impl.cpp', '  bool MtlDeviceImpl::supportsFormat(', '\n\n}'),
        'sampler_decode.inc': cut(util, '  inline MtlSamplerFilter DecodeFilter(', '  MtlCompareFunction DecodeCompareOp('),
        'sampler_key.inc': cut(device, '      MtlSamplerKey key = { };', '      auto [stage, slot] = '),
    }
    for name, text in parts.items():
        (out / name).write_text(text, encoding='utf-8')


if __name__ == '__main__':
    main()
