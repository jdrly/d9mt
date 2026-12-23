#pragma once

#include <string>

namespace dxvk::backend {

  inline std::string metalShaderCachePath(const std::string& exe) {
    std::string name = exe.substr(exe.find_last_of("/\\") + 1u);
    bool valid = !name.empty() && name != "." && name != "..";
    for (const unsigned char c : name)
      valid = valid && c >= 0x20u && c != 0x7fu;
    return "d9mt/" + (valid ? name : std::string("default")) + "/com.apple.metal";
  }

  enum class MetalCacheResult { NotRun, Default, Set, Unchanged };

  // setPath: false when Metal kept another path. It keeps the first one a process sets or reads.
  template<typename SetPath>
  MetalCacheResult setMetalShaderCache(const std::string& useDefault, const std::string& exe, SetPath&& setPath) {
    if (useDefault == "1")
      return MetalCacheResult::Default;
    return setPath(metalShaderCachePath(exe)) ? MetalCacheResult::Set : MetalCacheResult::Unchanged;
  }

  inline std::string metalShaderCacheLine(MetalCacheResult result, const std::string& exe) {
    const std::string head = "D9MT: Metal shader cache: ";
    switch (result) {
      case MetalCacheResult::Default:
        return head + "the system default (D9MT_USE_DEFAULT_METAL_CACHE=1)";
      case MetalCacheResult::Set:
        return head + metalShaderCachePath(exe);
      case MetalCacheResult::Unchanged:
        return head + "unchanged (another driver set one, or Metal kept the system default)";
      case MetalCacheResult::NotRun:
        break;
    }
    return head + "unchanged (not set when d3d9.dll loaded)";
  }

  // For d3d9.dll's DllMain: before anything in the process can make Metal fix its path. Logs nothing,
  // since the loader lock is held; the first MtlDeviceImpl logs the result.
  void initMetalShaderCacheAtLoad();

}
