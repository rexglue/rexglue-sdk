/**
 * @file        tests/unit/gpu/hlsl_execution_host_fetch_test.cpp
 * @brief       The fetches with host samplers against the exact fetches and the console captures
 *
 * The bound of a component of a case is computed before the run:
 *
 *     decode  = 2^-22 * max(|expected|, 1)
 *     bound   = contrast * 2^-p + levels * 2^-m + curve + decode
 *
 * `contrast` is the largest difference between the texels that the console blends within one mip
 * level, after the swizzle, the sign mode and the exponent bias. `p` is the subtexel precision of
 * the device. `levels` is the largest difference between the texels of the two mip levels of a
 * blend, and `m` the mipmap precision of the device. `curve` applies to gamma components and is
 * the difference between the curve of the blended stored texels and the blend of the curves.
 * A point fetch or a coordinate at a texel center blends nothing and has the bound `decode`, except
 * in the gamma sign mode. The console rounds the linear value of a single texel half up to a whole
 * 255th (TextureGammaCodeEmitter::Byte), floor(u + 0.5) / 255 for the value u / 255 of the curve,
 * and a host fetch applies the curve without the rounding. The two differ by at most half of a
 * 255th, and the bound of such a component is 0.5 / 255 + decode.
 *
 * A fetch that is compared with an exact fetch adds the last rounding of the console, which a host
 * fetch leaves out. The console rounds the value s / (2^k - 1) of a fixed component to the grid of
 * 2^-2k (ConvertTextureFraction), at most 2^-(2k+1) from that value, and applies the exponent bias
 * after it. k is the bits of the field, 8, or 5 and 6 for 5_6_5, without the sign bit for a signed
 * component. A float component is not rounded. llvmpipe expands the fields of 5_6_5 to 8 bits by
 * bit replication, and on it the expected value of such a component is the replicated one, with the
 * bound `decode`.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/texture.h>

#include "gpu/blend_records.h"
#include "gpu/console_records.h"
#include "gpu/console_view.h"
#include "gpu/filter_records.h"
#include "gpu/hlsl_device.h"
#include "gpu/hlsl_execution.h"
#include "gpu/lod_records.h"
#include "gpu/texel_fetch_records.h"
#include "gpu/xenos/texture_border_color.h"
#include "gpu/xenos/texture_value_rows.h"
#include "xenos/shader/texture_host_value_code.h"

namespace {

using rex::f32;
using rex::u16;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::ConsoleRecords;
using rex::test::ConsoleTexture;
using rex::test::CountDrawRecords;
using rex::test::Float4;
using rex::test::HLSLCompiler;
using rex::test::HLSLDevice;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLSampler;
using rex::test::HLSLTexture;
using rex::test::ReadConsoleRecords;
using rex::xenos::ClampMode;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;
using rex::xenos::TextureFetch;
using rex::xenos::TextureFilter;
using rex::xenos::TextureFormat;
using rex::xenos::TextureSign;

/** The float constants of one case. */
constexpr u32 kConstantsPerCase = 5;
constexpr u32 kCasesPerDraw = 256 / kConstantsPerCase;
constexpr u32 kIdentitySwizzle = 0xD10;

constexpr const char* kShader = R"(
#include "rexglue_shader.hlsli"
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1)
{
    uint4 first = readVertexConstant(id * 5u);
    uint4 second = readVertexConstant(id * 5u + 1u);
    uint4 third = readVertexConstant(id * 5u + 2u);
    uint4 fourth = readVertexConstant(id * 5u + 3u);
    uint4 filters = readVertexConstant(id * 5u + 4u);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    bool isUnnormalized = (third.w & 1u) != 0u;
    bool hasRegisterLOD = (third.w & 2u) != 0u;
    rexGradients gradients = rexMakeGradients(uint3(0u, 0u, 0u), uint3(0u, 0u, 0u));
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    o0 = tfetch2DFetchConstant(third.x, third.y, fetch, asfloat(second.zw), isUnnormalized, fourth.zw, filters,
                  false, gradients, hasRegisterLOD, fourth.x, fourth.y);
    o1 = float4(0.0, 0.0, 0.0, 0.0);
    REX_BRANCH if ((third.w & 4u) != 0u)
    {
        o1 = tfetch2DExact(third.z, third.y, fetch, asfloat(second.zw), isUnnormalized, fourth.zw,
                           filters, false, gradients, hasRegisterLOD, fourth.x, fourth.y);
    }
}
)";

/** One fetch with a host sampler, and the console result that it is measured against. */
struct Case {
  std::array<u32, 6> constant = {};
  /** The float32 bits of the coordinates. */
  u32 x = 0;
  u32 y = 0;
  /** The descriptor indexes of the float view, the sampler and the integer view. */
  u32 view = 0;
  u32 sampler = 0;
  u32 exact_view = 0;
  bool is_unnormalized = true;
  bool has_register_lod = false;
  /** The exact fetch of the same run gives the expected result. */
  bool is_compared_with_exact = false;
  u32 register_lod = 0;
  u32 lod_bias = 0;
  std::array<u32, 2> offset = {};
  /** The magnification, the minification, the mip and the anisotropy filter. */
  std::array<u32, 4> filters = {0, 0, 2, 0};
  /** The console result, when no exact fetch gives it. */
  std::array<u32, 4> expected = {};
  /** Bit k is set when the case checks component k. */
  u32 mask = 0xF;
  /** contrast * 2^-p + levels * 2^-m + curve of each component, without the decode term. */
  Float4 blend_bound = {};
  /** The bits of a component whose expected value llvmpipe replicates to 8 bits, or 0. */
  std::array<u32, 4> replicated_bits = {};
  /** A case of a known difference from the CPU model. */
  bool is_skipped = false;
};

/** The cases of one fixture. */
struct Fixture {
  std::string name;
  size_t first = 0;
  size_t end = 0;
};

/** A decoded 2D texture: the four host channels of every texel of every level. */
struct HostTexels {
  u32 width = 1;
  u32 height = 1;
  std::vector<std::vector<Float4>> levels;

  u32 GetWidth(u32 level) const { return std::max(width >> level, u32{1}); }
  u32 GetHeight(u32 level) const { return std::max(height >> level, u32{1}); }
};

f32 DecodeHalf(u16 value) {
  const u32 sign = static_cast<u32>(value & 0x8000) << 16;
  const u32 exponent = (value >> 10) & 0x1F;
  const u32 mantissa = value & 0x3FF;
  if (exponent == 0) {
    const f32 denormal = static_cast<f32>(mantissa) / static_cast<f32>(1 << 24);
    return sign != 0 ? -denormal : denormal;
  }
  return std::bit_cast<f32>(sign | (exponent + 112) << 23 | mantissa << 13);
}

/** Decodes the texels of a float view in its host format, before the component mapping. */
HostTexels DecodeHostView(const HLSLTexture& view) {
  HostTexels texels;
  texels.width = view.width;
  texels.height = view.height;
  for (u32 level = 0; level < view.mip_count; ++level) {
    const u32 width = texels.GetWidth(level);
    const u32 height = texels.GetHeight(level);
    const std::vector<u8>& bytes = view.subresources[level];
    const rex::test::HLSLHostFormat format = view.format;
    std::vector<Float4>& values = texels.levels.emplace_back(size_t{width} * height);
    for (size_t i = 0; i < values.size(); ++i) {
      Float4& value = values[i];
      if (format == rex::test::kHLSLR8G8B8A8Unorm || format == rex::test::kHLSLR8G8B8A8Snorm) {
        for (u32 component = 0; component < 4; ++component) {
          const u8 stored = bytes[i * 4 + component];
          value[component] =
              format == rex::test::kHLSLR8G8B8A8Unorm
                  ? static_cast<f32>(stored) / 255.0f
                  : std::max(static_cast<f32>(static_cast<rex::i8>(stored)) / 127.0f, -1.0f);
        }
      } else if (format == rex::test::kHLSLB5G6R5Unorm) {
        u16 stored;
        std::memcpy(&stored, bytes.data() + i * 2, sizeof(stored));
        value = {static_cast<f32>(stored >> 11) / 31.0f,
                 static_cast<f32>((stored >> 5) & 63) / 63.0f,
                 static_cast<f32>(stored & 31) / 31.0f, 1.0f};
      } else if (format == rex::test::kHLSLR16G16B16A16Float) {
        std::array<u16, 4> stored;
        std::memcpy(stored.data(), bytes.data() + i * 8, sizeof(stored));
        for (u32 component = 0; component < 4; ++component) {
          value[component] = DecodeHalf(stored[component]);
        }
      } else {
        REQUIRE(format == rex::test::kHLSLR32Float);
        f32 stored;
        std::memcpy(&stored, bytes.data() + i * 4, sizeof(stored));
        value = {stored, 0.0f, 0.0f, 1.0f};
      }
    }
  }
  return texels;
}

/** The index of a texel along one axis, or -1 for the border. */
rex::i32 AddressTexel(rex::i32 index, rex::i32 size, ClampMode mode) {
  switch (mode) {
    case ClampMode::kRepeat:
      return ((index % size) + size) % size;
    case ClampMode::kMirroredRepeat: {
      const rex::i32 wrapped = ((index % (2 * size)) + 2 * size) % (2 * size);
      return wrapped < size ? wrapped : 2 * size - 1 - wrapped;
    }
    case ClampMode::kClampToEdge:
      return std::clamp(index, 0, size - 1);
    case ClampMode::kMirrorClampToEdge:
      return std::min(index < 0 ? -1 - index : index, size - 1);
    case ClampMode::kMirrorClampToHalfway:
    case ClampMode::kMirrorClampToBorder:
      index = index < 0 ? -1 - index : index;
      return index < size ? index : -1;
    default:
      return index >= 0 && index < size ? index : -1;
  }
}

/** The steps of the sign modes on the CPU. */
struct ValueSteps {
  rex::gpu::fetch::CPUValueCodeEmitter emitter;

  f32 Gamma(f32 value) {
    rex::gpu::fetch::HostValueCodeEmitter values(emitter);
    return values.GammaUnit(values.GammaLinear(value));
  }
  f32 Biased(f32 value) {
    rex::gpu::fetch::HostValueCodeEmitter values(emitter);
    return values.BiasedUnit(value);
  }
};

/** The host channel, the sign mode and the exponent bias of one result component. */
struct Component {
  u32 source = 0;
  TextureSign sign = TextureSign::kUnsigned;
  f32 scale = 1.0f;
  /** Host channel, or 4 for 0 and 5 for 1. */
  u32 channel = 0;

  f32 Stored(const Float4& texel) const {
    return channel < 4 ? texel[channel] : static_cast<f32>(channel - 4);
  }
  f32 Value(const Float4& texel) const {
    f32 value = Stored(texel);
    if (source >= 4) {
      return value;
    }
    ValueSteps steps;
    if (sign == TextureSign::kUnsignedBiased) {
      value = steps.Biased(value);
    } else if (sign == TextureSign::kGamma) {
      value = steps.Gamma(value);
    }
    return value * scale;
  }
};

