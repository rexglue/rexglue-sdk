/**
 * @file        tests/unit/gpu/gamma_resolve_test.cpp
 * @brief       Full resolves of 8_8_8_8_GAMMA average linear values with resolve_pwl_gamma_decode.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <cmath>
#include <memory>
#include <span>
#include <utility>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/xenos_settings.h"
#include "fake_title_context.h"
#include "test_memory.h"

namespace {

using rex::f32;
using rex::i32;
using rex::u32;
namespace xenos = rex::xenos;
namespace draw_state = rex::gpu::draw_state;
namespace reg = rex::xenos::reg;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** The shader: the codes of the samples, summed. */
f32 CodeSum(std::initializer_list<u32> gamma_bytes) {
  f32 sum = 0.0f;
  for (u32 gamma : gamma_bytes) {
    sum += static_cast<f32>(xenos::PWLGammaByteToLinearCode(gamma));
  }
  return sum;
}

/** The resolve output to an unsigned 8_8_8_8 destination as a byte. */
u32 GammaDestByte(std::initializer_list<u32> gamma_bytes, i32 exp_bias = 0) {
  f32 factor = std::ldexp(1.0f, exp_bias) / static_cast<f32>(gamma_bytes.size());
  f32 value = draw_state::GetResolvePWLGammaOutput(CodeSum(gamma_bytes), factor, true);
  // NOLINTNEXTLINE(bugprone-incorrect-roundings): as the shader converts
  return static_cast<u32>(value * 255.0f + 0.5f);
}

f32 LinearDestValue(std::initializer_list<u32> gamma_bytes, i32 exp_bias = 0) {
  f32 factor = std::ldexp(1.0f, exp_bias) / static_cast<f32>(gamma_bytes.size());
  return draw_state::GetResolvePWLGammaOutput(CodeSum(gamma_bytes), factor, false);
}

constexpr u32 kVerticesAddress = 0x1000;

/** A 32x32 resolve of render target 0 in the given format to an 8_8_8_8 destination. */
draw_state::ResolveRequest Resolve(const XenosOwner& settings,
                                   xenos::ColorRenderTargetFormat format,
                                   xenos::SurfaceNumberFormat dest_number) {
  rex::test::FakeTitleContext memory(rex::test::GetTestMemory());
  const std::array<float, 6> vertices{0.0f, 0.0f, 32.0f, 0.0f, 32.0f, 32.0f};
  REQUIRE(memory.CopyToPhysical(kVerticesAddress, std::as_bytes(std::span(vertices))).has_value());
  auto regs = std::make_unique<xenos::RegisterFile>();
  auto write = [&](const auto& value) {
    (*regs)[std::remove_cvref_t<decltype(value)>::kRegisterIndex] = value.value;
  };
  xenos::VertexFetch fetch{};
  fetch.type = xenos::FetchConstantType::kVertex;
  fetch.address = kVerticesAddress >> 2;
  fetch.size = 6;
  (*regs)[std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0)] = fetch.dword_0;
  (*regs)[std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0) + 1] = fetch.dword_1;
  reg::RB_SURFACE_INFO surface{};
  surface.surface_pitch = 1280;
  write(surface);
  reg::RB_COLOR_INFO color_info{};
  color_info.color_format = format;
  write(color_info);
  reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
  window_tl.window_offset_disable = 1;
  write(window_tl);
  reg::PA_SC_WINDOW_SCISSOR_BR window_br{};
  window_br.br_x = 1280;
  window_br.br_y = 720;
  write(window_br);
  reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
  screen_br.br_x = 1280;
  screen_br.br_y = 720;
  write(screen_br);
  reg::RB_COPY_DEST_INFO dest_info{};
  dest_info.copy_dest_format = xenos::ColorFormat::k_8_8_8_8;
  dest_info.copy_dest_number = dest_number;
  write(dest_info);
  reg::RB_COPY_DEST_PITCH dest_pitch{};
  dest_pitch.copy_dest_pitch = 64;
  dest_pitch.copy_dest_height = 64;
  write(dest_pitch);
  (*regs)[std::to_underlying(xenos::Register::RB_COPY_DEST_BASE)] = 0x200000;
  draw_state::ResolveRequest info;
  REQUIRE(draw_state::GetResolveInfo(settings, *regs, memory, 1, 1, false, false, info));
  return info;
}

