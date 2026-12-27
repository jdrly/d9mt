#include "harness/d9_test_scene.h"

int main(void) {
  IDirect3DDevice9 *dev = d9_test_device(
      d9_test_window("d9mt_twodraw", "d9mt twodraw", CW_USEDEFAULT, CW_USEDEFAULT, 800, 600),
      d9_test_params(800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN));

  const struct D9Scene scene = d9_color_scene(dev);

  static const struct ColorVertex verts[3] = {
      {0.0f, 0.6f, 0.5f, 0xFFFFFFFF},
      {0.6f, -0.6f, 0.5f, 0xFFFFFFFF},
      {-0.6f, -0.6f, 0.5f, 0xFFFFFFFF},
  };
  IDirect3DVertexBuffer9 *vb = d9_vertex_buffer(dev, verts, sizeof(verts), 0);

  static const float mvpZero[16] = {0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0};
  static const float tint[4] = {1,1,1,1};

  IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, tint, 1);
  d9_bind_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct ColorVertex));

  while (d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0,0,0), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);

    IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, d9_identity, 4);
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 1);

    IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, mvpZero, 4);
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 1);

    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }

  d9_test_release(dev);
  return 0;
}
