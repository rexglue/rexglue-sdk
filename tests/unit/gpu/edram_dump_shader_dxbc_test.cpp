/**
 * @file        tests/unit/gpu/edram_dump_shader_dxbc_test.cpp
 * @brief       DXBC containers of the EDRAM dump and direct resolve compute shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/render_target/edram_dump_shader.h"
#include "gpu/xenos/pipeline/render_target/edram_dump_shader_dxbc.h"
#include "thirdparty/dxbc/DXBCChecksum.h"

namespace {

using rex::u32;
using rex::u8;
using rex::gpu::BuildEDRAMDumpShaderDXBC;
using rex::gpu::EDRAMDumpShaderDXBCOptions;
using rex::gpu::EDRAMDumpShaderKey;
using Opcode = rex::gpu::dxbc::Opcode;
namespace xenos = rex::xenos;

constexpr xenos::ColorRenderTargetFormat kColorFormats[] = {
    xenos::ColorRenderTargetFormat::k_8_8_8_8,
    xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
    xenos::ColorRenderTargetFormat::k_2_10_10_10,
    xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT,
    xenos::ColorRenderTargetFormat::k_16_16,
    xenos::ColorRenderTargetFormat::k_16_16_16_16,
    xenos::ColorRenderTargetFormat::k_16_16_FLOAT,
    xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT,
    xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10,
    xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16,
    xenos::ColorRenderTargetFormat::k_32_FLOAT,
    xenos::ColorRenderTargetFormat::k_32_32_FLOAT,
};

constexpr xenos::MSAASamples kSampleCounts[] = {
    xenos::MSAASamples::k1X,
    xenos::MSAASamples::k2X,
    xenos::MSAASamples::k4X,
};

/** Whether the D3D12 render target cache reads the format through an integer view. */
bool IsSourceUint(xenos::ColorRenderTargetFormat format) {
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      return true;
    default:
      return false;
  }
}

/** Every key the dumps support, color and depth, at every sample count. */
std::vector<std::pair<EDRAMDumpShaderKey, EDRAMDumpShaderDXBCOptions>> AllKeys(bool direct) {
  std::vector<std::pair<EDRAMDumpShaderKey, EDRAMDumpShaderDXBCOptions>> keys;
  for (xenos::MSAASamples msaa : kSampleCounts) {
    for (xenos::ColorRenderTargetFormat format : kColorFormats) {
      EDRAMDumpShaderKey key;
      key.msaa_samples = msaa;
      key.resource_format = static_cast<u32>(format);
      key.direct_resolve = direct;
      EDRAMDumpShaderDXBCOptions options;
      options.source_is_uint = IsSourceUint(format);
      keys.emplace_back(key, options);
    }
    for (u32 format = 0; format <= 1; ++format) {
      EDRAMDumpShaderKey key;
      key.msaa_samples = msaa;
      key.resource_format = format;
      key.is_depth = 1;
      key.direct_resolve = direct;
      EDRAMDumpShaderDXBCOptions options;
      options.depth_float24_round = format == 1;
      keys.emplace_back(key, options);
    }
  }
  return keys;
}

std::span<const u8> Bytes(const std::vector<u32>& shader) {
  return {reinterpret_cast<const u8*>(shader.data()), shader.size() * sizeof(u32)};
}

/** Checks the container and returns its shader code walk. */
rex::test::DXBCShaderStats CheckContainer(std::vector<u32> shader) {
  REQUIRE(shader.size() > sizeof(rex::gpu::dxbc::ContainerHeader) / sizeof(u32));
  auto& header = *reinterpret_cast<rex::gpu::dxbc::ContainerHeader*>(shader.data());
  CHECK(header.size_bytes == shader.size() * sizeof(u32));
  u32 hash[4];
  std::memcpy(hash, header.hash, sizeof(hash));
  CalculateDXBCChecksum(reinterpret_cast<unsigned char*>(shader.data()),
                        static_cast<unsigned int>(shader.size() * sizeof(u32)), header.hash);
  CHECK(std::memcmp(hash, header.hash, sizeof(hash)) == 0);
  rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(Bytes(shader));
  REQUIRE(stats.found);
  // Every instruction is walked, so the lengths of the tokens add up.
  CHECK(stats.walked_dwords == stats.length_dwords);
  return stats;
}

/** The operands of the first instruction with the opcode. */
std::vector<u32> FirstOperands(const rex::test::DXBCShaderStats& stats, Opcode opcode) {
  size_t index = rex::test::FirstIndexOf(stats, {opcode});
  REQUIRE(index != SIZE_MAX);
  u32 offset = stats.offsets[index];
  u32 length = (stats.code[offset] >> 24) & 0x7F;
  return {stats.code.begin() + offset + 1, stats.code.begin() + offset + length};
}

}  // namespace

