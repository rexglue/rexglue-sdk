/**
 * @file        tests/unit/gpu/draw_extent_estimator_test.cpp
 * @brief       Vertex extent and covered rectangle estimates from the CPU vertex shader.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/reporters/catch_reporter_event_listener.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <rex/guest.h>
#include <rex/platform/perf.h>
#include <rex/result.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/draw_extent_estimator.h"
#include "xenos/shader/interpreter.h"
#include "xenos/shader/shader.h"
#include "gpu/xenos/xenos_counters.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u32;
namespace xenos = rex::xenos;

constexpr u32 kIndexBase = 0x100000;
constexpr u32 kVertexBase = 0x200000;
/** vf0, the fetch constant of ucode_corpus_detail::VertexFetchPosition. */
constexpr u32 kVertexFetchConstant = 95;

#ifdef REX_TEST_PERF_COUNTERS_BUILD
/** Registers the Xenos counters first, as REX_PERF_ADD looks up its counter once. */
class XenosCountersListener : public Catch::EventListenerBase {
 public:
  using Catch::EventListenerBase::EventListenerBase;

  void testRunStarting(const Catch::TestRunInfo&) override { rex::gpu::RegisterXenosCounters(); }
};

const auto kXenosCountersRegistrar =
    rex::test::RegisterListener<XenosCountersListener>("XenosCountersListener"_catch_sr);
#endif

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** vfetch r1 at the index in r0.x, exported as the position. */
std::vector<u32> PositionUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  return detail::AssembleExecs(
      {detail::VertexFetchPosition(1, 0),
       detail::Export(std::to_underlying(xenos::ucode::ExportRegister::kVSPosition), 1)});
}

/** Forwards to a FakeTitleContext and counts the read-only spans taken. */
class CountingPhysicalMemory final : public rex::IPhysicalMemory {
 public:
  explicit CountingPhysicalMemory(rex::IPhysicalMemory& memory) : memory_(memory) {}

  rex::Result<void> CopyFromPhysical(u32 address, std::span<std::byte> out) override {
    return memory_.CopyFromPhysical(address, out);
  }
  rex::Result<void> CopyToPhysical(u32 address, std::span<const std::byte> data) override {
    return memory_.CopyToPhysical(address, data);
  }
  rex::Result<std::span<const std::byte>> GetReadOnlyPhysicalSpan(
      rex::PhysicalRange range) override {
    ++reads_;
    return memory_.GetReadOnlyPhysicalSpan(range);
  }
  rex::Result<std::span<std::byte>> GetWritablePhysicalSpan(rex::PhysicalRange range) override {
    return memory_.GetWritablePhysicalSpan(range);
  }
  rex::Result<void> StoreRelease32(u32 address, u32 value) override {
    return memory_.StoreRelease32(address, value);
  }
  rex::Result<u32> LoadAcquire32(u32 address) override { return memory_.LoadAcquire32(address); }

  rex::u64 GetReads() const { return reads_; }

 private:
  rex::IPhysicalMemory& memory_;
  rex::u64 reads_ = 0;
};

/** A vertex shader, vertex buffer and index buffer for EstimateVertexMaxY. */
class ExtentDraw {
 public:
  explicit ExtentDraw(const std::vector<u32>& ucode)
      : registers_(std::make_unique<xenos::RegisterFile>()),
        title_(rex::test::GetTestMemory()),
        memory_(title_),
        shader_(xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(), std::endian::native),
        estimator_(*registers_, settings_, memory_) {
    rex::string::StringBuffer disasm;
    shader_.AnalyzeUcode(disasm, {});
    REQUIRE(rex::gpu::ShaderInterpreter::CanInterpretShader(shader_));
    xenos::reg::PA_CL_VTE_CNTL vte{};
    vte.vtx_xy_fmt = 1;
    Set(vte);
    SetIndexBounds(0, 0xFFFFFF);
  }

