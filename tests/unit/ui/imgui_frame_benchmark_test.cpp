/**
 * @file        tests/unit/ui/imgui_frame_benchmark_test.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <imgui.h>

namespace {

constexpr int kRows = 100;

}  // namespace

REX_TEST_CASE("An ImGui frame of 100 text lines and 100 buttons", "[ui][imgui][benchmark]") {
  ImGuiContext* const previous = ImGui::GetCurrentContext();
  ImGuiContext* const context = ImGui::CreateContext();
  ImGui::SetCurrentContext(context);
  ImGuiIO& io = ImGui::GetIO();
  io.IniFilename = nullptr;
  io.LogFilename = nullptr;
  io.DisplaySize = ImVec2(1280.0f, 720.0f);
  io.DeltaTime = 1.0f / 60.0f;
  io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

  int vertices = 0;
  BENCHMARK("baseline: an empty loop body") {
    return 0;
  };
  BENCHMARK("ImGui::GetCurrentContext") {
    return ImGui::GetCurrentContext();
  };
  BENCHMARK("a frame of 100 text lines and 100 buttons") {
    ImGui::NewFrame();
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(640.0f, 700.0f));
    ImGui::Begin("Rows");
    for (int row = 0; row < kRows; ++row) {
      ImGui::Text("Row %d", row);
      ImGui::PushID(row);
      ImGui::Button("Button");
      ImGui::PopID();
    }
    ImGui::End();
    ImGui::Render();
    vertices = ImGui::GetDrawData()->TotalVtxCount;
    return vertices;
  };
  CHECK(vertices > 0);

  ImGui::DestroyContext(context);
  ImGui::SetCurrentContext(previous);
}
