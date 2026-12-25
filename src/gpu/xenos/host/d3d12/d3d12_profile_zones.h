/**
 * @file        gpu/xenos/host/d3d12/d3d12_profile_zones.h
 * @brief       GPU zones of a Direct3D 12 queue in the Tracy profiler.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "gpu/xenos/host/gpu_profile_zones.h"

#ifdef REXGLUE_ENABLE_PROFILING

#include "gpu/xenos/host/d3d12/d3d12_gpu_timestamps.h"

namespace rex::gpu::d3d12 {

struct D3D12ProfileTimestamps : D3D12GPUTimestamps {
  static constexpr auto kContextType = tracy::GpuContextType::Direct3D12;
};

using D3D12ProfileZones = GPUProfileZones<D3D12ProfileTimestamps>;

}  // namespace rex::gpu::d3d12

#endif  // REXGLUE_ENABLE_PROFILING