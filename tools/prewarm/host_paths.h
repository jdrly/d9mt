#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace d9mt::prewarm {

  /// A Unix path as Wine takes it, where no slash is converted any more. Any other path as it is.
  inline std::wstring platformPath(const std::wstring& path) {
    if (path.empty() || path[0] != L'/')
      return path;

    std::wstring out = L"\\\\?\\unix";
    for (wchar_t c : path) {
      if (c != L'/')
        out += c;
      else if (out.back() != L'\\')
        out += L'\\';
    }
    return out;
  }

  constexpr size_t SeedHeaderBytes = 32u;

  /// The key signature in a state cache file's header (statecache::serialize). A seed with another
  /// one than the device's is dropped at load: seeds are never converted.
  inline bool seedIsFor(const uint8_t (&header)[SeedHeaderBytes], uint64_t keySignature) {
    uint64_t signature;
    std::memcpy(&signature, header + 24, sizeof(signature));
    return !std::memcmp(header, "D9MTSTC", 8) && signature == keySignature;
  }

}
