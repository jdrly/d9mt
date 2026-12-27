#include "harness/d9_test_scene.h"

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_strip", "d9mt triangle strip",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN);

  const struct D9Scene scene = d9_color_scene(dev);

  static const struct ColorVertex strip[4] = {
      {-0.7f, 0.7f, 0.5f, 0xFF00FF00}, {-0.7f, -0.7f, 0.5f, 0xFF00FF00},
      {0.7f, 0.7f, 0.5f, 0xFF00FF00},  {0.7f, -0.7f, 0.5f, 0xFF00FF00}};
  IDirect3DVertexBuffer9 *vb = d9_vertex_buffer(dev, strip, sizeof(strip), 0);

  d9_bind_color_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct ColorVertex));
  IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);

  while (d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(24, 24, 40), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLESTRIP, 0, 2);
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }
  d9_test_release(dev);
  return 0;
}
