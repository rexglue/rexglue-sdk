// Draws the frame of the title to the window. The values go through the gamma ramp of the title,
// then from the sRGB curve to the Rec. 709 curve, then to the power of the present.
// Where the output is smaller than the frame, a pixel is the average of the texels that it covers.
// Each sample averages two texels of an axis. Above 15 texels the samples are spread evenly.
#define XE_MAX_AXIS_SAMPLES 8
#define XE_MAX_AVERAGED_TEXELS 15.0

#ifdef XESL_LANGUAGE_GLSL
layout(push_constant) uniform XePresentConstants {
  layout(offset = 24) uint xe_source_index;
  uint xe_ramp_index;
  vec2 xe_source_size;
  vec2 xe_texels_per_pixel;
  float xe_gamma;
};

layout(set = 0, binding = 0) uniform texture2D xe_textures[65536];
layout(set = 3, binding = 0) uniform sampler xe_samplers[1024];

layout(location = 0) in vec2 xe_texcoord;
layout(location = 0) out vec4 xe_out_color;

vec3 XeApplyGammaRamp(vec3 color) {
  vec3 position = clamp(color, 0.0, 1.0) * 255.0;
  ivec3 low = ivec3(position);
  ivec3 high = min(low + 1, ivec3(255));
  vec3 weight = position - vec3(low);
  vec3 from = vec3(texelFetch(xe_textures[xe_ramp_index], ivec2(low.r, 0), 0).r,
                   texelFetch(xe_textures[xe_ramp_index], ivec2(low.g, 0), 0).g,
                   texelFetch(xe_textures[xe_ramp_index], ivec2(low.b, 0), 0).b);
  vec3 to = vec3(texelFetch(xe_textures[xe_ramp_index], ivec2(high.r, 0), 0).r,
                 texelFetch(xe_textures[xe_ramp_index], ivec2(high.g, 0), 0).g,
                 texelFetch(xe_textures[xe_ramp_index], ivec2(high.b, 0), 0).b);
  return mix(from, to, weight);
}

vec3 XeSampleSource(vec2 texcoord) {
  return textureLod(sampler2D(xe_textures[xe_source_index], xe_samplers[0]), texcoord, 0.0).rgb;
}

vec3 XeAverageSource() {
  vec2 footprint = max(xe_texels_per_pixel, vec2(1.0));
  vec2 center = xe_texcoord * xe_source_size;
  vec2 low = center - footprint * 0.5;
  vec2 high = center + footprint * 0.5;
  bvec2 averages_all = lessThanEqual(footprint, vec2(XE_MAX_AVERAGED_TEXELS));
  vec2 start = mix(low, floor(low), averages_all);
  vec2 spacing = mix(footprint / float(XE_MAX_AXIS_SAMPLES), vec2(2.0), averages_all);
  ivec2 count = min(ivec2(ceil((high - start) / spacing)), ivec2(XE_MAX_AXIS_SAMPLES));
  vec4 sum = vec4(0.0);
  for (int y = 0; y < count.y; ++y) {
    for (int x = 0; x < count.x; ++x) {
      vec2 middle = start + spacing * (vec2(x, y) + 0.5);
      vec2 from = max(low, middle - spacing * 0.5);
      vec2 to = min(high, middle + spacing * 0.5);
      vec2 covered = max(to - from, vec2(1.0e-6));
      vec2 position = middle - 0.5 + clamp((to - middle) / covered, 0.0, 1.0);
      sum += vec4(XeSampleSource(position / xe_source_size), 1.0) * covered.x * covered.y;
    }
  }
  return sum.rgb / sum.a;
}

void main() {
  vec3 source;
  if (all(lessThanEqual(xe_texels_per_pixel, vec2(1.0)))) {
    source = XeSampleSource(xe_texcoord);
  } else {
    source = XeAverageSource();
  }
  vec3 ramp = XeApplyGammaRamp(source);
  vec3 light = mix(ramp / 12.92, pow((ramp + 0.055) / 1.055, vec3(2.4)), step(0.04045, ramp));
  vec3 color = mix(light * 4.5, 1.099 * pow(light, vec3(0.45)) - 0.099, step(0.018, light));
  xe_out_color = vec4(pow(max(color, 0.0), vec3(xe_gamma)), 1.0);
}
#else
cbuffer XePresentConstants : register(b3, space10) {
  uint2 xe_texture_indices;
  float2 xe_source_size;
  float2 xe_texels_per_pixel;
  float xe_gamma;
};

Texture2D<float4> xe_textures[65536] : register(t0, space0);
SamplerState xe_samplers[1024] : register(s0, space3);

float3 XeApplyGammaRamp(float3 color) {
  float3 position = saturate(color) * 255.0f;
  int3 low = int3(position);
  int3 high = min(low + 1, 255);
  float3 weight = position - float3(low);
  Texture2D<float4> ramp = xe_textures[xe_texture_indices.y];
  float3 from = float3(ramp.Load(int3(low.r, 0, 0)).r, ramp.Load(int3(low.g, 0, 0)).g,
                       ramp.Load(int3(low.b, 0, 0)).b);
  float3 to = float3(ramp.Load(int3(high.r, 0, 0)).r, ramp.Load(int3(high.g, 0, 0)).g,
                     ramp.Load(int3(high.b, 0, 0)).b);
  return lerp(from, to, weight);
}

float3 XeSampleSource(float2 texcoord) {
  return xe_textures[xe_texture_indices.x].SampleLevel(xe_samplers[0], texcoord, 0.0f).rgb;
}

float3 XeAverageSource(float2 texcoord) {
  float2 footprint = max(xe_texels_per_pixel, 1.0f);
  float2 center = texcoord * xe_source_size;
  float2 low = center - footprint * 0.5f;
  float2 high = center + footprint * 0.5f;
  bool2 averages_all = footprint <= XE_MAX_AVERAGED_TEXELS;
  float2 start = averages_all ? floor(low) : low;
  float2 spacing = averages_all ? 2.0f : footprint / XE_MAX_AXIS_SAMPLES;
  int2 count = min(int2(ceil((high - start) / spacing)), XE_MAX_AXIS_SAMPLES);
  float4 sum = 0.0f;
  [loop] for (int y = 0; y < count.y; ++y) {
    [loop] for (int x = 0; x < count.x; ++x) {
      float2 middle = start + spacing * (float2(x, y) + 0.5f);
      float2 from = max(low, middle - spacing * 0.5f);
      float2 to = min(high, middle + spacing * 0.5f);
      float2 covered = max(to - from, 1.0e-6f);
      float2 position = middle - 0.5f + saturate((to - middle) / covered);
      sum += float4(XeSampleSource(position / xe_source_size), 1.0f) * covered.x * covered.y;
    }
  }
  return sum.rgb / sum.a;
}

float4 main(float2 xe_texcoord : TEXCOORD0, float4 xe_position : SV_Position) : SV_Target {
  float3 source;
  [branch] if (all(xe_texels_per_pixel <= 1.0f)) {
    source = XeSampleSource(xe_texcoord);
  } else {
    source = XeAverageSource(xe_texcoord);
  }
  float3 ramp = XeApplyGammaRamp(source);
  float3 light = lerp(ramp / 12.92f, pow((ramp + 0.055f) / 1.055f, 2.4f), step(0.04045f, ramp));
  float3 color = lerp(light * 4.5f, 1.099f * pow(light, 0.45f) - 0.099f, step(0.018f, light));
  return float4(pow(max(color, 0.0f), xe_gamma), 1.0f);
}
#endif
