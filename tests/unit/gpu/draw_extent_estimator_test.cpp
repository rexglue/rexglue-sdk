/**
 * @file        tests/unit/gpu/draw_extent_estimator_test.cpp
 * @brief       Vertex extent estimates from the CPU vertex shader, and their benchmarks.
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
#include <bit>
#include <cstddef>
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
#include "gpu/xenos/draw_extent_estimator.h"
#include "gpu/xenos/pipeline/shader/interpreter.h"
#include "gpu/xenos/pipeline/shader/shader.h"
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
    dma_size.num_words = static_cast<u32>(indices.size()) * 2;
    dma_size.swap_mode = xenos::Endian::kNone;
    Set(dma_size);
    (*registers_)[xenos::Register::VGT_DMA_BASE] = kIndexBase;
    SetInitiator(xenos::SourceSelect::kDMA,
                 num_indices ? num_indices : static_cast<u32>(indices.size()));
  }

  void SetAutoIndices(u32 count) { SetInitiator(xenos::SourceSelect::kAutoIndex, count); }

  u32 Estimate(bool window_offset_in_edram_base = false) {
    return estimator_.EstimateVertexMaxY(shader_, window_offset_in_edram_base);
  }

  /** Makes the vertices take a window Y offset. */
  void SetWindowYOffset(rex::i32 y_offset) {
    xenos::reg::PA_SU_SC_MODE_CNTL mode{};
    mode.vtx_window_offset_enable = 1;
    Set(mode);
    xenos::reg::PA_SC_WINDOW_OFFSET window_offset{};
    window_offset.window_y_offset = y_offset;
    Set(window_offset);
  }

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

REX_TEST_CASE("The vertex extent leaves out a window offset in the EDRAM bases",
              "[gpu][window_offset]") {
  ExtentDraw draw(PositionUcode());
  draw.SetVertexYs({100.0f, 400.0f});
  CHECK(draw.Draw({0, 1}) == 400);
  draw.SetWindowYOffset(-240);
  CHECK(draw.Estimate() == 160);
  CHECK(draw.Estimate(true) == 400);
}
