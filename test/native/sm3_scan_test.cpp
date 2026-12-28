// Native tests of the shader scanner of d9mt-prewarm.exe (tools/prewarm/sm3_scan.h): token
// streams made up here, cut, damaged and hidden in other data. Run by scripts/run-native-tests.sh
// under ASan/UBSan.

#include "../../tools/prewarm/host_paths.h"
#include "../../tools/prewarm/sm3_scan.h"

#include "../../driver/mtl/mtl_state_cache_core.h"

#include <cstdio>
#include <memory>
#include <random>

using namespace d9mt::prewarm;

using Bytes  = std::vector<uint8_t>;
using Tokens = std::vector<uint32_t>;

static int g_failures = 0;

#define CHECK(x) do { \
  if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); g_failures++; } \
} while (0)

static const std::array<uint8_t, 3> Options = { 0u, 1u, 0u };
constexpr uint32_t End = 0x0000ffffu;

static Bytes bytesOf(const Tokens& tokens) {
  Bytes out;
  for (uint32_t t : tokens)
    for (uint32_t i = 0u; i < 4u; i++)
      out.push_back(uint8_t(t >> (8u * i)));
  return out;
}

// mov-like instructions: 2 parameter tokens, one of them the END value.
static Tokens shader(uint32_t version, uint32_t id, uint32_t instructions = 3u) {
  Tokens t = { version, 0x0002fffeu, id, End };
  for (uint32_t i = 0u; i < instructions; i++)
    t.insert(t.end(), { 0x02000001u, 0x800f0000u | i, End });
  t.push_back(End);
  return t;
}

// A shader of exactly `size` bytes, filled with a comment.
static Bytes shaderOfSize(size_t size) {
  Tokens t = { PixelShader30 };
  size_t left = size / 4u - 2u;
  while (left) {
    const uint32_t n = uint32_t(std::min<size_t>(left - 1u, 0x7fffu));
    t.push_back(n << 16 | 0xfffeu);
    t.insert(t.end(), n, End);
    left -= n + 1u;
  }
  t.push_back(End);
  return bytesOf(t);
}

static ShaderKey keyOf(const Bytes& code, const std::array<uint8_t, 3>& options = Options) {
  Bytes hashed = code;
  hashed.insert(hashed.end(), options.begin(), options.end());
  const dxvk::Sha1Hash hash = dxvk::Sha1Hash::compute(hashed.data(), hashed.size());
  ShaderKey key;
  key.stage = readToken(code.data()) == VertexShader30 ? 0u : 1u;
  std::copy(hash.digest(), hash.digest() + 20, key.sha1.begin());
  return key;
}

// In an allocation of exactly its size, so ASan sees one byte too far.
static ParseResult parse(const Bytes& b) {
  std::unique_ptr<uint8_t[]> exact(new uint8_t[b.size()]);
  std::copy(b.begin(), b.end(), exact.get());
  return parseShader(exact.get(), b.size());
}

static ScanStatus scan(ShaderScanner& scanner, const Bytes& file, size_t step = SIZE_MAX) {
  size_t pos = 0u;
  return scanner.scan([&] (void* dst, size_t size, size_t& got) {
    got = std::min({ size, step, file.size() - pos });
    if (got)
      std::memcpy(dst, file.data() + pos, got);
    pos += got;
    return true;
  }, [] { return false; });
}

static void testParse() {
  for (uint32_t version : { VertexShader30, PixelShader30 }) {
    const Bytes code = bytesOf(shader(version, 7u));
    ParseResult r = parse(code);
    CHECK(r.status == ParseStatus::Valid && r.size == code.size());   // not the comment's END

    Bytes longer = code;
    longer.insert(longer.end(), 9u, 0xffu);
    r = parse(longer);
    CHECK(r.status == ParseStatus::Valid && r.size == code.size());

    for (size_t n = 0u; n < code.size(); n++)
      CHECK(parse(Bytes(code.begin(), code.begin() + n)).status == ParseStatus::NeedMore);
  }

  auto invalid = [] (const Tokens& t) { return parse(bytesOf(t)).status == ParseStatus::Invalid; };
  CHECK(invalid({ 0xfffe0200u, End }));                    // model 2
  CHECK(invalid({ 0xfffe0301u, End }));
  CHECK(invalid({ VertexShader30, 0x02000061u, 0u, 0u, End }));   // no such opcode
  CHECK(invalid({ VertexShader30, 0x82000001u, 0u, 0u, End }));   // a parameter token
  CHECK(invalid({ VertexShader30, 0x0001ffffu, End }));    // not quite END
  CHECK(invalid({ VertexShader30, 0x8001fffeu, 0u, End }));
  CHECK(parse(bytesOf({ VertexShader30, 0x7ffffffeu, End })).status == ParseStatus::NeedMore);   // past the end
  CHECK(parse(bytesOf({ VertexShader30, 0x0f000001u, End })).status == ParseStatus::NeedMore);

  // The size limit: exactly at it, one token over, and no END at all.
  CHECK(parse(shaderOfSize(MaxShaderBytes)).size == MaxShaderBytes);
  CHECK(parse(shaderOfSize(MaxShaderBytes + 4u)).status == ParseStatus::Invalid);
  CHECK(invalid([] { Tokens t(MaxShaderBytes / 4u + 10u, 0u); t[0] = VertexShader30; return t; }()));
}

