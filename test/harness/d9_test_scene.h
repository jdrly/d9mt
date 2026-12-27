/* The shaders and vertex setup of the basic scenes: shadertri (a colour per vertex) or texquad
 * (one texture), with an identity transform. */
#ifndef D9_TEST_SCENE_H
#define D9_TEST_SCENE_H

#include "d9_test_init.h"

static const unsigned char shadertri_vs_bytecode[] = {
#include "../shadertri_vs_bytecode.inc"
};
static const unsigned char shadertri_ps_bytecode[] = {
#include "../shadertri_ps_bytecode.inc"
};
static const unsigned char texquad_vs_bytecode[] = {
#include "../texquad_vs_bytecode.inc"
};
static const unsigned char texquad_ps_bytecode[] = {
#include "../texquad_ps_bytecode.inc"
};

struct ColorVertex { float x, y, z; DWORD color; };
struct TexVertex { float x, y, z, u, v; };

struct D9Scene {
  IDirect3DVertexShader9 *vs;
  IDirect3DPixelShader9 *ps;
  IDirect3DVertexDeclaration9 *decl;
};

static const float d9_identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

static inline struct D9Scene d9_scene(IDirect3DDevice9 *dev, const void *vs, const void *ps,
                                      BYTE type, BYTE usage) {
  const D3DVERTEXELEMENT9 elems[] = {
      {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
      {0, 12, type, D3DDECLMETHOD_DEFAULT, usage, 0},
      D3DDECL_END()};
  struct D9Scene s = {0};
  D9_CHECK(IDirect3DDevice9_CreateVertexShader(dev, (const DWORD *)vs, &s.vs));
  D9_CHECK(IDirect3DDevice9_CreatePixelShader(dev, (const DWORD *)ps, &s.ps));
  D9_CHECK(IDirect3DDevice9_CreateVertexDeclaration(dev, elems, &s.decl));
  return s;
}

static inline struct D9Scene d9_color_scene(IDirect3DDevice9 *dev) {
  return d9_scene(dev, shadertri_vs_bytecode, shadertri_ps_bytecode, D3DDECLTYPE_D3DCOLOR, D3DDECLUSAGE_COLOR);
}

static inline struct D9Scene d9_tex_scene(IDirect3DDevice9 *dev, const void *ps) {
  return d9_scene(dev, texquad_vs_bytecode, ps, D3DDECLTYPE_FLOAT2, D3DDECLUSAGE_TEXCOORD);
}

static inline void d9_bind_scene(IDirect3DDevice9 *dev, const struct D9Scene *s) {
  IDirect3DDevice9_SetVertexDeclaration(dev, s->decl);
  IDirect3DDevice9_SetVertexShader(dev, s->vs);
  IDirect3DDevice9_SetPixelShader(dev, s->ps);
}

static inline void d9_bind_color_scene(IDirect3DDevice9 *dev, const struct D9Scene *s) {
  static const float tint[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, d9_identity, 4);
  IDirect3DDevice9_SetPixelShaderConstantF(dev, 0, tint, 1);
  d9_bind_scene(dev, s);
}

static inline void d9_bind_tex_scene(IDirect3DDevice9 *dev, const struct D9Scene *s) {
  IDirect3DDevice9_SetVertexShaderConstantF(dev, 0, d9_identity, 4);
  d9_bind_scene(dev, s);
}

static inline IDirect3DVertexBuffer9 *d9_vertex_buffer(IDirect3DDevice9 *dev, const void *data, UINT size, DWORD usage) {
  IDirect3DVertexBuffer9 *vb = NULL;
  void *p = NULL;
  D9_CHECK(IDirect3DDevice9_CreateVertexBuffer(dev, size, usage, 0, D3DPOOL_DEFAULT, &vb, NULL));
  D9_CHECK(IDirect3DVertexBuffer9_Lock(vb, 0, size, &p, 0));
  memcpy(p, data, size);
  IDirect3DVertexBuffer9_Unlock(vb);
  return vb;
}

static inline IDirect3DIndexBuffer9 *d9_index_buffer(IDirect3DDevice9 *dev, const WORD *data, UINT size) {
  IDirect3DIndexBuffer9 *ib = NULL;
  void *p = NULL;
  D9_CHECK(IDirect3DDevice9_CreateIndexBuffer(dev, size, 0, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL));
  D9_CHECK(IDirect3DIndexBuffer9_Lock(ib, 0, size, &p, 0));
  memcpy(p, data, size);
  IDirect3DIndexBuffer9_Unlock(ib);
  return ib;
}

/* Two triangles over the middle 70 % of the target. */
static inline IDirect3DVertexBuffer9 *d9_quad_buffer(IDirect3DDevice9 *dev) {
  static const struct TexVertex verts[6] = {
      {-0.7f, 0.7f, 0.5f, 0.0f, 0.0f},  {0.7f, 0.7f, 0.5f, 1.0f, 0.0f},
      {0.7f, -0.7f, 0.5f, 1.0f, 1.0f},  {-0.7f, 0.7f, 0.5f, 0.0f, 0.0f},
      {0.7f, -0.7f, 0.5f, 1.0f, 1.0f},  {-0.7f, -0.7f, 0.5f, 0.0f, 1.0f}};
  return d9_vertex_buffer(dev, verts, sizeof(verts), 0);
}

#endif
