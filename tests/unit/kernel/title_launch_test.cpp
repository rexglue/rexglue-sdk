/**
 * @file        tests/unit/kernel/title_launch_test.cpp
 * @brief       Title launch attaches every system and unload detaches them
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "body_failure.h"
#include "object_app.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <functional>
#include <mutex>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>
#include <rex/app/app.h>
#include <rex/apu/audio_system.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/app_info.h>
#include <rex/kernel/export.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/heap.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/thread_registry.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/title_paths.h>
#include <rex/kernel/title_runtime.h>
#include <rex/module.h>
#include <rex/setting.h>

#include "kernel/apu.h"
#include "kernel/title_entries.h"
#include "kernel/title_fakes.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "kernel/title_state.h"
#include "temp_folder.h"
#include "test_memory.h"
#include "ui/ui_harness.h"
#include <rex/kernel/types/content.h>
#include <rex/xenos/format.h>
#include "kernel/kernel_fixture.h"

namespace {

using namespace std::chrono_literals;
using rex::test::CountingProvider;
using rex::test::g_counts;
using rex::test::g_pad_revision;
using rex::test::g_pads;
using rex::test::MakePad;
using rex::test::UnloadWithin;
using rex::test::WaitFor;

std::vector<std::string> g_events;

int CountRunningGuestThreads(rex::kernel::TitleRuntime& title) {
  int running = 0;
  for (rex::kernel::ThreadPin& thread : title.GetThreadRegistry().GetAll()) {
    if (thread->IsGuestThread() && thread->IsRunning()) {
      ++running;
    }
  }
  return running;
}

/** Records each title event and what the module sees in it. */
class EventModule final : public rex::Module, public rex::kernel::ITitleEvents {
 public:
  explicit EventModule(std::string name) : name_(std::move(name)) {}

  const rex::ModuleName& GetName() const override { return module_name_; }
  REX_SERVES(rex::kernel::ITitleEvents)

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    g_events.push_back(name_ + " launch");
    if (on_launch) {
      on_launch();
    }
    launch_runtime = REX_RUNTIME() == &title;
    entered_at_launch = rex::test::g_entry.entered;
    if (launch_again) {
      LaunchAgain(title);
    }
    if (unload_in_launch) {
      title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
    }
    if (fail_launch) {
      return rex::Err(rex::ErrorCategory::kRuntime,
                      std::format("module '{}' refused the launch", name_));
    }
    return rex::Ok();
  }

  void OnTitleUnload(rex::kernel::TitleRuntime& title,
                     rex::kernel::TitleUnloadReason reason) override {
    g_events.push_back(
        std::format("{} unload {}", name_, rex::kernel::GetTitleUnloadReasonName(reason)));
    unload_runtime = REX_RUNTIME() == &title;
    running_guest_threads = CountRunningGuestThreads(title);
    if (marker != 0) {
      auto read = title.GetGuestMemory().Load<be_u32>(marker);
      marker_value = read ? static_cast<rex::u32>(*read) : 0;
    }
    if (unload_again) {
      title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
    }
    if (launch_again) {
      LaunchAgain(title);
    }
  }

  void Shutdown() override { g_events.push_back(name_ + " shutdown"); }

  std::function<void()> on_launch;
  bool fail_launch = false;
  bool unload_again = false;
  bool unload_in_launch = false;
  bool launch_again = false;
  rex::u32 marker = 0;
  bool launch_runtime = false;
  bool unload_runtime = false;
  int running_guest_threads = -1;
  rex::u32 marker_value = 0;
  int entered_at_launch = -1;
  std::vector<std::string> launch_again_errors;

 private:
  void LaunchAgain(rex::kernel::TitleRuntime& title) {
    const auto launched = title.Launch();
    launch_again_errors.push_back(launched ? "launched" : launched.error().message);
  }

  std::string name_;
  rex::ModuleName module_name_{name_};
};

std::thread::id g_swap_thread;