std::array<Component, 4> GetComponents(const TextureFetch& fetch, u32 host_swizzle) {
  const std::array<TextureSign, 4> signs = {fetch.sign_x, fetch.sign_y, fetch.sign_z, fetch.sign_w};
  std::array<Component, 4> components;
  for (u32 i = 0; i < 4; ++i) {
    Component& component = components[i];
    component.source = (fetch.swizzle >> (3 * i)) & 7;
    component.channel = (host_swizzle >> (3 * i)) & 7;
    if (component.source < 4) {
      component.sign = signs[component.source];
      component.scale = std::ldexp(1.0f, fetch.exp_adjust);
    }
  }
  return components;
}

/** The texels of one mip level that the console blends, and their weights. */
struct Taps {
  std::vector<Float4> texels;
  std::vector<f32> weights;
};

/** The textures, the samplers and the cases of one run. */
class Batch {
 public:
  explicit Batch(u32 subtexel_bits, u32 mip_bits)
      : subtexel_step_(std::ldexp(1.0f, -static_cast<int>(subtexel_bits))),
        mip_step_(std::ldexp(1.0f, -static_cast<int>(mip_bits))) {}

  u32 AddView(HLSLTexture view) {
    view.descriptor_index = static_cast<u32>(texels_.size());
    texels_.push_back(DecodeHostView(view));
    swizzles_.push_back(view.swizzle);
    textures_.push_back(std::move(view));
    return static_cast<u32>(texels_.size() - 1);
  }

  u32 AddExactView(HLSLTexture view) {
    view.descriptor_index = exact_view_count_++;
    textures_.push_back(std::move(view));
    return exact_view_count_ - 1;
  }

  /** The sampler of a fetch constant with the filters of the instruction over its own. */
  u32 AddSampler(TextureFetch fetch, const std::array<u32, 4>& filters) {
    if (filters[0] != 3) {
      fetch.mag_filter = static_cast<TextureFilter>(filters[0]);
    }
    if (filters[1] != 3) {
      fetch.min_filter = static_cast<TextureFilter>(filters[1]);
    }
    if (filters[2] != 3) {
      fetch.mip_filter = static_cast<TextureFilter>(filters[2]);
    }
    const HLSLSampler sampler = rex::test::MakeConsoleSampler(0, fetch);
    const auto key =
        std::make_tuple(sampler.clamp_x, sampler.clamp_y, sampler.mag_linear, sampler.min_linear,
                        sampler.mip_linear, sampler.aniso_filter, sampler.is_base_map,
                        sampler.border_color, sampler.force_w_to_max, sampler.mip_min_level);
    const auto [found, is_new] = sampler_indexes_.emplace(key, static_cast<u32>(samplers_.size()));
    if (is_new) {
      samplers_.push_back(sampler);
      samplers_.back().descriptor_index = found->second;
    }
    return found->second;
  }

  /** Adds the cases of a fixture and computes their bounds. */
  void Add(std::string name, std::vector<Case> cases) {
    Fixture& fixture = fixtures_.emplace_back();
    fixture.name = std::move(name);
    fixture.first = cases_.size();
    for (Case& item : cases) {
      if (!item.is_compared_with_exact) {
        ComputeBound(item);
      }
      cases_.push_back(item);
    }
    fixture.end = cases_.size();
  }

  /**
   * Runs every case in one run and prints for each fixture the largest error, the cases above
   * the decode term and the cases above the bound.
   *
   * @param check_bound Requires every case that is not skipped to be within its bound.
   */
  void Run(const rex::xenos::ShaderBindingLayout& layout, HLSLDevice& device, bool check_bound) {
    HLSLCompiler compiler(layout);
    const std::vector<u8> shader = compiler.Compile(kShader, ShaderContainerType::kVertex);
    HLSLRun run;
    run.vertex_shader = shader;
    run.textures = std::move(textures_);
    run.samplers = samplers_;
    if (rex::test::kHLSLRunTarget == rexglue::cli::ShaderTarget::kMetal) {
      // A case that reads a border color that a Metal sampler lacks is not measured, and its
      // sampler takes the edge texel.
      for (Case& item : cases_) {
        item.is_skipped =
            item.is_skipped || (item.sampler < samplers_.size() &&
                                rex::test::ReadsCustomBorderColor(samplers_[item.sampler]));
      }
      for (HLSLSampler& sampler : run.samplers) {
        if (rex::test::ReadsCustomBorderColor(sampler)) {
          sampler.clamp_x = ClampMode::kClampToEdge;
          sampler.clamp_y = ClampMode::kClampToEdge;
          sampler.clamp_z = ClampMode::kClampToEdge;
        }
      }
    }
    const std::vector<u8> shared = rex::test::HLSLSharedConstants(layout).GetBytes();
    size_t count = 0;
    for (size_t first = 0; first < cases_.size(); first += count) {
      count = CountDrawRecords(first, cases_.size(), kCasesPerDraw, [this](size_t i) {
        return std::make_tuple(cases_[i].view, cases_[i].sampler, cases_[i].exact_view);
      });
      HLSLDraw& draw = run.draws.emplace_back();
      draw.vertex_count = static_cast<u32>(count);
      draw.shared_constants = shared;
      for (size_t i = first; i < first + count; ++i) {
        const Case& item = cases_[i];
        const u32 marks = static_cast<u32>(item.is_unnormalized) |
                          static_cast<u32>(item.has_register_lod) << 1 |
                          static_cast<u32>(item.is_compared_with_exact) << 2;
        const std::array<u32, 6>& words = item.constant;
        for (const Bits4& constant :
             {Bits4{words[0], words[1], words[2], words[3]},
              Bits4{words[4], words[5], item.x, item.y},
              Bits4{item.view, item.sampler, item.exact_view, marks},
              Bits4{item.register_lod, item.lod_bias, item.offset[0], item.offset[1]},
              Bits4{item.filters}}) {
          draw.vertex_constants.push_back(rex::test::FromBits(constant));
        }
      }
    }
    const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
    REQUIRE(vertices.size() == cases_.size());
    for (const Fixture& fixture : fixtures_) {
      Report(fixture, vertices, check_bound);
    }
  }

 private:
  void Report(const Fixture& fixture, std::span<const std::vector<Float4>> vertices,
              bool check_bound) const {
    size_t measured = 0;
    size_t above_decode = 0;
    size_t above_bound = 0;
    size_t skipped = 0;
    f32 largest = 0.0f;
    std::string first_above;
    for (size_t i = fixture.first; i < fixture.end; ++i) {
      const Case& item = cases_[i];
      const Float4& actual = vertices[i][1];
      Float4 expected;
      for (u32 c = 0; c < 4; ++c) {
        expected[c] =
            item.is_compared_with_exact ? vertices[i][2][c] : std::bit_cast<f32>(item.expected[c]);
        if (item.replicated_bits[c] != 0) {
          expected[c] = rex::test::ReplicateTo8Bits(expected[c], item.replicated_bits[c]);
        }
      }
      bool is_finite = true;
      for (u32 c = 0; c < 4; ++c) {
        is_finite = is_finite && (!(item.mask >> c & 1) || std::isfinite(expected[c]));
      }
      if (item.is_skipped || !is_finite) {
        ++skipped;
        continue;
      }
      ++measured;
      bool is_above_decode = false;
      bool is_above_bound = false;
      for (u32 c = 0; c < 4; ++c) {
        if (!(item.mask >> c & 1)) {
          continue;
        }
        const f32 decode = std::ldexp(std::max(std::abs(expected[c]), 1.0f), -22);
        const f32 error = std::abs(actual[c] - expected[c]);
        // A NaN result is above every bound.
        largest = std::isnan(error) ? error : std::max(largest, error);
        is_above_decode = is_above_decode || !(error <= decode);
        is_above_bound = is_above_bound || !(error <= item.blend_bound[c] + decode);
        if (first_above.empty() && !(error <= item.blend_bound[c] + decode)) {
          first_above = std::format(
              "; first above: case {} component {} expected {} actual {} bound {}",
              i - fixture.first, c, expected[c], actual[c], item.blend_bound[c] + decode);
        }
      }
      above_decode += is_above_decode;
      above_bound += is_above_bound;
    }
    const std::string summary = std::format(
        "{}: {} cases, largest error {}, {} above 2^-22, {} above the bound, {} skipped{}",
        fixture.name, measured, largest, above_decode, above_bound, skipped, first_above);
    WARN(summary);
    CHECK(measured != 0);
    if (check_bound) {
      INFO(summary);
      CHECK(above_bound == 0);
    }
  }

  /** The texels of a level that the console blends at a coordinate. */
  Taps GetTaps(const Case& item, const TextureFetch& fetch, u32 level, bool is_linear) const {
    const HostTexels& texture = texels_[item.view];
    const std::array<u32, 2> size = {texture.GetWidth(level), texture.GetHeight(level)};
    const std::array<u32, 2> base_size = {texture.width, texture.height};
    const std::array<u32, 2> bits = {item.x, item.y};
    const std::array<ClampMode, 2> modes = {fetch.clamp_x, fetch.clamp_y};
    std::array<std::array<rex::i32, 2>, 2> index = {};
    std::array<f32, 2> fraction = {};
    for (u32 axis = 0; axis < 2; ++axis) {
      f32 coordinate = std::bit_cast<f32>(bits[axis]);
      if (item.is_unnormalized) {
        coordinate /= static_cast<f32>(base_size[axis]);
      }
      coordinate += static_cast<f32>(static_cast<rex::i32>(item.offset[axis])) * 0.5f /
                    static_cast<f32>(base_size[axis]);
      const f32 position = coordinate * static_cast<f32>(size[axis]) - (is_linear ? 0.5f : 0.0f);
      const f32 whole = std::floor(position);
      fraction[axis] = is_linear ? position - whole : 0.0f;
      for (u32 tap = 0; tap < 2; ++tap) {
        index[axis][tap] = AddressTexel(static_cast<rex::i32>(whole) + static_cast<rex::i32>(tap),
                                        static_cast<rex::i32>(size[axis]), modes[axis]);
      }
    }
    const Float4 border =
        rex::gpu::GetTextureBorderColor(fetch.border_color, fetch.force_bc_w_to_max != 0);
    Taps taps;
    for (u32 y = 0; y < (is_linear ? 2u : 1u); ++y) {
      for (u32 x = 0; x < (is_linear ? 2u : 1u); ++x) {
        const rex::i32 column = index[0][x];
        const rex::i32 row = index[1][y];
        taps.texels.push_back(column < 0 || row < 0
                                  ? border
                                  : texture.levels[level][size_t{static_cast<u32>(row)} * size[0] +
                                                          static_cast<u32>(column)]);
        taps.weights.push_back((x ? fraction[0] : 1.0f - fraction[0]) *
                               (y ? fraction[1] : 1.0f - fraction[1]));
      }
    }
    return taps;
  }

