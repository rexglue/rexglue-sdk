/**
 * @file        tests/unit/app/app_test.cpp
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
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <rex/app/app.h>
#include <rex/path_settings.h>
#include <rex/cli.h>
#include <rex/gpu/graphics_system.h>
#include <rex/init.h>
#include <rex/logging/logger.h>
#include <rex/platform/file.h>
#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/platform/perf.h>
#include <rex/platform/process.h>
#include <rex/platform/timer.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

#include "base/app_harness.h"
#include "body_failure.h"
#include "app/lifecycle.h"
#include "base/timer_queue_state.h"
#include "file_text.h"
#include "temp_folder.h"
#include <array>
#include <rex/apu/audio_driver.h>
#include <rex/apu/audio_system.h>
#include <rex/app_info.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/pad.h>
#include <rex/hid/input_system.h>
#include "../ui/ui_harness.h"

namespace {

std::vector<std::string> g_events;
std::vector<std::string> g_relaunched;

[[nodiscard]] rex::Result<void> FakeRelaunch(std::span<const std::string> args) {
  g_relaunched.assign(args.begin(), args.end());
  g_events.push_back("relaunch");
  return rex::Ok();
}

[[nodiscard]] rex::Result<void> FailRelaunch(std::span<const std::string>) {
  return rex::Err<void>(rex::ErrorCategory::kRuntime, "no relaunch");
}

class TestApp : public rex::test::ObjectApp<rex::app::App> {
 public:
  TestApp() : ObjectApp("app_test") {}

  std::string lock_name;
  bool fail_configure = false;
  bool fail_init = false;
  bool poll = false;
  rex::i32 code = 0;
  rex::test::TempFolder folder{"rex_app_test_"};
  std::vector<rex::IModule*> extra_providers;

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    for (rex::IModule* module : extra_providers) {
      list.push_back({.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
    return list;
  }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    g_events.push_back("app:configure");
    (void)settings;
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder.path.string()));
    REX_TRY_VOID(instance_lock.SetText(rex::SettingLayer::kTitle, lock_name));
    if (fail_configure) {
      return rex::Err<void>(rex::ErrorCategory::kConfig, "configure failed");
    }
    return rex::Ok();
  }

  [[nodiscard]] rex::Result<void> OnInit() override {
    g_events.push_back("app:init");
    if (fail_init) {
      return rex::Err<void>(rex::ErrorCategory::kConfig, "init failed");
    }
    return rex::Ok();
  }

  void OnRun() override {
    g_events.push_back("app:run");
    if (code != 0) {
      rex::app::RequestShutdown(code);
    }
    while (poll && !rex::app::IsShutdownRequested()) {
      std::this_thread::yield();
    }
  }

  void OnShutdown() override { g_events.push_back("app:shutdown"); }
};

class DepthOwner final : public rex::SettingOwner {
 public:
  DepthOwner() : SettingOwner("feedlayers") {}
  REX_SETTING(rex::i32, depth, 0, "Depth");
  REX_SETTING(rex::i32, startup, 0, "Startup", rex::kInitOnly);
};

class LayerApp : public TestApp {
 public:
  rex::i32 title_value = 0;
  rex::i32 depth_at_init = -1;
  rex::SettingLayer layer_at_init = rex::SettingLayer::kDefault;
  bool startup_refused = false;
  DepthOwner owner;

 protected:
  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(settings.Register(owner));
    if (title_value != 0) {
      REX_TRY_VOID(owner.depth.SetText(rex::SettingLayer::kTitle, std::to_string(title_value)));
    }
    return TestApp::OnConfigure(settings);
  }

  [[nodiscard]] rex::Result<void> OnInit() override {
    depth_at_init = owner.depth.Get();
    layer_at_init = owner.depth.GetLayer();
    startup_refused = !owner.startup.Set(5);
    return TestApp::OnInit();
  }
};

REX_DECLARE_INTERFACE(IOrderService, 1)};

class OrderProvider final : public rex::Module, public IOrderService {
 public:
  REX_MODULE_NAME(rex::ModuleName("order"))
  REX_SERVES(IOrderService)

  rex::Result<void> Connect(rex::IInterfaceFactory&) override {
    g_events.push_back("provider:connect");
    return rex::Ok();
  }
  void Disconnect() override { g_events.push_back("provider:disconnect"); }
};

class EarlyFailApp : public TestApp {
 public:
  [[nodiscard]] rex::Result<void> FailBeforeInit() {
    return ReportStepFailure("paths", rex::Error(rex::ErrorCategory::kConfig, "no user folder"));
  }
};

class ActionApp : public TestApp {
 public:
  std::vector<std::string> actions_seen;
  std::string config_value_at_init;
  bool fail_action = false;

 protected:
  std::span<const rex::CLIAction> GetActions() const override { return kActions; }

  [[nodiscard]] rex::Result<void> OnAction(const rex::CLIActionMatch& match) override {
    g_events.push_back("app:action:" + std::string(match.action.name));
    actions_seen.push_back(std::string(match.action.name) + "=" + match.option.value.value_or(""));
    if (fail_action) {
      return rex::Err<void>(rex::ErrorCategory::kConfig, "action failed");
    }
    return rex::Ok();
  }

  [[nodiscard]] rex::Result<void> OnInit() override {
    config_value_at_init = REX_SETTINGS().Find("clock.time_scaling").value()->GetText();
    return TestApp::OnInit();
  }

 private:
  static constexpr std::array<rex::CLIAction, 1> kActions = {
      REX_CLI_ACTION(repair, "Opens the repair mode.")};
};

class ClashApp : public TestApp {
 protected:
  std::span<const rex::CLIAction> GetActions() const override { return kClash; }

 private:
  static constexpr std::array<rex::CLIAction, 1> kClash = {
      rex::CLIAction{"config_file", "Clashes."}};
};

class InitProvider final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("init_event"))

  rex::Result<void> Init() override {
    g_events.push_back("provider:init");
    return rex::Ok();
  }
};

enum class RequestIn : rex::u8 { kConfigure, kAction, kInit };

class RestartApp final : public ActionApp {
 public:
  explicit RestartApp(RequestIn where) : where_(where) { extra_providers.push_back(&provider_); }

 protected:
  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(ActionApp::OnConfigure(settings));
    REXLOG_INFO("update installed in OnConfigure");
    Request(RequestIn::kConfigure);
    return rex::Ok();
  }

  [[nodiscard]] rex::Result<void> OnAction(const rex::CLIActionMatch& match) override {
    REX_TRY_VOID(ActionApp::OnAction(match));
    Request(RequestIn::kAction);
    return rex::Ok();
  }

  [[nodiscard]] rex::Result<void> OnInit() override {
    REX_TRY_VOID(ActionApp::OnInit());
    Request(RequestIn::kInit);
    return rex::Ok();
  }

 private:
  void Request(RequestIn at) {
    if (at == where_) {
      rex::app::RequestRestart({"--updated", "--profile", "b"});
    }
  }

  RequestIn where_;
  InitProvider provider_;
};

std::filesystem::path LogFile(const std::filesystem::path& root) {
  for (const auto& entry : std::filesystem::directory_iterator(root / "logs")) {
    return entry.path();
  }
  return {};
}

/** Returns the category and text of each captured message at warning level or above. */
std::vector<std::string> Warnings(const std::vector<rex::log::CapturedMessage>& entries) {
  std::vector<std::string> warnings;
  for (const rex::log::CapturedMessage& entry : entries) {
    if (entry.level >= rex::log::Level::kWarn) {
      warnings.push_back(entry.category + " " + entry.text);
    }
  }
  return warnings;
}

