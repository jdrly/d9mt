/* code_invariant: position invariance between vertex shaders (the 0.1.8 recompile bundle,
 * "position invariance"). D3D9 games draw the same geometry with different vertex shaders across
 * passes and depth-test the later passes with EQUAL; dxbc-spirv marks the SM3 position output
 * invariant for that, and AirBuilder writes Apple's -fpreserve-invariance form for it.
 *
 * Every frame, on a D24S8 depth buffer cleared to 1:
 *   pass 1: VS A (position = dp4 of v0 with c0..c3, nothing else), ZFUNC LESS, Z write on, red;
 *   pass 2: VS B (the same position expression graph, plus unrelated outputs computed from the
 *           same input with independent arithmetic, which changes scheduling and register
 *           pressure; the PS reads them and multiplies them by 0), ZFUNC EQUAL, Z write off, green.
 * The mesh is a 64 x 48 heightfield under a rotated perspective transform, so the depth values
 * are far from exact. A pixel left red failed the EQUAL test. The left half of the target
 * (viewport 0-319) is the test. The right half (320-639) is the control that proves the EQUAL
 * oracle sees a small depth difference: the same two passes, but pass 2's c2 is c2 + 1e-4 * c3,
 * so its depth is 1e-4 deeper (D24 resolves about 6e-8), and every covered pixel must fail.
 * On frame 3 the backbuffer is read back and the test prints
 *   "code_invariant: <n> failing pixels of <m> covered: PASS|FAIL"           (n == 0, m > 0)
 *   "code_invariant control: <n> failing pixels of <m> covered: PASS|FAIL"   (n == m, m > 0)
 * D9MT_AIR_INVARIANT=0 turns the invariance off, as a contrast. If the base (no invariance) also
 * passes on a GPU, the test documents a sampled guarantee there (this shader pair, this geometry,
 * this GPU), not a fix of anything seen in a game. Algebraically different position formulas
 * aren't expected to match and aren't tested. code_ff_invariant draws pass 1 with the fixed-function
 * pipeline.
 * Shader bytes: scripts/sm3_corpus.py asm (the source is in each array's comment). */
#include "harness/d9_test_invariant.h"

/* vs_3_0 | dcl_position v0 | dcl_position o0 | dp4 o0.x, v0, c0 | dp4 o0.y, v0, c1 | dp4 o0.z, v0, c2 | dp4 o0.w, v0, c3 */
static const DWORD k_vs_a[] = {
  0xfffe0300, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000,
  0xe00f0000, 0x03000009, 0xe0010000, 0x90e40000, 0xa0e40000, 0x03000009,
  0xe0020000, 0x90e40000, 0xa0e40001, 0x03000009, 0xe0040000, 0x90e40000,
  0xa0e40002, 0x03000009, 0xe0080000, 0x90e40000, 0xa0e40003, 0x0000ffff,
};
/* ps_3_0 | mov oC0, c0 */
static const DWORD k_ps_a[] = {
  0xffff0300, 0x02000001, 0x800f0800, 0xa0e40000, 0x0000ffff,
};
int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_invariant", "d9mt position invariance",
                                       640, 480, D3DPRESENT_INTERVAL_ONE, D3DFMT_D24S8);

  static const D3DVERTEXELEMENT9 elems[] = {
    { 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },
    D3DDECL_END()
  };
  IDirect3DVertexDeclaration9 *decl;
  IDirect3DVertexShader9 *vsA, *vsB;
  IDirect3DPixelShader9 *psA, *psB;
  if (FAILED(IDirect3DDevice9_CreateVertexDeclaration(dev, elems, &decl))
   || FAILED(IDirect3DDevice9_CreateVertexShader(dev, k_vs_a, &vsA))
   || FAILED(IDirect3DDevice9_CreateVertexShader(dev, k_vs_b, &vsB))
   || FAILED(IDirect3DDevice9_CreatePixelShader(dev, k_ps_a, &psA))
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
  static const float red[4] = { 1, 0, 0, 1 }, green[4] = { 0, 1, 0, 1 }, zero[4] = { 0, 0, 0, 0 };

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
      /* pass 1 */
      IDirect3DDevice9_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_LESS);
      IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
      IDirect3DDevice9_SetVertexShader(dev, vsA);
      IDirect3DDevice9_SetPixelShader(dev, psA);
      IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, c, 4);
      IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, red, 1);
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
        printf("code_invariant: readback failed: FAIL\n");
      } else {
        printf("code_invariant: %u failing pixels of %u covered: %s\n", failing[0], covered[0],
               failing[0] == 0 && covered[0] > 0 ? "PASS" : "FAIL");
        printf("code_invariant control: %u failing pixels of %u covered: %s\n", failing[1], covered[1],
               failing[1] == covered[1] && covered[1] > 0 ? "PASS" : "FAIL");
      }
      fflush(stdout);
    }
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }
  d9_test_release(dev);
  return 0;
}
