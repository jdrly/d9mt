/* code_ff_invariant: position invariance between a fixed-function pass and an SM3 pass (the 0.1.8
 * recompile bundle, "the fixed-function batch": the FF vertex shader compiled with
 * -fpreserve-invariance; the SM3 side is AirBuilder's invariance form). Games draw a depth pass
 * with the fixed-function pipeline and later passes with vertex shaders, or the other way round.
 *
 * Every frame, on a D24S8 depth buffer cleared to 1, the 64 x 48 heightfield of code_invariant:
 *   pass 1: the fixed-function pipeline, world and view identity, projection M (a rotated
 *           perspective transform), ZFUNC LESS, Z write on, red (TFACTOR). Its position is the
 *           FF VS's dp4 of the vertex with the pre-multiplied world-view-projection's columns;
 *   pass 2: an SM3 VS computing dp4 o0.<i>, v0, c<i> with c0..c3 = M's columns (identity times M
 *           is exact, so the constants equal the FF VS's matrix), plus unrelated outputs, ZFUNC
 *           EQUAL, Z write off, green.
 * Left half: the test. Right half: the control, pass 2's depth 1e-4 deeper (every covered pixel
 * must fail EQUAL: the oracle sees a small depth difference). On frame 3 it prints
 *   "code_ff_invariant: <n> failing pixels of <m> covered (reported)"
 *   "code_ff_invariant control: <n> failing pixels of <m> covered: PASS|FAIL"  (n == m, m > 0)
 * The test line is reported, not asserted: the two passes' dp4s are lowered by different
 * compilers (spirv-cross MSL and AirBuilder), so even with invariance on both sides the operation
 * order may differ; each nonzero n is classified at the gate. The control is asserted. */
#include "harness/d9_test_invariant.h"

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_ff_invariant", "d9mt FF-then-SM3 position invariance",
                                       640, 480, D3DPRESENT_INTERVAL_ONE, D3DFMT_D24S8);

  static const D3DVERTEXELEMENT9 elems[] = {
    { 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
    D3DDECL_END()
  };
  IDirect3DVertexDeclaration9 *decl;
  IDirect3DVertexShader9 *vsB;
  IDirect3DPixelShader9 *psB;
  if (FAILED(IDirect3DDevice9_CreateVertexDeclaration(dev, elems, &decl))
   || FAILED(IDirect3DDevice9_CreateVertexShader(dev, k_vs_b, &vsB))
   || FAILED(IDirect3DDevice9_CreatePixelShader(dev, k_ps_b, &psB))) {
    printf("FAIL: shader or declaration creation\n");
    return 1;
  }

  IDirect3DVertexBuffer9 *vb;
  IDirect3DIndexBuffer9 *ib;
  heightfield(dev, &vb, &ib);

  float c[16], cc[16];
  D3DMATRIX proj;
  transform(c, &proj);
  /* the control's pass 2: z' = z + 1e-4 w, so z'/w is 1e-4 deeper */
  memcpy(cc, c, sizeof(c));
  for (int j = 0; j < 4; j++) cc[8 + j] = c[8 + j] + 1e-4f * c[12 + j];
  static const float green[4] = { 0, 1, 0, 1 }, zero[4] = { 0, 0, 0, 0 };
  /* the fixed-function pass: world and view identity (the defaults), projection M, red */
  IDirect3DDevice9_SetTransform(dev, D3DTS_PROJECTION, &proj);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_TEXTUREFACTOR, 0xffff0000u);
  IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
  IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TFACTOR);
  IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
  IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_ALPHAARG1, D3DTA_TFACTOR);
  IDirect3DDevice9_SetTextureStageState(dev, 1, D3DTSS_COLOROP, D3DTOP_DISABLE);

  IDirect3DDevice9_SetVertexDeclaration(dev, decl);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct V));
  IDirect3DDevice9_SetIndices(dev, ib);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_TRUE);

  for (int frames = 1; d9_test_pump(); frames++) {
    /* D3D9's Clear honours the viewport: the last frame ended on the right half's */
    D3DVIEWPORT9 full = { 0u, 0u, 640u, 480u, 0.0f, 1.0f };
    IDirect3DDevice9_SetViewport(dev, &full);
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, D3DCOLOR_XRGB(16, 16, 24), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    for (int half = 0; half < 2; half++) {   /* 0 the test, 1 the control */
      D3DVIEWPORT9 vp = { 320u * (DWORD)half, 0u, 320u, 480u, 0.0f, 1.0f };
      IDirect3DDevice9_SetViewport(dev, &vp);
      /* pass 1: fixed function */
      IDirect3DDevice9_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_LESS);
      IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
      IDirect3DDevice9_SetVertexShader(dev, NULL);
      IDirect3DDevice9_SetPixelShader(dev, NULL);
      IDirect3DDevice9_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0, (GW + 1) * (GH + 1), 0, GW * GH * 2);
      /* pass 2 */
      IDirect3DDevice9_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_EQUAL);
      IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
      IDirect3DDevice9_SetVertexShader(dev, vsB);
      IDirect3DDevice9_SetPixelShader(dev, psB);
      IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, half ? cc : c, 4);
      IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, green, 1);
      IDirect3DDevice9_SetPixelShaderConstantF(dev, 1, zero, 1);
      IDirect3DDevice9_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0, (GW + 1) * (GH + 1), 0, GW * GH * 2);
    }
    IDirect3DDevice9_EndScene(dev);
    if (frames == 3) {
      unsigned failing[2], covered[2];
      if (!count_pixels(dev, failing, covered)) {
        printf("code_ff_invariant: readback failed: FAIL\n");
      } else {
        printf("code_ff_invariant: %u failing pixels of %u covered (reported)\n", failing[0], covered[0]);
        printf("code_ff_invariant control: %u failing pixels of %u covered: %s\n", failing[1], covered[1],
               failing[1] == covered[1] && covered[1] > 0 ? "PASS" : "FAIL");
      }
      fflush(stdout);
    }
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }
  d9_test_release(dev);
  return 0;
}