  /** Writes a vertex (0, y, 0, 1) per value and binds them to the fetch constant. */
  void SetVertexYs(const std::vector<f32>& ys) {
    auto* vertices = rex::test::GetTestMemory().TranslatePhysical<f32*>(kVertexBase);
    for (size_t i = 0; i < ys.size(); ++i) {
      vertices[i * 4] = 0.0f;
      vertices[i * 4 + 1] = ys[i];
      vertices[i * 4 + 2] = 0.0f;
      vertices[i * 4 + 3] = 1.0f;
    }
    xenos::VertexFetch fetch{};
    fetch.type = xenos::FetchConstantType::kVertex;
    fetch.address = kVertexBase >> 2;
    fetch.endian = xenos::Endian::kNone;
    fetch.size = static_cast<u32>(ys.size() * 4);
    const auto base = std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0);
    (*registers_)[base + kVertexFetchConstant * 2] = fetch.dword_0;
    (*registers_)[base + kVertexFetchConstant * 2 + 1] = fetch.dword_1;
  }

  void SetIndexBounds(u32 min_index, u32 max_index) {
    xenos::reg::VGT_MIN_VTX_INDX min{};
    min.min_indx = min_index;
    Set(min);
    xenos::reg::VGT_MAX_VTX_INDX max{};
    max.max_indx = max_index;
    Set(max);
  }

  /** Enables the primitive reset index, or disables it with nullopt. */
  void SetResetIndex(std::optional<u32> reset_index) {
    xenos::reg::PA_SU_SC_MODE_CNTL mode{};
    mode.multi_prim_ib_ena = reset_index.has_value();
    Set(mode);
    xenos::reg::VGT_MULTI_PRIM_IB_RESET_INDX reset{};
    reset.reset_indx = reset_index.value_or(0);
    Set(reset);
  }

  /** Sets up a 32-bit indexed triangle list, with num_indices from the list if 0. */
  void SetIndices(const std::vector<u32>& indices, u32 num_indices = 0) {
    auto* guest = rex::test::GetTestMemory().TranslatePhysical<u32*>(kIndexBase);
    std::copy(indices.begin(), indices.end(), guest);
    xenos::reg::VGT_DMA_SIZE dma_size{};
    dma_size.num_words = static_cast<u32>(indices.size());
    dma_size.swap_mode = xenos::Endian::kNone;
    Set(dma_size);
    (*registers_)[xenos::Register::VGT_DMA_BASE] = kIndexBase;
    SetInitiator(xenos::SourceSelect::kDMA,
                 num_indices ? num_indices : static_cast<u32>(indices.size()));
  }

  void SetAutoIndices(u32 count) { SetInitiator(xenos::SourceSelect::kAutoIndex, count); }

  u32 Estimate() { return estimator_.EstimateVertexMaxY(shader_); }

  /** Returns the vertex shader runs of a DMA draw: one vfetch each, after one index buffer read. */
  rex::u64 CountExecutions(const std::vector<u32>& indices) {
    SetIndices(indices);
    const rex::u64 before = memory_.GetReads();
    Estimate();
    return memory_.GetReads() - before - 1;
  }

  /** Sets up the indices and returns the estimate. */
  u32 Draw(const std::vector<u32>& indices, u32 num_indices = 0) {
    SetIndices(indices, num_indices);
    return Estimate();
  }

 private:
  template <typename T>
  void Set(T value) {
    (*registers_)[T::kRegisterIndex] = value.value;
  }

  void SetInitiator(xenos::SourceSelect source, u32 count) {
    xenos::reg::VGT_DRAW_INITIATOR initiator{};
    initiator.prim_type = xenos::PrimitiveType::kTriangleList;
    initiator.source_select = source;
    initiator.index_size = xenos::IndexFormat::kInt32;
    initiator.num_indices = count;
    Set(initiator);
  }

  XenosOwner settings_;
  std::unique_ptr<xenos::RegisterFile> registers_;
  rex::test::FakeTitleContext title_;
  CountingPhysicalMemory memory_;
  rex::gpu::Shader shader_;
  rex::gpu::DrawExtentEstimator estimator_;
};

/** Triangle list indices of a side x side vertex grid, each inner vertex used 6 times. */
std::vector<u32> GridIndices(u32 side) {
  std::vector<u32> indices;
  indices.reserve(size_t{side - 1} * (side - 1) * 6);
  for (u32 y = 0; y + 1 < side; ++y) {
    for (u32 x = 0; x + 1 < side; ++x) {
      const u32 v = y * side + x;
      for (u32 index : {v, v + 1, v + side, v + 1, v + side + 1, v + side}) {
        indices.push_back(index);
      }
    }
  }
  return indices;
}

/** Y of each vertex of a side x side grid, 4 per row. */
std::vector<f32> GridYs(u32 side) {
  std::vector<f32> ys(size_t{side} * side);
  for (size_t i = 0; i < ys.size(); ++i) {
    const size_t row = i / side;
    ys[i] = static_cast<f32>(row) * 4.0f + 1.5f;
  }
  return ys;
}

