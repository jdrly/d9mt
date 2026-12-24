#!/usr/bin/env python3
"""Cut the creation of vertex and index buffers out of the driver for test/native/buffer_create_test.cpp.

    buffer_create_extract.py <driver dir> <out dir>

Writes the driver's own definitions, unchanged, each with a #line back to its source:
  buffer_info.inc    MtlMemCategory and MtlBufferCreateInfo (mtl/mtl_device.h)
  backend_types.inc  MtlAllocationImpl (backend/mtl_device_impl.h)
  backend.inc        its destructor, hostAlloc and createBuffer (backend/mtl_device_impl.cpp)
  common_buffer.inc  all of d3d9/d3d9_common_buffer.h and .cpp but the includes, and the D3D9Buffer
                     template (d3d9/d3d9_buffer.h)
  initializer.inc    InitBuffer and what it calls (d3d9/d3d9_initializer.cpp)
  device.inc         CreateVertexBuffer and CreateIndexBuffer (d3d9/d3d9_device.cpp)
  reset.inc          Reset's check for losable resources that are still alive (d3d9/d3d9_device.cpp)
Each anchor must occur exactly once, or nothing is compiled and it exits 2.
"""
import pathlib
import sys


def fail(msg):
    print(f"[buffer-create] {msg}", file=sys.stderr)
    sys.exit(2)


class Source:
    def __init__(self, path):
        self.path = path.resolve()
        self.lines = path.read_text(encoding="utf-8").split("\n")

    def text(self, first, last):
        return f'#line {first + 1} "{self.path}"\n' + "\n".join(self.lines[first:last + 1]) + "\n"

    def block(self, anchor, before=0):
        hits = [n for n, l in enumerate(self.lines) if l.strip().startswith(anchor)]
        if len(hits) != 1:
            fail(f"{self.path.name}: {anchor!r}: {len(hits)} matches, need exactly 1")
        depth, opened = 0, False
        for n in range(hits[0], len(self.lines)):
            code = self.lines[n].split("//", 1)[0]
            depth += code.count("{") - code.count("}")
            opened = opened or "{" in code
            if opened and depth == 0:
                return self.text(hits[0] - before, n)
        fail(f"{self.path.name}: no closing brace after {anchor!r}")


def main():
    if len(sys.argv) != 3:
        fail("usage: buffer_create_extract.py <driver dir> <out dir>")
    drv, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)

    def write(name, *parts):
        (out / name).write_text("".join(parts))

    info = Source(drv / "mtl/mtl_device.h")
    write("buffer_info.inc", info.block("enum class MtlMemCategory "), info.block("struct MtlBufferCreateInfo {"))

    write("backend_types.inc", Source(drv / "backend/mtl_device_impl.h").block("class MtlAllocationImpl "))
    backend = Source(drv / "backend/mtl_device_impl.cpp")
    write("backend.inc", *(backend.block(a) for a in (
        "MtlAllocationImpl::~MtlAllocationImpl(", "void* MtlDeviceImpl::hostAlloc(",
        "Rc<MtlBuffer> MtlDeviceImpl::createBuffer(")))

    namespace = "namespace dxvk {"
    write("common_buffer.inc",
          Source(drv / "d3d9/d3d9_common_buffer.h").block(namespace),
          Source(drv / "d3d9/d3d9_common_buffer.cpp").block(namespace),
          "namespace dxvk {\n",
          Source(drv / "d3d9/d3d9_buffer.h").block("class D3D9Buffer :", before=1), "}\n")

    init = Source(drv / "d3d9/d3d9_initializer.cpp")
    write("initializer.inc", *(init.block(f"void D3D9Initializer::{f}(") for f in (
        "InitBuffer", "InitDeviceLocalBuffer", "InitHostVisibleBuffer")))

    device = Source(drv / "d3d9/d3d9_device.cpp")
    write("device.inc", *(device.block(f"HRESULT STDMETHODCALLTYPE D3D9DeviceEx::{f}(") for f in (
        "CreateVertexBuffer", "CreateIndexBuffer")))
    write("reset.inc", device.block("if (unlikely(m_losableResourceCounter.load() != 0"))


main()
