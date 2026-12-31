/**
 * @file        tests/unit/rexglue/shadergen_cache_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <smolv.h>
#include <zstd.h>

#include <rex/xenos/shader_cache.h>

#include "shadergen/shadergen_build.h"
#include "shadergen/shadergen_cache.h"

namespace {

using rex::u32;
using rex::u8;
using rex::xenos::CompressedShaderObjects;
using rex::xenos::ShaderCache;
using rex::xenos::ShaderCacheEntry;
using rex::xenos::ShaderContainerType;
using rexglue::cli::CompiledShader;
using rexglue::cli::ShaderCacheFiles;
using rexglue::cli::ShaderTarget;

constexpr u32 kCapabilityShader = 1;
constexpr u32 kCapabilityGeometry = 2;

std::vector<u8> ToBytes(const std::vector<u32>& words) {
  std::vector<u8> bytes(words.size() * 4);
  std::memcpy(bytes.data(), words.data(), bytes.size());
  return bytes;
}

/** A SPIR-V module with the header, the capabilities given and a logical memory model. */
std::vector<u8> MakeModule(u32 bound, const std::vector<u32>& capabilities) {
  std::vector<u32> words = {0x07230203, 0x00010000, 0, bound, 0};
  for (u32 capability : capabilities) {
    words.push_back((2u << 16) | 17u);
    words.push_back(capability);
  }
  words.push_back((3u << 16) | 14u);
  words.push_back(0);
  words.push_back(1);
  return ToBytes(words);
}

/** A longer module that names `count` ids, which differs from its neighbors in one name only. */
std::vector<u8> MakeNamedModule(u32 variant, u32 count) {
  std::vector<u32> words = {0x07230203, 0x00010000, 0, count + 1, 0};
  words.push_back((2u << 16) | 17u);
  words.push_back(kCapabilityShader);
  words.push_back((3u << 16) | 14u);
  words.push_back(0);
  words.push_back(1);
  for (u32 id = 1; id <= count; ++id) {
    std::string name = std::format("constant_buffer_member_{:03}", id == 1 ? variant : id);
    std::vector<u32> text((name.size() + 4) / 4, 0);
    std::memcpy(text.data(), name.data(), name.size());
    words.push_back((static_cast<u32>(2 + text.size()) << 16) | 5u);
    words.push_back(id);
    words.insert(words.end(), text.begin(), text.end());
  }
  return ToBytes(words);
}

CompiledShader MakeShader(rex::u64 hash, ShaderContainerType type, std::vector<u8> dxil,
                          std::vector<u8> spirv, u32 vertex_buffer_inputs = 0) {
  CompiledShader shader;
  shader.vertex_buffer_inputs = vertex_buffer_inputs;
  shader.hash = hash;
  shader.type = type;
  shader.dxil = std::move(dxil);
  shader.spirv = std::move(spirv);
  return shader;
}

std::vector<CompiledShader> MakeShaders() {
  return {
      MakeShader(0x30, ShaderContainerType::kPixel, {1, 2, 3, 4, 5, 6},
                 MakeModule(3, {kCapabilityShader})),
      MakeShader(0x10, ShaderContainerType::kVertex, {0xAA, 0xBB, 0xCC, 0xDD},
                 MakeModule(1, {kCapabilityShader}), 0x8001),
      MakeShader(0x20, ShaderContainerType::kPixel, {0x11},
                 MakeModule(2, {kCapabilityShader, kCapabilityGeometry})),
  };
}

std::vector<ShaderTarget> Both() {
  return {ShaderTarget::kDXIL, ShaderTarget::kSPIRV};
}

bool Mentions(const std::string& text, const std::string& needle) {
  return text.find(needle) != std::string::npos;
}

ShaderCacheFiles Render(const std::vector<CompiledShader>& shaders,
                        const std::vector<ShaderTarget>& targets) {
  auto files = rexglue::cli::RenderShaderCache(shaders, targets);
  INFO((files ? std::string() : files.error().message));
  REQUIRE(files);
  return std::move(*files);
}

ShaderCache MakeCache(const ShaderCacheFiles& files) {
  return ShaderCache(files.entries, CompressedShaderObjects{files.dxil, files.dxil_size},
                     CompressedShaderObjects{files.spirv, files.spirv_size},
                     CompressedShaderObjects{files.metal, files.metal_size});
}

/** Bytes that start with the magic of a Metal library and differ by the seed. */
std::vector<u8> MakeLibrary(u8 seed, size_t size) {
  std::vector<u8> library = {'M', 'T', 'L', 'B'};
  for (size_t i = library.size(); i < size; ++i) {
    library.push_back(static_cast<u8>(seed + i));
  }
  return library;
}

bool Equal(std::span<const u8> view, const std::vector<u8>& bytes) {
  return std::equal(view.begin(), view.end(), bytes.begin(), bytes.end());
}

/** Compresses bytes into one frame with a checksum. */
std::vector<u8> MakeFrame(const std::vector<u8>& content) {
  ZSTD_CCtx* context = ZSTD_createCCtx();
  ZSTD_CCtx_setParameter(context, ZSTD_c_checksumFlag, 1);
  std::vector<u8> frame(ZSTD_compressBound(content.size()));
  const size_t written =
      ZSTD_compress2(context, frame.data(), frame.size(), content.data(), content.size());
  ZSTD_freeCCtx(context);
  REQUIRE_FALSE(ZSTD_isError(written));
  frame.resize(written);
  return frame;
}

