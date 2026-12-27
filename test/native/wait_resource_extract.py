#!/usr/bin/env python3
"""Cut D3D9DeviceEx::WaitForResource out of d3d9_device.cpp for test/native/wait_resource_test.cpp.

    wait_resource_extract.py <d3d9_device.cpp> <out dir>

Writes wait_resource.inc: the whole definition, from its signature to its closing brace, unchanged,
with a #line back to the source. The signature must occur exactly once, or nothing is written and
it exits 2: the test then can't silently compile something other than the driver's code.
"""
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).parent))   # python3 -I leaves it out
from extract_lib import Source, fail


def main():
    if len(sys.argv) != 3:
        fail("usage: wait_resource_extract.py <d3d9_device.cpp> <out dir>")
    src, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    (out / "wait_resource.inc").write_text(
        Source(src).block("bool D3D9DeviceEx::WaitForResource("), encoding="utf-8")


main()
