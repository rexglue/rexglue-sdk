/**
 * @file        tests/unit/ui/title_app_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "object_app.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <chrono>
#include <filesystem>
#include <format>
#include <iterator>
#include <array>
#include <fstream>
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rex/app/app.h>
#include <rex/path_settings.h>
#include <rex/cli.h>
#include <rex/logging/logger.h>
#include <rex/platform/thread.h>
#include <rex/app_info.h>
#include <rex/platform/sync.h>
#include <rex/apu/audio_system.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/gpu/graphics_system.h>
#include <rex/hid/input_system.h>
#include <rex/overlay_renderer.h>
#include <rex/ui/ui_system.h>
#include <rex/app/title_app.h>
#include <rex/kernel/title_exit.h>
#include <rex/kernel/title_runtime.h>
#include <rex/module.h>
#include <rex/platform/process.h>
#include <rex/string/path.h>
#include <rex/ui/ui_system_impl.h>

#include "app/lifecycle.h"
#include "kernel/title_entries.h"
#include "kernel/title_fakes.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "kernel/settings_access.h"
#include "kernel/title_state.h"
#include "temp_folder.h"
#include "ui/ui_harness.h"

namespace {

using rex::test_ui::g_ui;

std::atomic<rex::i32> g_overlays_constructed{0};
std::atomic<rex::i32> g_overlays_destroyed{0};
std::atomic<rex::i32> g_dialogs_destroyed{0};

class TestOverlay final : public rex::ui::DialogBase {
 public:
  TestOverlay() { ++g_overlays_constructed; }
  ~TestOverlay() override { ++g_overlays_destroyed; }

  bool Draw(ImGuiIO&) override { return true; }
};

std::unique_ptr<rex::ui::IDialog> CreateTestOverlay(rex::ui::IUISystem&) {
  return std::make_unique<TestOverlay>();
}

constexpr rex::ui::OverlayConfig kTestOverlays[] = {
    {"test", {rex::VirtualKey::kF9, rex::KeyModifiers::kCtrl}, &CreateTestOverlay},
};

class CountedDialog final : public rex::ui::DialogBase {
 public:
  ~CountedDialog() override { ++g_dialogs_destroyed; }

  bool Draw(ImGuiIO&) override { return true; }
};

class FooApp : private rex::test::CodeHolder, public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  explicit FooApp(bool display = true, const rex::ppc::PPCImage& image = {})
      : CodeHolder(image), ObjectApp("foo", GetCode()), display_(display) {
    rex::test::ResetTitleSettings();
    static_cast<rex::test_ui::FakeUIData&>(g_ui) = rex::test_ui::FakeUIData{};
    g_ui.has_display = display;
  }

  std::filesystem::path game_root;

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    list.push_back({.name = provider_.GetName(), .is_required = true, .compiled_in = &provider_});
    list.push_back({.name = rex::ModuleName("rexui-fake")});
    return list;
  }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, ""));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                  rex::string::PathToUTF8(game_root)));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle,
                                                      display_ ? "rexui-fake" : "none"));
    REX_TRY_VOID(GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
    REX_TRY_VOID(GetGraphics().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
    return rex::Ok();
  }

 private:
  bool display_;
  rex::test_ui::FakeUIProvider provider_;
};

bool Open(FooApp& app) {
  auto initialized = app.Init(rex::CLIArgList::Parse(std::span<const std::string>{}));
  if (!initialized) {
    WARN("Init failed: " << initialized.error().message);
    return false;
  }
  return true;
}

rex::ui::PromptConfig TestPrompt() {
  return {.title = "Test", .body = "Body"};
}

bool PumpUntil(FooApp& app, const std::function<bool()>& ready) {
  for (rex::i32 frame = 0; frame < 500 && !ready(); ++frame) {
    app.RunFrame();
  }
  return ready();
}

}  // namespace

REX_TEST_CASE("A title window opens and Shutdown closes it", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  CHECK(app.GetUI().HasWindow());
  CHECK(g_ui.window_open);
  REQUIRE(app.Shutdown() == 0);
  CHECK_FALSE(g_ui.window_open);
}

REX_TEST_CASE("LaunchTitle without a game directory fails", "[ui][title_app]") {
  const rex::u64 before = rex::platform::detail::GetThreadCount();
  {
    FooApp app;
    REQUIRE(Open(app));
    REQUIRE_FALSE(app.LaunchTitle());
    REQUIRE(app.Shutdown() == 1);
  }
  REQUIRE(rex::platform::detail::GetThreadCount() == before);
}

class RestartFooApp final : public FooApp {
 public:
  void Restart() { RestartTitle(); }
};

REX_TEST_CASE("A failed RestartTitle ends the run with 1", "[ui][title_app]") {
  RestartFooApp app;
  REQUIRE(Open(app));
  app.Restart();
  REQUIRE(app.Shutdown() == 1);
}

class ExitFooApp final : public FooApp {
 public:
  ExitFooApp() : FooApp(false) {}
  void Exit(rex::kernel::TitleExitReason reason) { OnTitleExit(reason); }
};

REX_TEST_CASE("A headless title exit ends the run with a code for its reason", "[ui][title_app]") {
  const std::pair<rex::kernel::TitleExitReason, int> cases[] = {
      {rex::kernel::TitleExitReason::kNormalExit, 0},
      {rex::kernel::TitleExitReason::kHardExit, 0},
      {rex::kernel::TitleExitReason::kTitleDataError, 1},
      {rex::kernel::TitleExitReason::kBugCheck, 1},
  };
  for (const auto& [reason, code] : cases) {
    ExitFooApp app;
    REQUIRE(Open(app));
    app.Exit(reason);
    CHECK(app.Shutdown() == code);
  }
}

REX_TEST_CASE("LaunchTitle finds an entrypoint whose file name differs in case",
              "[ui][title_app]") {
  const rex::test::TempFolder folder("rexglue_title_app_case_test_");
  const std::filesystem::path& root = folder.path;
  { std::ofstream(root / "DEFAULT.XEX", std::ios::binary) << "not an xex"; }
  const rex::ppc::PPCImage image = {
      .code_base = 0x82000000,
      .code_size = 0x1000,
      .image_base = 0x82000000,
      .image_size = 0x10000,
      .func_mappings = nullptr,
  };
  FooApp app(true, image);
  app.game_root = root;
  REQUIRE(Open(app));
  auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message.find("was not found") == std::string::npos);
  app.Shutdown();
}

REX_TEST_CASE("A prompt pending on a guest thread completes cancelled when Stop runs",
              "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  const std::chrono::milliseconds timeout(
      rex::kernel::GetRuntimeSettings().terminate_timeout_ms.Get());
  const auto ui_thread = std::this_thread::get_id();
  std::atomic<bool> completed{false};
  std::atomic<bool> cancelled{false};
  std::atomic<bool> on_ui{false};
  rex::platform::Fence fence;
  std::jthread app_thread([&] {
    app.GetUI().ShowPrompt(TestPrompt(), [&](const rex::ui::PromptResult& result) {
      cancelled = result.canceled;
      on_ui = std::this_thread::get_id() == ui_thread;
      completed = true;
      fence.Signal();
    });
    fence.Wait();
  });
  REQUIRE(PumpUntil(app, [&] { return app.GetUI().HasDialogs(); }));
  const auto start = std::chrono::steady_clock::now();
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(std::chrono::steady_clock::now() - start < timeout);
  app_thread.join();
  REQUIRE(completed);
  REQUIRE(cancelled);
  REQUIRE(on_ui);
}

REX_TEST_CASE("Prompt after Shutdown completes cancelled at once", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  rex::ui::IUISystem& ui = app.GetUI();
  REQUIRE(app.Shutdown() == 0);
  std::atomic<bool> completed{false};
  std::atomic<bool> cancelled{false};
  std::jthread worker([&] {
    ui.ShowPrompt(TestPrompt(), [&](const rex::ui::PromptResult& result) {
      cancelled = result.canceled;
      completed = true;
    });
  });
  worker.join();
  REQUIRE(completed);
  REQUIRE(cancelled);
  REQUIRE_FALSE(ui.HasDialogs());
}

REX_TEST_CASE("Stop destroys the prompts before the window closes", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  rex::ui::IUISystem& ui = app.GetUI();
  std::atomic<bool> completed{false};
  bool window_open_at_completion = false;
  ui.ShowPrompt(TestPrompt(), [&](const rex::ui::PromptResult&) {
    window_open_at_completion = g_ui.window_open;
    completed = true;
  });
  REQUIRE(PumpUntil(app, [&] { return ui.HasDialogs(); }));
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(completed);
  CHECK(window_open_at_completion);
  CHECK_FALSE(ui.HasDialogs());
}

REX_TEST_CASE("Closing the window leaves a dialog its owner holds to the owner",
              "[ui][title_app]") {
  g_dialogs_destroyed = 0;
  FooApp app;
  REQUIRE(Open(app));
  auto owned = std::make_unique<CountedDialog>();
  auto owned_guard = app.GetUI().AddDialog(*owned);
  REQUIRE(app.GetUI().HasDialogs());
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(g_dialogs_destroyed == 0);
  owned.reset();
  REQUIRE(g_dialogs_destroyed == 1);
}

REX_TEST_CASE("Overlays toggle without destroying and die with the app", "[ui][title_app]") {
  g_overlays_constructed = 0;
  g_overlays_destroyed = 0;
  FooApp app;
  REQUIRE(Open(app));
  auto added = app.GetUI().AddOverlays(kTestOverlays);
  REQUIRE(added);
  app.GetUI().ToggleOverlay("test");
  CHECK(app.GetUI().IsAnyOverlayVisible());
  app.GetUI().ToggleOverlay("test");
  CHECK_FALSE(app.GetUI().IsAnyOverlayVisible());
  REQUIRE(g_overlays_constructed == 1);
  REQUIRE(g_overlays_destroyed == 0);
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(g_overlays_destroyed == 1);
}

REX_TEST_CASE("releasing the guard of AddOverlays removes the overlays", "[ui][title_app]") {
  g_overlays_constructed = 0;
  g_overlays_destroyed = 0;
  FooApp app;
  REQUIRE(Open(app));
  {
    auto added = app.GetUI().AddOverlays(kTestOverlays);
    REQUIRE(added);
    CHECK_FALSE(app.GetUI().AddOverlays(kTestOverlays));
    app.GetUI().ToggleOverlay("test");
    CHECK(app.GetUI().IsAnyOverlayVisible());
  }
  CHECK(g_overlays_destroyed == 1);
  CHECK_FALSE(app.GetUI().IsAnyOverlayVisible());
  CHECK_FALSE(app.GetUI().GetOverlay("test"));
  CHECK(app.GetUI().AddOverlays(kTestOverlays));
  REQUIRE(app.Shutdown() == 0);
}

REX_TEST_CASE("RequestShutdown before Run ends Run at once", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  rex::app::RequestShutdown(4);
  app.Run();
  REQUIRE(app.Shutdown() == 4);
}

REX_TEST_CASE("A shutdown requested during Init skips the title", "[ui][title_app]") {
  FooApp app;
  REQUIRE(Open(app));
  rex::app::RequestShutdown(6);
  REQUIRE(app.LaunchTitle());
  app.Run();
  REQUIRE(app.Shutdown() == 6);
}

REX_TEST_CASE(
    "A title app with no UI requirement and no display runs headless and Shutdown returns 0",
    "[ui][title_app][headless]") {
  FooApp app(false);
  REQUIRE(Open(app));
  REQUIRE_FALSE(app.GetUI().HasWindow());
  bool cancelled = false;
  app.GetUI().ShowPrompt(TestPrompt(),
                         [&](const rex::ui::PromptResult& result) { cancelled = result.canceled; });
  REQUIRE(cancelled);
  REQUIRE(app.RunFrame());
  rex::app::RequestShutdown(0);
  REQUIRE_FALSE(app.RunFrame());
  REQUIRE(app.Shutdown() == 0);
}

namespace {

using namespace std::chrono_literals;

class Watchdog {
 public:
  explicit Watchdog(std::chrono::seconds limit)
      : thread_([limit](const std::stop_token& stop) {
          std::mutex mutex;
          std::condition_variable_any wake;
          std::unique_lock lock(mutex);
          if (!wake.wait_for(lock, stop, limit, [] { return false; }) && !stop.stop_requested()) {
            std::fputs("the title app did not end in time\n", stderr);
            std::abort();
          }
        }) {}

 private:
  std::jthread thread_;
};

}  // namespace

namespace {

/** Joins a thread that draws overlays from OnTitleUnload, where the UI thread serves no posts. */
class DrawingFooApp final : public FooApp {
 public:
  DrawingFooApp(const rex::ppc::PPCImage& image) : FooApp(true, image) {}