std::vector<u32> Iota(u32 count) {
  std::vector<u32> indices(count);
  for (u32 i = 0; i < count; ++i) {
    indices[i] = i;
  }
  return indices;
}

}  // namespace

REX_TEST_CASE("The extent is the same when indices repeat", "[gpu]") {
  constexpr u32 kSide = 8;
  ExtentDraw draw(PositionUcode());
  auto ys = GridYs(kSide);
  draw.SetVertexYs(ys);
  const auto grid = GridIndices(kSide);
  REQUIRE(grid.size() == 294);
  const u32 repeated = draw.Draw(grid);
  const u32 distinct = draw.Draw(Iota(kSide * kSide));
  CHECK(repeated == distinct);
  CHECK(repeated > 8);
  CHECK(repeated < 64);

  ys[10] = 1000.0f;
  draw.SetVertexYs(ys);
  const u32 raised = draw.Draw(grid);
  CHECK(raised > repeated);
  CHECK(raised == draw.Draw(Iota(kSide * kSide)));
}

REX_TEST_CASE("Reset indices are skipped and indices past the DMA size read as 0", "[gpu]") {
  ExtentDraw draw(PositionUcode());
  std::vector<f32> ys(10);
  for (size_t i = 0; i < ys.size(); ++i) {
    ys[i] = 10.0f + static_cast<f32>(i);
  }
  ys[0] = 400.0f;
  ys[7] = 500.0f;
  draw.SetVertexYs(ys);

  const u32 without_7 = draw.Draw({1, 2, 3});
  const u32 with_7 = draw.Draw({1, 2, 7, 3});
  CHECK(with_7 > without_7);
  draw.SetResetIndex(7);
  CHECK(draw.Draw({1, 2, 7, 3}) == without_7);
  draw.SetResetIndex(std::nullopt);

  const u32 with_0 = draw.Draw({1, 2, 3, 0});
  CHECK(with_0 > without_7);
  // Leaves index 1 after the 3 words, so a read past them would not give vertex 0.
  CHECK(draw.Draw({1, 2, 3, 1}) == without_7);
  CHECK(draw.Draw({1, 2, 3}, 4) == with_0);
}

REX_TEST_CASE("Indices are clamped to the min and max index", "[gpu]") {
  ExtentDraw draw(PositionUcode());
  std::vector<f32> ys(10);
  for (size_t i = 0; i < ys.size(); ++i) {
    ys[i] = 20.0f * static_cast<f32>(i + 1);
  }
  draw.SetVertexYs(ys);

  const u32 unclamped = draw.Draw({1, 7});
  const u32 low = draw.Draw({0, 1});
  draw.SetIndexBounds(0, 5);
  const u32 clamped = draw.Draw({1, 7});
  CHECK(clamped < unclamped);
  CHECK(clamped == draw.Draw({1, 5}));

  draw.SetIndexBounds(3, 0xFFFFFF);
  const u32 raised = draw.Draw({0, 1});
  CHECK(raised > low);
  CHECK(raised == draw.Draw({3}));
}

REX_TEST_CASE("The CPU vertex shader runs once per distinct clamped index", "[gpu]") {
  ExtentDraw draw(PositionUcode());
  std::vector<f32> ys(100);
  for (size_t i = 0; i < ys.size(); ++i) {
    ys[i] = static_cast<f32>(i);
  }
  draw.SetVertexYs(ys);

  std::vector<u32> indices(600);
  for (size_t i = 0; i < indices.size(); ++i) {
    indices[i] = static_cast<u32>((i * 7) % 100);
  }
  CHECK(draw.CountExecutions(indices) == 100);
  // The bitmap is cleared after each draw.
  CHECK(draw.CountExecutions(indices) == 100);

#ifdef REX_TEST_PERF_COUNTERS_BUILD
  // Every index read is counted, and only the distinct ones run the shader.
  const auto vs_indices = rex::platform::FindCounter("extent_estimator_vs_indices");
  const auto vs_executions = rex::platform::FindCounter("extent_estimator_vs_executions");
  if (!vs_indices || !vs_executions) {
    FAIL("the extent estimator counters are not registered");
  }
  const rex::i64 indices_before = rex::platform::GetCounter(*vs_indices);
  const rex::i64 executions_before = rex::platform::GetCounter(*vs_executions);
  draw.Draw(indices);
  CHECK(rex::platform::GetCounter(*vs_indices) - indices_before == 600);
  CHECK(rex::platform::GetCounter(*vs_executions) - executions_before == 100);
#endif

  draw.SetIndexBounds(5, 0xFFFFFF);
  CHECK(draw.CountExecutions(Iota(10)) == 5);
}

