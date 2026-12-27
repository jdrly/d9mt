#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/../.."
source_root=${1:-.}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
{
cat <<'CPP'
#include "mtl/mtl_types.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
#define MAKEFOURCC(a,b,c,d) ((a)|((b)<<8)|((c)<<16)|((d)<<24))
namespace dxvk {
using UINT = uint32_t;
CPP
sed -n '/^  enum class D3D9Format /,/^  };/p; /^  enum D3D9ConversionFormat /,/^  D3D9_MTL_FORMAT_MAPPING ConvertFormatUnfixed/p' driver/d3d9/d3d9_format.h
sed -n '/^  D3D9_MTL_FORMAT_MAPPING ConvertFormatUnfixed(/,/^  }$/ { /Logger::warn/d; p; }' driver/d3d9/d3d9_format.cpp
cat <<'CPP'
struct D3D9CommonTexture {
  D3D9_MTL_FORMAT_MAPPING m_mapping;
  MtlExtent3D extent;
  struct { UINT MipLevels = 1; D3D9Format Format = {}; } m_desc;
  const D3D9CommonTexture* m_device = this;
  const MtlFormatInfo* UnsupportedFormatInfo(D3D9Format) const { std::abort(); }
  MtlExtent3D GetExtentMip(UINT) const { return extent; }
  MtlDeviceSize GetMipSize(UINT) const;
};
MtlDeviceSize align(MtlDeviceSize n, UINT a) { return (n+a-1)/a*a; }
CPP
sed -n '/^  MtlDeviceSize D3D9CommonTexture::GetMipSize(/,/^  }$/p' "$source_root/driver/d3d9/d3d9_common_texture.cpp"
sed -n '/^    void computeBufferImagePitch(/,/^    }$/p' driver/backend/mtl_context_transfer.cpp
sed -n '/^  struct D3D9BumpFormat {/,/^  };/p' driver/d3d9/d3d9_format_helpers.h
cat <<'CPP'
}
using namespace dxvk;
int main() {
  int failed = 0;
  for (auto f : {D3D9Format::YUY2, D3D9Format::UYVY, D3D9Format::YV12, D3D9Format::NV12})
    assert(!ConvertFormatUnfixed(f).IsValid());
  for (auto f : {D3D9Format::L6V5U5, D3D9Format::X8L8V8U8, D3D9Format::A2W10V10U10, D3D9Format::W11V11U10}) {
    auto mapping = ConvertFormatUnfixed(f);
    auto conversion = mapping.ConversionFormatInfo;
    auto format = D3D9BumpFormat::Get(conversion.FormatType);
    assert(conversion.FormatColor == MtlFormat::RGBA16Snorm);
    assert(format.bytes == lookupFormatInfo(mapping.FormatColor)->elementSize);
    for (MtlExtent3D e : {MtlExtent3D{16,16,1}, {7,3,2}, {1,1,1}, {256,256,1}}) {
      D3D9CommonTexture texture{mapping,e};
      MtlDeviceSize row, slice;
      computeBufferImagePitch(conversion.FormatColor, e, 4, 0, row, slice);
      auto bytes = texture.GetMipSize(0);
      if (bytes < row * e.height * e.depth) {
        std::printf("format %u needs %llu bytes, has %llu\n", unsigned(f),
          (unsigned long long)(row * e.height * e.depth), (unsigned long long)bytes);
        failed++;
        continue;
      }

      auto pitch = align(e.width * format.bytes, 4);
      auto srcPitch = pitch + 4;
      auto srcSlice = srcPitch * (e.height + 1);
      std::vector<uint8_t> src(srcSlice * e.depth);
      std::vector<uint8_t> staging(bytes);
      auto start = src.data() + srcPitch + format.bytes;
      for (uint32_t z = 0; z < e.depth; z++) {
        for (uint32_t y = 0; y < e.height; y++) {
          for (uint32_t x = 0; x < e.width; x++) {
            uint32_t value = (x + e.width * (y + z * e.height)) * 2654435761u;
            std::memcpy(start + z * srcSlice + y * srcPitch + x * format.bytes, &value, format.bytes);
          }
        }
      }
      format.Expand(staging.data(), start, e, srcPitch, srcSlice);
      format.PackReadback(staging.data(), e);
      for (uint32_t z = 0; z < e.depth; z++)
        for (uint32_t y = 0; y < e.height; y++)
          assert(!std::memcmp(staging.data() + (z * e.height + y) * pitch,
            start + z * srcSlice + y * srcPitch, e.width * format.bytes));
    }
  }
  // 4 GiB and more: no 32-bit wrap
  for (MtlExtent3D e : {MtlExtent3D{32768,32768,1}, {1024,1024,1024}})
    assert(D3D9CommonTexture({ConvertFormatUnfixed(D3D9Format::A8R8G8B8), e}).GetMipSize(0) == 1ull << 32);
  uint16_t uv = (63u << 10) | (15u << 5) | 16u;
  int16_t rgba[4];
  D3D9BumpFormat::Get(D3D9ConversionFormat_L6V5U5).Expand(rgba, &uv, {1,1,1}, 4, 4);
  assert(rgba[0] == -32768 && rgba[1] == 32767 && rgba[2] == 32767 && rgba[3] == 32767);
  return failed;
}
CPP
} > "$tmp/test.cpp"
"${CXX:-g++}" -std=c++17 -O1 -fsanitize=address,undefined -fno-sanitize-recover=all -I driver \
  "$tmp/test.cpp" driver/mtl/mtl_format.cpp -o "$tmp/test"
"$tmp/test"