void AppendWord(std::vector<u8>& bytes, u32 value) {
  const rex::LE<u32> stored(value);
  const auto* begin = reinterpret_cast<const u8*>(&stored);
  bytes.insert(bytes.end(), begin, begin + sizeof(stored));
}

std::vector<u8> Encode(const std::vector<u8>& module) {
  smolv::ByteArray encoded;
  REQUIRE(smolv::Encode(module.data(), module.size(), encoded, smolv::kEncodeFlagNone));
  return encoded;
}

/**
 * Checks that a load failed with a format error that holds the name of the target and, when given,
 * the reason.
 */
void CheckRefused(const rex::Result<rex::xenos::ShaderObjects>& loaded, const char* target,
                  const char* reason = nullptr) {
  REQUIRE_FALSE(loaded);
  INFO(loaded.error().message);
  CHECK(loaded.error().category == rex::ErrorCategory::kFormat);
  CHECK(Mentions(loaded.error().message, std::format("the {} shader cache", target)));
  if (reason != nullptr) {
    CHECK(Mentions(loaded.error().message, reason));
  }
}

}  // namespace

REX_TEST_CASE("The cache files are the same for the same shaders in any order",
              "[rexglue][shadergen][cache]") {
  std::vector<CompiledShader> forward = MakeShaders();
  std::vector<CompiledShader> backward = MakeShaders();
  std::reverse(backward.begin(), backward.end());
  const ShaderCacheFiles first = Render(forward, Both());
  const ShaderCacheFiles second = Render(backward, Both());
  CHECK(first.source == second.source);
  CHECK(first.dxil == second.dxil);
  CHECK(first.spirv == second.spirv);
}

REX_TEST_CASE("The same shaders rendered twice give the same bytes",
              "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles first = Render(MakeShaders(), Both());
  const ShaderCacheFiles second = Render(MakeShaders(), Both());
  CHECK(first.source == second.source);
  CHECK(first.dxil == second.dxil);
  CHECK(first.spirv == second.spirv);
}

REX_TEST_CASE("The cache sorts the entries by hash and aligns the decoded objects",
              "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeShaders(), Both());
  const std::string& text = files.source;
  const u32 module_10 = static_cast<u32>(MakeModule(1, {kCapabilityShader}).size());
  const u32 module_20 =
      static_cast<u32>(MakeModule(2, {kCapabilityShader, kCapabilityGeometry}).size());
  const u32 module_30 = static_cast<u32>(MakeModule(3, {kCapabilityShader}).size());

  // The DXIL objects are 4, 1 and 6 bytes in hash order, each starting at a multiple of 4.
  CHECK(Mentions(text, std::format("{{0x0000000000000010, rex::xenos::ShaderType::kVertex, 0, "
                                   "4, 0, {}, 32769, 0, 0, 0, 0, false, 0, 0, 0, 0, 0, 0}},",
                                   module_10)));
  CHECK(Mentions(text, std::format("{{0x0000000000000020, rex::xenos::ShaderType::kPixel, 4, "
                                   "1, {}, {}, 0, 0, 0, 0, 0, false, 0, 0, 0, 0, 0, 0}},",
                                   module_10, module_20)));
  CHECK(Mentions(text, std::format("{{0x0000000000000030, rex::xenos::ShaderType::kPixel, 8, "
                                   "6, {}, {}, 0, 0, 0, 0, 0, false, 0, 0, 0, 0, 0, 0}},",
                                   module_10 + module_20, module_30)));
  CHECK(text.find("0000000000000010") < text.find("0000000000000020"));
  CHECK(text.find("0000000000000020") < text.find("0000000000000030"));
  CHECK(files.dxil_size == 14);
  CHECK(files.spirv_size == module_10 + module_20 + module_30);
  REQUIRE(files.entries.size() == 3);
  CHECK(files.entries[2].spirv_offset == module_10 + module_20);
}

REX_TEST_CASE("The cache source embeds the frame file of each target",
              "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeShaders(), Both());
  const std::string& text = files.source;
  CHECK(Mentions(text,
                 std::format("constexpr u8 kDXIL[{}] = {{\n#embed \"shader_cache_dxil.bin\"\n}};",
                             files.dxil.size())));
  CHECK(Mentions(text,
                 std::format("constexpr u8 kSPIRV[{}] = {{\n#embed \"shader_cache_spirv.bin\"\n}};",
                             files.spirv.size())));
  CHECK(Mentions(text, std::format("CompressedShaderObjects{{std::span<const u8>(kDXIL, {}), 14}}",
                                   files.dxil.size())));
  CHECK(Mentions(text, std::format("CompressedShaderObjects{{std::span<const u8>(kSPIRV, {}), {}}}",
                                   files.spirv.size(), files.spirv_size)));
  CHECK(Mentions(text,
                 std::format("// Shaders: 3, DXIL bytes: 14, SPIR-V bytes: {}", files.spirv_size)));
  CHECK(Mentions(text, "#pragma clang diagnostic ignored \"-Wc23-extensions\""));
  CHECK(Mentions(text, std::format("static_assert(rex::xenos::kShaderCacheFormat == {},",
                                   rex::xenos::kShaderCacheFormat)));
  CHECK(Mentions(text, "namespace rex::xenos {\n\nconst ShaderCache& GetShaderCache() {"));
  CHECK(Mentions(text, "}  // namespace rex::xenos\n"));
  CHECK_FALSE(Mentions(text, "detail"));
  CHECK_FALSE(Mentions(text, "0xAA"));
}