/** Ends two frames through VdSwap. */
void EntrySwapsTwice(PPCContext& ctx, rex::u8* base) {
  auto& runtime = *REX_RUNTIME();
  rex::test::Caller c(ctx, base, runtime);
  g_swap_thread = std::this_thread::get_id();
  const rex::u32 front =
      StateOf(runtime).GetAddressSpace()->Alloc(0x1000, 0x1000, rex::kernel::kSystemHeapPhysical);
  const rex::u32 buffer = c.Alloc(64 * 4);
  const rex::u32 fetch = c.Alloc(6 * 4);
  const rex::u32 front_pointer = c.Alloc(4);
  const rex::u32 format = c.Alloc(4);
  const rex::u32 color_space = c.Alloc(4);
  const rex::u32 width = c.Alloc(4);
  const rex::u32 height = c.Alloc(4);
  c.Store32(fetch + 4, front);
  c.Store32(fetch + 8, (64 - 1) | ((32 - 1) << 13));
  c.Store32(front_pointer, front);
  c.Store32(format, static_cast<rex::u32>(rex::xenos::TextureFormat::k_8_8_8_8));
  c.Store32(width, 64);
  c.Store32(height, 32);
  for (int frame = 0; frame < 2; ++frame) {
    c.Kernel("VdSwap", {buffer, fetch, 0, 0, 0, front_pointer, format, color_space, width, height});
  }
  ++rex::test::g_entry.finished;
}

const PPCFuncMapping kSwappingEntry[] = {{rex::test::kTitleEntry, EntrySwapsTwice}, {0, nullptr}};

/** Records each title frame it receives. */
class FrameModule final : public rex::Module, public rex::gpu::IFrameEvents {
 public:
  REX_MODULE_NAME(rex::ModuleName("frame_events"))
  REX_SERVES(rex::gpu::IFrameEvents)

  void OnTitleFrame(const rex::gpu::FrameInfo& frame) override {
    numbers.push_back(frame.number);
    threads.push_back(std::this_thread::get_id());
  }

  std::vector<rex::u64> numbers;
  std::vector<std::thread::id> threads;
};

/** Overrides only the unload of TitleEvents. */
class UnloadOnlyModule final : public rex::Module, public rex::kernel::TitleEvents {
 public:
  REX_MODULE_NAME(rex::ModuleName("unload_only"))
  REX_SERVES(rex::kernel::ITitleEvents)

  void OnTitleUnload(rex::kernel::TitleRuntime&, rex::kernel::TitleUnloadReason reason) override {
    g_events.push_back(
        std::format("unload_only unload {}", rex::kernel::GetTitleUnloadReasonName(reason)));
  }
};

class LaunchApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  LaunchApp() : ObjectApp("launch_test") { rex::test::WriteTitle(folder_.path / "game"); }

  std::function<void(LaunchApp&)> body;

  std::string audio_driver = "rexapu-count";

  rex::test::BodyFailure failure;

  /** Modules the app registers after the driver provider. */
  std::vector<rex::IModule*> modules;

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::vector<std::string>{})); }

  rex::Result<void> AddModule(rex::IModule& module) {
    rex::IModuleManager* manager = GetPrivateInterfaceFactory().Get<rex::IModuleManager>();
    REX_TRY_VOID(manager->Register(module));
    return manager->Load(module.GetName());
  }

  rex::IModuleManager& GetModules() {
    return *GetPrivateInterfaceFactory().Get<rex::IModuleManager>();
  }

  int Finish() {
    const int code = Shutdown();
    failure.Report();
    return code;
  }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    AddCountingModules(list, provider_);
    for (rex::IModule* module : modules) {
      list.push_back({.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "kernel.user_language", "0"));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                  (folder_.path / "game").string()));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexui-count"));
    REX_TRY_VOID(
        GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "rexhid-count"));
    REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, audio_driver));
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "rexgpu-count");
  }

  rex::Result<void> OnInit() override {
    try {
      if (body) {
        body(*this);
      }
    } catch (...) {
      failure.Capture();
      return rex::Err(rex::ErrorCategory::kRuntime, "the test body threw");
    }
    return rex::Ok();
  }

 private:
  rex::test::TempFolder folder_{"rex_title_launch_"};
  CountingProvider provider_;
};

