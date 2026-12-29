#pragma once

// The app profile (ADR-0008, ADR-0010, D9MT_APP_PROFILE in docs/configuration.md): which game's
// tuning d9mt applies. The game's exe selects it: swtor.exe gets `swtor`, swgclient_r.exe gets
// `swg`, every other exe `generic`. A game-specific change adds its field to AppProfile, with the
// generic value as the default and sets per-profile values in appProfileFor. A field has no variable
// of its own.
//
// Header-only and dependency-free so the exe match and the override are unit-tested natively
// (test/native/app_profile_test.cpp). MtlInstance reads the exe path and the variable once, at
// Direct3DCreate9 (mtl_device_stub.cpp), and logs the choice.

#include <cstdint>
#include <string>

namespace dxvk {

  enum class AppProfileId : uint32_t { Generic, Swtor, Swg };

  // What D9MT_APP_PROFILE did: unset or empty, chose the app profile, or named none (ignored).
  enum class AppProfileOverride : uint32_t { Unset, Used, Unknown };

  struct AppProfile {
    AppProfileId id = AppProfileId::Generic;
    // Static buffers (DEFAULT pool, WRITEONLY without DYNAMIC) mapped directly on every memory
    // profile, demoted to staging after the same in-place locks as below 64 GB of RAM: the
    // `unlimited` memory profile otherwise puts them on the staging path
    // (applyStaticBuffersDirect, mtl_memory_profile.h). swtor: on; swg/generic: off.
    bool staticBuffersDirect = false;
    // A part-surface depth/stencil clear of the open pass's own depth-stencil attachment is drawn
    // inside that pass instead of ending it (#129). swtor/swg: on; generic: off.
    bool inpassClear = false;
    // A pass whose targets are switched for other targets that only get cleared, then switched
    // back, stays open across that visit instead of being stored and loaded again (C2).
    // swtor: on; swg/generic: off.
    bool keepPassOverClearVisit = false;
    // A pixel shader's stand-alone function (its AIR lookup or compile and its MTLLibrary) is
    // queued when the shader is created, as a vertex shader's always is. Off, it is made when a
    // draw (or the state cache's prewarm) first asks for it (C5). swtor: off; swg/generic: on.
    bool psPrefetch = true;
    // A pixel shader's Phase A (SM3 to IR) is queued when the shader is created. Off, and with
    // psPrefetch off, it runs when a function of the shader is first asked for (C5), and a
    // session's first draws of new pixel shaders wait for it (measured in C5's pull request).
    // swtor/swg/generic: on.
    bool psIrPrefetch = true;
    // The flush cap: heuristic flushes stop at strong hints, so weak ones (a full CS chunk,
    // SetDepthStencilSurface, a DONOTWAIT poll, ...) no longer submit a command buffer mid-frame
    // (GetMaxFlushType, #143). swtor: on; swg/generic: off.
    bool flushCap = false;
    // At most one SetRenderTarget(0) hint submits per Present, and EndScene's doesn't (FlushPacer,
    // d3d9_flush_pacing.h). swtor: on; swg/generic: off.
    bool frameFlushPacing = false;
    bool sceneScale = false;
    // The implicit depth-stencil is discarded at EndScene and Present, as D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL
    // makes it at Present, while the game clears all of it first in every frame (DsDiscardGuard,
    // d3d9_ds_discard.h; C7). swtor: on; swg/generic: off.
    bool discardDepthAtPresent = false;
    // A render pass none of whose draws tests or writes depth or stencil (and that clears neither,
    // counts no occlusion query and has no pixel shader writing depth) leaves its depth-stencil out:
    // no load, no store, memory keeps what the last pass stored (C8). swtor: on; swg/generic: off.
    bool dropUnusedDepthAttachment = false;
    // An MSAA depth-stencil resolve of the open pass's whole depth-stencil becomes that pass's store
    // action, as a colour resolve's does, instead of ending the pass and loading every sample again
    // (attachDepthResolve). swtor: on; swg/generic: off.
    bool foldDepthResolve = false;
    // Shader constants (the static and dynamically indexed constant buffers) and the spec data are
    // packed in their rings at 16 bytes, the alignment of the float4 the shaders read, instead of
    // 256 (D3D9ConstantBuffer::DetermineAlignment; C10). swtor: on; swg/generic: off.
    bool constUploadAlign16 = false;
    // A per-vertex stream's stride goes to Metal with the buffer's bind instead of into the pipeline,
    // so draws that differ only in it share one PSO and one state cache entry (psoDynamicStride,
    // mtl_pso_key.h). swtor: on; swg/generic: off.
    bool dynamicVertexStride = false;
    // A frame whose drawable is late waits for the GPU: on past the drawable timeout while the GPU
    // works through what was submitted, and before its latency signal once as many skipped frames as
    // the frame latency are unfinished (MtlPresenter::boundSkippedFrames). Off, skipped frames pile up
    // on a GPU that is slower than the display. swtor: on; swg/generic: off.
    bool lateDrawableBackpressure = false;
    // A part-surface depth/stencil clear on targets nothing has drawn to yet waits for the next draw
    // into the image or the next reader of it, and is dropped when a later clear covers it first. A
    // visit that only makes such clears then leaves the open pass open (keepPassOverClearVisit).
    // Needs inpassClear. swtor: on; swg/generic: off.
    bool deferRectClears = false;
    // A whole-surface copy or resolve of the open pass's colour target waits for the next draw. A draw
    // that samples the copy gets it first; one that draws over the source without sampling it drops
    // the copy, once earlier copies to that image went unread (settleHeldCopy). swtor: on; swg/generic: off.
    bool skipUnreadCopy = false;
    // With vsync and a full queue, a Present that would return early is held until one refresh after
    // the last return (HandOut, d3d9_present_pacing.h). swtor: on; swg/generic: off.
    bool evenHandOut = false;
    // One frame in flight instead of two on a display of up to 75 Hz, unless d3d9.maxFrameLatency is
    // set (frameLatency, d3d9_present_pacing.h). swtor: on; swg/generic: off.
    bool lowHzLatencyOne = false;
    // A hidden window runs at 10 fps instead of 30, and a minimized one sleeps once per frame, without
    // a spin, as a hidden one does. swtor: on; swg/generic: off.
    bool slowBackground = false;
    // Pixel shaders are compiled without Fetch4 (D3DSAMP_MIPMAPLODBIAS = 'GET4'), whose gather and
    // size queries every texture read otherwise carries behind a run-time check. A game that sets
    // GET4 then gets a plain sample. swtor: on; swg/generic: off.
    bool noFetch4 = false;
  };