REX_TEST_CASE("Every object of both targets reads back as it was built",
              "[rexglue][shadergen][cache]") {
  const std::vector<CompiledShader> shaders = MakeShaders();
  const ShaderCacheFiles files = Render(shaders, Both());
  const ShaderCache cache = MakeCache(files);
  auto dxil = cache.LoadDXIL();
  INFO((dxil ? std::string() : dxil.error().message));
  REQUIRE(dxil);
  auto spirv = cache.LoadSPIRV();
  INFO((spirv ? std::string() : spirv.error().message));
  REQUIRE(spirv);
  for (const CompiledShader& shader : shaders) {
    INFO(shader.hash);
    const ShaderCacheEntry* entry = cache.FindEntry(shader.hash);
    REQUIRE(entry != nullptr);
    CHECK(Equal(dxil->Get(*entry), shader.dxil));
    CHECK(Equal(spirv->Get(*entry), shader.spirv));
    CHECK(reinterpret_cast<std::uintptr_t>(spirv->Get(*entry).data()) % 4 == 0);
  }
}

REX_TEST_CASE("A module whose encoding is not a multiple of 4 is padded before the next one",
              "[rexglue][shadergen][cache]") {
  std::vector<u8> odd;
  std::vector<u32> capabilities;
  while (odd.empty() && capabilities.size() < 4) {
    capabilities.push_back(kCapabilityShader);
    const std::vector<u8> module = MakeModule(1, capabilities);
    if (Encode(module).size() % 4 != 0) {
      odd = module;
    }
  }
  REQUIRE_FALSE(odd.empty());
  const std::vector<CompiledShader> shaders = {
      MakeShader(0x10, ShaderContainerType::kVertex, {1}, odd),
      MakeShader(0x20, ShaderContainerType::kPixel, {2}, MakeNamedModule(7, 4)),
  };
  const ShaderCacheFiles files = Render(shaders, Both());
  auto spirv = MakeCache(files).LoadSPIRV();
  INFO((spirv ? std::string() : spirv.error().message));
  REQUIRE(spirv);
  CHECK(Equal(spirv->Get(files.entries[0]), shaders[0].spirv));
  CHECK(Equal(spirv->Get(files.entries[1]), shaders[1].spirv));
}

REX_TEST_CASE("A last DXIL object of size 0 after an unaligned one reads back empty",
              "[rexglue][shadergen][cache]") {
  const std::vector<CompiledShader> shaders = {
      MakeShader(0x10, ShaderContainerType::kVertex, {1, 2, 3, 4, 5},
                 MakeModule(1, {kCapabilityShader})),
      MakeShader(0x20, ShaderContainerType::kPixel, {}, MakeModule(2, {kCapabilityShader})),
  };
  const ShaderCacheFiles files = Render(shaders, Both());
  REQUIRE(files.entries.size() == 2);
  CHECK(files.entries[1].dxil_offset == 8);
  CHECK(files.entries[1].dxil_size == 0);
  CHECK(files.dxil_size == 8);
  const ShaderCache cache = MakeCache(files);
  auto dxil = cache.LoadDXIL();
  INFO((dxil ? std::string() : dxil.error().message));
  REQUIRE(dxil);
  CHECK(Equal(dxil->Get(files.entries[0]), shaders[0].dxil));
  CHECK(dxil->Get(files.entries[1]).empty());
}

REX_TEST_CASE("A shader with no SPIR-V module reads back empty from a built SPIR-V target",
              "[rexglue][shadergen][cache]") {
  std::vector<CompiledShader> shaders = MakeShaders();
  shaders[1].spirv.clear();
  const ShaderCacheFiles files = Render(shaders, Both());
  const ShaderCache cache = MakeCache(files);
  auto spirv = cache.LoadSPIRV();
  INFO((spirv ? std::string() : spirv.error().message));
  REQUIRE(spirv);
  CHECK(spirv->Get(*cache.FindEntry(0x10)).empty());
  CHECK(Equal(spirv->Get(*cache.FindEntry(0x20)), shaders[2].spirv));
  CHECK(Equal(spirv->Get(*cache.FindEntry(0x30)), shaders[0].spirv));
}

REX_TEST_CASE("A target that was not built has an empty file and loads empty",
              "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeShaders(), {ShaderTarget::kDXIL});
  CHECK(Mentions(files.source,
                 "{0x0000000000000010, rex::xenos::ShaderType::kVertex, 0, 4, 0, 0, 32769, 0, 0, "
                 "0, 0, false, 0, 0, 0, 0, 0, 0},"));
  CHECK(Mentions(files.source, "constexpr u8 kSPIRV[1] = {0};"));
  CHECK_FALSE(Mentions(files.source, "shader_cache_spirv.bin"));
  CHECK(files.spirv.empty());
  CHECK(files.spirv_size == 0);
  const ShaderCache cache = MakeCache(files);
  auto spirv = cache.LoadSPIRV();
  REQUIRE(spirv);
  CHECK(spirv->Get(*cache.FindEntry(0x10)).empty());
  auto dxil = cache.LoadDXIL();
  REQUIRE(dxil);
  CHECK(dxil->Get(*cache.FindEntry(0x10)).size() == 4);

  const ShaderCacheFiles neither = Render({}, Both());
  CHECK(neither.dxil.empty());
  CHECK(neither.spirv.empty());
  CHECK(Mentions(neither.source, "constexpr rex::xenos::ShaderCacheEntry kEntries[1] = {};"));
  CHECK(Mentions(neither.source, "std::span<const ShaderCacheEntry>(kEntries, 0)"));
  const ShaderCache empty = MakeCache(neither);
  REQUIRE(empty.LoadDXIL());
  REQUIRE(empty.LoadSPIRV());
}

