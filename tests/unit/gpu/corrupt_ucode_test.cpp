/**
 * @file        tests/unit/gpu/corrupt_ucode_test.cpp
 * @brief       Analysis and translation of shaders that a title has overwritten.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <iterator>
#include <random>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/state.h>

#include "dxbc_translate_fixture.h"
#include "shader_translate_fixture.h"

namespace {

using rex::u32;
using rex::u64;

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

/** Packs two control flow instructions of 48 bits. */
void PackControlFlow(u32* words, u64 a, u64 b) {
  words[0] = u32(a);
  words[1] = u32(a >> 32) | (u32(b) << 16);
  words[2] = u32(b >> 16);
}

/** Random control flow, then random ALU instructions and fetches with defined opcodes. */
std::vector<u32> RandomProgram(std::mt19937& random) {
  // Without getBCF (16) and getCompTexLOD (17), which stop Debug builds at an assertion in both
  // translators.
  constexpr u32 kFetchOpcodes[] = {0, 1, 18, 19, 24, 25, 26};
  const u32 pairs = 1 + random() % 4;
  const u32 instructions = 1 + random() % 12;
  std::vector<u32> ucode((pairs + instructions) * 3);
  for (u32& word : ucode) {
    word = random();
  }
  std::vector<bool> is_fetch(instructions);
  for (u32 i = 0; i < instructions; ++i) {
    is_fetch[i] = !(random() % 3);
    u32& word = ucode[(pairs + i) * 3];
    if (is_fetch[i]) {
      word = (word & ~UINT32_C(0x1F)) | kFetchOpcodes[random() % std::size(kFetchOpcodes)];
    } else {
      // No exports: an export to a register the shader type lacks stops Debug builds at an
      // assertion in the ALU parser.
      word &= ~(UINT32_C(1) << 15);
      // Scalar opcodes stay at or below retain_prev (50) and vector opcodes at or below maxa (29).
      // The translators stop Debug builds at an assertion for higher opcodes.
      const u32 scalar_opcode = (word >> 26) % 51;
      word = (word & ~(UINT32_C(0x3F) << 26)) | (scalar_opcode << 26);
      u32& vector_word = ucode[(pairs + i) * 3 + 2];
      const u32 vector_opcode = ((vector_word >> 24) & 0x1F) % 30;
      vector_word = (vector_word & ~(UINT32_C(0x1F) << 24)) | (vector_opcode << 24);
    }
  }
  std::vector<u64> control_flow(pairs * 2);
  for (u64& instruction : control_flow) {
    u64 opcode = random() % 16;
    u64 bits = random() | (u64(random() & 0xFFF) << 32);
    const bool is_exec = (opcode >= 1 && opcode <= 6) || opcode >= 13;
    if (is_exec) {
      const u32 first = random() % instructions;
      const u32 count = std::min<u32>(1 + random() % 6, instructions - first);
      u32 sequence = 0;
      for (u32 i = 0; i < count; ++i) {
        sequence |= u32(is_fetch[first + i]) << (i * 2);
      }
      bits = (bits & ~UINT64_C(0xFFFFFFF)) | (pairs + first) | (count << 12) | (sequence << 16);
    } else if (opcode >= 7 && opcode <= 11) {
      // Loops, calls and jumps to inside the control flow.
      bits = (bits & ~UINT64_C(0x1FFF)) | (random() % (pairs * 2 + 1));
    }
    instruction = bits | (opcode << 44);
  }
  control_flow.back() = (control_flow.back() & ~(UINT64_C(0xF) << 44)) | (UINT64_C(0) << 44);
  for (u32 i = 0; i < pairs; ++i) {
    PackControlFlow(&ucode[i * 3], control_flow[i * 2], control_flow[i * 2 + 1]);
  }
  return ucode;
}

}  // namespace

TEST_CASE("shaders with random words don't read outside them", "[gpu]") {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(1);
  for (u32 i = 0; i < 100; ++i) {
    std::vector<u32> ucode((1 + random() % 12) * 3);
    for (u32& word : ucode) {
      word = random();
    }
    for (const rex::xenos::ShaderType type : kTypes) {
      INFO("shader " << i);
      TranslateEverywhere(ucode, type);
    }
  }
}

TEST_CASE("shaders with random instructions translate or fail", "[gpu]") {
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats a failure
  std::mt19937 random(2);
  for (u32 i = 0; i < 200; ++i) {
    const std::vector<u32> ucode = RandomProgram(random);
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
