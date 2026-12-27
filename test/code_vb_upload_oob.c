/* code_vb_upload_oob: SWTOR's vertex-range hint on a vertex buffer d9mt uploads per draw (#56).
 * The buffer is D3DPOOL_SYSTEMMEM + D3DUSAGE_DYNAMIC (768 vertices of 24 bytes), so every draw
 * copies its hinted vertex range from the buffer's CPU copy (UploadPerDrawData).
 * DrawIndexedPrimitive names MinVertexIndex 600, NumVertices 256: a hint past the buffer's end, as
 * SWTOR's are. Its indices, 600..700, stay inside. The clamp for a partly out-of-range copy used
 * to measure from the stream offset instead of the first vertex, so the copy read 600 × 24 bytes
 * past the CPU copy: a page fault where nothing follows. Fixed, it copies up to the buffer's end.
 * Five frames of green triangles; prints "RESULT vbupload frames=5", or "RESULT FAIL <call>" and
 * exits non-zero when a D3D9 call fails. */
#include "harness/d9_test_init.h"

/* 24 bytes, as SWTOR's streams; FVF order: position, point size, then diffuse */
struct V { float x, y, z, rhw; float psize; DWORD c; };
#define FVF (D3DFVF_XYZRHW | D3DFVF_PSIZE | D3DFVF_DIFFUSE)
#define NV 768

int main(void) {
  IDirect3DDevice9 *dev = d9_test_init_small("vbup", "vbup");
  IDirect3DVertexBuffer9 *vb = NULL;
  IDirect3DIndexBuffer9 *ib = NULL;
  D9_CHECK(IDirect3DDevice9_CreateVertexBuffer(dev, NV * sizeof(struct V), D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, FVF, D3DPOOL_SYSTEMMEM, &vb, NULL));
  D9_CHECK(IDirect3DDevice9_CreateIndexBuffer(dev, 300 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &ib, NULL));
  {
    struct V *v = NULL;
    D9_CHECK(IDirect3DVertexBuffer9_Lock(vb, 0, 0, (void **)&v, 0));
    for (int i = 0; i < NV; i++) {   /* the indices use vertices 600..700: a fan of triangles across the window */
      float a = (float)(i % 100) * 3.2f;
      v[i].x = 20.0f + a; v[i].y = (i % 2) ? 40.0f : 200.0f; v[i].z = 0.5f; v[i].rhw = 1.0f;
      v[i].psize = 1.0f; v[i].c = 0xff00c000u;
    }
    D9_CHECK(IDirect3DVertexBuffer9_Unlock(vb));
    WORD *x = NULL;
    D9_CHECK(IDirect3DIndexBuffer9_Lock(ib, 0, 0, (void **)&x, 0));
    for (int t = 0; t < 100; t++) { x[3 * t] = (WORD)(600 + t); x[3 * t + 1] = (WORD)(601 + t); x[3 * t + 2] = (WORD)(600 + (t + 2) % 100); }
    D9_CHECK(IDirect3DIndexBuffer9_Unlock(ib));
  }
  D9_CHECK(IDirect3DDevice9_SetFVF(dev, FVF));
  D9_CHECK(IDirect3DDevice9_SetStreamSource(dev, 0, vb, 0, sizeof(struct V)));
  D9_CHECK(IDirect3DDevice9_SetIndices(dev, ib));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_LIGHTING, FALSE));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_ZENABLE, FALSE));
  D9_CHECK(IDirect3DDevice9_SetRenderState(dev, D3DRS_CULLMODE, D3DCULL_NONE));
  int frames = 0;
  for (; frames < 5; frames++) {
    D9_CHECK(IDirect3DDevice9_BeginScene(dev));
    D9_CHECK(IDirect3DDevice9_Clear(dev, 0, NULL, D3DCLEAR_TARGET, 0xff202040, 1.0f, 0));
    /* hint: vertices 600..855 of a 768-vertex buffer; indices: 600..700 */
    D9_CHECK(IDirect3DDevice9_DrawIndexedPrimitive(dev, D3DPT_TRIANGLELIST, 0, 600, 256, 0, 100));
    D9_CHECK(IDirect3DDevice9_EndScene(dev));
    D9_CHECK(IDirect3DDevice9_Present(dev, NULL, NULL, NULL, NULL));
  }
  printf("RESULT vbupload frames=%d\n", frames);
  fflush(stdout);
  IDirect3DIndexBuffer9_Release(ib);
  IDirect3DVertexBuffer9_Release(vb);
  d9_test_release(dev);
  return 0;
}
