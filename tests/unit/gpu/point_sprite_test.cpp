/**
 * @file        tests/unit/gpu/point_sprite_test.cpp
 * @brief       Point sprite sizes from PA_SU_POINT_SIZE, the vertex shader and the export mode.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <bit>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "fake_title_context.h"
#include "gpu/xenos/draw_extent_estimator.h"
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
using rex::gpu::draw_state::GetDrawnPointDiameter;
using rex::gpu::draw_state::GetPointSizeConstants;
using rex::gpu::draw_state::PointSizeConstants;
using rex::xenos::VertexShaderExportMode;
namespace reg = rex::xenos::reg;

template <typename T>
void Write(rex::xenos::RegisterFile& regs, const T& value) {
  regs[T::kRegisterIndex] = value.value;
}

constexpr VertexShaderExportMode kExportModes[] = {
    VertexShaderExportMode::kPosition1Vector,
    VertexShaderExportMode::kPosition2VectorsSprite,
    VertexShaderExportMode::kPosition2VectorsEdge,
    VertexShaderExportMode::kPosition2VectorsKill,
    VertexShaderExportMode::kPosition2VectorsSpriteKill,
    VertexShaderExportMode::kPosition2VectorsEdgeKill,
    VertexShaderExportMode::kMultipass};

/** Radii 0.5 to 64 for the vertex size and 3 x 2 for the constant size, in 12.4 fixed point. */
void SetPointRegisters(rex::xenos::RegisterFile& regs, VertexShaderExportMode mode) {
  reg::PA_SU_POINT_MINMAX minmax{};
  minmax.min_size = 8;
  minmax.max_size = 1024;
  Write(regs, minmax);
  reg::PA_SU_POINT_SIZE size{};
  size.width = 48;
  size.height = 32;
  Write(regs, size);
  reg::SQ_PROGRAM_CNTL program{};
  program.vs_export_mode = mode;
  Write(regs, program);
}

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() {
    CHECK(point_size_by_export_mode.Reset());
    REX_SETTINGS().Unregister(*this);
  }
};

constexpr u32 kVertexBase = 0x280000;
/** vf0, the fetch constant of ucode_corpus_detail::VertexFetchPosition. */
constexpr u32 kVertexFetchConstant = 95;

/** vfetch r1 exported as the position, and c0 exported as oPts. */
std::vector<u32> PointSizeUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  constexpr u32 kPointSize =
      std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPointSizeEdgeFlagKillVertex);
  return detail::AssembleExecs(
      {detail::VertexFetchPosition(1, 0),
       detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition), 1),
       detail::Alu(rex::xenos::ucode::AluVectorOpcode::kMax, kPointSize, true, 0b0001, {0, false},
                   {0, false}, {0, true})});
}

}  // namespace

REX_TEST_CASE("Point size constants are the PA_SU_POINT registers as diameters",
              "[gpu][draw_state][point_sprite]") {
  auto regs = std::make_unique<rex::xenos::RegisterFile>();
  for (VertexShaderExportMode mode : kExportModes) {
    SetPointRegisters(*regs, mode);
    PointSizeConstants constants = GetPointSizeConstants(*regs, false);
    CHECK(constants.vertex_diameter_min == 1.0f);
    CHECK(constants.vertex_diameter_max == 128.0f);
    CHECK(constants.constant_diameter[0] == 6.0f);
    CHECK(constants.constant_diameter[1] == 4.0f);
  }
}

REX_TEST_CASE("The vertex shader point size is clamped as a signed integer",
              "[gpu][draw_state][point_sprite]") {
  auto regs = std::make_unique<rex::xenos::RegisterFile>();
  SetPointRegisters(*regs, VertexShaderExportMode::kPosition2VectorsSprite);
  PointSizeConstants constants = GetPointSizeConstants(*regs, false);
  using Diameter = std::array<f32, 2>;
  constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
  const f32 nan = std::numeric_limits<f32>::quiet_NaN();
  CHECK(GetDrawnPointDiameter(constants, std::nullopt) == Diameter{6.0f, 4.0f});
  CHECK(GetDrawnPointDiameter(constants, 10.0f) == Diameter{10.0f, 10.0f});
  CHECK(GetDrawnPointDiameter(constants, 0.25f) == Diameter{1.0f, 1.0f});
  CHECK(GetDrawnPointDiameter(constants, 1000.0f) == Diameter{128.0f, 128.0f});
  CHECK(GetDrawnPointDiameter(constants, 0.0f) == Diameter{1.0f, 1.0f});
  CHECK(GetDrawnPointDiameter(constants, -0.0f) == Diameter{1.0f, 1.0f});
  CHECK(GetDrawnPointDiameter(constants, -5.0f) == Diameter{1.0f, 1.0f});
  CHECK(GetDrawnPointDiameter(constants, kInfinity) == Diameter{128.0f, 128.0f});
  CHECK(GetDrawnPointDiameter(constants, -kInfinity) == Diameter{1.0f, 1.0f});
  CHECK(GetDrawnPointDiameter(constants, nan) == Diameter{128.0f, 128.0f});
  CHECK(GetDrawnPointDiameter(constants, -nan) == Diameter{1.0f, 1.0f});
}