  void Restart() { RestartTitle(); }
  bool ServeUI() {
    return GetPrivateInterfaceFactory().Get<rex::ui::IUISystemImpl>()->RunTasks(
        std::chrono::milliseconds(2));
  }
  std::atomic<bool> stop{false};
  std::atomic<bool> finished{false};
  bool joined_in_time = false;

 protected:
  void OnTitleUnload(rex::kernel::TitleRuntime&) override {
    stop = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    joined_in_time = finished.load();
    while (!finished.load() && ServeUI()) {}
  }
};

struct CountingOverlayRenderer final : rex::IOverlayRenderer {
  void RenderOverlays(ImDrawData&) override { ++frames; }
  std::atomic<int> frames{0};
};

}  // namespace

REX_TEST_CASE("UnloadTitle finishes while a thread draws overlays and waits on the UI thread",
              "[ui][title_app]") {
  rex::test::g_entry.Reset();
  const rex::test::TempFolder folder("rex_title_app_draw_");
  rex::test::WriteTitle(folder.path);
  DrawingFooApp app(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  app.game_root = folder.path;
  REQUIRE(Open(app));
  Watchdog watchdog(std::chrono::seconds(30));
  REQUIRE(app.LaunchTitle());
  {
    // A dialog the test holds survives CancelPrompts, so DrawOverlays has a frame to build.
    CountedDialog dialog;
    const rex::ScopeGuard added = app.GetUI().AddDialog(dialog);
    REQUIRE(app.GetUI().HasDialogs());
    std::thread drawer([&] {
      CountingOverlayRenderer renderer;
      while (!app.stop.load()) {
        app.GetUI().DrawOverlays(renderer);
      }
      app.finished = true;
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    app.Restart();
    while (!app.finished.load() && app.ServeUI()) {}
    drawer.join();
    CHECK(app.joined_in_time);
    CountingOverlayRenderer after;
    app.GetUI().DrawOverlays(after);
    CHECK(after.frames == 1);
  }
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A title that exits on its own ends Run and unloads on the UI thread",
              "[ui][title_app]") {
  rex::test::g_entry.Reset();
  const rex::test::TempFolder folder("rex_title_app_exit_");
  rex::test::WriteTitle(folder.path);
  FooApp app(false, rex::test::MakeTitleImage(rex::test::kReturningEntry));
  app.game_root = folder.path;
  REQUIRE(Open(app));
  Watchdog watchdog(10s);
  REQUIRE(app.LaunchTitle());
  app.Run();
  CHECK(rex::test::g_entry.finished == 1);
  CHECK(app.Shutdown() == 0);
}

namespace {

class CountingExitApp final : public FooApp {
 public:
  explicit CountingExitApp(const rex::ppc::PPCImage& image) : FooApp(false, image) {}

  void Restart() { RestartTitle(); }
  std::atomic<int> exits{0};

 protected:
  void OnTitleExit(rex::kernel::TitleExitReason) override {
    // TitleApp::OnTitleExit ignores an exit while the title unloads.
    if (GetPhase() == rex::app::AppPhase::kTitleRunning) {
      ++exits;
    }
  }
};

/** Waits until the exit of the running title is reported, and until its callback returns. */
bool WaitForExitPost(CountingExitApp& app) {
  rex::kernel::TitleRuntime& runtime = app.GetTitleRuntime();
  if (!rex::test::WaitFor([&] { return !rex::kernel::StateOf(runtime).IsTitleLaunched(); })) {
    return false;
  }
  // Registering a callback waits for the one in progress to queue the exit.
  auto barrier = runtime.OnTitleExit([](rex::kernel::TitleExitReason) {});
  return true;
}

}  // namespace

REX_TEST_CASE("A title exit queued before a restart does not reach the new launch",
              "[ui][title_app]") {
  rex::test::g_entry.Reset();
  const rex::test::TempFolder folder("rex_title_app_stale_exit_");
  rex::test::WriteTitle(folder.path);
  CountingExitApp app(rex::test::MakeTitleImage(rex::test::kReturningEntry));
  app.game_root = folder.path;
  REQUIRE(Open(app));
  Watchdog watchdog(20s);
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.finished == 1; }));
  REQUIRE(WaitForExitPost(app));
  app.Restart();
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.finished == 2; }));
  REQUIRE(WaitForExitPost(app));
  for (rex::i32 frame = 0; frame < 20; ++frame) {
    app.RunFrame();
  }
  CHECK(app.exits == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A shutdown request from another thread unloads a title blocked in a wait",
              "[ui][title_app]") {
  rex::test::g_entry.Reset();
  const rex::test::TempFolder folder("rex_title_app_request_");
  rex::test::WriteTitle(folder.path);
  FooApp app(false, rex::test::MakeTitleImage(rex::test::kEventEntry));
  app.game_root = folder.path;
  REQUIRE(Open(app));
  Watchdog watchdog(10s);
  REQUIRE(app.LaunchTitle());
  std::jthread requester([] {
    while (rex::test::g_entry.handle == 0) {
      std::this_thread::sleep_for(1ms);
    }
    rex::app::RequestShutdown(0);
  });
  app.Run();
  CHECK(app.Shutdown() == 0);
}

