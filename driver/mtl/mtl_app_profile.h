#pragma once

// The app profile (ADR-0008, ADR-0010, D9MT_APP_PROFILE in docs/configuration.md): which game's
// tuning d9mt applies. The game's exe selects it: swtor.exe gets `swtor`, swgclient_r.exe gets
// `swg`, every other exe `generic`. A game-specific change adds its field to AppProfile, with the
// generic value as the default, sets per-profile values in appProfileFor, and gets a
// D9MT_<FIELD>=0|1 override of its own (applyAppProfileSwitch), so an A/B is one binary with the
// field toggled.
//
// Header-only and dependency-free so the exe match and the override are unit-tested natively
// (test/native/app_profile_test.cpp). MtlInstance reads the exe path and the variable once, at
// Direct3DCreate9 (mtl_device_stub.cpp), and logs the choice.

#include <cstdint>
#include <string>

namespace dxvk {

  enum class AppProfileId : uint32_t { Generic, Swtor, Swg };

  // What D9MT_APP_PROFILE, or a field's D9MT_<FIELD>, did: unset or empty, chose the app profile
  // (set the field), or named none (ignored). Legacy: a value other than 0 or 1 that a field reads
  // as the variable read it before it was a field (D9MT_PS_PREFETCH as 1, D9MT_FLUSH_CAP as 0).
  enum class AppProfileOverride : uint32_t { Unset, Used, Unknown, Legacy };

  struct AppProfile {
    AppProfileId id = AppProfileId::Generic;
    // Static buffers (DEFAULT pool, WRITEONLY without DYNAMIC) mapped directly on every memory
    // profile, demoted to staging after the same in-place locks as below 64 GB of RAM: the
    // `unlimited` memory profile otherwise puts them on the staging path
    // (applyStaticBuffersDirect, mtl_memory_profile.h). swtor: on; swg/generic: off. D9MT_STATIC_BUFFERS_DIRECT.
    bool staticBuffersDirect = false;
    // A part-surface depth/stencil clear of the open pass's own depth-stencil attachment is drawn
    // inside that pass instead of ending it (#129). swtor: on; swg/generic: off. D9MT_INPASS_CLEAR.
    bool inpassClear = false;
    // A pass whose targets are switched for other targets that only get cleared, then switched
    // back, stays open across that visit instead of being stored and loaded again (C2).
    // swtor: on; swg/generic: off. D9MT_KEEP_PASS_OVER_CLEAR_VISIT.
    bool keepPassOverClearVisit = false;
    // A pixel shader's stand-alone function (its AIR lookup or compile and its MTLLibrary) is
    // queued when the shader is created, as a vertex shader's always is. Off, it is made when a
    // draw (or the state cache's prewarm) first asks for it (C5). swtor: off; swg/generic: on.
    // D9MT_PS_PREFETCH.
    bool psPrefetch = true;
    // A pixel shader's Phase A (SM3 to IR) is queued when the shader is created. Off, and with
    // psPrefetch off, it runs when a function of the shader is first asked for (C5), and a
    // session's first draws of new pixel shaders wait for it (measured in C5's pull request).
    // swtor/swg/generic: on. For A/Bs: D9MT_PS_IR_PREFETCH.
    bool psIrPrefetch = true;
    // The flush cap: heuristic flushes stop at strong hints, so weak ones (a full CS chunk,
    // SetDepthStencilSurface, a DONOTWAIT poll, ...) no longer submit a command buffer mid-frame
    // (GetMaxFlushType, #143). swtor: on; swg/generic: off. D9MT_FLUSH_CAP.
    bool flushCap = false;
    // At most one SetRenderTarget(0) hint submits per Present, and EndScene's doesn't (FlushPacer,
    // d3d9_flush_pacing.h). swtor: on; swg/generic: off. No override.
    bool frameFlushPacing = false;
    bool sceneScale = false;
    // The implicit depth-stencil is discarded at EndScene and Present, as D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL
    // makes it at Present, while the game clears all of it first in every frame (DsDiscardGuard,
    // d3d9_ds_discard.h; C7). swtor: on; swg/generic: off. D9MT_DISCARD_DEPTH_AT_PRESENT.
    bool discardDepthAtPresent = false;
    // A render pass none of whose draws tests or writes depth or stencil (and that clears neither,
    // counts no occlusion query and has no pixel shader writing depth) leaves its depth-stencil out:
    // no load, no store, memory keeps what the last pass stored (C8). swtor: on; swg/generic: off.
    // D9MT_DROP_UNUSED_DEPTH_ATTACHMENT.
    bool dropUnusedDepthAttachment = false;
    // An MSAA depth-stencil resolve of the open pass's whole depth-stencil becomes that pass's store
    // action, as a colour resolve's does, instead of ending the pass and loading every sample again
    // (attachDepthResolve). swtor: on; swg/generic: off. No override.
    bool foldDepthResolve = false;
    // Shader constants (the static and dynamically indexed constant buffers) and the spec data are
    // packed in their rings at 16 bytes, the alignment of the float4 the shaders read, instead of
    // 256 (D3D9ConstantBuffer::DetermineAlignment; C10). swtor: on; swg/generic: off.
    // D9MT_CONST_UPLOAD_ALIGN16.
    bool constUploadAlign16 = false;
    // Drawing shadow visits to a sampled depth-stencil texture are reordered ahead of the open
    // scene pass with lazy shadow-map backing renaming at first draw (C11). Default-off until
    // hardware gates and 8 GB memory/A/B verification decide the swtor default.
    // D9MT_REORDER_SHADOW_VISITS.
    bool reorderShadowVisits = false;
    bool clearVisitCarry = false;
    bool lowSpin = false;
    bool presentFoldResolve = false;
    bool promotion = false;
    bool presentDeadline = false;
    bool drawVbRange = false;
    bool csConstants = false;
    bool csRetryAppend = false;
    bool csQueueWake = false;
    bool abUsedMask = false;
    bool abSkipEqual = false;
    bool bulkNullTable = false;
    bool releaseArray = false;
    uint32_t limitFrameLead = 0;
  };

