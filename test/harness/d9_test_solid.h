/* One-colour textures and quads at a depth, on top of t_xfer.h. */
#ifndef D9_TEST_SOLID_H
#define D9_TEST_SOLID_H

#include "../t_xfer.h"

/* A dim x dim texture of colour c. */
static inline IDirect3DTexture9 *x_solid(int dim, DWORD c) {
  IDirect3DTexture9 *t = NULL;
  D3DLOCKED_RECT lr;
  X_CHECK(IDirect3DDevice9_CreateTexture(x_dev, dim, dim, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &t, NULL));
  X_CHECK(IDirect3DTexture9_LockRect(t, 0, &lr, NULL, 0));
  for (int y = 0; y < dim; y++)
    for (int x = 0; x < dim; x++)
      ((DWORD *)((unsigned char *)lr.pBits + y * lr.Pitch))[x] = c;
  IDirect3DTexture9_UnlockRect(t, 0);
  return t;
}

/* x_draw at depth z. */
static inline void x_quad(IDirect3DTexture9 *t, float x0, float y0, float x1, float y1, float z) {
  struct { float x, y, z, u, v; } q[4] = {
      {x0, y1, z, 0.0f, 0.0f}, {x1, y1, z, 1.0f, 0.0f},
      {x0, y0, z, 0.0f, 1.0f}, {x1, y0, z, 1.0f, 1.0f}};
  IDirect3DDevice9_SetTexture(x_dev, 0, (IDirect3DBaseTexture9 *)t);
  IDirect3DDevice9_DrawPrimitiveUP(x_dev, D3DPT_TRIANGLESTRIP, 2, q, sizeof(q[0]));
  IDirect3DDevice9_SetTexture(x_dev, 0, NULL);
}

#endif
