#include "harness/d9_test_matrix.h"
#include "harness/d9_test_scene.h"

#define LOG(...)  do { printf("[tex] " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

enum { W = 1504, H = 924, FRAMES = 1000000, TEX = 256 };

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_texcube3d", "d9mt texcube3d", W, H,
                                       D3DPRESENT_INTERVAL_IMMEDIATE, D3DFMT_D24S8);

  const struct D9Scene scene = d9_tex_scene(dev, texquad_ps_bytecode);

  static const struct TexVertex verts[24] = {
    {-0.5f,-0.5f,-0.5f, 0,1},{ 0.5f,-0.5f,-0.5f, 1,1},{ 0.5f, 0.5f,-0.5f, 1,0},{-0.5f, 0.5f,-0.5f, 0,0},
    { 0.5f,-0.5f, 0.5f, 0,1},{-0.5f,-0.5f, 0.5f, 1,1},{-0.5f, 0.5f, 0.5f, 1,0},{ 0.5f, 0.5f, 0.5f, 0,0},
    {-0.5f,-0.5f, 0.5f, 0,1},{-0.5f,-0.5f,-0.5f, 1,1},{-0.5f, 0.5f,-0.5f, 1,0},{-0.5f, 0.5f, 0.5f, 0,0},
    { 0.5f,-0.5f,-0.5f, 0,1},{ 0.5f,-0.5f, 0.5f, 1,1},{ 0.5f, 0.5f, 0.5f, 1,0},{ 0.5f, 0.5f,-0.5f, 0,0},
    {-0.5f, 0.5f,-0.5f, 0,1},{ 0.5f, 0.5f,-0.5f, 1,1},{ 0.5f, 0.5f, 0.5f, 1,0},{-0.5f, 0.5f, 0.5f, 0,0},
    {-0.5f,-0.5f, 0.5f, 0,1},{ 0.5f,-0.5f, 0.5f, 1,1},{ 0.5f,-0.5f,-0.5f, 1,0},{-0.5f,-0.5f,-0.5f, 0,0},
  };
  WORD idx[36];
  for (int f = 0; f < 6; f++) {
    WORD b = (WORD)(f * 4);
    WORD *o = &idx[f * 6];
    o[0]=b; o[1]=(WORD)(b+1); o[2]=(WORD)(b+2);
    o[3]=b; o[4]=(WORD)(b+2); o[5]=(WORD)(b+3);
  }

  IDirect3DVertexBuffer9 *vb = NULL;
  IDirect3DIndexBuffer9  *ib = NULL;
  CHECK(IDirect3DDevice9_CreateVertexBuffer(dev, sizeof(verts), 0, 0, D3DPOOL_DEFAULT, &vb, NULL));
  CHECK(IDirect3DDevice9_CreateIndexBuffer(dev, sizeof(idx), 0, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL));
  { void *p = NULL; CHECK(IDirect3DVertexBuffer9_Lock(vb, 0, sizeof(verts), &p, 0));
    memcpy(p, verts, sizeof(verts)); IDirect3DVertexBuffer9_Unlock(vb); }
  { void *p = NULL; CHECK(IDirect3DIndexBuffer9_Lock(ib, 0, sizeof(idx), &p, 0));
    memcpy(p, idx, sizeof(idx)); IDirect3DIndexBuffer9_Unlock(ib); }

  IDirect3DTexture9 *tex = NULL;
  CHECK(IDirect3DDevice9_CreateTexture(dev, TEX, TEX, 1, 0, D3DFMT_A8R8G8B8,
                                       D3DPOOL_MANAGED, &tex, NULL));
  { D3DLOCKED_RECT lr;
    CHECK(IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0));
    for (int ty = 0; ty < TEX; ty++) {
      DWORD *row = (DWORD *)((BYTE *)lr.pBits + ty * lr.Pitch);
      for (int tx = 0; tx < TEX; tx++) {
        BYTE r = (BYTE)tx;
        BYTE g = (BYTE)ty;
        BYTE b = (((tx >> 5) ^ (ty >> 5)) & 1) ? 240 : 40;
        row[tx] = 0xFF000000u | ((DWORD)r << 16) | ((DWORD)g << 8) | b;
      }
    }
    IDirect3DTexture9_UnlockRect(tex, 0);
    LOG("texture %dx%d A8R8G8B8 filled (R=u, G=v, B=checker)", TEX, TEX);
  }

  d9_bind_scene(dev, &scene);
  CHECK(IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct TexVertex)));
  CHECK(IDirect3DDevice9_SetIndices(dev, ib));
  CHECK(IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)tex));
  CHECK(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR));
  CHECK(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR));
  CHECK(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE));
  CHECK(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP));
  CHECK(IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP));
  CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_TRUE));
  CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE));
  CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE));
  CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE));

  mat4 proj, view;
  m_persp(proj, 3.14159265f / 3.0f, (float)W / (float)H, 0.5f, 20.0f);
  m_translate(view, 0.0f, 0.0f, 3.0f);

  for (int f = 0; f < FRAMES; f++) {
    mat4 rx, ry, world, wv, mvp;
    float ang = (float)f * 0.03f;
    m_rot_y(ry, ang);
    m_rot_x(rx, ang * 0.5f);
    m_mul(world, rx, ry);
    m_mul(wv, world, view);
    m_mul(mvp, wv, proj);

    m_transpose(mvp);
    CHECK(IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, mvp, 4));

    CHECK(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
                                 D3DCOLOR_XRGB(16, 16, 40), 1.0f, 0));
    CHECK(IDirect3DDevice9_BeginScene(dev));
    CHECK(IDirect3DDevice9_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0, 24, 0, 12));
    CHECK(IDirect3DDevice9_EndScene(dev));
    CHECK(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL));
  }

  d9_test_release(dev);
  return 0;
}
