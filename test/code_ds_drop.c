/* C8: a pass that never uses the bound depth-stencil leaves it out (the app profile's
 * dropUnusedDepthAttachment: the `swtor` app profile, or D9MT_DROP_UNUSED_DEPTH_ATTACHMENT=1). Its
 * contents must survive such a pass, and a pass that uses only the stencil, or counts an occlusion
 * query, keeps it. DSP_MSAA (code_ds_drop_msaa.c) renders into 4x targets and a 4x D24S8 surface and
 * resolves them with StretchRect.
 *
 * Every frame, with one depth-stencil surface bound throughout:
 *  A. the scene: clear everything, then GREEN over the left half at z 0.4 with depth writes and
 *     stencil REPLACE 1;
 *  B. target B: MAGENTA with the depth test on (ALWAYS, no writes), so that pass keeps the
 *     depth-stencil. Then a target-only clear starts a second pass on the same targets, and YELLOW goes
 *     over everything with depth and stencil off. No draw in it uses the depth-stencil: with the field it
 *     is left out (att_trace shows ds-left-out for it, and not for the first);
 *  S. target S: a target-only clear, then CYAN over everything with depth off and stencil EQUAL 1.
 *     Only the stencil is used, so the pass keeps it: CYAN on the left half only;
 *  Q. target Q: a target-only clear, then an occlusion query around MAGENTA over everything with depth
 *     and stencil off. The query makes the pass keep the depth-stencil (no pixel shows that; the
 *     STATS dsDrop count and att_trace do);
 *  C. the scene again, no clear: RED over everything at z 0.6 with ZFUNC LESS (hidden by A's depth on
 *     the left), BLUE over the top half with depth ALWAYS and stencil EQUAL 1 (A's stencil: top left
 *     only), then B, S and Q sampled into cells.
 * Frame 1 reads the back buffer back and prints a FAIL line for each pixel that differs. */
#include "t_common.h"

#ifndef DSP_NAME
#define DSP_NAME "d9mt_ds_drop"
#endif

#define W 640
#define H 480
#define RED     0xff0000u
#define GREEN   0x00ff00u
#define BLUE    0x0000ffu
#define YELLOW  0xffff00u
#define CYAN    0x00ffffu
#define MAGENTA 0xff00ffu
#define BLACK   0x000000u
#define BG      0x181828u

static IDirect3DSurface9 *backBuffer, *sys, *sceneRt, *sceneDs;
static IDirect3DSurface9 *rtSurf[3], *texSurf[3];   /* B, S, Q: the render targets and their texture levels */
static IDirect3DTexture9 *tex[3];
static IDirect3DQuery9 *query;
static int failed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void colour(unsigned rgb) {
  t_color((float)((rgb >> 16) & 255) / 255.0f, (float)((rgb >> 8) & 255) / 255.0f, (float)(rgb & 255) / 255.0f, 1.0f);
}

static void rect(int x, int y, int w, int h, float z) {
  t_quad((float)x / (W / 2) - 1.0f, 1.0f - (float)(y + h) / (H / 2),
         (float)(x + w) / (W / 2) - 1.0f, 1.0f - (float)y / (H / 2), z);
}

static void target(int k) {
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, k < 0 ? sceneRt : rtSurf[k]);
}

static void depthOff(void) {
  rs(D3DRS_ZENABLE, D3DZB_FALSE);
  rs(D3DRS_ZWRITEENABLE, FALSE);
  rs(D3DRS_STENCILENABLE, FALSE);
}

/* the texture a target ends up in (resolved first in the MSAA arm) */
static void resolve(int k) {
#ifdef DSP_MSAA
  T_CHECK(IDirect3DDevice9_StretchRect(t_dev, rtSurf[k], NULL, texSurf[k], NULL, D3DTEXF_NONE));
#else
  (void)k;
#endif
}

