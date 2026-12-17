/* In-pass partial depth clears on sampled depth-stencil textures (D16 shadow atlases with a NULL
 * colour target, and INTZ depth textures sampled by a vertex shader). Both the generic path
 * (inpassClear off: separate clear passes) and the swtor app profile / D9MT_INPASS_CLEAR=1
 * (in-pass partial clears) must produce identical pixels and frame hashes.
 *
 * Every frame renders four scenes into the 640x480 backbuffer (one 320x240 quadrant each):
 *  F1 (top-left):  sampled 256x256 D16 depth atlas + NULL colour target, entered on a plain
 *                  pending pass (after a StretchRect closes any open pass): a viewport-clipped
 *                  partial Clear(ZBUFFER, 0.8) BEFORE the first draw + draw at 0.25, then a
 *                  second partial Clear(ZBUFFER, 0.9) + draw at 0.3 in another quadrant within
 *                  the same pass. Untouched outside quadrants keep their seeded depths (0.75/0.2).
 *  F2 (top-right): same D16 atlas + NULL colour target sequence, entered while a disjoint pass
 *                  is active (exercises the pending-visit realize path under keepPassOverClearVisit
 *                  / appswtor, and the pending-pass path otherwise).
 *  G  (bot-left):  sampled 256x256 INTZ depth texture pre-seeded to 1.0 in memory, opened by a
 *                  draw, then partially cleared to 0.0 around its centre (in-pass clear), followed
 *                  in the same pass by a VTF draw (t_vs_vtf) reading the centre texel: prepareDraw's
 *                  closeIfDrawingSamplesDs must end the pass first so VTF reads 0.0 (GREEN on
 *                  the left half, not shifted right).
 *  H  (bot-right): sampled 256x256 INTZ depth texture pre-seeded to 0.0 in memory, read in the
 *                  open pass by a VTF draw (RED on the left half, setting dsSampled), followed by
 *                  a partial Clear(ZBUFFER, 1.0) around its centre (must take the separate-pass
 *                  path) and a second VTF draw (BLUE shifted right by +1.0).
 * Frame 1 reads the backbuffer back and prints a FAIL line for any mismatch. */
#include "t_common.h"

#define W 640
#define H 480
#define RED   0xff0000u
#define GREEN 0x00ff00u
#define BLUE  0x0000ffu

static IDirect3DSurface9 *backBuffer, *autoDs, *sys;
static IDirect3DSurface9 *nullRt, *d16S1, *d16S2, *rtDummyS, *rtScratchS, *rtGS, *rtHS, *intzGS, *intzHS;
static IDirect3DTexture9 *d16Tex1, *d16Tex2, *rtDummy, *rtScratch, *rtG, *rtH, *intzG, *intzH;
static int failed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void viewport(DWORD x, DWORD y, DWORD w, DWORD h) {
  D3DVIEWPORT9 vp = { x, y, w, h, 0.0f, 1.0f };
  IDirect3DDevice9_SetViewport(t_dev, &vp);
}

static void colour(unsigned rgb) {
  t_color((float)((rgb >> 16) & 255) / 255.0f, (float)((rgb >> 8) & 255) / 255.0f,
          (float)(rgb & 255) / 255.0f, 1.0f);
}

static void seed_atlas(IDirect3DSurface9 *ds) {
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, nullRt);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, ds);
  viewport(0, 0, 256, 256);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_ALWAYS);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 0.2f, 0);
  t_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.75f);
}

static void seed_depth(IDirect3DSurface9 *ds, float z) {
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, nullRt);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, ds);
  viewport(0, 0, 256, 256);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_ALWAYS);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, z, 0);
  t_quad(-1.0f, -1.0f, 1.0f, 1.0f, z);
}

static void run_atlas_clears(IDirect3DSurface9 *ds) {
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, nullRt);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, ds);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
  viewport(0, 0, 128, 128);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 0.8f, 0);
  t_quad(0.0f, -1.0f, 1.0f, 1.0f, 0.25f);
  viewport(128, 128, 128, 128);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 0.9f, 0);
  t_quad(-1.0f, -1.0f, 1.0f, 0.0f, 0.3f);
}

