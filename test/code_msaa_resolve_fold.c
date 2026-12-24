/* MSAA depth and colour resolved with StretchRect right after the pass that drew them, and the
 * samples used again: the frame of 0.1.18's corrupted tiles (#304), once at 4x and once at 2x MSAA.
 * With the app profile's foldDepthResolve (the `swtor` app profile, VARIANT=appswtor) both resolves
 * fold into that pass, and d9mt logs "foldDepthResolve: an MSAA depth-stencil resolve folded";
 * otherwise each is a pass of its own. Both must give the same pixels.
 *
 * Every frame, for each sample count, on a 320x240 MSAA colour surface and a D24S8 one:
 *  1. opaque pass, stencil off: a GREY quad at depth 0.75, over it RED slanted bars at depth 0.25,
 *     48 pixels wide and 48 apart. The depth is resolved into a D24S8 texture, then the colour into
 *     the texture `scene`. (0.1.18 stored depth's samples and dropped stencil's: Metal allows no such
 *     mix, and the validation layer reports it.)
 *  2. transparency: without a depth surface, a quad that samples the resolved depth (D3D9 compares it
 *     with 0.5) adds green where the scene is far. Then the MSAA depth is bound again and a BLUE quad
 *     is depth-tested at 0.5: it must stay behind the bars, so the samples must have outlived the
 *     resolve. The colour is resolved into `mid`.
 *  3. composite: the MSAA colour is drawn over with `scene`, the left half read 48 pixels to the left
 *     and the right half 48 to the right, and resolved into `scene`. A resolve folded into this pass
 *     would let a tile read what another tile has already resolved, and the bars would change places
 *     with the gaps. At 4x `scene` is still bound at the resolve; at 2x another texture has replaced
 *     it, after the draws that sampled it.
 * The back buffer shows `mid` above `scene`, 4x on the left and 2x on the right. It is read back
 * before each Present, and each wrong point is a FAIL line (the first 8 are printed). */
#include "t_common.h"

#define W     320
#define H     240
#define BAR   48
#define SLANT 20
#define GREY  0x404040u
#define RED   0xff0000u
#define BLUE  0x0000ffu
#define GREEN 0x008000u  /* what the transparency adds */
#define TINTED  (GREY + GREEN)

static struct Scene {
  const char *name;
  D3DMULTISAMPLE_TYPE samples;
  IDirect3DSurface9 *msColor, *msDepth, *depthS, *sceneS, *midS;
  IDirect3DTexture9 *depth, *scene, *mid;
} scenes[2] = {{.name = "4x", .samples = D3DMULTISAMPLE_4_SAMPLES}, {.name = "2x", .samples = D3DMULTISAMPLE_2_SAMPLES}};

static IDirect3DSurface9 *backBuffer, *sys;
static int printed;

static void rs(D3DRENDERSTATETYPE s, DWORD v) { IDirect3DDevice9_SetRenderState(t_dev, s, v); }

static void colour(unsigned rgb) {
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_color);
  t_color((float)((rgb >> 16) & 255) / 255.0f, (float)((rgb >> 8) & 255) / 255.0f, (float)(rgb & 255) / 255.0f, 1.0f);
}

static void sample(IDirect3DTexture9 *t) {
  IDirect3DDevice9_SetPixelShader(t_dev, t_ps_sample);
  IDirect3DDevice9_SetTexture(t_dev, 0, (IDirect3DBaseTexture9 *)t);
}

/* Pixels x0..x1, y0..y1 of a tw x th target, the bottom edge moved by `slant`. The texture is read
 * texel for pixel, `du` pixels to the right. (D3D9's pixel centres are at whole coordinates.) */
