/* C7: the implicit depth-stencil discarded at Present (the app profile's discardDepthAtPresent: the
 * `swtor` app profile, or D9MT_DISCARD_DEPTH_AT_PRESENT=1). With the field, after 60 frames that each
 * began with a full clear of it, d9mt discards it at every Present; without it, d9mt stores it. Both
 * must give the same pixels. DSD_D16 (code_ds_discard_d16.c) uses a D16 auto depth-stencil, which has
 * no stencil: a full clear is then the depth clear alone.
 *
 * Frame 1 first runs 64 frames of its own (presented past the hash harness), so the discard is on
 * for the frames the harness hashes. Every frame: Clear(target, depth, and stencil when the format
 * has one) over the whole surface, then in one scene
 *   GREEN over the left half at z 0.4 (depth write; stencil 1 where the format has stencil),
 *   RED over everything at z 0.6 with ZFUNC LESS: only the right half,
 *   BLUE over the top half, depth ALWAYS, stencil EQUAL 1: only the top-left quarter (D24S8 only).
 * Frame 1 reads the back buffer back and prints a FAIL line for each pixel that differs. */
#include "t_common.h"

#ifndef DSD_NAME
#define DSD_NAME "d9mt_ds_discard"
#endif

#define W 640
#define H 480
#define RED   0xff0000u
#define GREEN 0x00ff00u
#define BLUE  0x0000ffu
#define BG    0x181828u
#define WARMUP 64

static IDirect3DSurface9 *backBuffer, *sys;
static int failed, hasStencil;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void colour(unsigned rgb) {
  t_color((float)((rgb >> 16) & 255) / 255.0f, (float)((rgb >> 8) & 255) / 255.0f, (float)(rgb & 255) / 255.0f, 1.0f);
}

/* a rectangle of the back buffer, in pixels */
static void rect(int x, int y, int w, int h, float z) {
  t_quad((float)x / (W / 2) - 1.0f, 1.0f - (float)(y + h) / (H / 2),
         (float)(x + w) / (W / 2) - 1.0f, 1.0f - (float)y / (H / 2), z);
}

static void scene(void) {
  IDirect3DDevice9_Clear(t_dev, 0, NULL,
    D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | (hasStencil ? D3DCLEAR_STENCIL : 0), 0xff000000u | BG, 1.0f, 0);
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESS);
  rs(D3DRS_STENCILENABLE, hasStencil);
  rs(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
  rs(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
  rs(D3DRS_STENCILREF, 1);
  colour(GREEN);
  rect(0, 0, W / 2, H, 0.4f);
  rs(D3DRS_STENCILENABLE, FALSE);
  colour(RED);
  rect(0, 0, W, H, 0.6f);
  if (hasStencil) {
    rs(D3DRS_ZFUNC, D3DCMP_ALWAYS);
    rs(D3DRS_ZWRITEENABLE, FALSE);
    rs(D3DRS_STENCILENABLE, TRUE);
    rs(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
    rs(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
    colour(BLUE);
    rect(0, 0, W, H / 2, 0.5f);
    rs(D3DRS_STENCILENABLE, FALSE);
  }
  IDirect3DDevice9_EndScene(t_dev);
}

static void frame(int n) {
  if (n == 1) {
    for (int i = 0; i < WARMUP; i++) {
      scene();
      t_dev->lpVtbl->Present(t_dev, NULL, NULL, NULL, NULL);   /* not hashed */
    }
  }
  scene();

  if (n == 1) {
    static const struct { int x, y; unsigned rgb; const char *what; } px[] = {
      { 160, 120, BLUE,  "top left: GREEN, then BLUE where its stencil is 1" },
      { 160, 360, GREEN, "bottom left: GREEN in front of RED" },
      { 480, 120, RED,   "top right: RED, BLUE masked by stencil 0" },
      { 480, 360, RED,   "bottom right: RED" },
    };
    D3DLOCKED_RECT lr;
    T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
    T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    for (size_t i = 0; i < sizeof(px) / sizeof(px[0]); i++) {
      const unsigned want = (!hasStencil && px[i].rgb == BLUE) ? GREEN : px[i].rgb;
      const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)px[i].y * lr.Pitch + px[i].x * 4) & 0xffffffu;
      printf("DSD pixel %d,%d %06x (want %06x) %s\n", px[i].x, px[i].y, got, want, px[i].what);
      if (got != want) { printf("FAIL pixel %d,%d: %06x, want %06x (%s)\n", px[i].x, px[i].y, got, want, px[i].what); failed++; }
    }
    IDirect3DSurface9_UnlockRect(sys);
    printf("DSD %s: %d failed\n", DSD_NAME, failed);
    fflush(stdout);
  }
}

int main(void) {
#ifdef DSD_D16
  t_auto_ds_format = D3DFMT_D16;
#endif
  hasStencil = t_auto_ds_format == D3DFMT_D24S8;
  t_init(DSD_NAME, W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  return t_loop(frame);
}
