/**
 * @file        tests/unit/gpu/texture_border_color_frac_test.cpp
 * @brief       getBCF results of the CPU model and the shape of its SPIR-V translation.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cstddef>
#include <set>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/texture_border_color_frac.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

using rex::f32;
using rex::u32;
using rex::gpu::GetTextureBorderColorFrac;
using rex::gpu::TextureBorderColorFracFetch;
using rex::gpu::TextureBorderColorFracLaneToFloat;
using rex::xenos::ClampMode;
using rex::xenos::DataDimension;
using rex::xenos::FetchOpDimension;
using rex::xenos::ShaderType;
using rex::xenos::TextureFetch;
using rex::xenos::TextureFilter;
using rex::xenos::ucode::ExportRegister;
using rex::xenos::ucode::FetchOpcode;

namespace {

using Frac = std::array<f32, 4>;

constexpr Frac Uniform(f32 value) {
  return {value, value, value, value};
}

/** A 2D fetch constant with point filters, base map mips and one clamp mode on every axis. */
TextureFetch MakeFetch2D(u32 width, u32 height, ClampMode clamp_mode) {
  TextureFetch fetch{};
  fetch.dimension = DataDimension::k2DOrStacked;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.clamp_x = clamp_mode;
  fetch.clamp_y = clamp_mode;
  fetch.clamp_z = clamp_mode;
  fetch.mag_filter = TextureFilter::kPoint;
  fetch.min_filter = TextureFilter::kPoint;
  fetch.mip_filter = TextureFilter::kBaseMap;
  return fetch;
}

/** A 2D getBCF with the filters in the instruction. */
TextureBorderColorFracFetch MakeInstr2D(f32 x, f32 y, TextureFilter filter,
                                        TextureFilter mip_filter = TextureFilter::kBaseMap) {
  TextureBorderColorFracFetch instr;
  instr.axis_count = 2;
  instr.coordinates = {x, y, 0.0f};
  instr.mag_filter = filter;
  instr.min_filter = filter;
  instr.mip_filter = mip_filter;
  return instr;
}

}  // namespace

REX_TEST_CASE("getBCF lanes convert to floats with the rounding of the console", "[gpu][texture]") {
  CHECK(TextureBorderColorFracLaneToFloat(0) == 0.0f);
  CHECK(TextureBorderColorFracLaneToFloat(0xFF00) == 1.0f);
  CHECK(TextureBorderColorFracLaneToFloat(0x7F80) == 0.5f);
  CHECK(TextureBorderColorFracLaneToFloat(0x7F00) == 0.4980316162109375f);
  CHECK(TextureBorderColorFracLaneToFloat(0x8000) == 0.5019683837890625f);
}

REX_TEST_CASE("getBCF of a point fetch is 0 inside and 1 outside a border clamped texture",
              "[gpu][texture]") {
  const TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kClampToBorder);
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(0.5f, 0.5f, TextureFilter::kPoint)) ==
        Uniform(0.0f));
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(0.999f, 0.5f, TextureFilter::kPoint)) ==
        Uniform(0.0f));
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(1.0f, 0.5f, TextureFilter::kPoint)) ==
        Uniform(1.0f));
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(1.25f, 0.5f, TextureFilter::kPoint)) ==
        Uniform(1.0f));
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(0.5f, -0.01f, TextureFilter::kPoint)) ==
        Uniform(1.0f));
}

REX_TEST_CASE("getBCF of a bilinear fetch is the border share of its footprint", "[gpu][texture]") {
  const TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kClampToBorder);
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(0.5f, 0.5f, TextureFilter::kLinear)) ==
        Uniform(0.0f));
  // Half a texel outside on the left edge, then at the corners.
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(0.0f, 0.5f, TextureFilter::kLinear)) ==
        Uniform(0.5f));
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(0.0f, 0.0f, TextureFilter::kLinear)) ==
        Uniform(0.75f));
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(1.0f, 1.0f, TextureFilter::kLinear)) ==
        Uniform(0.75f));
}

REX_TEST_CASE("getBCF keeps 4 fraction bits of the 8-bit result in X and 8 in YZW",
              "[gpu][texture]") {
  const TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kClampToBorder);
  // 1/64 of the footprint inside.
  TextureBorderColorFracFetch instr = MakeInstr2D(-31.0f / 64.0f, 8.0f, TextureFilter::kLinear);
  instr.unnormalized_coordinates = true;
  CHECK(GetTextureBorderColorFrac(fetch, instr) ==
        Frac{0.98431396484375f, 0.984375f, 0.984375f, 0.984375f});
}

