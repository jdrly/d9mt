#!/usr/bin/env python3
"""Cut the UP draws and the textures' map buffer out of the driver for test/native/up_texmap_oom_test.cpp.

    up_texmap_oom_extract.py <driver dir> <out dir>

Writes the driver's own definitions, unchanged, each with a #line back to its source:
  buffer_info.inc    MtlMemCategory and MtlBufferCreateInfo (mtl/mtl_device.h)
  backend_types.inc  MtlAllocationImpl (backend/mtl_device_impl.h)
  backend.inc        its destructor, hostAlloc, createBuffer and renameBuffer (backend/mtl_device_impl.cpp)
  storage.inc        MtlBuffer's allocateStorage and tryAllocateStorage (mtl/mtl_device.h)
  allocator.inc      its page and pool allocators (dxvk/dxvk_allocator.h and .cpp)
  memory_file.inc    a 32-bit process's MemoryFilePool and MemoryFileRegion (util/util_unmap.h and .cpp)
  texture_state.inc  D3D9CommonTexture's readback bits, dirty boxes and data (d3d9/d3d9_common_texture.h)
  texture.inc        its GetData, CreateBuffer and GetBufferSlice (d3d9/d3d9_common_texture.cpp)
  lock_rect.inc      D3D9Surface's LockRect (d3d9/d3d9_surface.cpp)
  init_texture.inc   InitTexture (d3d9/d3d9_initializer.cpp)
  up_fill.inc        GetUPDataSize, GetUPBufferSize and FillUPVertexBuffer (d3d9/d3d9_device.h)
  bind_dirty.inc     PrepareDraw's rebinding of the vertex and index buffers (d3d9/d3d9_device.cpp)
  device.inc         the four draws, UploadPerDrawData, the indexed fan's three functions, AllocUPBuffer, LockImage
                     and GetRenderTargetData (d3d9/d3d9_device.cpp)
  constants.inc      D3D9ConstantBuffer (d3d9/d3d9_constant_buffer.h and .cpp)
Each anchor must occur exactly once, or nothing is compiled and it exits 2. It also fails when a caller of
AllocUPBuffer, UploadPerDrawData, BindIndexedFanAsList or a constant buffer's Alloc goes on after a failure.
"""
import pathlib
import re
import sys


def fail(msg):
    print(f"[up-texmap-oom] {msg}", file=sys.stderr)
    sys.exit(2)


class Source:
    def __init__(self, path):
        self.path = path.resolve()
        self.lines = path.read_text(encoding="utf-8").split("\n")

    def find(self, anchor):
        hits = [n for n, l in enumerate(self.lines) if l.strip().startswith(anchor)]
        if len(hits) != 1:
            fail(f"{self.path.name}: {anchor!r}: {len(hits)} matches, need exactly 1")
        return hits[0]

    def text(self, first, last):
        return f'#line {first + 1} "{self.path}"\n' + "\n".join(self.lines[first:last + 1]) + "\n"

    def block(self, anchor):
        start = self.find(anchor)
        depth, opened = 0, False
        for n in range(start, len(self.lines)):
            code = self.lines[n].split("//", 1)[0]
            depth += code.count("{") - code.count("}")
            opened = opened or "{" in code
            if opened and depth == 0:
                return self.text(start, n)
        fail(f"{self.path.name}: no closing brace after {anchor!r}")

    def blocks(self, *anchors):
        return "".join(self.block(a) for a in anchors)