  /** Computes contrast * 2^-p + levels * 2^-m + curve of the components of a case. */
  void ComputeBound(Case& item) const {
    const TextureFetch fetch = std::bit_cast<TextureFetch>(item.constant);
    const HostTexels& texture = texels_[item.view];
    u32 mip_min = 0;
    u32 mip_max = 0;
    rex::xenos::GetSubresourcesFromFetchConstant(fetch, nullptr, nullptr, nullptr, nullptr, nullptr,
                                                 &mip_min, &mip_max);
    const u32 highest = static_cast<u32>(texture.levels.size()) - 1;
    mip_min = std::min(mip_min, highest);
    mip_max = std::max(std::min(mip_max, highest), mip_min);

    f32 lod = item.has_register_lod ? std::bit_cast<f32>(item.register_lod) : 0.0f;
    lod += static_cast<f32>(static_cast<rex::i32>(item.lod_bias)) / 16.0f +
           static_cast<f32>(fetch.lod_bias) / 32.0f;
    const u32 mip_filter =
        item.filters[2] == 3 ? static_cast<u32>(fetch.mip_filter) : item.filters[2];
    std::array<u32, 2> levels = {mip_min, mip_min};
    f32 level_weight = 0.0f;
    if (mip_filter != 2) {
      const f32 clamped = std::clamp(lod, static_cast<f32>(mip_min), static_cast<f32>(mip_max));
      if (mip_filter == 0) {
        levels.fill(static_cast<u32>(std::lround(clamped)));
      } else {
        levels = {static_cast<u32>(clamped), std::min(static_cast<u32>(clamped) + 1, mip_max)};
        level_weight = clamped - std::floor(clamped);
      }
    }
    const u32 size_filter = lod <= 0.0f ? item.filters[0] : item.filters[1];
    const bool is_linear =
        (size_filter == 3 ? static_cast<u32>(lod <= 0.0f ? fetch.mag_filter : fetch.min_filter)
                          : size_filter) == 1;

    const Taps first = GetTaps(item, fetch, levels[0], is_linear);
    const Taps second = GetTaps(item, fetch, levels[1], is_linear);
    const std::array<Component, 4> components = GetComponents(fetch, swizzles_[item.view]);
    for (u32 c = 0; c < 4; ++c) {
      const Component& component = components[c];
      f32 contrast = 0.0f;
      f32 level_contrast = 0.0f;
      f32 curve = 0.0f;
      for (const Taps* taps : {&first, &second}) {
        for (const Float4& a : taps->texels) {
          for (const Float4& b : taps->texels) {
            contrast = std::max(contrast, std::abs(component.Value(a) - component.Value(b)));
          }
        }
      }
      if (level_weight != 0.0f) {
        for (const Float4& a : first.texels) {
          for (const Float4& b : second.texels) {
            level_contrast =
                std::max(level_contrast, std::abs(component.Value(a) - component.Value(b)));
          }
        }
      }
      if (component.source < 4 && component.sign == TextureSign::kGamma) {
        Float4 blended_stored = {};
        f32 blended_linear = 0.0f;
        const auto blend = [&](const Taps& taps, f32 weight) {
          for (size_t t = 0; t < taps.texels.size(); ++t) {
            blended_stored[0] += weight * taps.weights[t] * component.Stored(taps.texels[t]);
            blended_linear += weight * taps.weights[t] * component.Value(taps.texels[t]);
          }
        };
        blend(first, 1.0f - level_weight);
        blend(second, level_weight);
        ValueSteps steps;
        curve = std::abs(steps.Gamma(blended_stored[0]) * component.scale - blended_linear);
      }
      item.blend_bound[c] = contrast * subtexel_step_ + level_contrast * mip_step_ + curve;
    }
  }

  f32 subtexel_step_;
  f32 mip_step_;
  std::vector<HLSLTexture> textures_;
  std::vector<HostTexels> texels_;
  std::vector<u32> swizzles_;
  u32 exact_view_count_ = 0;
  std::vector<HLSLSampler> samplers_;
  std::map<std::tuple<ClampMode, ClampMode, bool, bool, bool, rex::xenos::AnisoFilter, bool,
                      rex::xenos::BorderColor, bool, u32>,
           u32>
      sampler_indexes_;
  std::vector<Case> cases_;
  std::vector<Fixture> fixtures_;
};

/** A 2D texture with one level in console memory, written from the units of its rows. */
struct LinearTexture {
  ConsoleTexture texture;
  std::vector<u8> base;
  std::vector<u8> mips;

  LinearTexture(TextureFormat format, u32 width, u32 height, u32 highest_level = 0) {
    texture.format = format;
    texture.width = width;
    texture.height = height;
    texture.pitch = (width + 31) & ~u32{31};
    texture.highest_level = highest_level;
    const rex::xenos::GuestTextureLayout layout = texture.GetLayout();
    base.resize(layout.base.array_layer_stride_bytes);
    mips.resize(layout.mips_total_extent_bytes);
  }

  /** Writes the units of a level, row after row without padding. */
  void Write(u32 level, std::span<const u8> units) {
    const rex::xenos::TextureViewFormat view = rex::xenos::GetTextureViewFormat(texture.format);
    const u32 width =
        (std::max(texture.width >> level, u32{1}) + view.unit_width - 1) / view.unit_width;
    const u32 height =
        (std::max(texture.height >> level, u32{1}) + view.unit_height - 1) / view.unit_height;
    REQUIRE(units.size() == size_t{width} * height * view.stored_bytes);
    const rex::test::ConsoleLevel place =
        rex::test::FindConsoleLevel(texture, texture.GetLayout(), level);
    std::vector<u8>& memory = place.is_in_base ? base : mips;
    const size_t row_bytes = size_t{width} * view.stored_bytes;
    for (u32 y = 0; y < height; ++y) {
      const size_t offset = place.offset + size_t{place.y + y} * place.row_pitch_bytes +
                            size_t{place.x} * view.stored_bytes;
      REQUIRE(offset + row_bytes <= memory.size());
      std::memcpy(memory.data() + offset, units.data() + y * row_bytes, row_bytes);
    }
  }

  u32 AddView(Batch& batch, const std::array<u32, 6>& constant) const {
    return batch.AddView(rex::test::MakeConsoleHostView(0, texture, base, mips,
                                                        std::bit_cast<TextureFetch>(constant)));
  }
};

std::span<const u8> GetBytes(std::span<const u32> words) {
  return {reinterpret_cast<const u8*>(words.data()), words.size_bytes()};
}

/** The fetch constant of a 2D texture with one level, without filters. */
std::array<u32, 6> MakeConstant(TextureFormat format, u32 width, u32 height, ClampMode clamp,
                                TextureSign sign) {
  TextureFetch fetch = {};
  fetch.sign_x = sign;
  fetch.sign_y = sign;
  fetch.sign_z = sign;
  fetch.sign_w = sign;
  fetch.clamp_x = clamp;
  fetch.clamp_y = clamp;
  fetch.pitch = ((width + 31) & ~u32{31}) / 32;
  fetch.format = format;
  fetch.base_address = 1;
  fetch.size_2d.width = width - 1;
  fetch.size_2d.height = height - 1;
  fetch.swizzle = kIdentitySwizzle;
  fetch.dimension = rex::xenos::DataDimension::k2DOrStacked;
  return std::bit_cast<std::array<u32, 6>>(fetch);
}

/** True for a known difference: a mirrored clamp mode at a texel boundary below 0. */
bool IsMirrorBoundary(const Case& item) {
  const TextureFetch fetch = std::bit_cast<TextureFetch>(item.constant);
  const auto is_boundary = [&item](ClampMode mode, u32 bits, u32 size) {
    if (mode != ClampMode::kMirrorClampToHalfway && mode != ClampMode::kMirrorClampToBorder) {
      return false;
    }
    const f32 value = std::bit_cast<f32>(bits);
    const f32 texels = item.is_unnormalized ? value : value * static_cast<f32>(size);
    return texels < 0.0f && texels == std::floor(texels);
  };
  return is_boundary(fetch.clamp_x, item.x, fetch.size_2d.width + 1) ||
         is_boundary(fetch.clamp_y, item.y, fetch.size_2d.height + 1);
}

/** The bits of each component of a fixed format, or 0 for a float one. */
std::array<u32, 4> GetFixedBits(TextureFormat format) {
  switch (format) {
    case TextureFormat::k_8_8_8_8:
    case TextureFormat::k_DXT1:
      return {8, 8, 8, 8};
    case TextureFormat::k_5_6_5:
      return {5, 6, 5, 5};
    default:
      return {};
  }
}

/**
 * Adds the point fetches at texel centers that compare float views with integer views.
 *
 * @param batch The batch that receives the fetches.
 * @param replicates_565 True on a device that expands the fields of 5_6_5 by bit replication.
 */
