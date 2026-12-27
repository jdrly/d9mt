#include "d3d9_window.h"

namespace dxvk
{

  void ActivateFocusWindow(HWND window) {
#ifdef _WIN32
    SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_NOSIZE | SWP_NOMOVE);
#endif
  }

}
