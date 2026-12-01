/**
 * @file        tests/unit/ui/imgui_context_test.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <thread>

#include <imgui.h>

REX_TEST_CASE("The current ImGui context belongs to the calling thread", "[ui][imgui]") {
  ImGuiContext* const previous = ImGui::GetCurrentContext();
  ImGuiContext* const context = ImGui::CreateContext();
  ImGui::SetCurrentContext(context);

  ImGuiContext* seen = context;
  std::thread([&seen] { seen = ImGui::GetCurrentContext(); }).join();

  CHECK(ImGui::GetCurrentContext() == context);
  CHECK(seen == nullptr);

  ImGui::DestroyContext(context);
  ImGui::SetCurrentContext(previous);
}

REX_TEST_CASE("A new thread starts with the default ImGui context", "[ui][imgui]") {
  ImGuiContext* const previous = ImGui::GetCurrentContext();
  ImGuiContext* const context = ImGui::CreateContext();
  rex::ui::SetDefaultImGuiContext(context);

  ImGuiContext* seen = nullptr;
  ImGuiContext* changed = nullptr;
  std::thread([&seen, &changed] {
    seen = ImGui::GetCurrentContext();
    ImGui::SetCurrentContext(nullptr);
    changed = ImGui::GetCurrentContext();
  }).join();

  rex::ui::SetDefaultImGuiContext(nullptr);

  CHECK(seen == context);
  CHECK(changed == nullptr);

  ImGui::DestroyContext(context);
  ImGui::SetCurrentContext(previous);
}
