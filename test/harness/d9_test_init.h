/* The window, device and message loop of the standalone D3D9 test programs. t_common.h and
 * t_xfer.h have their own, with shaders and checks on top. */
#ifndef D9_TEST_INIT_H
#define D9_TEST_INIT_H

#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
#include <string.h>

#define D9_CHECK(x) do { HRESULT hr_ = (x); if (FAILED(hr_)) { \
    printf("FAIL %s: hr=%08lx (line %d)\n", #x, (unsigned long)hr_, __LINE__); fflush(stdout); ExitProcess(2); } } while (0)

static IDirect3D9 *d9_test_d3d;

static LRESULT CALLBACK d9_test_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcA(hwnd, msg, wp, lp);
}

/* w and h include the frame. */
static inline HWND d9_test_window(const char *cls, const char *title, int x, int y, int w, int h) {
  WNDCLASSA wc = {0};
  wc.lpfnWndProc = d9_test_wnd_proc;
  wc.hInstance = GetModuleHandleA(NULL);
  wc.lpszClassName = cls;
  RegisterClassA(&wc);
  HWND hwnd = CreateWindowA(cls, title, WS_OVERLAPPEDWINDOW | WS_VISIBLE, x, y, w, h, NULL, NULL, wc.hInstance, NULL);
  if (!hwnd) { printf("FAIL CreateWindow\n"); fflush(stdout); ExitProcess(2); }
  return hwnd;
}

/* auto_ds: the auto depth-stencil's format, or D3DFMT_UNKNOWN for none. */
static inline D3DPRESENT_PARAMETERS d9_test_params(UINT w, UINT h, UINT interval, D3DFORMAT auto_ds) {
  D3DPRESENT_PARAMETERS pp = {0};
  pp.BackBufferWidth = w;
  pp.BackBufferHeight = h;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.BackBufferCount = 1;
  pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp.Windowed = TRUE;
  pp.EnableAutoDepthStencil = auto_ds != D3DFMT_UNKNOWN;
  pp.AutoDepthStencilFormat = auto_ds;
  pp.PresentationInterval = interval;
  return pp;
}

/* Never with D3DCREATE_MULTITHREADED: code_mtlock tests a device without its lock. */
static inline IDirect3DDevice9 *d9_test_device(HWND hwnd, D3DPRESENT_PARAMETERS pp) {
  IDirect3DDevice9 *dev = NULL;
  d9_test_d3d = Direct3DCreate9(D3D_SDK_VERSION);
  if (!d9_test_d3d) { printf("FAIL Direct3DCreate9\n"); fflush(stdout); ExitProcess(2); }
  pp.hDeviceWindow = hwnd;
  D9_CHECK(IDirect3D9_CreateDevice(d9_test_d3d, D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                   D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev));
  return dev;
}

/* A device on a window whose client area is the size of the backbuffer. */
static inline IDirect3DDevice9 *d9_test_open(const char *cls, const char *title, D3DPRESENT_PARAMETERS pp) {
  RECT rc = {0, 0, (LONG)pp.BackBufferWidth, (LONG)pp.BackBufferHeight};
  AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
  return d9_test_device(d9_test_window(cls, title, CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left,
                                       rc.bottom - rc.top), pp);
}

static inline IDirect3DDevice9 *d9_test_init(const char *cls, const char *title, UINT w, UINT h,
                                             UINT interval, D3DFORMAT auto_ds) {
  return d9_test_open(cls, title, d9_test_params(w, h, interval, auto_ds));
}

/* The UP-draw tests: a 320x240 backbuffer, no depth-stencil and no wait for vblank. */
static inline IDirect3DDevice9 *d9_test_init_small(const char *name, const char *title) {
  D3DPRESENT_PARAMETERS pp = d9_test_params(320, 240, D3DPRESENT_INTERVAL_IMMEDIATE, D3DFMT_UNKNOWN);
  pp.BackBufferCount = 0;
  return d9_test_device(d9_test_window(name, title, 0, 0, 340, 280), pp);
}

/* Handles the pending messages; FALSE once the window was closed. */
static inline BOOL d9_test_pump(void) {
  MSG msg;
  while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
    if (msg.message == WM_QUIT)
      return FALSE;
    TranslateMessage(&msg);
    DispatchMessageA(&msg);
  }
  return TRUE;
}

static inline void d9_test_release(IDirect3DDevice9 *dev) {
  IDirect3DDevice9_Release(dev);
  IDirect3D9_Release(d9_test_d3d);
}

#endif
