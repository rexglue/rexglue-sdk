/**
 * @file        tests/unit/hid/input_system_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include "input_harness.h"

#include "hid/input_system.h"
#include "../ui/ui_harness.h"

#include <array>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <rex/input_keys.h>
#include <rex/hid/binding.h>
#include <rex/logging/logger.h>
#include <rex/settings_registry.h>

using namespace rex::test_input;

namespace {

constexpr rex::hid::KeystrokeSource kAllSources =
    rex::hid::KeystrokeSource::kPad | rex::hid::KeystrokeSource::kKeyboard;

class WarningSink final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override {
    std::lock_guard lock(mutex_);
    lines_.emplace_back(message.text);
  }

  void Flush() override {}

  std::vector<std::string> Take() {
    std::lock_guard lock(mutex_);
    return std::exchange(lines_, {});
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> lines_;
};

}  // namespace

REX_TEST_CASE("missing input driver keeps the others", "[hid]") {
  Run("rexhid-nosuch,rexhid-fake_a,rexhid-fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 1)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto first = input.ReadPadState(0);
    REQUIRE(first.has_value());
    CHECK(first->state.buttons == rex::hid::kPadA);
    auto second = input.ReadPadState(1);
    REQUIRE(second.has_value());
    CHECK(second->state.buttons == rex::hid::kPadB);
  });
}

REX_TEST_CASE("one pad seen by two drivers appears once", "[hid]") {
  Run("rexhid-fake_a,rexhid-fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 0)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto first = input.ReadPadState(0);
    REQUIRE(first.has_value());
    CHECK(first->state.buttons == rex::hid::kPadA);
    CHECK_FALSE(input.ReadPadState(1).has_value());
    CHECK(input.ReadPadState(1).error().category == rex::ErrorCategory::kNotFound);
  });
}

REX_TEST_CASE("a pad of the driver listed first wins", "[hid]") {
  Run("rexhid-fake_b,rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, 0)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto reading = input.ReadPadState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == rex::hid::kPadB);
  });
}

REX_TEST_CASE("two pads with ids reversed against the slots keep their users", "[hid]") {
  Run("rexhid-fake_a,rexhid-fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 1), MakePad(2, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    g_fake[0].states[2] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(5, 0), MakePad(6, 1)};
    g_fake[1].states[5] = Buttons(rex::hid::kPadX);
    g_fake[1].states[6] = Buttons(rex::hid::kPadY);
    auto user0 = input.ReadPadState(0);
    auto user1 = input.ReadPadState(1);
    REQUIRE(user0.has_value());
    REQUIRE(user1.has_value());
    CHECK(user0->state.buttons == rex::hid::kPadA);
    CHECK(user1->state.buttons == rex::hid::kPadB);
    CHECK_FALSE(input.ReadPadState(2).has_value());
  });
}

REX_TEST_CASE("guide masked when off", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadGuide | rex::hid::kPadA);
    auto masked = input.ReadPadState(0);
    REQUIRE(masked.has_value());
    CHECK(masked->state.buttons == rex::hid::kPadA);
    auto caps = input.GetCapabilities(0);
    REQUIRE(caps.has_value());
    CHECK((caps->supported.buttons & rex::hid::kPadGuide) == 0);

    REQUIRE(input.GetSettings().guide_button.Set(true));
    auto shown = input.ReadPadState(0);
    REQUIRE(shown.has_value());
    CHECK(shown->state.buttons == (rex::hid::kPadGuide | rex::hid::kPadA));
    CHECK((input.GetCapabilities(0)->supported.buttons & rex::hid::kPadGuide) != 0);
  });
}

REX_TEST_CASE("keystrokes respect the UI block", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());

    input.BlockTitleInput();
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    CHECK(input.ReadPadState(0)->state.buttons == 0);

    input.UnblockTitleInput();
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    CHECK(input.ReadPadState(0)->state.buttons == 0);

    g_fake[0].states[1] = Buttons(0);
    CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    auto pressed = input.GetKeystroke(0, kAllSources);
    REQUIRE(pressed.has_value());
    CHECK((pressed->flags & 0x0001) != 0);
    CHECK(pressed->user == 0);
  });
}

REX_TEST_CASE("any user takes a keystroke from the user that has one", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1), MakePad(3, 2)};
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].states[2] = Buttons(0);
    g_fake[0].states[3] = Buttons(rex::hid::kPadStart);
    auto stroke = input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, kAllSources);
    REQUIRE(stroke.has_value());
    CHECK(stroke->user == 2);
  });
}

REX_TEST_CASE("packet never goes back", "[hid]") {
  Run("rexhid-fake_a,rexhid-fake_b", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(7, -1)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadA);
    const u32 first = input.ReadPadState(0)->packet;
    CHECK(input.ReadPadState(0)->packet == first);

    g_fake[0].devices.clear();
    g_fake[0].states.clear();
    g_fake[0].revision++;
    const u32 second = input.ReadPadState(0)->packet;
    CHECK(second > first);

    g_fake[0].devices = {MakePad(1, -1)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[0].revision++;
    g_fake[1].devices.clear();
    g_fake[1].states.clear();
    g_fake[1].revision++;
    CHECK(input.ReadPadState(0)->packet > second);
  });
}

REX_TEST_CASE("unplug sends one disconnect", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    std::vector<std::pair<u32, bool>> events;
    auto watch = input.AddPadConnectionListener(
        [&](u32 user, bool connected) { events.emplace_back(user, connected); });
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.ReadPadState(0).has_value());
    REQUIRE(events.size() == 1);
    CHECK(events[0] == std::pair<u32, bool>{0, true});

    g_fake[0].devices.clear();
    g_fake[0].states.clear();
    g_fake[0].revision++;
    REQUIRE(input.ReadPadState(0).has_value());
    REQUIRE(input.ReadPadState(0).has_value());
    REQUIRE(events.size() == 2);
    CHECK(events[1] == std::pair<u32, bool>{0, false});
  });
}

REX_TEST_CASE("idle pad answers user 0", "[hid]") {
  Run("none", [](rex::hid::IInputSystem& input) {
    auto reading = input.ReadPadState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == 0);
    CHECK(reading->state.thumb_lx == 0);
    CHECK_FALSE(input.ReadPadState(1).has_value());
    CHECK_FALSE(input.GetPadInfo(0).has_value());
    CHECK(input.GetCapabilities(0).has_value());
    CHECK(input.SetVibration(0, {}).has_value());
  });
}

REX_TEST_CASE("connection callback holds no lock", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    bool answered = false;
    auto watch = input.AddPadConnectionListener([&](u32 user, bool) {
      [[maybe_unused]] auto polled = input.ReadPadState(user);
      answered = true;
    });
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.ReadPadState(0).has_value());
    CHECK(answered);
  });
}

REX_TEST_CASE("a destroyed watch gets no more calls", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    int calls = 0;
    {
      auto watch = input.AddPadConnectionListener([&](u32, bool) { ++calls; });
    }
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.ReadPadState(0).has_value());
    CHECK(calls == 0);
  });
}

REX_TEST_CASE("vibration follows the setting", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    rex::hid::PadVibration motors;
    motors.left_motor = 100;
    motors.right_motor = 200;
    REQUIRE(input.SetVibration(0, motors).has_value());
    REQUIRE(g_fake[0].vibrations.size() == 1);
    CHECK(g_fake[0].vibrations[0].left_motor == 100);

    REQUIRE(input.GetSettings().vibration.Set(false));
    REQUIRE(input.SetVibration(0, motors).has_value());
    CHECK(g_fake[0].vibrations.back().left_motor == 0);
  });
}

REX_TEST_CASE("vibration stops while the window does not have focus", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    using Type = rex::InputEvent::Type;
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    const auto send = [&input](Type type) {
      rex::InputEvent event{.type = type};
      input.OnInputEvent(event);
    };
    const auto& sent = g_fake[0].vibrations;
    REQUIRE(input.SetVibration(0, {.left_motor = 100, .right_motor = 200}).has_value());
    send(Type::kFocusLost);
    REQUIRE(sent.size() == 2);
    CHECK(sent.back().left_motor == 0);
    CHECK(sent.back().right_motor == 0);
    REQUIRE(input.SetVibration(0, {.left_motor = 300, .right_motor = 400}).has_value());
    CHECK(sent.back().left_motor == 0);
    send(Type::kFocusGained);
    CHECK(sent.back().left_motor == 300);
    CHECK(sent.back().right_motor == 400);

    REQUIRE(input.GetSettings().background_input.Set(true));
    const size_t count = sent.size();
    send(Type::kFocusLost);
    CHECK(sent.size() == count);
    REQUIRE(input.SetVibration(0, {.left_motor = 500, .right_motor = 600}).has_value());
    CHECK(sent.back().left_motor == 500);
  });
}

REX_TEST_CASE("API serves the input system only while the app runs", "[hid]") {
  g_fake = {};
  InputApp app("none");
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == nullptr);
  REQUIRE(app.Start());
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == &app.GetInput());
  app.Finish();
  CHECK(REX_INTERFACE(rex::hid::IInputSystem) == nullptr);
}

REX_TEST_CASE("keyboard and mouse feed a pad when enabled", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.IsKeyDown(rex::VirtualKey::kW));
  auto reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.thumb_ly == INT16_MAX);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK_FALSE(input.IsKeyDown(rex::VirtualKey::kW));
  CHECK(input.ReadPadState(0)->state.thumb_ly == 0);
  app.Shutdown();
}

REX_TEST_CASE("an unfocused window makes a pad neutral and drops its presses by default", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "rexhid-fake_a";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  CHECK_FALSE(input.GetSettings().background_input.Get());
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.ReadPadState(0)->state.buttons == rex::hid::kPadA);
  CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK(input.ReadPadState(0)->state.buttons == 0);
  g_fake[0].presses[1] = rex::hid::kPadB;
  g_fake[0].states[1] = Buttons(rex::hid::kPadA | rex::hid::kPadX);
  CHECK(*input.TakePadPresses(0) == 0);
  CHECK(input.ReadPadState(0)->state.buttons == 0);
  app.Shutdown();
}

REX_TEST_CASE("an unfocused window keeps a pad while background_input is on", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "rexhid-fake_a";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().background_input.Set(true));
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  REQUIRE(input.TakePadPresses(0).has_value());

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.ReadPadState(0)->state.buttons == rex::hid::kPadA);
  g_fake[0].presses[1] = rex::hid::kPadB;
  CHECK(*input.TakePadPresses(0) == (rex::hid::kPadA | rex::hid::kPadB));
  app.Shutdown();
}

REX_TEST_CASE("a pad button held through a focus return reads held immediately", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "rexhid-fake_a";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(0);
  REQUIRE(input.ReadPadState(0).has_value());

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.ReadPadState(0)->state.buttons == 0);

  rex::test_ui::DeliverFocus(true);
  app.Pump();
  CHECK(input.ReadPadState(0)->state.buttons == rex::hid::kPadA);
  app.Shutdown();
}

REX_TEST_CASE("an unfocused window drops the keyboard while background_input is on", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  REQUIRE(input.GetSettings().background_input.Set(true));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.ReadPadState(0)->state.thumb_ly == INT16_MAX);

  rex::test_ui::DeliverFocus(false);
  app.Pump();
  CHECK(input.ReadPadState(0)->state.thumb_ly == 0);
  app.Shutdown();
}

REX_TEST_CASE("hid.sdl.background_events writes hid.background_input", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    REQUIRE(REX_SETTINGS().SetText("hid.sdl.background_events", "true").has_value());
    CHECK(input.GetSettings().background_input.Get());
    REQUIRE(REX_SETTINGS().SetText("hid.sdl.background_events", "false").has_value());
    CHECK_FALSE(input.GetSettings().background_input.Get());
  });
}

REX_TEST_CASE("an overlay that asks for exclusive input blocks the pad before any event", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "rexhid-fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  rex::hid::IInputSystem& input = app.GetInput();
  CHECK(input.ReadPadState(0)->state.buttons == rex::hid::kPadA);
  app.GetUI().SetOverlayVisible("console", true);
  CHECK(input.ReadPadState(0)->state.buttons == 0);
  app.GetUI().SetOverlayVisible("console", false);
  CHECK(input.ReadPadState(0)->state.buttons == 0);
  g_fake[0].states[1] = Buttons(0);
  CHECK(input.ReadPadState(0)->state.buttons == 0);
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  CHECK(input.ReadPadState(0)->state.buttons == rex::hid::kPadA);
  app.Shutdown();
}

REX_TEST_CASE("a passive overlay leaves the pad to the title", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "rexhid-fake_a";
  REQUIRE(app.Start());
  g_fake[0].devices = {MakePad(1, 0)};
  g_fake[0].states[1] = Buttons(rex::hid::kPadA);
  rex::hid::IInputSystem& input = app.GetInput();
  app.GetUI().SetOverlayVisible("debug", true);
  CHECK(input.ReadPadState(0)->state.buttons == rex::hid::kPadA);
  app.GetUI().SetOverlayVisible("debug", false);
  app.Shutdown();
}

REX_TEST_CASE("a pointer move without focus keeps the position and the moved flag", "[hid]") {
  Run("none", [](rex::hid::IInputSystem& input) {
    using Type = rex::InputEvent::Type;
    rex::InputEvent first{.type = Type::kMotion, .x = 10.0f, .y = 20.0f};
    input.OnInputEvent(first);
    CHECK(input.TakePointerMoved());
    rex::InputEvent lost{.type = Type::kFocusLost};
    input.OnInputEvent(lost);

    rex::InputEvent away{.type = Type::kMotion, .x = 50.0f, .y = 60.0f, .dx = 40.0f, .dy = 40.0f};
    input.OnInputEvent(away);
    rex::PointerState pointer = input.GetPointerState();
    CHECK(pointer.x == 10.0f);
    CHECK(pointer.y == 20.0f);
    CHECK_FALSE(pointer.has_position);
    CHECK_FALSE(input.TakePointerMoved());

    rex::InputEvent gained{.type = Type::kFocusGained};
    input.OnInputEvent(gained);
    rex::InputEvent back{.type = Type::kMotion, .x = 70.0f, .y = 80.0f, .dx = 20.0f, .dy = 20.0f};
    input.OnInputEvent(back);
    pointer = input.GetPointerState();
    CHECK(pointer.x == 70.0f);
    CHECK(pointer.y == 80.0f);
    CHECK(pointer.has_position);
    CHECK(input.TakePointerMoved());
  });
}

REX_TEST_CASE("a wheel turn without focus is not counted", "[hid]") {
  Run("none", [](rex::hid::IInputSystem& input) {
    using Type = rex::InputEvent::Type;
    rex::InputEvent lost{.type = Type::kFocusLost};
    input.OnInputEvent(lost);
    rex::InputEvent turn{.type = Type::kWheel, .scroll_y = 2.0f};
    input.OnInputEvent(turn);
    CHECK(input.TakeWheel() == 0);

    rex::InputEvent gained{.type = Type::kFocusGained};
    input.OnInputEvent(gained);
    turn.scroll_y = 1.0f;
    input.OnInputEvent(turn);
    CHECK(input.TakeWheel() == 1);
  });
}

REX_TEST_CASE("dropping the guard removes the pointer mode listener", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  int calls = 0;
  {
    auto listener_guard = input.SetPointerModeListener([&] { ++calls; });
    input.SetPointerMode(rex::PointerMode::kLocked);
    CHECK(calls == 1);
  }
  input.SetPointerMode(rex::PointerMode::kFree);
  CHECK(calls == 1);
  app.Shutdown();
}

REX_TEST_CASE("the pointer mode to apply is free while the UI block is held", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  input.SetPointerMode(rex::PointerMode::kLocked);
  REQUIRE(input.GetEffectivePointerMode() == rex::PointerMode::kLocked);
  int calls = 0;
  auto listener_guard = input.SetPointerModeListener([&] { ++calls; });
  input.BlockTitleInput();
  CHECK(calls == 1);
  CHECK(input.GetEffectivePointerMode() == rex::PointerMode::kFree);
  input.UnblockTitleInput();
  CHECK(calls == 2);
  CHECK(input.GetEffectivePointerMode() == rex::PointerMode::kLocked);
  listener_guard.Reset();
  app.Shutdown();
}

REX_TEST_CASE("an old guard does not clear a newer pointer mode listener", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  int first_calls = 0;
  int second_calls = 0;
  auto first = input.SetPointerModeListener([&] { ++first_calls; });
  auto second = input.SetPointerModeListener([&] { ++second_calls; });
  first.Reset();
  input.SetPointerMode(rex::PointerMode::kLocked);
  CHECK(first_calls == 0);
  CHECK(second_calls == 1);
  second.Reset();
  app.Shutdown();
}

REX_TEST_CASE("a bad key binding warns and keeps the previous keys", "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  WarningSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_lstick_up",
                                 "Space,NoSuchKey"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  REX_LOGGER().Flush();
  sink_guard.Reset();

  const std::vector<std::string> lines = sink.Take();
  size_t warned = 0;
  for (const std::string& line : lines) {
    if (line.find("keybind_lstick_up") != std::string::npos &&
        line.find("NoSuchKey") != std::string::npos) {
      ++warned;
    }
  }
  CHECK(warned == 1);
  auto reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.thumb_ly == INT16_MAX);
  app.Shutdown();
}

REX_TEST_CASE("a key binding written at run time moves the pad stick", "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_lstick_up", "Shift+G"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.ReadPadState(0)->state.thumb_ly == 0);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kG);
  app.Pump();
  CHECK(input.ReadPadState(0)->state.thumb_ly == INT16_MAX);
  app.Shutdown();
}

REX_TEST_CASE("a modifier bound alone presses its button and leaves other keys plain",
              "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_x", "Shift"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  auto reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK((reading->state.buttons & rex::hid::kPadX) != 0);
  CHECK(reading->state.thumb_ly == INT16_MAX);
  app.Shutdown();
}

REX_TEST_CASE("a modifier bound alone leaves the chords that name it to their own buttons",
              "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_x", "Shift"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_dpad_up", "Shift+Up"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_rstick_up", "Up"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kUp);
  app.Pump();
  auto reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK((reading->state.buttons & rex::hid::kPadDPadUp) != 0);
  CHECK((reading->state.buttons & rex::hid::kPadX) != 0);
  CHECK(reading->state.thumb_ry == 0);
  app.Shutdown();
}

REX_TEST_CASE("a pad keystroke stays queued while only the keyboard is asked for", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1), MakePad(3, 2)};
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].states[2] = Buttons(0);
    g_fake[0].states[3] = Buttons(rex::hid::kPadStart);
    CHECK_FALSE(
        input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, rex::hid::KeystrokeSource::kKeyboard)
            .has_value());
    auto stroke =
        input.GetKeystroke(rex::hid::IInputSystem::kAnyUser, rex::hid::KeystrokeSource::kPad);
    REQUIRE(stroke.has_value());
    CHECK(stroke->user == 2);
  });
}

REX_TEST_CASE("a keyboard keystroke stays queued while only the pad is asked for", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keystroke_passthrough.Set(true));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK_FALSE(input.GetKeystroke(0, rex::hid::KeystrokeSource::kPad).has_value());
  auto stroke = input.GetKeystroke(0, rex::hid::KeystrokeSource::kKeyboard);
  REQUIRE(stroke.has_value());
  CHECK(stroke->virtual_key != 0);
  CHECK_FALSE(input.GetKeystroke(0, kAllSources).has_value());
  app.Shutdown();
}

REX_TEST_CASE("a modifier keystroke has the key of both sides and the HID code of its side",
              "[hid]") {
  struct Expected {
    rex::VirtualKey pressed;
    rex::VirtualKey reported;
    rex::u8 hid_code;
  };
  constexpr std::array<Expected, 7> kKeys = {{
      {rex::VirtualKey::kLControl, rex::VirtualKey::kControl, 0xE0},
      {rex::VirtualKey::kLShift, rex::VirtualKey::kShift, 0xE1},
      {rex::VirtualKey::kLMenu, rex::VirtualKey::kMenu, 0xE2},
      {rex::VirtualKey::kRControl, rex::VirtualKey::kControl, 0xE4},
      {rex::VirtualKey::kRShift, rex::VirtualKey::kShift, 0xE5},
      {rex::VirtualKey::kRMenu, rex::VirtualKey::kMenu, 0xE6},
      {rex::VirtualKey::kDecimal, rex::VirtualKey::kDecimal, 0x63},
  }};
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keystroke_passthrough.Set(true));
  for (const Expected& key : kKeys) {
    INFO(static_cast<int>(key.pressed));
    rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, key.pressed);
    app.Pump();
    auto stroke = input.GetKeystroke(0, rex::hid::KeystrokeSource::kKeyboard);
    REQUIRE(stroke.has_value());
    CHECK(stroke->virtual_key == static_cast<rex::u16>(key.reported));
    CHECK(stroke->hid_code == key.hid_code);
  }
  app.Shutdown();
}

REX_TEST_CASE("a pad press between two reads is kept once", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.TakePadPresses(0).has_value());

    g_fake[0].presses[1] = rex::hid::kPadA;
    auto pressed = input.TakePadPresses(0);
    REQUIRE(pressed.has_value());
    CHECK(*pressed == rex::hid::kPadA);
    CHECK(*input.TakePadPresses(0) == 0);
    CHECK_FALSE(input.TakePadPresses(1).has_value());
  });
}

REX_TEST_CASE("a held pad button is one press", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.TakePadPresses(0).has_value());

    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadB);
    CHECK(*input.TakePadPresses(0) == 0);
    REQUIRE(input.ReadPadState(0).has_value());
    CHECK(*input.TakePadPresses(0) == 0);

    g_fake[0].states[1] = Buttons(0);
    CHECK(*input.TakePadPresses(0) == 0);
    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadB);
  });
}

REX_TEST_CASE("a press seen by a state read is still taken", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.ReadPadState(0).has_value());
    g_fake[0].states[1] = Buttons(rex::hid::kPadX);
    REQUIRE(input.ReadPadState(0).has_value());
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.ReadPadState(0).has_value());
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadX);
  });
}

REX_TEST_CASE("pad presses are dropped while a UI block is held", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    REQUIRE(input.TakePadPresses(0).has_value());

    input.BlockTitleInput();
    g_fake[0].presses[1] = rex::hid::kPadA;
    CHECK(*input.TakePadPresses(0) == 0);
    g_fake[0].states[1] = Buttons(rex::hid::kPadB);
    CHECK(*input.TakePadPresses(0) == 0);

    input.UnblockTitleInput();
    CHECK(*input.TakePadPresses(0) == 0);
    g_fake[0].presses[1] = rex::hid::kPadY;
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadY);
  });
}

REX_TEST_CASE("pad presses mask guide when off", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    g_fake[0].presses[1] = rex::hid::kPadGuide | rex::hid::kPadA;
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);
    REQUIRE(input.GetSettings().guide_button.Set(true));
    g_fake[0].presses[1] = rex::hid::kPadGuide;
    CHECK(*input.TakePadPresses(0) == rex::hid::kPadGuide);
  });
}

REX_TEST_CASE("shared pads send every pad press to user 0", "[hid]") {
  Run(
      "rexhid-fake_a",
      [](rex::hid::IInputSystem& input) {
        g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1)};
        g_fake[0].states[1] = Buttons(0);
        g_fake[0].states[2] = Buttons(0);
        g_fake[0].presses[2] = rex::hid::kPadStart;
        CHECK(*input.TakePadPresses(0) == rex::hid::kPadStart);
        CHECK_FALSE(input.TakePadPresses(1).has_value());
      },
      true);
}

REX_TEST_CASE("a keyboard tap between two reads is a pad press", "[hid]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  REQUIRE(input.TakePadPresses(0).has_value());

  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kSpace);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kSpace);
  app.Pump();
  CHECK(*input.TakePadPresses(0) == rex::hid::kPadA);
  CHECK(*input.TakePadPresses(0) == 0);
  app.Shutdown();
}

REX_TEST_CASE("left and right modifier bindings stay distinct while generic bindings match either",
              "[hid][keybind]") {
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  rex::hid::IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_x", "LShift"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_y", "RShift"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_b", "Control"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_a", "NumpadPeriod"));
  REQUIRE(input.TakePadPresses(0).has_value());

  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kLShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kW);
  app.Pump();
  CHECK(input.IsKeyDown(rex::VirtualKey::kLShift));
  CHECK_FALSE(input.IsKeyDown(rex::VirtualKey::kRShift));
  CHECK(input.IsKeyDown(rex::VirtualKey::kShift));
  CHECK(input.GetModifiers() == rex::KeyModifiers::kShift);
  auto reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK((reading->state.buttons & rex::hid::kPadX) != 0);
  CHECK((reading->state.buttons & rex::hid::kPadY) == 0);
  CHECK(reading->state.thumb_ly == INT16_MAX);
  CHECK(*input.TakePadPresses(0) == rex::hid::kPadX);

  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kLShift);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kW);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kRControl);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kDecimal);
  app.Pump();
  CHECK(input.GetModifiers() == rex::KeyModifiers::kCtrl);
  reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK((reading->state.buttons & (rex::hid::kPadA | rex::hid::kPadB)) ==
        (rex::hid::kPadA | rex::hid::kPadB));
  CHECK(*input.TakePadPresses(0) == (rex::hid::kPadA | rex::hid::kPadB));
  app.Shutdown();
}

REX_TEST_CASE("opposite D-pad directions cancel before the title reads them", "[hid]") {
  using namespace rex::hid;
  Run("rexhid-fake_a", [](IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    const std::vector<std::pair<u16, u16>> cases = {
        {kPadDPadLeft | kPadDPadRight, 0},
        {kPadDPadUp | kPadDPadDown, 0},
        {kPadDPadLeft | kPadDPadRight | kPadDPadUp, kPadDPadUp},
        {kPadDPadUp | kPadDPadDown | kPadDPadRight, kPadDPadRight},
        {kPadDPadLeft | kPadDPadUp, kPadDPadLeft | kPadDPadUp},
        {kPadDPadRight | kPadDPadDown, kPadDPadRight | kPadDPadDown},
        {0xF3FF, 0xF3F0},
    };
    for (const auto& [held, expected] : cases) {
      CAPTURE(held, expected);
      g_fake[0].states[1] = Buttons(held);
      g_fake[0].states[1].thumb_lx = 12000;
      g_fake[0].states[1].left_trigger = 200;
      auto reading = input.ReadPadState(0);
      REQUIRE(reading.has_value());
      CHECK(reading->state.buttons == expected);
      CHECK(reading->state.thumb_lx == 12000);
      CHECK(reading->state.left_trigger == 200);
    }
  });
}

REX_TEST_CASE("opposite D-pad directions from two merged pads cancel", "[hid]") {
  using namespace rex::hid;
  Run(
      "rexhid-fake_a",
      [](IInputSystem& input) {
        g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1)};
        g_fake[0].states[1] = Buttons(kPadDPadLeft | kPadA);
        g_fake[0].states[2] = Buttons(kPadDPadRight | kPadB);
        auto reading = input.ReadPadState(0);
        REQUIRE(reading.has_value());
        CHECK(reading->state.buttons == (kPadA | kPadB));

        // Releasing one side exposes the other immediately on the next read.
        g_fake[0].states[1] = Buttons(0);
        reading = input.ReadPadState(0);
        REQUIRE(reading.has_value());
        CHECK(reading->state.buttons == (kPadDPadRight | kPadB));

        // Both held on one pad plus one on the other still cancel.
        g_fake[0].states[1] = Buttons(kPadDPadLeft);
        g_fake[0].states[2] = Buttons(kPadDPadLeft | kPadDPadRight);
        reading = input.ReadPadState(0);
        REQUIRE(reading.has_value());
        CHECK(reading->state.buttons == 0);
      },
      true);
}

REX_TEST_CASE("opposite D-pad directions on the keyboard cancel for state and keystrokes",
              "[hid]") {
  using namespace rex::hid;
  rex::test_ui::UIApp app;
  app.input_drivers = "none";
  REQUIRE(app.Start());
  IInputSystem& input = app.GetInput();
  REQUIRE(input.GetSettings().keyboard_as_pad.Set(true));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_dpad_left", "J"));
  REQUIRE(REX_SETTINGS().SetText(rex::SettingLayer::kTitle, "hid.keybind_dpad_right", "H"));
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kJ);
  app.Pump();
  auto reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.buttons == kPadDPadLeft);
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyDown, rex::VirtualKey::kH);
  app.Pump();
  reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.buttons == 0);
  CHECK_FALSE(input.GetKeystroke(0, KeystrokeSource::kPad).has_value());
  rex::test_ui::DeliverKey(rex::InputEvent::Type::kKeyUp, rex::VirtualKey::kJ);
  app.Pump();
  reading = input.ReadPadState(0);
  REQUIRE(reading.has_value());
  CHECK(reading->state.buttons == kPadDPadRight);
  app.Shutdown();
}

REX_TEST_CASE("a button held across a UI block stays masked when its opposite is also down",
              "[hid]") {
  using namespace rex::hid;
  Run("rexhid-fake_a", [](IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    input.BlockTitleInput();
    g_fake[0].states[1] = Buttons(kPadDPadLeft | kPadDPadRight);
    auto reading = input.ReadPadState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == 0);
    input.UnblockTitleInput();
    // Both were down when the block ended; releasing right clears it from consumed while left
    // stays masked, so pressing right again exposes only right.
    g_fake[0].states[1] = Buttons(kPadDPadLeft);
    reading = input.ReadPadState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == 0);
    g_fake[0].states[1] = Buttons(kPadDPadLeft | kPadDPadRight);
    reading = input.ReadPadState(0);
    REQUIRE(reading.has_value());
    CHECK(reading->state.buttons == kPadDPadRight);
  });
}

REX_TEST_CASE("a button pressed and released between two reads reads pressed once", "[hid][tap]") {
  using namespace rex::hid;
  Run("rexhid-fake_a", [](IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    struct Readings {
      IInputSystem::PadReading before, peeked, reported, after;
      u16 presses = 0;
    };
    const Readings got = ReadWithinTapGap([&] {
      Readings readings;
      readings.before = input.ReadPadState(0).value();
      g_fake[0].presses[1] = kPadA;
      readings.peeked = input.PeekPadState(0).value();
      readings.presses = input.TakePadPresses(0).value();
      readings.reported = input.ReadPadState(0).value();
      readings.after = input.ReadPadState(0).value();
      return readings;
    });
    CHECK(got.before.state.buttons == 0);
    CHECK(got.peeked.state.buttons == 0);
    CHECK(got.presses == kPadA);
    CHECK(got.reported.state.buttons == kPadA);
    CHECK(got.after.state.buttons == 0);
    CHECK(got.reported.packet == got.before.packet + 1);
    CHECK(got.after.packet == got.reported.packet + 1);
  });
}

REX_TEST_CASE("a button pressed again between two reads raises the packet number", "[hid][tap]") {
  using namespace rex::hid;
  Run("rexhid-fake_a", [](IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    const auto [held, repeated] = ReadWithinTapGap([&] {
      g_fake[0].states[1] = Buttons(kPadA);
      const auto first = input.ReadPadState(0).value();
      g_fake[0].states[1] = Buttons(0);
      g_fake[0].presses[1] = kPadA;
      return std::pair(first, input.ReadPadState(0).value());
    });
    CHECK(repeated.state.buttons == kPadA);
    CHECK(repeated.packet == held.packet + 1);
  });
}

REX_TEST_CASE("a UI block discards the kept presses", "[hid][tap]") {
  using namespace rex::hid;
  Run("rexhid-fake_a", [](IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    const auto [made_before, made_during] = ReadWithinTapGap([&] {
      REQUIRE(input.ReadPadState(0).has_value());
      g_fake[0].presses[1] = kPadB;
      REQUIRE(input.PeekPadState(0).has_value());
      input.BlockTitleInput();
      input.UnblockTitleInput();
      const u16 first = input.ReadPadState(0).value().state.buttons;
      input.BlockTitleInput();
      g_fake[0].presses[1] = kPadB;
      input.UnblockTitleInput();
      return std::pair(first, input.ReadPadState(0).value().state.buttons);
    });
    CHECK(made_before == 0);
    CHECK(made_during == 0);
  });
}

REX_TEST_CASE("a focus change discards the kept presses", "[hid][tap]") {
  using namespace rex::hid;
  Run("rexhid-fake_a", [](IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    const auto focus = [&input](rex::InputEvent::Type type) {
      rex::InputEvent event{.type = type};
      input.OnInputEvent(event);
    };
    const auto [made_before, made_during] = ReadWithinTapGap([&] {
      REQUIRE(input.ReadPadState(0).has_value());
      g_fake[0].presses[1] = kPadX;
      REQUIRE(input.PeekPadState(0).has_value());
      focus(rex::InputEvent::Type::kFocusLost);
      focus(rex::InputEvent::Type::kFocusGained);
      const u16 first = input.ReadPadState(0).value().state.buttons;
      focus(rex::InputEvent::Type::kFocusLost);
      g_fake[0].presses[1] = kPadX;
      focus(rex::InputEvent::Type::kFocusGained);
      return std::pair(first, input.ReadPadState(0).value().state.buttons);
    });
    CHECK(made_before == 0);
    CHECK(made_during == 0);
  });
}

REX_TEST_CASE("a kept press goes away with a change of the user's pads", "[hid][tap]") {
  using namespace rex::hid;
  Run(
      "rexhid-fake_a",
      [](IInputSystem& input) {
        g_fake[0].states[1] = Buttons(0);
        g_fake[0].states[2] = Buttons(0);
        const u16 reported = ReadWithinTapGap([&] {
          g_fake[0].devices = {MakePad(1, 0), MakePad(2, 1)};
          ++g_fake[0].revision;
          REQUIRE(input.ReadPadState(0).has_value());
          g_fake[0].presses[2] = kPadY;
          REQUIRE(input.PeekPadState(0).has_value());
          g_fake[0].devices = {MakePad(1, 0)};
          ++g_fake[0].revision;
          return input.ReadPadState(0).value().state.buttons;
        });
        CHECK(reported == 0);
      },
      true);
}

REX_TEST_CASE("with keep_short_presses off a press between two reads is not reported",
              "[hid][tap]") {
  using namespace rex::hid;
  Run("rexhid-fake_a", [](IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(0);
    auto& keep = input.GetSettings().keep_short_presses;
    const auto got = ReadWithinTapGap([&] {
      REQUIRE(input.ReadPadState(0).has_value());
      REQUIRE(keep.Set(false));
      REQUIRE(input.ReadPadState(0).has_value());
      g_fake[0].presses[1] = kPadA;
      const u16 while_off = input.ReadPadState(0).value().state.buttons;
      g_fake[0].presses[1] = kPadY;
      REQUIRE(input.PeekPadState(0).has_value());
      g_fake[0].presses[1] = kPadX;
      REQUIRE(keep.Set(true));
      const u16 from_off = input.ReadPadState(0).value().state.buttons;
      g_fake[0].presses[1] = kPadB;
      return std::array{while_off, from_off, input.ReadPadState(0).value().state.buttons};
    });
    CHECK(got == std::array<u16, 3>{0, 0, kPadB});
  });
}

REX_TEST_CASE("kept presses of opposite D-pad directions cancel", "[hid][tap]") {
  using namespace rex::hid;
  Run("rexhid-fake_a", [](IInputSystem& input) {
    g_fake[0].devices = {MakePad(1, 0)};
    const auto got = ReadWithinTapGap([&] {
      g_fake[0].states[1] = Buttons(0);
      REQUIRE(input.ReadPadState(0).has_value());
      g_fake[0].presses[1] = kPadDPadLeft | kPadDPadRight;
      const u16 both_kept = input.ReadPadState(0).value().state.buttons;
      g_fake[0].states[1] = Buttons(kPadDPadLeft);
      REQUIRE(input.ReadPadState(0).has_value());
      g_fake[0].presses[1] = kPadDPadRight;
      return std::pair(both_kept, input.ReadPadState(0).value().state.buttons);
    });
    CHECK(got.first == 0);
    CHECK(got.second == kPadDPadLeft);
  });
}

REX_TEST_CASE("one of two input drivers fails and the other runs", "[hid]") {
  g_fake = {};
  g_fake[0].fail_init = true;
  InputApp app("rexhid-fake_a,rexhid-fake_b");
  app.body = [](rex::hid::IInputSystem& input) {
    g_fake[1].devices = {MakePad(7, 0)};
    g_fake[1].states[7] = Buttons(rex::hid::kPadB);
    auto state = input.ReadPadState(0);
    REQUIRE(state.has_value());
    CHECK(state->state.buttons == rex::hid::kPadB);
  };
  REQUIRE(app.Start());
  app.Finish();
}

REX_TEST_CASE("the start fails when no driver that hid.drivers names runs", "[hid]") {
  g_fake = {};
  g_fake[0].fail_init = true;
  InputApp app("rexhid-fake_a");
  const rex::Result<void> started = app.Start();
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("no input driver of hid.drivers started") !=
        std::string::npos);
  app.Finish();
}

REX_TEST_CASE("the pads of a driver that stays keep their users when another driver leaves",
              "[hid]") {
  Run("rexhid-fake_a,rexhid-fake_b", [](rex::hid::IInputSystem& input) {
    rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);
    REQUIRE(modules);
    const rex::ModuleName a("rexhid-fake_a");
    g_fake[1].devices = {MakePad(1, -1), MakePad(2, -1)};
    g_fake[1].states[1] = Buttons(0);
    g_fake[1].states[2] = Buttons(rex::hid::kPadB);
    REQUIRE(input.ReadPadState(0).has_value());
    g_fake[1].devices = {MakePad(2, -1)};
    ++g_fake[1].revision;
    CHECK(input.TakePadPresses(1).value() == rex::hid::kPadB);

    std::vector<std::pair<u32, bool>> events;
    auto watch = input.AddPadConnectionListener(
        [&](u32 user, bool connected) { events.emplace_back(user, connected); });
    REQUIRE(modules->Unload(a));
    CHECK(input.TakePadPresses(1).value() == 0);
    REQUIRE(modules->Load(a));
    CHECK(input.TakePadPresses(1).value() == 0);
    REQUIRE(modules->Unload(a));
    CHECK(input.TakePadPresses(1).value() == 0);
    CHECK(input.ReadPadState(1).value().state.buttons == rex::hid::kPadB);
    CHECK(input.ReadPadState(0).value().state.buttons == 0);
    CHECK(events.empty());
  });
}

REX_TEST_CASE("a start after a stop keeps no pad of the drivers before it", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    auto& system = static_cast<rex::hid::InputSystem&>(input);
    rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);
    REQUIRE(modules);
    const std::array drivers{
        modules->GetInterface<rex::hid::IInputDriver>(rex::ModuleName("rexhid-fake_a"))};
    REQUIRE(drivers[0]);
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    CHECK(input.ReadPadState(0).value().state.buttons == rex::hid::kPadA);
    system.Stop();
    REQUIRE(system.Start(drivers));
    CHECK(input.ReadPadState(0).value().state.buttons == rex::hid::kPadA);
  });
}

REX_TEST_CASE("a driver module changes while the program runs", "[hid]") {
  Run("rexhid-fake_a", [](rex::hid::IInputSystem& input) {
    rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);
    REQUIRE(modules);
    const rex::ModuleName a("rexhid-fake_a");
    const rex::ModuleName b("rexhid-fake_b");
    std::vector<std::pair<u32, bool>> events;
    auto watch = input.AddPadConnectionListener(
        [&](u32 user, bool connected) { events.emplace_back(user, connected); });
    g_fake[0].devices = {MakePad(1, 0)};
    g_fake[0].states[1] = Buttons(rex::hid::kPadA);
    g_fake[1].devices = {MakePad(1, 0)};
    g_fake[1].states[1] = Buttons(rex::hid::kPadB);
    const auto buttons = [&] {
      auto read = input.ReadPadState(0);
      return read ? read->state.buttons : u16{0};
    };
    CHECK(buttons() == rex::hid::kPadA);

    REQUIRE(modules->Unload(a));
    CHECK(buttons() == 0);
    REQUIRE(modules->Load(b));
    CHECK(buttons() == rex::hid::kPadB);
    REQUIRE(modules->Unload(b));
    REQUIRE(modules->Load(a));
    CHECK(buttons() == rex::hid::kPadA);
    CHECK(events == std::vector<std::pair<u32, bool>>{{0, true}, {0, false}, {0, true}});
  });
}
