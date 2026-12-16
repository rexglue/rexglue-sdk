/**
 * @file        gpu/xenos/shaders/apply_gamma.hlsli
 * @brief       Applies the gamma ramp of the display controller to the front buffer.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "hlsl_glsl.hlsli"

#ifdef XESL_LANGUAGE_GLSL

layout(push_constant) uniform XeApplyGammaConstants {
  uint2 xe_apply_gamma_size;
  // Nonzero if the view of the source can't swizzle and has red and blue swapped.
  uint xe_apply_gamma_swap_red_blue;
};
#if XE_APPLY_GAMMA_PWL
layout(set = 0, binding = 0) uniform utextureBuffer xe_apply_gamma_ramp;
#else
layout(set = 0, binding = 0) uniform textureBuffer xe_apply_gamma_ramp;
#endif
layout(set = 1, binding = 0) uniform texture2D xe_apply_gamma_source;
#if XE_APPLY_GAMMA_PIXEL
layout(location = 0) out float4 xe_apply_gamma_color;
#elif XE_APPLY_GAMMA_FXAA_LUMA
layout(set = 2, binding = 0, rgba16f) writeonly uniform image2D xe_apply_gamma_dest;
#else
layout(set = 2, binding = 0, rgb10_a2) writeonly uniform image2D xe_apply_gamma_dest;
#endif
#define XE_APPLY_GAMMA_SOURCE(pixel) texelFetch(xe_apply_gamma_source, int2(pixel), 0).rgb
#define XE_APPLY_GAMMA_RAMP(index) texelFetch(xe_apply_gamma_ramp, int(index))

#else

cbuffer XeApplyGammaConstants : register(b0) {
  uint2 xe_apply_gamma_size;
  uint xe_apply_gamma_swap_red_blue;
};
#if XE_APPLY_GAMMA_PWL
Buffer<uint2> xe_apply_gamma_ramp : register(t0);
#else
Buffer<float4> xe_apply_gamma_ramp : register(t0);
#endif
Texture2D<float4> xe_apply_gamma_source : register(t1);
RWTexture2D<float4> xe_apply_gamma_dest : register(u0);
#define XE_APPLY_GAMMA_SOURCE(pixel) xe_apply_gamma_source.Load(uint3(pixel, 0u)).rgb
#define XE_APPLY_GAMMA_RAMP(index) xe_apply_gamma_ramp[index]

#endif

#if XE_APPLY_GAMMA_PWL
// 128 segments of 8 values of 10 bits, with red, green and blue after each other.
float XeApplyGammaRamp(uint value, uint component) {
  uint2 base_delta = XE_APPLY_GAMMA_RAMP((value >> 3u) * 3u + component).xy;
  return saturate((float(base_delta.x) + float((value & 7u) * base_delta.y) * 0.125) *
                  (1.0 / (64.0 * 1023.0)));
}
#endif

float4 XeApplyGamma(uint2 pixel) {
  float3 source = XE_APPLY_GAMMA_SOURCE(pixel);
  if (xe_apply_gamma_swap_red_blue != 0u) {
    source = source.bgr;
  }
#if XE_APPLY_GAMMA_PWL
  uint3 value = uint3(source * 1023.0 + 0.5);
  float3 color = float3(XeApplyGammaRamp(value.r, 0u), XeApplyGammaRamp(value.g, 1u),
                        XeApplyGammaRamp(value.b, 2u));
#else
  uint3 value = uint3(source * 255.0 + 0.5);
  // Blue is in the lowest bits of the ramp.
  float3 color = float3(XE_APPLY_GAMMA_RAMP(value.r).b, XE_APPLY_GAMMA_RAMP(value.g).g,
                        XE_APPLY_GAMMA_RAMP(value.b).r);
#endif
#if XE_APPLY_GAMMA_FXAA_LUMA
  return float4(color, dot(color, float3(0.299, 0.587, 0.114)));
#else
  return float4(color, 1.0);
#endif
}

#if XE_APPLY_GAMMA_PIXEL
void main() { xe_apply_gamma_color = XeApplyGamma(uint2(gl_FragCoord.xy)); }
#elif defined(XESL_LANGUAGE_GLSL)
layout(local_size_x = 16, local_size_y = 8, local_size_z = 1) in;
void main() {
  uint2 pixel = gl_GlobalInvocationID.xy;
  if (all(lessThan(pixel, xe_apply_gamma_size))) {
    imageStore(xe_apply_gamma_dest, int2(pixel), XeApplyGamma(pixel));
  }
}
#else
[numthreads(16, 8, 1)]
void main(uint3 thread_id : SV_DispatchThreadID) {
  if (all(thread_id.xy < xe_apply_gamma_size)) {
    xe_apply_gamma_dest[thread_id.xy] = XeApplyGamma(thread_id.xy);
  }
}
#endif
