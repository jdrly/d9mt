#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
touch "$out/unknwn.h"
sed -n '/enum class MtlMemCategory/,/^  };/p; /struct MtlBufferCreateInfo {/,/^  };/p' driver/mtl/mtl_device.h > "$out/info.inc"
sed '/mtl_context.h/d; /class DxvkCsChunkPool {$/,$d' driver/cs/dxvk_cs.h > "$out/chunk.inc"
sed -n '/DxvkCsChunk::DxvkCsChunk()/,/DxvkCsChunkPool::DxvkCsChunkPool()/ { /DxvkCsChunkPool::/!p; }' driver/cs/dxvk_cs.cpp >> "$out/chunk.inc"
echo '}' >> "$out/chunk.inc"
sed '/^#include/d' driver/d3d9/d3d9_constant_buffer.h > "$out/buffer.inc"
sed -n '/void\* D3D9ConstantBuffer::Alloc(/,/void D3D9ConstantBuffer::SetupStreamCommand(/ { /void D3D9ConstantBuffer::SetupStreamCommand(/!p; }' driver/d3d9/d3d9_constant_buffer.cpp > "$out/alloc.inc"
sed -n '/class D3D9CsVsConstants {/,/^  };/p' driver/d3d9/d3d9_constant_set.h > "$out/mirror.inc"
sed -n '/if (m_d3d9Options.csConstants /,+1p' driver/d3d9/d3d9_device.cpp > "$out/init.inc"
sed -n '/void InvalidateCsVsConstants()/,/^    }/p' driver/d3d9/d3d9_device.h > "$out/invalidate.inc"
sed -n '/void D3D9DeviceEx::UpdateShaderConstants()/,/^  }/p' driver/d3d9/d3d9_device.cpp > "$out/update.inc"
for sanitizer in address,undefined thread; do
  "${CXX:-c++}" -std=c++17 -O1 -g -pthread -fsanitize="$sanitizer" -fno-sanitize-recover=all \
    -DWCHAR=wchar_t -I "$out" -I test/native/stubs -I driver/cs -I driver/d3d9 -I driver/mtl \
    test/native/cs_constants/upload_test.cpp driver/d3d9/d3d9_constant_copy.cpp -o "$out/upload"
  "$out/upload"
  echo "CS constants ($sanitizer) passed"
done