/** A gamma color copy request without registers. */
draw_state::ResolveRequest GammaCopy(bool decode, xenos::MSAASamples msaa,
                                     xenos::CopySampleSelect sample_select,
                                     xenos::ColorFormat dest_format,
                                     xenos::SurfaceNumberFormat dest_number, i32 exp_bias = 0) {
  draw_state::ResolveRequest request{};
  request.rb_copy_control.copy_command = xenos::CopyCommand::kConvert;
  request.color_edram_info.pitch_tiles = 16;
  request.color_edram_info.msaa_samples = msaa;
  request.color_edram_info.format =
      static_cast<u32>(xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA);
  request.coordinate_info.width_div_8 = 4;
  request.coordinate_info.draw_resolution_scale_x = 1;
  request.coordinate_info.draw_resolution_scale_y = 1;
  request.height_div_8 = 4;
  request.copy_dest_info.copy_dest_format = dest_format;
  request.copy_dest_info.copy_dest_number = dest_number;
  request.copy_dest_info.copy_dest_exp_bias = exp_bias;
  request.copy_dest_coordinate_info.pitch_aligned_div_32 = 1;
  request.copy_dest_coordinate_info.height_aligned_div_32 = 1;
  request.copy_dest_coordinate_info.copy_sample_select = sample_select;
  request.decode_pwl_gamma = decode;
  return request;
}

}  // namespace

TEST_CASE("PWL gamma byte to linear code matches the float decode", "[gpu][gamma][resolve]") {
  for (u32 gamma = 0; gamma <= 0xFF; ++gamma) {
    INFO("gamma " << gamma);
    f32 linear = xenos::PWLGammaToLinear(static_cast<f32>(gamma) * (1.0f / 255.0f));
    CHECK(xenos::PWLGammaByteToLinearCode(gamma) ==
          static_cast<u32>(std::lround(linear * 1023.0f)));
  }
  CHECK(xenos::PWLGammaByteToLinearCode(0) == 0);
  CHECK(xenos::PWLGammaByteToLinearCode(0xFF) == 1023);
  CHECK(xenos::PWLGammaByteToLinearCode(0x1FF) == 1023);
}

TEST_CASE("Linear code to PWL gamma byte matches the float encode", "[gpu][gamma][resolve]") {
  for (u32 code = 0; code <= 1023; ++code) {
    INFO("code " << code);
    // Mid code, away from the truncation edges the float form is exposed to.
    f32 gamma = xenos::LinearToPWLGamma((static_cast<f32>(code) + 0.5f) * (1.0f / 1023.0f));
    CHECK(xenos::LinearCodeToPWLGammaByte(code) == static_cast<u32>(std::lround(gamma * 255.0f)));
  }
  CHECK(xenos::LinearCodeToPWLGammaByte(1023) == 0xFF);
  CHECK(xenos::LinearCodeToPWLGammaByte(5000) == 0xFF);
}

TEST_CASE("Every gamma byte decodes to a linear code that encodes back to it",
          "[gpu][gamma][resolve]") {
  for (u32 gamma = 0; gamma <= 0xFF; ++gamma) {
    INFO("gamma " << gamma);
    CHECK(xenos::LinearCodeToPWLGammaByte(xenos::PWLGammaByteToLinearCode(gamma)) == gamma);
    // So one sample through the full copy to an 8_8_8_8 destination keeps its byte.
    CHECK(GammaDestByte({gamma}) == gamma);
  }
}

TEST_CASE("A single gamma sample to a linear destination is its linear value",
          "[gpu][gamma][resolve]") {
  for (u32 gamma = 0; gamma <= 0xFF; ++gamma) {
    INFO("gamma " << gamma);
    f32 linear = xenos::PWLGammaToLinear(static_cast<f32>(gamma) * (1.0f / 255.0f));
    CHECK(std::fabs(LinearDestValue({gamma}) - linear) <= 1.0e-6f);
  }
  CHECK(LinearDestValue({0xFF}) == 1.0f);
}

