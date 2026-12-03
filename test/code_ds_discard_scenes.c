/* C7: discardDepthAtPresent's guard watches every EndScene, not only Present. Each frame has two
 * scenes: the first clears target, depth and stencil and draws GREEN over the left half at z 0.4;
 * then the back buffer is copied with StretchRect (which ends the render pass, so the second scene
 * loads the depth-stencil again); the second scene doesn't clear and draws over everything RED at
 * z 0.6 with ZFUNC LESS and YELLOW at z 0.2 with ZFUNC GREATER. Both need the first scene's depth: the
 * left half must stay GREEN, the right half (depth 1 from the clear) becomes RED. The second scene's
 * first use of the depth-stencil is a draw, so with the field the guard turns off on the first frame
 * and never discards at EndScene. Frame 1 first runs 64 frames of its own (presented past the hash
 * harness), then reads the back buffer back and prints a FAIL line for each pixel that differs. */
#include "t_common.h"

#define W 640
#define H 480
#define RED    0xff0000u
#define GREEN  0x00ff00u
#define YELLOW 0xffff00u
#define BG     0x181828u
#define WARMUP 64

static IDirect3DSurface9 *backBuffer, *sys, *copyS;
static IDirect3DTexture9 *copyTex;
static int failed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void colour(unsigned rgb) {
  t_color((float)((rgb >> 16) & 255) / 255.0f, (float)((rgb >> 8) & 255) / 255.0f, (float)(rgb & 255) / 255.0f, 1.0f);
}

static void rect(int x, int y, int w, int h, float z) {
  t_quad((float)x / (W / 2) - 1.0f, 1.0f - (float)(y + h) / (H / 2),
         (float)(x + w) / (W / 2) - 1.0f, 1.0f - (float)y / (H / 2), z);
}

static void scenes(void) {
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xff000000u | BG, 1.0f, 0);
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESS);
  rs(D3DRS_STENCILENABLE, FALSE);
  colour(GREEN);
  rect(0, 0, W / 2, H, 0.4f);
  IDirect3DDevice9_EndScene(t_dev);

  T_CHECK(IDirect3DDevice9_StretchRect(t_dev, backBuffer, NULL, copyS, NULL, D3DTEXF_NONE));

  IDirect3DDevice9_BeginScene(t_dev);
  rs(D3DRS_ZWRITEENABLE, FALSE);
  colour(RED);
  rect(0, 0, W, H, 0.6f);
  rs(D3DRS_ZFUNC, D3DCMP_GREATER);
  colour(YELLOW);
  rect(0, 0, W, H, 0.2f);
  IDirect3DDevice9_EndScene(t_dev);
}

static void frame(int n) {
  if (n == 1) {
    for (int i = 0; i < WARMUP; i++) {
      scenes();
      t_dev->lpVtbl->Present(t_dev, NULL, NULL, NULL, NULL);   /* not hashed */
    }
  }
  scenes();

  if (n == 1) {
    static const struct { int x, y; unsigned rgb; const char *what; } px[] = {
      {  40,  40, GREEN, "left: the second scene behind the first scene's depth" },
      { 160, 240, GREEN, "left: the second scene behind the first scene's depth" },
      { 280, 440, GREEN, "left: the second scene behind the first scene's depth" },
      { 480, 240, RED,   "right: the cleared depth" },
    };
    D3DLOCKED_RECT lr;
    T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
    T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    for (size_t i = 0; i < sizeof(px) / sizeof(px[0]); i++) {
      const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)px[i].y * lr.Pitch + px[i].x * 4) & 0xffffffu;
      printf("DSS pixel %d,%d %06x (want %06x) %s\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what);
      if (got != px[i].rgb) {
        printf("FAIL pixel %d,%d: %06x, want %06x (%s; RED or YELLOW on the left means the depth was "
               "discarded at the first EndScene)\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what);
        failed++;
      }
    }
    IDirect3DSurface9_UnlockRect(sys);
    printf("DSS d9mt_ds_discard_scenes: %d failed\n", failed);
    fflush(stdout);
  }
}

int main(void) {
  t_init("d9mt_ds_discard_scenes", W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &copyTex, NULL));
  copyS = t_level0(copyTex);
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  return t_loop(frame);
}
