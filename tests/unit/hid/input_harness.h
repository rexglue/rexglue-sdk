/**
 * @file        tests/unit/hid/input_harness.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include "rex_test.h"
#include "body_failure.h"
#include "object_app.h"

#include <array>
#include <chrono>
#include <exception>
#include <functional>
#include <map>
#include <utility>
#include <string>
#include <vector>

#include <rex/app/app.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/hid/input_system.h>
#include <rex/ui/ui_system.h>

#include "hid/tap_latch.h"
#include "temp_folder.h"

namespace rex::test_input {

using rex::hid::PadDevice;
using rex::hid::PadDeviceID;
using rex::hid::PadState;

struct FakeState {
  FakeState() noexcept = default;

  std::vector<rex::hid::PadDevice> devices;
  std::map<u64, rex::hid::PadState> states;
  std::map<u64, u16> presses;
  u64 revision = 1;
  std::vector<rex::hid::PadVibration> vibrations;
  bool fail_init = false;
};

inline std::array<FakeState, 2> g_fake;

inline rex::hid::PadDevice MakePad(u64 id, i32 xinput_slot, const char* name = "pad") {
  rex::hid::PadDevice device;
  device.id = rex::hid::PadDeviceID{id};
  device.name = name;
  device.identity.xinput_slot = xinput_slot;
  return device;
}

template <int N>
class FakeDriver final : public rex::Module, public rex::hid::IInputDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName(N == 0 ? "rexhid-fake_a" : "rexhid-fake_b"))
  REX_SERVES(rex::hid::IInputDriver)

  rex::Result<void> Init() override {
    if (g_fake[N].fail_init) {
      return rex::Err(rex::ErrorCategory::kPlatform, "no device");
    }
    return {};
  }
  u64 GetDeviceRevision() const override { return g_fake[N].revision; }
  void EnumerateDevices(std::vector<rex::hid::PadDevice>& out) override { out = g_fake[N].devices; }
  rex::Result<rex::hid::PadState> GetDeviceState(rex::hid::PadDeviceID id) override {
    auto found = g_fake[N].states.find(id.value);
    if (found == g_fake[N].states.end()) {
      return rex::Err<rex::hid::PadState>(rex::ErrorCategory::kNotFound, "gone");
    }
    return found->second;
  }
  u16 TakeDevicePresses(rex::hid::PadDeviceID id) override {
    return std::exchange(g_fake[N].presses[id.value], u16{0});
  }
  rex::Result<rex::hid::PadCapabilities> GetDeviceCapabilities(rex::hid::PadDeviceID) override {
    rex::hid::PadCapabilities caps;
    caps.supported.buttons = 0xFFFF;
    return caps;
  }
  rex::Result<void> SetDeviceVibration(rex::hid::PadDeviceID,
                                       const rex::hid::PadVibration& vibration) override {
    g_fake[N].vibrations.push_back(vibration);
    return {};
  }
};

class FakeProvider final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("fake"))

  [[nodiscard]] rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    auto* modules = factory.Get<rex::IModuleManager>();
    REX_TRY_VOID(modules->Register(a_));
    return modules->Register(b_);
  }

 private:
  FakeDriver<0> a_;
  FakeDriver<1> b_;
};

class InputApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  explicit InputApp(std::string names, bool shared = false)
      : ObjectApp("input_test"), names_(std::move(names)), shared_(shared) {}

  std::function<void(rex::hid::IInputSystem&)> body;
  rex::test::BodyFailure failure;

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

  int Finish() {
    const int code = Shutdown();
    failure.Report();
    return code;
  }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    list.push_back({.name = provider_.GetName(), .is_required = true, .compiled_in = &provider_});
    list.push_back({.name = rex::ModuleName("rexhid-fake_a")});
    list.push_back({.name = rex::ModuleName("rexhid-fake_b")});
    list.push_back({.name = rex::ModuleName("rexhid-nosuch"), .is_on_demand = true});
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, names_));
    REX_TRY_VOID(GetInput().GetSettings().all_pads_as_user_0.SetText(rex::SettingLayer::kTitle,
                                                                     shared_ ? "true" : "false"));
    return rex::Ok();
  }

  rex::Result<void> OnInit() override {
    try {
      if (body) {
        body(GetInput());
      }
    } catch (...) {
      failure.Capture();
      return rex::Err(rex::ErrorCategory::kRuntime, "the test body threw");
    }
    return rex::Ok();
  }

 private:
  std::string names_;
  bool shared_;
  rex::test::TempFolder folder_{"rex_input_"};
  FakeProvider provider_;
};

inline void Run(const std::string& names, std::function<void(rex::hid::IInputSystem&)> body,
                bool shared = false) {
  g_fake = {};
  InputApp app(names, shared);
  app.body = std::move(body);
  const bool started = static_cast<bool>(app.Start());
  app.Finish();
  REQUIRE(started);
}

inline rex::hid::PadState Buttons(u16 buttons) {
  rex::hid::PadState state;
  state.buttons = buttons;
  return state;
}

/**
 * Runs a sequence of pad reads until one run takes no longer than the gap a kept press survives,
 * and returns what that run returned. The sequence must give the same result on every run.
 */
template <typename Sequence>
auto ReadWithinTapGap(const Sequence& sequence) {
  constexpr int kAttempts = 20;
  for (int attempt = 0; attempt < kAttempts; ++attempt) {
    const auto start = std::chrono::steady_clock::now();
    auto result = sequence();
    if (std::chrono::steady_clock::now() - start <= rex::hid::detail::TapLatch::kReaderGap) {
      return result;
    }
  }
  FAIL("no run of the pad reads fit into the gap");
  return sequence();
}

}  // namespace rex::test_input