namespace {

std::vector<std::string> g_steps;

class StepApp : public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  explicit StepApp(rex::kernel::RecompiledModule& code) : ObjectApp("title_steps", code) {
    rex::test::WriteTitle(folder_.path / "game");
  }

  rex::Result<void> Start() { return Init(rex::CLIArgList::Parse(std::span<const std::string>{})); }

  /** What the game folder holds, a readable executable, one that cannot be read, or none. */
  enum class Game : rex::u8 { kReadable, kUnreadable, kMissing };

  StepApp(std::span<rex::kernel::RecompiledModule* const> variants,
          const std::array<rex::u8, 0x14>& digest, Game game = Game::kReadable)
      : ObjectApp("title_steps", variants) {
    if (game == Game::kReadable) {
      rex::test::WriteTitle(folder_.path / "game", digest);
    } else if (game == Game::kUnreadable) {
      std::filesystem::create_directories(folder_.path / "game");
      std::ofstream(folder_.path / "game" / "default.xex") << "not an executable";
    } else {
      std::filesystem::create_directories(folder_.path / "game");
    }
  }

  std::filesystem::path GetGameRoot() const { return folder_.path / "game"; }

  void Restart() { RestartTitle(); }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    rex::test::AddCountingModules(list, provider_);
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    g_steps.push_back("configure");
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "kernel.user_language", "0"));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "title.game_root",
                                  (folder_.path / "game").string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "app.user_root",
                                  (folder_.path / "user").string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "app.cache_root",
                                  (folder_.path / "cache").string()));
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle,
                                                 (folder_.path / "title_steps.toml").string()));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexui-count"));
    REX_TRY_VOID(
        GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "rexhid-count"));
    REX_TRY_VOID(
        GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexapu-count"));
    return settings.SetText(rex::SettingLayer::kTitle, "gpu.driver", "rexgpu-count");
  }

  rex::Result<void> OnInit() override {
    g_steps.push_back("init");
    return rex::Ok();
  }

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    g_steps.push_back(title.IsLoaded() && !title.IsRunning() ? "launch" : "launch out of order");
    return rex::Ok();
  }

  void OnRun() override {
    g_steps.push_back("run");
    rex::app::TitleApp::OnRun();
  }

  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
    g_steps.push_back(title.IsLoaded() && rex::test::g_counts.graphics_attach >
                                              rex::test::g_counts.graphics_detach
                          ? "unload"
                          : "unload out of order");
  }

  void OnShutdown() override { g_steps.push_back("shutdown"); }

 private:
  rex::test::TempFolder folder_{"rex_title_steps_"};
  rex::test::CountingProvider provider_;
};

