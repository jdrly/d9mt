// The app profile's noFetch4 in the driver's own shader compiler (scripts/test-no-fetch4.sh). The
// bridge's compile call is a stub that keeps the IR it is handed, which are the bytes the AIR cache
// hashes into its key (bridge/unix/air_cache.c).
//
//   no_fetch4_test                 the checks
//   no_fetch4_test <sm3 files...>  each shader's IR hash with noFetch4 off and on, to compare commits
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>

#include "d3d9/d3d9_shader_compiler.h"
#include "d9mtair.h"

#include <ir/ir_builder.h>
#include <ir/ir_serialize.h>

using namespace dxvk;
using namespace dxbc_spv;

static int g_fail = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); g_fail++; } } while (0)

static std::vector<uint8_t> g_airIr;

extern "C" uint32_t D9MTAirCompile(d9mt_air_compile_params* p) {
  const auto* ir = reinterpret_cast<const uint8_t*>(uintptr_t(p->ir_data));
  g_airIr.assign(ir, ir + p->ir_size);
  p->out_size = 1u;
  p->out_reflection_size = 0u;
  return D9MT_AIR_OK;
}

static std::vector<uint8_t> airIr(const std::vector<uint32_t>& code, bool noFetch4) {
  const size_t size = code.size() * sizeof(uint32_t);
  const D3D9ShaderAnalysis analysis(util::ByteReader(code.data(), size), false);
  const auto stage = (code[0] >> 16) == 0xfffeu ? MtlShaderStage::Vertex : MtlShaderStage::Fragment;
  const auto backend = createD3D9MetalShader("test", stage, D3D9ShaderOptions(), analysis, code.data(), noFetch4);

  g_airIr.clear();
  if (backend != nullptr) {
    MtlShaderFunction fn;
    backend->compileMetallib(backend->getFinalIr({ }), &fn);
  }
  return g_airIr;
}

static uint32_t count(const std::vector<uint8_t>& blob, ir::OpCode opCode) {
  ir::Builder builder;
  ir::Deserializer deserializer(blob.data(), blob.size());
  CHECK(deserializer.deserialize(builder));
  uint32_t n = 0u;
  for (const auto& op : builder)
    n += op.getOpCode() == opCode;
  return n;
}

int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++) {
    std::ifstream file(argv[i], std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    std::vector<uint32_t> code(bytes.size() / sizeof(uint32_t));
    std::memcpy(code.data(), bytes.data(), code.size() * sizeof(uint32_t));
    const auto off = airIr(code, false), on = airIr(code, true);
    std::printf("%s %s %s\n", argv[i], Sha1Hash::compute(off.data(), off.size()).toString().c_str(),
      Sha1Hash::compute(on.data(), on.size()).toString().c_str());
  }
  if (argc > 1)
    return 0;

  // ps_3_0: dcl_texcoord v0.xy; dcl_2d s0; texld r0, v0, s0; mov oC0, r0
  const std::vector<uint32_t> ps = { 0xffff0300u,
    0x0200001fu, 0x80000005u, 0x90030000u, 0x0200001fu, 0x90000000u, 0xa00f0800u,
    0x03000042u, 0x800f0000u, 0x90e40000u, 0xa0e40800u,
    0x02000001u, 0x800f0800u, 0x80e40000u, 0x0000ffffu };
  // vs_3_0: dcl_position v0; dcl_position o0; dcl_2d s0; texldl r0, v0, s0; mov o0, r0
  const std::vector<uint32_t> vs = { 0xfffe0300u,
    0x0200001fu, 0x80000000u, 0x900f0000u, 0x0200001fu, 0x80000000u, 0xe00f0000u,
    0x0200001fu, 0x90000000u, 0xa00f0800u,
    0x0300005fu, 0x800f0000u, 0x90e40000u, 0xa0e40800u,
    0x02000001u, 0xe00f0000u, 0x80e40000u, 0x0000ffffu };

  const auto fetch4 = airIr(ps, false), noFetch4 = airIr(ps, true);
  CHECK(count(fetch4, ir::OpCode::eImageSample) == 2u);   // the sample and the shadow compare
  CHECK(count(fetch4, ir::OpCode::eImageGather) == 1u);
  CHECK(count(fetch4, ir::OpCode::eImageQuerySize) == 1u);   // AIR reads width and height apart
  CHECK(count(noFetch4, ir::OpCode::eImageSample) == 2u);
  CHECK(count(noFetch4, ir::OpCode::eImageGather) == 0u);
  CHECK(count(noFetch4, ir::OpCode::eImageQuerySize) == 0u);

  // Different bytes, so an AIR cache entry of one never answers for the other.
  CHECK(fetch4 != noFetch4);
  CHECK(airIr(ps, false) == fetch4 && airIr(ps, true) == noFetch4);

  // Vertex shaders never had Fetch4 and keep their entries.
  const auto vertex = airIr(vs, false);
  CHECK(count(vertex, ir::OpCode::eImageSample) == 2u);
  CHECK(airIr(vs, true) == vertex);

  std::printf(g_fail ? "%d failed\n" : "ok\n", g_fail);
  return g_fail ? 1 : 0;
}