  // The fields' values of an app profile. Swg starts at Generic's defaults; a field changes there
  // only with a fix proven on SWGL (ADR-0010).
  inline AppProfile appProfileFor(AppProfileId id) {
    const bool swtor = id == AppProfileId::Swtor;
    AppProfile p;
    p.id = id;
    p.staticBuffersDirect = swtor;
    p.inpassClear         = swtor || id == AppProfileId::Swg;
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
    p.dynamicVertexStride = swtor;
    p.lateDrawableBackpressure = swtor;
    p.deferRectClears     = swtor;
    p.skipUnreadCopy      = swtor;
    p.evenHandOut         = swtor;
    p.lowHzLatencyOne     = swtor;
    p.slowBackground      = swtor;
    p.noFetch4            = swtor;
    return p;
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

  // The fields' log line: `d9mt: app profile fields: staticBuffersDirect on, inpassClear on, ...`.
  inline std::string appProfileFieldsLine(const AppProfile& p) {
    const struct { const char* name; bool on; } fields[] = {
      { "staticBuffersDirect",       p.staticBuffersDirect },
      { "inpassClear",               p.inpassClear },
      { "keepPassOverClearVisit",    p.keepPassOverClearVisit },
      { "psPrefetch",                p.psPrefetch },
      { "psIrPrefetch",              p.psIrPrefetch },
      { "flushCap",                  p.flushCap },
      { "discardDepthAtPresent",     p.discardDepthAtPresent },
      { "dropUnusedDepthAttachment", p.dropUnusedDepthAttachment },
      { "constUploadAlign16",        p.constUploadAlign16 },
      { "frameFlushPacing",          p.frameFlushPacing },
      { "sceneScale",                p.sceneScale },
      { "foldDepthResolve",          p.foldDepthResolve },
      { "dynamicVertexStride",       p.dynamicVertexStride },
      { "lateDrawableBackpressure",  p.lateDrawableBackpressure },
      { "deferRectClears",           p.deferRectClears },
      { "skipUnreadCopy",            p.skipUnreadCopy },
      { "evenHandOut",               p.evenHandOut },
      { "lowHzLatencyOne",           p.lowHzLatencyOne },
      { "slowBackground",            p.slowBackground },
      { "noFetch4",                  p.noFetch4 },
    };
    std::string line = "d9mt: app profile fields:";
    const char* separator = " ";
    for (const auto& field : fields) {
      line += std::string(separator) + field.name + (field.on ? " on" : " off");
      separator = ", ";
    }
    return line;
  }

}