static void frame(int n) {
  DWORD samples = 0;
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, sceneDs);

  /* A */
  target(-1);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xff000000u | BG, 1.0f, 0);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_ALWAYS);
  rs(D3DRS_STENCILENABLE, TRUE);
  rs(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
  rs(D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
  rs(D3DRS_STENCILREF, 1);
  colour(GREEN);
  rect(0, 0, W / 2, H, 0.4f);

  /* B: a draw with the depth test on (always passing, no writes) keeps the first pass's depth-stencil.
   * The target-only clear after it starts a second pass on the same targets, where no draw uses it. */
  target(0);
  depthOff();
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_ALWAYS);
  colour(MAGENTA);
  rect(0, 0, W, H, 0.5f);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u | BLACK, 1.0f, 0);
  depthOff();
  colour(YELLOW);
  rect(0, 0, W, H, 0.5f);
  resolve(0);

  /* S: the stencil only */
  target(1);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u | BLACK, 1.0f, 0);
  depthOff();
  rs(D3DRS_STENCILENABLE, TRUE);
  rs(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
  rs(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
  colour(CYAN);
  rect(0, 0, W, H, 0.5f);
  resolve(1);

  /* Q: an occlusion query */
  target(2);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u | BLACK, 1.0f, 0);
  depthOff();
  T_CHECK(IDirect3DQuery9_Issue(query, D3DISSUE_BEGIN));
  colour(MAGENTA);
  rect(0, 0, W, H, 0.5f);
  T_CHECK(IDirect3DQuery9_Issue(query, D3DISSUE_END));
  resolve(2);

  /* C: the scene again, with A's depth and stencil */
  target(-1);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESS);
  colour(RED);
  rect(0, 0, W, H, 0.6f);
  rs(D3DRS_ZFUNC, D3DCMP_ALWAYS);
  rs(D3DRS_STENCILENABLE, TRUE);
  rs(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
  rs(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
  colour(BLUE);
  rect(0, 0, W, H / 2, 0.5f);
  depthOff();
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
  for (int k = 0; k < 3; k++) {
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)tex[k]);
    rect(340 + k * 100, 300, 80, 80, 0.5f);
  }
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  IDirect3DDevice9_EndScene(t_dev);

  if (sceneRt != backBuffer)
    T_CHECK(IDirect3DDevice9_StretchRect(t_dev, sceneRt, NULL, backBuffer, NULL, D3DTEXF_NONE));

  if (n == 1) {
    static const struct { int x, y; unsigned rgb; const char *what; } px[] = {
      {  80, 120, BLUE,    "C: top left, A's stencil after the pass without the depth-stencil" },
      {  80, 360, GREEN,   "C: bottom left, A's depth after the pass without the depth-stencil" },
      { 480, 120, RED,     "C: top right, depth 1 from A's clear" },
      { 380, 340, YELLOW,  "B: drawn without the depth-stencil" },
      { 450, 340, CYAN,    "S: left half, stencil 1" },
      { 510, 340, BLACK,   "S: right half, stencil 0" },
      { 580, 340, MAGENTA, "Q: drawn while the query counted" },
    };
    D3DLOCKED_RECT lr;
    const DWORD start = GetTickCount();
    HRESULT hr;
    while ((hr = IDirect3DQuery9_GetData(query, &samples, sizeof(samples), D3DGETDATA_FLUSH)) == S_FALSE) {
      if (GetTickCount() - start > 5000u) break;
    }
    if (hr != S_OK || samples == 0) {
      printf("FAIL Q: the occlusion query returned hr=%08lx samples=%lu\n", (unsigned long)hr, (unsigned long)samples);
      failed++;
    }
    T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
    T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    for (size_t i = 0; i < sizeof(px) / sizeof(px[0]); i++) {
      const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)px[i].y * lr.Pitch + px[i].x * 4) & 0xffffffu;
      printf("DSP pixel %d,%d %06x (want %06x) %s\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what);
      if (got != px[i].rgb) { printf("FAIL pixel %d,%d: %06x, want %06x (%s)\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what); failed++; }
    }
    IDirect3DSurface9_UnlockRect(sys);
    printf("DSP %s: %d failed (query samples %lu)\n", DSP_NAME, failed, (unsigned long)samples);
    fflush(stdout);
  }
}

int main(void) {
  t_init(DSP_NAME, W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
#ifdef DSP_MSAA
  T_CHECK(IDirect3DDevice9_CreateRenderTarget(t_dev, W, H, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &sceneRt, NULL));
  T_CHECK(IDirect3DDevice9_CreateDepthStencilSurface(t_dev, W, H, D3DFMT_D24S8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &sceneDs, NULL));
#else
  sceneRt = backBuffer;
  T_CHECK(IDirect3DDevice9_GetDepthStencilSurface(t_dev, &sceneDs));
#endif
  for (int k = 0; k < 3; k++) {
    T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &tex[k], NULL));
    texSurf[k] = t_level0(tex[k]);
#ifdef DSP_MSAA
    T_CHECK(IDirect3DDevice9_CreateRenderTarget(t_dev, W, H, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &rtSurf[k], NULL));
#else
    rtSurf[k] = texSurf[k];
#endif
  }
  T_CHECK(IDirect3DDevice9_CreateQuery(t_dev, D3DQUERYTYPE_OCCLUSION, &query));
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  return t_loop(frame);
}