struct Fixture {
  Fixture() {
    // The window opens through the fake UI, whose state another test may have left behind.
    static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
    rex::test::ReleaseTestMemory();
    g_counts.Reset();
    g_pads.clear();
    g_pad_revision = 1;
    rex::test::g_entry.Reset();
    rex::test::ResetTitleSettings();
    g_events.clear();
  }
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "launch attaches every system", "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kReturningEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    CHECK(g_counts.graphics_attach == 0);
    REQUIRE(title.Launch());
    CHECK(title.IsRunning());
    CHECK(g_counts.graphics_attach == 1);
    CHECK(WaitFor([] { return rex::test::g_entry.finished == 1; }));
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
    CHECK(g_counts.graphics_detach == 1);
    CHECK_FALSE(title.IsLoaded());
    CHECK_FALSE(title.IsRunning());
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "a language of 0 follows the host at launch", "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::test_ui::g_ui.locales = {{"da", "DK"}, {"ja", "JP"}};
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kReturningEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    CHECK(title.GetUserLanguage() == rex::kernel::XLanguage::kEnglish);
    REQUIRE(title.Launch());
    CHECK(title.GetUserLanguage() == rex::kernel::XLanguage::kJapanese);
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "unload ends a guest thread blocked in a wait", "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    REQUIRE(WaitFor([] { return rex::test::g_entry.entered == 1; }));
    UnloadWithin(title, 5s);
    CHECK(g_counts.graphics_detach == 1);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "a title launches again after unload with a waiting guest thread",
                     "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    for (int round = 1; round <= 2; ++round) {
      REQUIRE(title.Load());
      REQUIRE(title.Launch());
      REQUIRE(WaitFor([&] { return rex::test::g_entry.entered == round; }));
      UnloadWithin(title, 5s);
      CHECK(g_counts.graphics_attach == round);
      CHECK(g_counts.graphics_detach == round);
    }
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "unload ends a guest thread waiting on an event nobody signals",
                     "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kEventEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    rex::u32 first_handle = 0;
    for (int round = 1; round <= 2; ++round) {
      REQUIRE(title.Load());
      REQUIRE(title.Launch());
      REQUIRE(WaitFor(
          [&] { return rex::test::g_entry.entered == round && rex::test::g_entry.handle != 0; }));
      UnloadWithin(title, 5s);
      CHECK_FALSE(title.IsLoaded());
      if (round == 1) {
        first_handle = rex::test::g_entry.handle;
      } else {
        CHECK(rex::test::g_entry.handle == first_handle);
      }
      rex::test::g_entry.handle = 0;
    }
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "device change notification sent once", "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp& self) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kListeningEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    REQUIRE(WaitFor([] { return rex::test::g_entry.listening.load(); }));
    REQUIRE(WaitFor([] { return rex::test::g_entry.devices_changed >= 2; }));
    const int baseline = rex::test::g_entry.devices_changed;
    CHECK(baseline == 2);
    auto settles_at = [&self, baseline](int expected_changes) {
      const int expected = baseline + expected_changes;
      REQUIRE(WaitFor([&] {
        [[maybe_unused]] auto polled = self.GetInput().ReadPadState(0);
        return rex::test::g_entry.devices_changed == expected;
      }));
      CHECK(rex::test::g_entry.devices_changed == expected);
    };
    g_pads = {MakePad(1, 0)};
    ++g_pad_revision;
    settles_at(1);
    g_pads.clear();
    ++g_pad_revision;
    settles_at(2);
    UnloadWithin(title, 5s);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

namespace {
rex::u32 ReadSpeakerConfig(LaunchApp& app, rex::u32 expected_channels) {
  CHECK(app.GetAudio().GetOutputChannels() == expected_channels);
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(rex::test::kSpeakerEntry));
  rex::kernel::TitleRuntime title;
  rex::test::UseImage(title, title_code);
  REQUIRE(title.Load());
  REQUIRE(title.Launch());
  CHECK(StateOf(title).GetAPU() != nullptr);
  CHECK(WaitFor([] { return rex::test::g_entry.finished == 1; }));
  title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  return rex::test::g_entry.speaker_config;
}
}  // namespace

