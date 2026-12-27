/* code_staging_window: streamed vertices and indices with managed uploads in between, past the 90 MiB
 * of staging memory d9mt allows in flight (30 or 60 MiB on smaller memory profiles). Each frame fills
 * a grid of 16x12 cells, one draw a cell, each in a colour of its own (by cell and frame):
 *  - the cell's four vertices are appended to a 4 MiB dynamic vertex buffer with NOOVERWRITE, and
 *    every 4th cell starts it again with a small DISCARD; the same with a 1 MiB index buffer and
 *    every 7th cell, so the two wrap apart. Each DISCARD retires a whole backing: about 220 MiB a frame;
 *  - every 5th cell is textured instead: a managed texture is rewritten in the cell's colour just
 *    before its draw, and every 3rd cell takes its vertices from a managed buffer rewritten the same way.
 * A draw must read what was written when it was issued, whatever is renamed, reused or uploaded after
 * it: the centre of every cell is checked in a readback of the frame. The first frame's cells also
 * cover fresh backings, the later ones' reused backings.
 * Five frames; prints "RESULT stagingwindow frames=5 fails=0", and "FAIL <what>" for a wrong pixel. It
 * sleeps 1.1 s before the fifth Present, so that with D9MT_PROFILE a STATS second and its STAGING
 * line end by then. */
#include "harness/d9_test_init.h"

struct V { float x, y, z, rhw; DWORD c; float u, v; };
#define FVF (D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1)
#define COLS 16
#define ROWS 12
#define CELL 20
#define VB_BYTES (4u << 20)
#define IB_BYTES (1u << 20)

static DWORD color(int frame, int cell) {
  return 0xff000000u | (DWORD)(40 + frame * 40) << 16 | (DWORD)(cell + 32) << 8 | (DWORD)(255 - cell);
}

