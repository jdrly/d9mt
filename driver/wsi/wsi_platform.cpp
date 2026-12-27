#include "wsi_platform.h"
#include "wsi_monitor.h"
#include "wsi_window.h"
#include "../util/util_env.h"
#include "../util/util_error.h"

namespace dxvk::wsi {
  static WsiDriver* s_driver = nullptr;
  static int s_refcount = 0;

  static const WsiBootstrap *wsiBootstrap[] = {
#if defined(DXVK_WSI_WIN32)
    &Win32WSI,
#endif
  };

  void init() {
    if (s_refcount++ > 0)
      return;

    std::string hint = dxvk::env::getEnvVar("DXVK_WSI_DRIVER");
    if (hint == "") {
#if defined(DXVK_WSI_WIN32)
        hint = "Win32";
#endif
    }

    bool success = false;
    for (const WsiBootstrap *b : wsiBootstrap) {
      if (hint == b->name && b->createDriver(&s_driver)) {
        success = true;
        break;
      }
    }

    if (!success)
      throw DxvkError("Failed to initialize WSI.");
  }

  void quit() {
    if (s_refcount == 0)
      return;

    s_refcount--;
    if (s_refcount == 0) {
      delete s_driver;
      s_driver = nullptr;
    }
  }

  void getWindowSize(
          HWND      hWindow,
          uint32_t* pWidth,
          uint32_t* pHeight) {
    s_driver->getWindowSize(hWindow, pWidth, pHeight);
  }

  void saveWindowState(
          HWND             hWindow,
          DxvkWindowState* pState,
          bool             saveStyle) {
    s_driver->saveWindowState(hWindow, pState, saveStyle);
  }

  void restoreWindowState(
          HWND             hWindow,
          DxvkWindowState* pState,
          bool             restoreCoordinates) {
    s_driver->restoreWindowState(hWindow, pState, restoreCoordinates);
  }

  bool restoreDisplayMode() {
    return s_driver->restoreDisplayMode();
  }

  HMONITOR getWindowMonitor(HWND hWindow) {
    return s_driver->getWindowMonitor(hWindow);
  }

  bool isWindow(HWND hWindow) {
    return s_driver->isWindow(hWindow);
  }

  bool isMinimized(HWND hWindow) {
    return s_driver->isMinimized(hWindow);
  }

  HMONITOR getDefaultMonitor() {
    return s_driver->getDefaultMonitor();
  }

  bool getDisplayName(
          HMONITOR         hMonitor,
          WCHAR            (&Name)[32]) {
    return s_driver->getDisplayName(hMonitor, Name);
  }

  bool getDesktopCoordinates(
          HMONITOR         hMonitor,
          RECT*            pRect) {
    return s_driver->getDesktopCoordinates(hMonitor, pRect);
  }

  bool getDisplayMode(
          HMONITOR         hMonitor,
          uint32_t         modeNumber,
          WsiMode*         pMode) {
    return s_driver->getDisplayMode(hMonitor, modeNumber, pMode);
  }

  bool getCurrentDisplayMode(
          HMONITOR         hMonitor,
          WsiMode*         pMode) {
    return s_driver->getCurrentDisplayMode(hMonitor, pMode);
  }

  bool getDesktopDisplayMode(
          HMONITOR         hMonitor,
          WsiMode*         pMode) {
    return s_driver->getDesktopDisplayMode(hMonitor, pMode);
  }

}