REX_TEST_CASE("A damaged frame or a wrong size is refused with the name of the target",
              "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeShaders(), Both());
  for (const bool spirv : {false, true}) {
    INFO(spirv);
    const char* target = spirv ? "SPIR-V" : "DXIL";
    const std::vector<u8>& frame = spirv ? files.spirv : files.dxil;
    const u32 size = spirv ? files.spirv_size : files.dxil_size;
    const auto with = [&](const std::vector<u8>& changed, u32 changed_size) {
      const CompressedShaderObjects block{changed, changed_size};
      if (spirv) {
        return ShaderCache(files.entries, CompressedShaderObjects{files.dxil, files.dxil_size},
                           block)
            .LoadSPIRV();
      }
      return ShaderCache(files.entries, block,
                         CompressedShaderObjects{files.spirv, files.spirv_size})
          .LoadDXIL();
    };
    REQUIRE(with(frame, size));

    for (const size_t at : {size_t{5}, frame.size() / 2, frame.size() - 1}) {
      INFO(at);
      std::vector<u8> flipped = frame;
      flipped[at] ^= 0x5A;
      CheckRefused(with(flipped, size), target);
    }
    CheckRefused(with(std::vector<u8>(frame.begin(), frame.end() - 5), size), target);
    CheckRefused(with(frame, size + 1), target);
    CheckRefused(with({}, size), target);
  }
}

REX_TEST_CASE("A damaged SPIR-V stream is refused with the name of the target",
              "[rexglue][shadergen][cache]") {
  const std::vector<u8> module = MakeModule(1, {kCapabilityShader});
  const std::vector<u8> encoded = Encode(module);
  const u32 size = static_cast<u32>(module.size());
  const std::vector<ShaderCacheEntry> entries = {
      {0x10, rex::xenos::ShaderType::kVertex, 0, 0, 0, size}};
  const auto load = [&entries](const std::vector<u8>& stream, u32 spirv_size) {
    const std::vector<u8> frame = MakeFrame(stream);
    return ShaderCache(entries, CompressedShaderObjects{},
                       CompressedShaderObjects{frame, spirv_size})
        .LoadSPIRV();
  };
  const auto padded = [](std::vector<u8> stream) {
    while (stream.size() % 4 != 0) {
      stream.push_back(0);
    }
    return stream;
  };

  std::vector<u8> good;
  AppendWord(good, static_cast<u32>(encoded.size()));
  good.insert(good.end(), encoded.begin(), encoded.end());
  good = padded(good);
  AppendWord(good, 0);
  REQUIRE(load(good, size));

  std::vector<u8> past_end;
  AppendWord(past_end, static_cast<u32>(encoded.size()) + 64);
  past_end.insert(past_end.end(), encoded.begin(), encoded.end());
  CheckRefused(load(padded(past_end), size), "SPIR-V",
               std::format("has an encoded size of {} for shader 0000000000000010, past the end",
                           encoded.size() + 64)
                   .c_str());

  std::vector<u8> bad_header = good;
  bad_header[4] ^= 0xFF;
  CheckRefused(load(bad_header, size), "SPIR-V");

  std::vector<u8> no_module;
  AppendWord(no_module, 0);
  CheckRefused(load(no_module, size), "SPIR-V");

  std::vector<u8> trailing = good;
  AppendWord(trailing, 0);
  CheckRefused(load(trailing, size), "SPIR-V");

  CheckRefused(load(good, size + 4), "SPIR-V");
}

REX_TEST_CASE("A SPIR-V stream that does not match its entries is refused with the reason",
              "[rexglue][shadergen][cache]") {
  const std::vector<u8> module = MakeModule(1, {kCapabilityShader});
  const std::vector<u8> encoded = Encode(module);
  const u32 size = static_cast<u32>(module.size());
  std::vector<u8> one;
  AppendWord(one, static_cast<u32>(encoded.size()));
  one.insert(one.end(), encoded.begin(), encoded.end());
  while (one.size() % 4 != 0) {
    one.push_back(0);
  }
  AppendWord(one, 0);
  const auto load = [](const std::vector<ShaderCacheEntry>& entries, const std::vector<u8>& stream,
                       u32 spirv_size) {
    const std::vector<u8> frame = MakeFrame(stream);
    return ShaderCache(entries, CompressedShaderObjects{},
                       CompressedShaderObjects{frame, spirv_size})
        .LoadSPIRV();
  };
  const std::vector<ShaderCacheEntry> single = {
      {0x10, rex::xenos::ShaderType::kVertex, 0, 0, 0, size}};
  REQUIRE(load(single, one, size));

  std::vector<u8> oversized = one;
  oversized.resize(oversized.size() + 4096, 0);
  CheckRefused(load(single, oversized, size), "SPIR-V", "more than 1 modules");

  const std::vector<ShaderCacheEntry> two = {
      {0x10, rex::xenos::ShaderType::kVertex, 0, 0, 0, size},
      {0x20, rex::xenos::ShaderType::kPixel, 0, 0, size, size}};
  CheckRefused(load(two, one, size * 2), "SPIR-V",
               "ends before the module of shader 0000000000000020");

  const std::vector<u8> larger = MakeModule(1, {kCapabilityShader, kCapabilityGeometry});
  const std::vector<ShaderCacheEntry> larger_entry = {
      {0x10, rex::xenos::ShaderType::kVertex, 0, 0, 0, static_cast<u32>(larger.size())}};
  CheckRefused(load(larger_entry, one, static_cast<u32>(larger.size())), "SPIR-V",
               std::format("has a module of {} bytes for shader 0000000000000010", size).c_str());

  const std::vector<ShaderCacheEntry> past_size = {
      {0x10, rex::xenos::ShaderType::kVertex, 0, 0, 4, size}};
  CheckRefused(load(past_size, one, size), "SPIR-V",
               std::format("its entries end at {}", size + 4).c_str());
}

