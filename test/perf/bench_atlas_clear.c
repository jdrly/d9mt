/* bench_atlas_clear: a synthetic D3D9 benchmark exercising partial viewport-clipped depth clears
 * on sampled depth-stencil textures:
 *  - a sampled D16 shadow atlas (4096x4096 or 8192x8192) bound with a NULL colour target, with K
 *    sequential viewport-clipped partial Clear(D3DCLEAR_ZBUFFER) + geometry draws per tile;
 *  - optionally (--mirror 1) a 3840x2160 INTZ depth buffer with a main shadowed pass, two
 *    half-resolution viewport-clipped partial depth clears + draws, and four fullscreen
 *    post-process passes with the 4K depth-stencil left bound (testing unused depth attachment
 *    dropping and flush capping alongside in-pass clears).
 *
 *   bench_atlas_clear.exe [--atlas 4096|8192] [--clears K] [--mirror 0|1] [--frames N] [--wait]
 *
 * Defaults: --atlas 4096 --clears 18 --mirror 0 --frames 120 (after 30 warm-up frames), Present
 * without vsync. With --wait, ends each frame with an event query polled with D3DGETDATA_FLUSH
 * so frame time approximates GPU time (matching bench_4k). Not a hash test. */
#include "t_common.h"
#include "perf/bench_window.h"
#include <stdlib.h>
#include <string.h>

static const unsigned char bench_vs_bytecode[] = {
#include "bench_vs_bytecode.inc"
};
static const unsigned char post_ps_bytecode[] = {
#include "post_ps_bytecode.inc"
};
static const unsigned char lit_ps_bytecode[] = {
#include "lit_ps_bytecode.inc"
};

#define W4K 3840
#define H4K 2160
#define MAX_CLEARS 64
#define ATLAS_DRAWS_PER_TILE 16
#define MAIN_DRAWS 200
#define MIRROR_DRAWS 32
#define POST_PASSES 4
#define TRIS_PER_DRAW 200
#define TOTAL_DRAWS (MAX_CLEARS * ATLAS_DRAWS_PER_TILE + MAIN_DRAWS + 2 * MIRROR_DRAWS)

static int atlasSize = 4096;
static int numClears = 18;
static int mirrorMode = 0;
static int gridCols = 5;

static IDirect3DVertexShader9 *vsBench;
static IDirect3DPixelShader9 *psPost, *psLit;
static IDirect3DVertexBuffer9 *vb;
static IDirect3DTexture9 *atlasTex, *pingTex, *pongTex, *intzTex, *albedoTex;
static IDirect3DSurface9 *atlasSurf, *nullRt, *pingSurf, *pongSurf, *intzSurf, *backBuffer, *autoDs;

static float frand(unsigned *s) {
  *s = *s * 1664525u + 1013904223u;
  return (float)(*s >> 8) / 16777216.0f;
}

static void build_geometry(void) {
  const UINT verts = TOTAL_DRAWS * TRIS_PER_DRAW * 3;
  T_CHECK(IDirect3DDevice9_CreateVertexBuffer(t_dev, verts * sizeof(struct TVertex), D3DUSAGE_WRITEONLY, 0,
                                              D3DPOOL_DEFAULT, &vb, NULL));
  struct TVertex *v = NULL;
  T_CHECK(IDirect3DVertexBuffer9_Lock(vb, 0, 0, (void **)&v, 0));
  unsigned seed = 54321u;
  for (UINT t = 0; t < TOTAL_DRAWS * TRIS_PER_DRAW; t++) {
    const float cx = frand(&seed) * 2.0f - 1.0f, cy = frand(&seed) * 2.0f - 1.0f;
    const float z = 0.1f + 0.8f * frand(&seed), s = 0.008f;
    struct TVertex tri[3] = {
        {cx - s, cy - s, z, 0.0f, 1.0f},
        {cx, cy + s, z, 0.5f, 0.0f},
        {cx + s, cy - s, z, 1.0f, 1.0f},
    };
    memcpy(v + 3 * t, tri, sizeof(tri));
  }
  IDirect3DVertexBuffer9_Unlock(vb);
}