TEST_CASE("Gamma samples are averaged as linear codes", "[gpu][gamma][resolve]") {
  // Black and white: linear code 511.5, truncated to 511, is gamma 191, not the byte mean 128.
  CHECK(GammaDestByte({0x00, 0xFF}) == 191);
  CHECK(std::fabs(LinearDestValue({0x00, 0xFF}) - 0.5f) <= 1.0e-7f);
  // Equal samples keep their byte for every sample count.
  for (u32 gamma = 0; gamma <= 0xFF; ++gamma) {
    INFO("gamma " << gamma);
    CHECK(GammaDestByte({gamma, gamma}) == gamma);
    CHECK(GammaDestByte({gamma, gamma, gamma, gamma}) == gamma);
  }
  // Gamma 64 and 65 are codes 64 and 66, mean 65, which encodes back to gamma 64 (the byte mean
  // rounds to 65).
  REQUIRE(xenos::PWLGammaByteToLinearCode(65) == 66);
  CHECK(GammaDestByte({64, 65}) == 64);
  // Codes 63 and 66 average to 64.5, truncated like the encoder to 64.
  CHECK(GammaDestByte({63, 65}) == 64);
  // Four samples, linear mean (0 + 0 + 1023 + 1023) / 4.
  CHECK(GammaDestByte({0x00, 0x00, 0xFF, 0xFF}) == 191);
  CHECK(std::fabs(LinearDestValue({0x00, 0x00, 0xFF, 0xFF}) - 0.5f) <= 1.0e-7f);
}

TEST_CASE("The gamma resolve exponent bias scales linear codes", "[gpu][gamma][resolve]") {
  // Doubling clamps at white for gamma destinations.
  CHECK(GammaDestByte({0xFF}, 1) == 0xFF);
  CHECK(LinearDestValue({0xFF}, 1) == 2.0f);
  // White halved is code 511.5, truncated to 511, gamma 191; quartered 255.75, gamma 127.
  CHECK(GammaDestByte({0xFF}, -1) == 191);
  CHECK(GammaDestByte({0xFF}, -2) == 127);
  CHECK(std::fabs(LinearDestValue({0xFF}, -1) - 0.5f) <= 1.0e-7f);
  // Gamma 192 is code 516, halved 258, gamma 128.
  CHECK(GammaDestByte({192}, -1) == 128);
}

TEST_CASE("Gamma resolve destinations are the unsigned 8_8_8_8 formats", "[gpu][gamma][resolve]") {
  using F = xenos::ColorFormat;
  using N = xenos::SurfaceNumberFormat;
  CHECK(draw_state::IsResolvePWLGammaDestination(F::k_8_8_8_8, N::kUnsignedRepeatingFraction));
  CHECK(draw_state::IsResolvePWLGammaDestination(F::k_8_8_8_8_A, N::kUnsignedRepeatingFraction));
  CHECK(draw_state::IsResolvePWLGammaDestination(F::k_8_8_8_8_AS_16_16_16_16,
                                                 N::kUnsignedRepeatingFraction));
  CHECK_FALSE(draw_state::IsResolvePWLGammaDestination(F::k_8_8_8_8, N::kSignedRepeatingFraction));
  CHECK_FALSE(draw_state::IsResolvePWLGammaDestination(F::k_8_8_8_8, N::kUnsignedInteger));
  CHECK_FALSE(
      draw_state::IsResolvePWLGammaDestination(F::k_2_10_10_10, N::kUnsignedRepeatingFraction));
  CHECK_FALSE(draw_state::IsResolvePWLGammaDestination(F::k_8, N::kUnsignedRepeatingFraction));
  CHECK_FALSE(draw_state::IsResolvePWLGammaDestination(F::k_16_16_16_16_FLOAT, N::kFloat));
}

TEST_CASE("The gamma decode flag is bit 30 of the resolve EDRAM info", "[gpu][gamma][resolve]") {
  draw_state::ResolveEDRAMLayout edram_info;
  edram_info.decode_pwl_gamma = 1;
  // The full resolve shaders test 1 << 30.
  CHECK(edram_info.packed == (1u << 30));
  edram_info.fill_half_pixel_offset = 1;
  CHECK(edram_info.packed == ((1u << 30) | (1u << 29)));
}