static void testScan() {
  const Bytes a = bytesOf(shader(VertexShader30, 1u)), b = bytesOf(shader(PixelShader30, 2u)),
              c = bytesOf(shader(PixelShader30, 3u)), big = shaderOfSize(MaxShaderBytes);

  // Unaligned, and across the window's end; the false starts before each swallow nothing.
  Bytes file(5u, 0u);
  const Bytes falseStart = bytesOf({ VertexShader30, 0x7ffffffeu });
  auto add = [&] (const Bytes& x) { file.insert(file.end(), x.begin(), x.end()); };
  add(falseStart); add(a); add(c); add(bytesOf({ PixelShader30, 0x00000300u })); add(b);
  file.resize(MaxShaderBytes + ScanChunkBytes - 21u, 0x55u);
  add(falseStart); add(big);

  for (size_t step : { SIZE_MAX, size_t(4099u) }) {
    ShaderScanner scanner({ keyOf(a), keyOf(b), keyOf(big) }, Options);
    CHECK(scan(scanner, file, step) == ScanStatus::Ok);
    CHECK(scanner.missing() == 0u && scanner.found().size() == 3u);   // c wasn't asked for
    for (const FoundShader& f : scanner.found()) {
      const Bytes got = bytesOf(f.code);
      CHECK((got == a || got == b || got == big) && !(f.key < keyOf(got)) && !(keyOf(got) < f.key));
    }
  }

  // Other option bytes, or the other stage, are another shader.
  for (size_t i = 0u; i < 3u; i++) {
    auto other = Options;
    other[i] ^= 1u;
    ShaderScanner scanner({ keyOf(a) }, other);
    CHECK(scan(scanner, file) == ScanStatus::Ok && scanner.found().empty());
  }
  ShaderKey stage = keyOf(a);
  stage.stage = 1u;
  ShaderScanner scanner({ stage }, Options);
  CHECK(scan(scanner, file) == ScanStatus::Ok && scanner.missing() == 1u);

  // Two files, a shader cut at the end of the first.
  ShaderScanner two({ keyOf(a), keyOf(b) }, Options);
  CHECK(scan(two, a) == ScanStatus::Ok && two.missing() == 1u);
  CHECK(scan(two, Bytes(b.begin(), b.end() - 1)) == ScanStatus::Ok && two.missing() == 1u);
  CHECK(scan(two, { }) == ScanStatus::Ok && two.missing() == 1u);
  CHECK(scan(two, b) == ScanStatus::Ok && two.missing() == 0u);

  // An error and a stop end the scan.
  ShaderScanner ended({ keyOf(a) }, Options);
  CHECK(ended.scan([] (void*, size_t, size_t&) { return false; }, [] { return false; }) == ScanStatus::ReadError);
  CHECK(ended.scan([] (void*, size_t n, size_t& got) { got = n + 1u; return true; }, [] { return false; })
        == ScanStatus::ReadError);
  CHECK(ended.scan([] (void*, size_t, size_t&) { return true; }, [] { return true; }) == ScanStatus::Stopped);
}

// Damaged shaders and noise full of version tokens: no read or write out of bounds.
static void testDamaged() {
  std::mt19937 rng(11u);
  const Bytes good = bytesOf(shader(VertexShader30, 9u, 20u));
  for (uint32_t i = 0u; i < 20000u; i++) {
    Bytes b = good;
    for (uint32_t k = 0u; k < 1u + i % 4u; k++)
      b[4u + rng() % (b.size() - 4u)] = uint8_t(rng());
    b.resize(rng() % (b.size() + 1u));
    const ParseResult r = parse(b);
    CHECK(r.status == ParseStatus::Valid ? r.size <= b.size() && r.size >= 8u : !r.size);
  }

  static const uint32_t common[6] = { VertexShader30, PixelShader30, End, 0x7ffffffeu, 0x0003fffeu, 0x02000001u };
  for (uint32_t round = 0u; round < 20u; round++) {
    Bytes noise;
    while (noise.size() < 50000u) {
      const Bytes t = bytesOf({ rng() % 3u ? common[rng() % 6u] : uint32_t(rng()) });
      noise.insert(noise.end(), t.begin(), t.begin() + (rng() % 50u ? 4 : 3));
    }
    noise.insert(noise.end(), good.begin(), good.end());
    ShaderScanner scanner({ keyOf(good) }, Options, MaxExtra);
    CHECK(scan(scanner, noise, 997u) == ScanStatus::Ok && scanner.missing() == 0u);
  }
}

