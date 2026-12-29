// Native unit test for the numbers in D9MT_COMPILE_THREADS, D9MT_BG_FPS(_MINIMIZED) and
// D9MT_MEMSTATS, through the driver's own reads of them (env_parsing_extract.py cuts out the ones in
// files that need Windows).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>

#include "d3d9_present_pacing.h"
#include "mtl_memory_profile.h"

static int g_fail = 0;

static void check(const char* name, const std::string& value, uint32_t got, uint32_t want) {
  const bool ok = got == want;
  std::printf("%s %s=\"%s\": %u%s\n", ok ? "PASS" : "FAIL", name, value.c_str(), got,
    ok ? "" : (", want " + std::to_string(want)).c_str());
  g_fail += !ok;
}

static std::string g_env;

namespace dxvk {
  struct thread { static uint32_t hardware_concurrency() { return 12u; } };
  struct Logger { static void info(const std::string&) { } };
  namespace env { static std::string getEnvVar(const char*) { return g_env; } }
  namespace str { template<typename... T> std::string format(const T&...) { return { }; } }

  class Config {
  public:
    template<typename T> T getOption(const char*, T fallback) const { return fallback; }
  };

#include "compile_threads.inc"

  static uint32_t memStats() {
    const Config config;
    MtlMemoryProfile p;
#include "memstats.inc"
    return p.statsInterval;
  }
}

using namespace dxvk;

struct Case { const char* value; uint32_t want; };

int main() {
  constexpr uint32_t Max = 4294967295u;

  for (const Case& c : std::initializer_list<Case>{
      // no number: the default, min(4, 12 / 2)
      { "", 4u }, { " ", 4u }, { "+", 4u }, { "abc", 4u }, { "12abc", 4u }, { "1 2", 4u }, { "1.5", 4u },
      { "-1", 4u }, { "-4294967295", 4u },
      { "0", 0u }, { "1", 1u }, { "8", 8u }, { "010", 10u }, { "+3", 3u }, { " 3 ", 3u }, { "256", 256u },
      { "257", 256u }, { "4294967296", 256u }, { "99999999999999999999", 256u } }) {
    g_env = c.value;
    check("D9MT_COMPILE_THREADS", c.value, compileThreadCount(), c.want);
  }

  for (const Case& c : std::initializer_list<Case>{
      { "", 30u }, { "abc", 30u }, { "12abc", 30u }, { "-1", 30u },
      { "0", 0u }, { "5", 5u }, { "2000", 2000u }, { "4294967295", Max },
      { "4294967296", Max }, { "99999999999999999999", Max } })
    check("D9MT_BG_FPS", c.value, pacing::backgroundFps(c.value, "", false).hidden, c.want);

  for (const Case& c : std::initializer_list<Case>{
      { "", 10u }, { "abc", 10u }, { "12abc", 10u }, { "-1", 10u },
      { "0", 30u }, { "5", 5u }, { "4294967296", 30u } })
    check("D9MT_BG_FPS_MINIMIZED", c.value, pacing::backgroundFps("", c.value, false).minimized, c.want);

  for (const Case& c : std::initializer_list<Case>{
      { "", 0u }, { "abc", 0u }, { "12abc", 0u }, { "-1", 0u }, { "0", 0u }, { "false", 0u },
      { "1", 256u }, { "true", 256u }, { "15", 256u }, { "16", 16u }, { "300", 300u },
      { "4294967296", Max } }) {
    g_env = c.value;
    check("D9MT_MEMSTATS", c.value, memStats(), c.want);
  }

  std::printf("env_parsing_test: %s\n", g_fail ? "FAIL" : "ok");
  return g_fail ? 1 : 0;
}