def main():
    if len(sys.argv) != 3:
        fail("usage: up_texmap_oom_extract.py <driver dir> <out dir>")
    drv, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)

    def write(name, *parts):
        (out / name).write_text("".join(parts))

    info = Source(drv / "mtl/mtl_device.h")
    write("buffer_info.inc", info.blocks("enum class MtlMemCategory ", "struct MtlBufferCreateInfo {"))
    write("storage.inc", info.blocks("inline Rc<MtlAllocation> MtlBuffer::allocateStorage(",
                                     "inline Rc<MtlAllocation> MtlBuffer::tryAllocateStorage("))

    write("backend_types.inc", Source(drv / "backend/mtl_device_impl.h").block("class MtlAllocationImpl "))
    write("backend.inc", Source(drv / "backend/mtl_device_impl.cpp").blocks(
        "MtlAllocationImpl::~MtlAllocationImpl(", "void* MtlDeviceImpl::hostAlloc(",
        "Rc<MtlBuffer> MtlDeviceImpl::createBuffer(", "Rc<MtlAllocation> MtlDeviceImpl::renameBuffer("))

    # Without the includes: the test has no Windows headers.
    for name, path in (("allocator.inc", "dxvk/dxvk_allocator"), ("constants.inc", "d3d9/d3d9_constant_buffer")):
        both = [Source(drv / f"{path}.{e}") for e in ("h", "cpp")]
        for s in both:
            s.lines = ["" if l.startswith(("#include", "#pragma")) else l for l in s.lines]
        write(name, *(s.text(0, len(s.lines) - 1) for s in both))
    header, pool = Source(drv / "util/util_unmap.h"), Source(drv / "util/util_unmap.cpp")
    write("memory_file.inc",
          header.block("struct DxvkMemoryFileStats {"),
          header.text(header.find("class MemoryFile {"), header.lines.index("#else") - 1),
          pool.text(pool.find("MemoryFile::MemoryFile(size_t size) {"), pool.find("void MemoryFilePool::freeChunk(") - 1),
          pool.block("void MemoryFilePool::freeChunk("))

    texture = Source(drv / "d3d9/d3d9_common_texture.h")
    write("texture_state.inc", texture.blocks(
        "void UnmapData() {", "void DestroyBuffer() {", "void SetNeedsReadback(", "bool NeedsReadback(",
        "void MarkAllNeedReadback() {", "void AddDirtyBox(", "const D3DBOX& GetDirtyBox("))
    write("texture.inc", Source(drv / "d3d9/d3d9_common_texture.cpp").blocks(
        "void* D3D9CommonTexture::GetData(", "bool D3D9CommonTexture::CreateBuffer(",
        "MtlBufferSlice D3D9CommonTexture::GetBufferSlice("))
    write("lock_rect.inc", Source(drv / "d3d9/d3d9_surface.cpp").block("HRESULT STDMETHODCALLTYPE D3D9Surface::LockRect("))
    write("init_texture.inc", Source(drv / "d3d9/d3d9_initializer.cpp").block("void D3D9Initializer::InitTexture("))

    write("up_fill.inc", Source(drv / "d3d9/d3d9_device.h").blocks(
        "inline uint32_t GetUPDataSize(", "inline uint32_t GetUPBufferSize(", "inline void FillUPVertexBuffer("))
    device = Source(drv / "d3d9/d3d9_device.cpp")
    write("bind_dirty.inc", device.blocks(
        "if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::VertexBuffers) && UploadVBOs)) {",
        "if (unlikely(m_dirty.test(D3D9DeviceDirtyFlag::IndexBuffer) && UploadIBO)) {"))
    api = "HRESULT STDMETHODCALLTYPE D3D9DeviceEx::"
    write("device.inc", device.blocks(
        *(f"{api}{f}(" for f in ("DrawPrimitive", "DrawIndexedPrimitive", "DrawPrimitiveUP", "DrawIndexedPrimitiveUP",
                                 "GetRenderTargetData")),
        "HRESULT D3D9DeviceEx::UploadPerDrawData(", "fan::Source D3D9DeviceEx::GetIndexedFan(",
        "void D3D9DeviceEx::BindFanList(", "HRESULT D3D9DeviceEx::BindIndexedFanAsList(",
        "D3D9BufferSlice D3D9DeviceEx::AllocUPBuffer(", "HRESULT D3D9DeviceEx::LockImage("))

    text = "\n".join(device.lines)
    for call, count, check in (
            (r"= AllocUPBuffer\(", 4, r"\s*if \(unlikely\(upSlice\.mapPtr == nullptr\)\)\s*return D3DERR_OUTOFVIDEOMEMORY;"),
            (r"= UploadPerDrawData\(", 3, r"\s*if \(unlikely\(FAILED\(hr\)\)\)\s*return hr;"),
            (r"= BindIndexedFanAsList\(", 1, r"\s*if \(unlikely\(FAILED\(hr\)\)\)\s*return hr;")):
        name = call[2:-2]
        calls = list(re.finditer(call, text))
        if len(calls) != count or len(re.findall(rf"(?<!::)\b{name}\(", text)) != count:
            fail(f"{len(calls)} checked {name} callers, expected {count}")
        for m in calls:
            if not re.match(check, text[text.index(";\n", m.end()) + 2:]):
                fail(f"the {name} caller at line {text.count(chr(10), 0, m.start()) + 1} goes on after a failure")
    constants = list(re.finditer(r"([\w.]+) = [^;\n]*\.Alloc(?:Typed<\w+>)?\([^;]*;\n", text))
    if len(constants) != 7:
        fail(f"{len(constants)} callers of a constant buffer's Alloc, expected 7")
    for m in constants:
        if not re.match(rf"\s*if \(unlikely\({re.escape(m[1])} == nullptr\)\)\s*return (false|D3DERR_OUTOFVIDEOMEMORY);", text[m.end():]):
            fail(f"the constant buffer caller at line {text.count(chr(10), 0, m.start()) + 1} goes on after a failure")


main()
