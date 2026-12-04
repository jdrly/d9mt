/* The highest registers a shader can read, in packed constant uploads (C10, the app profile's
 * constUploadAlign16). Three vertex shaders take turns:
 *   - c0, c1, c2 and c255, the highest register of a hardware vertex shader;
 *   - c255 alone;
 *   - c[a0.x] and c[a0.x + 1] with a0.x = 255 (relative addressing): d9mt uploads such a shader's
 *     floats into its own ring up to the highest register the program ever set, c255 here, plus
 *     one spare register that it fills with zeros, and clamps the index to that count. So the
 *     shader reads c255 and the zeroed spare past it. The draw also puts 1.0 into c0.x, which the
 *     shader doesn't read: a spare register that isn't zero (the next upload over it, say) reads
 *     as that 1.0 and saturates red.
 * Three pixel shaders take turns: c0, c1, c2 and c223 (the highest of ps_3_0), c223 alone, and c0
 * with c223. The colours are t_const_pack.h's. 48 cells, each drawn 24 times with other values,
 * the last time with the values its pixel is checked against; the relatively addressed shader's
 * 384 uploads a frame (4,112 bytes each at 16, 4,352 at 256) wrap its ring every frame. Frames
 * 1, 3 and 5 are checked, and every frame is the same. */
#include "t_const_pack.h"

#define VARIANTS 3
#define REPEATS 24

static const int kVsRegs[2][4] = { { 0, 1, 2, 255 }, { 255 } };
static const int kVsCount[2] = { 4, 1 };
static const int kPsRegs[VARIANTS][4] = { { 0, 1, 2, 223 }, { 223 }, { 0, 223 } };
static const int kPsCount[VARIANTS] = { 4, 1, 2 };

static IDirect3DVertexShader9 *vs[VARIANTS];   /* 0, 1: static; 2: relative */
static IDirect3DPixelShader9 *ps[VARIANTS];

static void set_vs_relative(CpValues v) {
  const float c0[4] = { 1.0f, (float)v.rLo / 255.0f, 0.0f, 0.0f };
  const float c1[4] = { 255.0f, 0.0f, 0.0f, 0.0f };
  const float c255[4] = { 16.0f * (float)v.rHi / 255.0f, 0.0f, 0.0f, 0.0f };
  X_CHECK(IDirect3DDevice9_SetVertexShaderConstantF(x_dev, 0, c0, 1));
  X_CHECK(IDirect3DDevice9_SetVertexShaderConstantF(x_dev, 1, c1, 1));
  X_CHECK(IDirect3DDevice9_SetVertexShaderConstantF(x_dev, 255, c255, 1));
}

static void draw_cell(int i, int k) {
  const int vv = (i + k) % VARIANTS, pv = (i / 3 + i + 2 * k) % VARIANTS;
  const CpValues v = cp_values(i + 48 * (REPEATS - 1 - k));
  IDirect3DDevice9_SetVertexShader(x_dev, vs[vv]);
  IDirect3DDevice9_SetPixelShader(x_dev, ps[pv]);
  if (vv < 2)
    cp_set_vs(kVsRegs[vv], kVsCount[vv], v);
  else
    set_vs_relative(v);
  cp_set_ps(kPsRegs[pv], kPsCount[pv], v);
  cp_cell_quad(i);
}

static void frame(int n) {
  IDirect3DDevice9_SetRenderTarget(x_dev, 0, x_backBuffer);
  IDirect3DDevice9_Clear(x_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
  IDirect3DDevice9_BeginScene(x_dev);
  for (int k = 0; k < REPEATS; k++)
    for (int i = 0; i < CP_COLS * CP_ROWS; i++)
      draw_cell(i, k);
  IDirect3DDevice9_EndScene(x_dev);
  if (n == 1 || n == 3 || n == 5) {
    XReadback r = x_read(x_backBuffer);
    for (int i = 0; i < CP_COLS * CP_ROWS; i++) {
      const int vv = (i + REPEATS - 1) % VARIANTS;
      cp_expect_cell(vv == 2 ? "highest registers, c[a0.x] = c255 and the spare past it"
                     : "highest registers, c255 and c223", &r, i, cp_expected(cp_values(i)));
    }
    x_done(&r);
    x_report("code_const_pack_high");
  }
}

int main(void) {
  x_init("d9mt_const_pack_high");
  CpShader s;
  for (int i = 0; i < 2; i++) {
    cp_vs_static(&s, kVsRegs[i], kVsCount[i]);
    X_CHECK(IDirect3DDevice9_CreateVertexShader(x_dev, s.t, &vs[i]));
  }
  cp_vs_relative(&s);
  X_CHECK(IDirect3DDevice9_CreateVertexShader(x_dev, s.t, &vs[2]));
  for (int i = 0; i < VARIANTS; i++) {
    cp_ps(&s, kPsRegs[i], kPsCount[i]);
    X_CHECK(IDirect3DDevice9_CreatePixelShader(x_dev, s.t, &ps[i]));
  }
  IDirect3DDevice9_SetRenderState(x_dev, D3DRS_ALPHABLENDENABLE, FALSE);
  return x_loop(frame);
}
