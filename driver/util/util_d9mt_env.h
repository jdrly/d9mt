#pragma once

// Numbers from D9MT_* variables. Header-only and standard C++ alone, so that the native tests can
// include it (test/native/env_parsing_test.cpp).

#include <cstdint>
#include <limits>
#include <string_view>

namespace dxvk::env {

  // The whole of `value` as a decimal number, at most `max`; `fallback` if it is empty, negative or
  // no number. Blanks around it are fine: cmd's `set X=4 && game` leaves one.
  inline uint32_t parseUintClamped(std::string_view value, uint32_t fallback,
                                   uint32_t max = std::numeric_limits<uint32_t>::max()) {
    constexpr std::string_view Blanks = " \t\r\n\v\f";
    const size_t first = value.find_first_not_of(Blanks);
    if (first == std::string_view::npos)
      return fallback;
    value = value.substr(first, value.find_last_not_of(Blanks) - first + 1u);
    if (value.front() == '+')
      value.remove_prefix(1u);
    if (value.empty())
      return fallback;

    uint64_t n = 0u;
    for (char c : value) {
      if (c < '0' || c > '9')
        return fallback;
      n = n * 10u + uint64_t(c - '0');
      if (n > max)
        n = max;
    }
    return uint32_t(n);
  }

}