  // The fields' values of an app profile. Swg starts at Generic's defaults; a field changes there
  // only with a fix proven on SWGL (ADR-0010).
  inline AppProfile appProfileFor(AppProfileId id) {
    const bool swtor = id == AppProfileId::Swtor;
    AppProfile p;
    p.id = id;
    p.staticBuffersDirect = swtor;
    p.inpassClear         = swtor;
    p.keepPassOverClearVisit = swtor;
    p.psPrefetch          = !swtor;
    p.psIrPrefetch        = true;
    p.sceneScale          = swtor;
    p.flushCap            = swtor;
    p.frameFlushPacing    = swtor;
    p.discardDepthAtPresent = swtor;
    p.dropUnusedDepthAttachment = swtor;
    p.foldDepthResolve    = swtor;
    p.constUploadAlign16  = swtor;
    p.reorderShadowVisits = false;
    return p;
  }

  // A field's D9MT_<FIELD> override: "1" sets it, "0" clears it, empty is unset, anything else is
  // ignored (Unknown) and the app profile's value stays.
  inline AppProfileOverride applyAppProfileSwitch(const std::string& value, bool& field) {
    if (value.empty())
      return AppProfileOverride::Unset;
    if (value != "0" && value != "1")
      return AppProfileOverride::Unknown;
    field = value == "1";
    return AppProfileOverride::Used;
  }

  inline AppProfileOverride applyPresentFoldResolve(AppProfile& profile, const std::string& value) {
    return profile.id == AppProfileId::Swtor
      ? applyAppProfileSwitch(value, profile.presentFoldResolve)
      : AppProfileOverride::Unset;
  }

  inline AppProfileOverride applyStrictSwitch(const char* value, bool& field) {
    if (!value)
      return AppProfileOverride::Unset;
    if (!*value)
      return AppProfileOverride::Unknown;
    return applyAppProfileSwitch(value, field);
  }