// Vertex shaders nobody asked for.
static void testExtra() {
  auto declaring = [] (uint32_t version, uint32_t id, uint32_t reg) {
    Tokens t = shader(version, id);
    t.insert(t.begin() + 1, { 0x0200001fu, 0x80000000u, reg });   // dcl_position
    return bytesOf(t);
  };
  constexpr uint32_t o0 = 0xe00f0000u, v0 = 0x900f0000u;
  auto vertex = [&] (uint32_t id) { return declaring(VertexShader30, id, o0); };
  const Bytes wanted = vertex(1u), a = vertex(2u), b = vertex(3u), pixel = declaring(PixelShader30, 4u, o0),
              wantedPixel = bytesOf(shader(PixelShader30, 5u));
  Bytes file(3u, 0u);
  // The wanted ones first and again later: the scan goes on, and a repeat is no extra shader.
  for (const Bytes& x : { wanted, wantedPixel, a, pixel, wanted, b, a, bytesOf(shader(VertexShader30, 6u)),
                          declaring(VertexShader30, 7u, v0) })   // the last two declare no output
    file.insert(file.end(), x.begin(), x.end());

  auto codes = [] (const std::vector<FoundShader>& shaders) {
    std::vector<Bytes> out;
    for (const FoundShader& s : shaders) out.push_back(bytesOf(s.code));
    return out;
  };
  using Codes = std::vector<Bytes>;
  const std::set<ShaderKey> keys = { keyOf(wanted), keyOf(wantedPixel) };

  for (size_t step : { SIZE_MAX, size_t(7u) }) {
    ShaderScanner scanner(keys, Options, MaxExtra);
    CHECK(scan(scanner, file, step) == ScanStatus::Ok && scan(scanner, file, step) == ScanStatus::Ok);
    CHECK(codes(scanner.found()) == Codes({ wanted, wantedPixel }) && codes(scanner.extra()) == Codes({ a, b }));
  }

  ShaderScanner off(keys, Options);
  CHECK(scan(off, file) == ScanStatus::Ok && off.missing() == 0u && off.extra().empty());

  // They don't count as resolved.
  ShaderScanner unresolved({ keyOf(vertex(8u)) }, Options, MaxExtra);
  CHECK(scan(unresolved, file) == ScanStatus::Ok && unresolved.extra().size() == 3u);
  CHECK(unresolved.missing() == 1u && !enoughResolved(unresolved.found().size(), 1u, 95u));

  // Full, by count or by bytes: what was asked for is still found.
  Bytes last(a);
  last.insert(last.end(), b.begin(), b.end());
  last.insert(last.end(), wanted.begin(), wanted.end());
  for (ExtraLimit limit : { ExtraLimit { 1u, SIZE_MAX }, ExtraLimit { SIZE_MAX, a.size() + b.size() - 1u } }) {
    ShaderScanner full({ keyOf(wanted) }, Options, limit);
    CHECK(scan(full, last) == ScanStatus::Ok);
    CHECK(codes(full.found()) == Codes({ wanted }) && codes(full.extra()) == Codes({ a }));
  }
}

static void testThreshold() {
  CHECK(enoughResolved(95u, 100u, 95u) && !enoughResolved(94u, 100u, 95u));
  CHECK(!enoughResolved(18u, 19u, 95u) && enoughResolved(19u, 20u, 95u));   // never rounded up
  CHECK(enoughResolved(0u, 0u, 95u) && enoughResolved(0u, 5u, 0u) && !enoughResolved(4u, 5u, 100u));
}

static void testPathAndSeed() {
  CHECK(platformPath(L"/a b//c/seed.d9mtstate") == L"\\\\?\\unix\\a b\\c\\seed.d9mtstate");
  for (const wchar_t* path : { L"C:/x/y", L"Z:\\x", L"\\\\?\\unix\\x", L"x/y", L"" })
    CHECK(platformPath(path) == path);

  const std::vector<uint8_t> file = dxvk::statecache::serialize({ }, 0x1234567890abcdefull, 1u);
  uint8_t header[SeedHeaderBytes];
  std::copy(file.begin(), file.begin() + SeedHeaderBytes, header);
  CHECK(seedIsFor(header, 0x1234567890abcdefull) && !seedIsFor(header, 0x1234567890abcdeeull));
  header[0] ^= 1u;
  CHECK(!seedIsFor(header, 0x1234567890abcdefull));
}

int main() {
  testParse();
  testScan();
  testDamaged();
  testExtra();
  testThreshold();
  testPathAndSeed();
  std::printf("sm3_scan_test: %s\n", g_failures ? "FAILED" : "OK");
  return g_failures ? 1 : 0;
}
