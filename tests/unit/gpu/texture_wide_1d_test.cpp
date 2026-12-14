/**
 * @file        tests/unit/gpu/texture_wide_1d_test.cpp
 * @brief       1D textures wider than 8192 texels, loaded into rows of 8192 texels.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <bit>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/texture.h>
#include <rex/xenos/ucode.h>

#include <SPIRV/GLSL.std.450.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/xenos_settings.h"
#include "shader_translate_fixture.h"
#include "test_memory.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::test::FakeTitleContext;
using rex::test::SetTextureFetch;
using rex::test::TestSharedMemory;
using rex::test::TestTextureCache;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr u32 kAddress = 0x01000000;
constexpr u32 kRowTexels = rex::xenos::kTexture2DCubeMaxWidthHeight;
/** Bytes of a row of 8_8_8_8 texels. */
constexpr u32 kRowBytes = kRowTexels * 4;

/** A linear 1D 8_8_8_8 texture with one level. */
rex::xenos::TextureFetch MakeTextureFetch1D(u32 address, u32 width) {
  rex::xenos::TextureFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kTexture;
  fetch.format = rex::xenos::TextureFormat::k_8_8_8_8;
  fetch.endianness = rex::xenos::Endian::k8in32;
  fetch.base_address = address >> 12;
  fetch.size_1d.width = width - 1;
  fetch.dimension = rex::xenos::DataDimension::k1D;
  fetch.swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  return fetch;
}

TestTextureCache::TextureKey KeyOf(const TestTextureCache& cache,
                                   const rex::xenos::TextureFetch& fetch) {
  TestTextureCache::TextureKey key;
  cache.GetTextureKeyFromFetchConstant(fetch, key, nullptr);
  return key;
}

void WriteFromCpu(TestSharedMemory& shared, u32 address, u32 length) {
  auto lock = shared.AcquireLock();
  shared.OnPhysicalWrite({address, length}, true);
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture is ignored unless the backend fetches its rows",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);

  CHECK(!KeyOf(cache, MakeTextureFetch1D(kAddress, kRowTexels + 1)).is_valid);
  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, kRowTexels)).is_valid);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture is keyed as rows of 8192 texels",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  const TestTextureCache::TextureKey key = KeyOf(cache, MakeTextureFetch1D(kAddress, 20000));
  REQUIRE(key.is_valid);
  CHECK(key.dimension == rex::xenos::DataDimension::k1D);
  CHECK(key.base_page == kAddress >> 12);
  CHECK(key.GetWidth() == kRowTexels);
  CHECK(key.GetHeight() == 3);
  CHECK(key.GetDepthOrArraySize() == 1);
  CHECK(key.pitch == kRowTexels >> 5);
  CHECK(key.mip_max_level == 0);
  CHECK(key.mip_page == 0);
  CHECK(!key.tiled);

  const rex::xenos::GuestTextureLayout layout = key.GetGuestLayout();
  CHECK(layout.base.row_pitch_bytes == kRowBytes);
  CHECK(layout.base.x_extent_blocks == kRowTexels);
  CHECK(layout.base.y_extent_blocks == 3);
  CHECK(layout.base.level_data_extent_bytes == 3 * kRowBytes);
  CHECK(layout.mips_total_extent_bytes == 0);

  const rex::gpu::TextureHostExtent host_extent = cache.GetHostExtent(key);
  CHECK(host_extent.width == kRowTexels);
  CHECK(host_extent.height == 3);
  CHECK(host_extent.depth_or_array_size == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture has a row for every started 8192 texels",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  const TestTextureCache::TextureKey narrow = KeyOf(cache, MakeTextureFetch1D(kAddress, 8192));
  REQUIRE(narrow.is_valid);
  CHECK(narrow.GetWidth() == kRowTexels);
  CHECK(narrow.GetHeight() == 1);
  CHECK(narrow.GetGuestLayout().base.level_data_extent_bytes == kRowBytes);

  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, 8193)).GetHeight() == 2);
  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, 16384)).GetHeight() == 2);
  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, 16385)).GetHeight() == 3);
  // 786432 texels need 96 rows.
  CHECK(KeyOf(cache, MakeTextureFetch1D(kAddress, 786432)).GetHeight() == 96);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture loads at most kTexture1DWideMaxRows rows",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  const TestTextureCache::TextureKey key =
      KeyOf(cache, MakeTextureFetch1D(kAddress, rex::xenos::kTexture1DMaxWidth));
  REQUIRE(key.is_valid);
  CHECK(key.GetWidth() == kRowTexels);
  CHECK(key.GetHeight() == rex::xenos::kTexture1DWideMaxRows);
  CHECK(key.GetGuestLayout().base.level_data_extent_bytes ==
        rex::xenos::kTexture1DWideMaxRows * kRowBytes);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture drops its mips", "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  rex::xenos::TextureFetch fetch = MakeTextureFetch1D(kAddress, 20000);
  fetch.mip_address = (kAddress + 0x100000) >> 12;
  fetch.mip_max_level = 4;
  const TestTextureCache::TextureKey key = KeyOf(cache, fetch);
  REQUIRE(key.is_valid);
  CHECK(key.mip_max_level == 0);
  CHECK(key.mip_page == 0);
  CHECK(key.GetHeight() == 3);

  // The mip page alone gives no base level to load into the rows.
  fetch.base_address = 0;
  CHECK(!KeyOf(cache, fetch).is_valid);
}

