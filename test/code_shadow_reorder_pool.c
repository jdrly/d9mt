/* C11 pool exhaustion test (ADR-0009): 14 shadow<->lit alternations inside one scene pass
 * exceed the default shadow-map backing pool size (12). The first lights reorder and rename
 * lazily from the pool; once the pool is exhausted, d9mt logs once, closes the scene pass,
 * and renders the remaining lights in D3D9 order for the rest of the frame. Every one of the
 * 14 cells must match its unique 4-quadrant bitmask pattern identically with reordering on
 * and off. */
#include "t_common.h"

#define FOURCC(a, b, c, d) ((D3DFORMAT)MAKEFOURCC(a, b, c, d))

#define W 640
#define H 480
#define SZ 128
#define NLIGHTS 14

#define BLACK 0x000000u
#define WHITE 0xffffffu
#define BG    0x181828u

static IDirect3DSurface9 *backBuffer, *autoDs, *sys, *shadowRt, *shadowDs;
static IDirect3DTexture9 *shadowRtTex, *shadowDsTex;
static int failed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void scene_rect(int x, int y, int w, int h, float z) {
  t_quad((float)x / (W / 2) - 1.0f, 1.0f - (float)(y + h) / (H / 2),
         (float)(x + w) / (W / 2) - 1.0f, 1.0f - (float)y / (H / 2), z);
}

static void bind_scene(void) {
  D3DVIEWPORT9 vp = {0, 0, W, H, 0.0f, 1.0f};
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, backBuffer);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, autoDs);
  IDirect3DDevice9_SetViewport(t_dev, &vp);
  rs(D3DRS_COLORWRITEENABLE, 0xf);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, FALSE);
  rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
}

static void bind_shadow(void) {
  D3DVIEWPORT9 vp = {0, 0, SZ, SZ, 0.0f, 1.0f};
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, shadowRt);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, shadowDs);
  IDirect3DDevice9_SetViewport(t_dev, &vp);
  rs(D3DRS_COLORWRITEENABLE, 0);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
}

static void draw_mask(unsigned mask) {
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  t_color(1.0f, 1.0f, 1.0f, 1.0f);
  if (mask & 1u) t_quad(-1.0f,  0.0f,  0.0f,  1.0f, 0.0f);
  if (mask & 2u) t_quad( 0.0f,  0.0f,  1.0f,  1.0f, 0.0f);
  if (mask & 4u) t_quad(-1.0f, -1.0f,  0.0f,  0.0f, 0.0f);
  if (mask & 8u) t_quad( 0.0f, -1.0f,  1.0f,  0.0f, 0.0f);
}

static void cell_xy(int k, int *ox, int *oy) {
  *ox = 20 + (k % 5) * 120;
  *oy = 20 + (k / 5) * 140;
}

static void frame(int n) {
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  rs(D3DRS_CULLMODE, D3DCULL_NONE);
  rs(D3DRS_STENCILENABLE, FALSE);
  rs(D3DRS_ALPHABLENDENABLE, FALSE);
  rs(D3DRS_ALPHATESTENABLE, FALSE);
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);

  bind_scene();
  IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
                         0xff000000u | BG, 1.0f, 0);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  t_color(0.25f, 0.25f, 0.25f, 1.0f);
  scene_rect(0, 0, W, H, 0.8f);

  for (int k = 0; k < NLIGHTS; k++) {
    const unsigned mask = (unsigned)(k + 1); /* 1..14, all distinct 4-bit masks */
    bind_shadow();
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0);
    draw_mask(mask);

    bind_scene();
    int cx, cy;
    cell_xy(k, &cx, &cy);
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)shadowDsTex);
    scene_rect(cx, cy, 100, 100, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  }

  IDirect3DDevice9_EndScene(t_dev);

  if (n == 1) {
    D3DLOCKED_RECT lr;
    T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
    T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    static const int qx[4] = {25, 75, 25, 75};
    static const int qy[4] = {25, 25, 75, 75};
    for (int k = 0; k < NLIGHTS; k++) {
      int cx, cy;
      cell_xy(k, &cx, &cy);
      const unsigned mask = (unsigned)(k + 1);
      for (int q = 0; q < 4; q++) {
        const unsigned want = (mask & (1u << q)) ? BLACK : WHITE;
        const unsigned got = *(const DWORD *)((const char *)lr.pBits + (size_t)(cy + qy[q]) * lr.Pitch + (cx + qx[q]) * 4) & 0xffffffu;
        if (got != want) {
          printf("FAIL light %d q%d (%d,%d): %06x, want %06x\n", k, q, cx + qx[q], cy + qy[q], got, want);
          failed++;
        }
      }
    }
    IDirect3DSurface9_UnlockRect(sys);
    printf("SR pool: %d failed\n", failed);
    fflush(stdout);
  }
}

int main(void) {
  t_init("d9mt_shadow_reorder_pool", W, H);
  T_CHECK(IDirect3DDevice9_GetBackBuffer(t_dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuffer));
  T_CHECK(IDirect3DDevice9_GetDepthStencilSurface(t_dev, &autoDs));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, SZ, SZ, 1, D3DUSAGE_RENDERTARGET, D3DFMT_R32F, D3DPOOL_DEFAULT, &shadowRtTex, NULL));
  shadowRt = t_level0(shadowRtTex);
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, SZ, SZ, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC('I', 'N', 'T', 'Z'), D3DPOOL_DEFAULT, &shadowDsTex, NULL));
  shadowDs = t_level0(shadowDsTex);
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  return t_loop(frame);
}