namespace {

/** A vertex shader with one object and two pixel shaders with two, of sizes not multiples of 4. */
std::vector<CompiledShader> MakeVariantShaders() {
  std::vector<CompiledShader> shaders = MakeShaders();
  shaders[0].dxil_no_alpha_test = {7, 8, 9};
  shaders[0].spirv_no_alpha_test = MakeNamedModule(1, 3);
  shaders[2].dxil_no_alpha_test = {0x21, 0x22, 0x23, 0x24, 0x25};
  shaders[2].spirv_no_alpha_test = MakeModule(4, {kCapabilityShader});
  return shaders;
}

}  // namespace

REX_TEST_CASE("Shaders with one and two objects read back through both forms of Get",
              "[rexglue][shadergen][cache]") {
  const std::vector<CompiledShader> shaders = MakeVariantShaders();
  const ShaderCacheFiles files = Render(shaders, Both());
  const ShaderCache cache = MakeCache(files);
  auto dxil = cache.LoadDXIL();
  INFO((dxil ? std::string() : dxil.error().message));
  REQUIRE(dxil);
  auto spirv = cache.LoadSPIRV();
  INFO((spirv ? std::string() : spirv.error().message));
  REQUIRE(spirv);
  for (const CompiledShader& shader : shaders) {
    INFO(shader.hash);
    const ShaderCacheEntry* entry = cache.FindEntry(shader.hash);
    REQUIRE(entry != nullptr);
    const bool has_two = !shader.dxil_no_alpha_test.empty();
    CHECK(Equal(dxil->Get(*entry), shader.dxil));
    CHECK(Equal(dxil->Get(*entry, true), shader.dxil));
    CHECK(Equal(dxil->Get(*entry, false), has_two ? shader.dxil_no_alpha_test : shader.dxil));
    CHECK(Equal(spirv->Get(*entry), shader.spirv));
    CHECK(Equal(spirv->Get(*entry, true), shader.spirv));
    CHECK(Equal(spirv->Get(*entry, false), has_two ? shader.spirv_no_alpha_test : shader.spirv));
    CHECK(entry->dxil_no_alpha_test_offset % 4 == 0);
    CHECK(entry->spirv_no_alpha_test_offset % 4 == 0);
    CHECK((entry->dxil_no_alpha_test_size != 0) == has_two);
    CHECK((entry->spirv_no_alpha_test_size != 0) == has_two);
  }
  // In hash order the DXIL objects are 4, then 1 and 5, then 6 and 3 bytes.
  CHECK(files.entries[1].dxil_no_alpha_test_offset == 8);
  CHECK(files.entries[2].dxil_offset == 16);
  CHECK(files.entries[2].dxil_no_alpha_test_offset == 24);
  CHECK(files.dxil_size == 27);
}

REX_TEST_CASE("The Metal libraries read back through both forms of Get",
              "[rexglue][shadergen][cache][metal]") {
  std::vector<CompiledShader> shaders = MakeVariantShaders();
  u8 seed = 1;
  for (CompiledShader& shader : shaders) {
    shader.metal = MakeLibrary(seed, 5 + seed);
    if (!shader.dxil_no_alpha_test.empty()) {
      shader.metal_no_alpha_test = MakeLibrary(static_cast<u8>(seed + 100), 9 + seed);
    }
    seed += 2;
  }
  const std::vector<ShaderTarget> all = {ShaderTarget::kDXIL, ShaderTarget::kSPIRV,
                                         ShaderTarget::kMetal};
  const ShaderCacheFiles files = Render(shaders, all);
  CHECK_FALSE(files.metal.empty());
  CHECK(Mentions(files.source,
                 std::format("constexpr u8 kMetal[{}] = {{\n#embed \"shader_cache_metal.bin\"\n}};",
                             files.metal.size())));
  CHECK(Mentions(files.source,
                 std::format("CompressedShaderObjects{{std::span<const u8>(kMetal, {}), {}}});",
                             files.metal.size(), files.metal_size)));
  CHECK(Mentions(files.source, std::format("Metal bytes: {}\n", files.metal_size)));
  const ShaderCache cache = MakeCache(files);
  auto metal = cache.LoadMetal();
  INFO((metal ? std::string() : metal.error().message));
  REQUIRE(metal);
  auto dxil = cache.LoadDXIL();
  REQUIRE(dxil);
  auto spirv = cache.LoadSPIRV();
  REQUIRE(spirv);
  u32 end = 0;
  for (const ShaderCacheEntry& entry : cache.GetEntries()) {
    INFO(entry.hash);
    const auto shader = std::find_if(shaders.begin(), shaders.end(),
                                     [&](const CompiledShader& s) { return s.hash == entry.hash; });
    REQUIRE(shader != shaders.end());
    const bool has_two = !shader->metal_no_alpha_test.empty();
    CHECK(Equal(metal->Get(entry), shader->metal));
    CHECK(Equal(metal->Get(entry, true), shader->metal));
    CHECK(Equal(metal->Get(entry, false), has_two ? shader->metal_no_alpha_test : shader->metal));
    CHECK((entry.metal_no_alpha_test_size != 0) == has_two);
    // The libraries follow each other in hash order, each at a multiple of 4.
    CHECK(entry.metal_offset == ((end + 3) & ~3u));
    end = entry.metal_offset + entry.metal_size;
    if (has_two) {
      CHECK(entry.metal_no_alpha_test_offset == ((end + 3) & ~3u));
      end = entry.metal_no_alpha_test_offset + entry.metal_no_alpha_test_size;
    }
    // The other targets are the same as without Metal.
    CHECK(Equal(dxil->Get(entry), shader->dxil));
    CHECK(Equal(spirv->Get(entry), shader->spirv));
  }
  CHECK(files.metal_size == end);

  const ShaderCacheFiles without = Render(shaders, Both());
  CHECK(without.dxil == files.dxil);
  CHECK(without.spirv == files.spirv);
  CHECK(without.metal.empty());
  CHECK(Render(shaders, all).metal == files.metal);
}