REX_TEST_CASE_METHOD(Fixture, "A wide 1D texture of blocks taller than a texel is ignored",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  rex::xenos::TextureFetch fetch = MakeTextureFetch1D(kAddress, 20000);
  fetch.format = rex::xenos::TextureFormat::k_DXT1;
  CHECK(!KeyOf(cache, fetch).is_valid);
  // 2x1 blocks still fit rows of 8192 texels.
  fetch.format = rex::xenos::TextureFormat::k_Y1_Cr_Y0_Cb_REP;
  CHECK(KeyOf(cache, fetch).GetHeight() == 3);
}

REX_TEST_CASE_METHOD(Fixture, "A bound wide 1D texture loads all its rows once",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  shared.record = true;
  rex::xenos::RegisterFile registers;
  SetTextureFetch(registers, 0, MakeTextureFetch1D(kAddress, 20000));
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  cache.RequestTextures(1);
  CHECK(cache.loads == 1);
  CHECK(cache.load_bytes == rex::u64{3} * kRowBytes);
  const TestTextureCache::Texture* texture = cache.BoundTexture(0);
  REQUIRE(texture != nullptr);
  CHECK(texture->GetKey().GetHeight() == 3);
  CHECK(texture->GetGuestBaseSize() == 3 * kRowBytes);
  REQUIRE(shared.uploads == 1);
  REQUIRE(!shared.recorded.empty());
  const u32 page_size_log2 = shared.PageSizeLog2();
  CHECK(shared.recorded.front().first == kAddress >> page_size_log2);
  CHECK(shared.pages << page_size_log2 >= rex::u64{3} * kRowBytes);

  cache.RequestTextures(1);
  CHECK(cache.loads == 1);
  CHECK(shared.uploads == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A CPU write to the last row of a wide 1D texture reloads it",
                     "[gpu][texture_cache]") {
  XenosOwner settings;
  FakeTitleContext title(rex::test::GetTestMemory());
  TestSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  SetTextureFetch(registers, 0, MakeTextureFetch1D(kAddress, 20000));
  TestTextureCache cache(registers, settings, shared);
  cache.wide_1d_texture_supported = true;

  cache.RequestTextures(1);
  REQUIRE(cache.loads == 1);
  const TestTextureCache::Texture* texture = cache.BoundTexture(0);

  // The last texel, in the third row.
  WriteFromCpu(shared, kAddress + 4 * (20000 - 1), 4);
  cache.RequestTextures(1);
  CHECK(cache.loads == 2);
  CHECK(cache.BoundTexture(0) == texture);
}

namespace {

/** The words of the tfetch of BuildPixelUcode(1, 1), after its one control flow pair. */
constexpr size_t kTextureFetchWord = 3;

/** BuildPixelUcode(1, 1) with its tfetch made 1D. */
std::vector<u32> BuildPixelUcode1D() {
  std::vector<u32> ucode = rex::test::BuildPixelUcode(1, 1);
  ucode[kTextureFetchWord + 2] = (ucode[kTextureFetchWord + 2] & ~(u32{0b11} << 14)) |
                                 (std::to_underlying(rex::xenos::FetchOpDimension::k1D) << 14);
  return ucode;
}

/** The instructions of a SPIR-V module of the opcodes the tests look at, by result id. */
struct SPIRVInstructions {
  struct Instruction {
    u32 opcode;
    /** From the result type and the result id. */
    std::vector<u32> operands;
  };
  std::unordered_map<u32, u32> constants;
  std::unordered_map<u32, Instruction> results;

  explicit SPIRVInstructions(const std::vector<u32>& words) {
    for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
      const u32 opcode = words[i] & 0xFFFF;
      const u32 count = words[i] >> 16;
      if (opcode == spv::OpConstant && count == 4) {
        constants[words[i + 2]] = words[i + 3];
      } else if (count >= 3 && IsRecorded(opcode)) {
        results[words[i + 2]] = {opcode,
                                 {words.begin() + static_cast<std::ptrdiff_t>(i + 1),
                                  words.begin() + static_cast<std::ptrdiff_t>(i + count)}};
      }
    }
  }

  /** Opcodes with a result type and a result id. */
  static bool IsRecorded(u32 opcode) {
    switch (static_cast<spv::Op>(opcode)) {
      case spv::OpBitFieldUExtract:
      case spv::OpDPdxCoarse:
      case spv::OpExtInst:
      case spv::OpFMul:
      case spv::OpPhi:
      case spv::OpSelect:
      case spv::OpUGreaterThan:
        return true;
      default:
        return false;
    }
  }

  bool IsConstant(u32 id, u32 bits) const {
    const auto it = constants.find(id);
    return it != constants.end() && it->second == bits;
  }
  bool Is(u32 id, spv::Op opcode) const {
    const auto it = results.find(id);
    return it != results.end() && it->second.opcode == static_cast<u32>(opcode);
  }
  /** Counts the instructions of the opcode that pred accepts the operands of. */
  template <typename Pred>
  size_t Count(spv::Op opcode, Pred&& pred) const {
    size_t count = 0;
    for (const auto& [id, instruction] : results) {
      if (instruction.opcode == static_cast<u32>(opcode) && pred(instruction.operands)) {
        ++count;
      }
    }
    return count;
  }
};

constexpr u32 kFloatOne = 0x3F800000;
constexpr u32 kFloatRowReciprocal = std::bit_cast<u32>(1.0f / 8192.0f);

/** Comparisons of a fetch constant width with the widest 2D texture. */
size_t WideComparisons(const SPIRVInstructions& spirv) {
  return spirv.Count(spv::OpUGreaterThan, [&](const std::vector<u32>& operands) {
    return spirv.IsConstant(operands[3], rex::xenos::kTexture2DCubeMaxWidthHeight - 1);
  });
}

}  // namespace