REX_TEST_CASE_METHOD(Fixture, "the speaker config is surround for a 6 channel device",
                     "[kernel][title]") {
  LaunchApp app;
  g_counts.audio_channels = 6;
  app.body = [](LaunchApp& launched) { CHECK(ReadSpeakerConfig(launched, 6) == 0x00010001); };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "the speaker config is analog surround for a stereo device",
                     "[kernel][title]") {
  LaunchApp app;
  g_counts.audio_channels = 2;
  app.body = [](LaunchApp& launched) { CHECK(ReadSpeakerConfig(launched, 2) == 0x00000001); };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "the speaker config is analog surround with no audio driver",
                     "[kernel][title]") {
  LaunchApp app;
  app.audio_driver = "none";
  app.body = [](LaunchApp& launched) { CHECK(ReadSpeakerConfig(launched, 2) == 0x00000001); };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

namespace {
std::atomic<rex::kernel::TitleRuntime*> g_terminating_title{nullptr};
std::atomic<int> g_silenced_in_notification{-1};

void RecordSilenceRoutine(PPCContext& ctx, rex::u8*) {
  rex::kernel::TitleRuntime* title = g_terminating_title.load();
  const rex::kernel::APU* apu = title ? StateOf(*title).GetAPU() : nullptr;
  g_silenced_in_notification = apu ? static_cast<int>(apu->IsSilenced()) : -1;
  ctx.r3.u64 = 0;
}
}  // namespace

REX_TEST_CASE_METHOD(Fixture,
                     "a terminating title is silenced before its terminate notifications run",
                     "[kernel][title]") {
  LaunchApp app;
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kSpeakerEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    REQUIRE(WaitFor([] { return rex::test::g_entry.finished == 1; }));
    rex::kernel::TitleState& state = StateOf(title);
    REQUIRE(state.GetAPU() != nullptr);
    CHECK_FALSE(state.GetAPU()->IsSilenced());
    const rex::u32 routine = state.GetFunctionDispatcher()->AllocateThunk(&RecordSilenceRoutine, 0);
    REQUIRE(routine != 0);
    const rex::u32 registration = state.GetAddressSpace()->Alloc(0x10);
    REQUIRE(registration != 0);
    auto* fields =
        state.GetAddressSpace()->TranslateVirtual<rex::kernel::X_EX_TITLE_TERMINATE_REGISTRATION*>(
            registration);
    fields->notification_routine = routine;
    fields->priority = 1;
    state.RegisterTitleTerminateNotification(registration);
    g_silenced_in_notification = -1;
    g_terminating_title = &title;
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
    g_terminating_title = nullptr;
    CHECK(g_silenced_in_notification == 1);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture,
                     "title event modules launch in start order and unload in reverse once the "
                     "guest threads stopped",
                     "[kernel][title]") {
  EventModule first("events_first");
  EventModule second("events_second");
  LaunchApp app;
  app.modules = {&first, &second};
  int running_at_launch = 0;
  app.body = [&](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    auto address =
        title.GetGuestMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
    REQUIRE(address.has_value());
    REQUIRE(title.GetGuestMemory().Store<be_u32>(*address, be_u32(0x12345678)).has_value());
    first.marker = *address;
    second.marker = *address;
    REQUIRE(title.Launch());
    REQUIRE(WaitFor([] { return rex::test::g_entry.entered == 1; }));
    running_at_launch = CountRunningGuestThreads(title);
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events == std::vector<std::string>{"events_first launch", "events_second launch",
                                             "events_second unload title_exit",
                                             "events_first unload title_exit",
                                             "events_second shutdown", "events_first shutdown"});
  CHECK(running_at_launch > 0);
  for (const EventModule* module : {&first, &second}) {
    CHECK(module->launch_runtime);
    CHECK(module->unload_runtime);
    CHECK(module->running_guest_threads == 0);
    CHECK(module->marker_value == 0x12345678);
  }
}

REX_TEST_CASE_METHOD(Fixture,
                     "a module that fails the title launch stops it and only the modules before "
                     "it unload",
                     "[kernel][title]") {
  EventModule first("events_first");
  EventModule second("events_second");
  EventModule third("events_third");
  second.fail_launch = true;
  LaunchApp app;
  app.modules = {&first, &second, &third};
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    auto stopped = title.OnTitleStopped([] { g_events.emplace_back("stopped"); });
    const auto launched = title.Launch();
    REQUIRE_FALSE(launched);
    CHECK(launched.error().message ==
          "a module failed the title launch, module 'events_second' refused the launch");
    CHECK_FALSE(title.IsLoaded());
    CHECK(rex::test::g_entry.entered == 0);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events == std::vector<std::string>{"events_first launch", "events_second launch",
                                             "events_first unload launch_failed", "stopped",
                                             "events_third shutdown", "events_second shutdown",
                                             "events_first shutdown"});
}