REX_TEST_CASE("getBCF never reaches the border in the wrapping and edge clamped modes",
              "[gpu][texture]") {
  for (ClampMode clamp_mode : {ClampMode::kRepeat, ClampMode::kMirroredRepeat,
                               ClampMode::kClampToEdge, ClampMode::kMirrorClampToEdge}) {
    CAPTURE(static_cast<u32>(clamp_mode));
    const TextureFetch fetch = MakeFetch2D(16, 16, clamp_mode);
    for (TextureFilter filter : {TextureFilter::kPoint, TextureFilter::kLinear}) {
      CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(0.0f, 0.0f, filter)) == Uniform(0.0f));
      CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(-0.25f, 1.25f, filter)) == Uniform(0.0f));
    }
  }
}

REX_TEST_CASE("getBCF in the halfway modes reaches half the border with linear filtering only",
              "[gpu][texture]") {
  const TextureFetch halfway = MakeFetch2D(16, 16, ClampMode::kClampToHalfway);
  CHECK(GetTextureBorderColorFrac(halfway, MakeInstr2D(1.25f, 0.5f, TextureFilter::kPoint)) ==
        Uniform(0.0f));
  CHECK(GetTextureBorderColorFrac(halfway, MakeInstr2D(1.25f, 0.5f, TextureFilter::kLinear)) ==
        Uniform(0.5f));
  CHECK(GetTextureBorderColorFrac(halfway, MakeInstr2D(-2.0f, 0.5f, TextureFilter::kLinear)) ==
        Uniform(0.5f));

  const TextureFetch mirror_halfway = MakeFetch2D(16, 16, ClampMode::kMirrorClampToHalfway);
  CHECK(GetTextureBorderColorFrac(
            mirror_halfway, MakeInstr2D(-1.25f, 0.5f, TextureFilter::kPoint)) == Uniform(0.0f));
  CHECK(GetTextureBorderColorFrac(
            mirror_halfway, MakeInstr2D(-1.25f, 0.5f, TextureFilter::kLinear)) == Uniform(0.5f));
  // Mirrored around 0, the footprint stays inside.
  CHECK(GetTextureBorderColorFrac(
            mirror_halfway, MakeInstr2D(0.0f, 0.5f, TextureFilter::kLinear)) == Uniform(0.0f));
}

REX_TEST_CASE("getBCF in mirror clamp to border mirrors once before the border", "[gpu][texture]") {
  const TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kMirrorClampToBorder);
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(-0.25f, 0.5f, TextureFilter::kPoint)) ==
        Uniform(0.0f));
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(-1.25f, 0.5f, TextureFilter::kPoint)) ==
        Uniform(1.0f));
  CHECK(GetTextureBorderColorFrac(fetch, MakeInstr2D(-1.0f, 0.5f, TextureFilter::kLinear)) ==
        Uniform(0.5f));
}

REX_TEST_CASE("getBCF takes an unnormalized coordinate as normalized in the mirror once modes",
              "[gpu][texture]") {
  for (ClampMode clamp_mode : {ClampMode::kClampToBorder, ClampMode::kMirrorClampToBorder}) {
    CAPTURE(static_cast<u32>(clamp_mode));
    TextureFetch fetch = MakeFetch2D(16, 16, clamp_mode);
    fetch.clamp_y = ClampMode::kClampToEdge;
    TextureBorderColorFracFetch instr = MakeInstr2D(1.25f, 8.0f, TextureFilter::kPoint);
    instr.unnormalized_coordinates = true;
    CHECK(GetTextureBorderColorFrac(fetch, instr) ==
          Uniform(clamp_mode == ClampMode::kMirrorClampToBorder ? 1.0f : 0.0f));
  }
}

REX_TEST_CASE("getBCF applies the instruction offsets in texels", "[gpu][texture]") {
  const TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kClampToBorder);
  TextureBorderColorFracFetch instr = MakeInstr2D(0.0f, 0.5f, TextureFilter::kPoint);
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  instr.offsets[0] = -0.5f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(1.0f));
  instr.coordinates[0] = 0.96875f;
  instr.offsets[0] = 0.5f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(1.0f));
}