void AddEqualityFetches(Batch& batch, bool replicates_565) {
  constexpr u32 kWidth = 8;
  constexpr u32 kHeight = 4;
  u32 state = 0x2545F491;
  const auto next = [&state] {
    state = state * 1664525 + 1013904223;
    return state >> 8;
  };
  struct Setup {
    const char* name;
    TextureFormat format;
    TextureSign sign;
    u32 swizzle = kIdentitySwizzle;
    rex::i32 exp_adjust = 0;
    ClampMode clamp = ClampMode::kClampToEdge;
    bool is_unnormalized = false;
    rex::i32 offset = 0;
    rex::xenos::BorderColor border = {};
  };
  constexpr u32 kSwizzled = 2 | 1 << 3 | 0 << 6 | 3 << 9;
  constexpr u32 kConstants = 0 | 4 << 3 | 5 << 6 | 3 << 9;
  std::vector<Setup> setups = {
      {"8_8_8_8 unsigned", TextureFormat::k_8_8_8_8, TextureSign::kUnsigned},
      {"8_8_8_8 signed", TextureFormat::k_8_8_8_8, TextureSign::kSigned},
      {"8_8_8_8 gamma", TextureFormat::k_8_8_8_8, TextureSign::kGamma},
      {"5_6_5", TextureFormat::k_5_6_5, TextureSign::kUnsigned},
      {"16_16_16_16_FLOAT", TextureFormat::k_16_16_16_16_FLOAT, TextureSign::kUnsigned},
      {"32_FLOAT", TextureFormat::k_32_FLOAT, TextureSign::kUnsigned},
      {"DXT1", TextureFormat::k_DXT1, TextureSign::kUnsigned},
      {"swizzle", TextureFormat::k_8_8_8_8, TextureSign::kUnsigned, kSwizzled},
      {"swizzle constants", TextureFormat::k_8_8_8_8, TextureSign::kUnsigned, kConstants},
      {"exponent bias 3", TextureFormat::k_8_8_8_8, TextureSign::kUnsigned, kIdentitySwizzle, 3},
      {"exponent bias -5", TextureFormat::k_8_8_8_8, TextureSign::kUnsigned, kIdentitySwizzle, -5},
      {"unnormalized", TextureFormat::k_8_8_8_8, TextureSign::kUnsigned, kIdentitySwizzle, 0,
       ClampMode::kClampToEdge, true},
      {"offset 1.5", TextureFormat::k_8_8_8_8, TextureSign::kUnsigned, kIdentitySwizzle, 0,
       ClampMode::kRepeat, false, 2},
  };
  constexpr std::array<const char*, 8> kClampNames = {
      "clamp mode 0", "clamp mode 1", "clamp mode 2", "clamp mode 3",
      "clamp mode 4", "clamp mode 5", "clamp mode 6", "clamp mode 7"};
  for (u32 mode = 0; mode < 8; ++mode) {
    setups.push_back({kClampNames[mode], TextureFormat::k_8_8_8_8, TextureSign::kUnsigned,
                      kIdentitySwizzle, 0, static_cast<ClampMode>(mode), false, 0,
                      rex::xenos::BorderColor{1}});
  }

  for (const Setup& setup : setups) {
    const rex::xenos::TextureViewFormat view = rex::xenos::GetTextureViewFormat(setup.format);
    LinearTexture memory(setup.format, kWidth, kHeight);
    std::vector<u8> units(size_t{kWidth / view.unit_width} * (kHeight / view.unit_height) *
                          view.stored_bytes);
    for (u8& byte : units) {
      byte = static_cast<u8>(next());
    }
    // Finite floats: the highest bit of each exponent is clear.
    if (setup.format == TextureFormat::k_16_16_16_16_FLOAT) {
      for (size_t i = 1; i < units.size(); i += 2) {
        units[i] &= 0xBF;
      }
    } else if (setup.format == TextureFormat::k_32_FLOAT) {
      for (size_t i = 3; i < units.size(); i += 4) {
        units[i] &= 0xBF;
      }
    }
    memory.Write(0, units);

    std::array<u32, 6> constant =
        MakeConstant(setup.format, kWidth, kHeight, setup.clamp, setup.sign);
    TextureFetch fetch = std::bit_cast<TextureFetch>(constant);
    fetch.swizzle = setup.swizzle;
    fetch.exp_adjust = setup.exp_adjust;
    fetch.border_color = setup.border;
    constant = std::bit_cast<std::array<u32, 6>>(fetch);

    const u32 view_index = memory.AddView(batch, constant);
    const u32 exact_index =
        batch.AddExactView(rex::test::MakeConsoleView(0, memory.texture, memory.base, memory.mips));
    const u32 sampler = batch.AddSampler(fetch, {0, 0, 2, 0});
    // What a host fetch leaves out of each component, the rounding of the console curve of a
    // single texel or the last rounding of a fixed component.
    Float4 rounding = {};
    std::array<u32, 4> replicated_bits = {};
    for (u32 c = 0; c < 4; ++c) {
      const u32 source = (setup.swizzle >> (3 * c)) & 7;
      if (source >= 4) {
        continue;
      }
      const u32 width = GetFixedBits(setup.format)[source];
      if (setup.sign == TextureSign::kGamma) {
        rounding[c] = 0.5f / 255.0f;
      } else if (width != 0) {
        const int k = static_cast<int>(width) - (setup.sign == TextureSign::kSigned ? 1 : 0);
        rounding[c] = std::ldexp(1.0f, setup.exp_adjust - (2 * k + 1));
      }
      if (replicates_565 && setup.format == TextureFormat::k_5_6_5) {
        rounding[c] = 0.0f;
        replicated_bits[c] = width;
      }
    }

    // The clamp modes read two periods on each side.
    const rex::i32 reach_x = setup.clamp == ClampMode::kClampToEdge ? 0 : 2 * kWidth;
    const rex::i32 reach_y = setup.clamp == ClampMode::kClampToEdge ? 0 : kHeight;
    std::vector<Case> cases;
    for (rex::i32 y = -reach_y; y < static_cast<rex::i32>(kHeight) + reach_y; ++y) {
      for (rex::i32 x = -reach_x; x < static_cast<rex::i32>(kWidth) + reach_x; ++x) {
        Case& item = cases.emplace_back();
        item.constant = constant;
        f32 u = static_cast<f32>(x) + 0.5f;
        f32 v = static_cast<f32>(y) + 0.5f;
        if (!setup.is_unnormalized) {
          u /= kWidth;
          v /= kHeight;
        }
        item.x = std::bit_cast<u32>(u);
        item.y = std::bit_cast<u32>(v);
        item.view = view_index;
        item.exact_view = exact_index;
        item.sampler = sampler;
        item.is_unnormalized = setup.is_unnormalized;
        item.offset = {static_cast<u32>(setup.offset), static_cast<u32>(setup.offset)};
        item.is_compared_with_exact = true;
        item.blend_bound = rounding;
        item.replicated_bits = replicated_bits;
      }
    }
    batch.Add(std::format("point {}", setup.name), std::move(cases));
  }
}

/** True for a format that the harness builds host views of. */
bool IsHostFormat(u32 format) {
  return format == static_cast<u32>(TextureFormat::k_8_8_8_8) ||
         format == static_cast<u32>(TextureFormat::k_5_6_5) ||
         format == static_cast<u32>(TextureFormat::k_16_16_16_16_FLOAT) ||
         format == static_cast<u32>(TextureFormat::k_32_FLOAT) ||
         format == static_cast<u32>(TextureFormat::k_DXT1);
}

/** True when the sign modes of a fetch constant have a host view in the harness. */
bool HasHostView(const std::array<u32, 6>& constant) {
  const TextureFetch fetch = std::bit_cast<TextureFetch>(constant);
  const u8 signs = rex::xenos::GetSwizzledSigns(fetch);
  return !rex::xenos::HasSignedComponent(signs) ||
         (!rex::xenos::HasNonSignedComponent(signs) && fetch.format == TextureFormat::k_8_8_8_8);
}

void AddFilterCases(Batch& batch, const char* file, TextureFormat format) {
  const std::vector<rex::test::FilterTexture> textures = rex::test::ReadFilterTextures();
  const ConsoleRecords records = ReadConsoleRecords(file);
  const size_t result_count = records.column_count - 4;
  const u32 texel_words = format == TextureFormat::k_16_16_16_16_FLOAT ? 2 : 1;
  std::map<u32, u32> views;
  std::vector<Case> cases;
  for (size_t i = 0; i < records.count; ++i) {
    const std::span<const u32> record = records.GetRecord(i);
    const u32 index = record[1];
    const rex::test::FilterTexture& texture = textures[index];
    if (texture.texel_words != texel_words) {
      continue;
    }
    const std::array<u32, 6> constant = MakeConstant(
        format, texture.width, texture.height, ClampMode::kClampToEdge, TextureSign::kUnsigned);
    auto found = views.find(index);
    if (found == views.end()) {
      LinearTexture memory(format, texture.width, texture.height);
      memory.Write(0, GetBytes(texture.texels));
      found = views.emplace(index, memory.AddView(batch, constant)).first;
    }
    Case& item = cases.emplace_back();
    item.constant = constant;
    item.x = record[2];
    item.y = record[3];
    item.view = found->second;
    item.is_unnormalized = rex::test::IsFilterFetchUnnormalized(record[0]);
    item.filters = {1, 1, 2, 0};
    item.sampler = batch.AddSampler(std::bit_cast<TextureFetch>(constant), item.filters);
    for (size_t c = 0; c < 4; ++c) {
      item.expected[c] = record[4 + c % result_count];
    }
  }
  batch.Add(file, std::move(cases));
}

/** The T-BLEND8 fetches of the host formats. The integer number mode is a fixture of its own. */
void AddBlendCases(Batch& batch) {
  const ConsoleRecords records = rex::test::ReadBlendRecords("T-BLEND8");
  const std::vector<std::vector<u32>> textures = rex::test::ReadBlendTextures(records);
  constexpr u32 kSize = rex::test::kBlendTextureSize;
  std::map<std::pair<u32, u32>, u32> views;
  std::array<std::vector<Case>, 2> cases;
  for (size_t i = 0; i < records.count; ++i) {
    const rex::test::BlendFetch record = rex::test::GetBlendFetch(records.GetRecord(i));
    if (!IsHostFormat(record.format)) {
      continue;
    }
    std::array<u32, 6> constant =
        MakeConstant(static_cast<TextureFormat>(record.format), kSize, kSize,
                     static_cast<ClampMode>(record.clamp_mode), TextureSign::kUnsigned);
    TextureFetch fetch = std::bit_cast<TextureFetch>(constant);
    fetch.sign_x = static_cast<TextureSign>(record.signs[0]);
    fetch.sign_y = static_cast<TextureSign>(record.signs[1]);
    fetch.sign_z = static_cast<TextureSign>(record.signs[2]);
    fetch.sign_w = static_cast<TextureSign>(record.signs[3]);
    fetch.num_format = record.number_mode;
    fetch.border_color = static_cast<rex::xenos::BorderColor>(record.border_color);
    fetch.force_bc_w_to_max = record.force_alpha;
    constant = std::bit_cast<std::array<u32, 6>>(fetch);
    if (!HasHostView(constant)) {
      continue;
    }
    // The view depends on the texture and on whether its components are signed.
    const bool is_signed = rex::xenos::HasSignedComponent(rex::xenos::GetSwizzledSigns(fetch));
    const std::pair<u32, u32> key = {record.texture, is_signed};
    auto found = views.find(key);
    if (found == views.end()) {
      LinearTexture memory(fetch.format, kSize, kSize);
      // The fixture holds a word for each texel of 2 bytes, with the texel in its low half.
      const std::vector<u32>& words = textures[record.texture];
      if (fetch.format == TextureFormat::k_5_6_5) {
        std::vector<u16> units(words.begin(), words.end());
        memory.Write(0, {reinterpret_cast<const u8*>(units.data()), units.size() * sizeof(u16)});
      } else {
        memory.Write(0, GetBytes(words));
      }
      found = views.emplace(key, memory.AddView(batch, constant)).first;
    }
    Case& item = cases[record.number_mode].emplace_back();
    item.constant = constant;
    item.x = record.x;
    item.y = record.y;
    item.view = found->second;
    const u32 filter = record.is_linear ? 1 : 0;
    item.filters = {filter, filter, 2, 0};
    item.sampler = batch.AddSampler(fetch, item.filters);
    item.expected = record.result;
    item.is_skipped = IsMirrorBoundary(item);
  }
  batch.Add("T-BLEND8", std::move(cases[0]));
  batch.Add("T-BLEND8 integer number mode", std::move(cases[1]));
}

/** The T-GAMMAFILT fetches of 8_8_8_8, each at four texels of its own. */
void AddGammaCases(Batch& batch) {
  constexpr u32 kFormat = static_cast<u32>(TextureFormat::k_8_8_8_8);
  const ConsoleRecords records = ReadConsoleRecords("T-GAMMAFILT.txt");
  std::vector<std::span<const u32>> fetches;
  for (size_t i = 0; i < records.count; ++i) {
    if ((records.GetRecord(i)[0] & 0xFF) == kFormat) {
      fetches.push_back(records.GetRecord(i));
    }
  }
  std::vector<Case> cases;
  // A texture of the widest size holds the texels of 512 fetches.
  constexpr size_t kFetchesPerTexture = 512;
  for (size_t first = 0; first < fetches.size(); first += kFetchesPerTexture) {
    const size_t count = std::min(kFetchesPerTexture, fetches.size() - first);
    const u32 width = static_cast<u32>(2 * count);
    std::vector<u32> texels(size_t{width} * 2);
    for (size_t i = 0; i < count; ++i) {
      const std::span<const u32> record = fetches[first + i];
      texels[2 * i] = record[1];
      texels[2 * i + 1] = record[2];
      texels[width + 2 * i] = record[3];
      texels[width + 2 * i + 1] = record[4];
    }
    const std::array<u32, 6> constant = MakeConstant(TextureFormat::k_8_8_8_8, width, 2,
                                                     ClampMode::kClampToEdge, TextureSign::kGamma);
    LinearTexture memory(TextureFormat::k_8_8_8_8, width, 2);
    memory.Write(0, GetBytes(texels));
    const u32 view = memory.AddView(batch, constant);
    const u32 sampler = batch.AddSampler(std::bit_cast<TextureFetch>(constant), {1, 1, 2, 0});
    for (size_t i = 0; i < count; ++i) {
      const std::span<const u32> record = fetches[first + i];
      const auto get_coordinate = [](size_t texel, u32 fraction) {
        return std::bit_cast<u32>(static_cast<f32>(texel) +
                                  (32.0f + static_cast<f32>(fraction)) / 64.0f);
      };
      Case& item = cases.emplace_back();
      item.constant = constant;
      item.x = get_coordinate(2 * i, (record[0] >> 8) & 0xFF);
      item.y = get_coordinate(0, (record[0] >> 16) & 0xFF);
      item.view = view;
      item.sampler = sampler;
      item.filters = {1, 1, 2, 0};
      item.mask = record[0] >> 24;
      std::copy_n(record.begin() + 5, 4, item.expected.begin());
    }
  }
  batch.Add("T-GAMMAFILT", std::move(cases));
}

