/* C7: a second scene after discardDepthAtPresent's guard engaged. Frame 1 first runs 64 frames of
 * its own (one scene each, a full clear first, depth 0.9 on the left; the discard is on after 60), then
 * one frame with two
 * scenes and nothing between them: the first clears and draws GREEN over the left half at z 0.4; the
 * second doesn't clear, draws a CYAN cell at z 0.6 with ZFUNC LESS (its first use of the depth-stencil),
 * copies the back buffer with StretchRect (which ends the render pass: the depth-stencil is stored or
 * not, and the next pass loads it), then draws over everything RED at z 0.6 with ZFUNC LESS and YELLOW
 * at z 0.2 with ZFUNC GREATER. The first EndScene discards the depth-stencil while the scene's render
 * pass is still open; the CYAN draw takes that discard back before it draws (the guard then turns off),
 * so that pass stores its depth and the next one loads it: the left half must stay GREEN, the right half
 * (depth 1) becomes RED. Without the take-back the pass would end with the depth unstored and the left
 * half would show RED or YELLOW. Read back before that frame's Present; FAIL lines for each pixel that
 * differs. Then the frames the harness hashes have one scene each.
 *
 * DSL_MRT (code_ds_discard_late_mrt.c): the second scene first binds a second render target (a
 * framebuffer change) and its first use of the depth-stencil is a Clear of a small rectangle on the
 * right, which binds the framebuffer and ends the pass: the take-back has to come before that. */
#include "t_common.h"

#ifndef DSL_NAME
#define DSL_NAME "d9mt_ds_discard_late"
#endif

#define W 640
#define H 480
#define RED    0xff0000u
#define GREEN  0x00ff00u
#define YELLOW 0xffff00u
#define BG     0x181828u
#define WARMUP 64

#define CYAN   0x00ffffu

static IDirect3DSurface9 *backBuffer, *sys, *copyS;
static IDirect3DTexture9 *copyTex;
#ifdef DSL_MRT
static IDirect3DSurface9 *rt1S;
static IDirect3DTexture9 *rt1Tex;
#endif
static int failed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void colour(unsigned rgb) {
  t_color((float)((rgb >> 16) & 255) / 255.0f, (float)((rgb >> 8) & 255) / 255.0f, (float)(rgb & 255) / 255.0f, 1.0f);
}

static void rect(int x, int y, int w, int h, float z) {
  t_quad((float)x / (W / 2) - 1.0f, 1.0f - (float)(y + h) / (H / 2),
         (float)(x + w) / (W / 2) - 1.0f, 1.0f - (float)y / (H / 2), z);
}

/* the first scene: GREEN over the left half at depth z */
static void firstScene(float z) {
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xff000000u | BG, 1.0f, 0);
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESS);
  rs(D3DRS_STENCILENABLE, FALSE);
  colour(GREEN);
  rect(0, 0, W / 2, H, z);
  colour(RED);
  rect(0, 0, W, H, 0.6f);
  IDirect3DDevice9_EndScene(t_dev);
}

static void frame(int n) {
  if (n == 1) {
    /* the warm-up frames leave depth 0.9 on the left: a depth the frame below loses would come back
     * from memory as 0.9, not as its own 0.4, and RED would show */
    for (int i = 0; i < WARMUP; i++) {
      firstScene(0.9f);
      t_dev->lpVtbl->Present(t_dev, NULL, NULL, NULL, NULL);   /* not hashed */
    }

    firstScene(0.4f);
    IDirect3DDevice9_BeginScene(t_dev);
    rs(D3DRS_ZWRITEENABLE, FALSE);
#ifdef DSL_MRT
    {
      const D3DRECT corner = { W - 40, 0, W, 40 };
      IDirect3DDevice9_SetRenderTarget(t_dev, 1, rt1S);
      IDirect3DDevice9_Clear(t_dev, 1, &corner, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
      IDirect3DDevice9_SetRenderTarget(t_dev, 1, NULL);
    }
#endif
    colour(CYAN);
    rect(W / 2 + 40, 20, 40, 40, 0.6f);
    T_CHECK(IDirect3DDevice9_StretchRect(t_dev, backBuffer, NULL, copyS, NULL, D3DTEXF_NONE));
    colour(RED);
    rect(0, 0, W, H, 0.6f);
    rs(D3DRS_ZFUNC, D3DCMP_GREATER);
    colour(YELLOW);
    rect(0, 0, W, H, 0.2f);
    IDirect3DDevice9_EndScene(t_dev);
    {
      static const struct { int x, y; unsigned rgb; const char *what; } px[] = {
        {  40,  40, GREEN, "left: the second scene behind the first scene's depth" },
        { 160, 240, GREEN, "left: the second scene behind the first scene's depth" },
        { 280, 440, GREEN, "left: the second scene behind the first scene's depth" },
        { 480, 240, RED,   "right: the cleared depth" },
        { 540,  40, RED,   "right: CYAN, then RED over it" },
      };
      D3DLOCKED_RECT lr;
      T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
      T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
      for (size_t i = 0; i < sizeof(px) / sizeof(px[0]); i++) {
        const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)px[i].y * lr.Pitch + px[i].x * 4) & 0xffffffu;
        printf("DSL pixel %d,%d %06x (want %06x) %s\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what);
        if (got != px[i].rgb) {
          printf("FAIL pixel %d,%d: %06x, want %06x (%s; RED or YELLOW on the left means the open pass "
                 "dropped its depth at the first EndScene)\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what);
          failed++;
        }
      }
      IDirect3DSurface9_UnlockRect(sys);
    }
    t_dev->lpVtbl->Present(t_dev, NULL, NULL, NULL, NULL);
    printf("DSL %s: %d failed\n", DSL_NAME, failed);
    fflush(stdout);
  }
  firstScene(0.4f);
}

int main(void) {
  t_init(DSL_NAME, W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &copyTex, NULL));
  copyS = t_level0(copyTex);
#ifdef DSL_MRT
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &rt1Tex, NULL));
  rt1S = t_level0(rt1Tex);
#endif
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  return t_loop(frame);
}
