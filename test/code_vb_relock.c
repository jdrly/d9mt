/* code_vb_relock: a static vertex buffer (D3DPOOL_DEFAULT, D3DUSAGE_WRITEONLY without DYNAMIC)
 * locked again with flags 0 after draws used it, as a game streams geometry. Each frame locks the
 * whole buffer and writes three quads (A, B, C) in this frame's colours, draws A and B, then locks
 * B's vertices alone, moves B down and colours it blue, unlocks and draws B and C again.
 *
 * The first draw of B was issued before the second lock, so it must show the old contents: B in
 * green at the top, and the blue B below it. C, outside the second lock's range, keeps its yellow.
 * The program reads the back buffer back each frame and checks one pixel of each quad.
 *
 * Which path the locks take depends on the memory profile: mapped directly below 64 GB of RAM
 * (the second lock of a used buffer waits for the CS thread or the GPU, and after two such locks
 * the buffer goes to the staging path for good), the staging path from the first lock on 64 GB
 * and up, unless the app profile is `swtor` (D9MT_MEMORY_PROFILE=unlimited, run-hash-tests.sh VARIANT=unlimited). The frames are
 * the same on both. Five frames; prints "RESULT vbrelock frames=5", and "FAIL <what>" for each
 * wrong pixel. It sleeps 1.1 s before the fifth Present, so that with D9MT_PROFILE a STATS
 * second ends by then (an earlier one can too, on cold caches). Summed over the run's STATS lines,
 * on the direct path lockCs + lockGpu, lockStatic and demoted are at least 1; on the staging path
 * all 0. */
#include "harness/d9_test_init.h"

struct V { float x, y, z, rhw; DWORD c; };
#define FVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE)

static void quad(struct V *v, float x0, float y0, float x1, float y1, DWORD c) {
  const float xs[4] = { x0, x1, x0, x1 }, ys[4] = { y0, y0, y1, y1 };
  for (int i = 0; i < 4; i++) {
    v[i].x = xs[i]; v[i].y = ys[i]; v[i].z = 0.5f; v[i].rhw = 1.0f; v[i].c = c;
  }
}

static int check(const D3DLOCKED_RECT *lr, int frame, const char *what, int x, int y, DWORD want) {
  const DWORD got = *(const DWORD *)((const unsigned char *)lr->pBits + (size_t)y * lr->Pitch + x * 4) & 0xffffffu;
  if (got == (want & 0xffffffu))
    return 0;
  printf("FAIL frame=%d %s at %d,%d: %06lx, want %06lx\n", frame, what, x, y,
         (unsigned long)got, (unsigned long)(want & 0xffffffu));
  return 1;
}

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init_small("vbrelock", "vbrelock");
  IDirect3DVertexBuffer9 *vb = NULL;
  D9_CHECK(IDirect3DDevice9_CreateVertexBuffer(dev, 12 * sizeof(struct V), D3DUSAGE_WRITEONLY, FVF, D3DPOOL_DEFAULT, &vb, NULL));
  IDirect3DSurface9 *bb = NULL, *sys = NULL;
  D9_CHECK(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb));
  D9_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, 320, 240, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  D9_CHECK(IDirect3DDevice9_SetFVF(dev, FVF));
  D9_CHECK(IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct V)));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE));
  int frames = 0, fails = 0;
  for (; frames < 5; frames++) {
    const DWORD k = (DWORD)(50 * (frames + 1));
    const DWORD red = 0xff000000u | (k << 16), green = 0xff000000u | (k << 8), blue = 0xff000000u | k;
    const DWORD yellow = 0xffffff00u;
    struct V *v = NULL;
    /* From the second frame on, the last frame's draws used the buffer. */
    D9_CHECK(IDirect3DVertexBuffer9_Lock(vb, 0, 0, (void **)&v, 0));
    quad(v + 0, 20.0f, 20.0f, 100.0f, 100.0f, red);
    quad(v + 4, 120.0f, 20.0f, 200.0f, 100.0f, green);
    quad(v + 8, 220.0f, 20.0f, 300.0f, 100.0f, yellow);
    D9_CHECK(IDirect3DVertexBuffer9_Unlock(vb));
    D9_CHECK(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0));
    D9_CHECK(IDirect3DDevice9_BeginScene(dev));
    D9_CHECK(IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLESTRIP, 0, 2));
    D9_CHECK(IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLESTRIP, 4, 2));
    /* B's vertices again, right after a draw used them. */
    D9_CHECK(IDirect3DVertexBuffer9_Lock(vb, 4 * sizeof(struct V), 4 * sizeof(struct V), (void **)&v, 0));
    quad(v, 120.0f, 140.0f, 200.0f, 220.0f, blue);
    D9_CHECK(IDirect3DVertexBuffer9_Unlock(vb));
    D9_CHECK(IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLESTRIP, 4, 2));
    D9_CHECK(IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLESTRIP, 8, 2));
    D9_CHECK(IDirect3DDevice9_EndScene(dev));
    D3DLOCKED_RECT lr;
    D9_CHECK(IDirect3DDevice9_GetRenderTargetData(dev, bb, sys));
    D9_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    fails += check(&lr, frames + 1, "A", 60, 60, red);
    fails += check(&lr, frames + 1, "B before the second lock", 160, 60, green);
    fails += check(&lr, frames + 1, "B after it", 160, 180, blue);
    fails += check(&lr, frames + 1, "C", 260, 60, yellow);
    D9_CHECK(IDirect3DSurface9_UnlockRect(sys));
    if (frames == 4)
      Sleep(1100);   /* a STATS second (D9MT_PROFILE) ends at the next Present */
    D9_CHECK(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL));
  }
  printf("RESULT vbrelock frames=%d fails=%d\n", frames, fails);
  return fails ? 1 : 0;
}
