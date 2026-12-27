#include "harness/d9_test_scene.h"

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_cull", "d9mt backface cull",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN);

  const struct D9Scene scene = d9_color_scene(dev);

  static const struct ColorVertex data[6] = {
      {-0.8f, 0.7f, 0.5f, 0xFF40C0FF}, {-0.4f, -0.7f, 0.5f, 0xFF40C0FF}, {-0.8f, -0.7f, 0.5f, 0xFF40C0FF},
      {0.8f, 0.7f, 0.5f, 0xFFFFC040},  {0.4f, -0.7f, 0.5f, 0xFFFFC040},  {0.8f, -0.7f, 0.5f, 0xFFFFC040}};

  IDirect3DVertexBuffer9 *vb = d9_vertex_buffer(dev, data, sizeof(data), 0);

  d9_bind_color_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct ColorVertex));
  IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_CCW);

  while (d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(24, 24, 40), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 2);
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }
  d9_test_release(dev);
  return 0;
}
