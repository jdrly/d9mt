#!/usr/bin/env python3
"""arg_table_recycle_extract.py: cut the driver's own argument table pairs, their shadow and what a draw
binds through them out of MtlContextImpl, for test/native/arg_table_recycle_test.cpp.

    arg_table_recycle_extract.py <driver/backend> <out dir>

Writes <out dir>/members.inc, draw.inc and methods.inc. Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))   # python3 -I leaves it out
from extract_lib import Source, fail


def main():
    if len(sys.argv) != 3:
        fail('usage: arg_table_recycle_extract.py <driver/backend> <out dir>')
    backend, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    header = Source(backend / 'mtl_context_impl.h')
    record = Source(backend / 'mtl_context_record.cpp')
    transfer = Source(backend / 'mtl_context_transfer.cpp')
    out.mkdir(parents=True, exist_ok=True)
    (out / 'members.inc').write_text(
        header.text(header.find('static constexpr uint32_t kPushConstantIndex'),
                    header.find('static constexpr uint32_t kTableTextures'))
        + header.blocks('struct StageBindings {', 'struct ArgTableShadow {', 'struct ArgTablePair {',
                        'uint64_t nullTextureId(', 'uint8_t tableTextureKind('))
    # prepareDraw's binds, from the pass's first draw to the resources
    (out / 'draw.inc').write_text(record.text(record.find('if (!m_argTablesBound) {'), record.find('flushResources();')))
    methods = record.blocks('MtlContextImpl::ArgTablePair MtlContextImpl::createArgumentTablePair(',
                            'void MtlContextImpl::initNullBindings(',
                            'void MtlContextImpl::selectArgumentTablesForPass(')
    # A commit from before it has none: there the test fails, it doesn't stop building.
    forget = 'void MtlContextImpl::forgetTextures('
    if any(line.strip().startswith(forget) for line in record.lines):
        methods += record.block(forget)
    (out / 'methods.inc').write_text(methods + transfer.blocks(
        'void MtlContextImpl::appendTableAddress(', 'void MtlContextImpl::appendTableTexture(',
        'void MtlContextImpl::appendTableSampler(', 'void MtlContextImpl::flushResources('))


if __name__ == '__main__':
    main()