REX_TEST_CASE("A 1D fetch checks for a wide 1D texture by its dimension and width",
              "[gpu][shader]") {
  const SPIRVInstructions spirv(rex::test::TranslateSPIRV(BuildPixelUcode1D()));
  CHECK(WideComparisons(spirv) == 1);
  // The data dimension, bits 9 and 10 of word 5.
  CHECK(spirv.Count(spv::OpBitFieldUExtract, [&](const std::vector<u32>& operands) {
    return spirv.IsConstant(operands[3], 9) && spirv.IsConstant(operands[4], 2);
  }) == 1);
  // The rows, up to the most the texture cache loads.
  CHECK(spirv.Count(spv::OpExtInst, [&](const std::vector<u32>& operands) {
    return operands[3] == GLSLstd450UMin &&
           spirv.IsConstant(operands[5], rex::xenos::kTexture1DWideMaxRows);
  }) == 1);

  const SPIRVInstructions spirv_2d(rex::test::TranslateSPIRV(rex::test::BuildPixelUcode(1, 1)));
  CHECK(WideComparisons(spirv_2d) == 0);
}

REX_TEST_CASE("1D fetch gradients come from the 1D coordinate and grow only for a wide texture",
              "[gpu][shader]") {
  const SPIRVInstructions spirv(rex::test::TranslateSPIRV(BuildPixelUcode1D()));
  CHECK(spirv.Count(spv::OpDPdxCoarse, [](const std::vector<u32>&) { return true; }) == 1);
  CHECK(spirv.Count(spv::OpDPdxCoarse, [&](const std::vector<u32>& operands) {
    return spirv.Is(operands[2], spv::OpPhi);
  }) == 0);
  // The width over a row's for a wide texture, 1 otherwise.
  CHECK(spirv.Count(spv::OpSelect, [&](const std::vector<u32>& operands) {
    const auto wide = spirv.results.find(operands[3]);
    return spirv.IsConstant(operands[4], kFloatOne) && wide != spirv.results.end() &&
           wide->second.opcode == spv::OpFMul &&
           spirv.IsConstant(wide->second.operands[3], kFloatRowReciprocal);
  }) == 1);
}

REX_TEST_CASE("Every kind of 1D fetch translates with the wide 1D path", "[gpu][shader]") {
  struct Variant {
    u32 opcode;
    bool unnormalized;
    bool register_lod;
    bool register_gradients;
    u32 offset_x_halves;
  };
  constexpr u32 kTextureFetch = std::to_underlying(rex::xenos::ucode::FetchOpcode::kTextureFetch);
  constexpr u32 kComputedLOD =
      std::to_underlying(rex::xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
  const Variant variants[] = {
      {kTextureFetch, false, false, false, 0}, {kTextureFetch, true, false, false, 0},
      {kTextureFetch, true, true, false, 0},   {kTextureFetch, false, false, true, 0},
      {kTextureFetch, true, false, true, 3},   {kComputedLOD, false, false, false, 0},
      {kComputedLOD, true, false, false, 0},
  };
  for (const Variant& variant : variants) {
    std::vector<u32> ucode = BuildPixelUcode1D();
    ucode[kTextureFetchWord] = (ucode[kTextureFetchWord] & ~u32{0b11111}) | variant.opcode |
                               (u32{variant.unnormalized} << 25);
    if (variant.register_lod) {
      // Register LOD in place of the computed one.
      ucode[kTextureFetchWord + 1] =
          (ucode[kTextureFetchWord + 1] & ~(u32{1} << 28)) | (u32{1} << 29);
    }
    ucode[kTextureFetchWord + 2] |=
        u32{variant.register_gradients} | ((variant.offset_x_halves & 0b11111) << 16);
    const SPIRVInstructions spirv(rex::test::TranslateSPIRV(ucode));
    CHECK(WideComparisons(spirv) == 1);
  }
}
