/**
 * @file        base/imgui_context.cpp
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>

#include <imgui.h>

namespace {

std::atomic<ImGuiContext*> g_default_context{nullptr};

struct ThreadContext {
  ImGuiContext* context = nullptr;
  bool started = false;
};

thread_local ThreadContext t_context;

}  // namespace

ImGuiContext*& RexImGuiCurrentContext() {
  ThreadContext& slot = t_context;
  if (!slot.started) [[unlikely]] {
    slot.context = g_default_context.load(std::memory_order_acquire);
    slot.started = true;
  }
  return slot.context;
}

namespace rex::ui {

void SetDefaultImGuiContext(ImGuiContext* context) {
  g_default_context.store(context, std::memory_order_release);
}

}  // namespace rex::ui