static void quad(int tw, int th, int x0, int y0, int x1, int y1, int slant, float z, int du) {
#define CLIP_X(v) (((float)(v) - 0.5f) / (float)tw * 2.0f - 1.0f)
#define CLIP_Y(v) (1.0f - ((float)(v) - 0.5f) / (float)th * 2.0f)
  const float u0 = (float)du / W, u1 = (float)(x1 - x0 + du) / W, v1 = (float)(y1 - y0) / H;
  const struct TVertex v[4] = {
      {CLIP_X(x0), CLIP_Y(y0), z, u0, 0.0f}, {CLIP_X(x1), CLIP_Y(y0), z, u1, 0.0f},
      {CLIP_X(x0 + slant), CLIP_Y(y1), z, u0, v1}, {CLIP_X(x1 + slant), CLIP_Y(y1), z, u1, v1},
  };
  T_CHECK(IDirect3DDevice9_DrawPrimitiveUP(t_dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0])));
}

static void targets(IDirect3DSurface9 *color, IDirect3DSurface9 *depth) {
  T_CHECK(IDirect3DDevice9_SetRenderTarget(t_dev, 0, color));
  T_CHECK(IDirect3DDevice9_SetDepthStencilSurface(t_dev, depth));
}

static void resolve(IDirect3DSurface9 *from, IDirect3DSurface9 *to) {
  T_CHECK(IDirect3DDevice9_StretchRect(t_dev, from, NULL, to, NULL, D3DTEXF_NONE));
}

