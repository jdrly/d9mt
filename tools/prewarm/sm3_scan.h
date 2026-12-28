#pragma once

// Finds Direct3D 9 shader model 3 bytecode in any uncompressed file (docs/prewarm-host.md).
// It knows only the token format, not the containers, and never keeps a shader whose hash
// wasn't asked for. Input is untrusted: every read stays inside the bytes given.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include "../../driver/util/sha1/sha1_util.h"

namespace d9mt::prewarm {

  constexpr size_t MaxShaderBytes = 256u << 10;
  constexpr size_t ScanChunkBytes = 1u << 20;

  constexpr uint32_t VertexShader30 = 0xfffe0300u;
  constexpr uint32_t PixelShader30  = 0xffff0300u;

  enum class ParseStatus { Valid, NeedMore, Invalid };

  struct ParseResult {
    ParseStatus status = ParseStatus::Invalid;
    size_t      size   = 0u;   // Valid: bytes, version token to END token
  };

  inline uint32_t readToken(const uint8_t* p) {
    return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
  }

  /// The shader at p, of which `size` bytes are there. NeedMore only below MaxShaderBytes.
  inline ParseResult parseShader(const uint8_t* p, size_t size) {
    const size_t avail = std::min(size, MaxShaderBytes);
    const ParseResult cut = { size < MaxShaderBytes ? ParseStatus::NeedMore : ParseStatus::Invalid, 0u };

    if (avail < 4u)
      return cut;

    const uint32_t version = readToken(p);
    if (version != VertexShader30 && version != PixelShader30)
      return { };

    size_t pos = 4u;
    while (avail - pos >= 4u) {
      const uint32_t token  = readToken(p + pos);
      const uint32_t opcode = token & 0xffffu;
      size_t length;

      if (token == 0x0000ffffu)
        return { ParseStatus::Valid, pos + 4u };

      if (token & 0x80000000u)
        return { };   // a parameter token where an instruction must start

      if (opcode == 0xfffeu)
        length = (token >> 16) & 0x7fffu;   // a comment: any content, END's value included
      else if (opcode <= 96u)               // D3DSIO_BREAKP, the last one of model 3
        length = (token >> 24) & 0xfu;
      else
        return { };

      pos += 4u;
      if (length * 4u > avail - pos)
        return cut;
      pos += length * 4u;
    }

    return cut;
  }

  struct ShaderKey {
    uint8_t                 stage = 0u;   // 0 = vertex, 1 = pixel
    std::array<uint8_t, 20> sha1  = { };

    bool operator < (const ShaderKey& o) const {
      return std::tie(stage, sha1) < std::tie(o.stage, o.sha1);
    }
  };

  struct FoundShader {
    ShaderKey             key;
    std::vector<uint32_t> code;
  };

  enum class ScanStatus { Ok, ReadError, Stopped };

  class ShaderScanner {

  public:

    /// options: the bytes the driver hashes after the bytecode.
    ShaderScanner(std::set<ShaderKey> wanted, const std::array<uint8_t, 3>& options)
    : m_missing(std::move(wanted)), m_options(options) { }

    size_t missing() const { return m_missing.size(); }

    const std::vector<FoundShader>& found() const { return m_found; }

    /// read(void* dst, size_t size, size_t& got) returns false on an error, got = 0 at the end.
    /// stop() is asked often. Ends early once nothing is missing.
    template<typename Read, typename Stop>
    ScanStatus scan(Read&& read, Stop&& stop) {
      std::vector<uint8_t> window(MaxShaderBytes + ScanChunkBytes);
      size_t filled = 0u;
      bool   end    = false;

      while (!end && !m_missing.empty()) {
        if (stop())
          return ScanStatus::Stopped;

        size_t got = 0u;
        if (!read(window.data() + filled, window.size() - filled, got) || got > window.size() - filled)
          return ScanStatus::ReadError;
        filled += got;
        end = !got;

        // Every byte offset: a container needn't align the shaders in it.
        size_t pos = 0u;
        while (filled - pos >= 4u && !m_missing.empty()) {
          const uint8_t* p = window.data() + pos;
          const uint32_t version = readToken(p);

          if (version != VertexShader30 && version != PixelShader30) {
            pos++;
            continue;
          }

          if (stop())
            return ScanStatus::Stopped;

          const ParseResult r = parseShader(p, filled - pos);
          if (r.status == ParseStatus::NeedMore && !end)
            break;

          // Only a match is certain to be a shader; anything else may overlap a real one.
          pos += r.status == ParseStatus::Valid && take(version, p, r.size) ? r.size : 1u;
        }

        filled -= pos;
        std::memmove(window.data(), window.data() + pos, filled);
      }

      return ScanStatus::Ok;
    }

  private:

    std::set<ShaderKey>       m_missing;
    std::array<uint8_t, 3>    m_options;
    std::vector<FoundShader>  m_found;

    bool take(uint32_t version, const uint8_t* p, size_t size) {
      const dxvk::Sha1Data chunks[2] = { { p, size }, { m_options.data(), m_options.size() } };
      const dxvk::Sha1Hash hash = dxvk::Sha1Hash::compute(2, chunks);

      ShaderKey key;
      key.stage = version == VertexShader30 ? 0u : 1u;
      std::memcpy(key.sha1.data(), hash.digest(), key.sha1.size());

      if (!m_missing.erase(key))
        return false;

      FoundShader shader;
      shader.key = key;
      shader.code.resize(size / 4u);
      std::memcpy(shader.code.data(), p, size);
      m_found.push_back(std::move(shader));
      return true;
    }

  };

  /// found of wanted is at least minPercent.
  inline bool enoughResolved(size_t found, size_t wanted, uint32_t minPercent) {
    return uint64_t(found) * 100u >= uint64_t(wanted) * minPercent;
  }

}
