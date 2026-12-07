/* C11: indoor shadow<->lit pass reordering with lazy shadow-map renaming (ADR-0009).
 * With reorderShadowVisits (D9MT_REORDER_SHADOW_VISITS=1), drawing depth-only shadow visits
 * into a sampled depth-stencil texture (INTZ) lazily rename the shadow texture at first draw
 * and encode ahead of the open scene pass so all lit segments merge into one scene pass.
 * SR_MSAA (code_shadow_reorder_msaa.c) renders the scene into a 4x MSAA colour+depth pair
 * and resolves into the back buffer with StretchRect.
 *
 * Every frame:
 *  - shadowOld (INTZ) is drawn once with TL occluded before the scene pass opens.
 *  - Frame-start full clear (TARGET | ZBUFFER | STENCIL) clears (shadowRt, shadowDs) before
 *    the scene pass opens; Light 0 then draws into shadowDs WITHOUT its own clear (tests
 *    lazy renaming after an earlier frame-start clear).
 *  - Six shadow<->lit alternations run inside one scene pass, with clear-only visits
 *    interleaved (which must not consume pool backings). Inside each drawing visit the test
 *    changes COLORWRITEENABLE=0, CULLMODE=CW, DEPTHBIAS/SLOPESCALEDEPTHBIAS, and viewport;
 *    returning to the scene pass restores COLORWRITEENABLE=0xF, CULLMODE=CCW, zero bias, and
 *    full viewport, then samples shadowDs and draws a RED CCW indicator quad.
 *  - Each light k encodes a distinct 4-quadrant depth pattern (z=0.0 occluded -> 0x000000,
 *    cleared z=1.0 -> 0xffffff), so every lit cell proves it read its own renamed backing
 *    and that earlier lit segments kept their older backings.
 *  - Cell 6 samples shadowOld after all 6 renames of shadowDs. */
#include "t_common.h"

#ifndef SR_NAME
#define SR_NAME "d9mt_shadow_reorder"
#endif

#define FOURCC(a, b, c, d) ((D3DFORMAT)MAKEFOURCC(a, b, c, d))

#define W 640
#define H 480
#define SZ 128

#define BLACK 0x000000u
#define WHITE 0xffffffu
#define RED   0xff0000u
#define GREY  0x404040u
#define BG    0x181828u

static IDirect3DSurface9 *backBuffer, *autoDs, *sceneRt, *sceneDs, *sys;
static IDirect3DTexture9 *shadowRtTex, *shadowDsTex, *shadowOldTex;
static IDirect3DSurface9 *shadowRt, *shadowDs, *shadowOldDs;
static int failed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static DWORD f2dw(float f) {
  DWORD d;
  memcpy(&d, &f, sizeof(d));
  return d;
}

static void colour(unsigned rgb) {
  t_color((float)((rgb >> 16) & 255) / 255.0f,
          (float)((rgb >> 8) & 255) / 255.0f,
          (float)(rgb & 255) / 255.0f, 1.0f);
}

/* CCW quad in screen space (survives D3DCULL_CW, culled under D3DCULL_CCW). */
static void quad_ccw(float x0, float y0, float x1, float y1, float z) {
  struct TVertex v[4] = {
      {x0, y1, z, 0.0f, 0.0f}, {x0, y0, z, 0.0f, 1.0f},
      {x1, y1, z, 1.0f, 0.0f}, {x1, y0, z, 1.0f, 1.0f},
  };
  T_CHECK(IDirect3DDevice9_DrawPrimitiveUP(t_dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0])));
}

/* Scene-space pixel rectangle using CW winding (survives D3DCULL_CCW, culled under D3DCULL_CW). */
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
  rs(D3DRS_CULLMODE, D3DCULL_CCW);
  rs(D3DRS_DEPTHBIAS, f2dw(0.0f));
  rs(D3DRS_SLOPESCALEDEPTHBIAS, f2dw(0.0f));
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, FALSE);
  rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
}

static void bind_shadow(IDirect3DSurface9 *ds) {
  D3DVIEWPORT9 vp = {0, 0, SZ, SZ, 0.0f, 1.0f};
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, shadowRt);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, ds);
  IDirect3DDevice9_SetViewport(t_dev, &vp);
  rs(D3DRS_COLORWRITEENABLE, 0);
  rs(D3DRS_CULLMODE, D3DCULL_CW);
  rs(D3DRS_DEPTHBIAS, f2dw(0.0001f));
  rs(D3DRS_SLOPESCALEDEPTHBIAS, f2dw(1.0f));
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
}

/* Draw occluded quadrants (bit 0=TL, 1=TR, 2=BL, 3=BR) at z=0.0 into the bound shadow DS. */
static void draw_shadow_mask(unsigned mask) {
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  colour(WHITE);
  if (mask & 1u) quad_ccw(-1.0f,  0.0f,  0.0f,  1.0f, 0.0f); /* TL */
  if (mask & 2u) quad_ccw( 0.0f,  0.0f,  1.0f,  1.0f, 0.0f); /* TR */
  if (mask & 4u) quad_ccw(-1.0f, -1.0f,  0.0f,  0.0f, 0.0f); /* BL */
  if (mask & 8u) quad_ccw( 0.0f, -1.0f,  1.0f,  0.0f, 0.0f); /* BR */
}