class OtherGraphicsApp final : public TestApp {
 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = TestApp::DeclareModules();
    std::ranges::replace_if(
        list,
        [](const rex::DeclaredModule& module) { return module.name == rex::modules::kGraphics; },
        rex::DeclaredModule{.name = rex::ModuleName("rexmod-test-graphics"), .is_required = true});
    return list;
  }
};

class CoreOnlyApp final : public TestApp {
 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = TestApp::DeclareModules();
    std::erase_if(list, [](const rex::DeclaredModule& module) { return !module.keep_on_reload; });
    return list;
  }
};

class BareApp final : public rex::app::App {
 public:
  BareApp() : App("bare_test") {}
};

rex::CLIArgList Args(std::vector<std::string> args = {}) {
  return rex::CLIArgList::Parse(args);
}

struct Fixture {
  Fixture() {
    g_events.clear();
    g_relaunched.clear();
    rex::app::detail::ResetAppState();
    rex::app::detail::SetRelaunchForTest(&FakeRelaunch, true);
  }
  ~Fixture() {
    rex::app::detail::SetRelaunchForTest(nullptr, true);
    rex::app::detail::ResetAppState();
  }
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "App runs its steps in lifecycle order", "[app][app]") {
  TestApp app;
  app.code = 3;
  REQUIRE(app.Init(Args()));
  app.Run();
  REQUIRE(app.Shutdown() == 3);
  REQUIRE(g_events ==
          std::vector<std::string>{"app:configure", "app:init", "app:run", "app:shutdown"});
}

REX_TEST_CASE_METHOD(Fixture, "App Shutdown stops the timer queue", "[app][app]") {
  TestApp app;
  REQUIRE(app.Init(Args()));
  rex::platform::QueueTimerOnce(
      [](void*) {}, nullptr,
      rex::platform::TimerQueueWaitItem::clock::now() + std::chrono::hours(1));
  CHECK(rex::platform::detail::IsTimerQueueRunning());
  app.Run();
  app.Shutdown();
  CHECK_FALSE(rex::platform::detail::IsTimerQueueRunning());
}

REX_TEST_CASE_METHOD(Fixture, "A run limit stops the app with exit code 0", "[app]") {
  TestApp app;
  app.poll = true;
  REQUIRE(app.Init(Args({"--perf.exit_after_frames=3"})));
#ifndef REX_TEST_PERF_COUNTERS_BUILD
  CHECK_FALSE(rex::platform::detail::HasRunLimitHandler());
  app.Shutdown();
  SKIP("the run limit handler is compiled out of Release");
#else
  REQUIRE(rex::platform::detail::HasRunLimitHandler());
  rex::platform::detail::ResetRunLimit();
  std::jthread frames([] {
    for (rex::u64 i = 0; i < 3; ++i) {
      rex::platform::detail::OnRunFrameEndAt(i * 16'000'000);
    }
    // Ends the poll with a failing code if the limit did not fire.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!rex::app::IsShutdownRequested() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    rex::app::RequestShutdown(1);
  });
  app.Run();
  frames.join();
  REQUIRE(app.Shutdown() == 0);
#endif
}

REX_TEST_CASE_METHOD(Fixture,
                     "A failed Init and an App that never started still stop the timer queue",
                     "[app][app]") {
  const auto queue_timer = [] {
    rex::platform::QueueTimerOnce(
        [](void*) {}, nullptr,
        rex::platform::TimerQueueWaitItem::clock::now() + std::chrono::hours(1));
  };
  {
    TestApp app;
    app.fail_init = true;
    queue_timer();
    REQUIRE_FALSE(app.Init(Args()));
    REQUIRE(app.Shutdown() == 1);
    CHECK_FALSE(rex::platform::detail::IsTimerQueueRunning());
  }
  {
    TestApp app;
    app.fail_configure = true;
    queue_timer();
    REQUIRE_FALSE(app.Init(Args()));
    REQUIRE(app.Shutdown() == 1);
    CHECK_FALSE(rex::platform::detail::IsTimerQueueRunning());
  }
}

REX_TEST_CASE_METHOD(Fixture, "A failing OnConfigure loads nothing", "[app][app]") {
  TestApp app;
  app.fail_configure = true;
  REQUIRE_FALSE(app.Init(Args()));
  REQUIRE(app.Shutdown() == 1);
  REQUIRE(g_events == std::vector<std::string>{"app:configure"});
}

REX_TEST_CASE_METHOD(Fixture, "A failing OnInit skips OnShutdown", "[app][app]") {
  TestApp app;
  app.fail_init = true;
  REQUIRE_FALSE(app.Init(Args()));
  REQUIRE(app.Shutdown() == 1);
  REQUIRE(std::ranges::find(g_events, "app:shutdown") == g_events.end());
}

REX_TEST_CASE_METHOD(Fixture, "a structural flag overrides OnConfigure", "[app][app]") {
  TestApp app;
  REQUIRE(app.Init(Args({"--user_data_root=from_command_line"})));
  CHECK(REX_PATHS().user_root.Get() == std::filesystem::path("from_command_line"));
  CHECK(REX_PATHS().user_root.GetLayer() == rex::SettingLayer::kCommandLine);
  app.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "An unknown option warns and Init succeeds", "[app][app]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  TestApp app;
  REQUIRE(app.Init(Args({"--nope=1"})));
  CHECK(app.Shutdown() == 0);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  CHECK(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.level == rex::log::Level::kWarn &&
           entry.text.contains("unknown option '--nope=1'");
  }));
}