static void frame(int n) {
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  IDirect3DDevice9_SetTexture(t_dev, D3DVERTEXTEXTURESAMPLER0, NULL);
  rs(D3DRS_SCISSORTESTENABLE, FALSE);
  rs(D3DRS_CULLMODE, D3DCULL_NONE);
  rs(D3DRS_STENCILENABLE, FALSE);
  rs(D3DRS_COLORWRITEENABLE, 0xf);

  /* Pre-fill both D16 atlases (0.75 top-right, 0.2 elsewhere) and both INTZ textures (G: 1.0,
   * H: 0.0) in prior passes so memory holds known depth values before F1/F2/G/H run. */
  seed_atlas(d16S1);
  seed_atlas(d16S2);
  if (intzG) seed_depth(intzGS, 1.0f);
  if (intzH) seed_depth(intzHS, 0.0f);

  /* F1: close the seed pass via StretchRect so no pass is active (plain pending-pass path even
   * under keepPassOverClearVisit), then run two partial clears + draws on d16Tex1. */
  T_CHECK(IDirect3DDevice9_StretchRect(t_dev, rtDummyS, NULL, rtScratchS, NULL, D3DTEXF_NONE));
  run_atlas_clears(d16S1);

  /* F2: open an active pass on disjoint targets (rtDummyS, no DS), then switch to NULL RT +
   * d16Tex2 so keepPassOverClearVisit forms a pending visit realized by the first partial clear. */
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, rtDummyS);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, NULL);
  viewport(0, 0, 64, 64);
  rs(D3DRS_ZENABLE, D3DZB_FALSE);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET, 0xff202020u, 1.0f, 0);
  colour(RED);
  t_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.5f);
  run_atlas_clears(d16S2);

  /* G: INTZ pre-seeded to 1.0 in memory, active pass, in-pass partial clear to 0.0 at centre,
   * then VTF draw sampling INTZ in the same pass (must trigger closeIfDrawingSamplesDs). */
  if (intzG) {
    IDirect3DDevice9_SetRenderTarget(t_dev, 0, rtGS);
    IDirect3DDevice9_SetDepthStencilSurface(t_dev, intzGS);
    viewport(0, 0, 256, 256);
    rs(D3DRS_ZENABLE, D3DZB_FALSE);
    rs(D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
    rs(D3DRS_COLORWRITEENABLE, 0);
    t_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.5f);
    viewport(64, 64, 128, 128);
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 0.0f, 0);
    viewport(0, 0, 256, 256);
    rs(D3DRS_COLORWRITEENABLE, 0xf);
    IDirect3DDevice9_SetTexture(t_dev, D3DVERTEXTEXTURESAMPLER0, (IDirect3DBaseTexture9 *)intzG);
    IDirect3DDevice9_SetVertexShader(t_dev, t_vs_vtf);
    colour(GREEN);
    t_quad(-0.75f, -0.5f, -0.25f, 0.5f, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, D3DVERTEXTEXTURESAMPLER0, NULL);
    IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  }

  /* H: INTZ pre-seeded to 0.0 in memory, sampled via VTF in open pass (sets dsSampled), then
   * partial clear to 1.0 at centre (must refuse in-pass clear), then second VTF draw reads 1.0. */
  if (intzH) {
    IDirect3DDevice9_SetRenderTarget(t_dev, 0, rtHS);
    IDirect3DDevice9_SetDepthStencilSurface(t_dev, intzHS);
    viewport(0, 0, 256, 256);
    rs(D3DRS_ZENABLE, D3DZB_FALSE);
    rs(D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u, 0.0f, 0);
    IDirect3DDevice9_SetTexture(t_dev, D3DVERTEXTEXTURESAMPLER0, (IDirect3DBaseTexture9 *)intzH);
    IDirect3DDevice9_SetVertexShader(t_dev, t_vs_vtf);
    colour(RED);
    t_quad(-0.75f, -0.5f, -0.25f, 0.5f, 0.5f);
    viewport(64, 64, 128, 128);
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
    viewport(0, 0, 256, 256);
    colour(BLUE);
    t_quad(-0.75f, -0.5f, -0.25f, 0.5f, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, D3DVERTEXTEXTURESAMPLER0, NULL);
    IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  }

  /* Composite the four scenes into the four quadrants of the backbuffer. */
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, backBuffer);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, autoDs);
  viewport(0, 0, W, H);
  rs(D3DRS_ZENABLE, D3DZB_FALSE);
  rs(D3DRS_ZWRITEENABLE, FALSE);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xff101018u, 1.0f, 0);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
  t_tex_zw(0.5f, 1.0f);
  IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)d16Tex1);
  t_quad(-1.0f, 0.0f, 0.0f, 1.0f, 0.5f);
  IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)d16Tex2);
  t_quad(0.0f, 0.0f, 1.0f, 1.0f, 0.5f);
  if (intzG) {
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)rtG);
    t_quad(-1.0f, -1.0f, 0.0f, 0.0f, 0.5f);
  }
  if (intzH) {
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)rtH);
    t_quad(0.0f, -1.0f, 1.0f, 0.0f, 0.5f);
  }
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  IDirect3DDevice9_EndScene(t_dev);

  if (n == 1) {
    static const struct { int x, y; unsigned rgb; const char *what; } px[] = {
      {  40,  60, 0xffffffu, "F1 pending: rect 1 cleared before first draw (0.8)" },
      { 120,  60, 0x000000u, "F1 pending: rect 1 drawn after clear (0.25)" },
      { 240,  60, 0xffffffu, "F1 pending: outside top-right preserved (0.75)" },
      {  80, 180, 0x000000u, "F1 pending: outside bottom-left preserved (0.2)" },
      { 240, 150, 0xffffffu, "F1 pending: rect 2 cleared in-pass (0.9)" },
      { 240, 210, 0x000000u, "F1 pending: rect 2 drawn after clear (0.3)" },
      { 360,  60, 0xffffffu, "F2 visit: rect 1 cleared before first draw (0.8)" },
      { 440,  60, 0x000000u, "F2 visit: rect 1 drawn after clear (0.25)" },
      { 560,  60, 0xffffffu, "F2 visit: outside top-right preserved (0.75)" },
      { 400, 180, 0x000000u, "F2 visit: outside bottom-left preserved (0.2)" },
      { 560, 150, 0xffffffu, "F2 visit: rect 2 cleared in-pass (0.9)" },
      { 560, 210, 0x000000u, "F2 visit: rect 2 drawn after clear (0.3)" },
    };
    D3DLOCKED_RECT lr;
    T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
    T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    for (size_t i = 0; i < sizeof(px) / sizeof(px[0]); i++) {
      const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)px[i].y * lr.Pitch + px[i].x * 4) & 0xffffffu;
      printf("IPCA pixel %d,%d %06x (want %06x) %s\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what);
      if (got != px[i].rgb) {
        printf("FAIL pixel %d,%d: %06x, want %06x (%s)\n", px[i].x, px[i].y, got, px[i].rgb, px[i].what);
        failed++;
      }
    }
    if (intzG && intzH) {
      static const struct { int x, y; unsigned rgb; const char *what; } vpx[] = {
        {  80, 360, GREEN,     "G VTF after in-pass clear: read 0.0 (left half)" },
        { 240, 360, 0x000000u, "G VTF after in-pass clear: not shifted right" },
        { 400, 360, RED,       "H VTF before partial clear: read 0.0 (left half)" },
        { 560, 360, BLUE,      "H VTF after partial clear: read 1.0 (shifted right)" },
      };
      for (size_t i = 0; i < sizeof(vpx) / sizeof(vpx[0]); i++) {
        const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)vpx[i].y * lr.Pitch + vpx[i].x * 4) & 0xffffffu;
        printf("IPCA pixel %d,%d %06x (want %06x) %s\n", vpx[i].x, vpx[i].y, got, vpx[i].rgb, vpx[i].what);
        if (got != vpx[i].rgb) {
          printf("FAIL pixel %d,%d: %06x, want %06x (%s)\n", vpx[i].x, vpx[i].y, got, vpx[i].rgb, vpx[i].what);
          failed++;
        }
      }
    } else {
      printf("IPCA no INTZ: cases G/H skipped\n");
    }
    IDirect3DSurface9_UnlockRect(sys);
    printf("IPCA d9mt_inpass_clear_atlas: %d failed\n", failed);
    fflush(stdout);
  }
}

