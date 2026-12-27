/* Row-vector 4x4 matrices, a logging HRESULT check and a one-pixel readback. CHECK prints through
 * the including test's LOG(). */
#ifndef D9_TEST_MATRIX_H
#define D9_TEST_MATRIX_H

#include "d9_test_init.h"
#include <math.h>

#define CHECK(call) do { \
    HRESULT _hr = (call); \
    printf("[HR ] %-46s -> 0x%08lx %s\n", #call, (unsigned long)_hr, \
           SUCCEEDED(_hr) ? "OK" : "**FAIL**"); \
    fflush(stdout); \
    if (FAILED(_hr)) LOG("!!! FAILED at %s:%d hr=0x%08lx", __FILE__, __LINE__, (unsigned long)_hr); \
  } while (0)

typedef float mat4[16];
static inline void m_identity(mat4 m) {
  for (int i = 0; i < 16; i++) m[i] = 0.0f;
  m[0] = m[5] = m[10] = m[15] = 1.0f;
}
static inline void m_mul(mat4 out, const mat4 a, const mat4 b) {
  mat4 t;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 4; c++) {
      float s = 0.0f;
      for (int k = 0; k < 4; k++) s += a[r*4+k] * b[k*4+c];
      t[r*4+c] = s;
    }
  for (int i = 0; i < 16; i++) out[i] = t[i];
}
static inline void m_rot_y(mat4 m, float a) {
  m_identity(m);
  float c = cosf(a), s = sinf(a);
  m[0] = c;  m[2] = -s;
  m[8] = s;  m[10] = c;
}
static inline void m_rot_x(mat4 m, float a) {
  m_identity(m);
  float c = cosf(a), s = sinf(a);
  m[5] = c;  m[6] = s;
  m[9] = -s; m[10] = c;
}
static inline void m_translate(mat4 m, float x, float y, float z) {
  m_identity(m);
  m[12] = x; m[13] = y; m[14] = z;
}
static inline void m_persp(mat4 m, float fovy, float aspect, float zn, float zf) {
  for (int i = 0; i < 16; i++) m[i] = 0.0f;
  float ys = 1.0f / tanf(fovy * 0.5f);
  float xs = ys / aspect;
  m[0] = xs;
  m[5] = ys;
  m[10] = zf / (zf - zn);
  m[11] = 1.0f;
  m[14] = -zn * zf / (zf - zn);
}
/* HLSL's default column-major layout reads c0..c3 as matrix columns (mul(pos, M) via dp4), so a
 * row-vector matrix is uploaded transposed. */
static inline void m_transpose(mat4 m) {
  mat4 t;
  for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++) t[c*4+r] = m[r*4+c];
  memcpy(m, t, sizeof(t));
}

/* The render target's pixel without its alpha, or 0xdeadbeef when it can't be read. */
static inline DWORD read_px(IDirect3DDevice9 *dev, UINT x, UINT y) {
  IDirect3DSurface9 *rt = NULL, *sys = NULL;
  D3DSURFACE_DESC d;
  D3DLOCKED_RECT lr;
  DWORD c = 0xdeadbeef;
  if (FAILED(IDirect3DDevice9_GetRenderTarget(dev, 0, &rt))) return c;
  IDirect3DSurface9_GetDesc(rt, &d);
  if (SUCCEEDED(IDirect3DDevice9_CreateOffscreenPlainSurface(
          dev, d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL))) {
    if (SUCCEEDED(IDirect3DDevice9_GetRenderTargetData(dev, rt, sys)) &&
        SUCCEEDED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
      c = ((DWORD *)((BYTE *)lr.pBits + y * lr.Pitch))[x] & 0x00ffffff;
      IDirect3DSurface9_UnlockRect(sys);
    }
    IDirect3DSurface9_Release(sys);
  }
  IDirect3DSurface9_Release(rt);
  return c;
}

#endif