struct StepFixture {
  StepFixture() {
    g_steps.clear();
    rex::test::g_counts.Reset();
    rex::test::g_entry.Reset();
    rex::test::ResetTitleSettings();
    static_cast<rex::test_ui::FakeUIData&>(g_ui) = rex::test_ui::FakeUIData{};
  }
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "title app runs its steps in order", "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  CHECK(app.GetPhase() == rex::app::AppPhase::kTitleRunning);
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  rex::app::RequestShutdown(0);
  app.Run();
  CHECK(app.Shutdown() == 0);
  CHECK(g_steps ==
        std::vector<std::string>{"configure", "init", "launch", "run", "unload", "shutdown"});
  CHECK(rex::test::g_counts.graphics_attach == 1);
  CHECK(rex::test::g_counts.graphics_detach == 1);
}

REX_TEST_CASE_METHOD(StepFixture, "restart relaunches in process", "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.Restart();
  CHECK(app.GetPhase() == rex::app::AppPhase::kTitleRunning);
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 2; }));
  CHECK(rex::test::g_counts.graphics_detach == 1);
  CHECK(rex::test::g_counts.graphics_attach == 2);
  CHECK(std::ranges::count(g_steps, "unload") == 1);
  CHECK(app.GetTitleRuntime().IsRunning());
  CHECK(app.Shutdown() == 0);
  CHECK(std::ranges::count(g_steps, "unload") == 2);
  CHECK(rex::test::g_counts.graphics_detach == 2);
}