TEST_CASE("Gamma resolve decoding is off unless set", "[gpu][gamma][resolve][settings]") {
  XenosOwner settings;
  CHECK_FALSE(settings.resolve_pwl_gamma_decode.Get());
  CHECK(settings.resolve_pwl_gamma_decode.GetDefaultText() == "false");
  using F = xenos::ColorRenderTargetFormat;
  using N = xenos::SurfaceNumberFormat;
  CHECK_FALSE(
      Resolve(settings, F::k_8_8_8_8_GAMMA, N::kUnsignedRepeatingFraction).decode_pwl_gamma);
  REQUIRE(REX_SETTINGS().SetText("gpu.xenos.resolve_pwl_gamma_decode", "true"));
  CHECK(settings.resolve_pwl_gamma_decode.Get());
  CHECK(Resolve(settings, F::k_8_8_8_8_GAMMA, N::kUnsignedRepeatingFraction).decode_pwl_gamma);
  CHECK_FALSE(Resolve(settings, F::k_8_8_8_8, N::kUnsignedRepeatingFraction).decode_pwl_gamma);
  CHECK_FALSE(Resolve(settings, F::k_2_10_10_10, N::kUnsignedRepeatingFraction).decode_pwl_gamma);
  REQUIRE(REX_SETTINGS().Reset("gpu.xenos.resolve_pwl_gamma_decode"));
  CHECK_FALSE(settings.resolve_pwl_gamma_decode.Get());
}

TEST_CASE("Gamma resolve copies pick the shader and set the decode bit", "[gpu][gamma][resolve]") {
  using F = xenos::ColorFormat;
  using N = xenos::SurfaceNumberFormat;
  using S = xenos::CopySampleSelect;
  using Index = draw_state::ResolveCopyShaderIndex;
  constexpr N kUnorm = N::kUnsignedRepeatingFraction;
  auto pick = [](const draw_state::ResolveRequest& request, bool& decode_bit) {
    draw_state::ResolveCopyShaderConstants constants;
    u32 groups_x, groups_y;
    Index shader = request.GetCopyShader(1, 1, constants, groups_x, groups_y);
    decode_bit = constants.dest_relative.edram_info.decode_pwl_gamma != 0;
    return shader;
  };
  bool bit;
  for (bool decode : {false, true}) {
    INFO("decode " << decode);
    // One sample to unsigned 8_8_8_8: a copy either way.
    CHECK(pick(GammaCopy(decode, xenos::MSAASamples::k1X, S::k0, F::k_8_8_8_8, kUnorm), bit) ==
          Index::kFast32bpp1x2xMSAA);
    CHECK_FALSE(bit);
    CHECK(pick(GammaCopy(decode, xenos::MSAASamples::k4X, S::k2, F::k_8_8_8_8_A, kUnorm), bit) ==
          Index::kFast32bpp4xMSAA);
    CHECK_FALSE(bit);
    // Averaged samples, exponent bias or another format: the full copy, decoding when set.
    CHECK(pick(GammaCopy(decode, xenos::MSAASamples::k4X, S::k0123, F::k_8_8_8_8, kUnorm), bit) ==
          Index::kFull32bpp);
    CHECK(bit == decode);
    CHECK(pick(GammaCopy(decode, xenos::MSAASamples::k1X, S::k0, F::k_8_8_8_8, kUnorm, 1), bit) ==
          Index::kFull32bpp);
    CHECK(bit == decode);
    CHECK(
        pick(GammaCopy(decode, xenos::MSAASamples::k2X, S::k01, F::k_16_16_16_16_FLOAT, N::kFloat),
             bit) == Index::kFull64bpp);
    CHECK(bit == decode);
    CHECK(pick(GammaCopy(decode, xenos::MSAASamples::k1X, S::k0, F::k_8, kUnorm), bit) ==
          Index::kFull8bpp);
    CHECK(bit == decode);
  }
  // One sample to a signed 8_8_8_8 destination is converted, so it is not a copy.
  CHECK(pick(GammaCopy(false, xenos::MSAASamples::k1X, S::k0, F::k_8_8_8_8,
                       N::kSignedRepeatingFraction),
             bit) == Index::kFull32bpp);
  CHECK_FALSE(bit);
  CHECK(pick(GammaCopy(true, xenos::MSAASamples::k1X, S::k0, F::k_8_8_8_8,
                       N::kSignedRepeatingFraction),
             bit) == Index::kFull32bpp);
  CHECK(bit);
  // Depth copies never decode.
  draw_state::ResolveRequest depth =
      GammaCopy(true, xenos::MSAASamples::k1X, S::k0, F::k_8_8_8_8, kUnorm);
  depth.rb_copy_control.copy_src_select = 4;
  depth.depth_edram_info = depth.color_edram_info;
  depth.depth_edram_info.is_depth = 1;
  depth.depth_edram_info.format = 0;
  pick(depth, bit);
  CHECK_FALSE(bit);
}
