/**
 * @file        tests/unit/gpu/hlsl_dxbc_run.h
 * @brief       Runs one microcode program through the run-time DXBC translator on the software
 *              Direct3D 12 device
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/platform.h>

#if REX_PLATFORM_WIN32

#include <algorithm>
#include <array>
#include <span>
#include <vector>

#include <rex/types.h>

#include "hlsl_execution.h"
#include "hlsl_warp_run.h"

namespace rex::test {

/**
 * Runs a program as a pixel shader of the run-time DXBC translator, one draw for each entry. The
 * draws hold at most eight float constants and the same loop constants.
 *
 * @param device The device, which is the one of an HLSLStageRunner.
 * @param program The microcode.
 * @param draws The guest state of each pixel.
 * @return The bits of color 0 of each pixel.
 */
inline std::vector<Bits4> RunDXBCPixel(HLSLWARPDevice& device, const shader_test::Program& program,
                                       std::span<const HLSLStageDraw> draws) {
  REQUIRE(!draws.empty());
  std::array<rex::u32, 4> loop_constants = {};
  for (size_t i = 0; i < loop_constants.size(); ++i) {
    const std::array<rex::u8, 3>& loop = draws[0].loop_constants[i];
    loop_constants[i] = rex::u32{loop[0]} | (rex::u32{loop[1]} << 8) | (rex::u32{loop[2]} << 16);
  }
  std::vector<WARPDraw> dxbc_draws(draws.size());
  for (size_t i = 0; i < draws.size(); ++i) {
    REQUIRE(draws[i].constants.size() <= dxbc_draws[i].constants.size());
    REQUIRE(draws[i].loop_constants == draws[0].loop_constants);
    std::ranges::copy(draws[i].constants, dxbc_draws[i].constants.begin());
  }
  device.SetLoopConstants(loop_constants);
  const std::vector<Float4> colors = RunDXBCPixels(device, program.Words(), dxbc_draws);
  REQUIRE(colors.size() == draws.size());
  std::vector<Bits4> outputs(draws.size());
  for (size_t i = 0; i < draws.size(); ++i) {
    outputs[i] = GetBits(colors[i]);
  }
  return outputs;
}

}  // namespace rex::test

#endif
