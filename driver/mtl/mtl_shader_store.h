#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mtl_state_cache_core.h"

#include "../util/sha1/sha1_util.h"

/**
 * Shader store: the file format (docs/state-cache.md §3). Local only: the
 * records are the bytecode of the shaders the player's own game created.
 * Little-endian, no threads and no IO (MtlStateCache has those).
 *
 *   Header, 32 bytes: magic, version, header size, record count, reserved,
 *     64-bit FNV-1a of the 24 bytes before it.
 *   Record: ShaderRecordHead, then codeBytes of bytecode (whole DWORDs).
 */
namespace dxvk::statecache {

  constexpr char     ShaderStoreMagic[8]     = { 'D', '9', 'M', 'T', 'S', 'H', 'S', '\0' };
  constexpr uint32_t ShaderStoreVersion      = 1u;
  constexpr uint32_t ShaderStoreHeaderSize   = 32u;
  constexpr uint32_t ShaderStoreHeaderCheck  = 24u;
  constexpr uint32_t MaxShaderOptionBytes    = 12u;
  /// A larger shader isn't stored; the game creates it as without a store.
  constexpr uint32_t MaxStoredShaderBytes    = 256u << 10;
  /// The whole file, and separately the bytecode a session keeps in memory
  /// until it is written. The state cache's default 1024 pipelines name at
  /// most 2048 shaders, a few KB each; 32-bit games pay for this in address space.
  constexpr uint32_t DefaultShaderStoreBytes = 16u << 20;

  struct ShaderRecordHead {
    uint64_t check       = 0u;   // 64-bit FNV-1a of the rest of the head and the bytecode
    uint8_t  stage       = 0u;   // ShaderRef::stage
    uint8_t  optionBytes = 0u;
    uint8_t  reserved[2] = { };
    uint32_t codeBytes   = 0u;
    uint8_t  sha[20]     = { };  // SHA-1(bytecode, then options): the shader's identity in the state cache
    uint8_t  options[MaxShaderOptionBytes] = { };
  };

  static_assert(sizeof(ShaderRecordHead) == 48u, "shader store record layout");

  /// One shader. code points into the parsed data, or at the caller's copy.
  struct StoredShader {
    ShaderRef      ref;
    uint8_t        options[MaxShaderOptionBytes] = { };
    uint8_t        optionBytes = 0u;
    const uint8_t* code        = nullptr;
    uint32_t       codeBytes   = 0u;

    bool hasOptions(const std::vector<uint8_t>& o) const {
      return o.size() == optionBytes && !std::memcmp(o.data(), options, optionBytes);
    }
  };

  struct ShaderParseResult {
    ParseStatus status     = ParseStatus::Empty;   // Ok, Empty, BadHeader, Older/NewerVersion
    uint32_t    corrupt    = 0u;   // records with a bad check or content
    uint32_t    mismatched = 0u;   // good check, but the bytecode doesn't have the SHA-1 it is filed under
    uint32_t    truncated  = 0u;   // 1 if the file ended before its last record
  };

  inline uint64_t shaderRecordCheck(const ShaderRecordHead& h, const uint8_t* code) {
    constexpr size_t skip = sizeof(h.check);
    return fnv1a(code, h.codeBytes,
      fnv1a(reinterpret_cast<const uint8_t*>(&h) + skip, sizeof(h) - skip));
  }

  inline bool storableSize(size_t codeBytes) {
    return codeBytes && codeBytes <= MaxStoredShaderBytes && !(codeBytes % 4u);
  }

