#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <vector>

#include "../winemetal.h"
#include "../winemetal_thunks.h"
#include "../../airlib/d9mtair.h"
#include "sm3_ir.h"

typedef int (*unix_fn)(void*);

static obj_handle_t loadLibrary(unix_fn* funcs, obj_handle_t device, const char* path) {
  std::vector<uint8_t> bytes = readFile(path);
  if (bytes.empty()) { fprintf(stderr, "FAIL: cannot read %s\n", path); exit(1); }

  struct unixcall_generic_obj_uint64_obj_ret dd = {};
  dd.handle = obj_handle_t(uintptr_t(bytes.data()));
  dd.arg = bytes.size();
  funcs[118](&dd);
  if (!dd.ret) { fprintf(stderr, "FAIL: DispatchData(%s)\n", path); exit(1); }

  struct unixcall_mtldevice_newlibrary lib = {};
  lib.device = device;
  lib.data = dd.ret;
  funcs[25](&lib);
  if (!lib.ret_library) { fprintf(stderr, "FAIL: newLibrary(%s)\n", path); exit(1); }
  return lib.ret_library;
}

int main(int argc, char** argv) {
  const char* bridgeSo = argc > 1 ? argv[1] : "build/bridge/winemetal.so";
  const char* airSo    = argc > 2 ? argv[2] : "build/airlib/d9mtair.so";
  const char* vsLib    = argc > 3 ? argv[3] : "build/air-compiler/vs.metallib";
  const char* psLib    = argc > 4 ? argv[4] : "build/air-compiler/ps.metallib";
  const char* sm3Bin   = argc > 5 ? argv[5] : "air/tests/bin/vs_mvp.bin";

  void* bridge = dlopen(bridgeSo, RTLD_NOW);
  if (!bridge) { fprintf(stderr, "FAIL: dlopen bridge: %s\n", dlerror()); return 1; }
  unix_fn* funcs = reinterpret_cast<unix_fn*>(dlsym(bridge, "__wine_unix_call_funcs"));
  if (!funcs) { fprintf(stderr, "FAIL: no call table\n"); return 1; }

  struct unixcall_generic_obj_ret devs = {};
  funcs[4](&devs);
  struct unixcall_generic_obj_uint64_obj_ret dev0 = {};
  dev0.handle = devs.ret;
  dev0.arg = 0;
  funcs[2](&dev0);
  if (!dev0.ret) { fprintf(stderr, "FAIL: no Metal device\n"); return 1; }
  printf("device handle: ok\n");

  {
    struct unixcall_generic_obj_obj_ret mk = {};
    mk.handle = dev0.ret; funcs[157](&mk);
    obj_handle_t queue4 = mk.ret;
    if (!queue4) { fprintf(stderr, "FAIL: newMTL4CommandQueue\n"); return 1; }

    mk = {}; mk.handle = dev0.ret; funcs[158](&mk);
    obj_handle_t allocator = mk.ret;
    if (!allocator) { fprintf(stderr, "FAIL: newCommandAllocator\n"); return 1; }

    mk = {}; mk.handle = dev0.ret; funcs[159](&mk);
    obj_handle_t cmdbuf4 = mk.ret;
    if (!cmdbuf4) { fprintf(stderr, "FAIL: newMTL4CommandBuffer\n"); return 1; }

    mk = {}; mk.handle = dev0.ret; funcs[161](&mk);
    obj_handle_t compiler = mk.ret;
    if (!compiler) { fprintf(stderr, "FAIL: newMTL4Compiler\n"); return 1; }

    WMTArgTableInfo atInfo = {};
    atInfo.max_buffers = 32; atInfo.max_textures = 16; atInfo.max_samplers = 16;
    atInfo.initialize_bindings = 1; atInfo.support_attribute_strides = 1;
    struct unixcall_mtl4_new_from_desc atCall = {};
    atCall.device = dev0.ret; atCall.info.set(&atInfo); funcs[160](&atCall);
    obj_handle_t argtable = atCall.ret;
    if (!argtable) { fprintf(stderr, "FAIL: newArgumentTable\n"); return 1; }

    WMTResidencySetInfo rsInfo = {}; rsInfo.initial_capacity = 8;
    struct unixcall_mtl4_new_from_desc rsCall = {};
    rsCall.device = dev0.ret; rsCall.info.set(&rsInfo); funcs[162](&rsCall);
    obj_handle_t resset = rsCall.ret;
    if (!resset) { fprintf(stderr, "FAIL: newResidencySet\n"); return 1; }

    obj_handle_t vsLibH = loadLibrary(funcs, dev0.ret, vsLib);
    obj_handle_t psLibH = loadLibrary(funcs, dev0.ret, psLib);
    const char* mainName = "main";

    WMTMtl4RenderPipelineInfo p4 = {};
    p4.colors[0].pixel_format = WMTPixelFormatBGRA8Unorm;
    p4.colors[0].write_mask = 0xf;
    p4.vertex_library = vsLibH;
    p4.fragment_library = psLibH;
    p4.vertex_entry_name.set((void*)mainName);
    p4.fragment_entry_name.set((void*)mainName);
    p4.raster_sample_count = 1;
    /* left unspecified: the AIR vertex shader writes [[point_size]], which Metal rejects against an explicit Triangle topology. */
    p4.input_primitive_topology = WMTPrimitiveTopologyClassUnspecified;
    p4.rasterization_enabled = 1;
    p4.vertex.num_attributes = 2;
    p4.vertex.attributes[0] = { WMTAttributeFormatFloat4, 0u, 3u };
    p4.vertex.attributes[1] = { WMTAttributeFormatFloat4, 16u, 3u };
    p4.vertex.num_layouts = 4;
    p4.vertex.layouts[3] = { 32u, WMTVertexStepFunctionPerVertex, 1u };

    struct unixcall_mtl4_newrenderpso psoCall4 = {};
    psoCall4.compiler = compiler; psoCall4.info.set(&p4); funcs[196](&psoCall4);
    if (!psoCall4.ret_pso) {
      char errbuf[1024] = {0};
      if (psoCall4.ret_error) {
        struct unixcall_generic_obj_obj_ret d = {}; d.handle = psoCall4.ret_error; funcs[28](&d);
        if (d.ret) {
          struct unixcall_nsstring_getcstring gc = {};
          gc.str = d.ret; gc.buffer_ptr = uint64_t(uintptr_t(errbuf));
          gc.max_length = sizeof(errbuf); gc.encoding = WMTUTF8StringEncoding; funcs[8](&gc);
        }
      }
      fprintf(stderr, "FAIL: MTL4Compiler render PSO: %s\n", errbuf);
      return 1;
    }
    printf("MTL4 compiler PSO: ok\n");

    p4.vertex.layouts[3].stride = WMTBufferLayoutStrideDynamic;
    struct unixcall_mtl4_newrenderpso dynCall = {};
    dynCall.compiler = compiler; dynCall.info.set(&p4); funcs[196](&dynCall);
    if (!dynCall.ret_pso) { fprintf(stderr, "FAIL: MTL4Compiler render PSO, dynamic stride\n"); return 1; }

    WMTBufferInfo bufInfo = {};
    bufInfo.length = 65536;
    bufInfo.options = (enum WMTResourceOptions)0;
    struct unixcall_mtldevice_newbuffer bufCall = {};
    bufCall.device = dev0.ret; bufCall.info.set(&bufInfo); funcs[18](&bufCall);
    if (!bufCall.ret) { fprintf(stderr, "FAIL: newBuffer(mtl4)\n"); return 1; }
    uint64_t bufAddr = bufInfo.gpu_address;

    WMTTextureInfo t4 = {};
    t4.pixel_format = WMTPixelFormatBGRA8Unorm;
    t4.width = 4; t4.height = 4; t4.depth = 1; t4.array_length = 1;
    t4.type = WMTTextureType2D; t4.mipmap_level_count = 1; t4.sample_count = 1;
    t4.usage = (enum WMTTextureUsage)(WMTTextureUsageRenderTarget | WMTTextureUsageShaderRead);
    t4.options = WMTResourceStorageModePrivate;
    struct unixcall_mtldevice_newtexture t4Call = {};
    t4Call.device = dev0.ret; t4Call.info.set(&t4); funcs[21](&t4Call);
    if (!t4Call.ret) { fprintf(stderr, "FAIL: newTexture(mtl4)\n"); return 1; }

    struct unixcall_generic_obj_obj_noret addCall = {};
    addCall.handle = resset; addCall.arg = bufCall.ret; funcs[197](&addCall);
    addCall.handle = resset; addCall.arg = t4Call.ret; funcs[197](&addCall);
    struct unixcall_generic_obj_noret rsOp = {};
    rsOp.handle = resset; funcs[198](&rsOp);
    rsOp.handle = resset; funcs[199](&rsOp);
    struct unixcall_generic_obj_obj_noret useRs = {};
    useRs.handle = queue4; useRs.arg = resset; funcs[206](&useRs);

    struct unixcall_generic_obj_obj_noret beginCall = {};
    beginCall.handle = cmdbuf4; beginCall.arg = allocator; funcs[164](&beginCall);
    for (uint64_t idx = 0; idx <= 20; idx++) {
      struct unixcall_mtl4_argtable_setaddress sa = {};
      sa.table = argtable; sa.gpu_address = bufAddr; sa.stride = 0; sa.index = idx;
      funcs[172](&sa);
    }
    {
      struct unixcall_mtl4_argtable_setresource st = {};
      st.table = argtable; st.gpu_resource_id = t4.gpu_resource_id; st.index = 0;
      funcs[174](&st);
    }

    WMTRenderPassInfo pass4 = {};
    pass4.colors[0].texture = t4Call.ret;
    pass4.colors[0].load_action = WMTLoadActionClear;
    pass4.colors[0].store_action = WMTStoreActionStore;
    pass4.colors[0].clear_color = { 0.1, 0.2, 0.3, 1.0 };
    pass4.default_raster_sample_count = 1;
    pass4.render_target_width = 4; pass4.render_target_height = 4;

    struct unixcall_generic_obj_uint64_obj_ret enc4 = {};
    enc4.handle = cmdbuf4; enc4.arg = uint64_t(uintptr_t(&pass4)); funcs[176](&enc4);
    if (!enc4.ret) { fprintf(stderr, "FAIL: MTL4 renderCommandEncoder\n"); return 1; }

    struct unixcall_mtl4_setargumenttable sat = {};
    sat.encoder = enc4.ret; sat.table = argtable; sat.stages = 1 | 2; funcs[177](&sat);

    struct unixcall_generic_obj_obj_noret setPso = {};
    setPso.handle = enc4.ret; setPso.arg = psoCall4.ret_pso; funcs[178](&setPso);

    struct unixcall_mtl4_setviewport vp = {};
    vp.encoder = enc4.ret; vp.viewport = { 0, 0, 4, 4, 0, 1 }; funcs[179](&vp);
    struct unixcall_mtl4_setscissorrect sc = {};
    sc.encoder = enc4.ret; sc.rect = { 0, 0, 4, 4 }; funcs[180](&sc);

    struct unixcall_generic_obj_uint64_noret u1 = {};
    u1.handle = enc4.ret; u1.arg = 0; funcs[186](&u1);
    struct unixcall_mtl4_draw draw = {};
    draw.encoder = enc4.ret; draw.primitive = WMTPrimitiveTypeTriangle;
    draw.vertex_start = 0; draw.vertex_count = 3; draw.instance_count = 1; draw.base_instance = 0;
    funcs[187](&draw);

    // the same draw as a replayed chunk, with the stride in the bind
    wmtcmd_mtl4_setpso cPso = {};
    wmtcmd_mtl4_table_setaddress cAddr = {};
    wmtcmd_mtl4_draw cDraw = {};
    cPso.type = WMTMtl4RenderCommandSetPSO; cPso.pso = dynCall.ret_pso; cPso.next.set(&cAddr);
    cAddr.type = WMTMtl4RenderCommandTableSetAddress; cAddr.next.set(&cDraw);
    cAddr.table = argtable; cAddr.gpu_address = bufAddr; cAddr.index = 3; cAddr.attribute_stride = 48;
    cDraw.type = WMTMtl4RenderCommandDraw; cDraw.primitive = WMTPrimitiveTypeTriangle;
    cDraw.vertex_count = 3; cDraw.instance_count = 1;
    struct unixcall_generic_obj_cmd_noret chunk = {};
    chunk.encoder = enc4.ret; chunk.cmd_head.set(&cPso); funcs[208](&chunk);

    struct unixcall_mtl4_barrier bar = {};
    bar.encoder = enc4.ret;
    bar.after_stages = WMTStageFragment;
    bar.before_stages = WMTStageAll;
    bar.visibility = WMTVisibilityOptionDevice;
    funcs[203](&bar);

    struct unixcall_generic_obj_noret endEnc = {};
    endEnc.handle = enc4.ret; funcs[33](&endEnc);

    struct unixcall_generic_obj_noret endCb = {};
    endCb.handle = cmdbuf4; funcs[165](&endCb);

    obj_handle_t cbArray[1] = { cmdbuf4 };
    struct unixcall_mtl4_queue_commit commit4 = {};
    commit4.queue = queue4; commit4.cmdbufs.set(cbArray); commit4.count = 1;
    funcs[167](&commit4);

    struct unixcall_generic_obj_obj_ret evMk = {};
    evMk.handle = dev0.ret; funcs[15](&evMk);
    obj_handle_t event = evMk.ret;
    if (!event) { fprintf(stderr, "FAIL: newSharedEvent\n"); return 1; }

    struct unixcall_generic_obj_obj_uint64_noret sig = {};
    sig.handle = queue4; sig.arg0 = event; sig.arg1 = 1; funcs[170](&sig);
    struct unixcall_mtlsharedevent_waituntilsignaledvalue wev = {};
    wev.event = event; wev.value = 1; wev.timeout_ms = 5000;
    funcs[130](&wev);
    /* ret_timeout actually holds waitUntilSignaledValue's YES/NO return, despite the field name. */
    if (!wev.ret_timeout) {
      fprintf(stderr, "FAIL: MTL4 command buffer did not complete (event timeout)\n");
      return 1;
    }
    printf("MTL4 render pass draw + commit: ok (event completed)\n");

    struct unixcall_generic_obj_noret rst = {};
    rst.handle = allocator; funcs[163](&rst);
  }

  std::vector<uint8_t> irBlob = sm3ToIr(readFile(sm3Bin));
  if (irBlob.empty()) { fprintf(stderr, "FAIL: no IR from %s\n", sm3Bin); return 1; }

  auto compileWith = [&](int (*fn)(d9mt_air_compile_params*))
      -> std::vector<uint8_t> {
    d9mt_air_compile_params params = {};
    params.ir_data = uint64_t(uintptr_t(irBlob.data()));
    params.ir_size = irBlob.size();
    params.entry_name = uint64_t(uintptr_t("main"));
    int rc = fn(&params);
    if (rc != 0 || params.ret_status != D9MT_AIR_OK || !params.out_metallib) {
      fprintf(stderr, "FAIL: air compile rc=%d status=%u\n", rc, params.ret_status);
      exit(1);
    }
    const uint8_t* p = reinterpret_cast<const uint8_t*>(uintptr_t(params.out_metallib));
    return std::vector<uint8_t>(p, p + params.out_size);
  };

  auto* bridgeCompile = reinterpret_cast<int (*)(d9mt_air_compile_params*)>(
    dlsym(bridge, "d9mtair_compile"));
  if (!bridgeCompile) { fprintf(stderr, "FAIL: bridge lacks d9mtair_compile\n"); return 1; }

  void* air = dlopen(airSo, RTLD_NOW);
  if (!air) { fprintf(stderr, "FAIL: dlopen d9mtair.so: %s\n", dlerror()); return 1; }
  auto* directCompile = reinterpret_cast<int (*)(d9mt_air_compile_params*)>(
    dlsym(air, "d9mtair_compile"));

  std::vector<uint8_t> viaBridge = compileWith(bridgeCompile);
  std::vector<uint8_t> viaDirect = compileWith(directCompile);

  if (viaBridge != viaDirect) {
    fprintf(stderr, "FAIL: bridge/direct metallib mismatch (%zu vs %zu bytes)\n",
      viaBridge.size(), viaDirect.size());
    return 1;
  }
  printf("air thunk parity: ok (%zu bytes, byte-identical)\n", viaBridge.size());

  printf("PASS\n");
  return 0;
}
