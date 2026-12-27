// What the bridge's test programs share: reading a file, and the driver's way from SM3 bytecode
// to the serialized dxbc-spirv IR that the AIR compile takes.
#pragma once

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include <ir/ir_builder.h>
#include <ir/ir_legalize.h>
#include <ir/ir_serialize.h>
#include <sm3/sm3_converter.h>
#include <util/util_byte_stream.h>

// Empty when the file can't be read.
static inline std::vector<uint8_t> readFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// Empty when the shader can't be converted.
static inline std::vector<uint8_t> sm3ToIr(const std::vector<uint8_t>& code, bool debugNames = false) {
  dxbc_spv::util::ByteReader reader(code.data(), code.size());
  dxbc_spv::sm3::Converter::Options options = {};
  options.name = "main";
  options.includeDebugNames = debugNames;
  dxbc_spv::sm3::Converter converter(reader, options);
  dxbc_spv::ir::Builder builder;
  if (!converter.convertShader(builder)) return {};
  dxbc_spv::ir::legalizeIr(builder, dxbc_spv::ir::CompileOptions());
  dxbc_spv::ir::Serializer serializer(builder);
  std::vector<uint8_t> blob(serializer.computeSerializedSize());
  if (!serializer.serialize(blob.data(), blob.size())) return {};
  return blob;
}
