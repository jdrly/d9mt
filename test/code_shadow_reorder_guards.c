/* C11 guard-miss fallback tests (ADR-0009): each of frames 1..5 starts with shadow
 * reordering active and triggers one distinct guard miss mid-sequence, verifying exact pixels
 * against D3D9 order (D9MT_REORDER_SHADOW_VISITS=0 vs 1):
 *   Frame 1: StretchRect of the scene RT mid-sequence (between Light 1 and Light 2)
 *   Frame 2: Shadow visit sampling the scene RT via alpha-test (must observe scene writes)
 *   Frame 3: Two drawing visits back-to-back into the same shadow DS with no clear and no lit
 *            pass in between (must preserve both visits' depth geometry)
 *   Frame 4: Occlusion query Begin/End + GetData(FLUSH) mid-sequence
 *   Frame 5: GetRenderTargetData CPU readback of the scene RT mid-sequence */
#include "t_common.h"

#define FOURCC(a, b, c, d) ((D3DFORMAT)MAKEFOURCC(a, b, c, d))

#define W 640
#define H 480
#define SZ 128

#define BLACK 0x000000u
#define WHITE 0xffffffu
#define GREY  0x404040u
#define BG    0x181828u

static IDirect3DSurface9 *backBuffer, *autoDs, *sceneRt, *sceneDs, *sys, *sysArgb, *snapSurf, *shadowRt, *shadowDs;
static IDirect3DTexture9 *sceneTex, *snapTex, *shadowRtTex, *shadowDsTex;
static IDirect3DQuery9 *occQuery;
static int failed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void colour_rgba(float r, float g, float b, float a) { t_color(r, g, b, a); }

static void scene_rect(int x, int y, int w, int h, float z) {
  t_quad((float)x / (W / 2) - 1.0f, 1.0f - (float)(y + h) / (H / 2),
         (float)(x + w) / (W / 2) - 1.0f, 1.0f - (float)y / (H / 2), z);
}

static void bind_scene(void) {
  D3DVIEWPORT9 vp = {0, 0, W, H, 0.0f, 1.0f};
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, sceneRt);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, sceneDs);
  IDirect3DDevice9_SetViewport(t_dev, &vp);
  rs(D3DRS_COLORWRITEENABLE, 0xf);
  rs(D3DRS_CULLMODE, D3DCULL_NONE);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, FALSE);
  rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
  rs(D3DRS_ALPHATESTENABLE, FALSE);
}

static void bind_shadow(void) {
  D3DVIEWPORT9 vp = {0, 0, SZ, SZ, 0.0f, 1.0f};
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, shadowRt);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, shadowDs);
  IDirect3DDevice9_SetViewport(t_dev, &vp);
  rs(D3DRS_COLORWRITEENABLE, 0);
  rs(D3DRS_CULLMODE, D3DCULL_NONE);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
  rs(D3DRS_ALPHATESTENABLE, FALSE);
}

static void draw_mask(unsigned mask) {
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  colour_rgba(1.0f, 1.0f, 1.0f, 1.0f);
  if (mask & 1u) t_quad(-1.0f,  0.0f,  0.0f,  1.0f, 0.0f); /* TL */
  if (mask & 2u) t_quad( 0.0f,  0.0f,  1.0f,  1.0f, 0.0f); /* TR */
  if (mask & 4u) t_quad(-1.0f, -1.0f,  0.0f,  0.0f, 0.0f); /* BL */
  if (mask & 8u) t_quad( 0.0f, -1.0f,  1.0f,  0.0f, 0.0f); /* BR */
}

static unsigned px_at(const D3DLOCKED_RECT *lr, int x, int y) {
  return *(const DWORD *)((const char *)lr->pBits + (size_t)y * lr->Pitch + x * 4) & 0xffffffu;
}