static void draw_range(UINT first, UINT count) {
  for (UINT i = 0; i < count; i++)
    IDirect3DDevice9_DrawPrimitive(t_dev, D3DPT_TRIANGLELIST, (first + i) * TRIS_PER_DRAW * 3, TRIS_PER_DRAW);
}

static void viewport(DWORD x, DWORD y, DWORD w, DWORD h) {
  D3DVIEWPORT9 vp = {x, y, w, h, 0.0f, 1.0f};
  IDirect3DDevice9_SetViewport(t_dev, &vp);
}

static void post(IDirect3DTexture9 *src, IDirect3DSurface9 *dst, float scale) {
  const float off[4] = {1.5f / W4K, 0.5f / H4K, -0.5f / W4K, 1.5f / H4K};
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, dst);
  IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)src);
  IDirect3DDevice9_SetPixelShaderConstantF(t_dev, 1, off, 1);
  t_color(scale, scale, scale, 1.0f);
  t_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.5f);
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
}

static void frame(int n) {
  (void)n;
  IDirect3DDevice9_BeginScene(t_dev);
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  IDirect3DDevice9_SetTexture(t_dev, 1, NULL);

  /* Sampled D16 shadow atlas + NULL colour target: K sequential partial viewport-clipped depth
   * clears + geometry draws. The first clear arrives on a pending pass before the first draw. */
  IDirect3DDevice9_SetRenderTarget(t_dev, 0, nullRt);
  IDirect3DDevice9_SetDepthStencilSurface(t_dev, atlasSurf);
  IDirect3DDevice9_SetRenderState(t_dev, D3DRS_ZENABLE, D3DZB_TRUE);
  IDirect3DDevice9_SetRenderState(t_dev, D3DRS_ZWRITEENABLE, TRUE);
  IDirect3DDevice9_SetRenderState(t_dev, D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
  IDirect3DDevice9_SetRenderState(t_dev, D3DRS_COLORWRITEENABLE, 0);
  IDirect3DDevice9_SetVertexShader(t_dev, vsBench);
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  IDirect3DDevice9_SetStreamSource(t_dev, 0, vb, 0, sizeof(struct TVertex));
  const DWORD tile = (DWORD)(atlasSize / gridCols);
  for (int c = 0; c < numClears; c++) {
    const DWORD tx = (DWORD)(c % gridCols) * tile;
    const DWORD ty = (DWORD)(c / gridCols) * tile;
    viewport(tx, ty, tile, tile);
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
    draw_range((UINT)(c * ATLAS_DRAWS_PER_TILE), ATLAS_DRAWS_PER_TILE);
  }
  IDirect3DDevice9_SetRenderState(t_dev, D3DRS_COLORWRITEENABLE, 0xf);

  if (mirrorMode) {
    /* Main 4K pass with sampled INTZ depth + two half-res viewport partial depth clears. */
    IDirect3DDevice9_SetRenderTarget(t_dev, 0, pingSurf);
    IDirect3DDevice9_SetDepthStencilSurface(t_dev, intzSurf);
    viewport(0, 0, W4K, H4K);
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
                           D3DCOLOR_XRGB(24, 32, 48), 1.0f, 0);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)albedoTex);
    IDirect3DDevice9_SetTexture(t_dev, 1, (IDirect3DBaseTexture9 *)atlasTex);
    IDirect3DDevice9_SetPixelShader(t_dev, psLit);
    t_color(0.8f, 0.7f, 0.6f, 1.0f);
    t_tex_zw(0.5f, 1.0f);
    const UINT mainBase = MAX_CLEARS * ATLAS_DRAWS_PER_TILE;
    draw_range(mainBase, MAIN_DRAWS);

    /* Half-res viewport partial depth clears on the 4K INTZ depth texture (mirror-style). */
    viewport(0, 0, W4K / 2, H4K / 2);
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
    draw_range(mainBase + MAIN_DRAWS, MIRROR_DRAWS);
    viewport(W4K / 2, 0, W4K / 2, H4K / 2);
    IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
    draw_range(mainBase + MAIN_DRAWS + MIRROR_DRAWS, MIRROR_DRAWS);
    viewport(0, 0, W4K, H4K);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
    IDirect3DDevice9_SetTexture(t_dev, 1, NULL);

    /* Post-process passes with the 4K INTZ depth left bound (depth test and writes off). */
    IDirect3DDevice9_SetRenderState(t_dev, D3DRS_ZENABLE, D3DZB_FALSE);
    IDirect3DDevice9_SetRenderState(t_dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
    IDirect3DDevice9_SetPixelShader(t_dev, psPost);
    for (int i = 0; i < POST_PASSES; i += 2) {
      post(pingTex, pongSurf, 0.25f);
      post(pongTex, pingSurf, 0.25f);
    }

    /* Downscale into the backbuffer. */
    IDirect3DDevice9_SetRenderTarget(t_dev, 0, backBuffer);
    IDirect3DDevice9_SetDepthStencilSurface(t_dev, autoDs);
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)pingTex);
    t_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  } else {
    /* Consume the D16 shadow atlas into the backbuffer so every frame reads it. */
    IDirect3DDevice9_SetRenderTarget(t_dev, 0, backBuffer);
    IDirect3DDevice9_SetDepthStencilSurface(t_dev, autoDs);
    IDirect3DDevice9_SetRenderState(t_dev, D3DRS_ZENABLE, D3DZB_FALSE);
    IDirect3DDevice9_SetRenderState(t_dev, D3DRS_ZWRITEENABLE, FALSE);
    IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
    IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
    t_tex_zw(0.5f, 1.0f);
    IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)atlasTex);
    t_quad(-1.0f, -1.0f, 1.0f, 1.0f, 0.5f);
    IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  }

  IDirect3DDevice9_EndScene(t_dev);
}

