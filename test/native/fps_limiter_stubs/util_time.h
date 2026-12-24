#pragma once

#include <chrono>
#include <cstdint>

namespace dxvk {

  struct high_resolution_clock {
    static constexpr bool is_steady = true;

    using rep        = int64_t;
    using period     = std::nano;
    using duration   = std::chrono::nanoseconds;
    using time_point = std::chrono::time_point<high_resolution_clock>;

    static time_point now() noexcept;  // the test's
  };

}