REX_TEST_CASE_METHOD(Fixture, "Shutdown after a failed module start leaves the systems alone",
                     "[app][app]") {
  TestApp app;
  app.fail_configure = true;
  REQUIRE_FALSE(app.Init(Args()));
  g_events.clear();
  REQUIRE(app.Shutdown() == 1);
  REQUIRE(std::ranges::find(g_events, "app:init") == g_events.end());
  REQUIRE(std::ranges::find(g_events, "app:shutdown") == g_events.end());
  REQUIRE(app.Shutdown() == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A declared action reaches OnAction before the providers connect",
                     "[app][app][action]") {
  ActionApp app;
  REQUIRE(app.Init(Args({"--repair=now"})));
  REQUIRE(app.actions_seen == std::vector<std::string>{"repair=now"});
  REQUIRE(g_events.size() >= 2);
  REQUIRE(g_events[0] == "app:configure");
  REQUIRE(g_events[1] == "app:action:repair");
  app.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "An OnAction error fails Init before the providers connect",
                     "[app][app][action]") {
  ActionApp app;
  app.fail_action = true;
  REQUIRE_FALSE(app.Init(Args({"--repair"})));
  REQUIRE(app.Shutdown() == 64);
  REQUIRE(g_events == std::vector<std::string>{"app:configure", "app:action:repair"});
}

REX_TEST_CASE_METHOD(Fixture, "An action named like a structural flag fails Init",
                     "[app][app][action]") {
  ClashApp app;
  auto result = app.Init(Args());
  REQUIRE_FALSE(result);
  REQUIRE(result.error().message.find("config_file") != std::string::npos);
  REQUIRE(app.Shutdown() == 64);
}

REX_TEST_CASE_METHOD(Fixture, "An app can defer its action past the config file load",
                     "[app][app][action]") {
  rex::test::TempFolder folder("rex_app_action_");
  const auto config_path = folder.path / "app.toml";
  {
    std::ofstream out(config_path, std::ios::binary);
    out << "[clock]\ntime_scaling = false\n";
  }
  ActionApp app;
  const std::string config_arg = "--config_file=" + config_path.string();
  REQUIRE(app.Init(Args({"--repair", config_arg})));
  REQUIRE(app.actions_seen == std::vector<std::string>{"repair="});
  REQUIRE(app.config_value_at_init == "false");
  app.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "args returns the positionals", "[app][app]") {
  TestApp app;
  REQUIRE(app.Init(Args({"pos", "--ui.fullscreen=false"})));
  REQUIRE(app.GetPositionalArgs().size() == 1);
  REQUIRE(app.GetPositionalArgs()[0] == "pos");
  app.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "RequestShutdown from another thread sets the exit code",
                     "[app][app]") {
  TestApp app;
  app.poll = true;
  REQUIRE(app.Init(Args()));
  std::jthread requester([] { rex::app::RequestShutdown(7); });
  app.Run();
  REQUIRE(app.Shutdown() == 7);
}

REX_TEST_CASE_METHOD(Fixture,
                     "instance_lock held elsewhere fails Init before the providers connect",
                     "[app][app]") {
  auto held = rex::platform::InstanceLock::Acquire("rex-app-test");
  REQUIRE(held);
  TestApp app;
  app.lock_name = "rex-app-test";
  REQUIRE_FALSE(app.Init(Args()));
  REQUIRE(app.Shutdown() == 75);
  REQUIRE(g_events == std::vector<std::string>{"app:configure"});
}

REX_TEST_CASE_METHOD(Fixture, "instance_lock from the config file holds the lock", "[app][app]") {
  auto held = rex::platform::InstanceLock::Acquire("rex-app-test-file");
  REQUIRE(held);
  TestApp app;
  {
    std::ofstream out(app.folder.path / "app_test.toml");
    out << "[app]\ninstance_lock = \"rex-app-test-file\"\n";
  }
  REQUIRE_FALSE(app.Init(Args()));
  REQUIRE(app.Shutdown() == 75);
}

REX_TEST_CASE_METHOD(Fixture, "instance_lock from the environment holds the lock", "[app][app]") {
  REQUIRE(rex::platform::SetEnvironmentValue("REX_APP_INSTANCE_LOCK", "rex-app-test-env"));
  const rex::ScopeGuard clear(
      [] { (void)rex::platform::UnsetEnvironmentValue("REX_APP_INSTANCE_LOCK"); });
  auto held = rex::platform::InstanceLock::Acquire("rex-app-test-env");
  REQUIRE(held);
  TestApp app;
  REQUIRE_FALSE(app.Init(Args()));
  REQUIRE(app.Shutdown() == 75);
}

REX_TEST_CASE_METHOD(Fixture, "An instance_lock lock that cannot be taken ends with 1",
                     "[app][app]") {
  TestApp app;
#if defined(_WIN32)
  app.lock_name = "rex-app-test\\bad";
#else
  app.lock_name = "rex-app-test/no/such/folder";
#endif
  REQUIRE_FALSE(app.Init(Args()));
  REQUIRE(app.Shutdown() == 1);
}

REX_TEST_CASE_METHOD(Fixture, "Shutdown is idempotent after any failure", "[app][app]") {
  TestApp app;
  app.fail_configure = true;
  REQUIRE_FALSE(app.Init(Args()));
  REQUIRE(app.Shutdown() == 1);
  const auto events = g_events;
  REQUIRE(app.Shutdown() == 1);
  REQUIRE(g_events == events);
}

REX_TEST_CASE_METHOD(Fixture, "Shutdown is idempotent after a run and after a failed OnInit",
                     "[app][app]") {
  TestApp ran;
  ran.code = 5;
  REQUIRE(ran.Init(Args()));
  ran.Run();
  REQUIRE(ran.Shutdown() == 5);
  auto events = g_events;
  REQUIRE(ran.Shutdown() == 5);
  REQUIRE(g_events == events);

  TestApp failed;
  failed.fail_init = true;
  REQUIRE_FALSE(failed.Init(Args()));
  REQUIRE(failed.Shutdown() == 1);
  events = g_events;
  REQUIRE(failed.Shutdown() == 1);
  REQUIRE(g_events == events);
}

REX_TEST_CASE_METHOD(Fixture, "Init names the log after the app", "[app][app]") {
  TestApp app;
  REQUIRE(app.Init(Args()));
  const std::filesystem::path file = LogFile(app.folder.path);
  REQUIRE(file.parent_path() == app.folder.path / "logs");
  REQUIRE(file.filename().string().starts_with("app_test_"));
  app.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "A failed relaunch reaches the log before logging shuts down",
                     "[app][app]") {
  rex::app::detail::SetRelaunchForTest(&FailRelaunch, true);
  TestApp app;
  REQUIRE(app.Init(Args()));
  rex::Logger* logger = &REX_LOGGER();
  rex::log::LogCaptureSink sink;
  auto sink_guard = logger->AddSink(sink);
  rex::app::RequestRestart();
  REQUIRE(app.Shutdown() == 1);
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  sink_guard.Reset();
  REQUIRE(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.text.find("relaunch failed") != std::string::npos;
  }));
}

