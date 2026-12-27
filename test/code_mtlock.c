// A game streaming textures from a second thread on a device created without
// D3DCREATE_MULTITHREADED (SWTOR: behavior 0x40, HWVP only). The worker thread locks and
// fills D3DPOOL_MANAGED textures, which on Windows only touches system memory, while the
// render thread draws with them and presents. d9mt must not emit command-stream work from
// such a lock: the device lock is a no-op without D3DCREATE_MULTITHREADED, so two threads
// would append to the same CS chunk at once. 0.0.6-dev.2 did exactly that under
// D9MT_PROFILE (the RESTORE attribution tagged every LockRect into the CS stream) and SWTOR
// hung at startup with Debug Logging on.
//
// Run it with the Debug Logging environment (scripts/run-hang-test.sh): D9MT_PROFILE=1,
// D9MT_MEMSTATS=1, DXVK_LOG_LEVEL=info and a D9MT_DEBUG_FILE flags file. It presents FRAMES
// frames (default 600; argv[1] overrides), then releases the device, prints
// "code_mtlock OK frames=<n> locks=<n>" and exits 0. A hang is caught by the harness's
// timeout.
#include "harness/d9_test_scene.h"
#include <stdlib.h>

enum { NTEX = 16, TEX = 128, QUADS = 64 };

static IDirect3DTexture9 *g_tex[NTEX];
static volatile LONG g_stop;
static volatile LONG g_locks;

// The streaming thread: lock, fill and unlock managed textures as fast as it can.
static DWORD WINAPI stream_thread(void *arg) {
  (void)arg;
  DWORD n = 0;
  while (!g_stop) {
    IDirect3DTexture9 *tex = g_tex[n % NTEX];
    D3DLOCKED_RECT lr;
    if (SUCCEEDED(IDirect3DTexture9_LockRect(tex, 0, &lr, NULL, 0))) {
      const DWORD c = 0xFF000000u | ((n * 0x3B1Du) & 0x00FFFFFFu);
      for (int y = 0; y < TEX; y++) {
        DWORD *row = (DWORD *)((BYTE *)lr.pBits + y * lr.Pitch);
        for (int x = 0; x < TEX; x++)
          row[x] = c;
      }
      IDirect3DTexture9_UnlockRect(tex, 0);
      InterlockedIncrement(&g_locks);
    }
    n++;
    if ((n & 63u) == 0u)
      Sleep(0);
  }
  return 0;
}

int main(int argc, char **argv) {
  const int frameCount = argc > 1 ? atoi(argv[1]) : 600;

  IDirect3DDevice9 *dev = d9_test_init("d9mt_mtlock", "d9mt streaming thread",
                                       640, 480, D3DPRESENT_INTERVAL_IMMEDIATE, D3DFMT_D24S8);

  const struct D9Scene scene = d9_tex_scene(dev, texquad_ps_bytecode);

  // QUADS small quads in a grid, 6 vertices each.
  struct TexVertex verts[QUADS * 6];
  for (int q = 0; q < QUADS; q++) {
    const float x0 = -1.0f + 2.0f * (float)(q % 8) / 8.0f, y0 = -1.0f + 2.0f * (float)(q / 8) / 8.0f;
    const float x1 = x0 + 0.24f, y1 = y0 + 0.24f;
    const struct TexVertex v[6] = {
        {x0, y1, 0.5f, 0.0f, 0.0f}, {x1, y1, 0.5f, 1.0f, 0.0f}, {x1, y0, 0.5f, 1.0f, 1.0f},
        {x0, y1, 0.5f, 0.0f, 0.0f}, {x1, y0, 0.5f, 1.0f, 1.0f}, {x0, y0, 0.5f, 0.0f, 1.0f},
    };
    memcpy(&verts[q * 6], v, sizeof(v));
  }
  IDirect3DVertexBuffer9 *vb = d9_vertex_buffer(dev, verts, sizeof(verts), D3DUSAGE_WRITEONLY);

  for (int i = 0; i < NTEX; i++) {
    if (FAILED(IDirect3DDevice9_CreateTexture(dev, TEX, TEX, 1, 0, D3DFMT_A8R8G8B8,
                                              D3DPOOL_MANAGED, &g_tex[i], NULL)))
      return 1;
  }

  d9_bind_tex_scene(dev, &scene);
  IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct TexVertex));
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
  IDirect3DDevice9_SetSamplerState(dev, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT);

  HANDLE worker = CreateThread(NULL, 0, stream_thread, NULL, 0, NULL);
  if (!worker)
    return 1;

  int frames = 0;
  const DWORD t0 = GetTickCount();
  while (frames < frameCount && d9_test_pump()) {
    IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL,
                           D3DCOLOR_XRGB(24, 24, 40), 1.0f, 0);
    IDirect3DDevice9_BeginScene(dev);
    for (int q = 0; q < QUADS; q++) {
      IDirect3DDevice9_SetTexture(dev, 0, (IDirect3DBaseTexture9 *)g_tex[(q + frames) % NTEX]);
      IDirect3DDevice9_DrawPrimitive(dev, D3DPT_TRIANGLELIST, q * 6, 2);
    }
    IDirect3DDevice9_EndScene(dev);
    IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL);

    if (++frames % 100 == 0) {
      printf("code_mtlock: %d frames, %ld locks, %lu ms\n", frames, (long)g_locks,
             (unsigned long)(GetTickCount() - t0));
      fflush(stdout);
    }
  }

  InterlockedExchange(&g_stop, 1);
  WaitForSingleObject(worker, INFINITE);
  CloseHandle(worker);
  for (int i = 0; i < NTEX; i++)
    IDirect3DTexture9_Release(g_tex[i]);
  IDirect3DVertexBuffer9_Release(vb);
  IDirect3DVertexDeclaration9_Release(scene.decl);
  IDirect3DVertexShader9_Release(scene.vs);
  IDirect3DPixelShader9_Release(scene.ps);

  d9_test_release(dev);
  printf("code_mtlock OK frames=%d locks=%ld\n", frames, (long)g_locks);
  fflush(stdout);
  return frames >= frameCount ? 0 : 2;
}
