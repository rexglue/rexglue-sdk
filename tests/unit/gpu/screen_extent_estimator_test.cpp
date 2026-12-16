/**
 * @file        tests/unit/gpu/screen_extent_estimator_test.cpp
 * @brief       Bounds of draws for screen extent reports.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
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
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <rex/string/text.h>
#include <rex/xenos/register.h>
#include <rex/xenos/ucode.h>

#include "fake_title_context.h"
#include "gpu/xenos/pipeline/shader/shader.h"
#include "gpu/xenos/screen_extent.h"
#include "gpu/xenos/screen_extent_estimator.h"
#include "test_memory.h"
#include "ucode_corpus.h"

namespace xenos = rex::xenos;

using rex::f32;
using rex::u32;
using rex::gpu::GetScreenExtentBoxReport;
using rex::gpu::ScreenExtentBox;
using rex::gpu::ScreenExtentReport;
using rex::gpu::ScreenExtentTracker;

namespace {

constexpr u32 kVertexBase = 0x20000;
constexpr u32 kIndexBase = 0x40000;
constexpr u32 kVertexFetchConstant = 95;

/** vfetch r1 at the index in r0.x, exported as the position. */
std::vector<u32> PositionUcode() {
  namespace detail = rex::test::ucode_corpus_detail;
  return detail::AssembleExecs(
      {detail::VertexFetchPosition(1, 0),
       detail::Export(std::to_underlying(xenos::ucode::ExportRegister::kVSPosition), 1)});
}

/**
 * A draw of clip space vertices with a 640 x 480 viewport at the top left, Z from 0 to 1, and a
 * scissor of the whole screen.
 */
class ExtentDraw {
 public:
  ExtentDraw()
      : registers_(std::make_unique<xenos::RegisterFile>()),
        title_(rex::test::GetTestMemory()),
        ucode_(PositionUcode()),
        shader_(xenos::ShaderType::kVertex, 1, ucode_.data(), ucode_.size(), std::endian::native),
        estimator_(*registers_, title_) {
    rex::string::StringBuffer disasm;
    shader_.AnalyzeUcode(disasm, {});
    xenos::reg::PA_CL_VTE_CNTL vte{};
    vte.value = 0b111111;
    vte.vtx_w0_fmt = 1;
    Set(vte);
    SetFloat(xenos::Register::PA_CL_VPORT_XSCALE, 320.0f);
    SetFloat(xenos::Register::PA_CL_VPORT_XOFFSET, 320.0f);
    SetFloat(xenos::Register::PA_CL_VPORT_YSCALE, -240.0f);
    SetFloat(xenos::Register::PA_CL_VPORT_YOFFSET, 240.0f);
    SetFloat(xenos::Register::PA_CL_VPORT_ZSCALE, 1.0f);
    SetFloat(xenos::Register::PA_CL_VPORT_ZOFFSET, 0.0f);
    SetFloat(xenos::Register::PA_CL_GB_HORZ_CLIP_ADJ, 1.0f);
    SetFloat(xenos::Register::PA_CL_GB_VERT_CLIP_ADJ, 1.0f);
    xenos::reg::PA_SU_VTX_CNTL vertex_control{};
    vertex_control.pix_center = xenos::PixelCenter::kOGLHalf;
    Set(vertex_control);
    xenos::reg::VGT_MAX_VTX_INDX max_index{};
    max_index.max_indx = 0xFFFFFF;
    Set(max_index);
    xenos::reg::PA_SC_SCREEN_SCISSOR_BR screen_scissor{};
    screen_scissor.value = 0x20002000;
    Set(screen_scissor);
    SetScissor(0, 0, 8192, 8192);
    SetMethod(xenos::ScreenExtentMethod::kPrimitives);
  }

  void SetVertices(const std::vector<std::array<f32, 4>>& vertices) {
    auto* guest = rex::test::GetTestMemory().TranslatePhysical<f32*>(kVertexBase);
    for (const std::array<f32, 4>& vertex : vertices) {
      guest = std::ranges::copy(vertex, guest).out;
    }
    xenos::VertexFetch fetch{};
    fetch.type = xenos::FetchConstantType::kVertex;
    fetch.address = kVertexBase >> 2;
    fetch.endian = xenos::Endian::kNone;
    fetch.size = static_cast<u32>(vertices.size() * 4);
    const auto base = std::to_underlying(xenos::Register::SHADER_CONSTANT_FETCH_00_0);
    (*registers_)[base + kVertexFetchConstant * 2] = fetch.dword_0;
    (*registers_)[base + kVertexFetchConstant * 2 + 1] = fetch.dword_1;
  }

