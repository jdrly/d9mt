#include "harness/d9_test_matrix.h"
#include "harness/d9_test_scene.h"

#define LOG(...)  do { printf("[cube] " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

enum { W = 1504, H = 924, FRAMES = 1000000 };

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_cube3d", "d9mt cube3d", W, H,
                                       D3DPRESENT_INTERVAL_IMMEDIATE, D3DFMT_D24S8);

  const struct D9Scene scene = d9_color_scene(dev);

  static const struct ColorVertex verts[8] = {
      {-0.5f,-0.5f,-0.5f, 0xFFFF0000}, { 0.5f,-0.5f,-0.5f, 0xFF00FF00},
      { 0.5f, 0.5f,-0.5f, 0xFF0000FF}, {-0.5f, 0.5f,-0.5f, 0xFFFFFF00},
      {-0.5f,-0.5f, 0.5f, 0xFFFF00FF}, { 0.5f,-0.5f, 0.5f, 0xFF00FFFF},
      { 0.5f, 0.5f, 0.5f, 0xFFFFFFFF}, {-0.5f, 0.5f, 0.5f, 0xFF808080}};
  static const WORD idx[36] = {
      0,1,2, 0,2,3,  4,6,5, 4,7,6,  0,4,5, 0,5,1,
      3,2,6, 3,6,7,  1,5,6, 1,6,2,  0,3,7, 0,7,4};

  IDirect3DVertexBuffer9 *vb = NULL;
  IDirect3DIndexBuffer9  *ib = NULL;
  CHECK(IDirect3DDevice9_CreateVertexBuffer(dev, sizeof(verts), 0, 0, D3DPOOL_DEFAULT, &vb, NULL));
  CHECK(IDirect3DDevice9_CreateIndexBuffer(dev, sizeof(idx), 0, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL));
  { void *p = NULL; CHECK(IDirect3DVertexBuffer9_Lock(vb, 0, sizeof(verts), &p, 0));
    memcpy(p, verts, sizeof(verts)); IDirect3DVertexBuffer9_Unlock(vb); }
  { void *p = NULL; CHECK(IDirect3DIndexBuffer9_Lock(ib, 0, sizeof(idx), &p, 0));
    memcpy(p, idx, sizeof(idx)); IDirect3DIndexBuffer9_Unlock(ib); }

  d9_bind_scene(dev, &scene);
  CHECK(IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct ColorVertex)));
  CHECK(IDirect3DDevice9_SetIndices(dev, ib));
  CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_TRUE));
  CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE));
  CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE));
  CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE));

  { static const float tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    CHECK(IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, tint, 1)); }

  mat4 proj, view;
  m_persp(proj, 3.14159265f / 3.0f, (float)W / (float)H, 0.5f, 20.0f);
  m_translate(view, 0.0f, 0.0f, 3.0f);

  DWORD prev_center = 0xdeadbeef;

  for (int f = 0; f < FRAMES; f++) {
    LOG("======== FRAME %d ========", f);

    mat4 world, wv, mvp;
    m_rot_y(world, (float)f * 0.03f);
    m_mul(wv, world, view);
    m_mul(mvp, wv, proj);
    LOG("mvp row0 = %.3f %.3f %.3f %.3f", mvp[0], mvp[1], mvp[2], mvp[3]);
    LOG("mvp row3 = %.3f %.3f %.3f %.3f", mvp[12], mvp[13], mvp[14], mvp[15]);
    m_transpose(mvp);
    CHECK(IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, mvp, 4));

    CHECK(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER,
                                 D3DCOLOR_XRGB(16, 16, 40), 1.0f, 0));
    CHECK(IDirect3DDevice9_BeginScene(dev));
    CHECK(IDirect3DDevice9_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 0, 8, 0, 12));
    CHECK(IDirect3DDevice9_EndScene(dev));
    CHECK(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL));

    DWORD center = read_px(dev, W / 2, H / 2);
    DWORD bg = 0x101028;
    LOG("readback center(%d,%d) = 0x%06lx  (bg=0x%06lx)", W/2, H/2,
        (unsigned long)center, (unsigned long)bg);
    for (int gy = 0; gy < 3; gy++) {
      DWORD row[3];
      for (int gx = 0; gx < 3; gx++)
        row[gx] = read_px(dev, W/4 + gx*(W/4), H/4 + gy*(H/4));
      LOG("  grid[%d] = %06lx %06lx %06lx", gy,
          (unsigned long)row[0], (unsigned long)row[1], (unsigned long)row[2]);
    }
    int visible = (center != bg && center != 0xdeadbeef);
    int changed = (f > 0 && center != prev_center);
    LOG("visible=%d (center!=bg)   changed=%d (center!=prev)", visible, changed);
    prev_center = center;
  }

  d9_test_release(dev);
  return 0;
}