REX_TEST_CASE("By export mode only the sprite modes take the vertex shader point size",
              "[gpu][draw_state][point_sprite]") {
  auto regs = std::make_unique<rex::xenos::RegisterFile>();
  constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
  const f32 nan = std::numeric_limits<f32>::quiet_NaN();
  for (VertexShaderExportMode mode : kExportModes) {
    CAPTURE(std::to_underlying(mode));
    SetPointRegisters(*regs, mode);
    const bool sprite = mode == VertexShaderExportMode::kPosition2VectorsSprite ||
                        mode == VertexShaderExportMode::kPosition2VectorsSpriteKill;
    CHECK(rex::gpu::draw_state::IsPointSizeExported(mode) == sprite);
    PointSizeConstants constants = GetPointSizeConstants(*regs, true);
    CHECK(constants.constant_diameter[0] == 6.0f);
    CHECK(constants.constant_diameter[1] == 4.0f);
    for (f32 vertex : {10.0f, 0.0f, -0.0f, -5.0f, 1000.0f, kInfinity, -kInfinity, nan, -nan}) {
      CAPTURE(vertex);
      std::array<f32, 2> diameter = GetDrawnPointDiameter(constants, vertex);
      if (sprite) {
        CHECK(diameter == GetDrawnPointDiameter(GetPointSizeConstants(*regs, false), vertex));
      } else {
        // The shaders clamp every write to -1, which selects the constant size.
        CHECK(std::bit_cast<u32>(rex::gpu::draw_state::ClampVertexPointDiameter(
                  vertex, constants)) == std::bit_cast<u32>(-1.0f));
        CHECK(diameter == std::array<f32, 2>{6.0f, 4.0f});
      }
    }
  }
}

REX_TEST_CASE("The point size export mode setting is off by default",
              "[gpu][draw_state][point_sprite]") {
  XenosOwner settings;
  CHECK_FALSE(settings.point_size_by_export_mode.Get());
}

REX_TEST_CASE("The draw extent estimate takes the point size the export mode selects",
              "[gpu][draw_state][point_sprite]") {
  XenosOwner settings;
  rex::test::FakeTitleContext memory(rex::test::GetTestMemory());
  auto regs = std::make_unique<rex::xenos::RegisterFile>();

  // One point at window Y 100 with XY given in window space.
  auto* vertex = rex::test::GetTestMemory().TranslatePhysical<f32*>(kVertexBase);
  vertex[0] = 0.0f;
  vertex[1] = 100.0f;
  vertex[2] = 0.0f;
  vertex[3] = 1.0f;
  rex::xenos::VertexFetch fetch{};
  fetch.type = rex::xenos::FetchConstantType::kVertex;
  fetch.address = kVertexBase >> 2;
  fetch.endian = rex::xenos::Endian::kNone;
  fetch.size = 4;
  const auto fetch_base = std::to_underlying(rex::xenos::Register::SHADER_CONSTANT_FETCH_00_0);
  (*regs)[fetch_base + kVertexFetchConstant * 2] = fetch.dword_0;
  (*regs)[fetch_base + kVertexFetchConstant * 2 + 1] = fetch.dword_1;
  reg::PA_CL_VTE_CNTL vte{};
  vte.vtx_xy_fmt = 1;
  Write(*regs, vte);
  reg::VGT_MAX_VTX_INDX max_index{};
  max_index.max_indx = 0xFFFFFF;
  Write(*regs, max_index);
  reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = rex::xenos::PrimitiveType::kPointList;
  initiator.source_select = rex::xenos::SourceSelect::kAutoIndex;
  initiator.num_indices = 1;
  Write(*regs, initiator);
  // oPts.x = 40, a radius of 20.
  (*regs)[rex::xenos::Register::SHADER_CONSTANT_000_X] = std::bit_cast<u32>(40.0f);

  const std::vector<u32> ucode = PointSizeUcode();
  rex::gpu::Shader shader(rex::xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(),
                          std::endian::native);
  rex::string::StringBuffer disassembly;
  shader.AnalyzeUcode(disassembly, "");
  REQUIRE((shader.GetWritesPointSizeEdgeFlagKillVertex() & 0b001) != 0);
  rex::gpu::DrawExtentEstimator estimator(*regs, settings, memory);

  // Rows 0 to 119 have their centers above 100.5 + 20, rows 0 to 101 above 100.5 + 2.
  constexpr u32 kVertexSizeRows = 120;
  constexpr u32 kConstantSizeRows = 102;
  for (VertexShaderExportMode mode : kExportModes) {
    if (mode == VertexShaderExportMode::kMultipass) {
      continue;
    }
    CAPTURE(std::to_underlying(mode));
    SetPointRegisters(*regs, mode);
    REQUIRE(settings.point_size_by_export_mode.Set(false));
    CHECK(estimator.EstimateVertexMaxY(shader) == kVertexSizeRows);
    REQUIRE(settings.point_size_by_export_mode.Set(true));
    CHECK(estimator.EstimateVertexMaxY(shader) ==
          (rex::gpu::draw_state::IsPointSizeExported(mode) ? kVertexSizeRows : kConstantSizeRows));
  }
}
