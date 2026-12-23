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

}
