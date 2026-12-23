// Native unit test for the app profile (ADR-0008; no Wine, no Metal):
//   clang++ -std=c++17 -I driver/mtl test/native/app_profile_test.cpp -o /tmp/apt && /tmp/apt
//
// One table of exe paths and D9MT_APP_PROFILE values with the app profile and the override's
// effect each must give. resolveAppProfile must pass it. Stubs that get one rule wrong run through the
// same table and must fail it: a table they passed wouldn't test that rule.
#include "mtl_app_profile.h"

#include <cstdio>
#include <string>

using namespace dxvk;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

using Resolve = AppProfile (*)(const std::string&, const std::string&, AppProfileOverride&);

constexpr AppProfileId G = AppProfileId::Generic, S = AppProfileId::Swtor, W = AppProfileId::Swg;
constexpr AppProfileOverride Unset = AppProfileOverride::Unset, Used = AppProfileOverride::Used,
                             Unknown = AppProfileOverride::Unknown, Legacy = AppProfileOverride::Legacy;

struct Case {
  const char*        exePath;
  const char*        value;   // D9MT_APP_PROFILE, "" = unset
  AppProfileId       id;
  AppProfileOverride how;
};

static const Case kCases[] = {
  // The exe's file name, in any case, under any folder, with either slash.
  { "C:\\Games\\swtor.exe",               "", S, Unset },
  { "C:\\Games\\SWTOR.EXE",               "", S, Unset },
  { "C:\\Games\\Swtor.Exe",               "", S, Unset },
  { "Z:/Users/player/Games/swtor.exe",    "", S, Unset },
  { "swtor.exe",                          "", S, Unset },
  { "C:\\SWTOR\\code_clear.exe",          "", G, Unset },  // the folder's name doesn't count
  { "C:\\Games\\notswtor.exe",            "", G, Unset },
  { "C:\\Games\\swtor.exe.bak",           "", G, Unset },
  { "C:\\Games\\swtor_x.exe",             "", G, Unset },
  { "C:\\Games\\swtor",                   "", G, Unset },
  { "C:\\Games\\swtor.exe\\",             "", G, Unset },
  { "C:\\Games\\SwgClient_r.exe",         "", W, Unset },
  { "C:\\Games\\SWGCLIENT_R.EXE",         "", W, Unset },
  { "C:\\Games\\swgclient_r.exe",         "", W, Unset },
  { "Z:/Users/player/Games/SwgClient_r.exe", "", W, Unset },
  { "SwgClient_r.exe",                    "", W, Unset },
  { "C:\\SwgClient_r\\code_clear.exe",    "", G, Unset },  // the folder's name doesn't count
  { "C:\\Games\\SwgClient.exe",           "", G, Unset },
  { "C:\\Games\\notSwgClient_r.exe",      "", G, Unset },
  { "C:\\Games\\SwgClient_r.exe.bak",     "", G, Unset },
  { "C:\\Games\\SwgClient_r.exe\\",       "", G, Unset },
  { "",                                   "", G, Unset },  // the path couldn't be read
  // The override wins when it names an app profile, in any case.
  { "C:\\Games\\code_clear.exe",     "swtor", S, Used },
  { "C:\\Games\\code_clear.exe",     "SWTOR", S, Used },
  { "C:\\Games\\code_clear.exe",       "swg", W, Used },
  { "C:\\Games\\code_clear.exe",       "SWG", W, Used },
  { "C:\\Games\\code_clear.exe",       "Swg", W, Used },
  { "C:\\Games\\swtor.exe",        "generic", G, Used },
  { "C:\\Games\\swtor.exe",        "Generic", G, Used },
  { "C:\\Games\\swtor.exe",            "swg", W, Used },
  { "C:\\Games\\SwgClient_r.exe",  "generic", G, Used },
  { "C:\\Games\\SwgClient_r.exe",    "swtor", S, Used },
  { "",                              "swtor", S, Used },
  { "",                                "swg", W, Used },
  // Any other value is ignored: the exe decides.
  { "C:\\Games\\swtor.exe",          "bogus", S, Unknown },
  { "C:\\Games\\SwgClient_r.exe",    "bogus", W, Unknown },
  { "C:\\Games\\code_clear.exe",     "bogus", G, Unknown },
  { "C:\\Games\\swtor.exe",         " swtor", S, Unknown },
  { "C:\\Games\\SwgClient_r.exe",     " swg", W, Unknown },
  { "C:\\Games\\code_clear.exe",   "swtor.exe", G, Unknown },
  { "C:\\Games\\code_clear.exe", "swgclient_r.exe", G, Unknown },
  { "C:\\Games\\code_clear.exe",         "1", G, Unknown },
};