/** The T-LOD fetches with an explicit level of the textures of the host formats. */
void AddLODCases(Batch& batch, const char* file) {
  const std::vector<rex::test::LODTexture> textures = rex::test::ReadLODTextures("T-LOD");
  std::map<std::array<u32, 7>, u32> views;
  std::vector<Case> cases;
  for (rex::test::LODFetch record : rex::test::ReadLODFetches(file)) {
    // The fixtures hold no page addresses, and a host view has mips with a mip page alone.
    record.constant[5] |= 2 << 12;
    const rex::test::LODTexture& texture = textures[record.texture];
    if (record.is_weights || record.has_computed_lod || !IsHostFormat(texture.format) ||
        !HasHostView(record.constant) || (record.filters[3] != 0 && record.filters[3] != 7)) {
      continue;
    }
    const TextureFetch fetch = std::bit_cast<TextureFetch>(record.constant);
    if (fetch.aniso_filter != rex::xenos::AnisoFilter::kDisabled && record.filters[3] == 7) {
      continue;
    }
    const std::array<u32, 7> key = {record.texture,     record.constant[0], record.constant[1],
                                    record.constant[2], record.constant[3], record.constant[4],
                                    record.constant[5]};
    auto found = views.find(key);
    if (found == views.end()) {
      const u32 highest = static_cast<u32>(texture.levels.size()) - 1;
      LinearTexture memory(static_cast<TextureFormat>(texture.format), texture.width,
                           texture.height, highest);
      for (u32 level = 0; level <= highest; ++level) {
        memory.Write(level, GetBytes(texture.levels[level]));
      }
      found = views.emplace(key, memory.AddView(batch, record.constant)).first;
    }
    Case& item = cases.emplace_back();
    item.constant = record.constant;
    item.x = record.coordinate[0];
    item.y = record.coordinate[1];
    item.view = found->second;
    item.is_unnormalized = record.is_unnormalized;
    item.has_register_lod = record.has_register_lod;
    item.register_lod = record.register_lod;
    item.lod_bias = record.lod_bias;
    item.offset = {record.offset[0], record.offset[1]};
    item.filters = {record.filters[0], record.filters[1], record.filters[2], 0};
    item.sampler = batch.AddSampler(fetch, item.filters);
    item.expected = record.result;
    item.is_skipped = IsMirrorBoundary(item);
  }
  batch.Add(file, std::move(cases));
}

/** The reference layout with two interpolators. */
rex::xenos::ShaderBindingLayout MakeLayout() {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}, {ShaderUsage::kTexCoord, 1, false}};
  return layout;
}

/** A tfetch3DFetchConstant of a layer past the end of a stack, for one fetch constant. */
constexpr const char* kLayerBorderShader = R"(
#include "rexglue_shader.hlsli"
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1)
{
    uint4 first = readVertexConstant(id * 2u);
    uint4 second = readVertexConstant(id * 2u + 1u);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    rexGradients gradients = rexMakeGradients(uint3(0u, 0u, 0u), uint3(0u, 0u, 0u));
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    o0 = tfetch3DFetchConstant(0u, 0u, fetch, float3(0.5, 0.5, 2.0), false, uint3(0u, 0u, 0u),
                  uint4(0u, 0u, 2u, 0u), uint2(0u, 0u), false, gradients, false, 0u, 0u);
    o1 = float4(0.0, 0.0, 0.0, 0.0);
}
)";

/** A tfetchCubeFetchConstant at the center of a face, for one face and one z offset. */
constexpr const char* kCubeOffsetShader = R"(
#include "rexglue_shader.hlsli"
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1)
{
    uint4 first = readVertexConstant(id * 2u);
    uint4 second = readVertexConstant(id * 2u + 1u);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    rexGradients gradients = rexMakeGradients(uint3(0u, 0u, 0u), uint3(0u, 0u, 0u));
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    o0 = tfetchCubeFetchConstant(0u, 0u, fetch, float3(1.5, 1.5, asfloat(second.z)), false,
                    uint3(0u, 0u, second.w), uint4(0u, 0u, 2u, 0u), false, gradients, false, 0u,
                    0u);
    o1 = float4(0.0, 0.0, 0.0, 0.0);
}
)";

/** A tfetchCubeFetchConstant with point filters, at a face coordinate with an offset. */
constexpr const char* kCubeFaceShader = R"(
#include "rexglue_shader.hlsli"
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1)
{
    uint4 first = readVertexConstant(id * 3u);
    uint4 second = readVertexConstant(id * 3u + 1u);
    uint4 third = readVertexConstant(id * 3u + 2u);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    rexGradients gradients = rexMakeGradients(uint3(0u, 0u, 0u), uint3(0u, 0u, 0u));
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    o0 = tfetchCubeFetchConstant(0u, 0u, fetch, float3(asfloat(second.zw), asfloat(third.x)), false,
                                 uint3(third.yz, 0u), uint4(0u, 0u, 2u, 0u), false, gradients,
                                 false, 0u, 0u);
    o1 = float4(0.0, 0.0, 0.0, 0.0);
}
)";

/** A tfetchCubeFetchConstant at the level of its gradient registers. */
constexpr const char* kCubeGradientShader = R"(
#include "rexglue_shader.hlsli"
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1)
{
    uint4 first = readVertexConstant(id * 4u);
    uint4 second = readVertexConstant(id * 4u + 1u);
    uint4 third = readVertexConstant(id * 4u + 2u);
    uint4 fourth = readVertexConstant(id * 4u + 3u);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    float3 coordinate = float3(1.5, 1.5, asfloat(second.z));
    rexGradients gradients =
        rexGetHostCubeRegisterGradients(fetch, coordinate, false, third.xyz, fourth.xyz);
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    o0 = tfetchCubeFetchConstant(0u, 0u, fetch, coordinate, false, uint3(0u, 0u, 0u), uint4(0u, 0u, 0u, 0u),
                    true, gradients, false, 0u, 0u);
    o1 = float4(0.0, 0.0, 0.0, 0.0);
}
)";

/** The stored red of each face of the cube map of kCubeOffsetShader. */
u8 GetFaceRed(u32 face) {
  return static_cast<u8>(20 + 30 * face);
}

}  // namespace

REX_TEST_CASE("The z offset of a cube fetch with a host sampler has no effect on any face",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kSize = 8;
  constexpr u32 kFaceCount = 6;
  constexpr std::array<rex::i32, 3> kOffsets = {0, 3, -16};
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kCubeOffsetShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  run.samplers = {HLSLSampler{}};
  HLSLTexture& cube = run.textures.emplace_back();
  cube.is_float = true;
  cube.format = rex::test::kHLSLR8G8B8A8Unorm;
  cube.view_dimension = rex::test::HLSLViewDimension::kCube;
  cube.width = kSize;
  cube.height = kSize;
  cube.depth_or_array_size = kFaceCount;
  for (u32 face = 0; face < kFaceCount; ++face) {
    std::vector<u8>& bytes = cube.subresources.emplace_back();
    for (u32 texel = 0; texel < kSize * kSize; ++texel) {
      bytes.insert(bytes.end(), {GetFaceRed(face), 0, 0, 255});
    }
  }
  TextureFetch fetch = std::bit_cast<TextureFetch>(MakeConstant(
      TextureFormat::k_8_8_8_8, kSize, kSize, ClampMode::kClampToEdge, TextureSign::kUnsigned));
  fetch.dimension = rex::xenos::DataDimension::kCube;
  fetch.size_2d.stack_depth = kFaceCount - 1;
  const auto words = std::bit_cast<std::array<u32, 6>>(fetch);
  for (u32 face = 0; face < kFaceCount; ++face) {
    for (const rex::i32 offset : kOffsets) {
      HLSLDraw& draw = run.draws.emplace_back();
      draw.vertex_constants = {std::bit_cast<Float4>(Bits4{words[0], words[1], words[2], words[3]}),
                               std::bit_cast<Float4>(Bits4{
                                   words[4], words[5], std::bit_cast<u32>(static_cast<f32>(face)),
                                   static_cast<u32>(offset)})};
      draw.shared_constants = rex::test::HLSLSharedConstants(layout).GetBytes();
    }
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == kFaceCount * kOffsets.size());
  for (u32 i = 0; i < vertices.size(); ++i) {
    const u32 face = i / static_cast<u32>(kOffsets.size());
    CAPTURE(face, kOffsets[i % kOffsets.size()]);
    CHECK(std::abs(vertices[i][1][0] - static_cast<f32>(GetFaceRed(face)) / 255.0f) <= 1.0e-6f);
  }
}

REX_TEST_CASE(
    "A cube fetch with a host sampler limits the coordinate to the face before the offset",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kSize = 8;
  constexpr u32 kFaceCount = 6;
  // A coordinate past one end of a face of 1 to 2, an offset in halves of a texel, and the texel
  // that the fetch reads on that axis.
  struct Setup {
    f32 coordinate;
    rex::i32 offset;
    u32 texel;
  };
  constexpr std::array<Setup, 6> kSetups = {
      {{0.5f, 0, 0}, {0.5f, 3, 1}, {0.5f, -3, 0}, {2.5f, 0, 7}, {2.5f, 3, 7}, {2.5f, -3, 6}}};
  // The coordinate of the other axis, at the start of this texel.
  constexpr f32 kMiddle = 1.5f;
  constexpr u32 kMiddleTexel = 4;
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kCubeFaceShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  run.samplers = {HLSLSampler{}};
  HLSLTexture& cube = run.textures.emplace_back();
  cube.is_float = true;
  cube.format = rex::test::kHLSLR8G8B8A8Unorm;
  cube.view_dimension = rex::test::HLSLViewDimension::kCube;
  cube.width = kSize;
  cube.height = kSize;
  cube.depth_or_array_size = kFaceCount;
  for (u32 face = 0; face < kFaceCount; ++face) {
    std::vector<u8>& bytes = cube.subresources.emplace_back();
    for (u32 texel = 0; texel < kSize * kSize; ++texel) {
      bytes.insert(bytes.end(), {static_cast<u8>(30 * (texel % kSize)),
                                 static_cast<u8>(30 * (texel / kSize)), GetFaceRed(face), 255});
    }
  }
  TextureFetch fetch = std::bit_cast<TextureFetch>(MakeConstant(
      TextureFormat::k_8_8_8_8, kSize, kSize, ClampMode::kClampToEdge, TextureSign::kUnsigned));
  fetch.dimension = rex::xenos::DataDimension::kCube;
  fetch.size_2d.stack_depth = kFaceCount - 1;
  const auto words = std::bit_cast<std::array<u32, 6>>(fetch);
  for (u32 face = 0; face < kFaceCount; ++face) {
    for (u32 axis = 0; axis < 2; ++axis) {
      for (const Setup& setup : kSetups) {
        std::array<f32, 2> coordinate = {kMiddle, kMiddle};
        coordinate[axis] = setup.coordinate;
        std::array<u32, 2> offset = {};
        offset[axis] = static_cast<u32>(setup.offset);
        HLSLDraw& draw = run.draws.emplace_back();
        draw.vertex_constants = {
            std::bit_cast<Float4>(Bits4{words[0], words[1], words[2], words[3]}),
            std::bit_cast<Float4>(Bits4{words[4], words[5], std::bit_cast<u32>(coordinate[0]),
                                        std::bit_cast<u32>(coordinate[1])}),
            std::bit_cast<Float4>(
                Bits4{std::bit_cast<u32>(static_cast<f32>(face)), offset[0], offset[1], 0})};
        draw.shared_constants = rex::test::HLSLSharedConstants(layout).GetBytes();
      }
    }
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == size_t{2} * kFaceCount * kSetups.size());
  for (u32 i = 0; i < vertices.size(); ++i) {
    const u32 setup = i % static_cast<u32>(kSetups.size());
    const u32 axis = i / static_cast<u32>(kSetups.size()) % 2;
    const u32 face = i / static_cast<u32>(2 * kSetups.size());
    CAPTURE(face, axis, setup);
    std::array<u32, 2> texel = {kMiddleTexel, kMiddleTexel};
    texel[axis] = kSetups[setup].texel;
    const std::array<u32, 3> expected = {30 * texel[0], 30 * texel[1], GetFaceRed(face)};
    for (u32 c = 0; c < 3; ++c) {
      CHECK(std::abs(vertices[i][1][c] - static_cast<f32>(expected[c]) / 255.0f) <= 1.0e-6f);
    }
  }
}

