/**
 * @file        tests/unit/ui/achievement_icon_cache_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

#include <imgui.h>
#include <imgui_internal.h>

#include <rex/result.h>
#include <rex/title.h>
#include <rex/types.h>
#include <rex/utility.h>

#include "ui/overlay/achievement_icon_cache.h"

namespace {

constexpr rex::u8 kPixelPNG[] = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
    0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00,
    0x00, 0x1F, 0x15, 0xC4, 0x89, 0x00, 0x00, 0x00, 0x0B, 0x49, 0x44, 0x41, 0x54, 0x78,
    0xDA, 0x63, 0xF8, 0x0F, 0x04, 0x00, 0x09, 0xFB, 0x03, 0xFD, 0x68, 0xFA, 0x1C, 0xCC,
    0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};

class IconRegistry final : public rex::IAchievementRegistry {
 public:
  std::vector<rex::Achievement> GetAchievements() override { return {}; }
  rex::Result<std::vector<std::byte>> GetAchievementIcon(rex::u32) override {
    const auto bytes = std::as_bytes(std::span(kPixelPNG));
    return std::vector<std::byte>(bytes.begin(), bytes.end());
  }
  rex::ScopeGuard OnAchievementUnlocked(
      rex::MoveOnlyFunction<void(const rex::Achievement&)>) override {
    return {};
  }
};

}  // namespace

REX_TEST_CASE("An icon cache released outside a frame removes its textures from the context",
              "[ui][imgui]") {
  ImGuiContext* previous = ImGui::GetCurrentContext();
  ImGuiContext* context = ImGui::CreateContext();
  ImGui::SetCurrentContext(context);
  IconRegistry registry;
  std::optional<rex::ui::AchievementIconCache> icons(&registry);
  rex::Achievement achievement;
  achievement.image_id = 1;
  CHECK(icons->GetIcon(achievement) != nullptr);
  CHECK(context->UserTextures.Size == 1);

  ImGui::SetCurrentContext(nullptr);
  icons.reset();
  CHECK(ImGui::GetCurrentContext() == nullptr);
  CHECK(context->UserTextures.Size == 0);

  ImGui::DestroyContext(context);
  ImGui::SetCurrentContext(previous);
}
