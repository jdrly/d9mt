#include "harness/d9_test_matrix.h"

#define LOG(...)  do { printf("[ff] " __VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

enum { W = 640, H = 480, TEX = 256 };

#define FVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)
struct V { float x, y, z, rhw; DWORD color; float u, v; };

static void ident(D3DMATRIX *m){ memset(m,0,sizeof(*m)); m->m[0][0]=m->m[1][1]=m->m[2][2]=m->m[3][3]=1.f; }

static int run_lit(IDirect3DDevice9 *dev, IDirect3DTexture9 *tex) {
#define LFVF (D3DFVF_XYZ|D3DFVF_NORMAL|D3DFVF_DIFFUSE|D3DFVF_TEX1)
  struct LV { float x,y,z, nx,ny,nz; DWORD color; float u,v; };
  float e=0.8f, z=0.5f;
  struct LV q[4]={
    {-e, e, z, 0,0,-1, 0xFFFFFFFF, 0,0},
    { e, e, z, 0,0,-1, 0xFFFFFFFF, 1,0},
    {-e,-e, z, 0,0,-1, 0xFFFFFFFF, 0,1},
    { e,-e, z, 0,0,-1, 0xFFFFFFFF, 1,1},
  };
  D3DMATRIX I; ident(&I);
  IDirect3DDevice9_SetTransform(dev,D3DTS_WORLD,&I);
  IDirect3DDevice9_SetTransform(dev,D3DTS_VIEW,&I);
  IDirect3DDevice9_SetTransform(dev,D3DTS_PROJECTION,&I);

  D3DMATERIAL9 mat; memset(&mat,0,sizeof mat);
  mat.Diffuse.r=mat.Diffuse.g=mat.Diffuse.b=mat.Diffuse.a=1.f;
  mat.Ambient.r=mat.Ambient.g=mat.Ambient.b=mat.Ambient.a=1.f;
  IDirect3DDevice9_SetMaterial(dev,&mat);

  D3DLIGHT9 light; memset(&light,0,sizeof light);
  light.Type=D3DLIGHT_DIRECTIONAL;
  light.Diffuse.r=light.Diffuse.g=light.Diffuse.b=1.f;
  light.Direction.x=0; light.Direction.y=0; light.Direction.z=1.f;
  IDirect3DDevice9_SetLight(dev,0,&light);
  IDirect3DDevice9_LightEnable(dev,0,TRUE);

  IDirect3DDevice9_SetFVF(dev,LFVF);
  IDirect3DDevice9_SetTexture(dev,0,(IDirect3DBaseTexture9*)tex);
  IDirect3DDevice9_SetRenderState(dev,D3DRS_LIGHTING,TRUE);
  IDirect3DDevice9_SetRenderState(dev,D3DRS_AMBIENT,0x00303030);
  IDirect3DDevice9_SetRenderState(dev,D3DRS_ZENABLE,D3DZB_FALSE);
  IDirect3DDevice9_SetRenderState(dev,D3DRS_CULLMODE,D3DCULL_NONE);

  int pass=0; DWORD bg=0x101028;
  for(int f=0; f<1; f++){
    IDirect3DDevice9_Clear(dev,0,NULL,D3DCLEAR_TARGET,D3DCOLOR_XRGB(16,16,40),1.f,0);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_DrawPrimitiveUP(dev,D3DPT_TRIANGLESTRIP,2,q,sizeof(struct LV));
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev,NULL,NULL,NULL,NULL);
    DWORD c =read_px(dev,W/2,H/2);
    DWORD tl=read_px(dev,W/2-180,H/2-160);
    DWORD br=read_px(dev,W/2+180,H/2+160);
    DWORD out=read_px(dev,6,6);
    int textured=(c!=bg&&c!=0xdeadbeef), varied=(tl!=br&&tl!=bg&&br!=bg), bgok=(out==bg);
    LOG("B f%d center=%06lx tl=%06lx br=%06lx out=%06lx textured=%d varied=%d bgok=%d",
        f,(unsigned long)c,(unsigned long)tl,(unsigned long)br,(unsigned long)out,textured,varied,bgok);
    if(textured&&varied&&bgok) pass++;
    Sleep(60);
  }
  IDirect3DDevice9_SetRenderState(dev,D3DRS_LIGHTING,FALSE);
  int ok = pass==1;
  LOG("RESULT-B: %s (%d/1) lit non-POSITIONT quad", ok?"PASS":"FAIL", pass);
  return ok;
}