  /// Only records whose check and recomputed SHA-1 both match come out; the
  /// others are counted and skipped. `out` points into `data`.
  inline ShaderParseResult parseShaders(const std::vector<uint8_t>& data, std::vector<StoredShader>& out) {
    ShaderParseResult r;
    out.clear();

    if (data.empty())
      return r;

    auto u32 = [&data] (size_t offset) {
      uint32_t v;
      std::memcpy(&v, data.data() + offset, sizeof(v));
      return v;
    };

    r.status = ParseStatus::BadHeader;
    if (data.size() < 12u || std::memcmp(data.data(), ShaderStoreMagic, sizeof(ShaderStoreMagic)))
      return r;

    if (const uint32_t version = u32(8u); version != ShaderStoreVersion) {
      r.status = version > ShaderStoreVersion ? ParseStatus::NewerVersion : ParseStatus::OlderVersion;
      return r;
    }

    if (data.size() < ShaderStoreHeaderSize || u32(12u) != ShaderStoreHeaderSize)
      return r;

    uint64_t check;
    std::memcpy(&check, data.data() + ShaderStoreHeaderCheck, sizeof(check));
    if (check != fnv1a(data.data(), ShaderStoreHeaderCheck))
      return r;

    r.status = ParseStatus::Ok;
    size_t pos = ShaderStoreHeaderSize;

    for (uint32_t n = u32(16u); n; n--) {
      ShaderRecordHead h;

      if (data.size() - pos < sizeof(h)) {
        r.truncated = 1u;
        break;
      }

      std::memcpy(&h, data.data() + pos, sizeof(h));
      pos += sizeof(h);

      // Without a usable size there is no next record to go to.
      if (!storableSize(h.codeBytes)) {
        r.corrupt++;
        break;
      }

      if (data.size() - pos < h.codeBytes) {
        r.truncated = 1u;
        break;
      }

      const uint8_t* code = data.data() + pos;
      pos += h.codeBytes;

      if (h.check != shaderRecordCheck(h, code) || h.stage > 1u || h.optionBytes > MaxShaderOptionBytes) {
        r.corrupt++;
        continue;
      }

      const Sha1Data chunks[2] = { { code, h.codeBytes }, { h.options, h.optionBytes } };
      if (std::memcmp(Sha1Hash::compute(2u, chunks).digest(), h.sha, sizeof(h.sha))) {
        r.mismatched++;
        continue;
      }

      StoredShader s;
      s.ref.stage   = h.stage;
      s.ref.origin  = uint8_t(Origin::D3D9);
      std::memcpy(s.ref.sha, h.sha, sizeof(h.sha));
      std::memcpy(s.options, h.options, sizeof(h.options));
      s.optionBytes = h.optionBytes;
      s.code        = code;
      s.codeBytes   = h.codeBytes;
      out.push_back(s);
    }

    return r;
  }

  /// Writes the shaders in the given order, leaving out the ones that would
  /// take the file past maxBytes (`capped` counts them).
  inline std::vector<uint8_t> serializeShaders(const std::vector<StoredShader>& shaders, size_t maxBytes,
                                               uint32_t& written, uint32_t& capped) {
    std::vector<uint8_t> out(ShaderStoreHeaderSize, uint8_t(0u));
    written = capped = 0u;

    for (const StoredShader& s : shaders) {
      if (out.size() + sizeof(ShaderRecordHead) + s.codeBytes > maxBytes) {
        capped++;
        continue;
      }

      ShaderRecordHead h;
      h.stage       = s.ref.stage;
      h.optionBytes = s.optionBytes;
      h.codeBytes   = s.codeBytes;
      std::memcpy(h.sha, s.ref.sha, sizeof(h.sha));
      std::memcpy(h.options, s.options, sizeof(h.options));
      h.check = shaderRecordCheck(h, s.code);

      const uint8_t* head = reinterpret_cast<const uint8_t*>(&h);
      out.insert(out.end(), head, head + sizeof(h));
      out.insert(out.end(), s.code, s.code + s.codeBytes);
      written++;
    }

    const uint32_t fields[3] = { ShaderStoreVersion, ShaderStoreHeaderSize, written };
    std::memcpy(out.data(), ShaderStoreMagic, sizeof(ShaderStoreMagic));
    std::memcpy(out.data() + 8u, fields, sizeof(fields));
    const uint64_t check = fnv1a(out.data(), ShaderStoreHeaderCheck);
    std::memcpy(out.data() + ShaderStoreHeaderCheck, &check, sizeof(check));
    return out;
  }

}
