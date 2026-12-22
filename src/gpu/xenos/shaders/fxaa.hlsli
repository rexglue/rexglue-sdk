// From Xenia, https://github.com/xenia-canary/xenia-canary
// src/xenia/gpu/shaders/fxaa.hlsli
//
// Copyright (c) 2014-2015, NVIDIA CORPORATION. All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions
// are met:
//  * Redistributions of source code must retain the above copyright
//    notice, this list of conditions and the following disclaimer.
//  * Redistributions in binary form must reproduce the above copyright
//    notice, this list of conditions and the following disclaimer in the
//    documentation and/or other materials provided with the distribution.
//  * Neither the name of NVIDIA CORPORATION nor the names of its
//    contributors may be used to endorse or promote products derived
//    from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS ``AS IS'' AND ANY
// EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
// PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR
// CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
// EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
// PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
// PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
// OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
//
// Modified by Tom Clay, 2026 - Only the quality algorithm of FXAA 3.11 for compute shaders, and the
// dispatch from Xenia (Ben Vanik, 2022).

// The shaders that include this define
// - XE_FXAA_SUBPIX, how much aliasing smaller than a pixel is removed, from 0 to 1
// - XE_FXAA_EDGE_THRESHOLD, the contrast of an edge relative to the highest luma
// - XE_FXAA_EDGE_THRESHOLD_MIN, the lowest contrast of an edge
// - XE_FXAA_EXTREME, 1 for smaller steps along an edge

// fxc reports a variable as uninitialized after an early return.
#pragma warning(disable : 4000)

// FXAAConstants in command_processor.h.
cbuffer FXAAConstants : register(b0) {
  uint2 xe_fxaa_size;
  float2 xe_fxaa_size_inv;
};

RWTexture2D<unorm float4> xe_fxaa_dest : register(u0);
Texture2D<float4> xe_fxaa_source : register(t0);
SamplerState xe_sampler_linear_clamp : register(s0);

float4 XeFxaaSample(float2 position) {
  return xe_fxaa_source.SampleLevel(xe_sampler_linear_clamp, position, 0.0f);
}

// Moves the ends that have not left the edge by a number of pixels.
#define XE_FXAA_MOVE_ENDS(pixels) \
  if (!done_n) end_n.x -= span_step.x * (pixels); \
  if (!done_n) end_n.y -= span_step.y * (pixels); \
  is_searching = !done_n || !done_p; \
  if (!done_p) end_p.x += span_step.x * (pixels); \
  if (!done_p) end_p.y += span_step.y * (pixels);

