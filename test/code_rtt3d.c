#include "harness/d9_test_matrix.h"
#include "harness/d9_test_scene.h"

#define LOG(...)  do { printf("[rtt] " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

enum { W = 1504, H = 924, RT = 512, FRAMES = 1000000 };

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_rtt3d", "d9mt rtt3d", W, H,
                                       D3DPRESENT_INTERVAL_IMMEDIATE, D3DFMT_D24S8);

  IDirect3DSurface9 *backRT=NULL, *backDepth=NULL;
  CHECK(IDirect3DDevice9_GetRenderTarget(dev, 0, &backRT));
  CHECK(IDirect3DDevice9_GetDepthStencilSurface(dev, &backDepth));

  IDirect3DTexture9 *rtTex=NULL; IDirect3DSurface9 *rtSurf=NULL, *rtDepth=NULL;
  CHECK(IDirect3DDevice9_CreateTexture(dev, RT, RT, 1, D3DUSAGE_RENDERTARGET,
        D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &rtTex, NULL));
  CHECK(IDirect3DTexture9_GetSurfaceLevel(rtTex, 0, &rtSurf));
  CHECK(IDirect3DDevice9_CreateDepthStencilSurface(dev, RT, RT, D3DFMT_D24S8,
        D3DMULTISAMPLE_NONE, 0, TRUE, &rtDepth, NULL));

  IDirect3DVertexShader9 *cvs=NULL,*qvs=NULL; IDirect3DPixelShader9 *cps=NULL,*qps=NULL;
  CHECK(IDirect3DDevice9_CreateVertexShader(dev,(const DWORD*)shadertri_vs_bytecode,&cvs));
  CHECK(IDirect3DDevice9_CreatePixelShader (dev,(const DWORD*)shadertri_ps_bytecode,&cps));
  CHECK(IDirect3DDevice9_CreateVertexShader(dev,(const DWORD*)texquad_vs_bytecode,&qvs));
  CHECK(IDirect3DDevice9_CreatePixelShader (dev,(const DWORD*)texquad_ps_bytecode,&qps));

  static const D3DVERTEXELEMENT9 cdsc[] = {
    {0,0, D3DDECLTYPE_FLOAT3,  D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION,0},
    {0,12,D3DDECLTYPE_D3DCOLOR,D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR,   0}, D3DDECL_END()};
  static const D3DVERTEXELEMENT9 tdsc[] = {
    {0,0, D3DDECLTYPE_FLOAT3,  D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION,0},
    {0,12,D3DDECLTYPE_FLOAT2,  D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD,0}, D3DDECL_END()};
  IDirect3DVertexDeclaration9 *cvd=NULL,*tvd=NULL;
  CHECK(IDirect3DDevice9_CreateVertexDeclaration(dev, cdsc, &cvd));
  CHECK(IDirect3DDevice9_CreateVertexDeclaration(dev, tdsc, &tvd));

  static const struct ColorVertex cube[8] = {
    {-0.5f,-0.5f,-0.5f,0xFFFF0000},{ 0.5f,-0.5f,-0.5f,0xFF00FF00},
    { 0.5f, 0.5f,-0.5f,0xFF0000FF},{-0.5f, 0.5f,-0.5f,0xFFFFFF00},
    {-0.5f,-0.5f, 0.5f,0xFFFF00FF},{ 0.5f,-0.5f, 0.5f,0xFF00FFFF},
    { 0.5f, 0.5f, 0.5f,0xFFFFFFFF},{-0.5f, 0.5f, 0.5f,0xFF808080}};
  static const WORD cidx[36] = {0,1,2,0,2,3, 4,6,5,4,7,6, 0,4,5,0,5,1, 3,2,6,3,6,7, 1,5,6,1,6,2, 0,3,7,0,7,4};
  static const struct TexVertex quad[4] = {
    {-1,-1,0, 0,1},{ 1,-1,0, 1,1},{ 1, 1,0, 1,0},{-1, 1,0, 0,0}};
  static const WORD qidx[6] = {0,1,2, 0,2,3};

  IDirect3DVertexBuffer9 *cvb=NULL,*qvb=NULL; IDirect3DIndexBuffer9 *cib=NULL,*qib=NULL;
  CHECK(IDirect3DDevice9_CreateVertexBuffer(dev,sizeof(cube),0,0,D3DPOOL_DEFAULT,&cvb,NULL));
  CHECK(IDirect3DDevice9_CreateIndexBuffer (dev,sizeof(cidx),0,D3DFMT_INDEX16,D3DPOOL_DEFAULT,&cib,NULL));
  CHECK(IDirect3DDevice9_CreateVertexBuffer(dev,sizeof(quad),0,0,D3DPOOL_DEFAULT,&qvb,NULL));
  CHECK(IDirect3DDevice9_CreateIndexBuffer (dev,sizeof(qidx),0,D3DFMT_INDEX16,D3DPOOL_DEFAULT,&qib,NULL));
  #define FILL(buf,src,ty) { void*p=NULL; ty##_Lock(buf,0,sizeof(src),&p,0); memcpy(p,src,sizeof(src)); ty##_Unlock(buf); }
  FILL(cvb,cube,IDirect3DVertexBuffer9); FILL(cib,cidx,IDirect3DIndexBuffer9);
  FILL(qvb,quad,IDirect3DVertexBuffer9); FILL(qib,qidx,IDirect3DIndexBuffer9);

  mat4 proj,view; m_persp(proj,3.14159265f/3.0f,1.0f,0.5f,20.0f); m_translate(view,0,0,3);
  static const float white[4]={1,1,1,1};

  for (int f=0; f<FRAMES; f++) {
    mat4 rx,ry,world,wv,mvp;
    float a=(float)f*0.03f;
    m_rot_y(ry,a); m_rot_x(rx,a*0.5f); m_mul(world,rx,ry); m_mul(wv,world,view); m_mul(mvp,wv,proj);
    m_transpose(mvp);

    IDirect3DDevice9_SetTexture(dev, 0, NULL); /* avoid RT read/write feedback loop */
    CHECK(IDirect3DDevice9_SetRenderTarget(dev, 0, rtSurf));
    CHECK(IDirect3DDevice9_SetDepthStencilSurface(dev, rtDepth));
    CHECK(IDirect3DDevice9_Clear(dev,0,NULL,D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER,D3DCOLOR_XRGB(30,10,10),1.0f,0));
    CHECK(IDirect3DDevice9_BeginScene(dev));
    IDirect3DDevice9_SetVertexDeclaration(dev,cvd);
    IDirect3DDevice9_SetVertexShader(dev,cvs); IDirect3DDevice9_SetPixelShader(dev,cps);
    IDirect3DDevice9_SetPixelShaderConstantF(dev,0,white,1);
    IDirect3DDevice9_SetVertexShaderConstantF(dev,0,mvp,4);
    IDirect3DDevice9_SetStreamSource(dev,0,cvb,0,sizeof(struct ColorVertex));
    IDirect3DDevice9_SetIndices(dev,cib);
    IDirect3DDevice9_SetRenderState(dev,D3DRS_ZENABLE,D3DZB_TRUE);
    IDirect3DDevice9_SetRenderState(dev,D3DRS_CULLMODE,D3DCULL_NONE);
    IDirect3DDevice9_SetRenderState(dev,D3DRS_LIGHTING,FALSE);
    CHECK(IDirect3DDevice9_DrawIndexedPrimitive(dev,D3DPT_TRIANGLELIST,0,0,8,0,12));
    CHECK(IDirect3DDevice9_EndScene(dev));

    CHECK(IDirect3DDevice9_SetRenderTarget(dev, 0, backRT));
    CHECK(IDirect3DDevice9_SetDepthStencilSurface(dev, backDepth));

    CHECK(IDirect3DDevice9_Clear(dev,0,NULL,D3DCLEAR_TARGET|D3DCLEAR_ZBUFFER,D3DCOLOR_XRGB(16,16,40),1.0f,0));
    CHECK(IDirect3DDevice9_BeginScene(dev));
    IDirect3DDevice9_SetVertexDeclaration(dev,tvd);
    IDirect3DDevice9_SetVertexShader(dev,qvs); IDirect3DDevice9_SetPixelShader(dev,qps);
    IDirect3DDevice9_SetVertexShaderConstantF(dev,0,d9_identity,4);
    IDirect3DDevice9_SetTexture(dev,0,(IDirect3DBaseTexture9*)rtTex);
    IDirect3DDevice9_SetSamplerState(dev,0,D3DSAMP_MINFILTER,D3DTEXF_LINEAR);
    IDirect3DDevice9_SetSamplerState(dev,0,D3DSAMP_MAGFILTER,D3DTEXF_LINEAR);
    IDirect3DDevice9_SetSamplerState(dev,0,D3DSAMP_MIPFILTER,D3DTEXF_NONE);
    IDirect3DDevice9_SetRenderState(dev,D3DRS_ZENABLE,D3DZB_FALSE);
    IDirect3DDevice9_SetStreamSource(dev,0,qvb,0,sizeof(struct TexVertex));
    IDirect3DDevice9_SetIndices(dev,qib);
    CHECK(IDirect3DDevice9_DrawIndexedPrimitive(dev,D3DPT_TRIANGLELIST,0,0,4,0,2));
    CHECK(IDirect3DDevice9_EndScene(dev));
    CHECK(IDirect3DDevice9_Present(dev,NULL,NULL,NULL,NULL));
  }
  d9_test_release(dev);
  return 0;
}
