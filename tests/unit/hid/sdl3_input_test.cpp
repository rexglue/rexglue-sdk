/**
 * @file        tests/unit/hid/sdl3_input_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <format>
#include <string>
#include <vector>

#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_guid.h>
#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_stdinc.h>

#include <rex/driver.h>
#include <rex/driver_context.h>
#include <rex/driver_registration.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/string/text.h>
#include <rex/utility.h>

#include "base/app_harness.h"
#include "base/driver_context.h"
#include "base/module_group.h"
#include "base/module_registration.h"
#include "base/platform/program_name.h"

namespace {

class TrackingContext final : public rex::IDriverContext {
 public:
  rex::ISettingsRegistry& GetSettingsRegistry() override { return REX_SETTINGS(); }
  rex::ILogger& GetLogger() override { return REX_LOGGER(); }
  rex::Result<void> RunOnUIThread(rex::MoveOnlyFunction<void()> fn) override {
    fn();
    return rex::Ok();
  }
  void PostToUIThread(rex::MoveOnlyFunction<void()> fn) override {
    posted.push_back(std::move(fn));
  }

  void RunPosted() {
    std::vector<rex::MoveOnlyFunction<void()>> run;
    run.swap(posted);
    for (auto& fn : run) {
      fn();
    }
  }

  std::vector<rex::MoveOnlyFunction<void()>> posted;
};

struct Fixture {
  Fixture() {
    REQUIRE(group.Load("rexhid-sdl3").has_value());
    REQUIRE(group.Connect().has_value());
  }

  std::unique_ptr<rex::hid::IInputDriver> Create() {
    for (const rex::DriverRegistration* registration :
         rex::test::GetRegistrations(group, rex::DriverType::kInput)) {
      if (registration->name == "sdl3") {
        std::unique_ptr<rex::IDriver> driver = registration->create();
        return std::unique_ptr<rex::hid::IInputDriver>(
            static_cast<rex::hid::IInputDriver*>(driver.release()));
      }
    }
    return nullptr;
  }

  rex::ModuleGroup group;
};

/**
 * Returns the id of a pad that is not in the connected list, or kInvalidPadDeviceID when none
 * comes. A pad of the host may be connected next to the virtual pad of a test.
 */
rex::hid::PadDeviceID FindAddedPad(rex::hid::IInputDriver& driver, TrackingContext& context,
                                   const std::vector<rex::hid::PadDevice>& connected) {
  std::vector<rex::hid::PadDevice> devices;
  for (int attempt = 0; attempt < 10; ++attempt) {
    context.RunPosted();
    driver.EnumerateDevices(devices);
    for (const rex::hid::PadDevice& device : devices) {
      if (std::ranges::none_of(connected, [&device](const rex::hid::PadDevice& known) {
            return known.id == device.id;
          })) {
        return device.id;
      }
    }
  }
  return rex::hid::kInvalidPadDeviceID;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "sdl3 devices are live after Initialize", "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  const u64 before = driver->GetDeviceRevision();
  REQUIRE(driver->Initialize(context).has_value());
  CHECK(driver->GetDeviceRevision() > before);

  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture,
                     "mappings file setting is hid.sdl.mappings_file with alias from "
                     "hid.mappings_file",
                     "[hid][sdl3]") {
  // The harness app logs the notice of the alias in its Init.
  rex::test::HarnessApp app;
  app.configure = [this](rex::SettingsRegistry& settings) -> rex::Result<void> {
    auto driver = Create();
    REQUIRE(driver);
    rex::AppDriverContext context(settings, REX_LOGGER());
    REQUIRE(driver->Initialize(context).has_value());

    auto found = settings.Find("hid.sdl.mappings_file");
    REQUIRE(found.has_value());
    REQUIRE(
        settings.SetText(rex::SettingLayer::kTitle, "hid.mappings_file", "pads.txt").has_value());
    CHECK((*found)->GetText() == "pads.txt");
    REQUIRE(settings.Reset("hid.sdl.mappings_file").has_value());

    driver->Shutdown();
    return rex::Ok();
  };
  REQUIRE(app.Start());
  app.Finish();
}

