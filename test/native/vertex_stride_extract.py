#!/usr/bin/env python3
"""vertex_stride_extract.py: cut the driver's own vertex buffer binds, PSO key and argument table
shadow out of MtlContextImpl, and the vertex sizes out of D3D9DeviceEx::BindInputLayout, for
test/native/vertex_stride_test.cpp.

    vertex_stride_extract.py <driver> <out dir>

Writes <out dir>/types.inc, members.inc, methods.inc, decltype.inc and vertex_size.inc. Exit 2 if an anchor is missing or not unique.
"""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))   # python3 -I leaves it out
from extract_lib import Source, fail


def main():
    if len(sys.argv) != 3:
        fail('usage: vertex_stride_extract.py <driver> <out dir>')
    driver, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    context = Source(driver / 'mtl/mtl_context.h')
    header = Source(driver / 'backend/mtl_context_impl.h')
    record = Source(driver / 'backend/mtl_context_record.cpp')
    transfer = Source(driver / 'backend/mtl_context_transfer.cpp')
    cache = Source(driver / 'backend/mtl_pso_cache.cpp')
    device = Source(driver / 'd3d9/d3d9_device.cpp')
    out.mkdir(parents=True, exist_ok=True)
    (out / 'decltype.inc').write_text(Source(driver / 'd3d9/d3d9_util.cpp').block('MtlFormat DecodeDecltype('))
    size = device.find('vertexSizes[attrib.binding] = std::max(')
    (out / 'vertex_size.inc').write_text(device.text(size, size + 1))
    (out / 'types.inc').write_text(context.blocks('struct MtlVertexAttr {', 'struct MtlVertexLayout {'))
    (out / 'members.inc').write_text(header.blocks(
        'struct ArgTableShadow {', 'struct VertexStream {', 'uint32_t dynamicStride(uint32_t stream) const {',
        'struct PsoSnapshot {', 'struct VertexLayoutState {'))
    (out / 'methods.inc').write_text(
        cache.block('uint64_t RenderPsoKey::signature(')
        + record.blocks('void MtlContextImpl::setVertexLayout(', 'void MtlContextImpl::bindVertexBuffer(',
                        'void MtlContextImpl::bindVertexBufferRange(')
        + transfer.blocks('WMTAttributeFormat attributeFormat(', 'bool MtlContextImpl::resolvePso(',
                          'void MtlContextImpl::internPsoGens(', 'void MtlContextImpl::appendTableAddress(',
                          'void MtlContextImpl::flushVertexBuffers('))


if __name__ == '__main__':
    main()