REX_TEST_CASE_METHOD(Fixture,
                     "A restart requested in OnConfigure ends startup before the modules init",
                     "[app][app][restart]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  const rex::u64 start = sink.GetLatestSequence();
  RestartApp app(RequestIn::kConfigure);
  REQUIRE(app.Init(Args()));
  CHECK(rex::app::IsShutdownRequested());
  CHECK(g_events == std::vector<std::string>{"app:configure"});
  REQUIRE(app.Shutdown() == 0);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(start, entries);
  const std::vector<std::string> warnings = Warnings(entries);
  CAPTURE(warnings);
  CHECK(warnings.empty());
  std::ifstream in(LogFile(app.folder.path));
  const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  CHECK(text.find("update installed in OnConfigure") != std::string::npos);
  CHECK(g_events == std::vector<std::string>{"app:configure", "relaunch"});
  CHECK(g_relaunched == std::vector<std::string>{"--updated", "--profile", "b"});
}

REX_TEST_CASE_METHOD(Fixture,
                     "A restart requested in OnAction ends startup before the modules init",
                     "[app][app][restart]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  const rex::u64 start = sink.GetLatestSequence();
  RestartApp app(RequestIn::kAction);
  REQUIRE(app.Init(Args({"--repair"})));
  CHECK(rex::app::IsShutdownRequested());
  CHECK(g_events == std::vector<std::string>{"app:configure", "app:action:repair"});
  REQUIRE(app.Shutdown() == 0);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(start, entries);
  const std::vector<std::string> warnings = Warnings(entries);
  CAPTURE(warnings);
  CHECK(warnings.empty());
  std::ifstream in(LogFile(app.folder.path));
  const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  CHECK(text.find("update installed in OnConfigure") != std::string::npos);
  CHECK(g_relaunched == std::vector<std::string>{"--updated", "--profile", "b"});
}

REX_TEST_CASE_METHOD(Fixture, "A restart requested in OnInit does not end startup",
                     "[app][app][restart]") {
  RestartApp app(RequestIn::kInit);
  REQUIRE(app.Init(Args({"--repair"})));
  CHECK(rex::app::IsShutdownRequested());
  CHECK(g_events == std::vector<std::string>{"app:configure", "app:action:repair", "provider:init",
                                             "app:init"});
  REQUIRE(app.Shutdown() == 0);
  CHECK(g_relaunched == std::vector<std::string>{"--updated", "--profile", "b"});
}

REX_TEST_CASE_METHOD(Fixture, "Shutdown without Init returns 0", "[app][app]") {
  TestApp app;
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(g_events.empty());
}

REX_TEST_CASE_METHOD(Fixture, "RequestRestart relaunches with the given arguments", "[app][app]") {
  TestApp app;
  REQUIRE(app.Init(Args({"--ui.fullscreen=false"})));
  rex::app::RequestRestart({"--profile", "b"});
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(g_relaunched == std::vector<std::string>{"--profile", "b"});
}

REX_TEST_CASE_METHOD(Fixture, "RequestRestart without relaunch support starts nothing",
                     "[app][app]") {
  rex::app::detail::SetRelaunchForTest(&FakeRelaunch, false);
  TestApp app;
  REQUIRE(app.Init(Args()));
  rex::app::RequestRestart();
  REQUIRE(app.Shutdown() == 0);
  REQUIRE(std::ranges::find(g_events, "relaunch") == g_events.end());
}

namespace {

std::string ReadText(const std::filesystem::path& file) {
  std::ifstream in(file, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "Shutdown leaves app.config_file unchanged after a runtime write",
                     "[app][app]") {
  LayerApp app;
  const std::filesystem::path file = app.folder.path / "kept.toml";
  const std::string text = "# comment\n[feedlayers]\ndepth = 2   # trailing\n";
  std::ofstream(file, std::ios::binary) << text;
  REQUIRE(app.Init(Args({"--config_file=" + file.string()})));
  REQUIRE(app.owner.depth.SetText(rex::SettingLayer::kRuntime, "6"));
  REQUIRE(app.Shutdown() == 0);
  CHECK(ReadText(file) == text);
}

REX_TEST_CASE_METHOD(Fixture, "an app runs with a graphics system module of another library",
                     "[app][app]") {
  OtherGraphicsApp app;
  REQUIRE(app.Init(Args()));
  CHECK(app.GetGraphics().GetDriverName() == "test");
  CHECK(app.GetGraphics().GetSettings().driver.GetName() == "gpu.driver");
  CHECK_FALSE(REX_SETTINGS().Enumerate("gpu").empty());
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "an app with only the core modules starts, runs and stops",
                     "[app][app]") {
  CoreOnlyApp app;
  REQUIRE(app.Init(Args()));
  app.Run();
  CHECK(app.RunFrame());
  rex::app::RequestShutdown(0);
  CHECK_FALSE(app.RunFrame());
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE_METHOD(Fixture, "an app without a module list fails Init", "[app][app]") {
  rex::app::detail::SetDeclaredModules({});
  BareApp app;
  const rex::Result<void> started = app.Init(Args());
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("the program has no module list, set REQUIRED_MODULES in "
                                     "rexglue_configure_target") != std::string::npos);
  CHECK(app.Shutdown() == 1);
}

REX_TEST_CASE("SaveSettings with no running app returns an error", "[app][app]") {
  CHECK_FALSE(rex::app::SaveSettings());
}

REX_TEST_CASE_METHOD(Fixture, "SaveSettings writes app.config_file on demand", "[app][app]") {
  LayerApp app;
  const std::filesystem::path file = app.folder.path / "app_test.toml";
  REQUIRE(app.Init(Args()));
  REQUIRE(app.owner.depth.SetText(rex::SettingLayer::kRuntime, "4"));
  REQUIRE(rex::app::SaveSettings());
  CHECK(ReadText(file).find("depth = 4") != std::string::npos);
  app.Shutdown();
}

REX_TEST_CASE("A category keeps writing after the logger stops and starts", "[app][app]") {
  rex::Logger* logger = &REX_LOGGER();
  {
    rex::test::RunInInit([] {});
  }
  std::vector<rex::log::CapturedMessage> entries;
  rex::test::RunInInit([&] {
    rex::log::LogCaptureSink sink;
    auto sink_guard = logger->AddSink(sink);
    REXLOG_WARN("after logging shut down");
    sink.CopySince(0, entries);
    sink_guard.Reset();
  });
  REQUIRE(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.text.find("after logging shut down") != std::string::npos;
  }));
}

REX_TEST_CASE_METHOD(Fixture, "The logger outlives the timer queue and the relaunch log",
                     "[app][app]") {
  rex::app::detail::SetRelaunchForTest(&FailRelaunch, true);
  TestApp app;
  REQUIRE(app.Init(Args()));
  const std::filesystem::path file = LogFile(app.folder.path);
  rex::app::RequestRestart();
  REQUIRE(app.Shutdown() == 1);
  std::ifstream in(file);
  const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  REQUIRE(text.find("relaunch failed") != std::string::npos);
}