  void SetScissor(u32 left, u32 top, u32 right, u32 bottom) {
    xenos::reg::PA_SC_WINDOW_SCISSOR_TL tl{};
    tl.tl_x = left;
    tl.tl_y = top;
    Set(tl);
    xenos::reg::PA_SC_WINDOW_SCISSOR_BR br{};
    br.br_x = right;
    br.br_y = bottom;
    Set(br);
  }

  void SetMethod(xenos::ScreenExtentMethod method) {
    // With the rest of the value a title reads from the register.
    xenos::reg::RB_BC_CONTROL control{};
    control.value = 0xE;
    control.screen_ext_method = method;
    Set(control);
  }

  void SetFloat(xenos::Register reg, f32 value) { (*registers_)[reg] = std::bit_cast<u32>(value); }
  template <typename T>
  void Set(T value) {
    (*registers_)[T::kRegisterIndex] = value.value;
  }

  void SetDraw(xenos::PrimitiveType type, u32 count,
               xenos::SourceSelect source = xenos::SourceSelect::kAutoIndex) {
    xenos::reg::VGT_DRAW_INITIATOR initiator{};
    initiator.prim_type = type;
    initiator.source_select = source;
    initiator.index_size = xenos::IndexFormat::kInt32;
    initiator.num_indices = count;
    Set(initiator);
  }

  /** Sets up a 32-bit indexed draw. */
  void SetIndexedDraw(xenos::PrimitiveType type, const std::vector<u32>& indices) {
    std::ranges::copy(indices, rex::test::GetTestMemory().TranslatePhysical<u32*>(kIndexBase));
    xenos::reg::VGT_DMA_SIZE dma_size{};
    dma_size.num_words = static_cast<u32>(indices.size()) * 2;
    dma_size.swap_mode = xenos::Endian::kNone;
    Set(dma_size);
    (*registers_)[xenos::Register::VGT_DMA_BASE] = kIndexBase;
    SetDraw(type, static_cast<u32>(indices.size()), xenos::SourceSelect::kDMA);
  }

  ScreenExtentBox Estimate(bool shader_known = true) {
    return estimator_.Estimate(shader_known ? &shader_ : nullptr, false, instructions_left);
  }
  ScreenExtentReport Report() { return GetScreenExtentBoxReport(Estimate()); }

  void SetVerticesLeft(u32 vertices) { instructions_left = vertices * GetVertexCost(); }
  u32 GetVerticesLeft() const { return instructions_left / GetVertexCost(); }
  u32 GetVertexCost() const { return rex::gpu::ScreenExtentEstimator::GetVertexCost(shader_); }

  u32 instructions_left = ScreenExtentTracker::kMaxInstructions;

 private:
  std::unique_ptr<xenos::RegisterFile> registers_;
  rex::test::FakeTitleContext title_;
  std::vector<u32> ucode_;
  rex::gpu::Shader shader_;
  rex::gpu::ScreenExtentEstimator estimator_;
};

/** The clip space position of a window pixel under the viewport of ExtentDraw. */
std::array<f32, 4> AtPixel(f32 x, f32 y, f32 z = 0.5f, f32 w = 1.0f) {
  return {(x / 320.0f - 1.0f) * w, (1.0f - y / 240.0f) * w, z * w, w};
}

constexpr auto kTriangles = xenos::PrimitiveType::kTriangleList;
constexpr auto kRectangles = xenos::PrimitiveType::kRectangleList;

}  // namespace

