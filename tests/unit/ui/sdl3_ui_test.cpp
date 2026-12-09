/**
 * @file        tests/unit/ui/sdl3_ui_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <memory>
#include <string>
#include <vector>

#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_video.h>

#include <rex/driver.h>
#include <rex/driver_registration.h>
#include <rex/logging/logger.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_driver.h>
#include <rex/ui/window.h>

#include "base/driver_context.h"
#include "base/module_group.h"
#include "base/module_registration.h"
#include "ui/sdl3/video_scope.h"

namespace {

struct Fixture {
  Fixture() {
    REQUIRE(group.Load("rexui-sdl3").has_value());
    REQUIRE(group.Connect().has_value());
  }

  std::unique_ptr<rex::ui::IUIDriver> Create() {
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kUI)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> driver = registration->create();
        return std::unique_ptr<rex::ui::IUIDriver>(
            static_cast<rex::ui::IUIDriver*>(driver.release()));
      }
    }
    return nullptr;
  }

  rex::ModuleGroup group;
};

rex::ui::WindowConfig NormalWindow() {
  rex::ui::WindowConfig config;
  config.width = 640;
  config.height = 480;
  config.fullscreen = false;
  return config;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "the video driver setting is ui.sdl.video_driver with an alias",
                     "[ui][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  auto found = REX_SETTINGS().Find("ui.sdl.video_driver");
  REQUIRE(found.has_value());
  REQUIRE(
      REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "ui.video_driver", "dummy").has_value());
  CHECK((*found)->GetText() == "dummy");
  driver->Shutdown();
}

REX_TEST_CASE("a video scope pins the running video driver", "[ui][sdl3]") {
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy,offscreen");
  {
    rex::ui::sdl3::VideoScope video;
    REQUIRE(video.IsOk());
    const char* pinned = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    REQUIRE(pinned != nullptr);
    CHECK(std::string(pinned) == std::string(SDL_GetCurrentVideoDriver()));
  }
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
}

REX_TEST_CASE_METHOD(Fixture, "a window is resizable and scaled", "[ui][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "ui.sdl.video_driver", "offscreen")
              .has_value());
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  if (!driver->HasDisplay()) {
    driver->Shutdown();
    SKIP("no display is available");
  }
  REQUIRE(driver->OpenWindow(rex::ui::WindowConfig{}).has_value());
  int count = 0;
  SDL_Window** windows = SDL_GetWindows(&count);
  REQUIRE(windows != nullptr);
  REQUIRE(count > 0);
  const SDL_WindowFlags flags = SDL_GetWindowFlags(windows[0]);
  SDL_free(static_cast<void*>(windows));
  CHECK((flags & SDL_WINDOW_RESIZABLE) != 0);
  CHECK((flags & SDL_WINDOW_HIGH_PIXEL_DENSITY) != 0);
  CHECK((flags & SDL_WINDOW_VULKAN) == 0);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "a size set on a normal window resizes it", "[ui][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "ui.sdl.video_driver", "offscreen")
              .has_value());
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  if (!driver->HasDisplay()) {
    driver->Shutdown();
    SKIP("no display is available");
  }
  REQUIRE(driver->OpenWindow(NormalWindow()).has_value());
  driver->SetSize(800, 600);
  CHECK(driver->GetWindowSize().width_px == 800);
  CHECK(driver->GetWindowSize().height_px == 600);
  driver->Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "a size set in fullscreen applies when fullscreen ends",
                     "[ui][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "ui.sdl.video_driver", "offscreen")
              .has_value());
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  if (!driver->HasDisplay()) {
    driver->Shutdown();
    SKIP("no display is available");
  }
  REQUIRE(driver->OpenWindow(NormalWindow()).has_value());
  driver->SetFullscreen(true, false, 0, 0, 0);
  int count = 0;
  SDL_Window** windows = SDL_GetWindows(&count);
  REQUIRE(windows != nullptr);
  REQUIRE(count > 0);
  SDL_Window* window = windows[0];
  SDL_free(static_cast<void*>(windows));
  REQUIRE((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0);
  driver->SetSize(800, 600);
  driver->SetFullscreen(false, false, 0, 0, 0);
  CHECK((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) == 0);
  CHECK(driver->GetWindowSize().width_px == 800);
  CHECK(driver->GetWindowSize().height_px == 600);
  driver->Shutdown();
}

namespace {

std::vector<rex::ui::Monitor> OffscreenDisplays(Fixture& fixture) {
  auto driver = fixture.Create();
  REQUIRE(driver);
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "ui.sdl.video_driver", "offscreen")
              .has_value());
  rex::AppDriverContext context(REX_SETTINGS(), REX_LOGGER());
  REQUIRE(driver->Initialize(context).has_value());
  std::vector<rex::ui::Monitor> displays;
  if (driver->HasDisplay()) {
    displays = driver->GetDisplays();
  }
  driver->Shutdown();
  return displays;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "a display reports a usable area inside its bounds", "[ui][sdl3]") {
  SDL_SetHint(SDL_HINT_DISPLAY_USABLE_BOUNDS, "0,40,1024,688");
  const std::vector<rex::ui::Monitor> displays = OffscreenDisplays(*this);
  SDL_ResetHint(SDL_HINT_DISPLAY_USABLE_BOUNDS);
  if (displays.empty()) {
    SKIP("no display is available");
  }
  const rex::ui::Monitor& display = displays[0];
  CHECK(display.usable_x == 0);
  CHECK(display.usable_y == 40);
  CHECK(display.usable_width == 1024);
  CHECK(display.usable_height == 688);
  CHECK(display.usable_x >= display.x);
  CHECK(display.usable_y >= display.y);
  CHECK(rex::i64{display.usable_x} + display.usable_width <= rex::i64{display.x} + display.width);
  CHECK(rex::i64{display.usable_y} + display.usable_height <= rex::i64{display.y} + display.height);
}

REX_TEST_CASE_METHOD(Fixture, "a display with no usable area reports its bounds as the usable area",
                     "[ui][sdl3]") {
  SDL_ResetHint(SDL_HINT_DISPLAY_USABLE_BOUNDS);
  const std::vector<rex::ui::Monitor> displays = OffscreenDisplays(*this);
  if (displays.empty()) {
    SKIP("no display is available");
  }
  for (const rex::ui::Monitor& display : displays) {
    CHECK(display.usable_x == display.x);
    CHECK(display.usable_y == display.y);
    CHECK(display.usable_width == display.width);
    CHECK(display.usable_height == display.height);
  }
}