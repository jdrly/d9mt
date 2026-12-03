/* C7: discardDepthAtPresent's guard falls back when a frame uses the implicit depth-stencil before
 * clearing it. Frame 1 first runs frames of its own (presented past the hash harness):
 *   64 frames that clear target, depth and stencil first (the discard is on after 60 of them);
 *   frame M: a target-only clear, then GREEN over the left half at z 0.3 with depth ALWAYS and
 *     stencil REPLACE 1: the first use of the surface is a draw, so the guard turns off and M's
 *     Present keeps it (M itself reads a discarded surface on the right half, which nobody checks);
 *   frame M+1: a target-only clear, then over everything RED at z 0.35 with ZFUNC LESS, YELLOW at
 *     z 0.25 with ZFUNC GREATER, and CYAN with depth ALWAYS and stencil NOTEQUAL 1. On the left half
 *     each needs what M wrote (depth 0.3, stencil 1) to stay hidden, so the left half must keep M+1's
 *     clear colour. Read back, FAIL lines on the left half only.
 * Then the frames the harness hashes clear first, as the 64 did. */
#include "t_common.h"

#define W 640
#define H 480
#define RED    0xff0000u
#define GREEN  0x00ff00u
#define YELLOW 0xffff00u
#define CYAN   0x00ffffu
#define BG     0x181828u
#define BG2    0x283818u
#define WARMUP 64

static IDirect3DSurface9 *backBuffer, *sys;
static int failed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void colour(unsigned rgb) {
  t_color((float)((rgb >> 16) & 255) / 255.0f, (float)((rgb >> 8) & 255) / 255.0f, (float)(rgb & 255) / 255.0f, 1.0f);
}

static void rect(int x, int y, int w, int h, float z) {
  t_quad((float)x / (W / 2) - 1.0f, 1.0f - (float)(y + h) / (H / 2),
         (float)(x + w) / (W / 2) - 1.0f, 1.0f - (float)y / (H / 2), z);
}

static void states(void) {
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESS);
  rs(D3DRS_STENCILENABLE, FALSE);
  rs(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
  rs(D3DRS_STENCILREF, 1);
}

/* a frame that clears all of the depth-stencil first */
static void good(void) {
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xff000000u | BG, 1.0f, 0);
  IDirect3DDevice9_BeginScene(t_dev);
  states();
  colour(GREEN);
  rect(0, 0, W / 2, H, 0.4f);
  colour(RED);
  rect(0, 0, W, H, 0.6f);
  IDirect3DDevice9_EndScene(t_dev);
}

static void frame(int n) {
  if (n == 1) {
    for (int i = 0; i < WARMUP; i++) {
      good();
      t_dev->lpVtbl->Present(t_dev, NULL, NULL, NULL, NULL);   /* not hashed */
    }

    /* M: the depth-stencil's first use is a draw */
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u | BG, 1.0f, 0);
    IDirect3DDevice9_BeginScene(t_dev);
    states();
    rs(D3DRS_ZFUNC, D3DCMP_ALWAYS);
    rs(D3DRS_STENCILENABLE, TRUE);
    rs(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
    rs(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
    colour(GREEN);
    rect(0, 0, W / 2, H, 0.3f);
    IDirect3DDevice9_EndScene(t_dev);
    t_dev->lpVtbl->Present(t_dev, NULL, NULL, NULL, NULL);

    /* M+1: needs M's depth and stencil on the left half */
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u | BG2, 1.0f, 0);
    IDirect3DDevice9_BeginScene(t_dev);
    states();
    rs(D3DRS_ZWRITEENABLE, FALSE);
    colour(RED);
    rect(0, 0, W, H, 0.35f);
    rs(D3DRS_ZFUNC, D3DCMP_GREATER);
    colour(YELLOW);
    rect(0, 0, W, H, 0.25f);
    rs(D3DRS_ZFUNC, D3DCMP_ALWAYS);
    rs(D3DRS_STENCILENABLE, TRUE);
    rs(D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL);
    colour(CYAN);
    rect(0, 0, W, H, 0.5f);
    IDirect3DDevice9_EndScene(t_dev);
    {
      static const int probes[][2] = { { 40, 40 }, { 160, 240 }, { 280, 440 } };
      D3DLOCKED_RECT lr;
      T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
      T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
      for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); i++) {
        const int x = probes[i][0], y = probes[i][1];
        const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)y * lr.Pitch + x * 4) & 0xffffffu;
        printf("DSM pixel %d,%d %06x (want %06x)\n", x, y, got, BG2);
        if (got != BG2) {
          printf("FAIL pixel %d,%d: %06x, want %06x (the frame after a frame that drew before clearing: "
                 "RED, YELLOW or CYAN means its depth or stencil was lost at Present)\n", x, y, got, BG2);
          failed++;
        }
      }
      IDirect3DSurface9_UnlockRect(sys);
    }
    t_dev->lpVtbl->Present(t_dev, NULL, NULL, NULL, NULL);
    printf("DSM d9mt_ds_discard_miss: %d failed\n", failed);
    fflush(stdout);
  }
  good();
}

int main(void) {
  t_init("d9mt_ds_discard_miss", W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  return t_loop(frame);
}