REX_TEST_CASE("Screen extent boxes report whole tiles and the top bits of Z", "[gpu][extent]") {
  ScreenExtentBox box;
  CHECK(box.IsEmpty());
  CHECK(GetScreenExtentBoxReport(box) == rex::gpu::kScreenExtentEmptyReport);
  // 100 pixels end in tile 12, so 104.
  box.Include(ScreenExtentBox{{0.0f, 0.0f, 0.25f}, {100.0f, 100.0f, 0.5f}});
  CHECK(GetScreenExtentBoxReport(box) == ScreenExtentReport{0, 13, 0, 13, 512, 1024});
  box.Include(ScreenExtentBox{{200.0f, 8.0f, 0.5f}, {208.0f, 16.0f, 1.0f}});
  CHECK(GetScreenExtentBoxReport(box) == ScreenExtentReport{0, 26, 0, 13, 512, 2047});
  // An empty box adds nothing, wherever it is.
  box.Include(ScreenExtentBox{{900.0f, 900.0f, 0.0f}, {900.0f, 950.0f, 1.0f}});
  CHECK(GetScreenExtentBoxReport(box) == ScreenExtentReport{0, 26, 0, 13, 512, 2047});
  // Outside of the screen.
  CHECK(GetScreenExtentBoxReport({{-50.0f, -9.0f, 0.0f}, {9000.0f, 9.0f, 0.0f}}) ==
        ScreenExtentReport{0, 1024, 0, 2, 0, 0});
  CHECK(GetScreenExtentBoxReport({{-50.0f, 0.0f, 0.0f}, {-1.0f, 9.0f, 1.0f}}) ==
        rex::gpu::kScreenExtentEmptyReport);
}

REX_TEST_CASE("Screen extent tracker reports the bounds of the draws", "[gpu][extent]") {
  const ScreenExtentBox box{{16.0f, 24.0f, 0.0f}, {32.0f, 64.0f, 0.5f}};
  ScreenExtentTracker tracker;
  // Unknown before the first INIT.
  CHECK_FALSE(tracker.IsMeasuring());
  CHECK(tracker.Report(false, true) == rex::gpu::kScreenExtentDrawnReport);
  tracker.OnInit();
  CHECK(tracker.IsMeasuring());
  CHECK(tracker.Report(false, true) == rex::gpu::kScreenExtentEmptyReport);
  tracker.OnDraw(box);
  CHECK(tracker.Report(false, true) == ScreenExtentReport{2, 4, 3, 8, 0, 1024});
  // The other modes do not take the box.
  CHECK(tracker.Report(true) == rex::gpu::kScreenExtentDrawnReport);
  CHECK(tracker.Report(false) == rex::gpu::kScreenExtentLegacyReport);
  // A draw that covers nothing.
  tracker.OnDraw(ScreenExtentBox{});
  CHECK(tracker.Report(false, true) == ScreenExtentReport{2, 4, 3, 8, 0, 1024});
  // A draw without bounds, after which no bounds help.
  tracker.OnDraw();
  CHECK_FALSE(tracker.IsMeasuring());
  CHECK(tracker.Report(false, true) == rex::gpu::kScreenExtentDrawnReport);
  tracker.OnInit();
  tracker.GetInstructionsLeft() -= 5;
  tracker.OnReport();
  CHECK_FALSE(tracker.IsMeasuring());
  tracker.OnInit();
  CHECK(tracker.IsMeasuring());
  // The instructions are for all reports of a frame.
  CHECK(tracker.GetInstructionsLeft() == ScreenExtentTracker::kMaxInstructions - 5);
  tracker.OnSwap();
  CHECK(tracker.GetInstructionsLeft() == ScreenExtentTracker::kMaxInstructions);
}

REX_TEST_CASE("Draw bounds come from the vertices", "[gpu][extent]") {
  ExtentDraw draw;
  draw.SetVertices({AtPixel(16, 24, 0.25f), AtPixel(100, 30, 0.5f, 4.0f),
                    AtPixel(40, 200, 0.75f, 0.5f), AtPixel(600, 400)});
  draw.SetDraw(kTriangles, 3);
  CHECK(draw.Report() == ScreenExtentReport{2, 13, 3, 25, 512, 1536});
  CHECK(draw.GetVertexCost() >= 3);
  CHECK(draw.instructions_left == ScreenExtentTracker::kMaxInstructions - 3 * draw.GetVertexCost());
  // Only the vertices the indices name.
  draw.SetIndexedDraw(kTriangles, {1, 2, 3});
  CHECK(draw.Report() == ScreenExtentReport{5, 75, 3, 50, 1024, 1536});
  // Shared vertices are processed once.
  draw.SetVerticesLeft(3);
  draw.SetIndexedDraw(kTriangles, {1, 2, 3, 3, 2, 1, 2, 3, 1});
  CHECK(draw.Report() == ScreenExtentReport{5, 75, 3, 50, 1024, 1536});
  CHECK(draw.GetVerticesLeft() == 0);
  draw.instructions_left = ScreenExtentTracker::kMaxInstructions;
  draw.SetIndexedDraw(kTriangles, {1, 2, 3});
  // The vertex past the index buffer is vertex 0.
  draw.SetDraw(kTriangles, 4, xenos::SourceSelect::kDMA);
  CHECK(draw.Report()[0] == 2);
  // Nothing to draw.
  draw.SetDraw(kTriangles, 0);
  CHECK(draw.Estimate().IsEmpty());
}

