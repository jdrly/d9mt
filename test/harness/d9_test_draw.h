/* Drawing and pixel checks in back-buffer pixels. Include it after t_common.h and the definitions of
 * W and H, the back buffer's size. */
#ifndef D9_TEST_DRAW_H
#define D9_TEST_DRAW_H

static inline void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static inline void viewport(DWORD x, DWORD y, DWORD w, DWORD h) {
  D3DVIEWPORT9 vp = { x, y, w, h, 0.0f, 1.0f };
  IDirect3DDevice9_SetViewport(t_dev, &vp);
}

static inline void colour(unsigned rgb) {
  t_color((float)((rgb >> 16) & 255) / 255.0f, (float)((rgb >> 8) & 255) / 255.0f, (float)(rgb & 255) / 255.0f, 1.0f);
}

static inline float cx(int x) { return (float)x / (W / 2) - 1.0f; }
static inline float cy(int y) { return 1.0f - (float)y / (H / 2); }

static inline void rect(int x, int y, int w, int h, float z) {
  t_quad(cx(x), cy(y + h), cx(x + w), cy(y), z);
}

static inline void cell(int x, int y, int w, int h) { rect(x, y, w, h, 0.5f); }

struct Pixel { int x, y; unsigned rgb; const char *what; };

/* Pixel (x, y) of a locked 32-bit surface, without its alpha. */
static inline unsigned pixel_at(const D3DLOCKED_RECT *lr, int x, int y) {
  return *(const DWORD *)((const char *)lr->pBits + (size_t)y * lr->Pitch + x * 4) & 0xffffffu;
}

/* Prints each pixel, and a FAIL line for one that isn't its rgb. Returns how many failed. */
static inline int compare_pixels(const char *tag, const D3DLOCKED_RECT *lr, const struct Pixel *px, int count) {
  int failed = 0;
  for (int i = 0; i < count; i++) {
    const unsigned got = pixel_at(lr, px[i].x, px[i].y);
    printf("%s pixel %d,%d %06x (want %06x) %s\n", tag, px[i].x, px[i].y, got, px[i].rgb, px[i].what);
    if (got != px[i].rgb) {
      printf("FAIL pixel %d,%d: %06x, want %06x (%s)\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what);
      failed++;
    }
  }
  return failed;
}

/* compare_pixels on the back buffer, read back into the W x H system-memory surface sys. */
static inline int check_pixels(const char *tag, IDirect3DSurface9 *backBuffer, IDirect3DSurface9 *sys,
                               const struct Pixel *px, int count) {
  D3DLOCKED_RECT lr;
  T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
  T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
  const int failed = compare_pixels(tag, &lr, px, count);
  IDirect3DSurface9_UnlockRect(sys);
  return failed;
}

#endif
