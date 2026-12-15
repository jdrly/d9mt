#pragma once

// Memory profiles (D9MT_MEMORY_PROFILE, docs/configuration.md). Header-only and dependency-free so the
// tier table can be unit-tested natively (test/native/memory_profile_test.cpp);
// config/env resolution lives in mtl_memory_profile.cpp.

#include <algorithm>
#include <cstdint>
#include <string>

namespace dxvk {

  class Config;

  enum class MtlMemoryTier : uint32_t { Low, Medium, High, Ultra, Unlimited };

  struct MtlMemoryProfile {
    MtlMemoryTier tier           = MtlMemoryTier::Unlimited;
    bool          autoTier       = false;
    uint64_t      physRam        = 0u;   // bytes, 0 = unknown
    uint64_t      budget         = 0u;   // soft Metal budget in bytes, 0 = none (warning/LRU: later phases)
    uint32_t      reportedVramMB = 4096u; // d3d9 GetAvailableTextureMem cap unless d3d9.maxAvailableMemory is set
    // `unlimited` = the pre-profile driver in every respect, for A/B runs:
    // no staging-block pool, one residency commit per change, FIFO ring that
    // keeps oversized chunks, no MetalFX scaler eviction, buffer in-use
    // tracking not reset on DISCARD renames.
    bool          legacy         = false;
    bool          writeOnlyDirect = true; // DEFAULT+WRITEONLY buffers mapped directly (d9mt.writeOnlyDirect)
    // Such a buffer locked in place (no DISCARD/NOOVERWRITE) more than this
    // many times after its backing was used goes back to BUFFER mode for good
    // (d9mt.writeOnlyDemoteLocks / D9MT_WRITEONLY_DEMOTE); 0 = never.
    uint32_t      writeOnlyDemoteLocks = 2u;
    // Later phases (not consumed yet): managed/BUFFER-mode CPU copy eviction, LRU residency.
    bool          evictManagedTex    = false;
    bool          evictBufferStaging = false;
    bool          residencyLru       = false;
    uint32_t      coldFrames         = 0u;
    // Pools.
    uint32_t      stagingBlocks      = 8u;   // idle 4 MiB D3D9 staging blocks kept for reuse (0 = no pool)
    uint32_t      stagingInFlightMB  = 90u;  // D3D9 staging bytes in flight before the CPU waits
    uint32_t      recycledPerBuffer  = 4u;   // spare DISCARD backings kept per buffer
    uint64_t      recycledCapBytes   = 0u;   // device-wide cap on spare backings, 0 = none
    uint64_t      shadowCapBytes     = 0u;
    uint32_t      ringKeep           = 0u;   // idle upload-ring chunks kept, 0 = all
    uint32_t      allocatorCap       = 32u;  // command allocators per context
    // Diagnostics.
    uint32_t      statsInterval      = 0u;   // DIAG MEM line every N frames, 0 = off
    bool          labels             = false;
    // Not memory, but resolved from the same config: the most the render
    // thread waits per frame for shaders/PSOs still compiling before it skips
    // draws (d9mt.pipelineWaitBudgetMs / D9MT_PSO_WAIT_MS). -1 = off (wait
    // as long as it takes), 0 = never wait (= D9MT_ASYNC_SKIP=1).
    int32_t       pipelineWaitBudgetMs = -1;
    // Also not memory: attachment load/store optimization (Clear/DontCare
    // loads, skipped stores, folded MSAA resolves; backend/mtl_attachment_opt.h).
    // d9mt.attachmentOpt (default on); D9MT_NO_ATTACHMENT_OPT=1 turns it off.
    bool          attachmentOpt = true;
  };

  inline const char* memoryTierName(MtlMemoryTier t) {
    switch (t) {
      case MtlMemoryTier::Low:       return "low";
      case MtlMemoryTier::Medium:    return "medium";
      case MtlMemoryTier::High:      return "high";
      case MtlMemoryTier::Ultra:     return "ultra";
      default:                       return "unlimited";
    }
  }

  // Env/config switch: 1 = on, 0 = off, -1 = unset or unrecognised.
  inline int parseSwitch(std::string s) {
    for (char& c : s)
      c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
    if (s == "1" || s == "true" || s == "yes" || s == "on")   return 1;
    if (s == "0" || s == "false" || s == "no" || s == "off")  return 0;
    return -1;
  }

  // D9MT_WRITEONLY_DEMOTE: a count, or never/off/no/false (= 0, never demote).
  // Anything else keeps the profile value.
  inline uint32_t parseDemoteLocks(std::string s, uint32_t fallback) {
    for (char& c : s)
      c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
    if (s == "never" || parseSwitch(s) == 0)
      return 0u;
    if (s.empty() || s.size() > 9u)
      return fallback;
    uint32_t n = 0u;
    for (char c : s) {
      if (c < '0' || c > '9')
        return fallback;
      n = n * 10u + uint32_t(c - '0');
    }
    return n;
  }

  // D9MT_PSO_WAIT_MS: milliseconds (capped at 10000), or off/no/false/-1
  // (= -1, wait as long as it takes). Unset or anything else keeps
  // `fallback` (the dxvk.conf value).
  inline int32_t parseWaitBudgetMs(std::string s, int32_t fallback) {
    for (char& c : s)
      c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
    if (s == "-1" || (s != "0" && parseSwitch(s) == 0))
      return -1;
    if (s.empty() || s.size() > 9u)
      return fallback;
    int32_t n = 0;
    for (char c : s) {
      if (c < '0' || c > '9')
        return fallback;
      n = n * 10 + int32_t(c - '0');
    }
    return std::min<int32_t>(n, 10000);
  }

