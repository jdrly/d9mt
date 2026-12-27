#include "harness/d9_test_scene.h"

static const unsigned char alpha_ps_bytecode[] = {
#include "alpha_ps_bytecode.inc"
};

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_alpha", "d9mt alpha test",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN);

  const struct D9Scene scene = d9_tex_scene(dev, alpha_ps_bytecode);

  IDirect3DVertexBuffer9 *vb = d9_quad_buffer(dev);

  IDirect3DTexture9 *tex = NULL;
  if (FAILED(IDirect3DDevice9_CreateTexture(dev, 2, 1, 1, 0, D3DFMT_A8R8G8B8,
                                            D3DPOOL_MANAGED, &tex, NULL)))
    return 1;
  D3DLOCKED_RECT lr;
  if (SUCCEEDED(IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0))) {
    DWORD *px = (DWORD *)lr.pBits;
    px[0] = 0xFFFFFFFF;
    px[1] = 0x00FFFFFF;
    IDirect3DTexture9_UnlockRect(tex, 0);
  }

  d9_bind_tex_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct TexVertex));
  IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, TRUE);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHAFUNC, D3DCMP_GREATER);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHAREF, 128);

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
