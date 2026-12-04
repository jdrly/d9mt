/* Constant uploads packed back to back (C10, the app profile's constUploadAlign16). Every draw
 * switches the vertex and the pixel shader, and their constant buffers hold odd numbers of
 * registers: 11, 13, 37 and 1 for the vertex shaders, 11, 13, 38 and 6 for the pixel shaders
 * (their own five defs included), so at 16 bytes each upload starts where the one before it
 * ended, never at a 256-byte boundary. Every draw also sets other pixel shader bools, so the spec
 * data, which holds them, is uploaded at every draw too (80 bytes, packed the same way).
 * 48 cells, each drawn 24 times with other values, the last time with the values its pixel is
 * checked against (t_const_pack.h). The 1,152 draws a frame upload 279 KiB into the vertex shader
 * ring and 306 KiB into the pixel shader's at 16 bytes (432 KiB each at 256), so both 1 MiB rings
 * wrap in frame 4 (in frame 3 at 256), before the last check. Frames 1, 3 and 5 are checked: each
 * cell's colour must be its last draw's values, and every frame is the same. */
#include "t_const_pack.h"

#define VARIANTS 4
#define REPEATS 24

static const int kVsCount[VARIANTS] = { 11, 13, 37, 1 };
static const int kPsCount[VARIANTS] = { 6, 8, 33, 1 };   /* + the 5 defs: 11, 13, 38, 6 */

static IDirect3DVertexShader9 *vs[VARIANTS];
static IDirect3DPixelShader9 *ps[VARIANTS];
static int vsRegs[VARIANTS][64], psRegs[VARIANTS][64];

static void draw_cell(int i, int k) {
  const int vv = (i + k) % VARIANTS, pv = (i / 4 + i + 2 * k) % VARIANTS;
  const CpValues v = cp_values(i + 48 * (REPEATS - 1 - k));
  IDirect3DDevice9_SetVertexShader(x_dev, vs[vv]);
  IDirect3DDevice9_SetPixelShader(x_dev, ps[pv]);
  cp_set_vs(vsRegs[vv], kVsCount[vv], v);
  cp_set_ps(psRegs[pv], kPsCount[pv], v);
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
    for (int i = 0; i < CP_COLS * CP_ROWS; i++)
      cp_expect_cell(n == 1 ? "packed constants, frame 1" : n == 3 ? "packed constants, frame 3"
                     : "packed constants, frame 5", &r, i, cp_expected(cp_values(i)));
    x_done(&r);
    x_report("code_const_pack");
  }
}

int main(void) {
  x_init("d9mt_const_pack");
  for (int i = 0; i < VARIANTS; i++) {
    CpShader s;
    cp_regs(vsRegs[i], 0, kVsCount[i], kVsCount[i] - 1);
    cp_vs_static(&s, vsRegs[i], kVsCount[i]);
    X_CHECK(IDirect3DDevice9_CreateVertexShader(x_dev, s.t, &vs[i]));
    cp_regs(psRegs[i], 0, kPsCount[i], kPsCount[i] - 1);
    cp_ps(&s, psRegs[i], kPsCount[i]);
    X_CHECK(IDirect3DDevice9_CreatePixelShader(x_dev, s.t, &ps[i]));
  }
  IDirect3DDevice9_SetRenderState(x_dev, D3DRS_ALPHABLENDENABLE, FALSE);
  return x_loop(frame);
}