REX_TEST_CASE_METHOD(Fixture, "An app left alive does not end the session of the next app",
                     "[app][app]") {
  auto first = std::make_unique<TestApp>();
  REQUIRE(first->Init(Args()));
  REQUIRE(first->Shutdown() == 0);
  TestApp second;
  REQUIRE(second.Init(Args()));
  first.reset();
  CHECK_FALSE(second.GetUI().HasDialogs());
  REXLOG_INFO("second still logs");
  REQUIRE(second.Shutdown() == 0);
  const std::filesystem::path file = LogFile(second.folder.path);
  std::ifstream in(file);
  const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  CHECK(text.find("second still logs") != std::string::npos);
}

REX_TEST_CASE("RunGuarded returns the exit code of the entry body", "[app][app][entry]") {
  CHECK(rex::app::detail::RunGuarded([] { return 7; }) == 7);
}

REX_TEST_CASE("RunGuarded turns an escaping exception into exit code 1", "[app][app][entry]") {
  CHECK(rex::app::detail::RunGuarded([]() -> int { throw std::runtime_error("entry failed"); }) ==
        1);
  CHECK(rex::app::detail::RunGuarded([]() -> int { throw 5; }) == 1);
}

REX_TEST_CASE_METHOD(Fixture, "The first shutdown request keeps its exit code", "[app][app]") {
  rex::app::detail::ResetAppState();
  REQUIRE_FALSE(rex::app::detail::GetRequestedExitCode().has_value());
  rex::app::RequestShutdown(7);
  rex::app::RequestShutdown(0);
  REQUIRE(rex::app::IsShutdownRequested());
  REQUIRE(rex::app::detail::GetRequestedExitCode() == 7);
  rex::app::RequestShutdown(3);
  REQUIRE(rex::app::detail::GetRequestedExitCode() == 7);
  rex::app::detail::ResetAppState();
  rex::app::RequestShutdown(3);
  REQUIRE(rex::app::detail::GetRequestedExitCode() == 3);
  rex::app::detail::ResetAppState();
}

REX_TEST_CASE_METHOD(Fixture, "A failure before Init makes Shutdown return 1", "[app][app]") {
  EarlyFailApp app;
  CHECK_FALSE(app.FailBeforeInit());
  CHECK(app.Shutdown() == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A second Init fails the app and Shutdown returns 1", "[app][app]") {
  TestApp app;
  REQUIRE(app.Init(Args()));
  CHECK_FALSE(app.Init(Args()));
  CHECK(app.Shutdown() == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A requested exit code of 0 does not hide a failed step",
                     "[app][app]") {
  TestApp app;
  app.fail_init = true;
  REQUIRE_FALSE(app.Init(Args()));
  rex::app::RequestShutdown(0);
  CHECK(app.Shutdown() == 1);
}

REX_TEST_CASE_METHOD(Fixture, "A requested exit code other than 0 wins over a failed step",
                     "[app][app]") {
  TestApp app;
  app.fail_init = true;
  REQUIRE_FALSE(app.Init(Args()));
  rex::app::RequestShutdown(9);
  CHECK(app.Shutdown() == 9);
}

REX_TEST_CASE_METHOD(Fixture, "Shutdown before Init returns a requested exit code", "[app][app]") {
  rex::app::detail::ResetAppState();
  rex::app::RequestShutdown(9);
  {
    TestApp app;
    CHECK(app.Shutdown() == 9);
  }
  rex::app::detail::ResetAppState();
  rex::app::RequestShutdown(0);
  {
    EarlyFailApp app;
    CHECK_FALSE(app.FailBeforeInit());
    CHECK(app.Shutdown() == 1);
  }
  rex::app::detail::ResetAppState();
}

REX_TEST_CASE_METHOD(Fixture, "A requested exit code outside 0 to 255 ends with 1 and one warning",
                     "[app][app]") {
  for (const rex::i32 requested : {256, -3}) {
    rex::log::LogCaptureSink sink;
    TestApp app;
    REQUIRE(app.Init(Args()));
    auto sink_guard = REX_LOGGER().AddSink(sink);
    rex::app::RequestShutdown(requested);
    CHECK(app.Shutdown() == 1);
    sink_guard.Reset();
    std::vector<rex::log::CapturedMessage> entries;
    sink.CopySince(0, entries);
    CHECK(std::ranges::count_if(entries, [](const rex::log::CapturedMessage& entry) {
            return entry.level == rex::log::Level::kWarn && entry.text.contains("outside 0 to 255");
          }) == 1);
  }
}

REX_TEST_CASE_METHOD(Fixture, "init applies layers in order", "[app][app]") {
  const auto run = [](rex::i32 title, const std::vector<std::string>& args) {
    LayerApp app;
    app.title_value = title;
    REQUIRE(app.Init(Args(args)));
    const auto result = std::pair{app.depth_at_init, app.layer_at_init};
    app.Shutdown();
    return result;
  };
  CHECK(run(1, {}) == std::pair{1, rex::SettingLayer::kTitle});

  rex::test::TempFolder folder("rex_app_layers_");
  const auto file = folder.path / "layers.toml";
  std::ofstream(file, std::ios::binary) << "[feedlayers]\ndepth = 2\n";
  const std::string file_arg = "--config_file=" + file.string();
  CHECK(run(1, {file_arg}) == std::pair{2, rex::SettingLayer::kFile});

  REQUIRE(rex::platform::SetEnvironmentValue("REX_FEEDLAYERS_DEPTH", "3"));
  CHECK(run(1, {file_arg}) == std::pair{3, rex::SettingLayer::kEnvironment});
  CHECK(run(1, {file_arg, "--feedlayers.depth=4"}) ==
        std::pair{4, rex::SettingLayer::kCommandLine});
  REQUIRE(rex::platform::UnsetEnvironmentValue("REX_FEEDLAYERS_DEPTH"));
}

REX_TEST_CASE_METHOD(Fixture, "startup only freezes after providers", "[app][app]") {
  LayerApp app;
  REQUIRE(app.Init(Args()));
  CHECK(app.startup_refused);
  CHECK(app.owner.startup.Get() == 0);
  app.Shutdown();
}

REX_TEST_CASE_METHOD(Fixture, "failed init still shuts down", "[app][app]") {
  OrderProvider provider;
  TestApp app;
  app.extra_providers = {&provider};
  app.fail_init = true;
  REQUIRE_FALSE(app.Init(Args()));
  CHECK(app.Shutdown() == 1);
  CHECK(std::ranges::count(g_events, "provider:connect") == 1);
  CHECK(std::ranges::count(g_events, "provider:disconnect") == 1);
}

REX_TEST_CASE_METHOD(Fixture, "API reaches the modules only while the app runs", "[app][app]") {
  OrderProvider module;
  TestApp app;
  app.extra_providers = {&module};
  CHECK(REX_INTERFACE(IOrderService) == nullptr);
  REQUIRE(app.Init(Args()));
  CHECK(REX_INTERFACE(IOrderService) == static_cast<IOrderService*>(&module));
  CHECK(app.Shutdown() == 0);
  CHECK(REX_INTERFACE(IOrderService) == nullptr);
}

REX_TEST_CASE_METHOD(Fixture, "two apps in one process", "[app][app]") {
  std::vector<std::string> events;
  {
    TestApp first;
    REQUIRE(first.Init(Args({"--log.level=error"})));
    CHECK(REX_LOGGER().level.Get() == "error");
    first.Run();
    CHECK(first.Shutdown() == 0);
    events = g_events;
    g_events.clear();
  }
  TestApp second;
  REQUIRE(second.Init(Args()));
  CHECK(REX_LOGGER().level.Get() == "info");
  CHECK(second.GetPhase() == rex::app::AppPhase::kRunning);
  second.Run();
  CHECK(second.Shutdown() == 0);
  CHECK(g_events == events);
  CHECK(second.GetPhase() == rex::app::AppPhase::kShutdown);
}

REX_TEST_CASE_METHOD(Fixture, "an unknown setting on the command line is only a warning",
                     "[app][app]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  TestApp app;
  REQUIRE(app.Init(Args({"--nope.thing=1"})));
  CHECK(app.Shutdown() == 0);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  CHECK(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.level == rex::log::Level::kWarn &&
           entry.text.contains("unknown setting 'nope.thing' from CommandLine");
  }));
}

