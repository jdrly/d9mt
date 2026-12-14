"""Run ResetState's binding loops and backend guards on the host without Wine or Metal."""

import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[2] / "driver"


def section(source, first, after):
    start = source.index(first)
    return source[start:source.index(after, start)]


device = (root / "d3d9/d3d9_device.cpp").read_text()
reset = device[device.index("void D3D9DeviceEx::ResetState("):]
record = (root / "backend/mtl_context_record.cpp").read_text()

with tempfile.TemporaryDirectory() as tmp:
    out = Path(tmp)
    (out / "slots.inc").write_text(
        "namespace caps {\n" +
        section((root / "d3d9/d3d9_caps.h").read_text(), "constexpr uint32_t MaxTexturesVS", "}") +
        "}\n" +
        section((root / "d3d9/d3d9_util.h").read_text(), "constexpr uint32_t FirstVSSamplerSlot",
                "constexpr bool IsPSSampler") +
        "struct D3D9ShaderResourceMapping {\n" +
        section((root / "d3d9/d3d9_shader.h").read_text(),
                "static constexpr std::pair<MtlStageMask, uint32_t> getTextureSlotInfo", "};") +
        "};\n")
    (out / "reset.inc").write_text(section(
        reset, "for (uint32_t i = 0; i < m_state.textures->size();", "m_textureSlotTracking.samplerStateDirty = 0;"))
    for kind in ("Texture", "Sampler"):
        bind = record[record.index("void MtlContextImpl::bind" + kind + "("):]
        (out / (kind + ".inc")).write_text(section(bind, "if (unlikely(", "if (changed)"))

    binary = out / "reset_bindings"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-I", tmp,
                    Path(__file__).with_suffix(".cpp"), "-o", binary], check=True)
    raise SystemExit(subprocess.run([binary]).returncode)
