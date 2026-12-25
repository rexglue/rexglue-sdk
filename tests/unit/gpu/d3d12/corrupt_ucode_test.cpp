/**
 * @file        tests/unit/gpu/d3d12/corrupt_ucode_test.cpp
 * @brief       Analysis and translation of shaders that a title has overwritten.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <random>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/dxbc_translate_fixture.h"
#include "gpu/shader_translate_fixture.h"

namespace {

using rex::u32;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() = default;
};

/** Translates a shader for every render target path, with any result. */
void TranslateEverywhere(const std::vector<u32>& ucode, rex::xenos::ShaderType type) {
  const XenosOwner settings;
  for (const bool interlock : {false, true}) {
    rex::test::SPIRVTranslateOptions options;
    options.type = type;
    options.fsi = interlock;
    rex::test::PreparedSPIRV spirv(ucode, options);
    spirv.Translate();
    rex::test::PreparedDXBC dxbc(ucode, type, interlock, settings);
    dxbc.Translate();
  }
}

constexpr std::array kTypes = {rex::xenos::ShaderType::kVertex, rex::xenos::ShaderType::kPixel};

}  // namespace

TEST_CASE("shaders with random words don't read outside them", "[gpu]") {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(1);
  for (u32 i = 0; i < 100; ++i) {
    std::vector<u32> ucode(size_t{1 + random() % 12} * 3);
    for (u32& word : ucode) {
      word = random();
    }
    for (const rex::xenos::ShaderType type : kTypes) {
      INFO("shader " << i);
      TranslateEverywhere(ucode, type);
    }
  }
}

TEST_CASE("a shader with an exec past its end doesn't translate", "[gpu]") {
  // exec of one instruction at 1, which is missing.
  const std::vector<u32> ucode = {0x00001001, 0x00002000, 0x00000000};
  rex::test::PreparedSPIRV spirv(ucode);
  CHECK_FALSE(spirv.GetShader().IsUcodeValid());
  CHECK_FALSE(spirv.Translate());
  CHECK(spirv.GetTranslation().GetTranslatedBinary().empty());
}
