#include "harness/d9_test_scene.h"

static void writeSolidBlock(BYTE *dst, WORD rgb565) {
  dst[0] = (BYTE)(rgb565 & 0xFF);
  dst[1] = (BYTE)(rgb565 >> 8);
  dst[2] = 0; dst[3] = 0;
  dst[4] = 0; dst[5] = 0; dst[6] = 0; dst[7] = 0;
}

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_dxt", "d9mt dxt1 texture",
                                       800, 600, D3DPRESENT_INTERVAL_ONE, D3DFMT_UNKNOWN);

  const struct D9Scene scene = d9_tex_scene(dev, texquad_ps_bytecode);

  IDirect3DVertexBuffer9 *vb = d9_quad_buffer(dev);

  IDirect3DTexture9 *tex = NULL;
  if (FAILED(IDirect3DDevice9_CreateTexture(dev, 8, 8, 1, 0, D3DFMT_DXT1,
                                            D3DPOOL_MANAGED, &tex, NULL)))
    return 1;
  D3DLOCKED_RECT lr;
  if (SUCCEEDED(IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0))) {
    BYTE *base = (BYTE *)lr.pBits;
    writeSolidBlock(base + 0, 0xF800);
    writeSolidBlock(base + 8, 0x07E0);
    writeSolidBlock(base + lr.Pitch + 0, 0x001F);
    writeSolidBlock(base + lr.Pitch + 8, 0xFFE0);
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
