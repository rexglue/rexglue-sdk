/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Split out of gpu/xenos/vulkan/render_target_cache.cpp
 */

#pragma once

#include <SPIRV/GLSL.std.450.h>

#include <rex/types.h>
#include "gpu/xenos/pipeline/shader/spirv_builder.h"

namespace rex::gpu::vulkan {

/**
 * Unpacks the 16-bit component component_index & 1 of a render target ownership transfer
 * destination from a packed uint word: as uint, as float16 with dest_is_float16, or else as
 * snorm16.
 */
inline spv::Id UnpackTransferDest16Component(SPIRVBuilder& builder, spv::Id ext_inst_glsl_std_450,
                                             spv::Id packed_word, u32 component_index,
                                             bool dest_is_uint, bool dest_is_float16) {
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_uint = builder.makeUintType(32);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id const_uint_16 = builder.makeUintConstant(16);
  spv::Id component_offset = component_index & 1 ? const_uint_16 : builder.makeUintConstant(0);
  if (dest_is_uint) {
    return builder.createTriOp(spv::OpBitFieldUExtract, type_uint, packed_word, component_offset,
                               const_uint_16);
  }
  if (dest_is_float16) {
    spv::Id component_pair =
        builder.CreateUnaryBuiltinCall(builder.makeVectorType(type_float, 2), ext_inst_glsl_std_450,
                                       GLSLstd450UnpackHalf2x16, packed_word);
    return builder.createCompositeExtract(component_pair, type_float, component_index & 1);
  }
  // The base of OpBitFieldSExtract has the result type.
  spv::Id component_snorm =
      builder.createTriOp(spv::OpBitFieldSExtract, type_int,
                          builder.createUnaryOp(spv::OpBitcast, type_int, packed_word),
                          component_offset, const_uint_16);
  spv::Id component_float =
      builder.createBinOp(spv::OpFMul, type_float,
                          builder.createUnaryOp(spv::OpConvertSToF, type_float, component_snorm),
                          builder.makeFloatConstant(1.0f / 32767.0f));
  return builder.CreateTriBuiltinCall(type_float, ext_inst_glsl_std_450, GLSLstd450NClamp,
                                      component_float, builder.makeFloatConstant(-1.0f),
                                      builder.makeFloatConstant(1.0f));
}

}  // namespace rex::gpu::vulkan