REX_TEST_CASE_METHOD(StepFixture, "RequestTitleRestart from another thread restarts the title once",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  bool first = false;
  bool second = true;
  std::thread requester([&] {
    first = rex::app::RequestTitleRestart();
    second = rex::app::RequestTitleRestart();
  });
  requester.join();
  CHECK(first);
  CHECK_FALSE(second);
  CHECK(rex::test::g_counts.graphics_attach == 1);
  for (int frame = 0; frame < 200 && rex::test::g_counts.graphics_attach < 2; ++frame) {
    app.RunFrame();
  }
  for (int frame = 0; frame < 10; ++frame) {
    app.RunFrame();
  }
  CHECK(rex::test::g_counts.graphics_attach == 2);
  CHECK(rex::test::g_counts.graphics_detach == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "RequestTitleRestart after a restart ran queues another",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  for (rex::i32 round = 1; round <= 2; ++round) {
    REQUIRE(rex::app::RequestTitleRestart());
    for (int frame = 0; frame < 200 && rex::test::g_counts.graphics_attach < round + 1; ++frame) {
      app.RunFrame();
    }
    CHECK(rex::test::g_counts.graphics_attach == round + 1);
  }
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "RequestTitleRestart after shutdown was requested does nothing",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  rex::app::RequestShutdown(0);
  CHECK_FALSE(rex::app::RequestTitleRestart());
  CHECK(app.Shutdown() == 0);
  CHECK(rex::test::g_counts.graphics_attach == 1);
}

REX_TEST_CASE_METHOD(StepFixture, "RequestTitleRestart with no running title app does nothing",
                     "[ui][title_app]") {
  CHECK_FALSE(rex::app::RequestTitleRestart());
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  CHECK_FALSE(rex::app::RequestTitleRestart());
  CHECK(app.Shutdown() == 0);
  CHECK_FALSE(rex::app::RequestTitleRestart());
}

REX_TEST_CASE("RequestTitleRestart after a failed LaunchTitle does nothing", "[ui][title_app]") {
  {
    FooApp app;
    REQUIRE(Open(app));
    REQUIRE_FALSE(app.LaunchTitle());
    CHECK_FALSE(rex::app::RequestTitleRestart());
    CHECK(app.Shutdown() == 1);
  }
  CHECK_FALSE(rex::app::RequestTitleRestart());
}

REX_TEST_CASE_METHOD(StepFixture, "the system accessor macros return what REX_INTERFACE returns",
                     "[ui][title_app]") {
  CHECK(REX_UI() == nullptr);
  CHECK(REX_INPUT() == nullptr);
  CHECK(REX_GRAPHICS() == nullptr);
  CHECK(REX_AUDIO() == nullptr);
  CHECK(REX_FILESYSTEM_FACTORY() == nullptr);
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  CHECK(REX_UI() != nullptr);
  CHECK(REX_UI() == REX_INTERFACE(rex::ui::IUISystem));
  CHECK(REX_INPUT() != nullptr);
  CHECK(REX_INPUT() == REX_INTERFACE(rex::hid::IInputSystem));
  CHECK(REX_GRAPHICS() != nullptr);
  CHECK(REX_GRAPHICS() == REX_INTERFACE(rex::gpu::IGraphicsSystem));
  CHECK(REX_AUDIO() != nullptr);
  CHECK(REX_AUDIO() == REX_INTERFACE(rex::apu::IAudioSystem));
  CHECK(REX_FILESYSTEM_FACTORY() != nullptr);
  CHECK(REX_FILESYSTEM_FACTORY() == REX_INTERFACE(rex::filesystem::IFileSystemFactory));
  CHECK(app.Shutdown() == 0);
  CHECK(REX_UI() == nullptr);
  CHECK(REX_INPUT() == nullptr);
  CHECK(REX_GRAPHICS() == nullptr);
  CHECK(REX_AUDIO() == nullptr);
  CHECK(REX_FILESYSTEM_FACTORY() == nullptr);
}

REX_TEST_CASE_METHOD(StepFixture, "title app main runs frames before launch", "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  for (int frame = 0; frame < 3; ++frame) {
    REQUIRE(app.RunFrame());
    CHECK(app.GetPhase() == rex::app::AppPhase::kRunning);
    CHECK(rex::test::g_counts.graphics_attach == 0);
  }
  REQUIRE(app.LaunchTitle());
  CHECK(rex::test::g_counts.graphics_attach == 1);
  CHECK(app.Shutdown() == 0);
}

