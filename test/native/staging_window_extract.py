#!/usr/bin/env python3
"""Cut the staging window's code out of the driver for test/native/staging_window_test.cpp.

    staging_window_extract.py <driver dir> <out dir>

Writes the driver's own definitions, unchanged, each with a #line back to its source:
  staging_buffer.inc  class MtlStagingBuffer (mtl/mtl_resource.h) and its reinit (mtl/mtl_device.h)
  flush_tracker.inc   GpuFlushTracker's methods (util/util_flush.cpp)
  flush_pacer.inc     class FlushPacer (d3d9/d3d9_flush_pacing.h)
  device_inline.inc   EmitCs, EmitStagingCs, FlushCsChunk and FlushIfCarried (d3d9/d3d9_device.h)
  device.inc          AllocStagingBuffer, ThrottleAllocation, WaitStagingProfiled,
                      GetStagingMemoryStatistics, LockBuffer, UnlockBuffer, FlushBuffer, ConsiderFlush,
                      ExecuteFlush, BindFramebuffer and the texture upload path from UnlockImage and the draw's managed
                      uploads down to UpdateTextureFromBuffer (d3d9/d3d9_device.cpp)
  lock_readback.inc   whether LockImage reads the image back (d3d9/d3d9_device.cpp)
  prepare_draw.inc    PrepareDraw's uploads, vertex buffers to index buffer (d3d9/d3d9_device.cpp)
  color_fill.inc      ColorFill's upload of a compressed fill (d3d9/d3d9_device.cpp)
  update_texture.inc  UpdateTexture's copies and what follows them (d3d9/d3d9_device.cpp)
  preload.inc         the PreLoad functions (d3d9/d3d9_common_buffer.cpp, d3d9/d3d9_common_texture.cpp)
  bridge.inc          the D3D8 bridge's UpdateTextureFromBuffer (d3d9/d3d9_bridge.cpp)
  range.inc           struct D3D9Range (d3d9/d3d9_common_buffer.h)
  buffer_state.inc    D3D9CommonBuffer's DiscardMapSlice, SetUploadPending, TakeFirstUpload and
                      NeedsUpload (d3d9/d3d9_common_buffer.h)
  texture_state.inc   D3D9CommonTexture's dirty boxes and readback bits (d3d9/d3d9_common_texture.h)
Each anchor must occur exactly once, or nothing is compiled and it exits 2: the test then can't
silently run something other than the driver's code. It also fails when an AllocStagingBuffer
caller doesn't emit its copy through EmitStagingCs, or a PrepareDraw caller goes on after a failure.
"""
import pathlib
import re
import sys


def fail(msg):
    print(f"[staging-window] {msg}", file=sys.stderr)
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

    def end(self, start):
        """The line that closes the first brace opened from lines[start] on."""
        depth, opened = 0, False
        for n in range(start, len(self.lines)):
            code = self.lines[n].split("//", 1)[0]
            depth += code.count("{") - code.count("}")
            opened = opened or "{" in code
            if opened and depth == 0:
                return n
        fail(f"{self.path.name}: no closing brace after line {start + 1}")

    def text(self, first, last):
        return f'#line {first + 1} "{self.path}"\n' + "\n".join(self.lines[first:last + 1]) + "\n"

    def block(self, anchor, before=0):
        start = self.find(anchor)
        return self.text(start - before, self.end(start))


