#include "harness/d9_test_scene.h"

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_stencil", "d9mt stencil",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_D24S8);

  const struct D9Scene scene = d9_color_scene(dev);

  static const struct ColorVertex tri[3] = {
      {0.0f, 0.8f, 0.5f, 0xFFFF0000}, {0.8f, -0.8f, 0.5f, 0xFFFF0000},
      {-0.8f, -0.8f, 0.5f, 0xFFFF0000}};
  static const struct ColorVertex quad[6] = {
      {-1, 1, 0.5f, 0xFF00FF00}, {1, 1, 0.5f, 0xFF00FF00}, {1, -1, 0.5f, 0xFF00FF00},
      {-1, 1, 0.5f, 0xFF00FF00}, {1, -1, 0.5f, 0xFF00FF00}, {-1, -1, 0.5f, 0xFF00FF00}};
  IDirect3DVertexBuffer9 *triVb = d9_vertex_buffer(dev, tri, sizeof(tri), 0);
  IDirect3DVertexBuffer9 *quadVb = d9_vertex_buffer(dev, quad, sizeof(quad), 0);

  d9_bind_color_scene(dev, &scene);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILENABLE, TRUE);

  while (d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_STENCIL,
                           D3DCOLOR_XRGB(24, 24, 40), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);

    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILREF, 1);
    IDirect3DDevice9_SetStreamSource(dev, 0, triVb, 0, sizeof(struct ColorVertex));
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 1);

    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILFUNC, D3DCMP_EQUAL);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_STENCILREF, 1);
    IDirect3DDevice9_SetStreamSource(dev, 0, quadVb, 0, sizeof(struct ColorVertex));
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 2);

    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }
  d9_test_release(dev);
  return 0;
}
