/* What code_invariant and code_ff_invariant share: the second pass's shaders, the transform, the
 * heightfield and the pixel counter. Shader bytes: scripts/sm3_corpus.py asm (the source is in
 * each array's comment). */
#ifndef D9_TEST_INVARIANT_H
#define D9_TEST_INVARIANT_H

#include "d9_test_init.h"
#include <math.h>

/* vs_3_0 | def c8, 0.37, 1.91, -0.53, 2.75 | dcl_position v0 | dcl_position o0 | dcl_texcoord0 o1 | dcl_texcoord1 o2 | dcl_texcoord2 o3 | mul r0, v0.yzxw, c8 | mad r1, v0.zxyw, c8.wzyx, r0 | dp4 o0.x, v0, c0 | mad r2, r1, r1, c8 | dp4 o0.y, v0, c1 | mul r3, r2.wzyx, r0 | dp4 o0.z, v0, c2 | mad r4, r3, c8.y, r1 | dp4 o0.w, v0, c3 | mov o1, r2 | mov o2, r3 | mov o3, r4 */
static const DWORD k_vs_b[] = {
  0xfffe0300, 0x05000051, 0xa00f0008, 0x3ebd70a4, 0x3ff47ae1, 0xbf07ae14,
  0x40300000, 0x0200001f, 0x80000000, 0x900f0000, 0x0200001f, 0x80000000,
  0xe00f0000, 0x0200001f, 0x80000005, 0xe00f0001, 0x0200001f, 0x80010005,
  0xe00f0002, 0x0200001f, 0x80020005, 0xe00f0003, 0x03000005, 0x800f0000,
  0x90c90000, 0xa0e40008, 0x04000004, 0x800f0001, 0x90d20000, 0xa01b0008,
  0x80e40000, 0x03000009, 0xe0010000, 0x90e40000, 0xa0e40000, 0x04000004,
  0x800f0002, 0x80e40001, 0x80e40001, 0xa0e40008, 0x03000009, 0xe0020000,
  0x90e40000, 0xa0e40001, 0x03000005, 0x800f0003, 0x801b0002, 0x80e40000,
  0x03000009, 0xe0040000, 0x90e40000, 0xa0e40002, 0x04000004, 0x800f0004,
  0x80e40003, 0xa0550008, 0x80e40001, 0x03000009, 0xe0080000, 0x90e40000,
  0xa0e40003, 0x02000001, 0xe00f0001, 0x80e40002, 0x02000001, 0xe00f0002,
  0x80e40003, 0x02000001, 0xe00f0003, 0x80e40004, 0x0000ffff,
};
/* ps_3_0 | dcl_texcoord0 v0 | dcl_texcoord1 v1 | dcl_texcoord2 v2 | mul r0, v0, c1 | mad r0, v1, c1, r0 | mad r0, v2, c1, r0 | add oC0, r0, c0 */
static const DWORD k_ps_b[] = {
  0xffff0300, 0x0200001f, 0x80000005, 0x900f0000, 0x0200001f, 0x80010005,
  0x900f0001, 0x0200001f, 0x80020005, 0x900f0002, 0x03000005, 0x800f0000,
  0x90e40000, 0xa0e40001, 0x04000004, 0x800f0000, 0x90e40001, 0xa0e40001,
  0x80e40000, 0x04000004, 0x800f0000, 0x90e40002, 0xa0e40001, 0x80e40000,
  0x03000002, 0x800f0800, 0x80e40000, 0xa0e40000, 0x0000ffff,
};

#define GW 64
#define GH 48

struct V { float x, y, z; };

/* row-vector 4x4: out = a * b */
static void mat_mul(double out[4][4], const double a[4][4], const double b[4][4]) {
  double t[4][4];
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++) {
      t[i][j] = 0.0;
      for (int k = 0; k < 4; k++) t[i][j] += a[i][k] * b[k][j];
    }
  memcpy(out, t, sizeof(t));
}

/* M = rotate-x * rotate-y * translate * perspective: c0..c3 for dp4 o0.<i>, v0, c<i> (its
 * columns), and M itself, row-major as D3D9's, for a fixed-function pass */