REX_TEST_CASE_METHOD(Fixture, "an unknown setting from the config file is only a warning",
                     "[app][app]") {
  rex::test::TempFolder folder("rex_app_unknown_");
  const auto file = folder.path / "unknown.toml";
  std::ofstream(file, std::ios::binary) << "[nope]\nthing = 1\n";
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  TestApp app;
  REQUIRE(app.Init(Args({"--config_file=" + file.string()})));
  app.Shutdown();
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  CHECK(std::ranges::any_of(entries, [](const rex::log::CapturedMessage& entry) {
    return entry.level == rex::log::Level::kWarn && entry.text.contains("nope.thing");
  }));
}

REX_TEST_CASE_METHOD(Fixture, "a setting an owner registers during OnInit is not unknown",
                     "[app][app]") {
  class LateApp final : public TestApp {
   public:
    DepthOwner owner;

   protected:
    [[nodiscard]] rex::Result<void> OnInit() override {
      REX_TRY_VOID(REX_SETTINGS().Register(owner));
      return TestApp::OnInit();
    }
  };
  LateApp app;
  REQUIRE(app.Init(Args({"--feedlayers.depth=4"})));
  CHECK(app.owner.depth.Get() == 4);
  app.Shutdown();
}

namespace system_modules_tests {

namespace {

std::vector<std::string> g_events;

class OrderInput final : public rex::Module, public rex::hid::IInputDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName("rexhid-order_input"))
  REX_SERVES(rex::hid::IInputDriver)

  rex::Result<void> Init() override {
    g_events.emplace_back("init input");
    return {};
  }
  void Shutdown() override { g_events.emplace_back("shutdown input"); }
  rex::u64 GetDeviceRevision() const override { return 0; }
  void EnumerateDevices(std::vector<rex::hid::PadDevice>& out) override { out.clear(); }
  rex::Result<rex::hid::PadState> GetDeviceState(rex::hid::PadDeviceID) override {
    return rex::Err<rex::hid::PadState>(rex::ErrorCategory::kNotFound, "none");
  }
  rex::Result<rex::hid::PadCapabilities> GetDeviceCapabilities(rex::hid::PadDeviceID) override {
    return rex::hid::PadCapabilities{};
  }
  rex::Result<void> SetDeviceVibration(rex::hid::PadDeviceID,
                                       const rex::hid::PadVibration&) override {
    return {};
  }
};

class OrderAudio final : public rex::Module, public rex::apu::IAudioDriver {
 public:
  REX_MODULE_NAME(rex::ModuleName("rexapu-order_audio"))
  REX_SERVES(rex::apu::IAudioDriver)

  rex::Result<void> Init() override {
    g_events.emplace_back("init audio");
    return {};
  }
  void Shutdown() override { g_events.emplace_back("shutdown audio"); }
  rex::Result<rex::u32> OpenDevice(rex::u32 wanted, rex::apu::AudioFillCallback) override {
    return wanted;
  }
  void CloseDevice() override {}
  bool IsDeviceLost() const override { return false; }
};

class OrderUI final : public rex::test_ui::FakeUIDriver {
 public:
  OrderUI() : FakeUIDriver(rex::ModuleName("rexui-order_ui")) {}

  rex::Result<void> Init() override {
    g_events.emplace_back("init ui");
    return {};
  }
  void Shutdown() override { g_events.emplace_back("shutdown ui"); }
};

class OrderProvider final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("order"))

  [[nodiscard]] rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    auto* modules = factory.Get<rex::IModuleManager>();
    REX_TRY_VOID(modules->Register(ui_));
    REX_TRY_VOID(modules->Register(input_));
    return modules->Register(audio_);
  }

 private:
  OrderAudio audio_;
  OrderInput input_;
  OrderUI ui_;
};

class OrderApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  OrderApp() : ObjectApp("order_test") {
    static_cast<rex::test_ui::FakeUIData&>(rex::test_ui::g_ui) = rex::test_ui::FakeUIData{};
  }

  bool names_ui = false;
  bool names_audio = false;
  bool dirty = false;
  std::vector<std::string> args;

  rex::Result<void> Start() {
    auto started = Init(rex::CLIArgList::Parse(args));
    if (started && dirty) {
      auto stream = GetAudio().OpenStream(rex::MoveOnlyFunction<void()>([] {}));
      if (stream) {
        stream_ = *stream;
      }
    }
    return started;
  }

  int Finish() { return Shutdown(); }

  bool Headless() const { return IsHeadlessRequested(); }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    list.push_back({.name = provider_.GetName(), .is_required = true, .compiled_in = &provider_});
    for (const char* name : {"rexui-order_ui", "rexhid-order_input", "rexapu-order_audio"}) {
      list.push_back({.name = rex::ModuleName(name), .is_on_demand = true});
    }
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(
        GetInput().GetSettings().drivers.SetText(rex::SettingLayer::kTitle, "rexhid-order_input"));
    if (names_audio) {
      REX_TRY_VOID(
          GetAudio().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexapu-order_audio"));
    }
    if (dirty) {
      REX_TRY_VOID(GetAudio().GetSettings().mute.SetText(rex::SettingLayer::kTitle, "true"));
    }
    if (names_ui) {
      REX_TRY_VOID(
          GetUI().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "rexui-order_ui"));
    }
    return rex::Ok();
  }

 private:
  rex::test::TempFolder folder_{"rex_order_"};
  rex::apu::AudioStreamID stream_{};
  OrderProvider provider_;
};

}  // namespace