namespace {

struct Vertex {
  f32 x;
  f32 y;
  f32 z = 0.0f;
  f32 w = 1.0f;
};

/** The position, and r1 exported again as register 63 with a component mask when it is not 0. */
std::vector<u32> RectangleUcode(u32 extra_export_mask = 0) {
  namespace detail = rex::test::ucode_corpus_detail;
  std::vector<detail::Instruction> instructions{
      detail::VertexFetchPosition(1, 0),
      detail::Export(std::to_underlying(xenos::ucode::ExportRegister::kVSPosition), 1)};
  if (extra_export_mask) {
    instructions.push_back(detail::Alu(
        xenos::ucode::AluVectorOpcode::kMax,
        std::to_underlying(xenos::ucode::ExportRegister::kVSPointSizeEdgeFlagKillVertex), true,
        extra_export_mask, {1, true}, {1, true}, {0, true}));
  }
  return detail::AssembleExecs(instructions);
}

/** A position export and a memory export of the position. */
std::vector<u32> MemExportRectangleUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  return detail::AssembleExecs(
      {detail::VertexFetchPosition(1, 0),
       detail::Export(std::to_underlying(xenos::ucode::ExportRegister::kVSPosition), 1),
       detail::Export(std::to_underlying(xenos::ucode::ExportRegister::kExportData0), 1)});
}

/** A position export after a texture fetch into another register. */
std::vector<u32> TextureFetchRectangleUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  return detail::AssembleExecs(
      {detail::VertexFetchPosition(1, 0), detail::TextureFetch2D(2, 0, 0),
       detail::Export(std::to_underlying(xenos::ucode::ExportRegister::kVSPosition), 1)});
}

/** A rectangle list in pixels with clipping disabled and no other state limiting it. */
class RectangleDraw {
 public:
  explicit RectangleDraw(const std::vector<u32>& ucode = RectangleUcode())
      : registers(std::make_unique<xenos::RegisterFile>()),
        title_(rex::test::GetTestMemory()),
        shared(title_),
        shader_(xenos::ShaderType::kVertex, 1, ucode.data(), ucode.size(), std::endian::native),
        estimator_(*registers, settings, title_) {
    rex::string::StringBuffer disasm;
    shader_.AnalyzeUcode(disasm, {});
    vte.vtx_xy_fmt = 1;
    vte.vtx_z_fmt = 1;
    vte.vtx_w0_fmt = 1;
    clip.clip_disable = 1;
    vtx_cntl.pix_center = xenos::PixelCenter::kOGLHalf;
    surface.surface_pitch = 1280;
    initiator.prim_type = xenos::PrimitiveType::kRectangleList;
    initiator.source_select = xenos::SourceSelect::kAutoIndex;
    initiator.num_indices = 3;
    scissor_br.br_x = 1280;
    scissor_br.br_y = 720;
    xenos::reg::PA_SC_SCREEN_SCISSOR_BR screen_br{};
    screen_br.br_x = 8192;
    screen_br.br_y = 8192;
    Set(screen_br);
    xenos::reg::VGT_MAX_VTX_INDX max{};
    max.max_indx = 0xFFFFFF;
    Set(max);
  }