static int parse_int_arg(int argc, char **argv, int *idx, int *out) {
  if (*idx + 1 >= argc)
    return 0;
  char *end = NULL;
  long v = strtol(argv[++(*idx)], &end, 10);
  if (!end || *end != '\0')
    return 0;
  *out = (int)v;
  return 1;
}

int main(int argc, char **argv) {
  int frames = 120;
  const int warm = 30;
  int waitMode = 0;

  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--atlas")) {
      if (!parse_int_arg(argc, argv, &i, &atlasSize) || (atlasSize != 4096 && atlasSize != 8192)) {
        printf("RESULT FAIL usage: --atlas must be 4096 or 8192\n");
        return 2;
      }
    } else if (!strcmp(argv[i], "--clears")) {
      if (!parse_int_arg(argc, argv, &i, &numClears) || numClears < 1 || numClears > MAX_CLEARS) {
        printf("RESULT FAIL usage: --clears must be 1..%d\n", MAX_CLEARS);
        return 2;
      }
    } else if (!strcmp(argv[i], "--mirror")) {
      if (!parse_int_arg(argc, argv, &i, &mirrorMode) || (mirrorMode != 0 && mirrorMode != 1)) {
        printf("RESULT FAIL usage: --mirror must be 0 or 1\n");
        return 2;
      }
    } else if (!strcmp(argv[i], "--frames")) {
      if (!parse_int_arg(argc, argv, &i, &frames) || frames < 1) {
        printf("RESULT FAIL usage: --frames must be positive\n");
        return 2;
      }
    } else if (!strcmp(argv[i], "--wait") || !strcmp(argv[i], "wait")) {
      waitMode = 1;
    } else {
      printf("RESULT FAIL usage: unknown argument %s\n", argv[i]);
      return 2;
    }
  }

  /* At least 2x2 so even --clears 1 issues a partial (sub-rect) clear, not a full clear. */
  gridCols = 2;
  while (gridCols * gridCols < numClears)
    gridCols++;

  t_present_interval = D3DPRESENT_INTERVAL_IMMEDIATE;
  t_init("d9mt_bench_atlas_clear", 640, 360);
  bench_client_of(t_dev, "bench_atlas_clear", 640, 360);

  T_CHECK(IDirect3DDevice9_CreateVertexShader(t_dev, (const DWORD *)bench_vs_bytecode, &vsBench));
  T_CHECK(IDirect3DDevice9_CreateRenderTarget(t_dev, (UINT)atlasSize, (UINT)atlasSize,
                                              (D3DFORMAT)MAKEFOURCC('N', 'U', 'L', 'L'),
                                              D3DMULTISAMPLE_NONE, 0, FALSE, &nullRt, NULL));
  T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, (UINT)atlasSize, (UINT)atlasSize, 1,
                                         D3DUSAGE_DEPTHSTENCIL, D3DFMT_D16,
                                         D3DPOOL_DEFAULT, &atlasTex, NULL));
  atlasSurf = t_level0(atlasTex);

  if (mirrorMode) {
    T_CHECK(IDirect3DDevice9_CreatePixelShader(t_dev, (const DWORD *)post_ps_bytecode, &psPost));
    T_CHECK(IDirect3DDevice9_CreatePixelShader(t_dev, (const DWORD *)lit_ps_bytecode, &psLit));
    T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W4K, H4K, 1, D3DUSAGE_RENDERTARGET,
                                           D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &pingTex, NULL));
    T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W4K, H4K, 1, D3DUSAGE_RENDERTARGET,
                                           D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &pongTex, NULL));
    T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W4K, H4K, 1, D3DUSAGE_DEPTHSTENCIL,
                                           (D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z'),
                                           D3DPOOL_DEFAULT, &intzTex, NULL));
    T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, 4, 4, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED,
                                           &albedoTex, NULL));
    D3DLOCKED_RECT lr;
    T_CHECK(IDirect3DTexture9_LockRect(albedoTex, 0, &lr, NULL, 0));
    for (int y = 0; y < 4; y++)
      for (int x = 0; x < 4; x++)
        ((DWORD *)((char *)lr.pBits + y * lr.Pitch))[x] = ((x + y) & 1) ? 0xffc08040 : 0xff4080c0;
    IDirect3DTexture9_UnlockRect(albedoTex, 0);
    pingSurf = t_level0(pingTex);
    pongSurf = t_level0(pongTex);
    intzSurf = t_level0(intzTex);
    for (DWORD s = 0; s < 2; s++) {
      IDirect3DDevice9_SetSamplerState(t_dev, s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
      IDirect3DDevice9_SetSamplerState(t_dev, s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
    }
  }

  T_CHECK(IDirect3DDevice9_GetRenderTarget(t_dev, 0, &backBuffer));
  T_CHECK(IDirect3DDevice9_GetDepthStencilSurface(t_dev, &autoDs));
  build_geometry();

  IDirect3DQuery9 *query = NULL;
  if (waitMode)
    T_CHECK(IDirect3DDevice9_CreateQuery(t_dev, D3DQUERYTYPE_EVENT, &query));

  LARGE_INTEGER f, t0, t1;
  QueryPerformanceFrequency(&f);
  MSG msg;
  for (int i = 0; i < warm + frames; i++) {
    while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageA(&msg);
    }
    if (i == warm) {
      bench_timed_mark();
      QueryPerformanceCounter(&t0);
    }
    frame(i);
    if (FAILED(IDirect3DDevice9_Present(t_dev, NULL, NULL, NULL, NULL))) {
      printf("RESULT FAIL present frame=%d\n", i);
      return 1;
    }
    if (waitMode) {
      if (FAILED(IDirect3DQuery9_Issue(query, D3DISSUE_END))) {
        printf("RESULT FAIL issue frame=%d\n", i);
        return 1;
      }
      HRESULT hr;
      while ((hr = IDirect3DQuery9_GetData(query, NULL, 0, D3DGETDATA_FLUSH)) == S_FALSE) {
        LARGE_INTEGER p0, p1;
        QueryPerformanceCounter(&p0);
        do QueryPerformanceCounter(&p1);
        while ((p1.QuadPart - p0.QuadPart) * 50000 < f.QuadPart);
      }
      if (hr != S_OK) {
        printf("RESULT FAIL getdata hr=0x%08lx frame=%d\n", (unsigned long)hr, i);
        return 1;
      }
    }
  }
  QueryPerformanceCounter(&t1);
  const double ms = 1000.0 * (double)(t1.QuadPart - t0.QuadPart) / (double)f.QuadPart / frames;
  bench_timed_print("bench_atlas_clear");
  printf("RESULT bench_atlas_clear atlas=%d clears=%d mirror=%d frames=%d avg_ms=%.3f fps=%.1f mode=%s\n",
         atlasSize, numClears, mirrorMode, frames, ms, 1000.0 / ms, waitMode ? "wait" : "present");
  fflush(stdout);
  return 0;
}
