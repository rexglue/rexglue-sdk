/**
 * @file        gpu/xd3d/shaders/xd3d.metal
 * @brief       The shaders of the XD3D renderer for the Metal backend of NRI
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

// One function for each .hlsl file of this folder. The root block holds 24 bytes of addresses, the constants of the pass and the
// addresses of the five tables, of which the first four are the one texture table.
#include <metal_stdlib>

using namespace metal;

#define XE_MAX_AXIS_SAMPLES 8
#define XE_MAX_AVERAGED_TEXELS 15.0f

template <typename View> struct XeTextureEntry {
  constant uchar* address [[id(0)]];
  View view [[id(1)]];
  ulong metadata [[id(2)]];
};

struct XeSamplerEntry {
  sampler state [[id(0)]];
  ulong unused [[id(1)]];
  ulong metadata [[id(2)]];
};

template <typename Constants, typename View, typename SecondView> struct XeRoot {
  ulong addresses[3];
  Constants constants;
  uchar reserved[96 - sizeof(Constants)];
  constant XeTextureEntry<View>* textures;
  constant XeTextureEntry<SecondView>* second_textures;
  ulong unused_tables[2];
  constant XeSamplerEntry* samplers;
};

struct XeFullscreenOutput {
  float4 position [[position]];
  float2 texcoord [[user(TEXCOORD0)]];
};

vertex XeFullscreenOutput kFullscreenVS(uint vertex_id [[vertex_id]]) {
  XeFullscreenOutput output;
  output.texcoord = float2((vertex_id << 1) & 2, vertex_id & 2);
  output.position = float4(output.texcoord * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
  return output;
}

struct XeCopyConstants {
  uint texture_index;
  uint texture_index_1;
  uint texture_index_2;
  uint texture_index_3;
  int origin_x;
  int origin_y;
  float step_x;
  float step_y;
  int dest_x;
  int dest_y;
  float color_scale;
  float source_width;
  float source_height;
  uint sample_count;
  uint clamp_color;
  uint sample_mask;
  uint float_depth;
  uint pack_depth;
  uint swap_red_blue;
  uint stencil_sample;
};

// The value that 2_10_10_10_FLOAT stores for a color, without the rounding of red, green and blue.
static float4 XeClampColor(constant XeCopyConstants& c, float4 color) {
  return c.clamp_color != 0u ? float4(clamp(color.rgb, 0.0f, 31.875f),
                                      floor(saturate(color.a) * 3.0f + 0.5f) / 3.0f)
                             : color;
}

// The 24 bits that a depth surface stores.
static uint XeGetDepthCode(constant XeCopyConstants& c, float depth) {
  if (c.float_depth == 0u) {
    return uint(rint(saturate(depth) * 16777215.0f));
  }
  // The 20e4 format is linear below 2^-14.
  return depth < 6.103515625e-05f ? uint(max(depth, 0.0f) * 17179869184.0f)
                                  : (as_type<uint>(depth) >> 3u) - 0x7000000u;
}

// The 8_8_8_8 color with the bits of a depth and a stencil value.
static float4 XePackDepth(constant XeCopyConstants& c, uint code, uint stencil) {
  float4 color = float4(uint4(stencil, code, code >> 8u, code >> 16u) & 0xFFu) / 255.0f;
  return c.swap_red_blue != 0u ? color.bgra : color;
}

static float XeGetCodeDepth(uint code) {
  return code < 0x100000u ? float(code) / 17179869184.0f : as_type<float>((code + 0x7000000u) << 3u);
}

typedef XeRoot<XeCopyConstants, texture2d<float>, texture2d<uint> > XeCopyRoot;
typedef XeRoot<XeCopyConstants, texture2d_ms<float>, texture2d_ms<uint> > XeResolveRoot;

fragment float4 kCopyColorPS(XeFullscreenOutput input [[stage_in]], constant XeCopyRoot& root [[buffer(2)]]) {
  constant XeCopyConstants& c = root.constants;
  float2 offset = input.position.xy - float2(c.dest_x, c.dest_y);
  float2 origin = float2(c.origin_x, c.origin_y);
  if (c.pack_depth != 0u) {
    uint2 texel = uint2(int2(origin + offset * float2(c.step_x, c.step_y)));
    uint stencil = 0u;
    if (c.texture_index_1 != 0u) {
      stencil = root.second_textures[c.texture_index_1].view.read(texel, 0).r;
    }
    return XePackDepth(
        c, XeGetDepthCode(c, root.textures[c.texture_index].view.read(texel, 0).r), stencil);
  }
  float4 color = float4(0.0f);
  if (c.sample_count >= 2u) {
    int2 base = int2(c.origin_x, c.origin_y) + int2(offset) * int(c.sample_count);
    for (uint y = 0u; y < c.sample_count; ++y) {
      for (uint x = 0u; x < c.sample_count; ++x) {
        color += XeClampColor(
            c, root.textures[c.texture_index].view.read(uint2(base + int2(x, y)), 0));
      }
    }
    color /= float(c.sample_count * c.sample_count);
  } else {
    float2 uv = (origin + offset * float2(c.step_x, c.step_y)) /
                float2(c.source_width, c.source_height);
    color = XeClampColor(
        c, root.textures[c.texture_index].view.sample(root.samplers[0].state, uv, level(0.0f)));
  }
  return color * c.color_scale;
}

struct XeDepthOutput {
  float depth [[depth(any)]];
};

fragment XeDepthOutput kCopyDepthPS(XeFullscreenOutput input [[stage_in]],
                                    constant XeCopyRoot& root [[buffer(2)]]) {
  constant XeCopyConstants& c = root.constants;
  float2 offset = input.position.xy - float2(c.dest_x, c.dest_y);
  float2 position = float2(c.origin_x, c.origin_y) + offset * float2(c.step_x, c.step_y);
  XeDepthOutput output;
  output.depth = root.textures[c.texture_index].view.read(uint2(int2(position)), 0).r;
  return output;
}

fragment float4 kResolveColorPS(XeFullscreenOutput input [[stage_in]],
                                constant XeResolveRoot& root [[buffer(2)]]) {
  constant XeCopyConstants& c = root.constants;
  float2 offset = input.position.xy - float2(c.dest_x, c.dest_y);
  uint2 texel =
      uint2(int2(float2(c.origin_x, c.origin_y) + offset * float2(c.step_x, c.step_y)));
  if (c.pack_depth != 0u) {
    uint code = 0u;
    for (uint mask = c.sample_mask; mask != 0u; mask &= mask - 1u) {
      code += XeGetDepthCode(c, root.textures[c.texture_index].view.read(texel, ctz(mask)).r);
    }
    uint stencil = 0u;
    if (c.texture_index_1 != 0u) {
      stencil = root.second_textures[c.texture_index_1].view.read(texel, c.stencil_sample).r;
    }
    return XePackDepth(c, code / popcount(c.sample_mask), stencil);
  }
  float4 color = float4(0.0f);
  for (uint mask = c.sample_mask; mask != 0u; mask &= mask - 1u) {
    color += XeClampColor(c, root.textures[c.texture_index].view.read(texel, ctz(mask)));
  }
  color /= float(popcount(c.sample_mask));
  return color * c.color_scale;
}

fragment XeDepthOutput kResolveDepthPS(XeFullscreenOutput input [[stage_in]],
                                       constant XeResolveRoot& root [[buffer(2)]]) {
  constant XeCopyConstants& c = root.constants;
  float2 offset = input.position.xy - float2(c.dest_x, c.dest_y);
  uint2 texel =
      uint2(int2(float2(c.origin_x, c.origin_y) + offset * float2(c.step_x, c.step_y)));
  float depth = 0.0f;
  uint code = 0u;
  for (uint mask = c.sample_mask; mask != 0u; mask &= mask - 1u) {
    float value = root.textures[c.texture_index].view.read(texel, ctz(mask)).r;
    depth += value;
    code += XeGetDepthCode(c, value);
  }
  uint count = popcount(c.sample_mask);
  XeDepthOutput output;
  output.depth = c.float_depth != 0u ? XeGetCodeDepth(code / count) : depth / float(count);
  return output;
}

struct XePresentConstants {
  uint source_index;
  uint ramp_index;
  packed_float2 source_size;
  packed_float2 texels_per_pixel;
};

typedef XeRoot<XePresentConstants, texture2d<float>, texture2d<float> > XePresentRoot;

static float3 XeApplyGammaRamp(constant XePresentRoot& root, float3 color) {
  texture2d<float> ramp = root.textures[root.constants.ramp_index].view;
  float3 position = saturate(color) * 255.0f;
  uint3 low = uint3(position);
  uint3 high = min(low + 1u, uint3(255u));
  float3 weight = position - float3(low);
  float3 from = float3(ramp.read(uint2(low.r, 0u), 0).r, ramp.read(uint2(low.g, 0u), 0).g,
                       ramp.read(uint2(low.b, 0u), 0).b);
  float3 to = float3(ramp.read(uint2(high.r, 0u), 0).r, ramp.read(uint2(high.g, 0u), 0).g,
                     ramp.read(uint2(high.b, 0u), 0).b);
  return mix(from, to, weight);
}

static float3 XeSampleSource(constant XePresentRoot& root, float2 texcoord) {
  return root.textures[root.constants.source_index]
      .view.sample(root.samplers[0].state, texcoord, level(0.0f))
      .rgb;
}

static float3 XeAverageSource(constant XePresentRoot& root, float2 texcoord) {
  float2 source_size = root.constants.source_size;
  float2 footprint = max(float2(root.constants.texels_per_pixel), float2(1.0f));
  float2 center = texcoord * source_size;
  float2 low = center - footprint * 0.5f;
  float2 high = center + footprint * 0.5f;
  bool2 averages_all = footprint <= float2(XE_MAX_AVERAGED_TEXELS);
  float2 start = select(low, floor(low), averages_all);
  float2 spacing = select(footprint / float(XE_MAX_AXIS_SAMPLES), float2(2.0f), averages_all);
  int2 count = min(int2(ceil((high - start) / spacing)), int2(XE_MAX_AXIS_SAMPLES));
  float4 sum = float4(0.0f);
  for (int y = 0; y < count.y; ++y) {
    for (int x = 0; x < count.x; ++x) {
      float2 middle = start + spacing * (float2(x, y) + 0.5f);
      float2 from = max(low, middle - spacing * 0.5f);
      float2 to = min(high, middle + spacing * 0.5f);
      float2 covered = max(to - from, float2(1.0e-6f));
      float2 position = middle - 0.5f + saturate((to - middle) / covered);
      sum += float4(XeSampleSource(root, position / source_size), 1.0f) * covered.x * covered.y;
    }
  }
  return sum.rgb / sum.a;
}

fragment float4 kPresentPS(XeFullscreenOutput input [[stage_in]], constant XePresentRoot& root [[buffer(2)]]) {
  float3 source;
  if (all(float2(root.constants.texels_per_pixel) <= float2(1.0f))) {
    source = XeSampleSource(root, input.texcoord);
  } else {
    source = XeAverageSource(root, input.texcoord);
  }
  float3 ramp = XeApplyGammaRamp(root, source);
  float3 light =
      mix(ramp / 12.92f, pow((ramp + 0.055f) / 1.055f, float3(2.4f)), step(0.04045f, ramp));
  float3 color =
      mix(light * 4.5f, 1.099f * pow(light, float3(0.45f)) - 0.099f, step(0.018f, light));
  return float4(color, 1.0f);
}

struct XeOverlayConstants {
  uint texture_index;
  uint unused_index_1;
  uint unused_index_2;
  uint unused_index_3;
  float scale_x;
  float scale_y;
  float translate_x;
  float translate_y;
};

typedef XeRoot<XeOverlayConstants, texture2d<float>, texture2d<float> > XeOverlayRoot;

struct XeOverlayInput {
  float2 position [[attribute(0)]];
  float2 texcoord [[attribute(1)]];
  float4 color [[attribute(2)]];
};

struct XeOverlayOutput {
  float4 position [[position]];
  float2 texcoord [[user(TEXCOORD0)]];
  float4 color [[user(COLOR0)]];
};

vertex XeOverlayOutput kOverlayVS(XeOverlayInput input [[stage_in]],
                                  constant XeOverlayRoot& root [[buffer(2)]]) {
  constant XeOverlayConstants& c = root.constants;
  XeOverlayOutput output;
  output.texcoord = input.texcoord;
  output.color = input.color;
  output.position = float4(input.position * float2(c.scale_x, c.scale_y) +
                               float2(c.translate_x, c.translate_y),
                           0.0f, 1.0f);
  return output;
}

fragment float4 kOverlayPS(XeOverlayOutput input [[stage_in]], constant XeOverlayRoot& root [[buffer(2)]]) {
  return input.color * root.textures[root.constants.texture_index]
                           .view.sample(root.samplers[0].state, input.texcoord, level(0.0f));
}