static void quad(struct V *v, int cell, DWORD c) {
  const float x = (float)(cell % COLS * CELL), y = (float)(cell / COLS * CELL);
  for (int i = 0; i < 4; i++) {
    v[i].x = x + (float)((i & 1) * CELL);
    v[i].y = y + (float)((i >> 1) * CELL);
    v[i].z = 0.5f; v[i].rhw = 1.0f; v[i].c = c;
    v[i].u = (float)(i & 1); v[i].v = (float)(i >> 1);
  }
}

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init_small("stagingwindow", "stagingwindow");

  const DWORD dynamic = D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY;
  IDirect3DVertexBuffer9 *vb = NULL, *managed = NULL;
  IDirect3DIndexBuffer9 *ib = NULL;
  IDirect3DTexture9 *tex = NULL;
  IDirect3DSurface9 *bb = NULL, *sys = NULL;
  D9_CHECK(IDirect3DDevice9_CreateVertexBuffer(dev, VB_BYTES, dynamic, FVF, D3DPOOL_DEFAULT, &vb, NULL));
  D9_CHECK(IDirect3DDevice9_CreateIndexBuffer(dev, IB_BYTES, dynamic, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, NULL));
  D9_CHECK(IDirect3DDevice9_CreateVertexBuffer(dev, 4 * sizeof(struct V), D3DUSAGE_WRITEONLY, FVF, D3DPOOL_MANAGED, &managed, NULL));
  D9_CHECK(IDirect3DDevice9_CreateTexture(dev, 256, 256, 1, 0, D3DFMT_X8R8G8B8, D3DPOOL_MANAGED, &tex, NULL));
  D9_CHECK(IDirect3DDevice9_GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb));
  D9_CHECK(IDirect3DDevice9_CreateOffscreenPlainSurface(dev, COLS * CELL, ROWS * CELL, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, NULL));
  D9_CHECK(IDirect3DDevice9_SetFVF(dev, FVF));
  D9_CHECK(IDirect3DDevice9_SetIndices(dev, ib));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE));
  D9_CHECK(IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG1, D3DTA_TEXTURE));
  D9_CHECK(IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLORARG2, D3DTA_DIFFUSE));

  int frames = 0, fails = 0;
  for (; frames < 5; frames++) {
    D9_CHECK(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff000000u, 1.0f, 0));
    D9_CHECK(IDirect3DDevice9_BeginScene(dev));
    for (int cell = 0; cell < COLS * ROWS; cell++) {
      const DWORD c = color(frames, cell);
      const int textured = cell % 5 == 0, fromManaged = cell % 3 == 0;
      const UINT vAt = (UINT)(cell % 4), iAt = (UINT)(cell % 7);
      struct V *v = NULL;
      WORD *idx = NULL;

      D9_CHECK(IDirect3DVertexBuffer9_Lock(vb, vAt * 4 * sizeof(struct V), 4 * sizeof(struct V), (void **)&v,
                                      vAt ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD));
      quad(v, cell, textured ? 0xffffffffu : c);
      D9_CHECK(IDirect3DVertexBuffer9_Unlock(vb));
      if (fromManaged) {
        D9_CHECK(IDirect3DVertexBuffer9_Lock(managed, 0, 0, (void **)&v, 0));
        quad(v, cell, textured ? 0xffffffffu : c);
        D9_CHECK(IDirect3DVertexBuffer9_Unlock(managed));
      }
      D9_CHECK(IDirect3DIndexBuffer9_Lock(ib, iAt * 6 * sizeof(WORD), 6 * sizeof(WORD), (void **)&idx,
                                     iAt ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD));
      static const WORD kQuad[6] = { 0, 1, 2, 2, 1, 3 };
      memcpy(idx, kQuad, sizeof(kQuad));
      D9_CHECK(IDirect3DIndexBuffer9_Unlock(ib));
      if (textured) {
        D3DLOCKED_RECT lr;
        D9_CHECK(IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0));
        for (int y = 0; y < 256; y++)
          for (int x = 0; x < 256; x++)
            ((DWORD *)((char *)lr.pBits + y * lr.Pitch))[x] = c;
        D9_CHECK(IDirect3DTexture9_UnlockRect(tex, 0));
      }

      D9_CHECK(IDirect3DDevice9_SetTexture(dev, 0, textured ? (IDirect3DBaseTexture9 *)tex : NULL));
      D9_CHECK(IDirect3DDevice9_SetTextureStageState(dev, 0, D3DTSS_COLOROP, textured ? D3DTOP_SELECTARG1 : D3DTOP_SELECTARG2));
      D9_CHECK(IDirect3DDevice9_SetStreamSource(dev, 0, fromManaged ? managed : vb, 0, sizeof(struct V)));
      D9_CHECK(IDirect3DDevice9_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, fromManaged ? 0 : (INT)(vAt * 4), 0, 4, iAt * 6, 2));
    }
    D9_CHECK(IDirect3DDevice9_EndScene(dev));

    D3DLOCKED_RECT lr;
    D9_CHECK(IDirect3DDevice9_GetRenderTargetData(dev, bb, sys));
    D9_CHECK(IDirect3DSurface9_LockRect(sys, &lr, NULL, D3DLOCK_READONLY));
    for (int cell = 0; cell < COLS * ROWS; cell++) {
      const int x = cell % COLS * CELL + CELL / 2, y = cell / COLS * CELL + CELL / 2;
      const DWORD got = *(const DWORD *)((const char *)lr.pBits + y * lr.Pitch + x * 4) & 0xffffffu;
      const DWORD want = color(frames, cell) & 0xffffffu;
      if (got != want) {
        fails++;
        printf("FAIL frame=%d cell=%d: %06lx, want %06lx\n", frames + 1, cell, (unsigned long)got, (unsigned long)want);
      }
    }
    D9_CHECK(IDirect3DSurface9_UnlockRect(sys));
    if (frames == 4)
      Sleep(1100);   /* a STATS second (D9MT_PROFILE) ends at the next Present */
    D9_CHECK(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL));
  }
  printf("RESULT stagingwindow frames=%d fails=%d\n", frames, fails);
  return fails ? 1 : 0;
}
