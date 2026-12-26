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
#include <span>
#include <vector>

#include <rex/types.h>

#include "gpu/spirv_draw.h"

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