  inline AppProfileOverride applyPromotion(AppProfile& profile, const char* value) {
    return applyStrictSwitch(value, profile.promotion);
  }

  inline AppProfileOverride applyFrameLead(AppProfile& profile, const char* value) {
    if (!value)
      return AppProfileOverride::Unset;
    if (*value < '0' || *value > '3' || value[1])
      return AppProfileOverride::Unknown;
    profile.limitFrameLead = uint32_t(*value - '0');
    return AppProfileOverride::Used;
  }

  inline AppProfileOverride applyLowSpin(AppProfile& profile, const std::string& value) {
    return profile.id == AppProfileId::Swtor
      ? applyAppProfileSwitch(value, profile.lowSpin)
      : AppProfileOverride::Unset;
  }

  // A variable that predates the app profile: "0" clears the field, "1" sets it, empty is unset,
  // and any other value gives `other`, what the variable read it as before (Legacy).
  // D9MT_PS_PREFETCH read any value but "0" as on (other = true); D9MT_FLUSH_CAP read any value
  // but "1" as off (other = false).
  inline AppProfileOverride applyAppProfileLegacySwitch(const std::string& value, bool& field,
                                                        bool other = true) {
    if (value.empty())
      return AppProfileOverride::Unset;
    field = value == "0" ? false : value == "1" ? true : other;
    return value == "0" || value == "1" ? AppProfileOverride::Used : AppProfileOverride::Legacy;
  }

  inline const char* appProfileName(AppProfileId id) {
    switch (id) {
      case AppProfileId::Swtor: return "swtor";
      case AppProfileId::Swg:   return "swg";
      case AppProfileId::Generic:
      default:                  return "generic";
    }
  }

  inline std::string appProfileLower(std::string s) {
    for (char& c : s)
      c = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
    return s;
  }

  // The file name of an exe path: what follows the last '\' or '/'. Empty for an empty path.
  inline std::string appProfileExeName(const std::string& exePath) {
    const size_t n = exePath.find_last_of("\\/");
    return n == std::string::npos ? exePath : exePath.substr(n + 1);
  }

  // The app profile an exe selects: swtor for swtor.exe, swg for swgclient_r.exe (both in any
  // case), generic for any other name and for an empty path (the exe's path couldn't be read).
  inline AppProfileId appProfileForExe(const std::string& exePath) {
    const std::string exe = appProfileLower(appProfileExeName(exePath));
    if (exe == "swtor.exe")       return AppProfileId::Swtor;
    if (exe == "swgclient_r.exe") return AppProfileId::Swg;
    return AppProfileId::Generic;
  }

  // D9MT_APP_PROFILE's value: `generic`, `swtor` or `swg` in any case. Anything else: false.
  inline bool parseAppProfile(const std::string& value, AppProfileId& id) {
    const std::string s = appProfileLower(value);
    if (s == "generic")    id = AppProfileId::Generic;
    else if (s == "swtor") id = AppProfileId::Swtor;
    else if (s == "swg")   id = AppProfileId::Swg;
    else                   return false;
    return true;
  }

  // The override when it names an app profile, otherwise the exe's. An empty value is unset; any
  // other value that names no app profile is ignored and reported in `how`.
  inline AppProfile resolveAppProfile(const std::string& exePath, const std::string& value,
                                      AppProfileOverride& how) {
    AppProfileId id = appProfileForExe(exePath);
    how = AppProfileOverride::Unset;
    if (!value.empty())
      how = parseAppProfile(value, id) ? AppProfileOverride::Used : AppProfileOverride::Unknown;
    return appProfileFor(id);
  }

  // The start-up log line: `d9mt: app profile swtor (exe swtor.exe)`, with `D9MT_APP_PROFILE, `
  // before `exe` when the override chose it. Only the exe's file name: the rest of the path can
  // hold the player's user name.
  inline std::string appProfileLogLine(const AppProfile& p, const std::string& exePath,
                                       AppProfileOverride how) {
    const std::string exe = appProfileExeName(exePath);
    return std::string("d9mt: app profile ") + appProfileName(p.id) + " ("
      + (how == AppProfileOverride::Used ? "D9MT_APP_PROFILE, " : "")
      + "exe " + (exe.empty() ? "unknown" : exe) + ")";
  }