TEST_CASE("DXBC EDRAM dump shader is a whole container for every key", "[gpu][edram_dump][dxbc]") {
  for (const auto& [key, options] : AllKeys(false)) {
    INFO("key " << key.key);
    std::vector<u32> shader;
    REQUIRE(BuildEDRAMDumpShaderDXBC(key, options, shader));
    rex::test::DXBCShaderStats stats = CheckContainer(shader);
    CHECK(FirstOperands(stats, Opcode::kDclThreadGroup) == std::vector<u32>{40, 16, 1});
    CHECK(rex::test::CountOpcode(stats, Opcode::kDclConstantBuffer) == 2);
    CHECK(rex::test::CountOpcode(stats, Opcode::kStoreUAVTyped) == 1);
    CHECK(rex::test::CountOpcode(stats, Opcode::kLd) +
              rex::test::CountOpcode(stats, Opcode::kLdMS) ==
          1u + key.is_depth);
  }
}

TEST_CASE("DXBC dumps of native render targets fill each guest pixel of the scaled layout",
          "[gpu][edram_dump][resolution_scale][dxbc]") {
  for (const auto& [unscaled_key, unscaled_options] : AllKeys(false)) {
    INFO("key " << unscaled_key.key);
    std::vector<u32> unscaled;
    REQUIRE(BuildEDRAMDumpShaderDXBC(unscaled_key, unscaled_options, unscaled));
    EDRAMDumpShaderDXBCOptions options = unscaled_options;
    options.resolution_scale_x = 3;
    options.resolution_scale_y = 2;
    EDRAMDumpShaderKey key = unscaled_key;
    std::vector<u32> scaled;
    REQUIRE(BuildEDRAMDumpShaderDXBC(key, options, scaled));
    key.source_scale_native = 1;
    std::vector<u32> native;
    REQUIRE(BuildEDRAMDumpShaderDXBC(key, options, native));
    // The source pixel divided by the scale, after the tiles.
    CHECK(rex::test::CountOpcode(CheckContainer(native), Opcode::kUDiv) ==
          rex::test::CountOpcode(CheckContainer(scaled), Opcode::kUDiv) + 1);
    // Nothing to divide at 1x.
    std::vector<u32> native_unscaled;
    REQUIRE(BuildEDRAMDumpShaderDXBC(key, unscaled_options, native_unscaled));
    CHECK(native_unscaled == unscaled);
    // The 1x layout is the one without scaling.
    key.native_layout = 1;
    REQUIRE(BuildEDRAMDumpShaderDXBC(key, options, native));
    CHECK(native == unscaled);
  }
}

TEST_CASE("Only native render target DXBC dumps take the 1x layout, and no direct resolve does",
          "[gpu][edram_dump][resolution_scale][dxbc]") {
  EDRAMDumpShaderDXBCOptions options;
  options.resolution_scale_x = 2;
  options.resolution_scale_y = 2;
  EDRAMDumpShaderKey key;
  std::vector<u32> shader;
  key.native_layout = 1;
  CHECK_FALSE(BuildEDRAMDumpShaderDXBC(key, options, shader));
  key.source_scale_native = 1;
  CHECK(BuildEDRAMDumpShaderDXBC(key, options, shader));
  key.direct_resolve = 1;
  CHECK_FALSE(BuildEDRAMDumpShaderDXBC(key, options, shader));
  key.native_layout = 0;
  CHECK_FALSE(BuildEDRAMDumpShaderDXBC(key, options, shader));
  key.source_scale_native = 0;
  CHECK(BuildEDRAMDumpShaderDXBC(key, options, shader));
}

TEST_CASE("DXBC EDRAM dump shader reads the source next period bit", "[gpu][edram_dump][dxbc]") {
  constexpr u32 kNextPeriodShift = xenos::kEDRAMBaseTilesBits * 2 + 1;
  // Direct resolves don't take sources in the next period.
  for (bool direct : {false, true}) {
    for (const auto& [key, options] : AllKeys(direct)) {
      INFO("key " << key.key);
      std::vector<u32> shader;
      REQUIRE(BuildEDRAMDumpShaderDXBC(key, options, shader));
      rex::test::DXBCShaderStats stats = CheckContainer(shader);
      u32 extractions = 0;
      for (size_t i = 0; i < stats.sequence.size(); ++i) {
        // The opcode, the destination, then a width of 1 at the offset of the bit.
        const std::span<const u32> dwords = rex::test::InstructionDwords(stats, i);
        extractions += stats.sequence[i] == std::to_underlying(Opcode::kUBFE) &&
                       dwords.size() > 6 && dwords[3] == rex::test::kDXBCScalarImmediateToken &&
                       dwords[4] == 1 && dwords[5] == rex::test::kDXBCScalarImmediateToken &&
                       dwords[6] == kNextPeriodShift;
      }
      CHECK(extractions == (direct ? 0u : 1u));
    }
  }
}

