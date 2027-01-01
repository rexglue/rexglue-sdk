/**
 * @file        gpu/xd3d/d3d12_depth_bias.h
 * @brief       Pipelines with a depth bias on drivers without dynamic depth bias
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

struct ID3D12Device;

namespace rex::gpu::xd3d {

/**
 * Removes D3D12_PIPELINE_STATE_FLAG_DYNAMIC_DEPTH_BIAS from every pipeline that the process creates
 * on a device of this kind. NRI sets it for each pipeline with a bias, and a driver without the
 * feature then creates none. The renderer never changes the bias of a pipeline.
 *
 * @return False when the function table of the device cannot be changed.
 */
bool InstallDepthBiasFilter(ID3D12Device& device);
/** Restores the function table. Does nothing without a filter. */
void RemoveDepthBiasFilter();

}  // namespace rex::gpu::xd3d