REX_TEST_CASE("a plain app is headless only when the user asks", "[app][app][modules]") {
  g_events.clear();
  {
    OrderApp app;
    REQUIRE(app.Start());
    CHECK_FALSE(app.Headless());
    app.Finish();
  }
  {
    OrderApp app;
    app.args = {"--ui.driver=none"};
    REQUIRE(app.Start());
    CHECK(app.Headless());
    app.Finish();
  }
}

REX_TEST_CASE("systems stop in reverse start order", "[app][app][modules]") {
  g_events.clear();
  OrderApp app;
  app.names_ui = true;
  app.names_audio = true;
  REQUIRE(app.Start());
  app.Finish();
  const std::vector<std::string> expected = {"init input",  "init audio",     "init ui",
                                             "shutdown ui", "shutdown audio", "shutdown input"};
  CHECK(g_events == expected);
}

REX_TEST_CASE("a driver on demand loads only when its setting names it", "[app][app][modules]") {
  g_events.clear();
  {
    OrderApp app;
    REQUIRE(app.Start());
    app.Finish();
    CHECK(g_events == std::vector<std::string>{"init input", "shutdown input"});
  }
  g_events.clear();
  {
    OrderApp app;
    app.names_ui = true;
    REQUIRE(app.Start());
    app.Finish();
    CHECK(g_events ==
          std::vector<std::string>{"init input", "init ui", "shutdown ui", "shutdown input"});
  }
  g_events.clear();
  {
    OrderApp app;
    app.names_audio = true;
    REQUIRE(app.Start());
    app.Finish();
    CHECK(g_events ==
          std::vector<std::string>{"init input", "init audio", "shutdown audio", "shutdown input"});
  }
}

REX_TEST_CASE("a system that fails to init is stopped once and the earlier ones are stopped",
              "[app][app][modules]") {
  g_events.clear();
  OrderApp app;
  app.names_ui = true;
  app.names_audio = true;
  rex::test_ui::g_ui.open_fails = true;
  CHECK_FALSE(app.Start());
  app.Finish();
  const std::vector<std::string> expected = {"init input",  "init audio",     "init ui",
                                             "shutdown ui", "shutdown audio", "shutdown input"};
  CHECK(g_events == expected);
}

REX_TEST_CASE("a second app in one process starts from default systems", "[app][app][modules]") {
  {
    OrderApp first;
    first.dirty = true;
    REQUIRE(first.Start());
    CHECK(first.GetAudio().GetSettings().mute.Get());
    CHECK(first.GetAudio().GetStats().open_streams == 1);
    first.Finish();
  }
  OrderApp second;
  REQUIRE(second.Start());
  CHECK_FALSE(second.GetAudio().GetSettings().mute.Get());
  CHECK(second.GetAudio().GetStats().open_streams == 0);
  second.Finish();
}

}  // namespace system_modules_tests

REX_TEST_CASE("app harness: a body that throws system_error fails the test case",
              "[app][!shouldfail]") {
  (void)rex::test::RunInInit([] {
    throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                            "the harness body failed");
  });
}

REX_TEST_CASE("app harness: a body failure keeps the text of a system_error", "[app]") {
  rex::test::BodyFailure failure;
  try {
    throw std::system_error(std::make_error_code(std::errc::invalid_argument),
                            "the harness body failed");
  } catch (...) {
    failure.Capture();
  }
  CHECK(static_cast<bool>(failure));
  CHECK(failure.GetText().find("the harness body failed") != std::string::npos);
}

namespace reload_tests {

namespace {

constexpr std::array<rex::CLIAction, 1> kReloadActions = {
    REX_CLI_TOOL_ACTION(reloadtool, "Requests a reload."),
};

class CoreCounter final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_counter"))

  rex::Result<void> Connect(rex::IInterfaceFactory&) override {
    ++connects;
    return rex::Ok();
  }
  void Disconnect() override { ++disconnects; }

  int connects = 0;
  int disconnects = 0;
};

class FailingInit final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_failing"))

  rex::Result<void> Init() override {
    return rex::Err<void>(rex::ErrorCategory::kModule, "reload start refused");
  }
};

class OtherCore final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_other_core"))
};

class ReloadOnShutdown final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_on_shutdown"))

  void Shutdown() override { rex::app::RequestReload(); }
};

CoreCounter g_counter;
FailingInit g_failing;
ReloadOnShutdown g_reload_on_shutdown;

struct Script {
  int runs = 0;
  int reload_runs = 1;
  bool fail_first_start = false;
  bool fail_second_start = false;
  bool reload_after_failure = false;
  bool end_early = false;
  bool reload_in_module_shutdown = false;
  bool restart_first = false;
  bool restart_too = false;
  rex::i32 shutdown_code = 0;
  std::vector<int> reached_run;
  std::filesystem::path root;
};

Script g_script;

class ReloadApp : public TestApp {
 protected:
  std::span<const rex::CLIAction> GetActions() const override { return kReloadActions; }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(TestApp::OnConfigure(settings));
    if (g_script.end_early) {
      rex::app::RequestReload();
      rex::app::RequestShutdown(0);
    }
    if (!g_script.root.empty()) {
      REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, g_script.root.string()));
    }
    return rex::Ok();
  }

  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = TestApp::DeclareModules();
    list.push_back({.name = g_counter.GetName(),
                    .is_required = true,
                    .keep_on_reload = true,
                    .compiled_in = &g_counter});
    if ((g_script.fail_second_start && g_script.runs == 2) ||
        (g_script.fail_first_start && g_script.runs == 1)) {
      list.push_back({.name = g_failing.GetName(), .is_required = true, .compiled_in = &g_failing});
    }
    if (g_script.reload_in_module_shutdown) {
      list.push_back({.name = g_reload_on_shutdown.GetName(),
                      .is_required = true,
                      .compiled_in = &g_reload_on_shutdown});
    }
    return list;
  }

  [[nodiscard]] rex::Result<rex::i32> OnToolAction(const rex::CLIActionMatch&) override {
    rex::app::RequestReload();
    return 0;
  }
};