REX_TEST_CASE("The gradient registers of a cube fetch with a host sampler give the face level",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kSize = 32;
  constexpr u32 kFaceCount = 6;
  constexpr u32 kLevelCount = 4;
  // The gradients along x and along y, and the level that they select.
  struct Setup {
    std::array<f32, 3> horizontal;
    std::array<f32, 3> vertical;
    u32 level;
  };
  constexpr f32 kTwoTexels = 2.0f / kSize;
  constexpr f32 kFourTexels = 4.0f / kSize;
  constexpr std::array<Setup, 5> kSetups = {{
      {{kTwoTexels, 0.0f, 0.0f}, {}, 1},
      {{0.0f, kFourTexels, 0.0f}, {}, 2},
      {{}, {kFourTexels, 0.0f, 0.0f}, 2},
      {{}, {0.0f, kTwoTexels, 0.0f}, 1},
      {{0.0f, 0.0f, kFourTexels}, {0.0f, 0.0f, kFourTexels}, 0},
  }};
  const auto get_green = [](u32 level) { return static_cast<u8>(10 + 60 * level); };
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader =
      compiler.Compile(kCubeGradientShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  run.samplers = {HLSLSampler{}};
  HLSLTexture& cube = run.textures.emplace_back();
  cube.is_float = true;
  cube.format = rex::test::kHLSLR8G8B8A8Unorm;
  cube.view_dimension = rex::test::HLSLViewDimension::kCube;
  cube.width = kSize;
  cube.height = kSize;
  cube.depth_or_array_size = kFaceCount;
  cube.mip_count = kLevelCount;
  for (u32 face = 0; face < kFaceCount; ++face) {
    for (u32 level = 0; level < kLevelCount; ++level) {
      std::vector<u8>& bytes = cube.subresources.emplace_back();
      for (u32 texel = 0; texel < (kSize >> level) * (kSize >> level); ++texel) {
        bytes.insert(bytes.end(), {GetFaceRed(face), get_green(level), 0, 255});
      }
    }
  }
  TextureFetch fetch = std::bit_cast<TextureFetch>(MakeConstant(
      TextureFormat::k_8_8_8_8, kSize, kSize, ClampMode::kClampToEdge, TextureSign::kUnsigned));
  fetch.dimension = rex::xenos::DataDimension::kCube;
  fetch.size_2d.stack_depth = kFaceCount - 1;
  const auto words = std::bit_cast<std::array<u32, 6>>(fetch);
  const auto to_bits = [](const std::array<f32, 3>& value) {
    return std::bit_cast<Float4>(std::array<f32, 4>{value[0], value[1], value[2], 0.0f});
  };
  for (u32 face = 0; face < kFaceCount; ++face) {
    for (const Setup& setup : kSetups) {
      HLSLDraw& draw = run.draws.emplace_back();
      draw.vertex_constants = {
          std::bit_cast<Float4>(Bits4{words[0], words[1], words[2], words[3]}),
          std::bit_cast<Float4>(
              Bits4{words[4], words[5], std::bit_cast<u32>(static_cast<f32>(face)), 0}),
          to_bits(setup.horizontal), to_bits(setup.vertical)};
      draw.shared_constants = rex::test::HLSLSharedConstants(layout).GetBytes();
    }
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == kFaceCount * kSetups.size());
  for (u32 i = 0; i < vertices.size(); ++i) {
    const u32 face = i / static_cast<u32>(kSetups.size());
    const u32 setup = i % static_cast<u32>(kSetups.size());
    CAPTURE(face, setup);
    CHECK(std::abs(vertices[i][1][0] - static_cast<f32>(GetFaceRed(face)) / 255.0f) <= 1.0e-6f);
    CHECK(std::abs(vertices[i][1][1] -
                   static_cast<f32>(get_green(kSetups[setup].level)) / 255.0f) <= 1.0e-6f);
  }
}

REX_TEST_CASE("The layer border of a stacked texture takes the swizzle of the fetch constant",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  struct Setup {
    u32 swizzle;
    rex::xenos::BorderColor border;
  };
  // Each selector takes 3 bits. 4 is the constant 0 and 5 the constant 1.
  constexpr std::array<Setup, 4> kSetups = {{
      {kIdentitySwizzle, rex::xenos::BorderColor{0}},
      {0 | 1 << 3 | 2 << 6 | 5 << 9, rex::xenos::BorderColor{0}},
      {2 | 1 << 3 | 0 << 6 | 3 << 9, rex::xenos::BorderColor{2}},
      {5 | 4 << 3 | 1 << 6 | 0 << 9, rex::xenos::BorderColor{2}},
  }};
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kLayerBorderShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  for (const Setup& setup : kSetups) {
    TextureFetch fetch = std::bit_cast<TextureFetch>(MakeConstant(
        TextureFormat::k_8_8_8_8, 4, 4, ClampMode::kClampToEdge, TextureSign::kUnsigned));
    fetch.clamp_z = ClampMode::kClampToBorder;
    fetch.stacked = 1;
    fetch.size_2d.stack_depth = 1;
    fetch.swizzle = setup.swizzle;
    fetch.border_color = setup.border;
    const auto words = std::bit_cast<std::array<u32, 6>>(fetch);
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_constants = {std::bit_cast<Float4>(Bits4{words[0], words[1], words[2], words[3]}),
                             std::bit_cast<Float4>(Bits4{words[4], words[5], 0, 0})};
    draw.shared_constants = rex::test::HLSLSharedConstants(layout).GetBytes();
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == kSetups.size());
  for (size_t i = 0; i < kSetups.size(); ++i) {
    const Float4 border = rex::gpu::GetTextureBorderColor(kSetups[i].border, false);
    for (u32 component = 0; component < 4; ++component) {
      CAPTURE(i, component);
      const u32 source = (kSetups[i].swizzle >> (3 * component)) & 7;
      const f32 expected = source < 4 ? border[source] : (source == 5 ? 1.0f : 0.0f);
      CHECK(std::abs(vertices[i][1][component] - expected) <= 1.0e-6f);
    }
  }
}

REX_TEST_CASE("A point fetch with a host sampler at texel centers equals the exact fetch",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  WARN(device.GetDescription());
  Batch batch(device.GetSubtexelPrecisionBits(), device.GetMipPrecisionBits());
  AddEqualityFetches(batch, device.GetDescription().find("llvmpipe") != std::string::npos);
  batch.Run(layout, device, true);
}

REX_TEST_CASE(
    "T-FILTER, T-BLEND8, T-GAMMAFILT and T-LOD the fetches with host samplers are measured "
    "against the console",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  WARN(device.GetDescription());
  Batch batch(device.GetSubtexelPrecisionBits(), device.GetMipPrecisionBits());
  AddFilterCases(batch, "T-FILTER.8888.txt", TextureFormat::k_8_8_8_8);
  AddFilterCases(batch, "T-FILTER.32_FLOAT.txt", TextureFormat::k_32_FLOAT);
  AddFilterCases(batch, "T-FILTER.half.txt", TextureFormat::k_16_16_16_16_FLOAT);
  AddBlendCases(batch);
  AddGammaCases(batch);
  // T-LOD.level reads 16_16 textures alone, which the harness builds no host view of.
  AddLODCases(batch, "T-LOD.sample.txt");
  AddLODCases(batch, "T-LOD.blend.txt");
  batch.Run(layout, device, false);
}

namespace {

/**
 * The fetch of a fast slot in o0 and the bare sample of the same view and sampler in o1. The kind
 * is 0 for 2D, 1 for 3D, 2 for a stacked texture and 3 for a cube.
 */
constexpr const char* kFastFetchShader = R"(
#include "rexglue_shader.hlsli"
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1)
{
    uint4 first = readVertexConstant(id * 3u);
    uint4 second = readVertexConstant(id * 3u + 1u);
    uint4 third = readVertexConstant(id * 3u + 2u);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    SamplerState state = g_SamplerDescriptorHeap[0];
    float2 uv = float2(0.3125, 0.5625);
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    if (third.x == 0u)
    {
        o0 = tfetch2DLevel(0u, 0u, uv, 0.0);
        o1 = g_Texture2DDescriptorHeap[0].SampleLevel(state, uv, 0.0);
    }
    else if (third.x == 1u)
    {
        o0 = tfetch3DLevel(1u, 0u, fetch, float3(uv, 0.625), 0.0);
        o1 = g_Texture3DDescriptorHeap[1].SampleLevel(state, float3(uv, 0.625), 0.0);
    }
    else if (third.x == 2u)
    {
        o0 = tfetch3DLevel(2u, 0u, fetch, float3(uv, 0.625), 0.0);
        o1 = g_Texture2DArrayDescriptorHeap[2].SampleLevel(state, float3(uv, 2.0), 0.0);
    }
    else
    {
        o0 = tfetchCubeLevel(3u, 0u, float3(uv + 1.0, (float)third.y), 0.0);
        o1 = g_TextureCubeDescriptorHeap[3].SampleLevel(state, rexHostCubeDirection(uv.x, uv.y, third.y), 0.0);
    }
}
)";

