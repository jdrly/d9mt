#include "harness/d9_test_scene.h"

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_index", "d9mt indexed triangle",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN);

  const struct D9Scene scene = d9_color_scene(dev);

  static const struct ColorVertex verts[3] = {
      {0.0f, 0.6f, 0.5f, 0xFFFF0000},
      {0.6f, -0.6f, 0.5f, 0xFF00FF00},
      {-0.6f, -0.6f, 0.5f, 0xFF0000FF},
  };
  static const WORD indices[3] = {0, 1, 2};

  IDirect3DVertexBuffer9 *vb = d9_vertex_buffer(dev, verts, sizeof(verts), 0);

  IDirect3DIndexBuffer9 *ib = NULL;
  void *p = NULL;
  D9_CHECK(IDirect3DDevice9_CreateIndexBuffer(dev, sizeof(indices), 0, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL));
  D9_CHECK(IDirect3DIndexBuffer9_Lock(ib, 0, sizeof(indices), &p, 0));
  memcpy(p, indices, sizeof(indices));
  IDirect3DIndexBuffer9_Unlock(ib);

  d9_bind_color_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct ColorVertex));
  IDirect3DDevice9_SetIndices(dev, ib);

  while (d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET,
                           D3DCOLOR_XRGB(24, 24, 40), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0, 3, 0, 1);
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }

  d9_test_release(dev);
  return 0;
}