static void check_cell(const D3DLOCKED_RECT *lr, int cx, int cy, unsigned mask, const char *tag) {
  static const int qx[4] = {25, 75, 25, 75};
  static const int qy[4] = {25, 25, 75, 75};
  for (int q = 0; q < 4; q++) {
    const unsigned want = (mask & (1u << q)) ? BLACK : WHITE;
    const unsigned got = px_at(lr, cx + qx[q], cy + qy[q]);
    if (got != want) {
      printf("FAIL %s q%d (%d,%d): %06x, want %06x\n", tag, q, cx + qx[q], cy + qy[q], got, want);
      failed++;
    }
  }
}

static void frame(int n) {
  const int mode = ((n - 1) % 5) + 1;
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  rs(D3DRS_STENCILENABLE, FALSE);
  rs(D3DRS_ALPHABLENDENABLE, FALSE);
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);

  /* Clear scene with alpha = 0 so mode 2 can drive alpha-test from scene alpha. */
  bind_scene();
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
                         BG, 1.0f, 0);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  colour_rgba(0.25f, 0.25f, 0.25f, 0.0f);
  scene_rect(0, 0, W, H, 0.8f);

  if (mode == 1) {
    /* Guard miss 1: StretchRect of sceneRt mid-sequence (between Light 1 and Light 2). */
    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(1u); /* TL */
    bind_scene();
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(20, 20, 100, 100, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);

    /* Mid-sequence StretchRect must observe Light 1 (cell 0) and NOT Light 2 (cell 1). */
    T_CHECK(IDirect3DDevice9_StretchRect(t_dev, sceneRt, NULL, snapSurf, NULL, D3DTEXF_NONE));

    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(2u); /* TR */
    bind_scene();
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(140, 20, 100, 100, 0.5f);

    /* Display snapshot in lower half so hash & pixel checks verify StretchRect contents. */
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)snapTex);
    scene_rect(20, 200, 320, 240, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  } else if (mode == 2) {
    /* Guard miss 2: shadow visit samples sceneTex via alpha-test (alpha=1 in top half of scene). */
    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(1u); /* Light 1: TL */
    bind_scene();
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
    colour_rgba(1.0f, 1.0f, 1.0f, 1.0f);
    scene_rect(0, 0, W, H / 2, 0.6f); /* top half gets alpha=1.0; bottom stays alpha=0.0 */

    /* Visit 2 samples sceneTex with ALPHATEST > 128 -> must write depth 0 only in top half! */
    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)sceneTex);
    rs(D3DRS_ALPHATESTENABLE, TRUE);
    rs(D3DRS_ALPHAFUNC, D3DCMP_GREATER);
    rs(D3DRS_ALPHAREF, 128);
    t_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.0f);
    rs(D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);

    bind_scene();
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(20, 260, 100, 100, 0.5f); /* top=BLACK, bottom=WHITE -> mask 1|2 */
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  } else if (mode == 3) {
    /* Guard miss 3: two drawing visits back-to-back into shadowDs with NO clear & NO lit pass. */
    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(1u | 4u); /* Visit A: left half */
    bind_scene();       /* return to scene targets, no draw */

    bind_shadow();      /* Visit B: NO clear! Adds bottom half */
    draw_mask(4u | 8u);
    bind_scene();

    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(20, 20, 100, 100, 0.5f); /* must have TL|BL|BR occluded, TR lit */
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  } else if (mode == 4) {
    /* Guard miss 4: occlusion query mid-sequence. */
    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(1u);
    bind_scene();
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(20, 20, 100, 100, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);

    T_CHECK(IDirect3DQuery9_Issue(occQuery, D3DISSUE_BEGIN));
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
    colour_rgba(0.0f, 1.0f, 0.0f, 1.0f);
    scene_rect(300, 20, 80, 80, 0.5f);
    T_CHECK(IDirect3DQuery9_Issue(occQuery, D3DISSUE_END));
    DWORD samples = 0;
    while (IDirect3DQuery9_GetData(occQuery, &samples, sizeof(samples), D3DGETDATA_FLUSH) == S_FALSE)
      Sleep(0);
    if (samples == 0) {
      printf("FAIL mode 4: occlusion query returned 0 samples\n");
      failed++;
    }

    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(8u);
    bind_scene();
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(140, 20, 100, 100, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  } else {
    /* Guard miss 5: GetRenderTargetData CPU readback of sceneRt mid-sequence. */
    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(4u);
    bind_scene();
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(20, 20, 100, 100, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);

    if (n == 5) {
      D3DLOCKED_RECT mid;
      T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, sceneRt, sysArgb));
      T_CHECK(IDirect3DSurface9_LockRect(sysArgb, &mid, NULL, D3DLOCK_READONLY));
      check_cell(&mid, 20, 20, 4u, "mode5-mid");
      const unsigned p = px_at(&mid, 165, 45);
      if (p != GREY) {
        printf("FAIL mode5-mid untouched cell1 (165,45): %06x, want %06x\n", p, GREY);
        failed++;
      }
      IDirect3DSurface9_UnlockRect(sysArgb);
    }

    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(2u);
    bind_scene();
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(140, 20, 100, 100, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  }

  IDirect3DDevice9_EndScene(t_dev);
  T_CHECK(IDirect3DDevice9_StretchRect(t_dev, sceneRt, NULL, backBuffer, NULL, D3DTEXF_NONE));

  if (n <= 5) {
    D3DLOCKED_RECT lr;
    T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
    T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    if (mode == 1) {
      check_cell(&lr, 20, 20, 1u, "mode1-L1");
      check_cell(&lr, 140, 20, 2u, "mode1-L2");
      /* In the 320x240 half-scale snapshot at (20,200): cell 0 (20..120) maps to 30..80,
       * cell 1 (140..240) maps to 90..140 and must still be GREY (drawn after StretchRect). */
      const unsigned snapL1TL = px_at(&lr, 42, 222);
      const unsigned snapL1TR = px_at(&lr, 68, 222);
      const unsigned snapL2   = px_at(&lr, 115, 235);
      if (snapL1TL != BLACK || snapL1TR != WHITE || snapL2 != GREY) {
        printf("FAIL mode1-snap: L1TL=%06x L1TR=%06x L2=%06x\n", snapL1TL, snapL1TR, snapL2);
        failed++;
      }
    } else if (mode == 2) {
      check_cell(&lr, 20, 260, 1u | 2u, "mode2-visitSamplesScene");
    } else if (mode == 3) {
      check_cell(&lr, 20, 20, 1u | 4u | 8u, "mode3-backToBackNoClear");
    } else if (mode == 4) {
      check_cell(&lr, 20, 20, 1u, "mode4-L1");
      check_cell(&lr, 140, 20, 8u, "mode4-L2");
    } else {
      check_cell(&lr, 20, 20, 4u, "mode5-L1");
      check_cell(&lr, 140, 20, 2u, "mode5-L2");
    }
    IDirect3DSurface9_UnlockRect(sys);
    if (n == 5) {
      printf("SR guards: %d failed\n", failed);
      fflush(stdout);
    }
  }
}

int main(void) {
  t_init("d9mt_shadow_reorder_guards", W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
  T_CHECK(IDirect3DDevice9_GetDepthStencilSurface(t_dev, &autoDs));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &sceneTex, NULL));
  sceneRt = t_level0(sceneTex);
  sceneDs = autoDs;
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &snapTex, NULL));
  snapSurf = t_level0(snapTex);
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, SZ, SZ, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &shadowRtTex, NULL));
  shadowRt = t_level0(shadowRtTex);
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, SZ, SZ, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC('I', 'N', 'T', 'Z'), D3DPOOL_DEFAULT, &shadowDsTex, NULL));
  shadowDs = t_level0(shadowDsTex);
  T_CHECK(IDirect3DDevice9_CreateQuery(t_dev, D3DQUERYTYPE_OCCLUSION, &occQuery));
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sysArgb, NULL));
  return t_loop(frame);
}