  /** Writes the vertices and draws them. */
  std::optional<rex::gpu::DrawExtentEstimator::PixelRectangle> Draw(
      const std::vector<Vertex>& vertices, bool resolution_scaled = false) {
    auto* guest = rex::test::GetTestMemory().TranslatePhysical<Vertex*>(kVertexBase);
    std::copy(vertices.begin(), vertices.end(), guest);
    xenos::VertexFetch fetch{};
    fetch.type = xenos::FetchConstantType::kVertex;
    fetch.address = kVertexBase >> 2;
    fetch.endian = xenos::Endian::kNone;
    fetch.size = static_cast<u32>(vertices.size() * 4);
    const auto base = std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0);
    (*registers)[base + kVertexFetchConstant * 2] = fetch.dword_0;
    (*registers)[base + kVertexFetchConstant * 2 + 1] = fetch.dword_1;
    return Estimate(resolution_scaled);
  }

  std::optional<rex::gpu::DrawExtentEstimator::PixelRectangle> Estimate(
      bool resolution_scaled = false) {
    Set(vte);
    Set(clip);
    Set(vtx_cntl);
    Set(surface);
    Set(initiator);
    Set(mode);
    xenos::reg::PA_SC_WINDOW_SCISSOR_TL window_tl{};
    window_tl.window_offset_disable = 1;
    Set(window_tl);
    Set(scissor_br);
    return estimator_.EstimateCoveredRectangle(shader_, resolution_scaled, shared);
  }

  template <typename T>
  void Set(T value) {
    (*registers)[T::kRegisterIndex] = value.value;
  }

  XenosOwner settings;
  std::unique_ptr<xenos::RegisterFile> registers;
  xenos::reg::PA_CL_VTE_CNTL vte{};
  xenos::reg::PA_CL_CLIP_CNTL clip{};
  xenos::reg::PA_SU_VTX_CNTL vtx_cntl{};
  xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  xenos::reg::RB_SURFACE_INFO surface{};
  xenos::reg::VGT_DRAW_INITIATOR initiator{};
  xenos::reg::PA_SC_WINDOW_SCISSOR_BR scissor_br{};

 private:
  rex::test::FakeTitleContext title_;

 public:
  rex::test::TestSharedMemory shared;

 private:
  rex::gpu::Shader shader_;
  rex::gpu::DrawExtentEstimator estimator_;
};

/** The rectangle as left, top, right and bottom, all 0 without one. */
std::array<u32, 4> Bounds(
    const std::optional<rex::gpu::DrawExtentEstimator::PixelRectangle>& rectangle) {
  if (!rectangle) {
    return {};
  }
  return {rectangle->x, rectangle->y, rectangle->x + rectangle->width,
          rectangle->y + rectangle->height};
}

/** The 3 corners of a rectangle, with the right angle at the first. */
std::vector<Vertex> Corners(f32 left, f32 top, f32 right, f32 bottom) {
  return {{left, top}, {right, top}, {left, bottom}};
}

constexpr std::array<u32, 4> kNone{};

}  // namespace

REX_TEST_CASE("A rectangle list covers its pixels in any vertex order", "[gpu]") {
  RectangleDraw draw;
  std::vector<Vertex> vertices = Corners(8.0f, 16.0f, 72.0f, 48.0f);
  const std::array<u32, 4> expected{8, 16, 72, 48};
  for (u32 i = 0; i < 3; ++i) {
    CAPTURE(i);
    CHECK(Bounds(draw.Draw(vertices)) == expected);
    std::swap(vertices[0], vertices[1]);
    CHECK(Bounds(draw.Draw(vertices)) == expected);
    std::ranges::rotate(vertices, vertices.begin() + 1);
  }
}

REX_TEST_CASE("Without MSAA a covered pixel has its center inside by the top left rule", "[gpu]") {
  RectangleDraw draw;
  CHECK(Bounds(draw.Draw(Corners(0.5f, 0.5f, 64.5f, 32.5f))) == std::array<u32, 4>{0, 0, 64, 32});
  CHECK(Bounds(draw.Draw(Corners(0.75f, 0.75f, 64.75f, 32.75f))) ==
        std::array<u32, 4>{1, 1, 65, 33});
  // The Direct3D 9 pixel center moves the vertices by half a pixel.
  draw.vtx_cntl.pix_center = xenos::PixelCenter::kD3DZero;
  CHECK(Bounds(draw.Draw(Corners(-0.5f, -0.5f, 63.5f, 31.5f))) == std::array<u32, 4>{0, 0, 64, 32});
  // Without the setting the host does not move them.
  REQUIRE(draw.settings.half_pixel_offset.Set(false));
  CHECK(Bounds(draw.Draw(Corners(-0.5f, -0.5f, 63.5f, 31.5f))) == kNone);
}

REX_TEST_CASE("With MSAA or resolution scaling only whole pixels are covered", "[gpu]") {
  RectangleDraw draw;
  const auto vertices = Corners(0.25f, 0.25f, 63.75f, 31.75f);
  CHECK(Bounds(draw.Draw(vertices)) == std::array<u32, 4>{0, 0, 64, 32});
  CHECK(Bounds(draw.Draw(vertices, true)) == std::array<u32, 4>{1, 1, 63, 31});
  draw.surface.msaa_samples = xenos::MSAASamples::k2X;
  CHECK(Bounds(draw.Draw(vertices)) == std::array<u32, 4>{1, 1, 63, 31});
}