REX_TEST_CASE("A Metal only build has empty files for the other targets",
              "[rexglue][shadergen][cache][metal]") {
  std::vector<CompiledShader> shaders = MakeVariantShaders();
  for (CompiledShader& shader : shaders) {
    shader.metal = MakeLibrary(static_cast<u8>(shader.hash), 12);
  }
  const ShaderCacheFiles files = Render(shaders, {ShaderTarget::kMetal});
  CHECK(files.dxil.empty());
  CHECK(files.spirv.empty());
  CHECK(files.dxil_size == 0);
  CHECK(files.spirv_size == 0);
  CHECK(files.metal_size == 36);
  CHECK(Mentions(files.source, "constexpr u8 kDXIL[1] = {0};"));
  CHECK(Mentions(files.source, "constexpr u8 kSPIRV[1] = {0};"));
  CHECK(
      Mentions(files.source, "{0x0000000000000010, rex::xenos::ShaderType::kVertex, 0, 0, 0, 0, "));
  const ShaderCache cache = MakeCache(files);
  auto metal = cache.LoadMetal();
  REQUIRE(metal);
  auto dxil = cache.LoadDXIL();
  REQUIRE(dxil);
  auto spirv = cache.LoadSPIRV();
  REQUIRE(spirv);
  for (const ShaderCacheEntry& entry : cache.GetEntries()) {
    CHECK(metal->Get(entry).size() == 12);
    CHECK(metal->Get(entry, false).size() == 12);
    CHECK(dxil->Get(entry).empty());
    CHECK(spirv->Get(entry).empty());
  }

  // A cache built without Metal loads no libraries.
  const ShaderCacheFiles other = Render(shaders, Both());
  CHECK(other.metal.empty());
  CHECK(Mentions(other.source, "constexpr u8 kMetal[1] = {0};"));
  CHECK_FALSE(Mentions(other.source, "shader_cache_metal.bin"));
  const ShaderCache other_cache = MakeCache(other);
  auto none = other_cache.LoadMetal();
  REQUIRE(none);
  CHECK(none->Get(*other_cache.FindEntry(0x10)).empty());
}

REX_TEST_CASE("A damaged Metal frame or a wrong size is refused with the name of the target",
              "[rexglue][shadergen][cache][metal]") {
  std::vector<CompiledShader> shaders = MakeVariantShaders();
  for (CompiledShader& shader : shaders) {
    shader.metal = MakeLibrary(static_cast<u8>(shader.hash), 40);
  }
  const ShaderCacheFiles files = Render(shaders, {ShaderTarget::kMetal});
  const auto with = [&](const std::vector<u8>& changed, u32 changed_size) {
    return ShaderCache(files.entries, {}, {}, CompressedShaderObjects{changed, changed_size})
        .LoadMetal();
  };
  REQUIRE(with(files.metal, files.metal_size));
  for (const size_t at : {size_t{5}, files.metal.size() / 2, files.metal.size() - 1}) {
    INFO(at);
    std::vector<u8> flipped = files.metal;
    flipped[at] ^= 0x5A;
    CheckRefused(with(flipped, files.metal_size), "Metal");
  }
  CheckRefused(with(std::vector<u8>(files.metal.begin(), files.metal.end() - 5), files.metal_size),
               "Metal");
  CheckRefused(with(files.metal, files.metal_size + 1), "Metal", "its entries end at");
  CheckRefused(with({}, files.metal_size), "Metal");

  // An entry that ends past the size of the target is refused.
  std::vector<ShaderCacheEntry> entries = files.entries;
  entries.back().metal_size += 4;
  CheckRefused(ShaderCache(entries, {}, {}, CompressedShaderObjects{files.metal, files.metal_size})
                   .LoadMetal(),
               "Metal", "its entries end at");
}

REX_TEST_CASE("A DXIL only build holds the objects without the alpha test",
              "[rexglue][shadergen][cache]") {
  const std::vector<CompiledShader> shaders = MakeVariantShaders();
  const ShaderCacheFiles files = Render(shaders, {ShaderTarget::kDXIL});
  CHECK(files.spirv.empty());
  CHECK(files.spirv_size == 0);
  const ShaderCache cache = MakeCache(files);
  auto dxil = cache.LoadDXIL();
  REQUIRE(dxil);
  auto spirv = cache.LoadSPIRV();
  REQUIRE(spirv);
  const ShaderCacheEntry& entry = *cache.FindEntry(0x30);
  CHECK(entry.spirv_no_alpha_test_size == 0);
  CHECK(Equal(dxil->Get(entry, false), shaders[0].dxil_no_alpha_test));
  CHECK(spirv->Get(entry, false).empty());
}

