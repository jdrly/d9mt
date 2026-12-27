#include "harness/d9_test_scene.h"

static IDirect3DVertexBuffer9 *makeTriangle(IDirect3DDevice9 *dev, float z,
                                            DWORD color) {
  const struct ColorVertex verts[3] = {
      {0.0f, 0.7f, z, color},
      {0.7f, -0.7f, z, color},
      {-0.7f, -0.7f, z, color},
  };
  return d9_vertex_buffer(dev, verts, sizeof(verts), 0);
}

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_depth", "d9mt depth test",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_D24S8);

  const struct D9Scene scene = d9_color_scene(dev);

  IDirect3DVertexBuffer9 *nearVb = makeTriangle(dev, 0.3f, 0xFF0000FF);
  IDirect3DVertexBuffer9 *farVb = makeTriangle(dev, 0.7f, 0xFFFF0000);

  d9_bind_color_scene(dev, &scene);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, TRUE);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);

  while (d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
                           D3DCOLOR_XRGB(16, 16, 40), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_SetStreamSource(dev, 0, nearVb, 0, sizeof(struct ColorVertex));
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 1);
    IDirect3DDevice9_SetStreamSource(dev, 0, farVb, 0, sizeof(struct ColorVertex));
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 1);
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }

  d9_test_release(dev);
  return 0;
}
