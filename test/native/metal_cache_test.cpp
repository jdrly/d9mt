#include "metal_cache.h"
#include "mtl_cache_path.h"

#include <cstdio>
#include <string>
#include <sys/wait.h>

using dxvk::backend::metalShaderCachePath;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static constexpr off_t Threshold = 768 * 1024;

struct Scratch {
  std::string root;

  Scratch() {
    char path[] = "/tmp/d9mt-metal-cache-XXXXXX";
    if (!mkdtemp(path))
      std::abort();
    root = path;
    dir("cache");
  }

  ~Scratch() { metal_cache_remove_at(AT_FDCWD, root.c_str(), 0u); }

  std::string at(const std::string& name) const { return root + "/" + name; }
  void dir(const std::string& name) const { CHECK(!mkdir(at(name).c_str(), 0755)); }
  void link(const std::string& target, const std::string& name) const {
    CHECK(!symlink(at(target).c_str(), at(name).c_str()));
  }
  void file(const std::string& name, off_t size) const {
    const int fd = open(at(name).c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    CHECK(fd >= 0 && !ftruncate(fd, size));
    close(fd);
  }
  void usage(off_t size) const {
    dir("cache/archiveUsage.db");
    file("cache/archiveUsage.db/data.mdb", size);
    file("cache/archiveUsage.db/lock.mdb", 8192);
  }
  bool has(const std::string& name) const {
    struct stat st;
    return !lstat(at(name).c_str(), &st);
  }
};

static int openFds() {
  int count = 0;
  for (int fd = 0; fd < 256; fd++)
    count += fcntl(fd, F_GETFD) != -1;
  return count;
}

static void testPath() {
  CHECK(metalShaderCachePath("swtor.exe") == "d9mt/swtor.exe/com.apple.metal");
  CHECK(metalShaderCachePath("C:\\Games\\My Game.exe") == "d9mt/My Game.exe/com.apple.metal");
  CHECK(metalShaderCachePath("../../other/game.exe") == "d9mt/game.exe/com.apple.metal");
  for (const char* bad : { "", ".", "..", "games/", "games\\..", "a\nb.exe", "a\x7f.exe" })
    CHECK(metalShaderCachePath(bad) == "d9mt/default/com.apple.metal");
  CHECK(metalShaderCachePath(std::string("a\0b", 3u)) == "d9mt/default/com.apple.metal");
}

// Metal's rule: the first path a process sets or reads stays.
struct FakeMetal {
  std::string path;
  int calls = 0;
  void useDevice() { if (path.empty()) path = "com.apple.metal"; }
  bool set(const std::string& wanted) {
    calls++;
    if (path.empty())
      path = wanted;
    return path == wanted;
  }
};

static void testSetAtLoad() {
  using dxvk::backend::MetalCacheResult;
  const std::string own = "d9mt/swtor.exe/com.apple.metal";
  const auto run = [] (FakeMetal& metal, const char* useDefault) {
    return dxvk::backend::setMetalShaderCache(useDefault, "swtor.exe",
      [&metal] (const std::string& path) { return metal.set(path); });
  };
  const auto line = [] (MetalCacheResult r) { return dxvk::backend::metalShaderCacheLine(r, "swtor.exe"); };

  for (const char* value : { "", "0", "yes" }) {
    FakeMetal metal;
    CHECK(run(metal, value) == MetalCacheResult::Set);   // at load, before the process uses Metal
    metal.useDevice();
    CHECK(metal.path == own);
  }

  // Control, the order before DllMain set it: a display refresh reached Metal before CreateDevice.
  FakeMetal late;
  late.useDevice();
  CHECK(run(late, "") == MetalCacheResult::Unchanged);
  CHECK(late.path == "com.apple.metal");

  FakeMetal off;
  CHECK(run(off, "1") == MetalCacheResult::Default);
  CHECK(off.calls == 0 && off.path.empty());

  CHECK(line(MetalCacheResult::Set) == "D9MT: Metal shader cache: " + own);
  CHECK(line(MetalCacheResult::Default)
    == "D9MT: Metal shader cache: the system default (D9MT_USE_DEFAULT_METAL_CACHE=1)");
  CHECK(line(MetalCacheResult::Unchanged)
    == "D9MT: Metal shader cache: unchanged (another driver set one, or Metal kept the system default)");
  CHECK(line(MetalCacheResult::NotRun) == "D9MT: Metal shader cache: unchanged (not set when d3d9.dll loaded)");
}

static void testThreshold() {
  for (const off_t size : { Threshold - 1, Threshold }) {
    Scratch s;
    s.usage(size);
    const int before = openFds();
    metal_cache cache;
    CHECK(metal_cache_open(s.at("cache").c_str(), &cache));
    CHECK(s.has("cache/archiveUsage.db/data.mdb") == (size < Threshold));
    CHECK(s.has("cache/archiveUsage.db") == (size < Threshold));
    CHECK(cache.trimmed == (size < Threshold ? 0 : size));
    metal_cache_finish(&cache);
    close(cache.lock);
    CHECK(openFds() == before);
  }
}

static void testLiveProcessKeepsCache() {
  Scratch s;
  metal_cache live;
  CHECK(metal_cache_open(s.at("cache").c_str(), &live));
  metal_cache_finish(&live);
  s.usage(Threshold);
  s.dir("cache/gpuarchiver-000001");

  const auto startAnother = [&s] {
    const pid_t pid = fork();
    if (!pid) {
      alarm(30);
      metal_cache cache;
      const bool opened = metal_cache_open(s.at("cache").c_str(), &cache);
      if (opened)
        metal_cache_finish(&cache);
      _exit(opened ? 0 : 1);
    }
    int status = -1;
    CHECK(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0);
  };
  const int other = open(s.at("cache/d9mt.lock").c_str(), O_RDWR | O_CLOEXEC);
  CHECK(!flock(other, LOCK_SH | LOCK_NB));
  close(other);
  startAnother();
  CHECK(s.has("cache/archiveUsage.db/data.mdb"));
  CHECK(s.has("cache/gpuarchiver-000001"));

  close(live.lock);
  startAnother();
  CHECK(!s.has("cache/archiveUsage.db"));
  CHECK(!s.has("cache/gpuarchiver-000001"));
}

static void testOnlyStaleEntriesGo() {
  Scratch s;
  s.dir("outside");
  s.file("outside/keep", 1);
  s.dir("cache/gpuarchiver-000001");
  s.dir("cache/gpuarchiver-000001/nested");
  s.file("cache/gpuarchiver-000001/nested/a", 1);
  s.link("outside", "cache/gpuarchiver-000001/link");
  s.link("outside", "cache/gpuarchiver-000002");
  s.file("cache/functions.data", 1);
  s.file("cache/libraries.data", 1);
  s.file("cache/my-gpuarchiver-1", 1);

  const int before = openFds();
  metal_cache cache;
  CHECK(metal_cache_open(s.at("cache").c_str(), &cache));
  CHECK(cache.stale_count == 2u);
  s.dir("cache/gpuarchiver-000003");
  metal_cache_finish(&cache);
  close(cache.lock);
  CHECK(openFds() == before);

  CHECK(!s.has("cache/gpuarchiver-000001"));
  CHECK(!s.has("cache/gpuarchiver-000002"));
  CHECK(s.has("cache/gpuarchiver-000003"));
  CHECK(s.has("cache/functions.data"));
  CHECK(s.has("cache/libraries.data"));
  CHECK(s.has("cache/my-gpuarchiver-1"));
  CHECK(s.has("outside/keep"));
}

static void testLinks() {
  Scratch s;
  s.dir("outside");
  s.file("outside/data.mdb", Threshold);
  s.link("outside", "cache/archiveUsage.db");
  metal_cache cache;
  CHECK(metal_cache_open(s.at("cache").c_str(), &cache));
  metal_cache_finish(&cache);
  close(cache.lock);
  CHECK(cache.trimmed == 0);
  CHECK(s.has("cache/archiveUsage.db"));
  CHECK(s.has("outside/data.mdb"));

  const int before = openFds();
  s.link("cache", "linked");
  CHECK(!metal_cache_open(s.at("linked").c_str(), &cache));
  CHECK(!metal_cache_open(s.at("missing").c_str(), &cache));
  s.dir("locklink");
  s.link("outside/data.mdb", "locklink/d9mt.lock");
  CHECK(!metal_cache_open(s.at("locklink").c_str(), &cache));
  s.dir("lockfifo");
  CHECK(!mkfifo(s.at("lockfifo/d9mt.lock").c_str(), 0644));
  CHECK(!metal_cache_open(s.at("lockfifo").c_str(), &cache));
  CHECK(openFds() == before);
}

int main() {
  testPath();
  testSetAtLoad();
  testThreshold();
  testLiveProcessKeepsCache();
  testOnlyStaleEntriesGo();
  testLinks();
  if (!g_fail)
    std::printf("metal_cache_test: ok\n");
  return g_fail != 0;
}
