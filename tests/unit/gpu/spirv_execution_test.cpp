/**
 * @file        tests/unit/gpu/spirv_execution_test.cpp
 * @brief       Results of translated SPIR-V pixel shaders on a Vulkan device.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "gpu/interpreter_cases.h"
#include "gpu/spirv_draw.h"
#include "gpu/ucode_corpus.h"

namespace {

using rex::test::SPIRVDevice;
using rex::test::SPIRVDraw;
namespace rules = rex::test::texture_rules;
using Group = rules::TextureRuleGroup<SPIRVDraw>;

void CheckGroups(SPIRVDevice& device, std::span<const Group> groups, size_t part = 0,
                 size_t part_count = 1) {
  INFO(device.GetDescription());
  REQUIRE(part < groups.size());
  for (size_t i = part; i < groups.size(); i += part_count) {
    const Group& group = groups[i];
    rex::test::SPIRVTranslateOptions options;
    options.type = rex::xenos::ShaderType::kPixel;
    options.features = device.GetTranslatorFeatures();
    rex::test::PreparedSPIRV shader(group.ucode, options);
    REQUIRE(shader.Translate());
    REQUIRE(shader.GetTranslation().IsValid());
    rules::CheckTextureRuleResults(group, device.Run(shader, group.draws, group.texture));
  }
}

}  // namespace

REX_TEST_CASE("SPIR-V cube returns every component of its write mask like the interpreter",
              "[gpu]") {
  namespace corpus = rex::test::ucode_corpus_detail;
  using rex::u32;
  using rules::Float4;
  constexpr u32 kColor0 = std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0);
  constexpr Float4 kKept = {11.0f, 12.0f, 13.0f, 14.0f};
  SPIRVDevice device;
  INFO(device.GetDescription());
  std::vector<SPIRVDraw> draws = rex::test::MakeCubeDraws<SPIRVDraw>();
  for (SPIRVDraw& draw : draws) {
    draw.constants[1] = kKept;
  }
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kPixel;
  options.features = device.GetTranslatorFeatures();
  for (u32 mask = 0b0001; mask <= 0b1111; ++mask) {
    CAPTURE(mask);
    const std::vector<u32> words =
        corpus::AssembleExecs({rules::LoadConstant(0, 0), rules::LoadConstant(1, 1),
                               rex::test::CubeInstruction(1, mask), corpus::Export(kColor0, 1)});
    rex::test::PreparedSPIRV shader(words, options);
    REQUIRE(shader.Translate());
    REQUIRE(shader.GetTranslation().IsValid());
    const std::vector<Float4> results = device.Run(shader, draws, std::nullopt);
    for (size_t i = 0; i < draws.size(); ++i) {
      const Float4 expected = rex::test::Interpret(words, draws[i]);
      CAPTURE(draws[i].constants[0], expected, results[i]);
      for (u32 j = 0; j < 4; ++j) {
        CAPTURE(j);
        if (mask & (1 << j)) {
          CHECK(rex::test::SameFloat(expected[j], results[i][j]));
        } else {
          CHECK(results[i][j] == kKept[j]);
        }
      }
    }
  }
}

REX_TEST_CASE("SPIR-V cube map fetches ignore the z offset as the console does (T-CUBEOFFSETZ 1)",
              "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetZGroups<SPIRVDraw>(), 0, 2);
}

REX_TEST_CASE("SPIR-V cube map fetches ignore the z offset as the console does (T-CUBEOFFSETZ 2)",
              "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetZGroups<SPIRVDraw>(), 1, 2);
}

REX_TEST_CASE(
    "SPIR-V cube map fetches with register gradients read the console's level (T-CUBEREGGRAD)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeRegisterGradientGroups<SPIRVDraw>());
}

REX_TEST_CASE(
    "SPIR-V cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET 1)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetGroups<SPIRVDraw>(), 0, 4);
}

REX_TEST_CASE(
    "SPIR-V cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET 2)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetGroups<SPIRVDraw>(), 1, 4);
}

REX_TEST_CASE(
    "SPIR-V cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET 3)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetGroups<SPIRVDraw>(), 2, 4);
}

REX_TEST_CASE(
    "SPIR-V cube map fetches limit the coordinate to the face before the offset (T-CUBEOFFSET 4)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeCubeOffsetGroups<SPIRVDraw>(), 3, 4);
}

REX_TEST_CASE("SPIR-V point fetches of border texels return the console's sign modes, unsigned",
              "[gpu]") {
  SPIRVDevice device;
  const std::vector<Group> groups = rules::MakeBorderSignGroups<SPIRVDraw>();
  CheckGroups(device, std::span(groups).first(groups.size() / 4));
}

REX_TEST_CASE("SPIR-V point fetches of border texels return the console's sign modes, signed",
              "[gpu]") {
  SPIRVDevice device;
  const std::vector<Group> groups = rules::MakeBorderSignGroups<SPIRVDraw>();
  const size_t count = groups.size() / 4;
  CheckGroups(device, std::span(groups).subspan(count, count));
}

REX_TEST_CASE("SPIR-V point fetches of border texels return the console's sign modes, biased",
              "[gpu]") {
  SPIRVDevice device;
  const std::vector<Group> groups = rules::MakeBorderSignGroups<SPIRVDraw>();
  const size_t count = groups.size() / 4;
  CheckGroups(device, std::span(groups).subspan(2 * count, count));
}

REX_TEST_CASE("SPIR-V point fetches of border texels return the console's sign modes, gamma",
              "[gpu]") {
  SPIRVDevice device;
  const std::vector<Group> groups = rules::MakeBorderSignGroups<SPIRVDraw>();
  CheckGroups(device, std::span(groups).subspan(groups.size() / 4 * 3));
}

REX_TEST_CASE("SPIR-V layers outside stacked textures return the console's sign modes", "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeStackedLayerBorderGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V base map fetches read level 0 as the console does (T-BASEMAP)", "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeBaseMapGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V base map fetches lock unnormalized coordinates to the level they read",
              "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeBaseMapLockedLevelGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V base map fetches snap a volume to the slices of the level they read",
              "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeBaseMapSliceGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V getWeights returns the console's weights (T-GETWEIGHTS)", "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeGetWeightsGroups<SPIRVDraw>());
}

REX_TEST_CASE("SPIR-V getWeights adds the offsets as the console does (T-WEIGHTOFFSET)", "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeWeightOffsetGroups<SPIRVDraw>());
}

REX_TEST_CASE(
    "SPIR-V getWeights of cube maps clamps to the face as the console does (T-WEIGHTCUBE)",
    "[gpu]") {
  SPIRVDevice device;
  CheckGroups(device, rules::MakeWeightCubeGroups<SPIRVDraw>());
}