REX_TEST_CASE("Draw bounds skip the primitive reset index", "[gpu][extent]") {
  ExtentDraw draw;
  draw.SetVertices({AtPixel(0, 0), AtPixel(160, 160), AtPixel(320, 160), AtPixel(160, 240)});
  xenos::reg::VGT_MULTI_PRIM_IB_RESET_INDX reset{};
  reset.reset_indx = 0;
  draw.Set(reset);
  draw.SetIndexedDraw(xenos::PrimitiveType::kTriangleStrip, {1, 2, 3, 0});
  CHECK(draw.Report()[0] == 0);
  xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.multi_prim_ib_ena = 1;
  draw.Set(mode);
  CHECK(draw.Report() == ScreenExtentReport{20, 40, 20, 30, 1024, 1024});
}

REX_TEST_CASE("Draw bounds include the fourth corner of rectangles", "[gpu][extent]") {
  ExtentDraw draw;
  // The corner is across the longest edge, which is between vertices 1 and 2, then 0 and 1.
  draw.SetVertices({AtPixel(80, 80), AtPixel(160, 80), AtPixel(80, 240),
                    // Not along the axes, with the missing corner at 480, 320.
                    AtPixel(320, 320), AtPixel(480, 480 - 80), AtPixel(320, 240)});
  draw.SetDraw(kRectangles, 3);
  CHECK(draw.Report() == ScreenExtentReport{10, 20, 10, 30, 1024, 1024});
  draw.SetIndexedDraw(kRectangles, {3, 4, 5});
  CHECK(draw.Report() == ScreenExtentReport{40, 60, 30, 50, 1024, 1024});
}

REX_TEST_CASE("Draw bounds include the width of points and lines", "[gpu][extent]") {
  ExtentDraw draw;
  draw.SetVertices({AtPixel(80, 80), AtPixel(80, 160)});
  xenos::reg::PA_SU_POINT_SIZE point_size{};
  // Radii of 16 and 8 pixels.
  point_size.width = 16 * 16;
  point_size.height = 8 * 16;
  draw.Set(point_size);
  draw.SetDraw(xenos::PrimitiveType::kPointList, 2);
  CHECK(draw.Report() == ScreenExtentReport{8, 12, 9, 21, 1024, 1024});
  draw.SetDraw(xenos::PrimitiveType::kLineList, 2);
  CHECK(draw.Report() == ScreenExtentReport{9, 11, 9, 21, 1024, 1024});
  // A triangle of no width covers nothing.
  draw.SetDraw(kTriangles, 2);
  CHECK(draw.Estimate().IsEmpty());
}

REX_TEST_CASE("Draw bounds end at the surface clip unless extents are before it", "[gpu][extent]") {
  ExtentDraw draw;
  draw.SetVertices({AtPixel(0, 0), AtPixel(640, 0), AtPixel(0, 480)});
  draw.SetScissor(64, 32, 128, 96);
  draw.SetDraw(kTriangles, 3);
  CHECK(draw.Report() == ScreenExtentReport{0, 80, 0, 60, 1024, 1024});
  for (auto method :
       {xenos::ScreenExtentMethod::kTiles, xenos::ScreenExtentMethod::kUnculledTiles}) {
    draw.SetMethod(method);
    CHECK(draw.Report() == ScreenExtentReport{8, 16, 4, 12, 1024, 1024});
  }
  // A register that was never written leaves the larger extents.
  draw.Set(xenos::reg::RB_BC_CONTROL{});
  CHECK(draw.Report() == ScreenExtentReport{0, 80, 0, 60, 1024, 1024});
  // Off the scissor.
  draw.SetMethod(xenos::ScreenExtentMethod::kTiles);
  draw.SetScissor(700, 0, 800, 480);
  CHECK(draw.Estimate().IsEmpty());
}