static void transform(float c[16], D3DMATRIX *proj) {
  const double ax = 0.43, ay = 0.31, n = 0.5, f = 20.0, q = f / (f - n);
  const double h = 1.0 / tan(0.5 * 1.0472), w = h * 0.75;
  const double rx[4][4] = { { 1, 0, 0, 0 }, { 0, cos(ax), sin(ax), 0 }, { 0, -sin(ax), cos(ax), 0 }, { 0, 0, 0, 1 } };
  const double ry[4][4] = { { cos(ay), 0, -sin(ay), 0 }, { 0, 1, 0, 0 }, { sin(ay), 0, cos(ay), 0 }, { 0, 0, 0, 1 } };
  const double tr[4][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 }, { 0.07, -0.05, 3.2, 1 } };
  const double pr[4][4] = { { w, 0, 0, 0 }, { 0, h, 0, 0 }, { 0, 0, q, 1 }, { 0, 0, -q * n, 0 } };
  double m[4][4];
  mat_mul(m, rx, ry);
  mat_mul(m, m, tr);
  mat_mul(m, m, pr);
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++)
      c[i * 4 + j] = (float)m[j][i];
  for (int i = 0; i < 4; i++)
    for (int j = 0; j < 4; j++)
      proj->m[i][j] = (float)m[i][j];
}

/* frame 3: count red (pass 2 failed EQUAL) and covered pixels in each half of the backbuffer
 * ([0] the test, [1] the control) */
static int count_pixels(IDirect3DDevice9 *dev, unsigned failing[2], unsigned covered[2]) {
  IDirect3DSurface9 *rt = NULL, *sys = NULL;
  D3DSURFACE_DESC desc;
  D3DLOCKED_RECT lr;
  failing[0] = failing[1] = covered[0] = covered[1] = 0;
  if (FAILED(IDirect3DDevice9_GetRenderTarget(dev, 0, &rt))) return 0;
  IDirect3DSurface9_GetDesc(rt, &desc);
  if (FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, desc.Width, desc.Height, desc.Format,
                                                          D3DPOOL_SYSTEMMEM, &sys, NULL))
   || FAILED(IDirect3DDevice9_GetRenderTargetData(dev, rt, sys))
   || FAILED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
    if (sys) IDirect3DSurface9_Release(sys);
    IDirect3DSurface9_Release(rt);
    return 0;
  }
  for (UINT y = 0; y < desc.Height; y++) {
    const DWORD *row = (const DWORD *)((const BYTE *)lr.pBits + y * lr.Pitch);
    for (UINT x = 0; x < desc.Width; x++) {
      const DWORD p = row[x] & 0x00ffffffu;
      const int h = x >= desc.Width / 2u;
      if (p == 0x00ff0000u) { failing[h]++; covered[h]++; }
      else if (p == 0x0000ff00u) covered[h]++;
    }
  }
  IDirect3DSurface9_UnlockRect(sys);
  IDirect3DSurface9_Release(sys);
  IDirect3DSurface9_Release(rt);
  return 1;
}

/* (GW+1) x (GH+1) vertices, two triangles per cell */
static void heightfield(IDirect3DDevice9 *dev, IDirect3DVertexBuffer9 **vb, IDirect3DIndexBuffer9 **ib) {
  static struct V verts[(GW + 1) * (GH + 1)];
  static WORD idx[GW * GH * 6];
  for (int j = 0; j <= GH; j++)
    for (int i = 0; i <= GW; i++) {
      float x = -1.6f + 3.2f * (float)i / GW, y = -1.2f + 2.4f * (float)j / GH;
      struct V v = { x, y, 0.25f * sinf(3.1f * x) * cosf(2.3f * y) };
      verts[j * (GW + 1) + i] = v;
    }
  int n = 0;
  for (int j = 0; j < GH; j++)
    for (int i = 0; i < GW; i++) {
      WORD a = (WORD)(j * (GW + 1) + i), b = (WORD)(a + 1), c = (WORD)(a + GW + 1), d = (WORD)(c + 1);
      idx[n++] = a; idx[n++] = b; idx[n++] = c;
      idx[n++] = c; idx[n++] = b; idx[n++] = d;
    }
  void *p;
  D9_CHECK(IDirect3DDevice9_CreateVertexBuffer(dev, sizeof(verts), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, vb, NULL));
  D9_CHECK(IDirect3DDevice9_CreateIndexBuffer(dev, sizeof(idx), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, ib, NULL));
  IDirect3DVertexBuffer9_Lock(*vb, 0, 0, &p, 0); memcpy(p, verts, sizeof(verts)); IDirect3DVertexBuffer9_Unlock(*vb);
  IDirect3DIndexBuffer9_Lock(*ib, 0, 0, &p, 0); memcpy(p, idx, sizeof(idx)); IDirect3DIndexBuffer9_Unlock(*ib);
}

#endif
