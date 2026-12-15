/**
 * @file        tests/unit/gpu/window_offset_dxbc_test.cpp
 * @brief       DXBC of draws with the window offset in the EDRAM bases.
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
#include <functional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "d3d12_warp_draw.h"
#include "dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::Float4;
using rex::test::WARPDevice;
using rex::test::WARPDraw;
using rex::xenos::ShaderType;
namespace corpus = rex::test::ucode_corpus_detail;
namespace dxbc = rex::gpu::dxbc;
namespace ucode = rex::xenos::ucode;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** The register with PsParamGen. */
constexpr u32 kParamGenRegister = 2;

struct ParamGenOptions {
  bool param_gen = true;
  bool point = false;
  bool window_offset_in_edram_base = false;
  bool guest_pixel = false;
  u32 scale = 1;
  ShaderType type = ShaderType::kPixel;
};

/** A pixel shader exporting the PsParamGen register, or a vertex shader. */
std::vector<u32> ParamGenUcode(const ParamGenOptions& options) {
  if (options.type == ShaderType::kVertex) {
    return rex::test::BuildVertexUcode(1, 1);
  }
  const corpus::Instruction export_position =
      corpus::Export(std::to_underlying(ucode::ExportRegister::kPSColor0), kParamGenRegister);
  if (options.guest_pixel) {
    // The setting is for shaders that round the position.
    return corpus::AssembleExecs(
        {corpus::Alu(ucode::AluVectorOpcode::kFloor, 3, false, 0b0011, {kParamGenRegister, true},
                     {kParamGenRegister, true}, {0, true}),
         export_position});
  }
  return corpus::AssembleExecs({export_position});
}

void EditParamGen(const ParamGenOptions& options,
                  rex::gpu::DXBCShaderTranslator::Modification& modification) {
  if (options.type == ShaderType::kPixel) {
    modification.pixel.interpolator_mask = 0;
    if (options.param_gen) {
      modification.SetParamGenInterpolator(kParamGenRegister);
    }
    modification.pixel.param_gen_point = options.param_gen && options.point;
  }
}

/** Translates a shader with PsParamGen and passes it on. */
void TranslateParamGen(const ParamGenOptions& options,
                       const std::function<void(rex::test::PreparedDXBC&)>& use) {
  XenosOwner settings;
  rex::gpu::DXBCOptions dxbc_options;
  dxbc_options.window_offset_in_edram_base = options.window_offset_in_edram_base;
  dxbc_options.param_gen_guest_pixel = options.guest_pixel;
  std::vector<u32> words = ParamGenUcode(options);
  rex::test::PreparedDXBC prepared(
      words, options.type, false, settings, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        EditParamGen(options, modification);
      },
      options.scale, dxbc_options);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  use(prepared);
}

struct SystemConstantsDeclaration {
  /** Whether the resource definition names the window offset. */
  bool named = false;
  /** The declared size of the system constants. */
  u32 vectors = 0;
  /** The float additions of the whole shader. */
  u32 additions = 0;
};

SystemConstantsDeclaration GetDeclaration(const ParamGenOptions& options) {
  SystemConstantsDeclaration declaration;
  TranslateParamGen(options, [&](rex::test::PreparedDXBC& prepared) {
    const std::vector<u8>& bytes = prepared.Bytes();
    declaration.named = std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())
                            .find("xe_param_gen_window_offset") != std::string_view::npos;
    const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(bytes);
    for (size_t i = 0; i < stats.sequence.size(); ++i) {
      // The opcode, the operand, the ID, the bounds, the size and the space.
      const std::span<const u32> dwords = rex::test::InstructionDwords(stats, i);
      if (stats.sequence[i] == std::to_underlying(dxbc::Opcode::kDclConstantBuffer) &&
          dwords[3] == std::to_underlying(
                           rex::gpu::DXBCShaderTranslator::CbufferRegister::kSystemConstants)) {
        declaration.vectors = dwords[5];
      }
    }
    declaration.additions = rex::test::CountOpcode(stats, dxbc::Opcode::kAdd);
  });
  return declaration;
}

}  // namespace