REX_TEST_CASE_METHOD(Fixture, "the default mappings file is in the program root without an app",
                     "[hid][sdl3]") {
  REQUIRE_FALSE(REX_SETTINGS().Find("app.root").has_value());
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  auto found = REX_SETTINGS().Find("hid.sdl.mappings_file");
  REQUIRE(found.has_value());
  CHECK(rex::detail::ResolveSettingPath(rex::string::to_path((*found)->GetText())) ==
        rex::platform::detail::GetProgramRoot() / "gamecontrollerdb.txt");

  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture, "a relative mappings file is in the program root without an app",
                     "[hid][sdl3]") {
  REQUIRE_FALSE(REX_SETTINGS().Find("app.root").has_value());
  REQUIRE(REX_SETTINGS()
              .SetText(rex::SettingLayer::kTitle, "hid.sdl.mappings_file", "rex_missing_pads.txt")
              .has_value());
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  REQUIRE(driver->Initialize(context).has_value());
  sink_guard.Reset();
  REQUIRE(REX_SETTINGS().Reset("hid.sdl.mappings_file").has_value());
  driver->Shutdown();
  context.RunPosted();

  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  const std::string expected = std::format(
      "file '{}' does not exist",
      rex::string::PathToUTF8(rex::platform::detail::GetProgramRoot() / "rex_missing_pads.txt"));
  CHECK(std::ranges::any_of(entries, [&expected](const rex::log::CapturedMessage& entry) {
    return entry.text.find(expected) != std::string::npos;
  }));
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a pad read returns the state of the poll it makes",
                     "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  std::vector<rex::hid::PadDevice> connected;
  driver->EnumerateDevices(connected);

  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask = 0x7FFF;
  desc.axis_mask = 0x3F;
  desc.name = "virtual pad";
  const SDL_JoystickID instance = SDL_AttachVirtualJoystick(&desc);
  REQUIRE(instance != 0);
  SDL_Joystick* joystick = SDL_OpenJoystick(instance);
  REQUIRE(joystick != nullptr);

  const rex::hid::PadDeviceID id = FindAddedPad(*driver, context, connected);
  REQUIRE(id != rex::hid::kInvalidPadDeviceID);

  auto before = driver->GetDeviceState(id);
  REQUIRE(before.has_value());
  CHECK((before->buttons & rex::hid::kPadA) == 0);

  REQUIRE(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true));
  auto after = driver->GetDeviceState(id);
  REQUIRE(after.has_value());
  CHECK((after->buttons & rex::hid::kPadA) != 0);

  SDL_CloseJoystick(joystick);
  SDL_DetachVirtualJoystick(instance);
  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 a press and release between two reads is a press",
                     "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  std::vector<rex::hid::PadDevice> connected;
  driver->EnumerateDevices(connected);

  SDL_VirtualJoystickDesc desc;
  SDL_INIT_INTERFACE(&desc);
  desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
  desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
  desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
  desc.button_mask = 0x7FFF;
  desc.axis_mask = 0x3F;
  desc.name = "virtual pad";
  const SDL_JoystickID instance = SDL_AttachVirtualJoystick(&desc);
  REQUIRE(instance != 0);
  SDL_Joystick* joystick = SDL_OpenJoystick(instance);
  REQUIRE(joystick != nullptr);

  const rex::hid::PadDeviceID id = FindAddedPad(*driver, context, connected);
  REQUIRE(id != rex::hid::kInvalidPadDeviceID);
  REQUIRE(driver->GetDeviceState(id).has_value());
  CHECK(driver->TakeDevicePresses(id) == 0);

  REQUIRE(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true));
  SDL_UpdateJoysticks();
  REQUIRE(SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, false));
  auto after = driver->GetDeviceState(id);
  REQUIRE(after.has_value());
  CHECK((after->buttons & rex::hid::kPadA) == 0);
  CHECK(driver->TakeDevicePresses(id) == rex::hid::kPadA);
  CHECK(driver->TakeDevicePresses(id) == 0);

  SDL_CloseJoystick(joystick);
  SDL_DetachVirtualJoystick(instance);
  driver->Shutdown();
  context.RunPosted();
}

REX_TEST_CASE_METHOD(Fixture, "sdl3 reads the idle state of a connected pad", "[hid][sdl3]") {
  auto driver = Create();
  REQUIRE(driver);
  TrackingContext context;
  REQUIRE(driver->Initialize(context).has_value());

  int count = 0;
  SDL_JoystickID* joysticks = SDL_GetJoysticks(&count);
  for (int i = 0; i < count; ++i) {
    const SDL_JoystickID joystick = joysticks[i];
    std::array<char, 33> guid{};
    SDL_GUIDToString(SDL_GetJoystickGUIDForID(joystick), guid.data(),
                     static_cast<int>(guid.size()));
    char* mapping = SDL_GetGamepadMappingForID(joystick);
    const char* name = SDL_GetJoystickNameForID(joystick);
    REXLOG_INFO(
        "SDL joystick '{}', GUID {}, vendor 0x{:04X}, product 0x{:04X}, gamepad {}, "
        "mapping '{}'",
        name ? name : "", guid.data(), SDL_GetJoystickVendorForID(joystick),
        SDL_GetJoystickProductForID(joystick), SDL_IsGamepad(joystick), mapping ? mapping : "");
    SDL_free(mapping);
  }
  SDL_free(joysticks);

  std::vector<rex::hid::PadDevice> devices;
  driver->EnumerateDevices(devices);
  if (devices.empty()) {
    driver->Shutdown();
    context.RunPosted();
    SKIP("no pad is connected");
  }
  for (const rex::hid::PadDevice& device : devices) {
    const rex::Result<rex::hid::PadState> state = driver->GetDeviceState(device.id);
    REQUIRE(state.has_value());
    const rex::Result<rex::hid::PadCapabilities> caps = driver->GetDeviceCapabilities(device.id);
    REQUIRE(caps.has_value());
    REXLOG_INFO(
        "pad '{}', vendor 0x{:04X}, product 0x{:04X}, type {}, buttons 0x{:04X}, "
        "triggers {} {}, left stick {} {}, right stick {} {}, supported buttons 0x{:04X}",
        device.name, device.info.vendor, device.info.product, static_cast<int>(device.info.type),
        state->buttons, state->left_trigger, state->right_trigger, state->thumb_lx, state->thumb_ly,
        state->thumb_rx, state->thumb_ry, caps->supported.buttons);
    CHECK_FALSE(device.name.empty());
    CHECK(caps->supported.buttons != 0);
  }
  driver->Shutdown();
  context.RunPosted();
}
