/**
 * @file        tests/unit/app/early_settings_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "object_app.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/app/app.h>
#include <rex/cli.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/platform/process.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>

#include "app/stream_capture.h"
#include "temp_folder.h"

namespace {

/** Sets or unsets an environment variable and restores the earlier value when it ends. */
class EnvironmentScope {
 public:
  EnvironmentScope(std::string name, std::optional<std::string_view> value)
      : name_(std::move(name)), previous_(rex::platform::GetEnvironmentValue(name_)) {
    if (value) {
      REQUIRE(rex::platform::SetEnvironmentValue(name_, *value));
    } else {
      (void)rex::platform::UnsetEnvironmentValue(name_);
    }
  }

  ~EnvironmentScope() {
    if (previous_) {
      (void)rex::platform::SetEnvironmentValue(name_, *previous_);
    } else {
      (void)rex::platform::UnsetEnvironmentValue(name_);
    }
  }

  EnvironmentScope(const EnvironmentScope&) = delete;
  EnvironmentScope& operator=(const EnvironmentScope&) = delete;

 private:
  std::string name_;
  std::optional<std::string> previous_;
};

/** A code module that keeps the log settings as they are when the modules connect. */
class ConnectWatcher final : public rex::IModule {
 public:
  bool console = true;
  std::string level;
  std::string level_default;
  rex::SettingLayer level_layer = rex::SettingLayer::kLock;
  std::string file_name;

  std::string_view GetName() const override { return "connect_watcher"; }

  rex::Result<void> Connect(rex::IInterfaceFactory&) override {
    rex::Logger& logger = REX_LOGGER();
    console = logger.console.Get();
    file_name = logger.file_name.Get();
    level = logger.level.Get();
    level_default = logger.level.GetDefaultText();
    level_layer = logger.level.GetLayer();
    return rex::Ok();
  }

  void Disconnect() override {}
  rex::Result<void> Init() override { return rex::Ok(); }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view, rex::u32) override { return nullptr; }
};

class EarlyApp final : public rex::test::ObjectApp<rex::app::App> {
 public:
  EarlyApp() : ObjectApp("early_app") {}

  rex::test::TempFolder folder{"rex_early_app_"};
  ConnectWatcher watcher;
  bool write_root = true;
  std::optional<std::string> title_level;
  bool title_level_written = false;

 protected:
  void OnRegisterModules(std::vector<rex::IModule*>& modules) override {
    ObjectApp::OnRegisterModules(modules);
    modules.push_back(&watcher);
  }

  [[nodiscard]] rex::Result<void> OnConfigure(rex::SettingsRegistry&) override {
    if (write_root) {
      REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder.path.string()));
    }
    if (title_level) {
      title_level_written =
          static_cast<bool>(REX_LOGGER().level.SetText(rex::SettingLayer::kTitle, *title_level));
    }
    return rex::Ok();
  }
};

rex::CLIArgList Args(std::vector<std::string> args = {}) {
  return rex::CLIArgList::Parse(args);
}

}  // namespace

REX_TEST_CASE("The console is off while the modules load when the environment turns it off",
              "[app]") {
  REQUIRE(REX_LOGGER().console.Reset());
  EnvironmentScope console("REX_LOG_CONSOLE", "0");
  EarlyApp app;
  REQUIRE(app.Init(Args()));
  CHECK_FALSE(app.watcher.console);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("The console is off while the modules load when the command line turns it off",
              "[app]") {
  REQUIRE(REX_LOGGER().console.Reset());
  EnvironmentScope console("REX_LOG_CONSOLE", "1");
  EarlyApp app;
  REQUIRE(app.Init(Args({"--no-log.console"})));
  CHECK_FALSE(app.watcher.console);
  CHECK_FALSE(REX_LOGGER().console.Get());
  CHECK(REX_LOGGER().console.GetLayer() == rex::SettingLayer::kCommandLine);
  CHECK(app.Shutdown() == 0);
}

#if !defined(_WIN32)
REX_TEST_CASE("An app with the console off through the environment writes nothing to stdout",
              "[app]") {
  REQUIRE(REX_LOGGER().console.Reset());
  EnvironmentScope console("REX_LOG_CONSOLE", "0");
  rex::test::TempFolder streams("rex_early_streams_");
  EarlyApp app;
  rex::test::StreamCapture capture(streams.path);
  REQUIRE(capture.IsStarted());
  const bool started = static_cast<bool>(app.Init(Args()));
  const int code = app.Shutdown();
  capture.Stop();
  REQUIRE(started);
  CHECK(code == 0);
  CHECK(capture.Out().empty());
}
#endif

REX_TEST_CASE("A setting given early keeps its compiled default and ends at its real layer",
              "[app]") {
  EnvironmentScope level("REX_LOG_LEVEL", "warn");
  EarlyApp app;
  REQUIRE(app.Init(Args({"--log.level=error"})));
  CHECK(app.watcher.level == "error");
  CHECK(app.watcher.level_layer == rex::SettingLayer::kDefault);
  CHECK(app.watcher.level_default == "info");
  CHECK(REX_LOGGER().level.Get() == "error");
  CHECK(REX_LOGGER().level.GetLayer() == rex::SettingLayer::kCommandLine);
  CHECK(REX_LOGGER().level.GetDefaultText() == "info");
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("A title write in OnConfigure to a setting given early succeeds and loses", "[app]") {
  EarlyApp app;
  app.title_level = "debug";
  REQUIRE(app.Init(Args({"--log.level=error"})));
  CHECK(app.title_level_written);
  CHECK(REX_LOGGER().level.Get() == "error");
  CHECK(REX_LOGGER().level.GetLayer() == rex::SettingLayer::kCommandLine);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("Both reads take the same variable for a name with an underscore", "[app]") {
  EnvironmentScope file_name("REX_LOG_FILE_NAME", "early_name");
  EarlyApp app;
  REQUIRE(app.Init(Args()));
  CHECK(app.watcher.file_name == "early_name");
  CHECK(REX_LOGGER().file_name.Get() == "early_name");
  CHECK(REX_LOGGER().file_name.GetLayer() == rex::SettingLayer::kEnvironment);
  CHECK(app.Shutdown() == 0);
}

REX_TEST_CASE("app.root from the environment does not fail Init", "[app]") {
  rex::test::TempFolder env_root("rex_early_root_");
  EnvironmentScope root("REX_APP_ROOT", env_root.path.string());
  EarlyApp app;
  REQUIRE(app.Init(Args()));
  CHECK(app.root.Get() == env_root.path);
  CHECK(app.root.GetLayer() == rex::SettingLayer::kEnvironment);
  CHECK(app.Shutdown() == 0);
}
