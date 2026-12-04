/* A relatively addressed vertex shader that also reads registers without relative addressing,
 * above the highest register the program ever set. The shader reads c0, c[a0.x] (a0.x = 0) and
 * c16; the program sets only c0 to c3 (t_xfer.h's x_init sets them too), so c16 keeps its
 * initial 0. d9mt uploads such a shader's floats up to the higher of the registers the program
 * set and the highest one the shader reads directly; that second bound once took the lowest
 * register of the highest group of 32 instead (c0 here), so the upload ended after c3 plus its
 * spare register and c16 was read 256 bytes in: past the upload's 256-byte slot, in the next
 * draw's c0 (or another draw's c1 had the uploads been packed closer). Every draw puts 0.5 into
 * c1.x to c3.x, which the shader doesn't read, so such a read changes red.
 * 48 draws a frame, 240 in all, so no ring wraps: a read past the upload stays inside the ring.
 * The colours are t_const_pack.h's; frames 1, 3 and 5 are checked, and every frame is the same. */
#include "t_const_pack.h"

static IDirect3DVertexShader9 *vs;
static IDirect3DPixelShader9 *ps;
static const int kPsRegs[1] = { 0 };

static void draw_cell(int i) {
  const CpValues v = cp_values(i);
  const float c0[4] = { 16.0f * (float)v.rHi / 255.0f, (float)v.rLo / 255.0f, 0.0f, 0.0f };
  const float c13[12] = { 0.5f, 0.0f, 0.0f, 0.0f, 0.5f, 0.0f, 0.0f, 0.0f, 0.5f, 0.0f, 0.0f, 0.0f };
  X_CHECK(IDirect3DDevice9_SetVertexShaderConstantF(x_dev, 0, c0, 1));
  X_CHECK(IDirect3DDevice9_SetVertexShaderConstantF(x_dev, 1, c13, 3));
  cp_set_ps(kPsRegs, 1, v);
  cp_cell_quad(i);
}

static void frame(int n) {
  IDirect3DDevice9_SetRenderTarget(x_dev, 0, x_backBuffer);
  IDirect3DDevice9_Clear(x_dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0);
  IDirect3DDevice9_BeginScene(x_dev);
  IDirect3DDevice9_SetVertexShader(x_dev, vs);
  IDirect3DDevice9_SetPixelShader(x_dev, ps);
  for (int i = 0; i < CP_COLS * CP_ROWS; i++)
    draw_cell(i);
  IDirect3DDevice9_EndScene(x_dev);
  if (n == 1 || n == 3 || n == 5) {
    XReadback r = x_read(x_backBuffer);
    for (int i = 0; i < CP_COLS * CP_ROWS; i++)
      cp_expect_cell("mixed addressing, c16 never set", &r, i, cp_expected(cp_values(i)));
    x_done(&r);
    x_report("code_const_pack_mixed");
  }
}

int main(void) {
  x_init("d9mt_const_pack_mixed");
  CpShader s;
  cp_vs_mixed(&s);
  X_CHECK(IDirect3DDevice9_CreateVertexShader(x_dev, s.t, &vs));
  cp_ps(&s, kPsRegs, 1);
  X_CHECK(IDirect3DDevice9_CreatePixelShader(x_dev, s.t, &ps));
  IDirect3DDevice9_SetRenderState(x_dev, D3DRS_ALPHABLENDENABLE, FALSE);
  return x_loop(frame);
}
