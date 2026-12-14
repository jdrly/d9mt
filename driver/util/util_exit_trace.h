#pragma once

#ifdef _WIN32
#include "../../bridge/winemetal.h"
#endif

namespace dxvk {

  using ExitSink = void (*)(const char*);

#ifdef _WIN32
  inline const ExitSink exitSink = D9MT_getExitTrace();
#else
  inline ExitSink exitSink = nullptr;
#endif

  struct ExitScope {
    ExitScope(const char* enter, const char* leave) : leave(leave) {
      if (exitSink)
        exitSink(enter);
    }
    ~ExitScope() {
      if (exitSink)
        exitSink(leave);
    }
    const char* leave;
  };

}