TEST_CASE("DXBC direct resolve shader stores two blocks of a whole run for every key",
          "[gpu][edram_dump][dxbc][direct_resolve]") {
  for (const auto& [key, options] : AllKeys(true)) {
    INFO("key " << key.key);
    std::vector<u32> shader;
    REQUIRE(BuildEDRAMDumpShaderDXBC(key, options, shader));
    rex::test::DXBCShaderStats stats = CheckContainer(shader);
    CHECK(FirstOperands(stats, Opcode::kDclThreadGroup) ==
          std::vector<u32>{rex::gpu::kEDRAMDumpShaderResolveThreadsPerGroupX,
                           rex::gpu::kEDRAMDumpShaderResolveThreadsPerGroupY, 1});
    CHECK(FirstOperands(stats, Opcode::kDclTemps) == std::vector<u32>{6});
    CHECK(rex::test::CountOpcode(stats, Opcode::kDclConstantBuffer) == 3);
    CHECK(rex::test::CountOpcode(stats, Opcode::kStoreUAVTyped) == 2);
    // One load per pixel of the run, two for depth with stencil.
    bool is_64bpp = !key.is_depth && xenos::IsColorRenderTargetFormat64bpp(key.GetColorFormat());
    CHECK(rex::test::CountOpcode(stats, Opcode::kLd) +
              rex::test::CountOpcode(stats, Opcode::kLdMS) ==
          rex::gpu::GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp) * (1u + key.is_depth));
    // Threads outside the resolve rectangle or the dispatch return before loading.
    CHECK(rex::test::FirstIndexOf(stats, {Opcode::kRetC}) <
          rex::test::FirstIndexOf(stats, {Opcode::kLd, Opcode::kLdMS}));
    std::vector<u32> dump_shader;
    EDRAMDumpShaderKey dump_key = key;
    dump_key.direct_resolve = 0;
    REQUIRE(BuildEDRAMDumpShaderDXBC(dump_key, options, dump_shader));
    CHECK(shader != dump_shader);
  }
}

TEST_CASE("DXBC direct resolve shader writes the scaled layout with resolution scaling",
          "[gpu][edram_dump][dxbc][direct_resolve][resolution_scale]") {
  for (auto [scale_x, scale_y] : {std::pair{2u, 2u}, std::pair{3u, 2u}, std::pair{1u, 2u},
                                  std::pair{2u, 1u}, std::pair{7u, 7u}}) {
    for (const auto& [key, unscaled_options] : AllKeys(true)) {
      INFO("key " << key.key << " scale " << scale_x << "x" << scale_y);
      EDRAMDumpShaderDXBCOptions options = unscaled_options;
      options.resolution_scale_x = scale_x;
      options.resolution_scale_y = scale_y;
      std::vector<u32> shader;
      REQUIRE(BuildEDRAMDumpShaderDXBC(key, options, shader));
      rex::test::DXBCShaderStats stats = CheckContainer(shader);
      // r6 holds the host block placement.
      CHECK(FirstOperands(stats, Opcode::kDclTemps) == std::vector<u32>{7});
      CHECK(rex::test::CountOpcode(stats, Opcode::kStoreUAVTyped) == 2);
      bool is_64bpp = !key.is_depth && xenos::IsColorRenderTargetFormat64bpp(key.GetColorFormat());
      CHECK(rex::test::CountOpcode(stats, Opcode::kLd) +
                rex::test::CountOpcode(stats, Opcode::kLdMS) ==
            rex::gpu::GetEDRAMDumpShaderResolvePixelsPerThread(is_64bpp) * (1u + key.is_depth));
      CHECK(rex::test::FirstIndexOf(stats, {Opcode::kRetC}) <
            rex::test::FirstIndexOf(stats, {Opcode::kLd, Opcode::kLdMS}));
      // The fill: one for the row and the run, then one per further pixel in the band.
      u32 fill_x = scale_x >> 1, fill_y = scale_y >> 1;
      CHECK(rex::test::CountOpcode(stats, Opcode::kUMax) ==
            ((fill_x || fill_y) ? 1u : 0u) + (fill_x ? fill_x - 1 : 0u));
      std::vector<u32> unscaled;
      REQUIRE(BuildEDRAMDumpShaderDXBC(key, unscaled_options, unscaled));
      CHECK(rex::test::CountOpcode(CheckContainer(unscaled), Opcode::kUMax) == 0);
    }
  }
}
