/**
 * @file        gpu/xenos/texture_fetch_2d_as_3d.h
 * @brief       2D texture fetches that read 3D and stacked textures as 3D fetches.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "gpu/xenos/pipeline/shader/shader.h"

namespace rex::gpu {

/** Whether the instruction is a 2D fetch that SPIRVShaderTranslator::SetFetch2DAs3D makes 3D. */
inline bool IsTextureFetch2DAs3DCandidate(const ParsedTextureFetchInstruction& instr) {
  return instr.dimension == xenos::FetchOpDimension::k2D &&
         (instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch ||
          instr.opcode == xenos::ucode::FetchOpcode::kGetTextureComputedLOD);
}

/** Whether a texture fetch constant holds a 3D texture or a stack of more than one 2D slice. */
inline bool IsTextureFetch3DOrStacked(const xenos::TextureFetch& fetch) {
  return fetch.dimension == xenos::DataDimension::k3D ||
         (fetch.dimension == xenos::DataDimension::k2DOrStacked && fetch.stacked &&
          fetch.size_2d.stack_depth != 0);
}

/** Whether a 2D fetch of the shader reads a 3D or stacked texture in the register state. */
inline bool IsShaderFetching2DFrom3D(const Shader& shader, const xenos::RegisterFile& regs) {
  for (const Shader::TextureBinding& binding : shader.GetTextureBindings()) {
    if (IsTextureFetch2DAs3DCandidate(binding.fetch_instr) &&
        IsTextureFetch3DOrStacked(regs.GetTextureFetch(binding.fetch_constant))) {
      return true;
    }
  }
  return false;
}

}  // namespace rex::gpu