REX_TEST_CASE("An object without the alpha test outside the objects is refused or reads empty",
              "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeVariantShaders(), Both());
  const ShaderCache cache = MakeCache(files);
  auto dxil = cache.LoadDXIL();
  REQUIRE(dxil);
  auto spirv = cache.LoadSPIRV();
  REQUIRE(spirv);
  ShaderCacheEntry outside = files.entries.back();
  outside.dxil_no_alpha_test_offset = files.dxil_size - 2;
  outside.spirv_no_alpha_test_offset = files.spirv_size;
  CHECK(dxil->Get(outside, false).empty());
  CHECK(spirv->Get(outside, false).empty());
  outside.dxil_no_alpha_test_offset = 0xFFFFFFFF;
  CHECK(dxil->Get(outside, false).empty());

  std::vector<ShaderCacheEntry> entries = files.entries;
  entries.back().dxil_no_alpha_test_size += 1;
  CheckRefused(ShaderCache(entries, CompressedShaderObjects{files.dxil, files.dxil_size},
                           CompressedShaderObjects{})
                   .LoadDXIL(),
               "DXIL", std::format("its entries end at {}", files.dxil_size + 1).c_str());
}

REX_TEST_CASE("A damaged module without the alpha test is refused with the reason",
              "[rexglue][shadergen][cache]") {
  const std::vector<u8> module = MakeModule(1, {kCapabilityShader});
  const std::vector<u8> encoded = Encode(module);
  const u32 size = static_cast<u32>(module.size());
  std::vector<u8> first;
  AppendWord(first, static_cast<u32>(encoded.size()));
  first.insert(first.end(), encoded.begin(), encoded.end());
  while (first.size() % 4 != 0) {
    first.push_back(0);
  }
  const u32 second_offset = (size + 3) & ~u32{3};
  const std::vector<ShaderCacheEntry> entries = {
      {0x10, rex::xenos::ShaderType::kPixel, 0, 0, 0, size, 0, 0, 0, second_offset, size}};
  const auto load = [&](const std::vector<u8>& stream) {
    const std::vector<u8> frame = MakeFrame(stream);
    return ShaderCache(entries, CompressedShaderObjects{},
                       CompressedShaderObjects{frame, second_offset + size})
        .LoadSPIRV();
  };
  const std::string shader = "shader 0000000000000010 without the alpha test";

  std::vector<u8> good = first;
  good.insert(good.end(), first.begin(), first.end());
  REQUIRE(load(good));

  CheckRefused(load(first), "SPIR-V", ("ends before the module of " + shader).c_str());

  std::vector<u8> no_module = first;
  AppendWord(no_module, 0);
  CheckRefused(load(no_module), "SPIR-V", ("has no module for " + shader).c_str());

  std::vector<u8> past_end = first;
  AppendWord(past_end, static_cast<u32>(encoded.size()) + 64);
  past_end.insert(past_end.end(), encoded.begin(), encoded.end());
  CheckRefused(
      load(past_end), "SPIR-V",
      std::format("has an encoded size of {} for {}, past the end", encoded.size() + 64, shader)
          .c_str());

  std::vector<u8> bad_header = good;
  bad_header[first.size() + 4] ^= 0xFF;
  CheckRefused(load(bad_header), "SPIR-V", shader.c_str());

  const std::vector<u8> larger = Encode(MakeModule(1, {kCapabilityShader, kCapabilityGeometry}));
  std::vector<u8> mismatched = first;
  AppendWord(mismatched, static_cast<u32>(larger.size()));
  mismatched.insert(mismatched.end(), larger.begin(), larger.end());
  while (mismatched.size() % 4 != 0) {
    mismatched.push_back(0);
  }
  CheckRefused(load(mismatched), "SPIR-V", ("bytes for " + shader).c_str());
}

REX_TEST_CASE("A DXIL entry that ends past the size of the target is refused",
              "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeShaders(), Both());
  std::vector<ShaderCacheEntry> entries = files.entries;
  entries.back().dxil_size += 1;
  CheckRefused(ShaderCache(entries, CompressedShaderObjects{files.dxil, files.dxil_size},
                           CompressedShaderObjects{})
                   .LoadDXIL(),
               "DXIL", std::format("its entries end at {}", files.dxil_size + 1).c_str());
}

REX_TEST_CASE("A SPIR-V module that smol-v cannot encode is refused with the hash of its shader",
              "[rexglue][shadergen][cache]") {
  std::vector<u8> bad_magic = MakeModule(1, {kCapabilityShader});
  bad_magic[0] ^= 0xFF;
  const std::vector<u8> six_bytes = {0x03, 0x02, 0x23, 0x07, 0x00, 0x00};
  for (const std::vector<u8>& module : {bad_magic, six_bytes}) {
    INFO(module.size());
    std::vector<CompiledShader> shaders = MakeShaders();
    shaders[1].spirv = module;
    const auto files = rexglue::cli::RenderShaderCache(shaders, Both());
    REQUIRE_FALSE(files);
    INFO(files.error().message);
    CHECK(files.error().category == rex::ErrorCategory::kFormat);
    CHECK(Mentions(files.error().message, "shader 0000000000000010: "));
  }
}

REX_TEST_CASE("A moved-from set of objects returns no objects", "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeShaders(), Both());
  const ShaderCache cache = MakeCache(files);
  auto loaded = cache.LoadSPIRV();
  REQUIRE(loaded);
  const ShaderCacheEntry& entry = files.entries[0];
  REQUIRE_FALSE(loaded->Get(entry).empty());

  rex::xenos::ShaderObjects taken(std::move(*loaded));
  CHECK(Equal(taken.Get(entry), MakeShaders()[1].spirv));
  // NOLINTNEXTLINE(bugprone-use-after-move): the moved-from state is under test
  CHECK(loaded->Get(entry).empty());

  rex::xenos::ShaderObjects assigned;
  assigned = std::move(taken);
  CHECK(Equal(assigned.Get(entry), MakeShaders()[1].spirv));
  // NOLINTNEXTLINE(bugprone-use-after-move): the moved-from state is under test
  CHECK(taken.Get(entry).empty());
}