REX_TEST_CASE("DXBC declares the window offset in the EDRAM bases only when configured",
              "[gpu][window_offset][dxbc]") {
  ParamGenOptions options;
  const SystemConstantsDeclaration param_gen = GetDeclaration(options);
  CHECK_FALSE(param_gen.named);
  options.window_offset_in_edram_base = true;
  const SystemConstantsDeclaration param_gen_window_offset = GetDeclaration(options);
  CHECK(param_gen_window_offset.named);
  CHECK(param_gen_window_offset.vectors == param_gen.vectors + 1);
  CHECK(param_gen_window_offset.vectors ==
        (sizeof(rex::gpu::DXBCShaderTranslator::SystemConstants) + 15) / 16);
  // X and Y at once.
  CHECK(param_gen_window_offset.additions == param_gen.additions + 1);

  // With the point coordinates too.
  options.point = true;
  const SystemConstantsDeclaration point_window_offset = GetDeclaration(options);
  options.window_offset_in_edram_base = false;
  CHECK(point_window_offset.additions == GetDeclaration(options).additions + 1);

  // Without PsParamGen, only the declaration differs.
  for (const ShaderType type : {ShaderType::kPixel, ShaderType::kVertex}) {
    ParamGenOptions plain_options;
    plain_options.param_gen = false;
    plain_options.type = type;
    const SystemConstantsDeclaration plain = GetDeclaration(plain_options);
    plain_options.window_offset_in_edram_base = true;
    const SystemConstantsDeclaration plain_window_offset = GetDeclaration(plain_options);
    CHECK_FALSE(plain.named);
    CHECK(plain_window_offset.named);
    CHECK(plain.vectors == param_gen.vectors);
    CHECK(plain_window_offset.vectors == param_gen_window_offset.vectors);
    CHECK(plain_window_offset.additions == plain.additions);
  }
}

REX_TEST_CASE("DXBC adds the window offset in the EDRAM bases to the PsParamGen position",
              "[gpu][window_offset][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kWidth = 4;
  constexpr u32 kHeight = 16;
  std::vector<WARPDraw> draws(3);
  draws[1].param_gen_window_offset = {80.0f, 240.0f};
  // The host pixel 4 rows down is the guest row 0 of the tile.
  draws[2].param_gen_window_offset = {0.0f, -4.0f};
  // Expanded points have their coordinates too.
  const std::vector<u8> point_vertex_shader = WARPDevice::CompileVertexShader(
      "void main(uint id : SV_VertexID, out float2 c : XESPRITETEXCOORD,"
      "          out float4 p : SV_Position) {"
      "  float2 t = float2(id == 1 ? 2.0 : 0.0, id == 2 ? 2.0 : 0.0);"
      "  p = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);"
      "  c = float2(0.25, 0.75);"
      "}");
  const auto check = [&](const ParamGenOptions& options) {
    TranslateParamGen(options, [&](rex::test::PreparedDXBC& prepared) {
      const auto pixels = device.Run(
          prepared.Bytes(), prepared.Shader(), draws, kWidth, kHeight, nullptr,
          options.point ? std::span<const u8>(point_vertex_shader) : std::span<const u8>());
      for (size_t i = 0; i < draws.size(); ++i) {
        for (u32 y = i == 2 ? 4 * options.scale : 0; y < kHeight; ++y) {
          for (u32 x = 0; x < kWidth; ++x) {
            CAPTURE(options.scale, options.guest_pixel, options.point, i, x, y);
            CAPTURE(options.window_offset_in_edram_base);
            const Float4& pixel = pixels[i][y * kWidth + x];
            std::array<f32, 2> expected = {static_cast<f32>(x) / static_cast<f32>(options.scale),
                                           static_cast<f32>(y) / static_cast<f32>(options.scale)};
            for (u32 axis = 0; axis < 2; ++axis) {
              if (options.guest_pixel) {
                expected[axis] = std::floor(expected[axis]);
              }
              if (options.window_offset_in_edram_base) {
                expected[axis] += draws[i].param_gen_window_offset[axis];
              }
              CHECK(std::abs(pixel[axis]) == expected[axis]);
            }
            // The sign of Y tells points from other primitives.
            CHECK_FALSE(std::signbit(pixel[0]));
            CHECK(std::signbit(pixel[1]) == options.point);
            if (options.point) {
              CHECK(pixel[2] == 0.25f);
              CHECK(pixel[3] == 0.75f);
            }
          }
        }
      }
    });
  };
  for (const u32 scale : {1u, 2u}) {
    for (const bool guest_pixel : {false, true}) {
      for (const bool point : {false, true}) {
        if (point && point_vertex_shader.empty()) {
          continue;
        }
        for (const bool enabled : {false, true}) {
          ParamGenOptions options;
          options.scale = scale;
          options.guest_pixel = guest_pixel;
          options.point = point;
          options.window_offset_in_edram_base = enabled;
          check(options);
        }
      }
    }
  }
}