  // The fields' log line: `d9mt: app profile fields: staticBuffersDirect on, inpassClear on,
  // keepPassOverClearVisit on, psPrefetch off, psIrPrefetch on, flushCap on, discardDepthAtPresent on,
  // dropUnusedDepthAttachment on, constUploadAlign16 on, reorderShadowVisits off`, with
  // ` (D9MT_<FIELD>)` after a value its override set.
  inline std::string appProfileFieldsLine(const AppProfile& p, AppProfileOverride staticBuffersDirect,
                                          AppProfileOverride inpassClear = AppProfileOverride::Unset,
                                          AppProfileOverride keepPassOverClearVisit = AppProfileOverride::Unset,
                                          AppProfileOverride psPrefetch = AppProfileOverride::Unset,
                                          AppProfileOverride psIrPrefetch = AppProfileOverride::Unset,
                                          AppProfileOverride flushCap = AppProfileOverride::Unset,
                                          AppProfileOverride discardDepthAtPresent = AppProfileOverride::Unset,
                                          AppProfileOverride dropUnusedDepthAttachment = AppProfileOverride::Unset,
                                          AppProfileOverride constUploadAlign16 = AppProfileOverride::Unset,
                                          AppProfileOverride reorderShadowVisits = AppProfileOverride::Unset,
                                          AppProfileOverride clearVisitCarry = AppProfileOverride::Unset) {
    auto set = [] (AppProfileOverride how) {
      return how == AppProfileOverride::Used || how == AppProfileOverride::Legacy;
    };
    return std::string("d9mt: app profile fields: staticBuffersDirect ")
      + (p.staticBuffersDirect ? "on" : "off")
      + (set(staticBuffersDirect) ? " (D9MT_STATIC_BUFFERS_DIRECT)" : "")
      + ", inpassClear " + (p.inpassClear ? "on" : "off")
      + (set(inpassClear) ? " (D9MT_INPASS_CLEAR)" : "")
      + ", keepPassOverClearVisit " + (p.keepPassOverClearVisit ? "on" : "off")
      + (set(keepPassOverClearVisit) ? " (D9MT_KEEP_PASS_OVER_CLEAR_VISIT)" : "")
      + ", psPrefetch " + (p.psPrefetch ? "on" : "off")
      + (set(psPrefetch) ? " (D9MT_PS_PREFETCH)" : "")
      + ", psIrPrefetch " + (p.psIrPrefetch ? "on" : "off")
      + (set(psIrPrefetch) ? " (D9MT_PS_IR_PREFETCH)" : "")
      + ", flushCap " + (p.flushCap ? "on" : "off")
      + (set(flushCap) ? " (D9MT_FLUSH_CAP)" : "")
      + ", discardDepthAtPresent " + (p.discardDepthAtPresent ? "on" : "off")
      + (set(discardDepthAtPresent) ? " (D9MT_DISCARD_DEPTH_AT_PRESENT)" : "")
      + ", dropUnusedDepthAttachment " + (p.dropUnusedDepthAttachment ? "on" : "off")
      + (set(dropUnusedDepthAttachment) ? " (D9MT_DROP_UNUSED_DEPTH_ATTACHMENT)" : "")
      + ", constUploadAlign16 " + (p.constUploadAlign16 ? "on" : "off")
      + (set(constUploadAlign16) ? " (D9MT_CONST_UPLOAD_ALIGN16)" : "")
      + ", reorderShadowVisits " + (p.reorderShadowVisits ? "on" : "off")
      + (set(reorderShadowVisits) ? " (D9MT_REORDER_SHADOW_VISITS)" : "")
      + ", clearVisitCarry " + (p.clearVisitCarry ? "on" : "off")
      + (set(clearVisitCarry) ? " (D9MT_CLEAR_VISIT_CARRY)" : "");
  }

}
