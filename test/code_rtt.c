#include "harness/d9_test_scene.h"

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_rtt", "d9mt render to texture",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN);

  const struct D9Scene scene = d9_tex_scene(dev, texquad_ps_bytecode);

  IDirect3DVertexBuffer9 *vb = d9_quad_buffer(dev);

  IDirect3DTexture9 *rtTex = NULL;
  if (FAILED(IDirect3DDevice9_CreateTexture(dev, 800, 600, 1,
                                            D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8,
                                            D3DPOOL_DEFAULT, &rtTex, NULL)))
    return 1;
  IDirect3DSurface9 *rtSurf = NULL;
  IDirect3DTexture9_GetSurfaceLevel(rtTex, 0, &rtSurf);
  IDirect3DSurface9 *backBuffer = NULL;
  IDirect3DDevice9_GetRenderTarget(dev, 0, &backBuffer);

  d9_bind_tex_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct TexVertex));
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);

  while (d9_test_pump()) {
    IDirect3DDevice9_SetRenderTarget(dev, 0, rtSurf);
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET,
                           D3DCOLOR_XRGB(220, 0, 0), 1.0f, 0);

    IDirect3DDevice9_SetRenderTarget(dev, 0, backBuffer);
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET,
                           D3DCOLOR_XRGB(24, 24, 40), 1.0f, 0);
    IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)rtTex);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, 0, 2);
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }

  d9_test_release(dev);
  return 0;
}