REX_TEST_CASE("Draw bounds move with the pixel center and the window offset", "[gpu][extent]") {
  ExtentDraw draw;
  draw.SetVertices({AtPixel(63.5f, 63.5f), AtPixel(127.5f, 63.5f), AtPixel(63.5f, 127.5f)});
  draw.SetDraw(kTriangles, 3);
  CHECK(draw.Report() == ScreenExtentReport{7, 16, 7, 16, 1024, 1024});
  xenos::reg::PA_SU_VTX_CNTL vertex_control{};
  vertex_control.pix_center = xenos::PixelCenter::kD3DZero;
  draw.Set(vertex_control);
  CHECK(draw.Report() == ScreenExtentReport{8, 16, 8, 16, 1024, 1024});
  xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.vtx_window_offset_enable = 1;
  draw.Set(mode);
  xenos::reg::PA_SC_WINDOW_OFFSET window_offset{};
  window_offset.window_x_offset = -32;
  window_offset.window_y_offset = 64;
  draw.Set(window_offset);
  CHECK(draw.Report() == ScreenExtentReport{4, 12, 16, 24, 1024, 1024});
}

REX_TEST_CASE("Draws with unknown positions are bounded by the clip volume", "[gpu][extent]") {
  ExtentDraw draw;
  draw.SetVertices({AtPixel(16, 16), AtPixel(32, 16), AtPixel(16, 32)});
  draw.SetDraw(kTriangles, 3);
  const ScreenExtentReport viewport = {0, 80, 0, 60, 0, 2047};
  CHECK(GetScreenExtentBoxReport(draw.Estimate(false)) == viewport);
  // Immediate indices are not read.
  draw.SetDraw(kTriangles, 3, xenos::SourceSelect::kImmediate);
  CHECK(draw.Report() == viewport);
  // More vertices than are left.
  draw.SetDraw(kTriangles, 3);
  draw.SetVerticesLeft(2);
  CHECK(draw.Report() == viewport);
  CHECK(draw.GetVerticesLeft() == 2);
  draw.SetIndexedDraw(kTriangles, {0, 1, 2});
  CHECK(draw.Report() == viewport);
  CHECK(draw.GetVerticesLeft() == 0);
  draw.instructions_left = ScreenExtentTracker::kMaxInstructions;
  draw.SetDraw(kTriangles, 3);
  // Vertices behind the camera or without a position.
  for (const f32 w : {-1.0f, 0.0f, std::numeric_limits<f32>::quiet_NaN()}) {
    draw.SetVertices({AtPixel(16, 16), AtPixel(32, 16), {0.0f, 0.0f, 0.0f, w}});
    CHECK(draw.Report() == viewport);
  }
  // The guard band reaches past the viewport.
  draw.SetFloat(xenos::Register::PA_CL_GB_HORZ_CLIP_ADJ, 2.0f);
  CHECK(draw.Report() == ScreenExtentReport{0, 120, 0, 60, 0, 2047});
  // Without clipping any position is possible.
  xenos::reg::PA_CL_CLIP_CNTL clip{};
  clip.clip_disable = 1;
  draw.Set(clip);
  CHECK(draw.Report() == rex::gpu::kScreenExtentDrawnReport);
}

REX_TEST_CASE("Draw bounds give the whole Z range when the vertices do not tell it",
              "[gpu][extent]") {
  ExtentDraw draw;
  draw.SetVertices({AtPixel(16, 16), AtPixel(32, 16), AtPixel(16, 32)});
  draw.SetDraw(kTriangles, 3);
  CHECK(draw.Report() == ScreenExtentReport{2, 4, 2, 4, 1024, 1024});
  xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.poly_offset_front_enable = 1;
  draw.Set(mode);
  CHECK(draw.Report() == ScreenExtentReport{2, 4, 2, 4, 0, 2047});
  draw.Set(xenos::reg::PA_SU_SC_MODE_CNTL{});
  xenos::reg::RB_DEPTH_INFO depth{};
  depth.depth_format = xenos::DepthRenderTargetFormat::kD24FS8;
  draw.Set(depth);
  CHECK(draw.Report() == ScreenExtentReport{2, 4, 2, 4, 0, 2047});
}
