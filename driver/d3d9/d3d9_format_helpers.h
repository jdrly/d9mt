#pragma once

#include "d3d9_format.h"

#include <algorithm>
#include <cstring>

namespace dxvk {

  struct D3D9BumpFormat {
    uint32_t bytes;
    uint32_t signedChannels;
    uint32_t bits[4];

    static D3D9BumpFormat Get(D3D9ConversionFormat format) {
      switch (format) {
        case D3D9ConversionFormat_L6V5U5:      return { 2, 2, { 5, 5, 6, 0 } };
        case D3D9ConversionFormat_X8L8V8U8:    return { 4, 2, { 8, 8, 8, 8 } };
        case D3D9ConversionFormat_A2W10V10U10: return { 4, 3, { 10, 10, 10, 2 } };
        case D3D9ConversionFormat_W11V11U10:   return { 4, 3, { 10, 11, 11, 0 } };
        default: return {};
      }
    }

    void Expand(void* dst, const void* src, MtlExtent3D extent,
                MtlDeviceSize rowPitch, MtlDeviceSize slicePitch) const {
      auto output = static_cast<uint8_t*>(dst);
      for (uint32_t z = 0; z < extent.depth; z++) {
        for (uint32_t y = 0; y < extent.height; y++) {
          auto row = static_cast<const uint8_t*>(src) + z * slicePitch + y * rowPitch;
          for (uint32_t x = 0; x < extent.width; x++) {
            uint32_t packed = 0;
            std::memcpy(&packed, row + x * bytes, bytes);
            int16_t rgba[4] = { 0, 0, 0, INT16_MAX };
            for (uint32_t i = 0; i < 4 && bits[i]; i++) {
              int mask = (1 << bits[i]) - 1;
              int maximum = i < signedChannels ? mask >> 1 : mask;
              int value = packed & mask;
              if (value > maximum)
                value -= mask + 1;
              rgba[i] = value < -maximum ? INT16_MIN : value * INT16_MAX / maximum;
              packed >>= bits[i];
            }
            std::memcpy(output, rgba, sizeof(rgba));
            output += sizeof(rgba);
          }
        }
      }
    }

    void PackReadback(void* data, MtlExtent3D extent) const {
      auto input = static_cast<const uint8_t*>(data);
      const uint32_t pitch = (extent.width * bytes + 3u) & ~3u;
      for (uint32_t y = 0; y < extent.height * extent.depth; y++) {
        auto row = static_cast<uint8_t*>(data) + y * pitch;
        for (uint32_t x = 0; x < extent.width; x++) {
          int16_t rgba[4];
          std::memcpy(rgba, input, sizeof(rgba));
          input += sizeof(rgba);
          uint32_t packed = 0;
          for (uint32_t i = 0, shift = 0; i < 4 && bits[i]; shift += bits[i++]) {
            int mask = (1 << bits[i]) - 1;
            int maximum = i < signedChannels ? mask >> 1 : mask;
            int channel = i < signedChannels ? rgba[i] : std::max<int>(rgba[i], 0);
            int value = channel == INT16_MIN ? -maximum - 1
              : (channel * maximum + (channel < 0 ? -16383 : 16383)) / INT16_MAX;
            packed |= uint32_t(value & mask) << shift;
          }
          std::memcpy(row + x * bytes, &packed, bytes);
        }
      }
    }
  };

}