REX_TEST_CASE("getBCF of a 1D texture has only the X footprint", "[gpu][texture]") {
  TextureFetch fetch{};
  fetch.dimension = DataDimension::k1D;
  fetch.size_1d.width = 16 - 1;
  fetch.clamp_x = ClampMode::kClampToBorder;
  TextureBorderColorFracFetch instr = MakeInstr2D(0.0f, 0.0f, TextureFilter::kLinear);
  instr.axis_count = 1;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.5f));
  instr.coordinates[0] = 0.5f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));

  // Wider than a 2D texture can be.
  fetch.size_1d.width = 16384 - 1;
  instr.mag_filter = TextureFilter::kPoint;
  instr.min_filter = TextureFilter::kPoint;
  instr.unnormalized_coordinates = true;
  instr.coordinates[0] = 12000.0f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  instr.coordinates[0] = 16384.0f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(1.0f));
}

REX_TEST_CASE("getBCF of a 3D texture blends the Z taps with the border", "[gpu][texture]") {
  TextureFetch fetch{};
  fetch.dimension = DataDimension::k3D;
  fetch.size_3d.width = 8 - 1;
  fetch.size_3d.height = 8 - 1;
  fetch.size_3d.depth = 8 - 1;
  fetch.clamp_x = ClampMode::kClampToBorder;
  fetch.clamp_y = ClampMode::kClampToBorder;
  fetch.clamp_z = ClampMode::kClampToBorder;
  TextureBorderColorFracFetch instr = MakeInstr2D(0.5f, 0.5f, TextureFilter::kLinear);
  instr.axis_count = 3;
  instr.vol_mag_filter = TextureFilter::kLinear;
  instr.vol_min_filter = TextureFilter::kLinear;
  instr.coordinates[2] = 0.5f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  instr.coordinates[2] = 0.0f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.5f));
  // Half of the XY footprint is the border, then half of Z.
  instr.coordinates[0] = 0.0f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.75f));
  // A point Z filter takes the layer inside.
  instr.vol_mag_filter = TextureFilter::kPoint;
  instr.vol_min_filter = TextureFilter::kPoint;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.5f));
}

REX_TEST_CASE("getBCF of a stacked texture keeps the layer count at every mip level",
              "[gpu][texture]") {
  TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kClampToBorder);
  fetch.size_2d.stack_depth = 4 - 1;
  fetch.mip_min_level = 2;
  fetch.mip_max_level = 4;
  TextureBorderColorFracFetch instr = MakeInstr2D(0.5f, 0.5f, TextureFilter::kPoint);
  instr.axis_count = 3;
  instr.vol_mag_filter = TextureFilter::kLinear;
  instr.vol_min_filter = TextureFilter::kLinear;
  instr.coordinates[2] = 0.5f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  // 6/64 of the Z footprint on the border of 4 layers, 25/64 if they were mipped to 1.
  instr.coordinates[2] = 0.9f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.09375f));
}

REX_TEST_CASE("getBCF picks and blends mip levels like the fetch", "[gpu][texture]") {
  TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kClampToBorder);
  fetch.mip_max_level = 4;
  // On the edge of the first texel at level 0, a quarter texel past it at level 1.
  TextureBorderColorFracFetch instr = MakeInstr2D(1.0f / 32.0f, 0.5f, TextureFilter::kLinear);

  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  fetch.mip_min_level = 1;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.25f));
  fetch.mip_min_level = 0;

  instr.mip_filter = TextureFilter::kPoint;
  fetch.lod_bias = 32;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.25f));
  fetch.lod_bias = 15;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));

  instr.mip_filter = TextureFilter::kLinear;
  fetch.lod_bias = 16;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.125f));
  fetch.mip_max_level = 0;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  fetch.mip_max_level = 4;

  instr.mip_filter = TextureFilter::kUseFetchConst;
  fetch.mip_filter = TextureFilter::kLinear;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.125f));
  fetch.mip_filter = TextureFilter::kPoint;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.25f));
  fetch.mip_filter = TextureFilter::kBaseMap;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
}

REX_TEST_CASE("getBCF chooses the minification filter by the LOD", "[gpu][texture]") {
  TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kClampToBorder);
  TextureBorderColorFracFetch instr = MakeInstr2D(0.0f, 0.5f, TextureFilter::kPoint);
  instr.min_filter = TextureFilter::kLinear;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  fetch.lod_bias = 32;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.5f));
  fetch.lod_bias = 0;
  instr.register_lod = 1.0f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.5f));
  instr.lod_bias = -1.0f;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));

  // The same filters from the fetch constant.
  instr = MakeInstr2D(0.0f, 0.5f, TextureFilter::kUseFetchConst);
  fetch.min_filter = TextureFilter::kLinear;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  fetch.lod_bias = 32;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.5f));
}