// The coordinate of texture 0 or 1 in x and y, the texture in z and the level in w.
constexpr const char* kPointFetchShader = R"(
#include "rexglue_shader.hlsli"
#include "stage_constants.hlsli"
void main(
    uint id : SV_VertexID,
    out float4 oPos : SV_Position,
    out float4 o0 : TEXCOORD0,
    out float4 o1 : TEXCOORD1)
{
    float4 input = asfloat(readVertexConstant(id * 3u));
    uint4 first = readVertexConstant(id * 3u + 1u);
    uint4 second = readVertexConstant(id * 3u + 2u);
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    uint index = (uint)input.z;
    oPos = float4(0.0, 0.0, 0.0, 1.0);
    float2 gradient = float2(exp2(input.w) / 8.0, 0.0);
    rexGradients gradients = rexMakeGradients(asuint(float3(gradient, 0.0)), uint3(0u, 0u, 0u));
    o1 = float4(0.0, 0.0, 0.0, 0.0);
    if (second.z == 0u)
    {
        o0 = tfetch2DPointLevel(index, 0u, input.xy, input.w);
    }
    else if (second.z == 1u)
    {
        o0 = tfetch2DPointGrad(index, 0u, input.xy, gradients);
    }
    else if (second.z == 2u)
    {
        o0 = tfetch2DFetchConstant(index, 0u, fetch, input.xy, false, uint2(0u, 0u), uint4(0u, 0u, 3u, 7u), true, gradients, false, 0u, 0u);
    }
    else if (second.z == 3u)
    {
        o0 = tfetch2DLinearLevel(index, 0u, input.xy, input.w);
    }
    else if (second.z == 4u)
    {
        o0 = tfetch2DLinearGrad(index, 0u, input.xy, gradients);
    }
    else
    {
        o0 = tfetch2DFetchConstant(index, 0u, fetch, input.xy, false, uint2(0u, 0u), uint4(1u, 1u, 3u, 7u), true, gradients, false, 0u, 0u);
    }
}
)";

/** Returns a level of texels that hold the column, the row and the level. */
std::vector<u8> GetLevelBytes(u32 size, u32 level) {
  std::vector<u8> bytes;
  for (u32 y = 0; y < size >> level; ++y) {
    for (u32 x = 0; x < size >> level; ++x) {
      bytes.insert(bytes.end(), {static_cast<u8>(30 * x), static_cast<u8>(30 * y),
                                 static_cast<u8>(40 * level), 255});
    }
  }
  return bytes;
}

}  // namespace

REX_TEST_CASE("A fetch of a fast slot gives the sample of its view and sampler",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kSize = 8;
  constexpr u32 kLayers = 4;
  constexpr u32 kFaceCount = 6;
  // The texel that the coordinate of the shader is the center of.
  constexpr u32 kTexelX = 2;
  constexpr u32 kTexelY = 4;
  const auto get_slice = [](u32 layer) {
    std::vector<u8> bytes;
    for (u32 y = 0; y < kSize; ++y) {
      for (u32 x = 0; x < kSize; ++x) {
        bytes.insert(bytes.end(), {static_cast<u8>(30 * x), static_cast<u8>(30 * y),
                                   static_cast<u8>(40 * layer), 255});
      }
    }
    return bytes;
  };

  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kFastFetchShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  run.samplers = {HLSLSampler{}};
  const auto add_texture = [&run](rex::test::HLSLViewDimension dimension) -> HLSLTexture& {
    HLSLTexture& texture = run.textures.emplace_back();
    texture.descriptor_index = static_cast<u32>(run.textures.size() - 1);
    texture.is_float = true;
    texture.format = rex::test::kHLSLR8G8B8A8Unorm;
    texture.view_dimension = dimension;
    texture.width = kSize;
    texture.height = kSize;
    return texture;
  };
  add_texture(rex::test::HLSLViewDimension::k2D).subresources = {get_slice(1)};
  {
    HLSLTexture& volume = add_texture(rex::test::HLSLViewDimension::k3D);
    volume.depth_or_array_size = kLayers;
    std::vector<u8>& bytes = volume.subresources.emplace_back();
    for (u32 layer = 0; layer < kLayers; ++layer) {
      const std::vector<u8> slice = get_slice(layer);
      bytes.insert(bytes.end(), slice.begin(), slice.end());
    }
  }
  {
    HLSLTexture& stack = add_texture(rex::test::HLSLViewDimension::k2DArray);
    stack.depth_or_array_size = kLayers;
    for (u32 layer = 0; layer < kLayers; ++layer) {
      stack.subresources.push_back(get_slice(layer));
    }
  }
  {
    HLSLTexture& cube = add_texture(rex::test::HLSLViewDimension::kCube);
    cube.depth_or_array_size = kFaceCount;
    for (u32 face = 0; face < kFaceCount; ++face) {
      cube.subresources.push_back(get_slice(face));
    }
  }

  TextureFetch flat = std::bit_cast<TextureFetch>(MakeConstant(
      TextureFormat::k_8_8_8_8, kSize, kSize, ClampMode::kClampToEdge, TextureSign::kUnsigned));
  TextureFetch volume = flat;
  volume.dimension = rex::xenos::DataDimension::k3D;
  volume.size_3d.width = kSize - 1;
  volume.size_3d.height = kSize - 1;
  volume.size_3d.depth = kLayers - 1;
  TextureFetch stack = flat;
  stack.stacked = 1;
  stack.size_2d.stack_depth = kLayers - 1;

  struct Draw {
    TextureFetch fetch;
    u32 kind;
    u32 face;
    /** The layer or the face whose texels the fetch reads. */
    u32 layer;
  };
  std::vector<Draw> draws = {{flat, 0, 0, 1}, {volume, 1, 0, 2}, {stack, 2, 0, 2}};
  for (u32 face = 0; face < kFaceCount; ++face) {
    draws.push_back({flat, 3, face, face});
  }
  for (const Draw& item : draws) {
    const auto words = std::bit_cast<std::array<u32, 6>>(item.fetch);
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_constants = {std::bit_cast<Float4>(Bits4{words[0], words[1], words[2], words[3]}),
                             std::bit_cast<Float4>(Bits4{words[4], words[5], 0, 0}),
                             std::bit_cast<Float4>(Bits4{item.kind, item.face, 0, 0})};
    draw.shared_constants = rex::test::HLSLSharedConstants(layout).GetBytes();
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == draws.size());
  for (size_t i = 0; i < draws.size(); ++i) {
    CAPTURE(i, draws[i].kind, draws[i].face);
    // Entry 0 of a captured vertex is the position.
    const Float4& fetched = vertices[i][1];
    const Float4& sampled = vertices[i][2];
    CHECK(std::bit_cast<Bits4>(fetched) == std::bit_cast<Bits4>(sampled));
    CHECK(std::abs(fetched[0] - static_cast<f32>(30 * kTexelX) / 255.0f) <= 1.0e-6f);
    CHECK(std::abs(fetched[1] - static_cast<f32>(30 * kTexelY) / 255.0f) <= 1.0e-6f);
    CHECK(std::abs(fetched[2] - static_cast<f32>(40 * draws[i].layer) / 255.0f) <= 1.0e-6f);
  }
}

REX_TEST_CASE("A fetch with the filter of its instruction does not use that of the sampler",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kSize = 8;
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kPointFetchShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  HLSLSampler& sampler = run.samplers.emplace_back();
  sampler.clamp_x = ClampMode::kRepeat;
  bool linear = false;
  bool anisotropic = false;
  SECTION("a point filter with a linear sampler") {}
  SECTION("a linear filter with a point sampler") {
    linear = true;
  }
  SECTION("a point filter with an anisotropic sampler") {
    anisotropic = true;
  }
  SECTION("a linear filter with an anisotropic sampler") {
    linear = true;
    anisotropic = true;
  }
  sampler.mag_linear = !linear || anisotropic;
  sampler.min_linear = !linear || anisotropic;
  if (anisotropic) {
    sampler.aniso_filter = rex::xenos::AnisoFilter::kMax161;
  }
  for (u32 i = 0; i < 2; ++i) {
    HLSLTexture& texture = run.textures.emplace_back();
    texture.descriptor_index = i;
    texture.is_float = true;
    texture.format = rex::test::kHLSLR8G8B8A8Unorm;
    texture.view_dimension = rex::test::HLSLViewDimension::k2D;
    texture.width = kSize;
    texture.height = kSize;
    texture.subresources = {GetLevelBytes(kSize, 0)};
    if (i == 1) {
      texture.mip_count = 2;
      texture.subresources.push_back(GetLevelBytes(kSize, 1));
    }
  }

  struct Point {
    f32 u;
    f32 v;
    u32 texture;
    u32 level;
    f32 x;
    f32 y;
  };
  // Texel corners belong to the texel after them, as in the weights of getWeights.
  constexpr std::array<Point, 8> kNearest = {{{0.26f, 0.62f, 0, 0, 2, 4},
                                              {0.37f, 0.51f, 0, 0, 2, 4},
                                              {0.25f, 0.5f, 0, 0, 2, 4},
                                              {1.26f, 0.99f, 0, 0, 2, 7},
                                              {0.37f, -0.3f, 0, 0, 2, 0},
                                              {0.37f, 0.62f, 1, 0, 2, 4},
                                              {0.27f, 0.74f, 1, 1, 1, 2},
                                              {-193.5f / 512.0f, 0.62f, 0, 0, 4, 4}}};
  constexpr std::array<Point, 8> kFiltered = {{{0.3125f, 0.5625f, 0, 0, 2, 4},
                                               {0.34375f, 0.5625f, 0, 0, 2.25f, 4},
                                               {0.25f, 0.609375f, 0, 0, 1.5f, 4.375f},
                                               {1.0f, 0.5f, 0, 0, 3.5f, 3.5f},
                                               {0.5f, -0.3f, 0, 0, 3.5f, 0},
                                               {0.34375f, 0.5625f, 1, 0, 2.25f, 4},
                                               {0.3125f, 0.625f, 1, 1, 0.75f, 2},
                                               {-0.1875f, 0.5625f, 0, 0, 6, 4}}};
  const std::array<Point, 8>& points = linear ? kFiltered : kNearest;
  TextureFetch constant = std::bit_cast<TextureFetch>(MakeConstant(
      TextureFormat::k_8_8_8_8, kSize, kSize, ClampMode::kRepeat, TextureSign::kUnsigned));
  constexpr u32 kFunctionCount = 3;
  for (const Point& point : points) {
    constant.mip_max_level = point.texture;
    const auto words = std::bit_cast<std::array<u32, 6>>(constant);
    for (u32 function = 0; function < kFunctionCount; ++function) {
      HLSLDraw& draw = run.draws.emplace_back();
      draw.vertex_constants = {
          Float4{point.u, point.v, static_cast<f32>(point.texture), static_cast<f32>(point.level)},
          std::bit_cast<Float4>(Bits4{words[0], words[1], words[2], words[3]}),
          std::bit_cast<Float4>(
              Bits4{words[4], words[5], linear ? function + kFunctionCount : function, 0})};
      draw.shared_constants = rex::test::HLSLSharedConstants(layout).GetBytes();
    }
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == kFunctionCount * points.size());
  for (size_t i = 0; i < vertices.size(); ++i) {
    const Point& point = points[i / kFunctionCount];
    CAPTURE(i / kFunctionCount, i % kFunctionCount);
    // Entry 0 of a captured vertex is the position.
    const Float4& value = vertices[i][1];
    CHECK(std::abs(value[0] - 30.0f * point.x / 255.0f) <= 1.0e-6f);
    CHECK(std::abs(value[1] - 30.0f * point.y / 255.0f) <= 1.0e-6f);
    CHECK(std::abs(value[2] - static_cast<f32>(40 * point.level) / 255.0f) <= 1.0e-6f);
  }
}