REX_TEST_CASE_METHOD(Fixture,
                     "a launch that fails after the modules launched unloads every module with "
                     "launch failed",
                     "[kernel][title]") {
  EventModule first("events_first");
  EventModule second("events_second");
  LaunchApp app;
  app.modules = {&first, &second};
  app.body = [](LaunchApp&) {
    REQUIRE(rex::kernel::GetTitlePaths().entry.Set(""));
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    const auto launched = title.Launch();
    REQUIRE_FALSE(launched);
    CHECK(launched.error().message == "the title's main thread could not be created");
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events == std::vector<std::string>{"events_first launch", "events_second launch",
                                             "events_second unload launch_failed",
                                             "events_first unload launch_failed",
                                             "events_second shutdown", "events_first shutdown"});
}

REX_TEST_CASE_METHOD(Fixture, "a Load and Unload without a launch send no title event",
                     "[kernel][title]") {
  EventModule events("events_load");
  LaunchApp app;
  app.modules = {&events};
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events == std::vector<std::string>{"events_load shutdown"});
}

REX_TEST_CASE_METHOD(Fixture,
                     "a module that derives TitleEvents and overrides only the unload gets it",
                     "[kernel][title]") {
  UnloadOnlyModule events;
  LaunchApp app;
  app.modules = {&events};
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events == std::vector<std::string>{"unload_only unload title_exit"});
}

REX_TEST_CASE_METHOD(Fixture, "a module loaded while a title runs gets the launch of that title",
                     "[kernel][title]") {
  EventModule late("events_late");
  LaunchApp app;
  app.body = [&late](LaunchApp& self) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    REQUIRE(self.AddModule(late));
    CHECK(g_events == std::vector<std::string>{"events_late launch"});
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events == std::vector<std::string>{"events_late launch", "events_late unload title_exit",
                                             "events_late launch", "events_late unload title_exit",
                                             "events_late shutdown"});
}

REX_TEST_CASE_METHOD(Fixture,
                     "a module unloaded while a title runs gets the unload with module unload",
                     "[kernel][title]") {
  EventModule late("events_late");
  LaunchApp app;
  app.body = [&late](LaunchApp& self) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    REQUIRE(self.AddModule(late));
    rex::IModuleManager* modules = &self.GetModules();
    REQUIRE(modules->Unload(late.GetName()));
    CHECK(g_events == std::vector<std::string>{"events_late launch",
                                               "events_late unload module_unload",
                                               "events_late shutdown"});
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events.size() == 3);
}