REX_TEST_CASE("getBCF derives the LOD from the gradients", "[gpu][texture]") {
  TextureFetch fetch = MakeFetch2D(16, 16, ClampMode::kClampToBorder);
  fetch.mip_max_level = 4;
  TextureBorderColorFracFetch instr =
      MakeInstr2D(1.0f / 32.0f, 0.5f, TextureFilter::kLinear, TextureFilter::kPoint);
  instr.use_computed_lod = true;
  // 2 texels horizontally and 1 vertically per pixel.
  instr.gradient_h = {1.0f / 8.0f, 0.0f, 0.0f};
  instr.gradient_v = {0.0f, 1.0f / 16.0f, 0.0f};
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.25f));
  fetch.grad_exp_adjust_h = -1;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.0f));
  fetch.grad_exp_adjust_v = 1;
  CHECK(GetTextureBorderColorFrac(fetch, instr) == Uniform(0.25f));
}

namespace {

/** A getBCF r1, r0.xyz, tf0, exported to oC0, or to the position in a vertex shader. */
struct GetBCFUcodeOptions {
  FetchOpDimension dimension = FetchOpDimension::k2D;
  /** The MagFilter, MinFilter, VolMagFilter and VolMinFilter of the instruction. */
  TextureFilter filter = TextureFilter::kUseFetchConst;
  TextureFilter mip_filter = TextureFilter::kUseFetchConst;
  bool use_computed_lod = true;
  bool use_register_lod = false;
  bool use_register_gradients = false;
  bool unnormalized_coordinates = false;
  /** In 1/2 texel steps. */
  int offset = 0;
  ShaderType type = ShaderType::kPixel;
};

std::vector<u32> BuildGetBCFUcode(const GetBCFUcodeOptions& options) {
  namespace detail = rex::test::ucode_corpus_detail;
  const u32 filter = std::to_underlying(options.filter);
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  fetch.words[0] = (fetch.words[0] & ~u32{0b11111}) |
                   std::to_underlying(FetchOpcode::kGetTextureBorderColorFrac) |
                   (u32{options.unnormalized_coordinates} << 25);
  fetch.words[1] = (fetch.words[1] & ~(u32{0xFF} << 24) & ~(u32{0b111111} << 12)) | (filter << 12) |
                   (filter << 14) | (std::to_underlying(options.mip_filter) << 16) |
                   (filter << 24) | (filter << 26) | (u32{options.use_computed_lod} << 28) |
                   (u32{options.use_register_lod} << 29);
  const u32 offset = static_cast<u32>(options.offset) & 0b11111;
  fetch.words[2] = u32{options.use_register_gradients} |
                   (std::to_underlying(rex::xenos::SampleLocation::kCenter) << 1) |
                   (std::to_underlying(options.dimension) << 14) | (offset << 16) | (offset << 21) |
                   (offset << 26);
  const ExportRegister export_register =
      options.type == ShaderType::kVertex ? ExportRegister::kVSPosition : ExportRegister::kPSColor0;
  return detail::AssembleExecs({fetch, detail::Export(std::to_underlying(export_register), 1)});
}

/** The SPIR-V and the translation errors of a getBCF shader. */
struct GetBCFTranslation {
  std::vector<u32> words;
  size_t error_count;
};

GetBCFTranslation TranslateGetBCF(const GetBCFUcodeOptions& options) {
  const std::vector<u32> ucode = BuildGetBCFUcode(options);
  rex::test::SPIRVTranslateOptions translate_options;
  translate_options.type = options.type;
  rex::test::PreparedSPIRV prepared(ucode, translate_options);
  REQUIRE(prepared.Translate());
  return {prepared.Words(), prepared.GetTranslation().GetErrors().size()};
}

u32 CountOpcode(const std::vector<u32>& words, spv::Op opcode) {
  u32 count = 0;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    if (static_cast<spv::Op>(words[i] & 0xFFFF) == opcode) {
      ++count;
    }
  }
  return count;
}

u32 CountSamples(const std::vector<u32>& words) {
  return CountOpcode(words, spv::OpSampledImage) +
         CountOpcode(words, spv::OpImageSampleImplicitLod) +
         CountOpcode(words, spv::OpImageSampleExplicitLod);
}