namespace {

std::atomic<rex::i32> g_startup_boxes{0};

void CountStartupBox(rex::MessageBoxType, std::string_view) {
  ++g_startup_boxes;
}

struct StartupBoxScope {
  StartupBoxScope() {
    g_startup_boxes = 0;
    previous = rex::detail::SetMessageBoxForTest(&CountStartupBox);
  }
  ~StartupBoxScope() { rex::detail::SetMessageBoxForTest(previous); }

  rex::detail::MessageBoxFunction previous;
};

class FailingStartApp : private rex::test::CodeHolder,
                        public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  FailingStartApp(bool missing_module, bool headless_setting)
      : CodeHolder({}),
        ObjectApp("failing_start", GetCode()),
        missing_module_(missing_module),
        headless_setting_(headless_setting) {}

  rex::Result<void> Start(std::vector<std::string> args) {
    return Init(rex::CLIArgList::Parse(std::span<const std::string>(args)));
  }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    if (missing_module_) {
      list.push_back({.name = rex::ModuleName("rexmissing"), .is_required = true});
    }
    return list;
  }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, ""));
    if (headless_setting_) {
      REX_TRY_VOID(GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "none"));
    }
    return rex::Err<void>(rex::ErrorCategory::kConfig, "configure failed");
  }

 private:
  bool missing_module_;
  bool headless_setting_;
};

}  // namespace

REX_TEST_CASE("A failed startup with ui.driver none shows no box", "[ui][title_app]") {
  StartupBoxScope scope;
  {
    FailingStartApp app(false, true);
    REQUIRE_FALSE(app.Start({}));
    CHECK(app.Shutdown() == 1);
  }
  CHECK(g_startup_boxes == 0);
}

REX_TEST_CASE("A module that fails to load with --ui.driver=none shows no box", "[ui][title_app]") {
  StartupBoxScope scope;
  {
    FailingStartApp app(true, false);
    REQUIRE_FALSE(app.Start({"--ui.driver=none"}));
    CHECK(app.Shutdown() == 1);
  }
  CHECK(g_startup_boxes == 0);
}

REX_TEST_CASE("A module that fails to load shows one box", "[ui][title_app]") {
  StartupBoxScope scope;
  {
    FailingStartApp app(true, false);
    REQUIRE_FALSE(app.Start({}));
    CHECK(app.Shutdown() == 1);
  }
  CHECK(g_startup_boxes == 1);
}

namespace {

class RefusingLaunchApp final : public StepApp {
 public:
  using StepApp::StepApp;

 protected:
  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime&) override {
    return rex::Err<void>(rex::ErrorCategory::kRuntime, "launch refused");
  }

  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
    g_steps.push_back(title.IsLoaded() && !title.IsRunning() ? "unload" : "unload out of order");
  }
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "a failed OnTitleLaunch unloads the title through OnTitleUnload",
                     "[ui]") {
  StartupBoxScope scope;
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  RefusingLaunchApp app(code);
  REQUIRE(app.Start());
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message == "launch refused");
  CHECK(std::ranges::count(g_steps, "unload") == 1);
  app.Shutdown();
  CHECK(std::ranges::count(g_steps, "unload") == 1);
}

namespace {

class CountedCode final : public rex::kernel::RecompiledModule {
 public:
  explicit CountedCode(const rex::ppc::PPCImage& image) : RecompiledModule("counted_code", image) {}

  rex::Result<void> Init() override {
    ++inits;
    if (fail_inits > 0) {
      --fail_inits;
      return rex::Err(rex::ErrorCategory::kRuntime, "init refused");
    }
    return rex::Ok();
  }

  void Shutdown() override { ++shutdowns; }

  rex::Result<void> AttachTitle(rex::kernel::TitleRuntime&) override {
    ++attaches;
    if (fail_attaches > 0) {
      --fail_attaches;
      return rex::Err(rex::ErrorCategory::kRuntime, "attach refused");
    }
    return rex::Ok();
  }

  void DetachTitle(rex::kernel::TitleRuntime&) override {
    ++detaches;
    g_steps.push_back("detach");
  }

  rex::i32 inits = 0;
  rex::i32 fail_inits = 0;
  rex::i32 fail_attaches = 0;
  rex::i32 shutdowns = 0;
  rex::i32 attaches = 0;
  rex::i32 detaches = 0;
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "TitleApp adds its recompiled module once across a restart",
                     "[ui]") {
  CountedCode code(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  CHECK(code.inits == 0);
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(code.inits == 1);
  app.Restart();
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 2; }));
  CHECK(code.inits == 1);
  CHECK(code.attaches == 2);
  CHECK(code.detaches == 1);
  CHECK(code.shutdowns == 0);
  CHECK(app.Shutdown() == 0);
  CHECK(code.shutdowns == 1);
  CHECK(code.detaches == 2);
}

