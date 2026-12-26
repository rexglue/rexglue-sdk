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
 * @modified    Tom Clay, 2026 - Split out of gpu/xenos/d3d12/pipeline_cache.cpp
 */

#pragma once

#include <vector>

#include <rex/types.h>
#include "gpu/xenos/pipeline/geometry_shader.h"

namespace rex::gpu::d3d12 {

/**
 * Builds the DXBC container of a built-in primitive expansion geometry shader.
 *
 * @param shader_out Receives the container dwords.
 */
void BuildGeometryShader(GeometryShaderKey key, std::vector<u32>& shader_out);

}  // namespace rex::gpu::d3d12