int ReloadEntry(const rex::CLIArgList& args) {
  ReloadApp app;
  const int run = ++g_script.runs;
  if (app.Init(args)) {
    g_script.reached_run.push_back(run);
    rex::log::Message marker;
    marker.category = "core";
    const std::string text = std::format("reload marker run {}", run);
    marker.text = text;
    REX_LOGGER().Emit(marker);
    if (g_script.shutdown_code != 0) {
      rex::app::RequestShutdown(g_script.shutdown_code);
    }
    if (g_script.restart_first) {
      rex::app::RequestRestart();
    }
    if (run <= g_script.reload_runs) {
      rex::app::RequestReload();
      if (g_script.restart_too) {
        rex::app::RequestRestart();
      }
    }
    app.Run();
  } else if (g_script.reload_after_failure) {
    rex::app::RequestReload();
  }
  return app.Shutdown();
}

struct ReloadFixture : Fixture {
  ReloadFixture() {
    g_script = {};
    g_counter.connects = 0;
    g_counter.disconnects = 0;
  }
};

std::vector<std::filesystem::path> LogFilesOf(const std::filesystem::path& root) {
  std::vector<std::filesystem::path> files;
  std::error_code error;
  if (!std::filesystem::exists(root / "logs", error)) {
    return files;
  }
  for (const auto& entry : std::filesystem::directory_iterator(root / "logs")) {
    files.push_back(entry.path());
  }
  return files;
}

class GetterApp final : public TestApp {
 public:
  using App::FindPrivateInterfaceFactory;
  using App::FindUI;
};

bool CoreListAccepted() {
  OtherCore other;
  rex::Config config;
  config.modules = {{.name = other.GetName(),
                     .is_required = true,
                     .keep_on_reload = true,
                     .compiled_in = &other}};
  const bool accepted = rex::Init(config).has_value();
  rex::Shutdown();
  return accepted;
}

}  // namespace

REX_TEST_CASE_METHOD(ReloadFixture,
                     "RequestReload ends the run and a second app starts with the same core",
                     "[app][app]") {
  const int code = rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(code == 0);
  CHECK(g_script.runs == 2);
  CHECK(g_script.reached_run == std::vector<int>{1, 2});
  CHECK(g_counter.connects == 1);
  CHECK(g_counter.disconnects == 1);
}

REX_TEST_CASE_METHOD(ReloadFixture, "the App Find getters return null after Shutdown",
                     "[app][app]") {
  GetterApp app;
  REQUIRE(app.Init(Args()));
  CHECK(app.FindUI() != nullptr);
  CHECK(app.FindPrivateInterfaceFactory() != nullptr);
  app.Shutdown();
  CHECK(app.FindUI() == nullptr);
  CHECK(app.FindPrivateInterfaceFactory() == nullptr);
}

REX_TEST_CASE_METHOD(ReloadFixture, "a reload keeps the log file", "[app][app]") {
  const rex::test::TempFolder shared("rex_reload_log_");
  g_script.root = shared.path;
  rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(g_script.runs == 2);
  const auto files = LogFilesOf(shared.path);
  REQUIRE(files.size() == 1);
  const std::string text = rex::test::ReadText(files.front());
  CHECK(text.find("reload marker run 1") != std::string::npos);
  CHECK(text.find("reload marker run 2") != std::string::npos);
}

REX_TEST_CASE_METHOD(ReloadFixture, "RequestReload in a tool run starts no second run",
                     "[app][app]") {
  const int code = rex::app::detail::RunEntry(&ReloadEntry, Args({"--reloadtool"}), {});
  CHECK(code == 0);
  CHECK(g_script.runs == 1);
}

REX_TEST_CASE_METHOD(ReloadFixture, "RequestRestart wins over RequestReload", "[app][app]") {
  g_script.restart_too = true;
  rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(g_script.runs == 1);
  CHECK(std::ranges::find(g_events, "relaunch") != g_events.end());

  g_script = {};
  g_script.restart_too = true;
  g_events.clear();
  rex::app::detail::SetRelaunchForTest(&FakeRelaunch, false);
  rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(g_script.runs == 1);
  CHECK(std::ranges::find(g_events, "relaunch") == g_events.end());
}

REX_TEST_CASE_METHOD(ReloadFixture,
                     "a second run whose start fails exits with the failure code and stops core",
                     "[app][app]") {
  g_script.fail_second_start = true;
  const int code = rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(code == 1);
  CHECK(g_script.runs == 2);
  CHECK(g_script.reached_run == std::vector<int>{1});
  CHECK(g_counter.disconnects == 1);
  CHECK(CoreListAccepted());
}

REX_TEST_CASE_METHOD(ReloadFixture,
                     "a reload requested after a failed first start starts no second run",
                     "[app][app]") {
  g_script.fail_first_start = true;
  g_script.reload_after_failure = true;
  const int code = rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(code == 1);
  CHECK(g_script.runs == 1);
  CHECK(g_counter.disconnects == 1);
  CHECK(CoreListAccepted());
}

REX_TEST_CASE_METHOD(ReloadFixture,
                     "a reload requested before a run ended early starts no second run",
                     "[app][app]") {
  g_script.end_early = true;
  g_script.reload_runs = 0;
  const int code = rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(code == 0);
  CHECK(g_script.runs == 1);
  CHECK(g_counter.disconnects == 1);
  CHECK(CoreListAccepted());
}

REX_TEST_CASE_METHOD(ReloadFixture,
                     "a reload requested from a module Shutdown during Stop starts no second run",
                     "[app][app]") {
  g_script.reload_in_module_shutdown = true;
  g_script.reload_runs = 0;
  const int code = rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(code == 0);
  CHECK(g_script.runs == 1);
  CHECK(g_counter.connects == 1);
  CHECK(g_counter.disconnects == 1);
  CHECK(CoreListAccepted());
}

REX_TEST_CASE_METHOD(ReloadFixture, "a requested exit code is kept when a reload follows",
                     "[app][app]") {
  g_script.shutdown_code = 3;
  const int code = rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(code == 3);
  CHECK(g_script.runs == 1);
  CHECK(CoreListAccepted());
}

REX_TEST_CASE_METHOD(ReloadFixture,
                     "a reload requested after a restart starts no second run without relaunch",
                     "[app][app]") {
  rex::app::detail::SetRelaunchForTest(&FakeRelaunch, false);
  g_script.restart_first = true;
  rex::app::detail::RunEntry(&ReloadEntry, Args(), {});
  CHECK(g_script.runs == 1);
  CHECK(std::ranges::find(g_events, "relaunch") == g_events.end());
  CHECK(CoreListAccepted());
}

REX_TEST_CASE_METHOD(ReloadFixture,
                     "an app that requests a reload outside RunEntry stops core when destroyed",
                     "[app][app]") {
  {
    TestApp app;
    REQUIRE(app.Init(Args()));
    rex::app::RequestReload();
    app.Shutdown();
  }
  CHECK(CoreListAccepted());
}

}  // namespace reload_tests
