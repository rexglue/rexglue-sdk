// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/apply_gamma_pwl.xesli
// src/xenia/gpu/shaders/apply_gamma_table.xesli
// Copyright 2022 Ben Vanik, BSD license in LICENSE

#include "hlsl_glsl.hlsli"

// XE_APPLY_GAMMA_COMPUTE is 1 in the compute shaders and 0 in the pixel shaders.
// XE_APPLY_GAMMA_FXAA_LUMA is 1 to write the luma that FXAA reads to the alpha.
// XE_APPLY_GAMMA_SWAP_RB is defined to swap red and blue of the source, for devices whose image
// views have no swizzle.

#if XE_APPLY_GAMMA_COMPUTE
// ApplyGammaConstants in the command processors.
#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform ApplyGammaConstants {
#else
cbuffer ApplyGammaConstants : register(b0) {
#endif
  uint2 xe_apply_gamma_size;
};
#endif

XE_TEXTURE_2D(xe_apply_gamma_source, 1, 1);

#ifdef XESL_LANGUAGE_GLSL
#if !XE_APPLY_GAMMA_COMPUTE
layout(location = 0) out float4 xe_apply_gamma_dest;
#elif XE_APPLY_GAMMA_FXAA_LUMA
layout(rgba16f, set = 2, binding = 0) uniform writeonly image2D xe_apply_gamma_dest;
#else
layout(rgb10_a2, set = 2, binding = 0) uniform writeonly image2D xe_apply_gamma_dest;
#endif
#elif XE_APPLY_GAMMA_FXAA_LUMA
RWTexture2D<float4> xe_apply_gamma_dest : register(u0);
#else
RWTexture2D<unorm float4> xe_apply_gamma_dest : register(u0);
#endif

// Defined for each ramp.
float3 XeApplyGamma(float3 color);

#ifdef XESL_LANGUAGE_GLSL
#if XE_APPLY_GAMMA_COMPUTE
layout(local_size_x = 16, local_size_y = 8, local_size_z = 1) in;
#endif
void main() {
#if XE_APPLY_GAMMA_COMPUTE
  uint2 pixel = gl_GlobalInvocationID.xy;
#else
  uint2 pixel = uint2(gl_FragCoord.xy);
#endif
#else
[numthreads(16, 8, 1)] void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  uint2 pixel = xe_thread_id.xy;
#endif
#if XE_APPLY_GAMMA_COMPUTE
  XE_BRANCH if (any(XE_GREATER_EQUAL(pixel, xe_apply_gamma_size))) {
    return;
  }
#endif
  float4 color;
#ifdef XE_APPLY_GAMMA_SWAP_RB
  color.rgb = XeApplyGamma(XE_FETCH_2D(xe_apply_gamma_source, pixel).bgr);
#else
  color.rgb = XeApplyGamma(XE_FETCH_2D(xe_apply_gamma_source, pixel).rgb);
#endif
#if XE_APPLY_GAMMA_FXAA_LUMA
  color.a = dot(color.rgb, float3(0.299, 0.587, 0.114));
#else
  color.a = 1.0;
#endif
#if !XE_APPLY_GAMMA_COMPUTE
  xe_apply_gamma_dest = color;
#elif defined(XESL_LANGUAGE_GLSL)
  imageStore(xe_apply_gamma_dest, int2(pixel), color);
#else
  xe_apply_gamma_dest[pixel] = color;
#endif
}