REX_TEST_CASE_METHOD(StepFixture, "OnTitleUnload runs before DetachTitle", "[ui]") {
  CountedCode code(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(app.Shutdown() == 0);
  const auto unload = std::ranges::find(g_steps, "unload");
  const auto detach = std::ranges::find(g_steps, "detach");
  REQUIRE(unload != g_steps.end());
  REQUIRE(detach != g_steps.end());
  CHECK(unload < detach);
  CHECK(std::ranges::count(g_steps, "detach") == 1);
}

REX_TEST_CASE("A TitleApp that did not run Init reports an error from Load and does not stop",
              "[ui]") {
  rex::test::TitleBoot boot;
  FailingStartApp app(false, true);
  const auto loaded = app.GetTitleRuntime().Load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("the app is not running") != std::string::npos);
  CHECK_FALSE(app.GetTitleRuntime().IsLoaded());
}

REX_TEST_CASE_METHOD(StepFixture, "TitleApp adds its recompiled module again after a failed add",
                     "[ui]") {
  StartupBoxScope scope;
  CountedCode code(rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  code.fail_inits = 1;
  StepApp app(code);
  REQUIRE(app.Start());
  const auto first = app.LaunchTitle();
  REQUIRE_FALSE(first);
  CHECK(first.error().message.find("init refused") != std::string::npos);
  CHECK(code.inits == 1);
  REQUIRE(app.LaunchTitle());
  CHECK(code.inits == 2);
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.Shutdown();
}

namespace {

std::array<rex::u8, 0x14> DigestOf(rex::u8 byte) {
  std::array<rex::u8, 0x14> digest{};
  digest.fill(byte);
  return digest;
}

rex::ppc::PPCImage VariantImage(const char* name, rex::u8 digest) {
  rex::ppc::PPCImage image = rex::test::MakeTitleImage(rex::test::kDelayingEntry, DigestOf(digest));
  image.variant = name;
  return image;
}

/** Two variants that differ in their section digest. */
struct TwoVariants {
  CountedCode first{VariantImage("alpha", 0x11)};
  CountedCode second{VariantImage("beta", 0x22)};
  std::array<rex::kernel::RecompiledModule*, 2> modules{&first, &second};
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture, "TitleApp selects the variant whose digest matches", "[ui]") {
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x22));
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(variants.first.inits == 0);
  CHECK(variants.second.inits == 1);
  CHECK(variants.second.attaches == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(StepFixture, "Load logs the variant with the disc fields of the executable",
                     "[ui]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x22));
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(app.Shutdown() == 0);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  CHECK(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.text.contains("Variant beta, media ID ") && entry.text.contains(", disc 0 of 0");
  }));
}

REX_TEST_CASE_METHOD(StepFixture,
                     "TitleApp refuses an image that matches no variant and lists the variants",
                     "[ui]") {
  StartupBoxScope scope;
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x33));
  REQUIRE(app.Start());
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  const std::string message = launched.error().message;
  CHECK(message.contains("no variant has the section digest " + std::string(40, '3')));
  CHECK(message.contains("the variants are alpha (" + std::string(40, '1') + "), beta (" +
                         std::string(40, '2') + ")"));
  CHECK(variants.first.inits == 0);
  CHECK(variants.second.inits == 0);
  app.Shutdown();
}

REX_TEST_CASE_METHOD(
    StepFixture,
    "TitleApp with several variants refuses a game executable whose digest cannot be read",
    "[ui]") {
  StartupBoxScope scope;
  for (const auto game : {StepApp::Game::kUnreadable, StepApp::Game::kMissing}) {
    TwoVariants variants;
    StepApp app(variants.modules, DigestOf(0x11), game);
    REQUIRE(app.Start());
    const auto launched = app.LaunchTitle();
    REQUIRE_FALSE(launched);
    INFO(launched.error().message);
    CHECK(launched.error().message.contains("the variant cannot be selected, "));
    if (game == StepApp::Game::kMissing) {
      CHECK(launched.error().message.contains(
          "the game executable is missing or has no section digest"));
    }
    CHECK(variants.first.inits == 0);
    CHECK(variants.second.inits == 0);
    app.Shutdown();
  }
}

REX_TEST_CASE_METHOD(StepFixture, "TitleApp refuses a second Load of another variant", "[ui]") {
  StartupBoxScope scope;
  TwoVariants variants;
  StepApp app(variants.modules, DigestOf(0x11));
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.UnloadTitle();
  rex::test::WriteTitle(app.GetGameRoot(), DigestOf(0x22));
  const auto other = app.LaunchTitle();
  REQUIRE_FALSE(other);
  CHECK(other.error().message.contains(
      "variant beta cannot load, variant alpha was selected earlier in this run, request a "
      "reload to switch"));
  CHECK(variants.second.inits == 0);
  rex::test::WriteTitle(app.GetGameRoot(), DigestOf(0x11));
  REQUIRE(app.LaunchTitle());
  CHECK(variants.first.inits == 1);
  app.Shutdown();
}

REX_TEST_CASE_METHOD(StepFixture, "TitleApp refuses another variant after a Load that failed",
                     "[ui]") {
  StartupBoxScope scope;
  TwoVariants variants;
  variants.first.fail_attaches = 1;
  StepApp app(variants.modules, DigestOf(0x11));
  REQUIRE(app.Start());
  const auto failed = app.LaunchTitle();
  REQUIRE_FALSE(failed);
  CHECK(failed.error().message.contains("attach refused"));
  CHECK(variants.first.attaches == 1);
  rex::test::WriteTitle(app.GetGameRoot(), DigestOf(0x22));
  const auto other = app.LaunchTitle();
  REQUIRE_FALSE(other);
  CHECK(other.error().message.contains(
      "variant beta cannot load, variant alpha was selected earlier in this run, request a "
      "reload to switch"));
  CHECK(variants.second.inits == 0);
  app.Shutdown();
}

