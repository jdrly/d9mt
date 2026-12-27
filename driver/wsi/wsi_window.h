#pragma once

#include <windows.h>

#include "wsi_monitor.h"

namespace dxvk::wsi {

  struct DxvkWindowState {
#if defined(DXVK_WSI_WIN32)
    struct {
      LONG style   = 0;
      LONG exstyle = 0;
      RECT rect    = { 0, 0, 0, 0 };
    } win;
#endif
  };

  void getWindowSize(
          HWND      hWindow,
          uint32_t* pWidth,
          uint32_t* pWeight);

  void saveWindowState(
          HWND             hWindow,
          DxvkWindowState* pState,
          bool             saveStyle);

  void restoreWindowState(
          HWND             hWindow,
          DxvkWindowState* pState,
          bool             restoreCoordinates);

  bool restoreDisplayMode();

  HMONITOR getWindowMonitor(HWND hWindow);

  bool isWindow(HWND hWindow);

  bool isMinimized(HWND hWindow);

}