REX_TEST_CASE("An entry whose range is outside the objects reads empty",
              "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeShaders(), Both());
  const ShaderCache cache = MakeCache(files);
  auto dxil = cache.LoadDXIL();
  REQUIRE(dxil);
  auto spirv = cache.LoadSPIRV();
  REQUIRE(spirv);
  ShaderCacheEntry outside = files.entries[0];
  outside.dxil_offset = files.dxil_size - 2;
  outside.spirv_offset = files.spirv_size;
  CHECK(dxil->Get(outside).empty());
  CHECK(spirv->Get(outside).empty());
  outside.dxil_offset = 0xFFFFFFFF;
  CHECK(dxil->Get(outside).empty());
  CHECK(rex::xenos::ShaderObjects().Get(files.entries[0]).empty());
}

REX_TEST_CASE("Near identical modules compress below the sum of their sizes",
              "[rexglue][shadergen][cache]") {
  std::vector<CompiledShader> shaders;
  size_t total = 0;
  for (u32 i = 0; i < 20; ++i) {
    shaders.push_back(
        MakeShader(0x100 + i, ShaderContainerType::kPixel, {1, 2, 3, 4}, MakeNamedModule(i, 24)));
    total += shaders.back().spirv.size();
  }
  const ShaderCacheFiles files = Render(shaders, {ShaderTarget::kSPIRV});
  INFO(files.spirv.size());
  INFO(total);
  CHECK(files.spirv_size == total);
  CHECK(files.spirv.size() < total);
}

REX_TEST_CASE("Two threads load the same target into two objects", "[rexglue][shadergen][cache]") {
  const ShaderCacheFiles files = Render(MakeShaders(), Both());
  const ShaderCache cache = MakeCache(files);
  rex::Result<rex::xenos::ShaderObjects> first;
  rex::Result<rex::xenos::ShaderObjects> second;
  {
    std::jthread one([&] { first = cache.LoadSPIRV(); });
    std::jthread two([&] { second = cache.LoadSPIRV(); });
  }
  REQUIRE(first);
  REQUIRE(second);
  for (const ShaderCacheEntry& entry : files.entries) {
    CHECK(first->Get(entry).data() != second->Get(entry).data());
    CHECK(std::ranges::equal(first->Get(entry), second->Get(entry)));
  }
}

REX_TEST_CASE("The cache view finds a shader by hash", "[rexglue][shadergen][cache]") {
  static constexpr ShaderCacheEntry kEntries[] = {
      {0x10, rex::xenos::ShaderType::kVertex, 0, 4, 0, 4},
      {0x20, rex::xenos::ShaderType::kPixel, 4, 1, 4, 4},
      {0x40, rex::xenos::ShaderType::kPixel, 0, 0, 0, 0},
  };
  static constexpr ShaderCache kCache(kEntries, CompressedShaderObjects{},
                                      CompressedShaderObjects{});

  CHECK(kCache.GetEntries().size() == 3);
  const ShaderCacheEntry* found = kCache.FindEntry(0x20);
  REQUIRE(found != nullptr);
  CHECK(found->dxil_size == 1);
  CHECK(kCache.FindEntry(0x10) == &kEntries[0]);
  CHECK(kCache.FindEntry(0x40) == &kEntries[2]);
  CHECK(kCache.FindEntry(0x05) == nullptr);
  CHECK(kCache.FindEntry(0x30) == nullptr);
  CHECK(kCache.FindEntry(0x50) == nullptr);
}

REX_TEST_CASE("The generated source holds the shader layout and marks geometry shaders",
              "[rexglue][shadergen][cache]") {
  std::vector<CompiledShader> shaders = MakeShaders();
  shaders.front().is_geometry_shader = true;
  const rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeXD3DLayout();
  auto files = rexglue::cli::RenderShaderCache(shaders, Both(), &layout);
  REQUIRE(files);
  CHECK_FALSE(files->entries.front().is_geometry_shader);
  CHECK(files->entries.back().is_geometry_shader);
  CHECK(Mentions(files->source, "{\"g_AlphaToCoverage\", 2408, 4},"));
  CHECK(Mentions(files->source, "constexpr rex::xenos::ShaderVertexInput kInputs[16] = {"));
  CHECK(Mentions(files->source,
                 "constexpr rex::xenos::ShaderLayout kLayout = {kConstants, kInputs, 2528, 32, 10, "
                 "true, 0x0};"));
  CHECK(Mentions(files->source, ", kLayout);"));
}

REX_TEST_CASE("A shader cache returns the layout it was made with", "[rexglue][shadergen][cache]") {
  static constexpr rex::xenos::ShaderLayoutConstant kConstants[] = {{"g_PointSize", 16, 4}};
  const rex::xenos::ShaderLayout layout{kConstants, {}, 32, 32, 10};
  const ShaderCache cache({}, CompressedShaderObjects{}, CompressedShaderObjects{},
                          CompressedShaderObjects{}, layout);
  CHECK(cache.GetLayout().constants.size() == 1);
  CHECK(cache.GetLayout().shared_constants_size == 32);
  CHECK(cache.GetLayout().constant_register_space == 10);
}
