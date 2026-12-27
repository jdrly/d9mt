/* code_ff_dot3: D3DTOP_DOTPRODUCT3 as an alpha op keeps the earlier stages' colour on a depth-only
 * target (the 0.1.8 recompile bundle, "the fixed-function batch": DXVK 8d252af1). Without a colour
 * render target d9mt replaces every stage's colour op with SELECTARG1 TFACTOR (nothing reads it),
 * but a DOTPRODUCT3 alpha op consumes the colour of the stage before it.
 *
 * Pass 1, depth only (render target 0 of format NULL, D24S8 cleared to 1), alpha test GREATER 0x80,
 * Z write on, pre-transformed quads at z 0.5, white diffuse, TFACTOR black:
 *   stage 0: colour SELECTARG1 DIFFUSE (white), alpha SELECTARG1 DIFFUSE;
 *   stage 1: colour SELECTARG1 CURRENT, alpha DOTPRODUCT3 (CURRENT, DIFFUSE):
 *            white . white saturates to 1, so the alpha test passes and depth is written. If
 *            stage 0's colour became TFACTOR (black), black . white is 0: no depth.
 *   left: that quad; right: the control, the same quad with ALPHAFUNC NEVER (never any depth).
 * Pass 2, the backbuffer with the same depth buffer, ZFUNC EQUAL, Z write off, no alpha test:
 * the same two quads in green. The oracle, read back on frame 1, each quad's centre: left green
 * (pass 1 wrote depth), right the clear colour (proves pass 2 needs pass 1's depth).
 * Prints "code_ff_dot3 dot3: <got> ok|FAIL", the same for "control", and "code_ff_dot3: PASS|FAIL". */
#include "harness/d9_test_init.h"

struct V { float x, y, z, rhw; DWORD c; };
#define FVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE)
#define W 640
#define H 480
#define GREEN 0xff00ff00u
#define CLEAR 0xff101018u

static void quad(IDirect3DDevice9 *dev, float x0, DWORD c) {
  struct V v[4] = {
    { x0, 160, 0.5f, 1.0f, c }, { x0 + 160, 160, 0.5f, 1.0f, c },
    { x0, 320, 0.5f, 1.0f, c }, { x0 + 160, 320, 0.5f, 1.0f, c },
  };
  IDirect3DDevice9_DrawPrimitiveUP(dev, D3DPT_TRIANGLESTRIP, 2, v, sizeof(v[0]));
}

static void stage(IDirect3DDevice9 *dev, DWORD s, DWORD cop, DWORD carg, DWORD aop, DWORD aarg1, DWORD aarg2) {
  IDirect3DDevice9_SetTextureStageState(dev, s, D3DTSS_COLOROP, cop);
  IDirect3DDevice9_SetTextureStageState(dev, s, D3DTSS_COLORARG1, carg);
  IDirect3DDevice9_SetTextureStageState(dev, s, D3DTSS_ALPHAOP, aop);
  IDirect3DDevice9_SetTextureStageState(dev, s, D3DTSS_ALPHAARG1, aarg1);
  IDirect3DDevice9_SetTextureStageState(dev, s, D3DTSS_ALPHAARG2, aarg2);
}

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init("d9mt_ff_dot3", "d9mt DOTPRODUCT3 alpha op, depth only",
                                       W, H, D3DPRESENT_INTERVAL_ONE, D3DFMT_D24S8);
  IDirect3DSurface9 *bb, *nullRt, *sys;
  if (FAILED(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))
   || FAILED(IDirect3DDevice9_CreateRenderTarget(dev, W, H, (D3DFORMAT)MAKEFOURCC('N', 'U', 'L', 'L'),
                                                 D3DMULTISAMPLE_NONE, 0, FALSE, &nullRt, NULL))
   || FAILED(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, W, H, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL))) {
    printf("code_ff_dot3: FAIL (setup: NULL render target)\n");
    return 1;
  }
  IDirect3DDevice9_SetFVF(dev, FVF);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE);
  IDirect3DDevice9_SetRenderState(dev, D3DRS_TEXTUREFACTOR, 0xff000000u);

  for (int frames = 0; d9_test_pump(); frames++) {
    IDirect3DDevice9_BeginScene(dev);
    /* pass 1: depth only */
    IDirect3DDevice9_SetRenderTarget(dev, 0, nullRt);
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, D3DZB_TRUE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_LESS);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, TRUE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, TRUE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHAREF, 0x80u);
    stage(dev, 0, D3DTOP_SELECTARG1, D3DTA_DIFFUSE, D3DTOP_SELECTARG1, D3DTA_DIFFUSE, D3DTA_CURRENT);
    stage(dev, 1, D3DTOP_SELECTARG1, D3DTA_CURRENT, D3DTOP_DOTPRODUCT3, D3DTA_CURRENT, D3DTA_DIFFUSE);
    stage(dev, 2, D3DTOP_DISABLE, D3DTA_CURRENT, D3DTOP_DISABLE, D3DTA_CURRENT, D3DTA_CURRENT);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHAFUNC, D3DCMP_GREATER);
    quad(dev, 80, 0xffffffffu);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHAFUNC, D3DCMP_NEVER);
    quad(dev, 400, 0xffffffffu);
    /* pass 2: colour where pass 1 wrote depth */
    IDirect3DDevice9_SetRenderTarget(dev, 0, bb);
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, CLEAR, 1.0f, 0);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ALPHATESTENABLE, FALSE);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZFUNC, D3DCMP_EQUAL);
    IDirect3DDevice9_SetRenderState(dev, D3DRS_ZWRITEENABLE, FALSE);
    stage(dev, 0, D3DTOP_SELECTARG1, D3DTA_DIFFUSE, D3DTOP_SELECTARG1, D3DTA_DIFFUSE, D3DTA_CURRENT);
    stage(dev, 1, D3DTOP_DISABLE, D3DTA_CURRENT, D3DTOP_DISABLE, D3DTA_CURRENT, D3DTA_CURRENT);
    quad(dev, 80, GREEN);
    quad(dev, 400, GREEN);
    IDirect3DDevice9_EndScene(dev);
    if (frames == 0) {
      D3DLOCKED_RECT lr;
      if (FAILED(IDirect3DDevice9_GetRenderTargetData(dev, bb, sys))
       || FAILED(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY))) {
        printf("code_ff_dot3: FAIL (readback)\n");
      } else {
        const DWORD l = ((const DWORD *)((const char *)lr.pBits + 240 * lr.Pitch))[160] | 0xff000000u;
        const DWORD r = ((const DWORD *)((const char *)lr.pBits + 240 * lr.Pitch))[480] | 0xff000000u;
        IDirect3DSurface9_UnlockRect(sys);
        printf("code_ff_dot3 dot3: %08lx %s\n", (unsigned long)l, l == GREEN ? "ok" : "FAIL");
        printf("code_ff_dot3 control: %08lx %s\n", (unsigned long)r, r == CLEAR ? "ok" : "FAIL");
        printf("code_ff_dot3: %s\n", l == GREEN && r == CLEAR ? "PASS" : "FAIL");
      }
      fflush(stdout);
    }
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);
  }
  d9_test_release(dev);
  return 0;
}