int main(void) {
  t_init("d9mt_inpass_clear_atlas", W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
  T_CHECK(IDirect3DDevice9_GetDepthStencilSurface(t_dev, &autoDs));
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  T_CHECK(IDirect3DDevice9_CreateRenderTarget(t_dev, 256, 256, (D3DFORMAT)MAKEFOURCC('N', 'U', 'L', 'L'),
                                              D3DMULTISAMPLE_NONE, 0, FALSE, &nullRt, NULL));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, 256, 256, 1, D3DUSAGE_DEPTHSTENCIL, D3DFMT_D16,
                                         D3DPOOL_DEFAULT, &d16Tex1, NULL));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, 256, 256, 1, D3DUSAGE_DEPTHSTENCIL, D3DFMT_D16,
                                         D3DPOOL_DEFAULT, &d16Tex2, NULL));
  d16S1 = t_level0(d16Tex1);
  d16S2 = t_level0(d16Tex2);
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, 64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                         D3DPOOL_DEFAULT, &rtDummy, NULL));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, 64, 64, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                         D3DPOOL_DEFAULT, &rtScratch, NULL));
  rtDummyS = t_level0(rtDummy);
  rtScratchS = t_level0(rtScratch);
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, 256, 256, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                         D3DPOOL_DEFAULT, &rtG, NULL));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, 256, 256, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                         D3DPOOL_DEFAULT, &rtH, NULL));
  rtGS = t_level0(rtG);
  rtHS = t_level0(rtH);
  if (FAILED(IDirect3DDevice9_CreateTexture(t_dev, 256, 256, 1, D3DUSAGE_DEPTHSTENCIL,
                                            (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z'),
                                            D3DPOOL_DEFAULT, &intzG, NULL)))
    intzG = NULL;
  if (FAILED(IDirect3DDevice9_CreateTexture(t_dev, 256, 256, 1, D3DUSAGE_DEPTHSTENCIL,
                                            (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z'),
                                            D3DPOOL_DEFAULT, &intzH, NULL)))
    intzH = NULL;
  if (intzG) intzGS = t_level0(intzG);
  if (intzH) intzHS = t_level0(intzH);
  IDirect3DDevice9_SetSamplerState(t_dev, D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetSamplerState(t_dev, D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetSamplerState(t_dev, D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
  return t_loop(frame);
}
