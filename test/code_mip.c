#include "harness/d9_test_scene.h"

static void fillLevel(IDirect3DTexture9 *tex, UINT level, UINT dim, DWORD color) {
  D3DLOCKED_RECT lr;
  if (SUCCEEDED(IDirect3DTexture9_LockRect(tex, level, &lr, NULL, 0))) {
    for (UINT y = 0; y < dim; y++) {
      DWORD *row = (DWORD *)((BYTE *)lr.pBits + y * lr.Pitch);
      for (UINT x = 0; x < dim; x++)
        row[x] = color;
    }
    IDirect3DTexture9_UnlockRect(tex, level);
  }
}

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_mip", "d9mt mipmap",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN);

  const struct D9Scene scene = d9_tex_scene(dev, texquad_ps_bytecode);

  static const struct TexVertex verts[12] = {
      {-0.7f, 0.7f, 0.5f, 0.0f, 0.0f},  {0.7f, 0.7f, 0.5f, 1.0f, 0.0f},
      {0.7f, -0.7f, 0.5f, 1.0f, 1.0f},  {-0.7f, 0.7f, 0.5f, 0.0f, 0.0f},
      {0.7f, -0.7f, 0.5f, 1.0f, 1.0f},  {-0.7f, -0.7f, 0.5f, 0.0f, 1.0f},
      /* top left corner, minified four times: level 1, but level 0 with D3DTEXF_NONE */
      {-1.0f, 1.0f, 0.5f, 0.0f, 0.0f},  {-0.75f, 1.0f, 0.5f, 100.0f, 0.0f},
      {-0.75f, 0.75f, 0.5f, 100.0f, 100.0f}, {-1.0f, 1.0f, 0.5f, 0.0f, 0.0f},
      {-0.75f, 0.75f, 0.5f, 100.0f, 100.0f}, {-1.0f, 0.75f, 0.5f, 0.0f, 100.0f}};
  IDirect3DVertexBuffer9 *vb = d9_vertex_buffer(dev, verts, sizeof(verts), 0);

  IDirect3DTexture9 *tex = NULL;
  if (FAILED(IDirect3DDevice9_CreateTexture(dev, 4, 4, 2, 0, D3DFMT_A8R8G8B8,
                                            D3DPOOL_MANAGED, &tex, NULL)))
    return 1;
  fillLevel(tex, 0, 4, 0xFFFF0000);
  fillLevel(tex, 1, 2, 0xFF0000FF);

  d9_bind_tex_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct TexVertex));
  IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);

  while (d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(24, 24, 40), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_POINT);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAXMIPLEVEL, 1);
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 2);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAXMIPLEVEL, 0);
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 6, 2);
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }
  d9_test_release(dev);
  return 0;
}