// Each step is in the block of the one before.
#define XE_FXAA_STEP(pixels) \
  if (is_searching) { \
    if (!done_n) luma_end_n = XeFxaaSample(end_n).w; \
    if (!done_p) luma_end_p = XeFxaaSample(end_p).w; \
    if (!done_n) luma_end_n = luma_end_n - luma_pair * 0.5f; \
    if (!done_p) luma_end_p = luma_end_p - luma_pair * 0.5f; \
    done_n = abs(luma_end_n) >= gradient_scaled; \
    done_p = abs(luma_end_p) >= gradient_scaled; \
    XE_FXAA_MOVE_ENDS(pixels)

float3 XeFxaa(float2 position) {
  float4 color = XeFxaaSample(position);
  float luma = color.w;
  float4 lumas_a = xe_fxaa_source.GatherAlpha(xe_sampler_linear_clamp, position);
  float4 lumas_b = xe_fxaa_source.GatherAlpha(xe_sampler_linear_clamp, position, int2(-1, -1));
  float luma_e = lumas_a.z;
  float luma_s = lumas_a.x;
  float luma_se = lumas_a.y;
  float luma_nw = lumas_b.w;
  float luma_n = lumas_b.z;
  float luma_w = lumas_b.x;

  float highest_sm = max(luma_s, luma);
  float lowest_sm = min(luma_s, luma);
  float highest_esm = max(luma_e, highest_sm);
  float lowest_esm = min(luma_e, lowest_sm);
  float highest_wn = max(luma_n, luma_w);
  float lowest_wn = min(luma_n, luma_w);
  float highest = max(highest_wn, highest_esm);
  float lowest = min(lowest_wn, lowest_esm);
  float threshold = highest * XE_FXAA_EDGE_THRESHOLD;
  float range = highest - lowest;
  threshold = max(XE_FXAA_EDGE_THRESHOLD_MIN, threshold);
  bool is_edge = range >= threshold;
  if (!is_edge) {
    return color.rgb;
  }

  float luma_ne =
      xe_fxaa_source.SampleLevel(xe_sampler_linear_clamp, position, 0.0f, int2(1, -1)).w;
  float luma_sw =
      xe_fxaa_source.SampleLevel(xe_sampler_linear_clamp, position, 0.0f, int2(-1, 1)).w;

  // The direction of the edge.
  float luma_ns = luma_n + luma_s;
  float luma_we = luma_w + luma_e;
  float range_rcp = 1.0f / range;
  float luma_nswe = luma_ns + luma_we;
  float horizontal_1 = (-2.0f * luma) + luma_ns;
  float vertical_1 = (-2.0f * luma) + luma_we;
  float luma_nese = luma_ne + luma_se;
  float luma_nwne = luma_nw + luma_ne;
  float horizontal_2 = (-2.0f * luma_e) + luma_nese;
  float vertical_2 = (-2.0f * luma_n) + luma_nwne;
  float luma_nwsw = luma_nw + luma_sw;
  float luma_swse = luma_sw + luma_se;
  float horizontal_4 = (abs(horizontal_1) * 2.0f) + abs(horizontal_2);
  float vertical_4 = (abs(vertical_1) * 2.0f) + abs(vertical_2);
  float horizontal_3 = (-2.0f * luma_w) + luma_nwsw;
  float vertical_3 = (-2.0f * luma_s) + luma_swse;
  float horizontal = abs(horizontal_3) + horizontal_4;
  float vertical = abs(vertical_3) + vertical_4;
  float luma_corners = luma_nwsw + luma_nese;
  float pixel_step = xe_fxaa_size_inv.x;
  bool is_horizontal = horizontal >= vertical;
  float subpix_a = luma_nswe * 2.0f + luma_corners;

  // The side of the pixel with the higher contrast.
  if (!is_horizontal) luma_n = luma_w;
  if (!is_horizontal) luma_s = luma_e;
  if (is_horizontal) pixel_step = xe_fxaa_size_inv.y;
  float subpix_b = (subpix_a * (1.0f / 12.0f)) - luma;
  float gradient_n = luma_n - luma;
  float gradient_s = luma_s - luma;
  float luma_pair = luma_n + luma;
  float luma_pair_s = luma_s + luma;
  bool is_pair_n = abs(gradient_n) >= abs(gradient_s);
  float gradient = max(abs(gradient_n), abs(gradient_s));
  if (is_pair_n) pixel_step = -pixel_step;
  float subpix_c = saturate(abs(subpix_b) * range_rcp);

  // The ends of the edge, searched for along the border of the two pixels.
  float2 border = position;
  float2 span_step;
  span_step.x = (!is_horizontal) ? 0.0f : xe_fxaa_size_inv.x;
  span_step.y = (is_horizontal) ? 0.0f : xe_fxaa_size_inv.y;
  if (!is_horizontal) border.x += pixel_step * 0.5f;
  if (is_horizontal) border.y += pixel_step * 0.5f;
  float2 end_n;
  end_n.x = border.x - span_step.x;
  end_n.y = border.y - span_step.y;
  float2 end_p;
  end_p.x = border.x + span_step.x;
  end_p.y = border.y + span_step.y;
  float subpix_d = (-2.0f * subpix_c) + 3.0f;
  float luma_end_n = XeFxaaSample(end_n).w;
  float subpix_e = subpix_c * subpix_c;
  float luma_end_p = XeFxaaSample(end_p).w;
  if (!is_pair_n) luma_pair = luma_pair_s;
  float gradient_scaled = gradient * 1.0f / 4.0f;
  float luma_from_pair = luma - luma_pair * 0.5f;
  float subpix_f = subpix_d * subpix_e;
  bool is_below_pair = luma_from_pair < 0.0f;
  luma_end_n -= luma_pair * 0.5f;
  luma_end_p -= luma_pair * 0.5f;
  bool done_n = abs(luma_end_n) >= gradient_scaled;
  bool done_p = abs(luma_end_p) >= gradient_scaled;
  bool is_searching;
#if XE_FXAA_EXTREME
  XE_FXAA_MOVE_ENDS(1.0f)
  XE_FXAA_STEP(1.0f)
  XE_FXAA_STEP(1.0f)
  XE_FXAA_STEP(1.0f)
  XE_FXAA_STEP(1.5f)
  XE_FXAA_STEP(2.0f)
  XE_FXAA_STEP(2.0f)
  XE_FXAA_STEP(2.0f)
  XE_FXAA_STEP(2.0f)
  XE_FXAA_STEP(4.0f)
  XE_FXAA_STEP(8.0f)
  }}}}}}}}}}
#else
  XE_FXAA_MOVE_ENDS(1.5f)
  XE_FXAA_STEP(2.0f)
  XE_FXAA_STEP(4.0f)
  XE_FXAA_STEP(12.0f)
  }}}
#endif

  // Samples toward the other side of the border, by the distance to the nearer end.
  float distance_n = position.x - end_n.x;
  float distance_p = end_p.x - position.x;
  if (!is_horizontal) distance_n = position.y - end_n.y;
  if (!is_horizontal) distance_p = end_p.y - position.y;
  bool is_good_n = (luma_end_n < 0.0f) != is_below_pair;
  float span_length = distance_p + distance_n;
  bool is_good_p = (luma_end_p < 0.0f) != is_below_pair;
  float span_length_rcp = 1.0f / span_length;
  bool is_nearer_n = distance_n < distance_p;
  float nearest = min(distance_n, distance_p);
  bool is_good = is_nearer_n ? is_good_n : is_good_p;
  float subpix_g = subpix_f * subpix_f;
  float offset = (nearest * (-span_length_rcp)) + 0.5f;
  float subpix_h = subpix_g * XE_FXAA_SUBPIX;
  offset = max(is_good ? offset : 0.0f, subpix_h);
  if (!is_horizontal) position.x += offset * pixel_step;
  if (is_horizontal) position.y += offset * pixel_step;
  return XeFxaaSample(position).rgb;
}

[numthreads(16, 8, 1)] void main(uint3 xe_thread_id : SV_DispatchThreadID) {
  [branch] if (any(xe_thread_id.xy >= xe_fxaa_size)) {
    return;
  }
  xe_fxaa_dest[xe_thread_id.xy] =
      float4(XeFxaa((float2(xe_thread_id.xy) + 0.5f) * xe_fxaa_size_inv), 1.0f);
}