static const unsigned kPatterns[6] = {
  1u,        /* Light 0: TL (no visit clear; follows frame-start clear) */
  2u,        /* Light 1: TR */
  4u,        /* Light 2: BL */
  8u,        /* Light 3: BR */
  1u | 4u,   /* Light 4: TL + BL (left half) */
  2u | 8u,   /* Light 5: TR + BR (right half) */
};
static const unsigned kOldPattern = 1u | 8u; /* shadowOld: TL + BR diagonal */

static void cell_xy(int idx, int *ox, int *oy) {
  *ox = 20 + (idx % 4) * 150;
  *oy = 20 + (idx / 4) * 160;
}

static void frame(int n) {
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  rs(D3DRS_STENCILENABLE, FALSE);
  rs(D3DRS_ALPHABLENDENABLE, FALSE);
  rs(D3DRS_ALPHATESTENABLE, FALSE);
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);

  /* Render shadowOld once before the scene pass opens. */
  bind_shadow(shadowOldDs);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
  draw_shadow_mask(kOldPattern);

  /* Frame-start full clear of the shared shadow map (TARGET | ZBUFFER | STENCIL). */
  bind_shadow(shadowDs);
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);

  /* Open scene pass and draw GREY backdrop at z=0.8. */
  bind_scene();
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
                         0xff000000u | BG, 1.0f, 0);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  colour(GREY);
  scene_rect(0, 0, W, H, 0.8f);
  rs(D3DRS_ZWRITEENABLE, FALSE);

  for (int k = 0; k < 6; k++) {
    /* Interleave clear-only visits before Lights 1 and 4 (must not consume pool backings). */
    if (k == 1 || k == 4) {
      bind_shadow(shadowDs);
      IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
      bind_scene();
    }

    /* Drawing shadow visit for light k. Light 0 omits Clear (uses frame-start clear). */
    bind_shadow(shadowDs);
    if (k > 0)
      IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_shadow_mask(kPatterns[k]);

    /* Return to scene pass, sample shadowDs into cell k, and draw RED CCW state check. */
    bind_scene();
    int cx, cy;
    cell_xy(k, &cx, &cy);
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(cx, cy, 100, 100, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);

    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
    colour(RED);
    scene_rect(cx + 106, cy + 30, 24, 40, 0.5f);
  }

  /* Sample shadowOld into cell 6 after 6 renames of shadowDs. */
  {
    int cx, cy;
    cell_xy(6, &cx, &cy);
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowOldTex);
    scene_rect(cx, cy, 100, 100, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  }

  IDirect3DDevice9_EndScene(t_dev);

  if (sceneRt != backBuffer)
    T_CHECK(IDirect3DDevice9_StretchRect(t_dev, sceneRt, NULL, backBuffer, NULL, D3DTEXF_NONE));

  if (n == 1) {
    D3DLOCKED_RECT lr;
    T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
    T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    static const int qx[4] = {25, 75, 25, 75};
    static const int qy[4] = {25, 25, 75, 75};
    for (int k = 0; k < 7; k++) {
      int cx, cy;
      cell_xy(k, &cx, &cy);
      const unsigned mask = k < 6 ? kPatterns[k] : kOldPattern;
      for (int q = 0; q < 4; q++) {
        const int x = cx + qx[q], y = cy + qy[q];
        const unsigned want = (mask & (1u << q)) ? BLACK : WHITE;
        const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)y * lr.Pitch + x * 4) & 0xffffffu;
        if (got != want) {
          printf("FAIL cell %d q%d (%d,%d): %06x, want %06x\n", k, q, x, y, got, want);
          failed++;
        }
      }
      if (k < 6) {
        const int rx = cx + 118, ry = cy + 50;
        const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)ry * lr.Pitch + rx * 4) & 0xffffffu;
        if (got != RED) {
          printf("FAIL state indicator %d (%d,%d): %06x, want %06x\n", k, rx, ry, got, RED);
          failed++;
        }
      }
    }
    {
      const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)440 * lr.Pitch + 320 * 4) & 0xffffffu;
      if (got != GREY) {
        printf("FAIL backdrop (320,440): %06x, want %06x\n", got, GREY);
        failed++;
      }
    }
    IDirect3DSurface9_UnlockRect(sys);
    printf("SR %s: %d failed\n", SR_NAME, failed);
    fflush(stdout);
  }
}

int main(void) {
  t_init(SR_NAME, W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
  T_CHECK(IDirect3DDevice9_GetDepthStencilSurface(t_dev, &autoDs));
#ifdef SR_MSAA
  T_CHECK(IDirect3DDevice9_CreateRenderTarget(t_dev, W, H, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &sceneRt, NULL));
  T_CHECK(IDirect3DDevice9_CreateDepthStencilSurface(t_dev, W, H, D3DFMT_D24S8, D3DMULTISAMPLE_4_SAMPLES, 0, FALSE, &sceneDs, NULL));
#else
  sceneRt = backBuffer;
  sceneDs = autoDs;
#endif
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, SZ, SZ, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &shadowRtTex, NULL));
  shadowRt = t_level0(shadowRtTex);
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, SZ, SZ, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC('I', 'N', 'T', 'Z'), D3DPOOL_DEFAULT, &shadowDsTex, NULL));
  shadowDs = t_level0(shadowDsTex);
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, SZ, SZ, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC('I', 'N', 'T', 'Z'), D3DPOOL_DEFAULT, &shadowOldTex, NULL));
  shadowOldDs = t_level0(shadowOldTex);
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  return t_loop(frame);
}