// Whether `resolve` gives every case's app profile and override effect; prints the first miss.
static bool passes(const char* name, Resolve resolve) {
  for (const Case& c : kCases) {
    AppProfileOverride how = AppProfileOverride::Used;
    const AppProfile p = resolve(c.exePath, c.value, how);
    if (p.id != c.id || how != c.how) {
      std::printf("%-14s \"%s\" with \"%s\": %s, override %u (want %s, %u)\n", name, c.exePath, c.value,
        appProfileName(p.id), unsigned(how), appProfileName(c.id), unsigned(c.how));
      return false;
    }
  }
  std::printf("%-14s passes all %zu cases\n", name, sizeof(kCases) / sizeof(kCases[0]));
  return true;
}

// The stubs: each gets one rule wrong.
static AppProfile alwaysGeneric(const std::string&, const std::string&, AppProfileOverride& how) {
  how = AppProfileOverride::Unset;
  return AppProfile();
}

static AppProfile caseSensitive(const std::string& path, const std::string& value, AppProfileOverride& how) {
  AppProfile p = resolveAppProfile(path, value, how);
  if (how != AppProfileOverride::Used)
    p.id = appProfileExeName(path) == "swtor.exe" ? S : G;
  return p;
}

static AppProfile substring(const std::string& path, const std::string& value, AppProfileOverride& how) {
  AppProfile p = resolveAppProfile(path, value, how);
  if (how != AppProfileOverride::Used)
    p.id = appProfileLower(path).find("swtor") != std::string::npos ? S : G;
  return p;
}

static AppProfile wholePath(const std::string& path, const std::string& value, AppProfileOverride& how) {
  AppProfile p = resolveAppProfile(path, value, how);
  if (how != AppProfileOverride::Used)
    p.id = appProfileLower(path) == "swtor.exe" ? S : G;
  return p;
}

static AppProfile overrideIgnored(const std::string& path, const std::string&, AppProfileOverride& how) {
  return resolveAppProfile(path, "", how);
}

static AppProfile unknownIsGeneric(const std::string& path, const std::string& value, AppProfileOverride& how) {
  AppProfile p = resolveAppProfile(path, value, how);
  if (how == AppProfileOverride::Unknown)
    p.id = G;
  return p;
}

