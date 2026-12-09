/**
 * @file        gpu/xenos/shaders/mip_generate.cs.hlsl
 * @brief       Makes one mip of a 2D, array or cube texture from the level above with a box filter.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// bytecode/d3d12_5_1/mip_generate_cs.h is built with
// fxc /T cs_5_1 /E main /all_resources_bound /Qstrip_reflect /Qstrip_debug /Qstrip_priv

// Same root signature as texture loading: constants at b0, source at t0, destination at u0.
cbuffer XeMipGenerateConstants : register(b0) {
  // Source width and height, destination width and height.
  uint4 xe_mip_generate_sizes;
};

Texture2DArray<float4> xe_mip_generate_source : register(t0);
RWTexture2DArray<float4> xe_mip_generate_dest : register(u0);

// Z is the array layer.
[numthreads(8, 8, 1)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  [branch] if (any(xe_thread_id.xy >= xe_mip_generate_sizes.zw)) {
    return;
  }
  uint2 source_max = xe_mip_generate_sizes.xy - 1u;
  uint2 source_0 = min(xe_thread_id.xy * 2u, source_max);
  uint2 source_1 = min(source_0 + 1u, source_max);
  int layer = int(xe_thread_id.z);
  float4 sum = xe_mip_generate_source.Load(int4(source_0.x, source_0.y, layer, 0));
  sum += xe_mip_generate_source.Load(int4(source_1.x, source_0.y, layer, 0));
  sum += xe_mip_generate_source.Load(int4(source_0.x, source_1.y, layer, 0));
  sum += xe_mip_generate_source.Load(int4(source_1.x, source_1.y, layer, 0));
  xe_mip_generate_dest[xe_thread_id] = sum * 0.25f;
}
