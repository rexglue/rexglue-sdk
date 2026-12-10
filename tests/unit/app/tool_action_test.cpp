/**
 * @file        tests/unit/app/tool_action_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "object_app.h"

#include <array>
#include <filesystem>
#include <format>
#include <span>
#include <fstream>
#include <regex>
#include <string>
#include <string_view>
#include <vector>

#include <rex/app/app.h>
#include <rex/app/title_app.h>
#include <rex/app_info.h>
#include <rex/cli.h>
#include <rex/driver_module.h>
#include <rex/filesystem/file_system_factory.h>
#include <rex/logging/log_category.h>
#include <rex/logging/logger.h>
#include <rex/path_settings.h>
#include <rex/kernel/recompiled_module.h>
#include <rex/platform/process.h>
#include <rex/ppc/image.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>

#include "app/lifecycle.h"
#include "app/stream_capture.h"
#include "kernel/title_fixture.h"
#include "temp_folder.h"

namespace {

constexpr std::array<rex::CLIAction, 3> kActions = {
    REX_CLI_TOOL_ACTION(write - docs, "Writes the docs to a folder."),
    REX_CLI_TOOL_ACTION(prepare, "Prepares the content.", rex::CLIToolOption::kInstanceLock,
                        rex::CLIToolOption::kLogFile),
    REX_CLI_ACTION(verbose, "Logs more."),
};

static_assert(kActions[0].name == "write-docs" && kActions[0].tool &&
              kActions[0].tool_options.IsEmpty());
static_assert(kActions[1].tool && kActions[1].tool_options.Has(rex::CLIToolOption::kInstanceLock) &&
              kActions[1].tool_options.Has(rex::CLIToolOption::kLogFile));
static_assert(!kActions[2].tool && kActions[2].tool_options.IsEmpty());

constexpr std::array<rex::CLIAction, 2> kDuplicateActions = {
    REX_CLI_ACTION(verbose, "Logs more."),
    REX_CLI_ACTION(verbose, "Logs even more."),
};

rex::kernel::RecompiledModule& NoCode() {
  static rex::kernel::RecompiledModule code("no_code", rex::ppc::PPCImage{});
  return code;
}

rex::CLIArgList Args(std::vector<std::string> args = {}) {
  return rex::CLIArgList::Parse(args);
}

std::string ToolName(const rex::CLIActionHit* hit) {
  return hit ? std::string(hit->action.name) : std::string();
}

bool HasNoRequirements(const rex::AppSysRequirements& needs) {
  return needs.graphics_family == rex::GraphicsFamily::kNone && !needs.audio && !needs.input &&
         !needs.ui;
}

std::vector<std::filesystem::path> LogFiles(const std::filesystem::path& root) {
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

rex::i32 g_boxes = 0;

void CountBox(rex::MessageType, std::string_view) {
  ++g_boxes;
}

struct BoxScope {
  BoxScope() {
    g_boxes = 0;
    previous = rex::detail::SetMessageBoxForTest(&CountBox);
  }
  ~BoxScope() { rex::detail::SetMessageBoxForTest(previous); }

  BoxScope(const BoxScope&) = delete;
  BoxScope& operator=(const BoxScope&) = delete;

  rex::detail::MessageBoxFunction previous;
};

class ToolApp : public rex::test::ObjectApp<rex::app::App> {
 public:
  ToolApp() : ObjectApp("tool_app") {}

  rex::test::TempFolder folder{"rex_tool_app_"};
  std::string lock_name;
  rex::i32 code = 0;
  bool fail_tool = false;
  bool shutdown_in_configure = false;
  std::string warn_text;
  std::vector<std::string> late_names;
  std::filesystem::path save_to;

  std::string tool_in_configure = "unset";
  bool title_console_refused = false;
  bool title_file_refused = false;
  bool saved = false;
  std::string tool_in_handler;
  std::string tool_in_shutdown = "unset";
  std::vector<std::string> actions_seen;
  rex::i32 init_runs = 0;
  rex::i32 tool_runs = 0;
  bool modules_started = false;
  bool files_found = false;
  bool driver_found = true;
  bool no_requirements = false;

 protected:
  std::span<const rex::CLIAction> GetActions() const override { return kActions; }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder.path.string()));
    REX_TRY_VOID(single_instance.SetText(rex::SettingLayer::kTitle, lock_name));
    tool_in_configure = ToolName(FindToolAction());
    title_console_refused =
        !REX_LOGGER().console.SetText(rex::SettingLayer::kTitle, "true").has_value();
    title_file_refused = !REX_LOGGER().file.SetText(rex::SettingLayer::kTitle, "true").has_value();
    if (shutdown_in_configure) {
      rex::app::RequestShutdown(0);
    }
    return rex::Ok();
  }

  [[nodiscard]] rex::Result<void> OnAction(const rex::CLIActionHit& hit) override {
    actions_seen.emplace_back(hit.action.name);
    return rex::Ok();
  }

  [[nodiscard]] rex::Result<void> OnInit() override {
    ++init_runs;
    return rex::Ok();
  }

  [[nodiscard]] rex::Result<rex::i32> OnToolAction(const rex::CLIActionHit& hit) override {
    ++tool_runs;
    tool_in_handler = ToolName(FindToolAction());
    modules_started = GetPhase() == rex::app::AppPhase::kRunning;
    files_found = REX_INTERFACE(rex::filesystem::IFileSystemFactory) != nullptr;
    driver_found = REX_INTERFACE(rex::IDriverModule) != nullptr;
    if (const rex::IAppInfo* info = REX_INTERFACE(rex::IAppInfo)) {
      no_requirements = HasNoRequirements(info->GetRequirements());
    }
    if (!warn_text.empty()) {
      REXLOG_WARN("{}", warn_text);
    }
    for (const std::string& name : late_names) {
      CHECK(REX_SETTINGS().SetText(rex::SettingLayer::kFile, name, "1").has_value());
    }
    if (!save_to.empty()) {
      saved = REX_SETTINGS().Save(save_to).has_value();
    }
    if (fail_tool) {
      return rex::Err<rex::i32>(rex::ErrorCategory::kIO,
                                std::format("{} could not be written", hit.action.name));
    }
    return code;
  }

  void OnShutdown() override { tool_in_shutdown = ToolName(FindToolAction()); }
};

class NoHandlerApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  NoHandlerApp() : ObjectApp("no_handler_app") {}

  rex::test::TempFolder folder{"rex_no_handler_app_"};

 protected:
  std::span<const rex::CLIAction> GetActions() const override { return kActions; }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    return root.SetText(rex::SettingLayer::kTitle, folder.path.string());
  }
};

class TitleToolApp final : public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  TitleToolApp() : ObjectApp("title_tool_app", NoCode()) { rex::test::ResetTitleSettings(); }

  rex::test::TempFolder folder{"rex_title_tool_app_"};
  rex::i32 tool_runs = 0;
  bool driver_found = true;
  bool no_requirements = false;
  bool has_window = true;

 protected:
  std::span<const rex::CLIAction> GetActions() const override { return kActions; }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, ""));
    return root.SetText(rex::SettingLayer::kTitle, folder.path.string());
  }

  [[nodiscard]] rex::Result<rex::i32> OnToolAction(const rex::CLIActionHit&) override {
    ++tool_runs;
    driver_found = REX_INTERFACE(rex::IDriverModule) != nullptr;
    if (const rex::IAppInfo* info = REX_INTERFACE(rex::IAppInfo)) {
      no_requirements = HasNoRequirements(info->GetRequirements());
    }
    has_window = GetUI().HasWindow();
    return 4;
  }
};

class RejectingApp final : public rex::test::ObjectApp<rex::app::TitleApp> {
 public:
  RejectingApp() : ObjectApp("rejecting_app", NoCode()) { rex::test::ResetTitleSettings(); }

  rex::test::TempFolder folder{"rex_rejecting_app_"};
  bool duplicate_actions = false;

 protected:
  std::span<const rex::CLIAction> GetActions() const override {
    if (duplicate_actions) {
      return kDuplicateActions;
    }
    return std::span<const rex::CLIAction>(kActions).subspan(2);
  }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    REX_TRY_VOID(REX_PATHS().config_file.SetText(rex::SettingLayer::kTitle, ""));
    return root.SetText(rex::SettingLayer::kTitle, folder.path.string());
  }

  [[nodiscard]] rex::Result<void> OnAction(const rex::CLIActionHit& hit) override {
    return rex::Err(rex::ErrorCategory::kConfig, std::format("{} needs a value", hit.action.name));
  }
};

std::vector<std::string> WarningTexts(rex::log::LogCaptureSink& sink) {
  std::vector<rex::log::CapturedMessage> entries;
  sink.CopySince(0, entries);
  std::vector<std::string> texts;
  for (const auto& entry : entries) {
    if (entry.level == rex::log::Level::kWarn &&
        (entry.text.contains("unknown setting") || entry.text == "handler ran")) {
      texts.push_back(entry.text);
    }
  }
  return texts;
}

}  // namespace

REX_TEST_CASE("FindToolAction is null in a game run", "[app]") {
  ToolApp app;
  REQUIRE(app.Init(Args({"--verbose"})));
  CHECK(app.FindToolAction() == nullptr);
  CHECK(app.tool_in_configure.empty());
  CHECK(app.init_runs == 1);
  CHECK(app.tool_runs == 0);
  CHECK(app.Shutdown() == 0);
  CHECK(app.tool_in_shutdown.empty());
}

REX_TEST_CASE("FindToolAction answers in OnConfigure, OnToolAction and OnShutdown", "[app]") {
  ToolApp app;
  REQUIRE(app.Init(Args({"--write-docs=out"})));
  CHECK(app.tool_in_configure == "write-docs");
  CHECK(app.tool_in_handler == "write-docs");
  REQUIRE(app.FindToolAction() != nullptr);
  CHECK(app.FindToolAction()->option.value == "out");
  CHECK(app.Shutdown() == 0);
  CHECK(app.tool_in_shutdown == "write-docs");
  CHECK(app.FindToolAction() != nullptr);
}

REX_TEST_CASE("Two tool actions on one command line fail Init", "[app]") {
  ToolApp app;
  auto started = app.Init(Args({"--write-docs", "--prepare"}));
  REQUIRE_FALSE(started);
  CHECK(started.error().message.contains("more than one tool action"));
  CHECK(app.tool_in_configure == "unset");
  CHECK(app.tool_runs == 0);
  CHECK(app.Shutdown() == 64);
}

REX_TEST_CASE("OnAction runs for another action and not for the tool action", "[app]") {
  ToolApp app;
  REQUIRE(app.Init(Args({"--verbose", "--write-docs"})));
  CHECK(app.actions_seen == std::vector<std::string>{"verbose"});
  CHECK(app.tool_runs == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("OnToolAction runs once in place of OnInit after the modules start", "[app]") {
  ToolApp app;
  REQUIRE(app.Init(Args({"--write-docs"})));
  CHECK(app.init_runs == 0);
  CHECK(app.tool_runs == 1);
  CHECK(app.modules_started);
  CHECK(app.files_found);
  CHECK(rex::app::IsShutdownRequested());
  app.Run();
  CHECK(app.init_runs == 0);
  CHECK(app.tool_runs == 1);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("Shutdown returns the exit code of OnToolAction", "[app]") {
  ToolApp app;
  app.code = 7;
  REQUIRE(app.Init(Args({"--write-docs"})));
  app.Run();
  CHECK(app.Shutdown() == 7);
}

REX_TEST_CASE("An OnToolAction error fails Init with no message box", "[app]") {
  BoxScope boxes;
  ToolApp app;
  app.fail_tool = true;
  auto started = app.Init(Args({"--write-docs"}));
  REQUIRE_FALSE(started);
  CHECK(started.error().message == "write-docs could not be written");
  CHECK(app.Shutdown() == 1);
  CHECK(g_boxes == 0);
}

REX_TEST_CASE("A tool run takes no instance lock unless the action declares it", "[app]") {
  auto held = rex::platform::InstanceLock::Acquire("rex-tool-action-test");
  REQUIRE(held);
  {
    ToolApp app;
    app.lock_name = "rex-tool-action-test";
    REQUIRE(app.Init(Args({"--write-docs"})));
    CHECK(app.tool_runs == 1);
    CHECK(app.Shutdown() == 0);
  }
  {
    ToolApp app;
    app.lock_name = "rex-tool-action-test";
    REQUIRE_FALSE(app.Init(Args({"--prepare"})));
    CHECK(app.tool_runs == 0);
    CHECK(app.Shutdown() == 75);
  }
}

REX_TEST_CASE("A tool run opens a log file only when the action declares it", "[app]") {
  {
    ToolApp app;
    REQUIRE(app.Init(Args({"--write-docs"})));
    CHECK(app.Shutdown() == 0);
    CHECK(LogFiles(app.folder.path).empty());
  }
  {
    ToolApp app;
    REQUIRE(app.Init(Args({"--prepare"})));
    CHECK(app.Shutdown() == 0);
    const auto files = LogFiles(app.folder.path);
    REQUIRE(files.size() == 1);
    CHECK(files[0].filename().string().starts_with("tool_app"));
  }
}

REX_TEST_CASE("A title app runs a tool action with no driver and no window", "[app]") {
  TitleToolApp app;
  REQUIRE(app.Init(Args({"--write-docs"})));
  CHECK(app.tool_runs == 1);
  CHECK_FALSE(app.driver_found);
  CHECK(app.no_requirements);
  CHECK_FALSE(app.has_window);
  CHECK(app.LaunchTitle());
  app.Run();
  CHECK(app.Shutdown() == 4);
}

REX_TEST_CASE("A tool run sees no driver and no requirements", "[app]") {
  ToolApp app;
  REQUIRE(app.Init(Args({"--write-docs"})));
  CHECK_FALSE(app.driver_found);
  CHECK(app.no_requirements);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A shutdown requested in OnConfigure ends a tool run before the handler", "[app]") {
  ToolApp app;
  app.shutdown_in_configure = true;
  REQUIRE(app.Init(Args({"--write-docs"})));
  CHECK(app.tool_in_configure == "write-docs");
  CHECK(app.tool_runs == 0);
  CHECK(app.init_runs == 0);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A declared tool action with no handler fails with the stated error", "[app]") {
  NoHandlerApp app;
  auto started = app.Init(Args({"--write-docs"}));
  REQUIRE_FALSE(started);
  CHECK(started.error().message ==
        "the app declares the tool action 'write-docs' and does not handle it");
  CHECK(app.Shutdown() == 1);
}

REX_TEST_CASE("A tool run locks the console log and the log file off", "[app]") {
  ToolApp app;
  REQUIRE(app.Init(Args({"--write-docs"})));
  CHECK(app.title_console_refused);
  CHECK(app.title_file_refused);
  CHECK(REX_LOGGER().console.GetLayer() == rex::SettingLayer::kLock);
  CHECK(REX_LOGGER().file.GetLayer() == rex::SettingLayer::kLock);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A tool action that declares the log file leaves log.file open to writes", "[app]") {
  ToolApp app;
  REQUIRE(app.Init(Args({"--prepare"})));
  CHECK(app.title_console_refused);
  CHECK_FALSE(app.title_file_refused);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A settings save in a tool run writes neither log.console nor log.file", "[app]") {
  ToolApp app;
  app.save_to = app.folder.path / "saved.toml";
  REQUIRE(app.Init(Args({"--write-docs"})));
  CHECK(app.saved);
  CHECK(app.Shutdown() == 0);
  std::ifstream in(app.save_to, std::ios::binary);
  REQUIRE(in);
  const std::regex log_entry(R"(^\s*(console|file)\s*=)");
  for (std::string line; std::getline(in, line);) {
    INFO(line);
    CHECK_FALSE(std::regex_search(line, log_entry));
  }
}

REX_TEST_CASE("A tool run turns the console log off", "[app]") {
  REQUIRE(REX_LOGGER().console.SetText(rex::SettingLayer::kRuntime, "true"));
  ToolApp app;
  REQUIRE(app.Init(Args({"--write-docs", "--log.console=true"})));
  CHECK_FALSE(REX_LOGGER().console.Get());
  CHECK(app.Shutdown() == 0);
}

#if !defined(_WIN32)
REX_TEST_CASE("A tool run writes no log line to stdout and warnings to stderr", "[app]") {
  REQUIRE(REX_LOGGER().console.SetText(rex::SettingLayer::kRuntime, "true"));
  rex::test::TempFolder streams("rex_tool_streams_");
  ToolApp app;
  app.warn_text = "tool warn line";
  rex::test::StreamCapture capture(streams.path);
  REQUIRE(capture.IsStarted());
  const bool started = static_cast<bool>(app.Init(Args({"--write-docs"})));
  REXLOG_INFO("tool info line");
  const int code = app.Shutdown();
  capture.Stop();
  REQUIRE(started);
  CHECK(code == 0);
  CHECK(capture.Out().empty());
  CHECK(rex::test::CountOf(capture.Err(), "tool warn line") == 1);
  CHECK(rex::test::CountOf(capture.Err(), "tool info line") == 0);
}

REX_TEST_CASE("A successful tool run writes nothing to stderr", "[app]") {
  rex::test::TempFolder streams("rex_tool_quiet_streams_");
  ToolApp app;
  rex::test::StreamCapture capture(streams.path);
  REQUIRE(capture.IsStarted());
  const bool started = static_cast<bool>(app.Init(Args({"--write-docs"})));
  const int code = app.Shutdown();
  capture.Stop();
  REQUIRE(started);
  CHECK(code == 0);
  CHECK(capture.Err().empty());
  CHECK(capture.Out().empty());
}

REX_TEST_CASE("A tool run writes a reported error to stderr once", "[app]") {
  BoxScope boxes;
  rex::test::TempFolder streams("rex_tool_streams_");
  ToolApp app;
  app.fail_tool = true;
  rex::test::StreamCapture capture(streams.path);
  REQUIRE(capture.IsStarted());
  const bool started = static_cast<bool>(app.Init(Args({"--write-docs"})));
  const int code = app.Shutdown();
  capture.Stop();
  CHECK_FALSE(started);
  CHECK(code == 1);
  CHECK(rex::test::CountOf(capture.Err(), "write-docs could not be written") == 1);
  CHECK(capture.Out().empty());
  CHECK(g_boxes == 0);
}
#endif

REX_TEST_CASE("A failed tool run reports an unknown setting before the handler and not after",
              "[app]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  ToolApp app;
  app.code = 3;
  app.warn_text = "handler ran";
  app.late_names = {"late.thing"};
  REQUIRE(app.Init(Args({"--write-docs", "--nope.thing=1"})));
  CHECK(app.Shutdown() == 3);
  sink_guard.Reset();
  const std::vector<std::string> warnings = WarningTexts(sink);
  REQUIRE(warnings.size() == 2);
  CHECK(warnings[0].contains("unknown setting 'nope.thing' from CommandLine"));
  CHECK(warnings[1] == "handler ran");
}

REX_TEST_CASE("A successful tool run reports a name that became unknown in the handler once",
              "[app]") {
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  ToolApp app;
  app.warn_text = "handler ran";
  app.late_names = {"late.thing", "nope.thing"};
  REQUIRE(app.Init(Args({"--write-docs", "--nope.thing=1"})));
  CHECK(app.Shutdown() == 0);
  sink_guard.Reset();
  const std::vector<std::string> warnings = WarningTexts(sink);
  REQUIRE(warnings.size() == 3);
  CHECK(warnings[0].contains("unknown setting 'nope.thing' from CommandLine"));
  CHECK(warnings[1] == "handler ran");
  CHECK(warnings[2].contains("unknown setting 'late.thing' from Config"));
}

#if !defined(_WIN32)
REX_TEST_CASE("A failed tool run ends on the error of the handler", "[app]") {
  BoxScope boxes;
  rex::test::TempFolder streams("rex_tool_streams_");
  ToolApp app;
  app.fail_tool = true;
  rex::test::StreamCapture capture(streams.path);
  REQUIRE(capture.IsStarted());
  const bool started = static_cast<bool>(app.Init(Args({"--write-docs", "--nope.thing=1"})));
  const int code = app.Shutdown();
  capture.Stop();
  CHECK_FALSE(started);
  CHECK(code == 1);
  const std::string err = capture.Err();
  const size_t warning = err.find("unknown setting 'nope.thing'");
  const size_t failure = err.rfind("write-docs could not be written");
  REQUIRE(warning != std::string::npos);
  REQUIRE(failure != std::string::npos);
  CHECK(warning < failure);
  CHECK(rex::test::CountOf(err, "unknown setting 'nope.thing'") == 1);
}
#endif

REX_TEST_CASE("A command line error ends Init with no message box", "[app]") {
  BoxScope boxes;
  {
    RejectingApp app;
    auto started = app.Init(Args({"--verbose"}));
    REQUIRE_FALSE(started);
    CHECK(started.error().message == "verbose needs a value");
    CHECK(app.Shutdown() == 64);
  }
  {
    RejectingApp app;
    app.duplicate_actions = true;
    auto started = app.Init(Args({}));
    REQUIRE_FALSE(started);
    CHECK(started.error().message.contains("declared twice"));
    CHECK(app.Shutdown() == 64);
  }
  CHECK(g_boxes == 0);
}

#if !defined(_WIN32)
REX_TEST_CASE("A command line error is written to stderr once", "[app]") {
  BoxScope boxes;
  rex::test::TempFolder streams("rex_cli_error_streams_");
  RejectingApp app;
  rex::test::StreamCapture capture(streams.path);
  REQUIRE(capture.IsStarted());
  const bool started = static_cast<bool>(app.Init(Args({"--verbose"})));
  const int code = app.Shutdown();
  capture.Stop();
  CHECK_FALSE(started);
  CHECK(code == 64);
  CHECK(rex::test::CountOf(capture.Err(), "verbose needs a value") == 1);
  CHECK(capture.Out().empty());
  CHECK(g_boxes == 0);
}
#endif