def main():
    if len(sys.argv) != 3:
        fail("usage: staging_window_extract.py <driver dir> <out dir>")
    drv, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)

    (out / "staging_buffer.inc").write_text(
        Source(drv / "mtl/mtl_resource.h").block("class MtlStagingBuffer : public RcObject {")
        + Source(drv / "mtl/mtl_device.h").block("inline bool MtlStagingBuffer::reinit("))

    tracker = Source(drv / "util/util_flush.cpp")
    first = tracker.find("GpuFlushTracker::GpuFlushTracker(")
    (out / "flush_tracker.inc").write_text(
        tracker.text(first, tracker.end(tracker.find("void GpuFlushTracker::notifyFlush("))))

    (out / "flush_pacer.inc").write_text(
        Source(drv / "d3d9/d3d9_flush_pacing.h").block("class FlushPacer {"))

    header = Source(drv / "d3d9/d3d9_device.h")
    (out / "device_inline.inc").write_text("".join((
        header.block("void EmitCs(Cmd&& command) {", before=1),
        header.block("void EmitStagingCs(", before=1),
        header.block("void FlushCsChunk(CsDispatch Reason) {"),
        header.block("void FlushIfCarried("))))

    device = Source(drv / "d3d9/d3d9_device.cpp")
    (out / "device.inc").write_text("".join(device.block(a) for a in (
        "D3D9BufferSlice D3D9DeviceEx::AllocStagingBuffer(",
        "void D3D9DeviceEx::ThrottleAllocation(",
        "void D3D9DeviceEx::WaitStagingProfiled(",
        "MtlStagingBufferStats D3D9DeviceEx::GetStagingMemoryStatistics(",
        "HRESULT D3D9DeviceEx::LockBuffer(",
        "HRESULT D3D9DeviceEx::FlushBuffer(",
        "HRESULT D3D9DeviceEx::UnlockBuffer(",
        "void D3D9DeviceEx::MarkBufferNeedsUpload(",
        "HRESULT D3D9DeviceEx::UnlockImage(",
        "void D3D9DeviceEx::BindFramebuffer(",
        "HRESULT D3D9DeviceEx::FlushImage(",
        "HRESULT D3D9DeviceEx::UpdateTextureFromBuffer(",
        "HRESULT D3D9DeviceEx::EmitGenerateMips(",
        "HRESULT D3D9DeviceEx::UploadManagedTexture(",
        "HRESULT D3D9DeviceEx::UploadManagedTextures(",
        "HRESULT D3D9DeviceEx::GenerateTextureMips(",
        "void D3D9DeviceEx::MarkTextureMipsDirty(",
        "void D3D9DeviceEx::MarkTextureNeedsUpload(",
        "void D3D9DeviceEx::MarkTextureUploaded(",
        "void D3D9DeviceEx::MarkTextureWritten(",
        "void D3D9DeviceEx::ConsiderFlush(",
        "void D3D9DeviceEx::ExecuteFlush(")))
    for name, first, last in (
            ("prepare_draw", "if (likely(UploadVBOs)) {", "if (unlikely(UploadIBO && ibo != nullptr"),
            ("color_fill", "ThrottleAllocation(stats::StagingUse::Fill);", "EmitStagingCs(stats::StagingUse::Fill,")):
        (out / f"{name}.inc").write_text(device.text(device.find(first), device.end(device.find(last))))
    (out / "update_texture.inc").write_text(device.text(
        device.find("for (uint32_t a = 0; a < arraySlices; a++) {"), device.find("MarkTextureMipsDirty(dstTexInfo);")))
    (out / "lock_readback.inc").write_text(device.text(
        device.find("bool renderable = desc.Usage"), device.find("needsReadback &= pResource->GetImage()")))
    (out / "bridge.inc").write_text(
        Source(drv / "d3d9/d3d9_bridge.cpp").block("HRESULT DxvkD3D8Bridge::UpdateTextureFromBuffer("))
    texture = Source(drv / "d3d9/d3d9_common_texture.cpp")
    (out / "preload.inc").write_text(
        Source(drv / "d3d9/d3d9_common_buffer.cpp").block("void D3D9CommonBuffer::PreLoad() {")
        + texture.block("void D3D9CommonTexture::PreLoadAll() {")
        + texture.block("void D3D9CommonTexture::PreLoadSubresource("))
    header = Source(drv / "d3d9/d3d9_common_texture.h")
    (out / "texture_state.inc").write_text("".join(header.block(a) for a in (
        "void DestroyBuffer() {", "void SetNeedsReadback(", "void DropPendingUpload(", "void MarkAllNeedReadback() {",
        "void AddDirtyBox(", "void ClearDirtyBoxes() {", "const D3DBOX& GetDirtyBox(")))

    buffer = Source(drv / "d3d9/d3d9_common_buffer.h")
    (out / "range.inc").write_text(buffer.block("struct D3D9Range {"))
    (out / "buffer_state.inc").write_text("".join(buffer.block(a) for a in (
        "inline Rc<MtlAllocation> DiscardMapSlice() {", "inline void SetUploadPending(", "inline bool TakeFirstUpload() {", "inline bool NeedsUpload() const {")))

    text = "\n".join(device.lines)
    calls = [m.end() for m in re.finditer(r"= AllocStagingBuffer\(", text)]
    if len(calls) != 3:
        fail(f"{len(calls)} AllocStagingBuffer callers, the test models 3 (ColorFill, texture, buffer)")
    for at in calls:
        emit = re.search(r"\bEmit\w*Cs\w*\(", text[at:])
        if emit is None or emit.group() != "EmitStagingCs(":
            fail(f"the caller at line {text.count(chr(10), 0, at) + 1} doesn't use EmitStagingCs")
    draws = [m for m in re.finditer(r"^ *(.*)\bPrepareDraw\(.*\);\n(.*)\n(.*)\n", text, re.M)]
    if len(draws) != 5:
        fail(f"{len(draws)} PrepareDraw callers, expected 5")
    for m in draws:
        if [g.strip() for g in m.groups()] not in (
                [hr, "if (unlikely(FAILED(hr)))", "return hr;"] for hr in ("HRESULT hr =", "hr =")):
            fail(f"the draw at line {text.count(chr(10), 0, m.start()) + 1} goes on after a failed PrepareDraw")


main()