static int run_multistage(IDirect3DDevice9 *dev, IDirect3DTexture9 *tex) {
#define MFVF (D3DFVF_XYZRHW|D3DFVF_DIFFUSE|D3DFVF_TEX2)
  struct MV { float x,y,z,rhw; DWORD color; float u0,v0, u1,v1; };
  IDirect3DTexture9 *tex2=NULL;
  if(FAILED(IDirect3DDevice9_CreateTexture(dev,TEX,TEX,1,0,D3DFMT_A8R8G8B8,D3DPOOL_MANAGED,&tex2,NULL)))
    { LOG("RESULT-C: FAIL (CreateTexture)"); return 0; }
  { D3DLOCKED_RECT lr; IDirect3DTexture9_LockRect(tex2,0,&lr,NULL,0);
    for(int ty=0;ty<TEX;ty++){ DWORD*row=(DWORD*)((BYTE*)lr.pBits+ty*lr.Pitch);
      for(int tx=0;tx<TEX;tx++){ BYTE g=(BYTE)tx; row[tx]=0xFF000000u|((DWORD)g<<8)|0x40; } }
    IDirect3DTexture9_UnlockRect(tex2,0); }

  float x0=80.f,y0=60.f,x1=560.f,y1=420.f;
  struct MV q[4]={
    {x0,y0,0,1, 0xFFFFFFFF, 0,0, 0,0},
    {x1,y0,0,1, 0xFFFFFFFF, 1,0, 1,0},
    {x0,y1,0,1, 0xFFFFFFFF, 0,1, 0,1},
    {x1,y1,0,1, 0xFFFFFFFF, 1,1, 1,1},
  };
  IDirect3DDevice9_SetFVF(dev,MFVF);
  IDirect3DDevice9_SetTexture(dev,0,(IDirect3DBaseTexture9*)tex);
  IDirect3DDevice9_SetTexture(dev,1,(IDirect3DBaseTexture9*)tex2);
  IDirect3DDevice9_SetTextureStageState(dev,0,D3DTSS_COLOROP,D3DTOP_MODULATE);
  IDirect3DDevice9_SetTextureStageState(dev,0,D3DTSS_COLORARG1,D3DTA_TEXTURE);
  IDirect3DDevice9_SetTextureStageState(dev,0,D3DTSS_COLORARG2,D3DTA_DIFFUSE);
  IDirect3DDevice9_SetTextureStageState(dev,0,D3DTSS_TEXCOORDINDEX,0);
  IDirect3DDevice9_SetTextureStageState(dev,1,D3DTSS_COLOROP,D3DTOP_MODULATE);
  IDirect3DDevice9_SetTextureStageState(dev,1,D3DTSS_COLORARG1,D3DTA_TEXTURE);
  IDirect3DDevice9_SetTextureStageState(dev,1,D3DTSS_COLORARG2,D3DTA_CURRENT);
  IDirect3DDevice9_SetTextureStageState(dev,1,D3DTSS_TEXCOORDINDEX,1);
  IDirect3DDevice9_SetTextureStageState(dev,2,D3DTSS_COLOROP,D3DTOP_DISABLE);
  IDirect3DDevice9_SetSamplerState(dev,1,D3DSAMP_MINFILTER,D3DTEXF_LINEAR);
  IDirect3DDevice9_SetSamplerState(dev,1,D3DSAMP_MAGFILTER,D3DTEXF_LINEAR);
  IDirect3DDevice9_SetRenderState(dev,D3DRS_LIGHTING,FALSE);

  int pass=0; DWORD bg=0x101028;
  for(int f=0; f<1; f++){
    IDirect3DDevice9_Clear(dev,0,NULL,D3DCLEAR_TARGET,D3DCOLOR_XRGB(16,16,40),1.f,0);
    IDirect3DDevice9_BeginScene(dev);
    IDirect3DDevice9_DrawPrimitiveUP(dev,D3DPT_TRIANGLESTRIP,2,q,sizeof(struct MV));
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev,NULL,NULL,NULL,NULL);
    DWORD tl=read_px(dev,x0+20,y0+20);
    DWORD br=read_px(dev,x1-20,y1-20);
    DWORD c =read_px(dev,W/2,H/2);
    DWORD out=read_px(dev,6,6);
    int textured=(c!=bg&&c!=0xdeadbeef), varied=(tl!=br&&tl!=bg&&br!=bg), bgok=(out==bg);
    int grnGrad = ((br&0xff00) > (tl&0xff00));
    LOG("C f%d center=%06lx tl=%06lx br=%06lx out=%06lx textured=%d varied=%d bgok=%d grnGrad=%d",
        f,(unsigned long)c,(unsigned long)tl,(unsigned long)br,(unsigned long)out,textured,varied,bgok,grnGrad);
    if(textured&&varied&&bgok&&grnGrad) pass++;
    Sleep(60);
  }
  IDirect3DDevice9_SetTexture(dev,1,NULL);
  IDirect3DDevice9_SetTextureStageState(dev,1,D3DTSS_COLOROP,D3DTOP_DISABLE);
  IDirect3DTexture9_Release(tex2);
  int ok = pass==1;
  LOG("RESULT-C: %s (%d/1) multi-stage texturing", ok?"PASS":"FAIL", pass);
  return ok;
}

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_ff", "d9mt ff", W, H,
                                       D3DPRESENT_INTERVAL_IMMEDIATE, D3DFMT_UNKNOWN);

  IDirect3DTexture9 *tex=NULL;
  CHECK(IDirect3DDevice9_CreateTexture(dev,TEX,TEX,1,0,D3DFMT_A8R8G8B8,D3DPOOL_MANAGED,&tex,NULL));
  { D3DLOCKED_RECT lr; IDirect3DTexture9_LockRect(tex,0,&lr,NULL,0);
    for(int ty=0;ty<TEX;ty++){ DWORD*row=(DWORD*)((BYTE*)lr.pBits+ty*lr.Pitch);
      for(int tx=0;tx<TEX;tx++){ BYTE b=(((tx>>5)^(ty>>5))&1)?240:40;
        row[tx]=0xFF000000u|((DWORD)tx<<16)|((DWORD)ty<<8)|b; } }
    IDirect3DTexture9_UnlockRect(tex,0); }

  float x0=80.f,y0=60.f,x1=560.f,y1=420.f;
  struct V q[4]={
    {x0,y0,0,1, 0xFFFFFFFF, 0,0},
    {x1,y0,0,1, 0xFFFFFFFF, 1,0},
    {x0,y1,0,1, 0xFFFFFFFF, 0,1},
    {x1,y1,0,1, 0xFFFFFFFF, 1,1},
  };

  CHECK(IDirect3DDevice9_SetFVF(dev, FVF));
  CHECK(IDirect3DDevice9_SetTexture(dev,0,(IDirect3DBaseTexture9*)tex));
  IDirect3DDevice9_SetSamplerState(dev,0,D3DSAMP_MINFILTER,D3DTEXF_LINEAR);
  IDirect3DDevice9_SetSamplerState(dev,0,D3DSAMP_MAGFILTER,D3DTEXF_LINEAR);
  IDirect3DDevice9_SetRenderState(dev,D3DRS_ZENABLE,D3DZB_FALSE);
  IDirect3DDevice9_SetRenderState(dev,D3DRS_CULLMODE,D3DCULL_NONE);
  IDirect3DDevice9_SetRenderState(dev,D3DRS_LIGHTING,FALSE);

  int pass=0;
  for(int f=0; f<2; f++){
    CHECK(IDirect3DDevice9_Clear(dev,0,NULL,D3DCLEAR_TARGET,D3DCOLOR_XRGB(16,16,40),1.f,0));
    CHECK(IDirect3DDevice9_BeginScene(dev));
    CHECK(IDirect3DDevice9_DrawPrimitiveUP(dev,D3DPT_TRIANGLESTRIP,2,q,sizeof(struct V)));
    CHECK(IDirect3DDevice9_EndScene(dev));
    CHECK(IDirect3DDevice9_Present(dev,NULL,NULL,NULL,NULL));

    DWORD bg=0x101028;
    DWORD c =read_px(dev,W/2,H/2);
    DWORD tl=read_px(dev,x0+20,y0+20);
    DWORD br=read_px(dev,x1-20,y1-20);
    DWORD out=read_px(dev,10,10);
    int textured = (c!=bg && c!=0xdeadbeef);
    int varied   = (tl!=br && tl!=bg && br!=bg);
    int bgok     = (out==bg);
    LOG("A f%d center=%06lx tl=%06lx br=%06lx out=%06lx  textured=%d varied=%d bgok=%d",
        f,(unsigned long)c,(unsigned long)tl,(unsigned long)br,(unsigned long)out,textured,varied,bgok);
    if(textured&&varied&&bgok) pass++;
    Sleep(60);
  }
  int passA = pass==2;
  LOG("RESULT-A: %s (%d/2) POSITIONT textured quad", passA?"PASS":"FAIL", pass);

  int passB = run_lit(dev, tex);
  int passC = run_multistage(dev, tex);

  int overall = passA && passB && passC;
  LOG("RESULT: %s  (A=%d B=%d C=%d)", overall?"PASS":"FAIL", passA, passB, passC);
  /* the harness exits in the fifth Present, so A to C take four and the verdict is out by now */
  IDirect3DDevice9_Clear(dev,0,NULL,D3DCLEAR_TARGET,D3DCOLOR_XRGB(16,16,40),1.f,0);
  IDirect3DDevice9_Present(dev,NULL,NULL,NULL,NULL);

  IDirect3DTexture9_Release(tex);
  d9_test_release(dev);
  return 0;
}