REX_TEST_CASE_METHOD(Fixture, "the code of the loaded title does not unload", "[kernel][title]") {
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  LaunchApp app;
  app.body = [&title_code](LaunchApp& self) {
    REQUIRE(self.AddModule(title_code));
    rex::IModuleManager* modules = &self.GetModules();
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    const auto refused = modules->Unload(title_code.GetName());
    REQUIRE_FALSE(refused);
    CHECK(refused.error().message.find("code of the loaded title") != std::string::npos);
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
    CHECK(modules->Unload(title_code.GetName()));
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "no module unloads while a title launches", "[kernel][title]") {
  EventModule first("events_first");
  EventModule late("events_late");
  LaunchApp app;
  app.modules = {&first};
  std::string refused;
  app.body = [&](LaunchApp& self) {
    REQUIRE(self.AddModule(late));
    rex::IModuleManager* modules = &self.GetModules();
    first.on_launch = [&] {
      const auto unloaded = modules->Unload(late.GetName());
      refused = unloaded ? std::string("unloaded") : unloaded.error().message;
    };
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(refused.find("while a title launches or unloads") != std::string::npos);
}

REX_TEST_CASE_METHOD(Fixture,
                     "a module that unloads the title from its unload leaves each module one "
                     "unload with memory mapped",
                     "[kernel][title]") {
  EventModule first("events_first");
  EventModule second("events_second");
  EventModule third("events_third");
  second.unload_again = true;
  LaunchApp app;
  app.modules = {&first, &second, &third};
  app.body = [&](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    auto address =
        title.GetGuestMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
    REQUIRE(address.has_value());
    REQUIRE(title.GetGuestMemory().Store<be_u32>(*address, be_u32(0x12345678)).has_value());
    for (EventModule* module : {&first, &second, &third}) {
      module->marker = *address;
    }
    auto stopped = title.OnTitleStopped([] { g_events.emplace_back("stopped"); });
    REQUIRE(title.Launch());
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
    CHECK_FALSE(title.IsLoaded());
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events == std::vector<std::string>{
                        "events_first launch", "events_second launch", "events_third launch",
                        "events_third unload title_exit", "events_second unload title_exit",
                        "events_first unload title_exit", "stopped", "events_third shutdown",
                        "events_second shutdown", "events_first shutdown"});
  for (const EventModule* module : {&first, &second, &third}) {
    CHECK(module->unload_runtime);
    CHECK(module->marker_value == 0x12345678);
  }
}

REX_TEST_CASE_METHOD(Fixture,
                     "a launched title unloads with reload before the modules shut down when the "
                     "app reloads",
                     "[kernel][title]") {
  EventModule events("events_reload");
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  rex::kernel::TitleRuntime title;
  {
    LaunchApp app;
    app.modules = {&events};
    app.body = [&](LaunchApp&) {
      rex::test::UseImage(title, title_code);
      REQUIRE(title.Load());
      REQUIRE(title.Launch());
      REQUIRE(WaitFor([] { return rex::test::g_entry.entered == 1; }));
    };
    REQUIRE(app.Start());
    rex::app::RequestReload();
    CHECK(app.Finish() == 0);
  }
  CHECK_FALSE(title.IsLoaded());
  CHECK(g_events == std::vector<std::string>{"events_reload launch", "events_reload unload reload",
                                             "events_reload shutdown"});
}

REX_TEST_CASE_METHOD(Fixture,
                     "a launched title unloads with app stop before the modules shut down when the "
                     "app stops",
                     "[kernel][title]") {
  EventModule events("events_stop");
  rex::kernel::RecompiledModule title_code("test_code",
                                           rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  rex::kernel::TitleRuntime title;
  {
    LaunchApp app;
    app.modules = {&events};
    app.body = [&](LaunchApp&) {
      rex::test::UseImage(title, title_code);
      REQUIRE(title.Load());
      REQUIRE(title.Launch());
      REQUIRE(WaitFor([] { return rex::test::g_entry.entered == 1; }));
    };
    REQUIRE(app.Start());
    CHECK(app.Finish() == 0);
  }
  CHECK_FALSE(title.IsLoaded());
  CHECK(g_events == std::vector<std::string>{"events_stop launch", "events_stop unload app_stop",
                                             "events_stop shutdown"});
}

REX_TEST_CASE_METHOD(Fixture, "an app that stops or reloads with no title sends no title event",
                     "[kernel][title]") {
  EventModule events("events_none");
  for (const bool reload : {true, false}) {
    INFO(reload);
    static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
    g_events.clear();
    LaunchApp app;
    app.modules = {&events};
    REQUIRE(app.Start());
    if (reload) {
      rex::app::RequestReload();
    }
    CHECK(app.Finish() == 0);
    CHECK(g_events == std::vector<std::string>{"events_none shutdown"});
  }
}

REX_TEST_CASE_METHOD(Fixture, "title event modules launch before the title's main thread starts",
                     "[kernel][title]") {
  EventModule events("events_first");
  LaunchApp app;
  app.modules = {&events};
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    CHECK(WaitFor([] { return rex::test::g_entry.entered == 1; }));
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(events.entered_at_launch == 0);
  CHECK(g_events == std::vector<std::string>{"events_first launch",
                                             "events_first unload title_exit",
                                             "events_first shutdown"});
}

REX_TEST_CASE_METHOD(Fixture,
                     "a module that unloads the title from its launch ends the launch and only "
                     "the modules before it unload",
                     "[kernel][title]") {
  EventModule first("events_first");
  EventModule second("events_second");
  EventModule third("events_third");
  second.unload_in_launch = true;
  LaunchApp app;
  app.modules = {&first, &second, &third};
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    auto stopped = title.OnTitleStopped([] { g_events.emplace_back("stopped"); });
    const auto launched = title.Launch();
    REQUIRE_FALSE(launched);
    CHECK(launched.error().message == "the title was unloaded during the launch");
    CHECK_FALSE(title.IsLoaded());
    CHECK_FALSE(title.IsRunning());
    CHECK(rex::test::g_entry.entered == 0);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(g_events == std::vector<std::string>{"events_first launch", "events_second launch",
                                             "events_first unload title_exit", "stopped",
                                             "events_third shutdown", "events_second shutdown",
                                             "events_first shutdown"});
}

REX_TEST_CASE_METHOD(Fixture,
                     "a launch from a module's title launch or unload fails and changes nothing",
                     "[kernel][title]") {
  EventModule first("events_first");
  EventModule second("events_second");
  first.launch_again = true;
  second.launch_again = true;
  LaunchApp app;
  app.modules = {&first, &second};
  app.body = [](LaunchApp&) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    CHECK(title.IsRunning());
    REQUIRE(WaitFor([] { return rex::test::g_entry.entered == 1; }));
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
    CHECK_FALSE(title.IsLoaded());
    CHECK_FALSE(title.IsRunning());
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
  CHECK(rex::test::g_entry.entered == 1);
  CHECK(g_events == std::vector<std::string>{"events_first launch", "events_second launch",
                                             "events_second unload title_exit",
                                             "events_first unload title_exit",
                                             "events_second shutdown", "events_first shutdown"});
  for (const EventModule* module : {&first, &second}) {
    CHECK(module->launch_again_errors ==
          std::vector<std::string>{"the title is launching or unloading",
                                   "the title is launching or unloading"});
  }
}

REX_TEST_CASE_METHOD(Fixture, "a module that loads during a title gets its frames until it unloads",
                     "[kernel][title]") {
  FrameModule frames;
  LaunchApp app;
  app.body = [&](LaunchApp& self) {
    rex::kernel::RecompiledModule title_code("test_code",
                                             rex::test::MakeTitleImage(rex::test::kDelayingEntry));
    rex::kernel::TitleRuntime title;
    rex::test::UseImage(title, title_code);
    REQUIRE(title.Load());
    REQUIRE(title.Launch());
    self.GetGraphics().EndTitleFrame();
    REQUIRE(self.AddModule(frames));
    self.GetGraphics().EndTitleFrame();
    CHECK(frames.numbers == std::vector<rex::u64>{2});
    rex::IModuleManager* modules = &self.GetModules();
    REQUIRE(modules->Unload(frames.GetName()));
    self.GetGraphics().EndTitleFrame();
    CHECK(frames.numbers.size() == 1);
    title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "a title frame reaches a module once for each VdSwap",
                     "[kernel][title]") {
  FrameModule frames;
  LaunchApp app;
  app.modules = {&frames};
  app.body = [&](LaunchApp& self) {
    for (int launch = 0; launch < 2; ++launch) {
      CAPTURE(launch);
      rex::test::g_entry.Reset();
      frames.numbers.clear();
      frames.threads.clear();
      rex::kernel::RecompiledModule title_code("test_code",
                                               rex::test::MakeTitleImage(kSwappingEntry));
      rex::kernel::TitleRuntime title;
      rex::test::UseImage(title, title_code);
      REQUIRE(title.Load());
      REQUIRE(title.Launch());
      REQUIRE(WaitFor([] { return rex::test::g_entry.finished == 1; }));
      title.Unload(rex::kernel::TitleUnloadReason::kTitleExit);
      CHECK(frames.numbers == std::vector<rex::u64>{1, 2});
      CHECK(frames.threads == std::vector<std::thread::id>{g_swap_thread, g_swap_thread});
      self.GetGraphics().EndTitleFrame();
      CHECK(frames.numbers.size() == 2);
    }
  };
  REQUIRE(app.Start());
  CHECK(app.Finish() == 0);
}
