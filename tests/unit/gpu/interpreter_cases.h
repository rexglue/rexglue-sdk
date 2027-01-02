/**
 * @file        tests/unit/gpu/interpreter_cases.h
 * @brief       Pixel shader cases that each host translator compares with the shader interpreter.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <bit>
#include <cfloat>
#include <cmath>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "fake_title_context.h"
#include "test_memory.h"
#include "texture_rule_cases.h"
#include "ucode_corpus.h"
#include "xenos/shader/interpreter.h"

namespace rex::test {

/** Keeps the first color export of an interpreted pixel shader. */
class ColorSink : public rex::gpu::ShaderInterpreter::ExportSink {
 public:
  void Export(rex::xenos::ucode::ExportRegister export_register, const rex::f32* value,
              rex::u32 value_mask) override {
    if (export_register != rex::xenos::ucode::ExportRegister::kPSColor0) {
      return;
    }
    for (rex::u32 i = 0; i < 4; ++i) {
      if (value_mask & (1 << i)) {
        color[i] = value[i];
      }
    }
  }
  texture_rules::Float4 color = {};
};

/**
 * Returns the first color output of a pixel shader in the shader interpreter.
 *
 * @param words The ucode of the shader.
 * @param draw The float constants and the fetch constant of the draw.
 */
template <typename Draw>
texture_rules::Float4 Interpret(const std::vector<rex::u32>& words, const Draw& draw) {
  using rex::u32;
  auto registers = std::make_unique<rex::xenos::RegisterFile>();
  for (u32 i = 0; i < draw.constants.size() * 4; ++i) {
    (*registers)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_256_X) + i] =
        std::bit_cast<u32>(draw.constants[i / 4][i % 4]);
  }
  rex::xenos::reg::SQ_PS_CONST constants{};
  constants.base = 256;
  constants.size = 255;
  (*registers)[rex::xenos::Register::SQ_PS_CONST] = constants.value;
  for (u32 i = 0; i < sizeof(draw.fetch) / sizeof(u32); ++i) {
    (*registers)[std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0) + i] =
        reinterpret_cast<const u32*>(&draw.fetch)[i];
  }
  FakeTitleContext title(GetTestMemory());
  rex::gpu::ShaderInterpreter interpreter(*registers, title);
  std::fill_n(interpreter.GetTempRegisters(), 64 * 4, 0.0f);
  ColorSink sink;
  interpreter.SetExportSink(&sink);
  interpreter.SetShader(rex::xenos::ShaderType::kPixel, words.data());
  interpreter.Execute();
  return sink.color;
}

/** Equal bits, or both NaN. */
inline bool SameFloat(rex::f32 a, rex::f32 b) {
  return std::bit_cast<rex::u32>(a) == std::bit_cast<rex::u32>(b) ||
         (std::isnan(a) && std::isnan(b));
}

/** Sets the swizzle of source 1, 2 or 3, each component relative to its own lane. */
inline void SetSwizzle(ucode_corpus_detail::Instruction& instruction, rex::u32 source,
                       rex::u32 swizzle) {
  instruction.words[1] |= swizzle << (8 * (3 - source));
}

/** cube r<dest>.<mask>, r0.zzxy, r0.yxzz, which the D3D compiler always writes. */
inline ucode_corpus_detail::Instruction CubeInstruction(rex::u32 dest, rex::u32 mask) {
  ucode_corpus_detail::Instruction cube =
      ucode_corpus_detail::ALU(rex::xenos::ucode::ALUVectorOpcode::kCube, dest, false, mask,
                               {0, true}, {0, true}, {0, true});
  SetSwizzle(cube, 1, 0b10'10'01'10);
  SetSwizzle(cube, 2, 0b11'00'11'01);
  return cube;
}

/** Draws with the direction in c0, its major axis each of X, Y and Z with each sign. */
template <typename Draw>
std::vector<Draw> MakeCubeDraws() {
  constexpr rex::f32 kInf = std::numeric_limits<rex::f32>::infinity();
  std::vector<Draw> draws;
  // Only the lane of the major axis is special, as the order of NaNs is not the point here.
  for (rex::u32 axis = 0; axis < 3; ++axis) {
    for (rex::f32 value :
         {0.0f, -0.0f, 1.5f, -1.5f, FLT_MAX, -FLT_MAX, FLT_MAX / 2.0f, kInf, -kInf}) {
      Draw draw;
      draw.constants[0] = {};
      if (value != 0.0f) {
        draw.constants[0] = {0.25f, -0.5f, 0.125f, 0.0f};
      }
      draw.constants[0][axis] = value;
      draws.push_back(draw);
    }
  }
  return draws;
}

}  // namespace rex::test