REX_TEST_CASE(
    "A point filter of a fetch reads the last texel of a large texture that clamps halfway",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kWidth = 4096;
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kPointFetchShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  HLSLSampler& sampler = run.samplers.emplace_back();
  sampler.clamp_x = ClampMode::kClampToBorder;
  HLSLTexture& texture = run.textures.emplace_back();
  texture.is_float = true;
  texture.format = rex::test::kHLSLR8G8B8A8Unorm;
  texture.view_dimension = rex::test::HLSLViewDimension::k2D;
  texture.width = kWidth;
  texture.height = 1;
  texture.mip_count = 1;
  std::vector<u8> texels(size_t{kWidth} * 4);
  std::ranges::fill(std::span(texels).last(4), u8{255});
  texture.subresources = {texels};

  const std::array<u32, 6> words = MakeConstant(TextureFormat::k_8_8_8_8, kWidth, 1,
                                                ClampMode::kClampToHalfway, TextureSign::kUnsigned);
  HLSLDraw& draw = run.draws.emplace_back();
  draw.vertex_constants = {Float4{1.5f, 0.5f, 0.0f, 0.0f},
                           std::bit_cast<Float4>(Bits4{words[0], words[1], words[2], words[3]}),
                           std::bit_cast<Float4>(Bits4{words[4], words[5], 2, 0})};
  draw.shared_constants = rex::test::HLSLSharedConstants(layout).GetBytes();
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == 1);
  CHECK(vertices[0][1][0] == 1.0f);
}

REX_TEST_CASE("A fetch constant slot with its own filter reads the level of its bias and limits",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kSize = 8;
  const rex::xenos::ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> shader = compiler.Compile(kPointFetchShader, ShaderContainerType::kVertex);
  HLSLRun run;
  run.vertex_shader = shader;
  HLSLSampler& sampler = run.samplers.emplace_back();
  sampler.clamp_x = ClampMode::kRepeat;
  HLSLTexture& texture = run.textures.emplace_back();
  texture.is_float = true;
  texture.format = rex::test::kHLSLR8G8B8A8Unorm;
  texture.view_dimension = rex::test::HLSLViewDimension::k2D;
  texture.width = kSize;
  texture.height = kSize;
  texture.mip_count = 2;
  texture.subresources = {GetLevelBytes(kSize, 0), GetLevelBytes(kSize, 1)};

  struct Read {
    /** In 32nds of a level. */
    rex::i32 lod_bias;
    /** The gradients of the fetch cover 2 to the power of this count of texels. */
    f32 exponent;
    u32 level;
  };
  std::vector<Read> reads;
  TextureFetch constant = std::bit_cast<TextureFetch>(MakeConstant(
      TextureFormat::k_8_8_8_8, kSize, kSize, ClampMode::kRepeat, TextureSign::kUnsigned));
  constant.mip_max_level = 1;
  SECTION("a LOD bias") {
    reads = {{32, 0.0f, 1}, {32, -2.0f, 0}, {-32, 1.0f, 0}};
  }
  SECTION("a lowest level") {
    sampler.mip_min_level = 1;
    constant.mip_min_level = 1;
    reads = {{0, 0.0f, 1}, {0, -2.0f, 1}};
  }
  SECTION("a base map with a base address and a lowest level") {
    constant.mip_filter = rex::xenos::TextureFilter::kBaseMap;
    constant.base_address = 1;
    constant.mip_min_level = 1;
    reads = {{0, 0.0f, 0}, {0, -2.0f, 0}};
  }
  // The point and the linear fetch of a fetch constant slot in kPointFetchShader.
  constexpr std::array<u32, 2> kFunctions = {2, 5};
  for (const Read& read : reads) {
    constant.lod_bias = read.lod_bias;
    const auto words = std::bit_cast<std::array<u32, 6>>(constant);
    for (const u32 function : kFunctions) {
      HLSLDraw& draw = run.draws.emplace_back();
      draw.vertex_constants = {Float4{0.3125f, 0.625f, 0.0f, read.exponent},
                               std::bit_cast<Float4>(Bits4{words[0], words[1], words[2], words[3]}),
                               std::bit_cast<Float4>(Bits4{words[4], words[5], function, 0})};
      draw.shared_constants = rex::test::HLSLSharedConstants(layout).GetBytes();
    }
  }
  const std::vector<std::vector<Float4>> vertices = device.RunVertices(run);
  REQUIRE(vertices.size() == kFunctions.size() * reads.size());
  for (size_t i = 0; i < vertices.size(); ++i) {
    const u32 level = reads[i / kFunctions.size()].level;
    const bool linear = i % kFunctions.size() == 1;
    CAPTURE(i / kFunctions.size(), linear);
    const f32 size = static_cast<f32>(kSize >> level);
    const f32 x = linear ? 0.3125f * size - 0.5f : std::floor(0.3125f * size);
    const f32 y = linear ? 0.625f * size - 0.5f : std::floor(0.625f * size);
    // Entry 0 of a captured vertex is the position.
    const Float4& value = vertices[i][1];
    CHECK(std::abs(value[0] - 30.0f * x / 255.0f) <= 1.0e-6f);
    CHECK(std::abs(value[1] - 30.0f * y / 255.0f) <= 1.0e-6f);
    CHECK(std::abs(value[2] - static_cast<f32>(40 * level) / 255.0f) <= 1.0e-6f);
  }
}

namespace {

/** The point fetches of every texel of a 16 by 16 texture from slot 0 of a layout. */
class ValueFetches {
 public:
  static constexpr u32 kSize = 16;

  /** @param is_value_slot Whether a value texture rule selects the slot. */
  explicit ValueFetches(bool is_value_slot) : runner_(MakeValueLayout(is_value_slot)) {
    HLSLTexture texture;
    texture.is_float = true;
    texture.format = rex::test::kHLSLR8G8B8A8Unorm;
    texture.width = kSize;
    texture.height = kSize;
    std::vector<u8>& bytes = texture.subresources.emplace_back();
    for (u32 code = 0; code < kSize * kSize; ++code) {
      bytes.insert(bytes.end(), 4, static_cast<u8>(code));
    }
    runner_.SetTextures({std::move(texture)});
    runner_.SetSamplers({HLSLSampler{}});
  }

  /**
   * @param rows The scale, the offset and the limit of the slot, or none for a layout without them.
   * @return The fetched value of each code from 0 to 255.
   */
  std::vector<Bits4> Run(const std::vector<Float4>& rows) {
    using shader_test::Exec;
    using shader_test::Sequence;
    shader_test::Program program;
    program.AddBody(rex::test::MakeMove(0, false, 0, false));
    shader_test::TexFetchFields fetch;
    fetch.destination = 2;
    fetch.computed_lod = false;
    program.AddBody(fetch);
    program.AddBody(rex::test::MakeMove(0, true, 2, true));
    program.Add(Exec(0, 3, Sequence({false, true, false}), true));
    std::vector<rex::test::HLSLStageDraw> draws;
    for (u32 y = 0; y < kSize; ++y) {
      for (u32 x = 0; x < kSize; ++x) {
        rex::test::HLSLStageDraw& draw = draws.emplace_back();
        draw.constants = {Float4{(static_cast<f32>(x) + 0.5f) / kSize,
                                 (static_cast<f32>(y) + 0.5f) / kSize, 0.0f, 0.0f}};
        draw.texture_values = rows;
      }
    }
    return runner_.RunPixel(program, draws);
  }

 private:
  static rex::xenos::ShaderBindingLayout MakeValueLayout(bool is_value_slot) {
    rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
    if (is_value_slot) {
      layout.value_texture_rules.push_back({{}, {0}, false});
      rex::xenos::AddTextureValueConstant(layout);
    }
    return layout;
  }

  rex::test::HLSLStageRunner runner_;
};

/** The three rows of a slot with one row for every component. */
std::vector<Float4> MakeValueRows(const rex::gpu::TextureValueRow& row) {
  return {Float4{row.scale, row.scale, row.scale, row.scale},
          Float4{row.offset, row.offset, row.offset, row.offset},
          Float4{row.limit, row.limit, row.limit, row.limit}};
}

}  // namespace

REX_TEST_CASE("T-BIASED a fetch of a value slot gives the console's biased fractions",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kFormat8888 = 6;
  // The console value of each stored number that the file holds without an exponent bias.
  std::map<u32, u32> console;
  for (const rex::test::TexelFetchRecord& record :
       rex::test::ReadTexelFetchRecords("T-BIASED.txt", "T-BIASED")) {
    TextureFetch fetch{};
    fetch.dword_3 = record.fetch[3];
    REQUIRE(record.GetFormat() == kFormat8888);
    REQUIRE(std::has_single_bit(record.mask));
    const u32 component = static_cast<u32>(std::countr_zero(record.mask));
    REQUIRE(record.GetSign(component) == static_cast<u32>(TextureSign::kUnsignedBiased));
    if (fetch.exp_adjust != 0) {
      continue;
    }
    const rex::gpu::fetch::TextureFormatChannel& channel =
        rex::gpu::fetch::kTextureFormatRows[kFormat8888].components[component];
    const u32 code = (record.words[channel.word] >> channel.offset) & 0xFF;
    const auto [entry, is_new] = console.emplace(code, record.result[component]);
    CHECK(entry->second == record.result[component]);
  }
  REQUIRE(console.contains(0));
  REQUIRE(console.contains(0xFF));
  REQUIRE(console.size() >= 4);

  ValueFetches fetches(true);
  const std::vector<Bits4> values = fetches.Run(MakeValueRows(
      rex::gpu::GetTextureValueRow(rex::gpu::TextureValueKind::kBiasedFraction, 8, 255.0f, 0)));
  REQUIRE(values.size() == 256);
  for (const auto& [code, bits] : console) {
    for (u32 component = 0; component < 4; ++component) {
      CAPTURE(code, component);
      const f32 value = std::bit_cast<f32>(values[code][component]);
      CHECK(std::abs(value - std::bit_cast<f32>(bits)) <= 3.1e-5f);
    }
  }
  CHECK(values[0] == std::bit_cast<Bits4>(Float4{-1.0f, -1.0f, -1.0f, -1.0f}));
  CHECK(values[1] == values[0]);
  CHECK(values[255] == std::bit_cast<Bits4>(Float4{1.0f, 1.0f, 1.0f, 1.0f}));
  // The fractions rise with the stored number above the limit.
  for (u32 code = 2; code < 256; ++code) {
    CAPTURE(code);
    CHECK(std::bit_cast<f32>(values[code][0]) > std::bit_cast<f32>(values[code - 1][0]));
  }
}

REX_TEST_CASE("A fetch of a value slot with identity rows equals the fetch of an unmarked slot",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const std::vector<Bits4> plain = ValueFetches(false).Run({});
  const std::vector<Bits4> value =
      ValueFetches(true).Run(MakeValueRows(rex::gpu::TextureValueRow{}));
  REQUIRE(plain.size() == 256);
  CHECK(value == plain);
  for (u32 code = 0; code < plain.size(); ++code) {
    CAPTURE(code);
    CHECK(std::abs(std::bit_cast<f32>(plain[code][0]) - static_cast<f32>(code) / 255.0f) <=
          1.0e-6f);
  }
}