u32 CountDerivatives(const std::vector<u32>& words) {
  return CountOpcode(words, spv::OpDPdxCoarse) + CountOpcode(words, spv::OpDPdyCoarse);
}

/** Whether the SPIR-V builds a float4 of X and one value in Y, Z and W that differs from X. */
bool BuildsXAndSharedYZW(const std::vector<u32>& words) {
  std::set<u32> float_types;
  std::set<u32> float4_types;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    const size_t word_count = words[i] >> 16;
    if (op == spv::OpTypeFloat && words[i + 2] == 32) {
      float_types.insert(words[i + 1]);
    } else if (op == spv::OpTypeVector && float_types.count(words[i + 2]) && words[i + 3] == 4) {
      float4_types.insert(words[i + 1]);
    } else if (op == spv::OpCompositeConstruct && word_count == 7 &&
               float4_types.count(words[i + 1]) && words[i + 3] != words[i + 4] &&
               words[i + 4] == words[i + 5] && words[i + 5] == words[i + 6]) {
      return true;
    }
  }
  return false;
}

}  // namespace

REX_TEST_CASE("getBCF translates to SPIR-V without errors and without sampling",
              "[gpu][texture][spirv]") {
  const GetBCFTranslation translation = TranslateGetBCF({});
  CHECK(translation.error_count == 0);
  CHECK(CountSamples(translation.words) == 0);
  // Two axes at two mip levels.
  CHECK(CountOpcode(translation.words, spv::OpUMulExtended) == 4);
  CHECK(CountDerivatives(translation.words) > 0);
  CHECK(BuildsXAndSharedYZW(translation.words));
}

REX_TEST_CASE("getBCF in SPIR-V takes the texel products of each axis and level",
              "[gpu][texture][spirv]") {
  for (TextureFilter mip_filter : {TextureFilter::kBaseMap, TextureFilter::kPoint,
                                   TextureFilter::kLinear, TextureFilter::kUseFetchConst}) {
    CAPTURE(std::to_underlying(mip_filter));
    const u32 levels =
        mip_filter == TextureFilter::kBaseMap || mip_filter == TextureFilter::kPoint ? 1 : 2;
    for (FetchOpDimension dimension :
         {FetchOpDimension::k1D, FetchOpDimension::k2D, FetchOpDimension::k3DOrStacked}) {
      CAPTURE(std::to_underlying(dimension));
      GetBCFUcodeOptions options;
      options.dimension = dimension;
      options.mip_filter = mip_filter;
      const GetBCFTranslation translation = TranslateGetBCF(options);
      CHECK(translation.error_count == 0);
      CHECK(CountOpcode(translation.words, spv::OpUMulExtended) ==
            levels * static_cast<u32>(rex::xenos::GetFetchOpDimensionComponentCount(dimension)));
    }
  }
}

REX_TEST_CASE("getBCF of a cube map is zero in SPIR-V", "[gpu][texture][spirv]") {
  GetBCFUcodeOptions options;
  options.dimension = FetchOpDimension::kCube;
  const GetBCFTranslation translation = TranslateGetBCF(options);
  CHECK(translation.error_count == 0);
  CHECK(CountOpcode(translation.words, spv::OpUMulExtended) == 0);
  CHECK_FALSE(BuildsXAndSharedYZW(translation.words));
}

REX_TEST_CASE("getBCF in SPIR-V takes derivatives only for a computed LOD it needs",
              "[gpu][texture][spirv]") {
  GetBCFUcodeOptions options;
  options.filter = TextureFilter::kLinear;
  options.mip_filter = TextureFilter::kBaseMap;
  CHECK(CountDerivatives(TranslateGetBCF(options).words) == 0);
  options.mip_filter = TextureFilter::kLinear;
  CHECK(CountDerivatives(TranslateGetBCF(options).words) > 0);
  options.use_register_gradients = true;
  CHECK(CountDerivatives(TranslateGetBCF(options).words) == 0);
  // Vertex shaders have no implicit gradients.
  options.use_register_gradients = false;
  options.type = ShaderType::kVertex;
  const GetBCFTranslation vertex = TranslateGetBCF(options);
  CHECK(vertex.error_count == 0);
  CHECK(CountDerivatives(vertex.words) == 0);
  CHECK(CountOpcode(vertex.words, spv::OpUMulExtended) == 4);
}