static void draw_scene(const struct Scene *s) {
  /* 1 */
  IDirect3DDevice9_SetTexture(t_dev, 0, NULL);
  T_CHECK(IDirect3DDevice9_BeginScene(t_dev));
  targets(s->msColor, s->msDepth);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  rs(D3DRS_ZWRITEENABLE, TRUE);
  rs(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
  T_CHECK(IDirect3DDevice9_Clear(t_dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0, 1.0f, 0));
  colour(GREY);
  quad(W, H, 0, 0, W, H, 0, 0.75f, 0);
  colour(RED);
  for (int x = 0; x < W; x += 2 * BAR)
    quad(W, H, x, 0, x + BAR, H, SLANT, 0.25f, 0);
  T_CHECK(IDirect3DDevice9_EndScene(t_dev));  /* D3D9 copies depth outside a scene only */
  resolve(s->msDepth, s->depthS);
  resolve(s->msColor, s->sceneS);

  /* 2 */
  T_CHECK(IDirect3DDevice9_BeginScene(t_dev));
  targets(s->msColor, NULL);
  rs(D3DRS_ZENABLE, D3DZB_FALSE);
  rs(D3DRS_ZWRITEENABLE, FALSE);
  rs(D3DRS_ALPHABLENDENABLE, TRUE);
  rs(D3DRS_SRCBLEND, D3DBLEND_BLENDFACTOR);
  rs(D3DRS_DESTBLEND, D3DBLEND_ONE);
  rs(D3DRS_BLENDFACTOR, GREEN);
  sample(s->depth);
  quad(W, H, 0, 0, W, H, 0, 0.5f, 0);
  rs(D3DRS_ALPHABLENDENABLE, FALSE);
  targets(s->msColor, s->msDepth);
  rs(D3DRS_ZENABLE, D3DZB_TRUE);
  colour(BLUE);
  quad(W, H, 0, H / 2, W, H, 0, 0.5f, 0);
  resolve(s->msColor, s->midS);

  /* 3 */
  rs(D3DRS_ZENABLE, D3DZB_FALSE);
  sample(s->scene);
  quad(W, H, 0, 0, W / 2, H, 0, 0.5f, -BAR);
  quad(W, H, W / 2, 0, W, H, 0, 0.5f, W / 2 + BAR);
  if (s->samples == D3DMULTISAMPLE_2_SAMPLES) {
    sample(s->mid);
    quad(W, H, 0, 0, 8, 8, 0, 0.5f, 0);
  }
  resolve(s->msColor, s->sceneS);
  T_CHECK(IDirect3DDevice9_EndScene(t_dev));
}

static int close_to(DWORD got, DWORD want) {
  for (int s = 0; s < 24; s += 8) {
    const int d = (int)((got >> s) & 0xff) - (int)((want >> s) & 0xff);
    if (d < -3 || d > 3)
      return 0;
  }
  return 1;
}

static void check(int n) {
  /* in the middle of a bar or a gap, which are 6 pixels further right at y 72 and 14 at y 168 */
  static const struct { const char *what; int x, y; DWORD want; } points[] = {
      {"mid, a bar", 126, 72, RED},
      {"mid, a gap (tinted)", 78, 72, TINTED},
      {"mid, a bar before the blue quad", 134, 168, RED},
      {"mid, a gap behind the blue quad", 86, 168, BLUE},
      {"composite left, from a bar", 78, H + 72, RED},
      {"composite left, from a gap", 126, H + 72, GREY},
      {"composite right, from a gap", 222, H + 72, GREY},
      {"composite right, from a bar", 182, H + 168, RED},
      {"composite right, from a gap below", 230, H + 168, GREY},
  };
  D3DLOCKED_RECT lr;
  T_CHECK(IDirect3DDevice9_GetRenderTargetData(t_dev, backBuffer, sys));
  T_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
  for (int i = 0; i < 2; i++) {
    for (size_t p = 0; p < sizeof(points) / sizeof(points[0]); p++) {
      const DWORD got = *(const DWORD *)((const BYTE *)lr.pBits + (size_t)points[p].y * lr.Pitch
                                         + (i * W + points[p].x) * 4) & 0xffffff;
      if (!close_to(got, points[p].want) && printed++ < 8)
        printf("FAIL frame %d %s %s: got %06lx want %06lx\n", n, scenes[i].name, points[p].what,
               (unsigned long)got, (unsigned long)points[p].want);
    }
  }
  IDirect3DSurface9_UnlockRect(sys);
  fflush(stdout);
}

static void frame(int n) {
  IDirect3DDevice9_SetVertexShader(t_dev, t_vs_pos);
  t_tex_zw(0.5f, 1.0f);
  rs(D3DRS_STENCILENABLE, FALSE);
  for (int i = 0; i < 2; i++)
    draw_scene(&scenes[i]);

  T_CHECK(IDirect3DDevice9_BeginScene(t_dev));
  targets(backBuffer, NULL);
  for (int i = 0; i < 2; i++) {
    sample(scenes[i].mid);
    quad(2 * W, 2 * H, i * W, 0, (i + 1) * W, H, 0, 0.5f, 0);
    sample(scenes[i].scene);
    quad(2 * W, 2 * H, i * W, H, (i + 1) * W, 2 * H, 0, 0.5f, 0);
  }
  T_CHECK(IDirect3DDevice9_EndScene(t_dev));
  check(n);
}

int main(void) {
  t_init("d9mt_msaa_resolve_fold", 2 * W, 2 * H);
  for (int i = 0; i < 2; i++) {
    struct Scene *s = &scenes[i];
    T_CHECK(IDirect3DDevice9_CreateRenderTarget(t_dev, W, H, D3DFMT_A8R8G8B8, s->samples, 0, FALSE, &s->msColor, NULL));
    T_CHECK(IDirect3DDevice9_CreateDepthStencilSurface(t_dev, W, H, D3DFMT_D24S8, s->samples, 0, FALSE, &s->msDepth, NULL));
    T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_DEPTHSTENCIL, D3DFMT_D24S8, D3DPOOL_DEFAULT, &s->depth, NULL));
    T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s->scene, NULL));
    T_CHECK(IDirect3DDevice9_CreateTexture(t_dev, W, H, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &s->mid, NULL));
    s->depthS = t_level0(s->depth);
    s->sceneS = t_level0(s->scene);
    s->midS = t_level0(s->mid);
  }
  T_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(t_dev, 2 * W, 2 * H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  T_CHECK(IDirect3DDevice9_GetRenderTarget(t_dev, 0, &backBuffer));
  t_loop(frame);
  ExitProcess(printed ? 1 : 0);
}