  // dxvk.conf value: negative = off; capped like the env value.
  inline int32_t clampWaitBudgetMs(int32_t ms) {
    return ms < 0 ? -1 : std::min<int32_t>(ms, 10000);
  }

  // "auto" (or empty) -> isAuto. Returns false for unknown names.
  inline bool parseMemoryTier(std::string s, MtlMemoryTier& tier, bool& isAuto) {
    for (char& c : s)
      c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
    isAuto = s.empty() || s == "auto";
    if (isAuto)                return true;
    if (s == "low")            tier = MtlMemoryTier::Low;
    else if (s == "medium")    tier = MtlMemoryTier::Medium;
    else if (s == "high")      tier = MtlMemoryTier::High;
    else if (s == "ultra")     tier = MtlMemoryTier::Ultra;
    else if (s == "unlimited") tier = MtlMemoryTier::Unlimited;
    else                       return false;
    return true;
  }

  // Installed RAM -> tier. Half a GiB of slack because the OS may report a
  // little less than the nominal size; 0 (unknown) keeps today's behaviour.
  inline MtlMemoryTier autoMemoryTier(uint64_t physRam) {
    constexpr uint64_t GiB = 1ull << 30;
    if (!physRam)                        return MtlMemoryTier::Unlimited;
    if (physRam <= 8u  * GiB + GiB / 2u) return MtlMemoryTier::Low;
    if (physRam <= 16u * GiB + GiB / 2u) return MtlMemoryTier::Medium;
    if (physRam <= 24u * GiB + GiB / 2u) return MtlMemoryTier::High;
    if (physRam <  63u * GiB + GiB / 2u) return MtlMemoryTier::Ultra;
    return MtlMemoryTier::Unlimited;
  }

  // The tier table. `unlimited` is exactly the pre-profile behaviour. Until
  // MEMSTATS data says otherwise, `ultra` keeps unlimited's pool sizes and
  // caps; it differs in the budget, the `legacy` switches and, later, in
  // managed-texture eviction. Reported video memory: low 2 GiB, medium 3 GiB,
  // high and above 4 GiB (DXVK's default and what wined3d reports).
  inline MtlMemoryProfile memoryProfileForTier(MtlMemoryTier tier, uint64_t physRam = 0u) {
    constexpr uint64_t MiB = 1ull << 20;
    MtlMemoryProfile p;
    p.tier = tier;
    p.physRam = physRam;
    switch (tier) {
      case MtlMemoryTier::Low:
        p.budget = 2560u * MiB; p.reportedVramMB = 2048u;
        p.evictManagedTex = p.evictBufferStaging = p.residencyLru = true; p.coldFrames = 300u;
        p.stagingBlocks = 2u; p.stagingInFlightMB = 30u;
        p.recycledPerBuffer = 1u; p.recycledCapBytes = 32u * MiB;
        p.ringKeep = 1u; p.allocatorCap = 8u;
        break;
      case MtlMemoryTier::Medium:
        p.shadowCapBytes = 256u * MiB;
        p.budget = 5120u * MiB; p.reportedVramMB = 3072u;
        p.evictManagedTex = p.evictBufferStaging = p.residencyLru = true; p.coldFrames = 600u;
        p.stagingBlocks = 4u; p.stagingInFlightMB = 60u;
        p.recycledPerBuffer = 2u; p.recycledCapBytes = 64u * MiB;
        p.ringKeep = 2u; p.allocatorCap = 12u;
        break;
      case MtlMemoryTier::High:
        p.shadowCapBytes = 384u * MiB;
        p.budget = 8192u * MiB; p.reportedVramMB = 4096u;
        p.evictManagedTex = p.evictBufferStaging = true;
        p.stagingBlocks = 6u; p.stagingInFlightMB = 90u;
        p.recycledPerBuffer = 4u; p.recycledCapBytes = 128u * MiB;
        p.ringKeep = 4u; p.allocatorCap = 16u;
        break;
      case MtlMemoryTier::Ultra:
        p.shadowCapBytes = 512u * MiB;
        p.budget = 16384u * MiB;
        p.evictManagedTex = true;
        break;
      case MtlMemoryTier::Unlimited:
        p.shadowCapBytes = 512u * MiB;
        p.legacy = true;
        p.writeOnlyDirect = false;
        p.writeOnlyDemoteLocks = 0u;
        p.stagingBlocks = 0u;
        break;
    }
    if (autoMemoryTier(physRam) == MtlMemoryTier::Low)
      p.shadowCapBytes = 0u;
    return p;
  }

  // The app profile's staticBuffersDirect (mtl_app_profile.h): static buffers mapped directly,
  // and demoted after as many in-place locks as the default, on a tier that has neither
  // (`unlimited`). The other tiers already have both, so they don't change.
  inline void applyStaticBuffersDirect(MtlMemoryProfile& p) {
    p.writeOnlyDirect = true;
    if (!p.writeOnlyDemoteLocks)
      p.writeOnlyDemoteLocks = MtlMemoryProfile().writeOnlyDemoteLocks;
  }

  // Tier from config/env/RAM, then the app profile's staticBuffersDirect, then explicit
  // overrides (d9mt.* options, D9MT_* env), which win.
  MtlMemoryProfile resolveMemoryProfile(const Config& config, bool staticBuffersDirect);

  // Installed RAM in bytes (GlobalMemoryStatusEx), 0 if unknown.
  uint64_t queryPhysicalRam();

}