REX_TEST_CASE("The covered rectangle is limited by the window offset, scissor and viewport",
              "[gpu]") {
  RectangleDraw draw;
  draw.scissor_br.br_x = 40;
  draw.scissor_br.br_y = 24;
  CHECK(Bounds(draw.Draw(Corners(0.0f, 0.0f, 64.0f, 32.0f))) == std::array<u32, 4>{0, 0, 40, 24});

  xenos::reg::PA_SC_WINDOW_OFFSET window_offset{};
  window_offset.window_x_offset = 8;
  window_offset.window_y_offset = 4;
  draw.Set(window_offset);
  draw.mode.vtx_window_offset_enable = 1;
  CHECK(Bounds(draw.Draw(Corners(0.0f, 0.0f, 16.0f, 16.0f))) == std::array<u32, 4>{8, 4, 24, 20});
  draw.mode.vtx_window_offset_enable = 0;

  // A 32x16 viewport and a rectangle in clip space past its right edge.
  draw.scissor_br.br_x = 1280;
  draw.scissor_br.br_y = 720;
  draw.clip.clip_disable = 0;
  draw.vte.vport_x_scale_ena = 1;
  draw.vte.vport_x_offset_ena = 1;
  draw.vte.vport_y_scale_ena = 1;
  draw.vte.vport_y_offset_ena = 1;
  (*draw.registers)[xenos::Register::PA_CL_VPORT_XSCALE] = std::bit_cast<u32>(16.0f);
  (*draw.registers)[xenos::Register::PA_CL_VPORT_XOFFSET] = std::bit_cast<u32>(16.0f);
  (*draw.registers)[xenos::Register::PA_CL_VPORT_YSCALE] = std::bit_cast<u32>(-8.0f);
  (*draw.registers)[xenos::Register::PA_CL_VPORT_YOFFSET] = std::bit_cast<u32>(8.0f);
  CHECK(Bounds(draw.Draw(Corners(-1.0f, 1.0f, 2.0f, -1.0f))) == std::array<u32, 4>{0, 0, 32, 16});
}

REX_TEST_CASE("A rectangle that clipping could cut gives no covered rectangle", "[gpu]") {
  RectangleDraw draw;
  auto vertices = Corners(0.0f, 0.0f, 64.0f, 32.0f);
  const std::array<u32, 4> expected{0, 0, 64, 32};
  const auto with_z = [&vertices](f32 z) {
    for (Vertex& vertex : vertices) {
      vertex.z = z;
    }
    return vertices;
  };
  // With clipping disabled the depth must still be within 0 to 1.
  CHECK(Bounds(draw.Draw(with_z(1.0f))) == expected);
  CHECK(Bounds(draw.Draw(with_z(1.5f))) == kNone);

  // Clipping enabled, with the whole viewport as the rectangle.
  draw.clip.clip_disable = 0;
  draw.vte.vport_x_scale_ena = 1;
  draw.vte.vport_x_offset_ena = 1;
  draw.vte.vport_y_scale_ena = 1;
  draw.vte.vport_y_offset_ena = 1;
  (*draw.registers)[xenos::Register::PA_CL_VPORT_XSCALE] = std::bit_cast<u32>(32.0f);
  (*draw.registers)[xenos::Register::PA_CL_VPORT_XOFFSET] = std::bit_cast<u32>(32.0f);
  (*draw.registers)[xenos::Register::PA_CL_VPORT_YSCALE] = std::bit_cast<u32>(16.0f);
  (*draw.registers)[xenos::Register::PA_CL_VPORT_YOFFSET] = std::bit_cast<u32>(16.0f);
  vertices = Corners(-1.0f, -1.0f, 1.0f, 1.0f);
  draw.clip.dx_clip_space_def = 1;
  CHECK(Bounds(draw.Draw(with_z(0.5f))) == expected);
  CHECK(Bounds(draw.Draw(with_z(-0.5f))) == kNone);
  draw.clip.dx_clip_space_def = 0;
  CHECK(Bounds(draw.Draw(with_z(-0.5f))) == expected);
  CHECK(Bounds(draw.Draw(with_z(1.5f))) == kNone);
  draw.clip.ucp_ena_0 = 1;
  CHECK(Bounds(draw.Draw(with_z(0.5f))) == kNone);
}

