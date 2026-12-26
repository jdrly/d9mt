/* GetFrontBufferData: the presented frame reaches a SYSTEMMEM surface. The frame is four quarters of
 * different colours; it is read into a surface like the back buffer, into A8R8G8B8, and into a larger
 * one, where it stays unscaled in the top left corner with black around it; and from a swapchain with
 * two back buffers, which has a front buffer of its own (its window stays hidden). Each surface is
 * filled with MAGENTA first, so a call that writes nothing shows. Prints a FAIL line for each pixel
 * that differs. */
#include "t_common.h"

#define W 640
#define H 480
#define BIG_W 800
#define BIG_H 600
#define MAGENTA 0xff00ffu

static const unsigned quarter[2][2] = { { 0xff0000u, 0x00ff00u }, { 0x0000ffu, 0xffff00u } };
static int failed;

static void draw(void) {
  for (int y = 0; y < 2; y++) {
    for (int x = 0; x < 2; x++) {
      const D3DRECT r = { x * W / 2, y * H / 2, (x + 1) * W / 2, (y + 1) * H / 2 };
      IDirect3DDevice9_Clear(t_dev, 1, &r, D3DCLEAR_TARGET, 0xff000000u | quarter[y][x], 1.0f, 0);
    }
  }
}

static void readFront(const char *what, IDirect3DSwapChain9 *chain, int w, int h, D3DFORMAT format) {
  IDirect3DSurface9 *sys;
  D3DLOCKED_RECT lr;
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, w, h, format, D3DPOOL_SYSTEMMEM, &sys, NULL));
  T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, 0));
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++)
      ((DWORD *)((char *)lr.pBits + (size_t)y * lr.Pitch))[x] = MAGENTA;
  T_CHECK(IDirect3DSurface9_UnlockRect(sys));

  T_CHECK(chain ? IDirect3DSwapChain9_GetFrontBufferData(chain, sys)
                : IDirect3DDevice9_GetFrontBufferData(t_dev, 0, sys));

  T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
  for (int y = 20; y < h; y += 40) {
    for (int x = 20; x < w; x += 40) {
      const unsigned want = x < W && y < H ? quarter[y >= H / 2][x >= W / 2] : 0u;
      const unsigned got = ((const DWORD *)((const char *)lr.pBits + (size_t)y * lr.Pitch))[x] & 0xffffffu;
      if (got != want) {
        printf("FAIL %s: pixel %d,%d %06x, want %06x\n", what, x, y, got, want);
        failed++;
      }
    }
  }
  IDirect3DSurface9_UnlockRect(sys);
  IDirect3DSurface9_Release(sys);
}

static void readTwoBackBuffers(void) {
  IDirect3DSwapChain9 *chain;
  IDirect3DSurface9 *back, *old;
  D3DPRESENT_PARAMETERS pp = { 0 };
  HWND hidden = CreateWindowA("STATIC", "d9mt_frontbuffer 2", WS_OVERLAPPEDWINDOW, 0, 0, W, H,
                              NULL, NULL, GetModuleHandleA(NULL), NULL);
  pp.BackBufferWidth = W;
  pp.BackBufferHeight = H;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.BackBufferCount = 2;
  pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp.hDeviceWindow = hidden;
  pp.Windowed = TRUE;
  T_CHECK(IDirect3DDevice9_CreateAdditionalSwapChain(t_dev, &pp, &chain));
  T_CHECK(IDirect3DSwapChain9_GetBackBuffer(chain, 0, D3DBACKBUFFER_TYPE_MONO, &back));
  T_CHECK(IDirect3DDevice9_GetRenderTarget(t_dev, 0, &old));
  T_CHECK(IDirect3DDevice9_SetRenderTarget(t_dev, 0, back));
  draw();
  T_CHECK(IDirect3DDevice9_SetRenderTarget(t_dev, 0, old));
  T_CHECK(IDirect3DSwapChain9_Present(chain, NULL, NULL, NULL, NULL, 0));
  readFront("two back buffers", chain, W, H, D3DFMT_A8R8G8B8);
  IDirect3DSurface9_Release(old);
  IDirect3DSurface9_Release(back);
  IDirect3DSwapChain9_Release(chain);
  DestroyWindow(hidden);
}

static void frame(int n) {
  draw();
  if (n == 1) {
    t_dev->lpVtbl->Present(t_dev, NULL, NULL, NULL, NULL);   /* not hashed */
    readFront("X8R8G8B8", NULL, W, H, D3DFMT_X8R8G8B8);
    readFront("A8R8G8B8", NULL, W, H, D3DFMT_A8R8G8B8);
    readFront("larger", NULL, BIG_W, BIG_H, D3DFMT_A8R8G8B8);
    readTwoBackBuffers();
    printf("d9mt_frontbuffer: %d failed\n", failed);
    fflush(stdout);
    draw();
  }
}

int main(void) {
  t_init("d9mt_frontbuffer", W, H);
  return t_loop(frame);
}
