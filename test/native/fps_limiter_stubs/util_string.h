#pragma once

#include <sstream>
#include <string>

namespace dxvk::str {
  template<typename... Args>
  std::string format(const Args&... args) {
    std::ostringstream s;
    (s << ... << args);
    return s.str();
  }
}
