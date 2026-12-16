#pragma once

#include <cstdlib>

namespace dxvk {

  inline bool profileEnvEnabled(const char* value) {
    return value != nullptr && value[0] != '\0' && !(value[0] == '0' && value[1] == '\0');
  }

  inline bool profileEnabled() {
    return profileEnvEnabled(std::getenv("D9MT_PROFILE"));
  }

}