REX_TEST_CASE("Only an axis aligned right angle with 3 usable positions is a rectangle", "[gpu]") {
  RectangleDraw draw;
  constexpr f32 kInfinity = std::numeric_limits<f32>::infinity();
  constexpr f32 kNaN = std::numeric_limits<f32>::quiet_NaN();
  const auto covered = [&draw](const std::vector<Vertex>& vertices) {
    return draw.Draw(vertices).has_value();
  };
  REQUIRE(covered(Corners(0.0f, 0.0f, 64.0f, 32.0f)));
  // Skewed, rotated, degenerate and far thinner than long.
  CHECK(!covered({{0.0f, 0.0f}, {64.0f, 0.0f}, {8.0f, 32.0f}}));
  CHECK(!covered({{32.0f, 0.0f}, {64.0f, 32.0f}, {0.0f, 32.0f}}));
  CHECK(!covered({{0.0f, 0.0f}, {64.0f, 0.0f}, {0.0f, 0.0f}}));
  CHECK(!covered(Corners(0.0f, 0.0f, 1024.0f, 1.0f)));
  CHECK(!covered({{0.0f, 0.0f}, {kInfinity, 0.0f}, {0.0f, 32.0f}}));
  CHECK(!covered({{0.0f, 0.0f}, {64.0f, kNaN}, {0.0f, 32.0f}}));
  // W must be positive and the same for all 3.
  CHECK(!covered({{0.0f, 0.0f, 0.0f, 2.0f}, {64.0f, 0.0f}, {0.0f, 32.0f}}));
  CHECK(!covered(
      {{0.0f, 0.0f, 0.0f, -1.0f}, {64.0f, 0.0f, 0.0f, -1.0f}, {0.0f, 32.0f, 0.0f, -1.0f}}));
  CHECK(!covered({{0.0f, 0.0f, 0.0f, 0.0f}, {64.0f, 0.0f, 0.0f, 0.0f}, {0.0f, 32.0f, 0.0f, 0.0f}}));
}

REX_TEST_CASE("Only one auto or DMA indexed rectangle gives a covered rectangle", "[gpu]") {
  RectangleDraw draw;
  const auto vertices = Corners(0.0f, 0.0f, 64.0f, 32.0f);
  REQUIRE(draw.Draw(vertices));

  draw.initiator.prim_type = xenos::PrimitiveType::kTriangleList;
  CHECK(!draw.Draw(vertices));
  draw.initiator.prim_type = xenos::PrimitiveType::kRectangleList;
  draw.initiator.num_indices = 6;
  CHECK(!draw.Draw(vertices));
  draw.initiator.num_indices = 3;
  draw.initiator.source_select = xenos::SourceSelect::kImmediate;
  CHECK(!draw.Draw(vertices));
  draw.initiator.source_select = xenos::SourceSelect::kAutoIndex;
  draw.initiator.major_mode = xenos::MajorMode::kExplicit;
  xenos::reg::VGT_OUTPUT_PATH_CNTL output_path{};
  output_path.path_select = xenos::VGTOutputPath::kTessellationEnable;
  draw.Set(output_path);
  CHECK(!draw.Draw(vertices));
}

REX_TEST_CASE("A killed vertex or a point size gives no covered rectangle", "[gpu]") {
  auto vertices = Corners(1.0f, 1.0f, 64.0f, 32.0f);
  // The kill export takes Z of the position.
  {
    RectangleDraw kill(RectangleUcode(0b0100));
    CHECK(kill.Draw(vertices));
    vertices[2].z = 1.0f;
    CHECK(!kill.Draw(vertices));
    vertices[2].z = 0.0f;
  }
  RectangleDraw point_size(RectangleUcode(0b0001));
  CHECK(!point_size.Draw(vertices));
}

REX_TEST_CASE("A vertex shader given a generated index gives no covered rectangle", "[gpu]") {
  RectangleDraw draw;
  const auto vertices = Corners(0.0f, 0.0f, 64.0f, 32.0f);
  REQUIRE(draw.Draw(vertices));
  xenos::reg::SQ_PROGRAM_CNTL program_cntl{};
  program_cntl.gen_index_vtx = 1;
  draw.Set(program_cntl);
  CHECK(!draw.Draw(vertices));
}

