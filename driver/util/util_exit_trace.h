#pragma once

namespace dxvk {

  inline void (*exitSink)(const char*) = nullptr;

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
