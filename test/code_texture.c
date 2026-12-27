#include "harness/d9_test_scene.h"

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_texture", "d9mt textured quad",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN);

  const struct D9Scene scene = d9_tex_scene(dev, texquad_ps_bytecode);

  IDirect3DVertexBuffer9 *vb = d9_quad_buffer(dev);

  enum { TEX = 8 };
  IDirect3DTexture9 *tex = NULL;
  if (FAILED(IDirect3DDevice9_CreateTexture(dev, TEX, TEX, 1, 0, D3DFMT_A8R8G8B8,
                                            D3DPOOL_MANAGED, &tex, NULL)))
    return 1;
  D3DLOCKED_RECT lr;
  if (SUCCEEDED(IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0))) {
    for (int y = 0; y < TEX; y++) {
      DWORD *row = (DWORD *)((BYTE *)lr.pBits + y * lr.Pitch);
      for (int x = 0; x < TEX; x++)
        row[x] = ((x ^ y) & 1) ? 0xFFE00000 : 0xFF0000E0;
    }
    IDirect3DTexture9_UnlockRect(tex, 0);
  }

  d9_bind_tex_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct TexVertex));
  IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

  while (d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET,
                           D3DCOLOR_XRGB(24, 24, 40), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 2);
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }

  d9_test_release(dev);
  return 0;
}
