/**
 * @file        gpu/xenos/shaders/mip_generate_3d.cs.hlsl
 * @brief       Makes one mip of a 3D texture from the level above with a box filter.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// bytecode/d3d12_5_1/mip_generate_3d_cs.h is built with
// fxc /T cs_5_1 /E main /all_resources_bound /Qstrip_reflect /Qstrip_debug /Qstrip_priv

// Same root signature as texture loading: constants at b0, source at t0, destination at u0.
cbuffer XeMipGenerateConstants : register(b0) {
  // Source width and height, destination width and height.
  uint4 xe_mip_generate_sizes;
  // Source depth, destination depth.
  uint2 xe_mip_generate_depths;
};

Texture3D<float4> xe_mip_generate_source : register(t0);
RWTexture3D<float4> xe_mip_generate_dest : register(u0);

[numthreads(4, 4, 4)]
void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint3 dest_size = uint3(xe_mip_generate_sizes.zw, xe_mip_generate_depths.y);
  [branch] if (any(xe_thread_id >= dest_size)) {
    return;
  }
  uint3 source_max = uint3(xe_mip_generate_sizes.xy, xe_mip_generate_depths.x) - 1u;
  uint3 source_0 = min(xe_thread_id * 2u, source_max);
  uint3 source_1 = min(source_0 + 1u, source_max);
  float4 sum = 0.0f;
  [unroll] for (uint i = 0u; i < 8u; ++i) {
    uint3 source = uint3((i & 1u) ? source_1.x : source_0.x, (i & 2u) ? source_1.y : source_0.y,
                         (i & 4u) ? source_1.z : source_0.z);
    sum += xe_mip_generate_source.Load(int4(source, 0));
  }
  xe_mip_generate_dest[xe_thread_id] = sum * 0.125f;
}
