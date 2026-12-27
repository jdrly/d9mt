#pragma once

#include "wsi_window.h"

#include <string>
#include <vector>

namespace dxvk::wsi {

  class WsiDriver {
  public:
    virtual ~WsiDriver() {
    }

    virtual HMONITOR getDefaultMonitor() = 0;

    virtual bool getDisplayName(
            HMONITOR         hMonitor,
            WCHAR            (&Name)[32]) = 0;

    virtual bool getDesktopCoordinates(
            HMONITOR         hMonitor,
            RECT*            pRect) = 0;

    virtual bool getDisplayMode(
            HMONITOR         hMonitor,
            uint32_t         modeNumber,
            WsiMode*         pMode) = 0;

    virtual bool getCurrentDisplayMode(
            HMONITOR         hMonitor,
            WsiMode*         pMode) = 0;

    virtual bool getDesktopDisplayMode(
            HMONITOR         hMonitor,
            WsiMode*         pMode) = 0;

    virtual void getWindowSize(
            HWND      hWindow,
            uint32_t* pWidth,
            uint32_t* pWeight) = 0;

    virtual void saveWindowState(
            HWND             hWindow,
            DxvkWindowState* pState,
            bool             saveStyle) = 0;

    virtual void restoreWindowState(
            HWND             hWindow,
            DxvkWindowState* pState,
            bool             restoreCoordinates) = 0;

    virtual bool restoreDisplayMode() = 0;

    virtual HMONITOR getWindowMonitor(HWND hWindow) = 0;

    virtual bool isWindow(HWND hWindow) = 0;

    virtual bool isMinimized(HWND hWindow) = 0;
  };

  struct WsiBootstrap {
    const std::string name;
    bool (*createDriver)(WsiDriver **driver);
  };

#if defined(DXVK_WSI_WIN32)
  extern WsiBootstrap Win32WSI;
#endif

  void init();
  void quit();

}