int main() {
  for (auto id : { G, S, W }) {
    auto profile = appProfileFor(id);
    for (bool* field : { &profile.presentDeadline, &profile.drawVbRange, &profile.csConstants,
                         &profile.csRetryAppend, &profile.csQueueWake, &profile.abUsedMask, &profile.abSkipEqual,
                         &profile.bulkNullTable, &profile.releaseArray }) {
      CHECK(!*field);
      CHECK(applyStrictSwitch(nullptr, *field) == Unset && !*field);
      CHECK(applyStrictSwitch("1", *field) == Used && *field);
      for (auto value : { "", "2", "true", "+1", "01", " 1", "1 ", "0x" })
        CHECK(applyStrictSwitch(value, *field) == Unknown && *field);
      CHECK(applyStrictSwitch("0", *field) == Used && !*field);
    }

    CHECK(!profile.promotion);
    CHECK(applyPromotion(profile, nullptr) == Unset && !profile.promotion);
    CHECK(applyPromotion(profile, "1") == Used && profile.promotion);
    for (auto value : { "", "2", "true", "+1", "01", " 1", "1 ", "0x" })
      CHECK(applyPromotion(profile, value) == Unknown && profile.promotion);
    CHECK(applyPromotion(profile, "0") == Used && !profile.promotion);

    CHECK(applyFrameLead(profile, nullptr) == Unset && profile.limitFrameLead == 0);
    for (auto value : { "1", "2", "3", "0" }) {
      CHECK(applyFrameLead(profile, value) == Used);
      CHECK(profile.limitFrameLead == uint32_t(*value - '0'));
    }
    for (auto value : { "", "4", "-1", "+1", "01", " 2", "3 ", "2x", "4294967297" })
      CHECK(applyFrameLead(profile, value) == Unknown && profile.limitFrameLead == 0);
  }

  CHECK(passes("resolve", resolveAppProfile));

  // Controls: the same table fails each stub.
  CHECK(!passes("always generic", alwaysGeneric));
  CHECK(!passes("case-sensitive", caseSensitive));
  CHECK(!passes("substring", substring));
  CHECK(!passes("whole path", wholePath));
  CHECK(!passes("no override", overrideIgnored));
  CHECK(!passes("unknown=generic", unknownIsGeneric));

  // The names round-trip.
  for (AppProfileId id : { G, S, W }) {
    AppProfileId back = id == G ? S : G;
    CHECK(parseAppProfile(appProfileName(id), back) && back == id);
  }

  // The start-up log line: the exe's file name only, never its folders.
  AppProfileOverride how = Unset;
  AppProfile p = resolveAppProfile("C:\\Users\\player\\Games\\swtor.exe", "", how);
  CHECK(appProfileLogLine(p, "C:\\Users\\player\\Games\\swtor.exe", how)
        == "d9mt: app profile swtor (exe swtor.exe)");
  p = resolveAppProfile("C:\\Users\\player\\Games\\SwgClient_r.exe", "", how);
  CHECK(appProfileLogLine(p, "C:\\Users\\player\\Games\\SwgClient_r.exe", how)
        == "d9mt: app profile swg (exe SwgClient_r.exe)");
  p = resolveAppProfile("C:\\Games\\code_clear.exe", "", how);
  CHECK(appProfileLogLine(p, "C:\\Games\\code_clear.exe", how)
        == "d9mt: app profile generic (exe code_clear.exe)");
  p = resolveAppProfile("C:\\Games\\code_clear.exe", "swtor", how);
  CHECK(appProfileLogLine(p, "C:\\Games\\code_clear.exe", how)
        == "d9mt: app profile swtor (D9MT_APP_PROFILE, exe code_clear.exe)");
  p = resolveAppProfile("C:\\Games\\code_clear.exe", "swg", how);
  CHECK(appProfileLogLine(p, "C:\\Games\\code_clear.exe", how)
        == "d9mt: app profile swg (D9MT_APP_PROFILE, exe code_clear.exe)");
  p = resolveAppProfile("C:\\Games\\code_clear.exe", "bogus", how);
  CHECK(appProfileLogLine(p, "C:\\Games\\code_clear.exe", how)
        == "d9mt: app profile generic (exe code_clear.exe)");
  p = resolveAppProfile("", "", how);
  CHECK(appProfileLogLine(p, "", how) == "d9mt: app profile generic (exe unknown)");

  // Fields: swtor's values, generic's defaults (swg currently keeps generic's defaults), and the
  // resolved app profile carries them.
  CHECK(appProfileFor(S).staticBuffersDirect && !appProfileFor(W).staticBuffersDirect
        && !appProfileFor(G).staticBuffersDirect);
  CHECK(!AppProfile().staticBuffersDirect);
  CHECK(appProfileFor(S).inpassClear && !appProfileFor(W).inpassClear
        && !appProfileFor(G).inpassClear && !AppProfile().inpassClear);
  CHECK(appProfileFor(S).keepPassOverClearVisit && !appProfileFor(W).keepPassOverClearVisit
        && !appProfileFor(G).keepPassOverClearVisit && !AppProfile().keepPassOverClearVisit);
  for (const Case& c : kCases) {
    AppProfileOverride h = Unset;
    const AppProfile r = resolveAppProfile(c.exePath, c.value, h);
    CHECK(r.staticBuffersDirect == (r.id == S));
    CHECK(r.inpassClear == (r.id == S));
    CHECK(r.keepPassOverClearVisit == (r.id == S));
    CHECK(r.psPrefetch == (r.id != S));
    CHECK(r.psIrPrefetch);
    CHECK(r.sceneScale == (r.id == S));
    CHECK(r.flushCap == (r.id == S));
    CHECK(r.frameFlushPacing == (r.id == S));
    CHECK(r.discardDepthAtPresent == (r.id == S));
    CHECK(r.dropUnusedDepthAttachment == (r.id == S));
    CHECK(r.foldDepthResolve == (r.id == S));
    CHECK(r.constUploadAlign16 == (r.id == S));
    CHECK(!r.reorderShadowVisits);
    CHECK(!r.clearVisitCarry);
    CHECK(!r.lowSpin);
    CHECK(!r.presentFoldResolve);
  }
  {
    auto swtor = appProfileFor(S);
    auto generic = appProfileFor(G);
    auto swg = appProfileFor(W);
    CHECK(applyPresentFoldResolve(generic, "1") == Unset && !generic.presentFoldResolve);
    CHECK(applyPresentFoldResolve(swg, "1") == Unset && !swg.presentFoldResolve);
    CHECK(applyPresentFoldResolve(swg, "yes") == Unset && !swg.presentFoldResolve);
    CHECK(applyPresentFoldResolve(swtor, "") == Unset && !swtor.presentFoldResolve);
    CHECK(applyPresentFoldResolve(swtor, "yes") == Unknown && !swtor.presentFoldResolve);
    CHECK(applyPresentFoldResolve(swtor, "1") == Used && swtor.presentFoldResolve);
    CHECK(applyPresentFoldResolve(swtor, "0") == Used && !swtor.presentFoldResolve);
    CHECK(applyLowSpin(generic, "1") == Unset && !generic.lowSpin);
    CHECK(applyLowSpin(swg, "1") == Unset && !swg.lowSpin);
    CHECK(applyLowSpin(swg, "yes") == Unset && !swg.lowSpin);
    CHECK(applyLowSpin(swtor, "") == Unset && !swtor.lowSpin);
    CHECK(applyLowSpin(swtor, "yes") == Unknown && !swtor.lowSpin);
    CHECK(applyLowSpin(swtor, "1") == Used && swtor.lowSpin);
    CHECK(applyLowSpin(swtor, "0") == Used && !swtor.lowSpin);
  }
  CHECK(!appProfileFor(S).reorderShadowVisits && !appProfileFor(W).reorderShadowVisits
        && !appProfileFor(G).reorderShadowVisits && !AppProfile().reorderShadowVisits);
  CHECK(appProfileFor(S).constUploadAlign16 && !appProfileFor(W).constUploadAlign16
        && !appProfileFor(G).constUploadAlign16 && !AppProfile().constUploadAlign16);
  CHECK(appProfileFor(S).sceneScale && !appProfileFor(W).sceneScale
        && !appProfileFor(G).sceneScale && !AppProfile().sceneScale);
  CHECK(appProfileFor(S).flushCap && !appProfileFor(W).flushCap
        && !appProfileFor(G).flushCap && !AppProfile().flushCap);
  CHECK(appProfileFor(S).frameFlushPacing && !appProfileFor(W).frameFlushPacing
        && !appProfileFor(G).frameFlushPacing && !AppProfile().frameFlushPacing);
  CHECK(appProfileFor(S).discardDepthAtPresent && !appProfileFor(W).discardDepthAtPresent
        && !appProfileFor(G).discardDepthAtPresent && !AppProfile().discardDepthAtPresent);
  CHECK(appProfileFor(S).dropUnusedDepthAttachment && !appProfileFor(W).dropUnusedDepthAttachment
        && !appProfileFor(G).dropUnusedDepthAttachment && !AppProfile().dropUnusedDepthAttachment);
  CHECK(appProfileFor(S).foldDepthResolve && !appProfileFor(W).foldDepthResolve
        && !appProfileFor(G).foldDepthResolve && !AppProfile().foldDepthResolve);
  // C5's two fields are the first whose generic value is on; psIrPrefetch keeps it in swtor, and
  // swg keeps both on.
  CHECK(!appProfileFor(S).psPrefetch && appProfileFor(W).psPrefetch
        && appProfileFor(G).psPrefetch && AppProfile().psPrefetch);
  CHECK(appProfileFor(S).psIrPrefetch && appProfileFor(W).psIrPrefetch
        && appProfileFor(G).psIrPrefetch && AppProfile().psIrPrefetch);

  // A field's override: 1 and 0 set it either way on every app profile; empty and anything
  // else leave it.
  for (AppProfileId id : { G, S, W }) {
    const bool def = appProfileFor(id).staticBuffersDirect;
    struct { const char* v; bool want; AppProfileOverride how; } sw[] = {
      { "1", true, Used }, { "0", false, Used }, { "", def, Unset },
      { "true", def, Unknown }, { "on", def, Unknown }, { " 1", def, Unknown }, { "2", def, Unknown },
    };
    for (const auto& s : sw) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileSwitch(s.v, f.staticBuffersDirect) == s.how);
      CHECK(f.staticBuffersDirect == s.want);
      CHECK(f.inpassClear == appProfileFor(id).inpassClear);   // one field's override leaves the others
    }
    const bool defIn = appProfileFor(id).inpassClear;
    for (const auto& s : sw) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileSwitch(s.v, f.inpassClear) == s.how);
      CHECK(f.inpassClear == (s.how == Used ? s.want : defIn));
      CHECK(f.staticBuffersDirect == appProfileFor(id).staticBuffersDirect);
    }
    const bool defVisit = appProfileFor(id).keepPassOverClearVisit;
    for (const auto& s : sw) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileSwitch(s.v, f.keepPassOverClearVisit) == s.how);
      CHECK(f.keepPassOverClearVisit == (s.how == Used ? s.want : defVisit));
      CHECK(f.inpassClear == appProfileFor(id).inpassClear);
      CHECK(f.staticBuffersDirect == appProfileFor(id).staticBuffersDirect);
    }
    const bool defIr = appProfileFor(id).psIrPrefetch;
    for (const auto& s : sw) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileSwitch(s.v, f.psIrPrefetch) == s.how);
      CHECK(f.psIrPrefetch == (s.how == Used ? s.want : defIr));
      CHECK(f.psPrefetch == appProfileFor(id).psPrefetch);
    }

    // D9MT_PS_PREFETCH keeps its meaning from before the app profile: "0" is off, empty is
    // unset, and every other value is on, so a value the other overrides ignore (Unknown) is on
    // here (Legacy) on every app profile.
    const bool defPs = appProfileFor(id).psPrefetch;
    struct { const char* v; bool want; AppProfileOverride how; } ps[] = {
      { "1", true, Used }, { "0", false, Used }, { "", defPs, Unset },
      { "true", true, Legacy }, { "on", true, Legacy }, { " 1", true, Legacy }, { "2", true, Legacy },
      { "no", true, Legacy }, { "00", true, Legacy }, { " 0", true, Legacy },
    };
    for (const auto& s : ps) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileLegacySwitch(s.v, f.psPrefetch) == s.how);
      CHECK(f.psPrefetch == s.want);
      CHECK(f.psIrPrefetch == appProfileFor(id).psIrPrefetch);
      CHECK(f.keepPassOverClearVisit == appProfileFor(id).keepPassOverClearVisit);
    }

    // D9MT_FLUSH_CAP keeps its meaning from before the app profile too: "1" is on, empty is
    // unset, and every other value is off (Legacy with other = false) on every app profile.
    const bool defCap = appProfileFor(id).flushCap;
    struct { const char* v; bool want; AppProfileOverride how; } fc[] = {
      { "1", true, Used }, { "0", false, Used }, { "", defCap, Unset },
      { "true", false, Legacy }, { "on", false, Legacy }, { " 1", false, Legacy }, { "2", false, Legacy },
      { "yes", false, Legacy }, { "11", false, Legacy },
    };
    for (const auto& s : fc) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileLegacySwitch(s.v, f.flushCap, false) == s.how);
      CHECK(f.flushCap == s.want);
      CHECK(f.psPrefetch == appProfileFor(id).psPrefetch);
      CHECK(f.psIrPrefetch == appProfileFor(id).psIrPrefetch);
      CHECK(f.keepPassOverClearVisit == appProfileFor(id).keepPassOverClearVisit);
    }

    // D9MT_DISCARD_DEPTH_AT_PRESENT is new: the plain 0|1 switch.
    const bool defDs = appProfileFor(id).discardDepthAtPresent;
    for (const auto& s : sw) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileSwitch(s.v, f.discardDepthAtPresent) == s.how);
      CHECK(f.discardDepthAtPresent == (s.how == Used ? s.want : defDs));
      CHECK(f.flushCap == appProfileFor(id).flushCap);
      CHECK(f.keepPassOverClearVisit == appProfileFor(id).keepPassOverClearVisit);
    }
    // D9MT_DROP_UNUSED_DEPTH_ATTACHMENT is new: the plain 0|1 switch.
    const bool defDrop = appProfileFor(id).dropUnusedDepthAttachment;
    for (const auto& s : sw) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileSwitch(s.v, f.dropUnusedDepthAttachment) == s.how);
      CHECK(f.dropUnusedDepthAttachment == (s.how == Used ? s.want : defDrop));
      CHECK(f.discardDepthAtPresent == appProfileFor(id).discardDepthAtPresent);
    }

    // D9MT_CONST_UPLOAD_ALIGN16 is new: the plain 0|1 switch.
    const bool defAlign = appProfileFor(id).constUploadAlign16;
    for (const auto& s : sw) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileSwitch(s.v, f.constUploadAlign16) == s.how);
      CHECK(f.constUploadAlign16 == (s.how == Used ? s.want : defAlign));
      CHECK(f.discardDepthAtPresent == appProfileFor(id).discardDepthAtPresent);
      CHECK(f.flushCap == appProfileFor(id).flushCap);
      CHECK(f.dropUnusedDepthAttachment == appProfileFor(id).dropUnusedDepthAttachment);
    }

    CHECK(!appProfileFor(id).clearVisitCarry);
    for (const auto& s : sw) {
      for (bool reorder : { false, true }) {
        AppProfile f = appProfileFor(id);
        f.reorderShadowVisits = reorder;
        CHECK(applyAppProfileSwitch(s.v, f.clearVisitCarry) == s.how);
        CHECK(f.clearVisitCarry == (s.how == Used && s.want));
        CHECK(f.reorderShadowVisits == reorder);
        CHECK(f.keepPassOverClearVisit == appProfileFor(id).keepPassOverClearVisit);
      }
    }
    const bool defReorder = appProfileFor(id).reorderShadowVisits;
    for (const auto& s : sw) {
      AppProfile f = appProfileFor(id);
      CHECK(applyAppProfileSwitch(s.v, f.reorderShadowVisits) == s.how);
      CHECK(f.reorderShadowVisits == (s.how == Used ? s.want : defReorder));
      CHECK(f.constUploadAlign16 == appProfileFor(id).constUploadAlign16);
      CHECK(f.keepPassOverClearVisit == appProfileFor(id).keepPassOverClearVisit);
    }
  }

  // The fields' log line.
  CHECK(appProfileFieldsLine(appProfileFor(W), Unset)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch on, flushCap off, discardDepthAtPresent off, dropUnusedDepthAttachment off,"
           " constUploadAlign16 off, reorderShadowVisits off, clearVisitCarry off");
  AppProfile f = appProfileFor(S);
  CHECK(appProfileFieldsLine(f, Unset)
        == "d9mt: app profile fields: staticBuffersDirect on, inpassClear on, keepPassOverClearVisit on,"
           " psPrefetch off, psIrPrefetch on, flushCap on, discardDepthAtPresent on, dropUnusedDepthAttachment on,"
           " constUploadAlign16 on, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileSwitch("0", f.staticBuffersDirect);
  CHECK(appProfileFieldsLine(f, Used)
        == "d9mt: app profile fields: staticBuffersDirect off (D9MT_STATIC_BUFFERS_DIRECT), inpassClear on,"
           " keepPassOverClearVisit on, psPrefetch off, psIrPrefetch on, flushCap on, discardDepthAtPresent on,"
           " dropUnusedDepthAttachment on, constUploadAlign16 on, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileSwitch("0", f.inpassClear);
  CHECK(appProfileFieldsLine(f, Used, Used)
        == "d9mt: app profile fields: staticBuffersDirect off (D9MT_STATIC_BUFFERS_DIRECT), inpassClear off"
           " (D9MT_INPASS_CLEAR), keepPassOverClearVisit on, psPrefetch off, psIrPrefetch on, flushCap on,"
           " discardDepthAtPresent on, dropUnusedDepthAttachment on, constUploadAlign16 on, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileSwitch("0", f.keepPassOverClearVisit);
  CHECK(appProfileFieldsLine(f, Used, Used, Used)
        == "d9mt: app profile fields: staticBuffersDirect off (D9MT_STATIC_BUFFERS_DIRECT), inpassClear off"
           " (D9MT_INPASS_CLEAR), keepPassOverClearVisit off (D9MT_KEEP_PASS_OVER_CLEAR_VISIT),"
           " psPrefetch off, psIrPrefetch on, flushCap on, discardDepthAtPresent on, dropUnusedDepthAttachment on,"
           " constUploadAlign16 on, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileLegacySwitch("yes", f.psPrefetch);
  CHECK(appProfileFieldsLine(f, Used, Used, Used, Legacy)
        == "d9mt: app profile fields: staticBuffersDirect off (D9MT_STATIC_BUFFERS_DIRECT), inpassClear off"
           " (D9MT_INPASS_CLEAR), keepPassOverClearVisit off (D9MT_KEEP_PASS_OVER_CLEAR_VISIT),"
           " psPrefetch on (D9MT_PS_PREFETCH), psIrPrefetch on, flushCap on, discardDepthAtPresent on,"
           " dropUnusedDepthAttachment on, constUploadAlign16 on, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileSwitch("0", f.psIrPrefetch);
  CHECK(appProfileFieldsLine(f, Unset, Unset, Unset, Used, Used)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on (D9MT_PS_PREFETCH), psIrPrefetch off (D9MT_PS_IR_PREFETCH), flushCap on,"
           " discardDepthAtPresent on, dropUnusedDepthAttachment on, constUploadAlign16 on, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileLegacySwitch("off", f.flushCap, false);
  CHECK(appProfileFieldsLine(f, Unset, Unset, Unset, Unset, Unset, Legacy)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch off, flushCap off (D9MT_FLUSH_CAP), discardDepthAtPresent on,"
           " dropUnusedDepthAttachment on, constUploadAlign16 on, reorderShadowVisits off, clearVisitCarry off");
  CHECK(appProfileFieldsLine(appProfileFor(G), Unknown)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch on, flushCap off, discardDepthAtPresent off, dropUnusedDepthAttachment off,"
           " constUploadAlign16 off, reorderShadowVisits off, clearVisitCarry off");
  CHECK(appProfileFieldsLine(appProfileFor(G), Unset, Unset, Unset, Unknown, Unknown)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch on, flushCap off, discardDepthAtPresent off, dropUnusedDepthAttachment off,"
           " constUploadAlign16 off, reorderShadowVisits off, clearVisitCarry off");
  AppProfile g = appProfileFor(G);
  applyAppProfileLegacySwitch("1", g.flushCap, false);
  CHECK(appProfileFieldsLine(g, Unset, Unset, Unset, Unset, Unset, Used)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch on, flushCap on (D9MT_FLUSH_CAP), discardDepthAtPresent off,"
           " dropUnusedDepthAttachment off, constUploadAlign16 off, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileSwitch("1", g.discardDepthAtPresent);
  CHECK(appProfileFieldsLine(g, Unset, Unset, Unset, Unset, Unset, Unset, Used)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch on, flushCap on, discardDepthAtPresent on (D9MT_DISCARD_DEPTH_AT_PRESENT),"
           " dropUnusedDepthAttachment off, constUploadAlign16 off, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileSwitch("1", g.dropUnusedDepthAttachment);
  CHECK(appProfileFieldsLine(g, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Used)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch on, flushCap on, discardDepthAtPresent on, dropUnusedDepthAttachment on"
           " (D9MT_DROP_UNUSED_DEPTH_ATTACHMENT), constUploadAlign16 off, reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileSwitch("1", g.constUploadAlign16);
  CHECK(appProfileFieldsLine(g, Unset, Unset, Unset, Unset, Unset, Unset, Used, Used, Used)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch on, flushCap on, discardDepthAtPresent on (D9MT_DISCARD_DEPTH_AT_PRESENT),"
           " dropUnusedDepthAttachment on (D9MT_DROP_UNUSED_DEPTH_ATTACHMENT),"
           " constUploadAlign16 on (D9MT_CONST_UPLOAD_ALIGN16), reorderShadowVisits off, clearVisitCarry off");
  applyAppProfileSwitch("1", g.reorderShadowVisits);
  CHECK(appProfileFieldsLine(g, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Used)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch on, flushCap on, discardDepthAtPresent on,"
           " dropUnusedDepthAttachment on, constUploadAlign16 on, reorderShadowVisits on (D9MT_REORDER_SHADOW_VISITS), clearVisitCarry off");
  applyAppProfileSwitch("1", g.clearVisitCarry);
  CHECK(appProfileFieldsLine(g, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Used, Used)
        .find("clearVisitCarry on (D9MT_CLEAR_VISIT_CARRY)") != std::string::npos);
  applyAppProfileSwitch("0", f.constUploadAlign16);
  CHECK(appProfileFieldsLine(f, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Unset, Used)
        == "d9mt: app profile fields: staticBuffersDirect off, inpassClear off, keepPassOverClearVisit off,"
           " psPrefetch on, psIrPrefetch off, flushCap off, discardDepthAtPresent on, dropUnusedDepthAttachment on,"
           " constUploadAlign16 off (D9MT_CONST_UPLOAD_ALIGN16), reorderShadowVisits off, clearVisitCarry off");

  if (g_fail)
    return 1;
  std::printf("ok\n");
  return 0;
}
