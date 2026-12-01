/**
 * @file        ui/imgui_config.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/types.h>
#include <rex/platform.h>

/**
 * Marks the ImGui API, which rexbase exports and every other binary imports.
 *
 * @code
 * IMGUI_API bool Begin(const char* name, bool* p_open, ImGuiWindowFlags flags);
 * @endcode
 */
#define IMGUI_API REX_API

struct ImGuiContext;

/**
 * Holds ImGui's current context, one per thread, so a title can run its own context on its own
 * threads while the UI thread runs the SDK's. A thread starts with the default context.
 *
 * @return The calling thread's current context.
 */
REX_API ImGuiContext*& RexImGuiCurrentContext();

// NOLINTNEXTLINE(readability-identifier-naming): ImGui reads its current context by this name
#define GImGui RexImGuiCurrentContext()

namespace rex::ui {

/**
 * Sets the context each thread starts with, which a thread reads on its first ImGui call.
 *
 * @param context The context, or null for none.
 */
REX_API void SetDefaultImGuiContext(ImGuiContext* context);

}  // namespace rex::ui
