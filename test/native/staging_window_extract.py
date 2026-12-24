#!/usr/bin/env python3
"""Cut the staging window's code out of the driver for test/native/staging_window_test.cpp.

    staging_window_extract.py <driver dir> <out dir>

Writes the driver's own definitions, unchanged, each with a #line back to its source:
  staging_buffer.inc  class MtlStagingBuffer (mtl/mtl_resource.h) and its reinit (mtl/mtl_device.h)
  flush_tracker.inc   GpuFlushTracker's methods (util/util_flush.cpp)
  flush_pacer.inc     class FlushPacer (d3d9/d3d9_flush_pacing.h)
  device_inline.inc   EmitCs, EmitStagingCs, FlushCsChunk and FlushIfCarried (d3d9/d3d9_device.h)
  device.inc          AllocStagingBuffer, ThrottleAllocation, WaitStagingProfiled,
                      GetStagingMemoryStatistics, LockBuffer, FlushBuffer, ConsiderFlush and
                      ExecuteFlush (d3d9/d3d9_device.cpp)
  range.inc           struct D3D9Range (d3d9/d3d9_common_buffer.h)
  discard_slice.inc   D3D9CommonBuffer::DiscardMapSlice (d3d9/d3d9_common_buffer.h)
Each anchor must occur exactly once, or nothing is compiled and it exits 2: the test then can't
silently run something other than the driver's code. It also fails when an AllocStagingBuffer
caller doesn't emit its copy through EmitStagingCs.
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
        + Source(drv / "mtl/mtl_device.h").block("inline void MtlStagingBuffer::reinit("))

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
        header.block("void FlushCsChunk() {"),
        header.block("void FlushIfCarried("))))

    device = Source(drv / "d3d9/d3d9_device.cpp")
    (out / "device.inc").write_text("".join(device.block(a) for a in (
        "D3D9BufferSlice D3D9DeviceEx::AllocStagingBuffer(",
        "void D3D9DeviceEx::ThrottleAllocation(",
        "void D3D9DeviceEx::WaitStagingProfiled(",
        "MtlStagingBufferStats D3D9DeviceEx::GetStagingMemoryStatistics(",
        "HRESULT D3D9DeviceEx::LockBuffer(",
        "HRESULT D3D9DeviceEx::FlushBuffer(",
        "void D3D9DeviceEx::ConsiderFlush(",
        "void D3D9DeviceEx::ExecuteFlush(")))

    buffer = Source(drv / "d3d9/d3d9_common_buffer.h")
    (out / "range.inc").write_text(buffer.block("struct D3D9Range {"))
    (out / "discard_slice.inc").write_text(buffer.block("inline Rc<MtlAllocation> DiscardMapSlice() {"))

    text = "\n".join(device.lines)
    calls = [m.end() for m in re.finditer(r"= AllocStagingBuffer\(", text)]
    if len(calls) != 3:
        fail(f"{len(calls)} AllocStagingBuffer callers, the test models 3 (ColorFill, texture, buffer)")
    for at in calls:
        emit = re.search(r"\bEmit\w*Cs\w*\(", text[at:])
        if emit is None or emit.group() != "EmitStagingCs(":
            fail(f"the caller at line {text.count(chr(10), 0, at) + 1} doesn't use EmitStagingCs")


main()