namespace {

/** Records the title events of a title app in the steps. */
class StepEvents final : public rex::Module, public rex::kernel::ITitleEvents {
 public:
  REX_MODULE_NAME(rex::ModuleName("step_events"))
  REX_SERVES(rex::kernel::ITitleEvents)

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime&) override {
    g_steps.emplace_back("module launch");
    if (fail_launch) {
      return rex::Err(rex::ErrorCategory::kRuntime, "module 'step_events' refused the launch");
    }
    return rex::Ok();
  }

  void OnTitleUnload(rex::kernel::TitleRuntime&, rex::kernel::TitleUnloadReason reason) override {
    g_steps.push_back(
        std::format("module unload {}", rex::kernel::GetTitleUnloadReasonName(reason)));
  }

  bool fail_launch = false;
};

class EventStepApp final : public StepApp {
 public:
  EventStepApp(rex::kernel::RecompiledModule& code, StepEvents& events)
      : StepApp(code), events_(events) {}

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = StepApp::DeclareModules();
    list.push_back({.name = events_.GetName(), .is_required = true, .compiled_in = &events_});
    return list;
  }

 private:
  StepEvents& events_;
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture,
                     "the title app hooks run before the module launch and after the module "
                     "unload",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepEvents events;
  EventStepApp app(code, events);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(app.Shutdown() == 0);
  CHECK(g_steps == std::vector<std::string>{"configure", "init", "launch", "module launch",
                                            "module unload app_stop", "unload", "shutdown"});
}

REX_TEST_CASE_METHOD(StepFixture, "a module gets the unload reason of each title app step",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepEvents events;
  EventStepApp app(code, events);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.UnloadTitle();
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 2; }));
  app.Restart();
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 3; }));
  CHECK(app.GetTitleRuntime().IsRunning());
  CHECK(app.Shutdown() == 0);
  std::vector<std::string> module_steps;
  std::ranges::copy_if(g_steps, std::back_inserter(module_steps),
                       [](const std::string& step) { return step.starts_with("module "); });
  CHECK(module_steps == std::vector<std::string>{"module launch", "module unload title_exit",
                                                 "module launch", "module unload restart",
                                                 "module launch", "module unload app_stop"});
}

REX_TEST_CASE_METHOD(StepFixture,
                     "a module that fails the title launch gets no unload and the app gets "
                     "OnTitleUnload",
                     "[ui][title_app]") {
  StartupBoxScope scope;
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  StepEvents events;
  events.fail_launch = true;
  EventStepApp app(code, events);
  REQUIRE(app.Start());
  const auto launched = app.LaunchTitle();
  REQUIRE_FALSE(launched);
  CHECK(launched.error().message ==
        "a module failed the title launch, module 'step_events' refused the launch");
  app.Shutdown();
  CHECK(g_steps == std::vector<std::string>{"configure", "init", "launch", "module launch",
                                            "unload", "shutdown"});
}

namespace {

/** Unloads the title again from its own OnTitleUnload and records the phase around it. */
class NestedUnloadApp final : public StepApp {
 public:
  using StepApp::StepApp;

  std::vector<rex::app::AppPhase> phases;

 protected:
  void OnTitleUnload(rex::kernel::TitleRuntime& title) override {
    StepApp::OnTitleUnload(title);
    phases.push_back(GetPhase());
    UnloadTitle();
    phases.push_back(GetPhase());
  }
};

}  // namespace

REX_TEST_CASE_METHOD(StepFixture,
                     "UnloadTitle from OnTitleUnload keeps the title stop phase until the unload "
                     "ends",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  NestedUnloadApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  app.UnloadTitle();
  CHECK(app.phases == std::vector<rex::app::AppPhase>{rex::app::AppPhase::kTitleStop,
                                                      rex::app::AppPhase::kTitleStop});
  CHECK(app.GetPhase() == rex::app::AppPhase::kRunning);
  CHECK_FALSE(app.GetTitleRuntime().IsLoaded());
  CHECK(app.Shutdown() == 0);
  CHECK(g_steps == std::vector<std::string>{"configure", "init", "launch", "unload", "shutdown"});
}

REX_TEST_CASE_METHOD(StepFixture,
                     "UnloadTitle from OnTitleUnload during Shutdown keeps the shutdown phase",
                     "[ui][title_app]") {
  rex::kernel::RecompiledModule code("test_code",
                                     rex::test::MakeTitleImage(rex::test::kDelayingEntry));
  NestedUnloadApp app(code);
  REQUIRE(app.Start());
  REQUIRE(app.LaunchTitle());
  REQUIRE(rex::test::WaitFor([] { return rex::test::g_entry.entered == 1; }));
  CHECK(app.Shutdown() == 0);
  CHECK(app.phases == std::vector<rex::app::AppPhase>{rex::app::AppPhase::kShutdown,
                                                      rex::app::AppPhase::kShutdown});
  CHECK(app.GetPhase() == rex::app::AppPhase::kShutdown);
  CHECK(g_steps == std::vector<std::string>{"configure", "init", "launch", "unload", "shutdown"});
}