REX_TEST_CASE("Vertex data the CPU can't read gives no covered rectangle", "[gpu]") {
  RectangleDraw draw;
  const auto vertices = Corners(0.0f, 0.0f, 64.0f, 32.0f);
  REQUIRE(draw.Draw(vertices));
  REQUIRE(draw.shared.RequestRange(kVertexBase, 48));
  draw.shared.RangeWrittenByCommandProcessor(kVertexBase, 4);
  CHECK(!draw.Estimate());
  draw.shared.ApplyCommandProcessorWrites();
  CHECK(draw.Estimate());
  draw.shared.RangeWrittenByGPU(kVertexBase, 4);
  CHECK(!draw.Estimate());
}

REX_TEST_CASE("A fetch constant that ignores its size gives no covered rectangle", "[gpu]") {
  RectangleDraw draw;
  REQUIRE(draw.Draw(Corners(0.0f, 0.0f, 64.0f, 32.0f)));
  xenos::VertexFetch fetch = draw.registers->GetVertexFetch(kVertexFetchConstant);
  fetch.is_size_ignored = 1;
  const auto base = std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0);
  (*draw.registers)[base + kVertexFetchConstant * 2 + 1] = fetch.dword_1;
  CHECK(!draw.Estimate());
}

REX_TEST_CASE("A vertex shader with memory export or a texture fetch gives no covered rectangle",
              "[gpu]") {
  const auto vertices = Corners(0.0f, 0.0f, 64.0f, 32.0f);
  {
    RectangleDraw memexport(MemExportRectangleUcode());
    CHECK(!memexport.Draw(vertices));
  }
  RectangleDraw texture_fetch(TextureFetchRectangleUcode());
  CHECK(!texture_fetch.Draw(vertices));
}

REX_TEST_CASE("Indices of a covered rectangle come from the index buffer", "[gpu]") {
  RectangleDraw draw;
  std::vector<Vertex> vertices = Corners(0.0f, 0.0f, 64.0f, 32.0f);
  vertices.insert(vertices.begin(), Vertex{500.0f, 500.0f});
  auto* indices = rex::test::GetTestMemory().TranslatePhysical<u32*>(kIndexBase);
  indices[0] = 1;
  indices[1] = 2;
  indices[2] = 3;
  xenos::reg::VGT_DMA_SIZE dma_size{};
  dma_size.num_words = 3;
  dma_size.swap_mode = xenos::Endian::kNone;
  draw.Set(dma_size);
  (*draw.registers)[xenos::Register::VGT_DMA_BASE] = kIndexBase;
  draw.initiator.source_select = xenos::SourceSelect::kDMA;
  draw.initiator.index_size = xenos::IndexFormat::kInt32;
  CHECK(Bounds(draw.Draw(vertices)) == std::array<u32, 4>{0, 0, 64, 32});

  draw.mode.multi_prim_ib_ena = 1;
  xenos::reg::VGT_MULTI_PRIM_IB_RESET_INDX reset{};
  reset.reset_indx = 2;
  draw.Set(reset);
  CHECK(!draw.Estimate());
  draw.mode.multi_prim_ib_ena = 0;
  REQUIRE(draw.shared.RequestRange(kIndexBase, 12));
  draw.shared.RangeWrittenByCommandProcessor(kIndexBase, 4);
  CHECK(!draw.Estimate());
  draw.shared.ApplyCommandProcessorWrites();
  CHECK(draw.Estimate());
  draw.shared.RangeWrittenByGPU(kIndexBase, 4);
  CHECK(!draw.Estimate());
}

REX_TEST_CASE("CPU vertex shader extent estimate", "[gpu][benchmark]") {
  constexpr u32 kSide = 64;
  ExtentDraw draw(rex::test::BuildVertexUcode(24, 1));
  draw.SetVertexYs(GridYs(kSide));
  u32 estimate = 0;

  BENCHMARK("baseline: an empty call") {
    return 0;
  };

  const auto grid = GridIndices(kSide);
  REQUIRE(grid.size() == 23814);
  draw.SetIndices(grid);
  BENCHMARK("64x64 grid, 23814 indices of 4096 vertices") {
    estimate = draw.Estimate();
    return estimate;
  };

  draw.SetAutoIndices(kSide * kSide);
  BENCHMARK("4096 auto-indexed vertices") {
    return draw.Estimate();
  };

  draw.SetIndices({0, 1, kSide, 1, kSide + 1, kSide});
  BENCHMARK("a 6-index quad") {
    return draw.Estimate();
  };

  WARN("grid estimate: " << estimate);
}
