/**
 * @file        tests/unit/base/init_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include <catch2/benchmark/catch_benchmark.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <rex/gpu/graphics_system.h>
#include <rex/init.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/platform/perf.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui_thread.h>

#include "base/logger_control.h"
#include "base/settings/settings_control.h"
#include "benchmark_pool.h"
#include "file_text.h"
#include "modules/reload_service.h"
#include "modules/test_service.h"
#include "temp_folder.h"

namespace rex::test::init_test {

REX_DECLARE_INTERFACE(IInitExample, 1)
  virtual int GetValue() const = 0;
};

}  // namespace rex::test::init_test

namespace {

using rex::test::ITestService;
using rex::test::init_test::IInitExample;

using Events = std::vector<std::string>;

class PreInitCounter final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("pre_init_counter"))

  [[nodiscard]] rex::Result<void> PreInit(rex::IModuleManager&) override {
    ++pre_inits;
    return rex::Ok();
  }
  [[nodiscard]] rex::Result<void> Init() override {
    ++inits;
    return rex::Ok();
  }

  int pre_inits = 0;
  int inits = 0;
};

class InitModule final : public rex::Module, public IInitExample {
 public:
  InitModule(std::string name, Events& events, bool serves)
      : name_(std::move(name)), events_(events), serves_(serves) {}

  const rex::ModuleName& GetName() const override { return module_name_; }
  rex::ModuleRequirements GetRequirements() const override { return {required, init_after, {}}; }
  std::span<const rex::InterfaceType> GetServedInterfaces() const override {
    static constexpr rex::InterfaceType kServed[] = {IInitExample::kInterface};
    return serves_ ? std::span<const rex::InterfaceType>(kServed)
                   : std::span<const rex::InterfaceType>();
  }
  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    events_.push_back("connect " + name_);
    kept = &factory;
    return {};
  }
  void Disconnect() override { events_.push_back("disconnect " + name_); }
  rex::Result<void> Init() override {
    events_.push_back("init " + name_);
    service_at_init = kept ? kept->Get<ITestService>() : nullptr;
    if (fail_init) {
      return rex::Err(rex::ErrorCategory::kModule, "refused init");
    }
    return {};
  }
  void Shutdown() override {
    events_.push_back("shutdown " + name_);
    if (on_shutdown) {
      on_shutdown();
    }
  }
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    if (serves_ && answers && name == IInitExample::kInterface.name &&
        version == IInitExample::kInterface.version) {
      ++asked;
      return static_cast<IInitExample*>(this);
    }
    return nullptr;
  }
  int GetValue() const override { return 1; }

  int asked = 0;
  bool answers = true;
  bool fail_init = false;
  std::function<void()> on_shutdown;
  std::vector<rex::InterfaceType> required;
  std::vector<rex::InterfaceType> init_after;
  rex::IInterfaceFactory* kept = nullptr;
  ITestService* service_at_init = nullptr;

 private:
  std::string name_;
  rex::ModuleName module_name_{name_};
  Events& events_;
  bool serves_;
};

class CoreSettings final : public rex::SettingOwner {
 public:
  REX_SETTING(rex::i32, level, 5, "The value the reload tests set at the runtime layer");
  REX_SETTING(rex::i32, startup, 1, "An init only value", rex::kInitOnly);

  CoreSettings() : SettingOwner("reloadcore") {}
};

class CoreModule final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("reload_core"))

  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    ++connects;
    connected = true;
    registry = factory.Get<rex::ISettingsRegistry>();
    return registry->Register(settings);
  }
  void Disconnect() override {
    ++disconnects;
    connected = false;
    registry->Unregister(settings);
  }
  rex::Result<void> Init() override {
    ++inits;
    return {};
  }
  void Shutdown() override { ++shutdowns; }

  CoreSettings settings;
  rex::ISettingsRegistry* registry = nullptr;
  int connects = 0;
  int disconnects = 0;
  int inits = 0;
  int shutdowns = 0;
  bool connected = false;
};

/** A module compiled into the program that starts with it. */
rex::DeclaredModule Required(rex::IModule& module) {
  return {.name = module.GetName(), .is_required = true, .compiled_in = &module};
}

/** A required module compiled into the program that stays across a reload. */
rex::DeclaredModule Kept(rex::IModule& module) {
  return {.name = module.GetName(),
          .is_required = true,
          .keep_on_reload = true,
          .compiled_in = &module};
}

/** A required module library. */
rex::DeclaredModule Library(const char* name) {
  return {.name = rex::ModuleName(name), .is_required = true};
}

/** A required module library that stays across a reload. */
rex::DeclaredModule KeptLibrary(const char* name) {
  return {.name = rex::ModuleName(name), .is_required = true, .keep_on_reload = true};
}

/** The private interfaces of the systems, taken at plugin selection. */
struct Controls {
  rex::ISettingsRegistryControl* settings = nullptr;
  rex::ILoggerControl* logger = nullptr;
};

void CaptureControls(rex::Config& config, Controls& controls) {
  config.on_connected = [&controls](rex::IInterfaceFactory&,
                                    rex::IInterfaceFactory& private_factory) -> rex::Result<void> {
    controls.settings = private_factory.Get<rex::ISettingsRegistryControl>();
    controls.logger = private_factory.Get<rex::ILoggerControl>();
    return rex::Ok();
  };
}

std::vector<std::filesystem::path> FilesUnder(const std::filesystem::path& folder) {
  std::vector<std::filesystem::path> files;
  for (const auto& entry : std::filesystem::recursive_directory_iterator(folder)) {
    if (entry.is_regular_file()) {
      files.push_back(entry.path());
    }
  }
  return files;
}

}  // namespace

REX_TEST_CASE("UnloadNonCoreModules keeps the core modules connected and inited", "[base][init]") {
  Events events;
  CoreModule core;
  InitModule a("a", events, true);
  rex::Config config;
  config.modules = {Kept(core), Required(a)};
  REQUIRE(rex::Init(config));
  REQUIRE(REX_INTERFACE(IInitExample) != nullptr);
  rex::UnloadNonCoreModules();
  CHECK(core.connects == 1);
  CHECK(core.inits == 1);
  CHECK(core.disconnects == 0);
  CHECK(core.shutdowns == 0);
  CHECK(core.connected);
  CHECK(REX_INTERFACE(IInitExample) == nullptr);
  CHECK(events.back() == "disconnect a");
  rex::Shutdown();
  CHECK_FALSE(core.connected);
}

REX_TEST_CASE("Init after UnloadNonCoreModules starts the modules above core again",
              "[base][init]") {
  Events events;
  CoreModule core;
  InitModule a("a", events, true);
  InitModule b("b", events, true);
  rex::Config config;
  config.modules = {Kept(core), Required(a)};
  REQUIRE(rex::Init(config));
  rex::UnloadNonCoreModules();
  events.clear();
  config.modules = {Kept(core), Required(b)};
  REQUIRE(rex::Init(config));
  const Events expected = {"connect b", "init b"};
  CHECK(events == expected);
  CHECK(REX_INTERFACE(IInitExample) == static_cast<IInitExample*>(&b));
  CHECK(core.connects == 1);
  CHECK(core.inits == 1);
  rex::Shutdown();
}

REX_TEST_CASE("a setting value and the log file survive UnloadNonCoreModules", "[base][init]") {
  const rex::test::TempFolder folder;
  CoreModule core;
  Controls controls;
  rex::Config config;
  config.modules = {Kept(core)};
  CaptureControls(config, controls);
  REQUIRE(rex::Init(config));
  REQUIRE(controls.logger->OpenFile(folder.path, "reload"));
  REQUIRE(core.settings.level.Set(rex::SettingLayer::kRuntime, 9));
  const std::vector<std::filesystem::path> before = FilesUnder(folder.path);
  REQUIRE(before.size() == 1);
  rex::UnloadNonCoreModules();
  REQUIRE(rex::Init(config));
  CHECK(core.settings.level.Get() == 9);
  const std::string marker = "reload marker after the second Init";
  rex::log::Message message;
  message.category = "core";
  message.text = marker;
  REX_LOGGER().Emit(message);
  REX_LOGGER().Flush();
  CHECK(FilesUnder(folder.path) == before);
  CHECK(rex::test::ReadText(before.front()).find(marker) != std::string::npos);
  rex::Shutdown();
}

#ifdef REX_TEST_PERF_COUNTERS_BUILD
REX_TEST_CASE("a reload keeps the counters CSV open and its run info", "[base]") {
  const rex::test::TempFolder folder;
  const std::filesystem::path csv = folder.path / "counters.csv";
  CoreModule core;
  rex::Config config;
  config.modules = {Kept(core)};
  REQUIRE(rex::Init(config));
  rex::UnloadNonCoreModules();
  REQUIRE(REX_SETTINGS().SetText("perf.counters_csv", csv.string()));
  REQUIRE(rex::Init(config));
  rex::platform::SetRunInfo("kept_key", "1");
  for (int i = 0; i < 2; ++i) {
    rex::platform::SnapshotFrameCounters();
    rex::platform::WriteCSVLogRow();
  }
  rex::UnloadNonCoreModules();
  REQUIRE(rex::Init(config));
  for (int i = 0; i < 2; ++i) {
    rex::platform::SnapshotFrameCounters();
    rex::platform::WriteCSVLogRow();
  }
  rex::platform::SetRunInfo("closed_key", "1");
  rex::Shutdown();

  std::vector<std::string> lines;
  const std::string text = rex::test::ReadText(csv);
  for (size_t start = 0; start < text.size();) {
    const size_t end = text.find('\n', start);
    lines.push_back(text.substr(start, end == std::string::npos ? end : end - start));
    start = end == std::string::npos ? text.size() : end + 1;
  }
  REQUIRE(lines.size() == 5);
  CHECK(lines[0].starts_with("frame_index,"));
  for (size_t row = 1; row < lines.size(); ++row) {
    CHECK(lines[row].starts_with(std::to_string(row - 1) + ","));
  }
  std::filesystem::path info = csv;
  info += ".info";
  const std::string info_text = rex::test::ReadText(info);
  CHECK(info_text.find("kept_key") != std::string::npos);
  CHECK(info_text.find("closed_key") != std::string::npos);
}
#endif

REX_TEST_CASE("UnloadNonCoreModules lifts the init-only freeze", "[base][init]") {
  CoreModule core;
  Controls controls;
  rex::Config config;
  config.modules = {Kept(core)};
  CaptureControls(config, controls);
  REQUIRE(rex::Init(config));
  controls.settings->Freeze(rex::SettingMode::kInitOnly);
  CHECK_FALSE(core.settings.startup.Set(rex::SettingLayer::kRuntime, 2));
  rex::UnloadNonCoreModules();
  CHECK(core.settings.startup.Set(rex::SettingLayer::kRuntime, 3));
  CHECK(core.settings.startup.Get() == 3);
  rex::Shutdown();
}

REX_TEST_CASE("Init after UnloadNonCoreModules refuses another core list", "[base][init]") {
  Events events;
  CoreModule core;
  InitModule other("other_core", events, false);
  rex::Config config;
  config.modules = {Kept(core)};
  REQUIRE(rex::Init(config));
  rex::UnloadNonCoreModules();
  config.modules = {Kept(other)};
  auto started = rex::Init(config);
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("other_core") != std::string::npos);
  CHECK(started.error().message.find("reload_core") != std::string::npos);
  config.modules = {Kept(core), KeptLibrary("rexmodule-test-good")};
  started = rex::Init(config);
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("rexmodule-test-good") != std::string::npos);
  CHECK(core.connected);
  rex::Shutdown();
}

REX_TEST_CASE("a failed run start after UnloadNonCoreModules keeps core held", "[base][init]") {
  Events events;
  CoreModule core;
  InitModule a("a", events, false);
  InitModule b("b", events, true);
  rex::Config config;
  config.modules = {Kept(core), Required(a)};
  REQUIRE(rex::Init(config));
  rex::UnloadNonCoreModules();
  b.fail_init = true;
  config.modules = {Kept(core), Required(b)};
  events.clear();
  auto started = rex::Init(config);
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("refused init") != std::string::npos);
  const Events failed = {"connect b", "init b", "disconnect b"};
  CHECK(events == failed);
  CHECK(REX_INTERFACE(IInitExample) == nullptr);
  CHECK(core.connected);
  CHECK(core.disconnects == 0);
  CHECK(core.shutdowns == 0);
  b.fail_init = false;
  REQUIRE(rex::Init(config));
  CHECK(core.connects == 1);
  rex::Shutdown();
  CHECK(core.disconnects == 1);
  CHECK(core.shutdowns == 1);
}

REX_TEST_CASE("rex::Init reports a missing library before any module connects", "[base][init]") {
  Events events;
  InitModule a("a", events, false);
  rex::Config config;
  config.modules = {Required(a), Library("rexmod-test-nomodule-missing")};
  auto started = rex::Init(config);
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("not found") != std::string::npos);
  CHECK(std::ranges::find(events, "connect a") == events.end());
  rex::Shutdown();
}

REX_TEST_CASE("a module compiled in starts at its place in the module list", "[base][init]") {
  Events events;
  InitModule middle("middle", events, false);
  middle.required = {ITestService::kInterface};
  rex::Config config;
  config.modules = {KeptLibrary("rexmodule-test-good"), Kept(middle),
                    KeptLibrary("rexmodule-test-reload")};
  REQUIRE(rex::Init(config));
  CHECK(REX_INTERFACE(ITestService) != nullptr);
  CHECK(REX_INTERFACE(rex::test::IReloadService) != nullptr);
  const Events expected = {"connect middle", "init middle"};
  CHECK(events == expected);
  rex::Shutdown();
}

REX_TEST_CASE("a module compiled in takes the place of the library of its name", "[base][init]") {
  Events events;
  InitModule replacement("rexmodule-test-reload", events, false);
  rex::Config config;
  config.modules = {Required(replacement)};
  REQUIRE(rex::Init(config));
  CHECK(REX_INTERFACE(rex::test::IReloadService) == nullptr);
  const Events expected = {"connect rexmodule-test-reload", "init rexmodule-test-reload"};
  CHECK(events == expected);
  rex::Shutdown();
}

REX_TEST_CASE("rex::Init refuses a module compiled in under another name", "[base][init]") {
  Events events;
  InitModule a("a", events, false);
  rex::Config config;
  config.modules = {{.name = rex::ModuleName("b"), .is_required = true, .compiled_in = &a}};
  const auto started = rex::Init(config);
  REQUIRE_FALSE(started);
  CHECK(started.error().message ==
        "the module list has 'b', and the module compiled in has the name 'a'");
  CHECK(events.empty());
  rex::Shutdown();
}

REX_TEST_CASE("a module compiled in that is not required starts only when it is loaded",
              "[base][init]") {
  Events events;
  InitModule driver("driver", events, true);
  rex::Config config;
  config.modules = {{.name = driver.GetName(), .compiled_in = &driver}};
  REQUIRE(rex::Init(config));
  CHECK(events.empty());
  rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);
  REQUIRE(modules != nullptr);
  REQUIRE(modules->Load(driver.GetName()));
  const Events expected = {"connect driver", "init driver"};
  CHECK(events == expected);
  rex::Shutdown();
}

REX_TEST_CASE("UnloadNonCoreModules keeps the libraries above core mapped until Shutdown",
              "[base][init]") {
  rex::Config config;
  config.modules = {Library("rexmodule-test-reload")};
  REQUIRE(rex::Init(config));
  auto* service = REX_INTERFACE(rex::test::IReloadService);
  REQUIRE(service != nullptr);
  std::unique_ptr<rex::test::IReloadObject> held = service->MakeObject();
  rex::UnloadNonCoreModules();
  CHECK(REX_INTERFACE(rex::test::IReloadService) == nullptr);
  held.reset();
  CHECK(service->GetDestroyedCount() == 1);
  rex::Shutdown();
  REQUIRE(rex::Init(config));
  service = REX_INTERFACE(rex::test::IReloadService);
  REQUIRE(service != nullptr);
  CHECK(service->GetConnectCount() == 1);
  CHECK(service->GetDestroyedCount() == 0);
  rex::Shutdown();
}

REX_TEST_CASE(
    "Init after UnloadNonCoreModules closes the libraries above core before it loads modules",
    "[base][init]") {
  rex::Config config;
  config.modules = {Library("rexmodule-test-reload")};
  REQUIRE(rex::Init(config));
  auto* service = REX_INTERFACE(rex::test::IReloadService);
  REQUIRE(service != nullptr);
  std::unique_ptr<rex::test::IReloadObject> held = service->MakeObject();
  rex::UnloadNonCoreModules();
  held.reset();
  REQUIRE(rex::Init(config));
  service = REX_INTERFACE(rex::test::IReloadService);
  REQUIRE(service != nullptr);
  CHECK(service->GetConnectCount() == 1);
  CHECK(service->GetDestroyedCount() == 0);
  rex::Shutdown();
}

REX_TEST_CASE("a core library stays connected across UnloadNonCoreModules", "[base][init]") {
  rex::Config config;
  config.modules = {KeptLibrary("rexmodule-test-reload")};
  REQUIRE(rex::Init(config));
  auto* service = REX_INTERFACE(rex::test::IReloadService);
  REQUIRE(service != nullptr);
  CHECK(service->GetConnectCount() == 1);
  rex::UnloadNonCoreModules();
  REQUIRE(rex::Init(config));
  service = REX_INTERFACE(rex::test::IReloadService);
  REQUIRE(service != nullptr);
  CHECK(service->GetConnectCount() == 1);
  rex::Shutdown();
}

REX_TEST_CASE(
    "a module above core sees the API interfaces while UnloadNonCoreModules shuts it down",
    "[base][init]") {
  Events events;
  InitModule a("a", events, true);
  bool seen = false;
  a.on_shutdown = [&] { seen = REX_INTERFACE(IInitExample) != nullptr; };
  rex::Config config;
  config.modules = {Required(a)};
  REQUIRE(rex::Init(config));
  rex::UnloadNonCoreModules();
  CHECK(seen);
  rex::Shutdown();
}

REX_TEST_CASE("a module cannot be registered while the modules above core are unloaded",
              "[base][init]") {
  Events events;
  CoreModule core;
  InitModule a("a", events, false);
  rex::Config config;
  config.modules = {Kept(core)};
  REQUIRE(rex::Init(config));
  rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);
  REQUIRE(modules != nullptr);
  rex::UnloadNonCoreModules();
  CHECK_FALSE(modules->Register(a));
  CHECK(events.empty());
  REQUIRE(rex::Init(config));
  CHECK(modules->Register(a));
  CHECK(modules->Load(a.GetName()));
  rex::Shutdown();
}

REX_TEST_CASE("Shutdown after UnloadNonCoreModules ends both sessions", "[base][init]") {
  CoreModule core;
  rex::Config config;
  config.modules = {Kept(core)};
  REQUIRE(rex::Init(config));
  REQUIRE(core.settings.level.Set(rex::SettingLayer::kRuntime, 9));
  rex::UnloadNonCoreModules();
  rex::Shutdown();
  CHECK_FALSE(core.connected);
  REQUIRE(rex::Init(config));
  CHECK(core.settings.level.Get() == 5);
  rex::Shutdown();
}

REX_TEST_CASE("rex::Init loads exactly the listed modules in order", "[base][init]") {
  Events events;
  InitModule a("a", events, false);
  InitModule b("b", events, false);
  rex::Config config;
  config.modules = {Required(a), Required(b)};
  REQUIRE(rex::Init(config));
  CHECK(REX_INTERFACE(rex::gpu::IGraphicsSystem) == nullptr);
  rex::Shutdown();
  const Events expected = {"connect a",  "connect b",  "init a",       "init b",
                           "shutdown b", "shutdown a", "disconnect b", "disconnect a"};
  CHECK(events == expected);
}

REX_TEST_CASE("rex::Init starts a module listed before the module it requires after it",
              "[base][init]") {
  Events events;
  InitModule user("user", events, false);
  InitModule server("server", events, true);
  user.required = {IInitExample::kInterface};
  rex::Config config;
  config.modules = {Required(user), Required(server)};
  REQUIRE(rex::Init(config));
  rex::Shutdown();
  const Events expected = {"connect server",  "connect user",     "init server",
                           "init user",       "shutdown user",    "shutdown server",
                           "disconnect user", "disconnect server"};
  CHECK(events == expected);
}

REX_TEST_CASE("rex::Init starts a module listed first after the module it inits after",
              "[base][init]") {
  Events events;
  InitModule user("user", events, false);
  InitModule server("server", events, true);
  user.init_after = {IInitExample::kInterface};
  rex::Config config;
  config.modules = {Required(user), Required(server)};
  REQUIRE(rex::Init(config));
  rex::Shutdown();
  const Events expected = {"connect server",  "connect user",     "init server",
                           "init user",       "shutdown user",    "shutdown server",
                           "disconnect user", "disconnect server"};
  CHECK(events == expected);
}

REX_TEST_CASE("rex::Init accepts the same modules listed in the order they require",
              "[base][init]") {
  Events events;
  InitModule user("user", events, false);
  InitModule server("server", events, true);
  user.required = {IInitExample::kInterface};
  rex::Config config;
  config.modules = {Required(server), Required(user)};
  REQUIRE(rex::Init(config));
  rex::Shutdown();
}

REX_TEST_CASE("rex::Shutdown leaves no module loaded", "[base][init]") {
  Events events;
  InitModule a("a", events, true);
  rex::Config config;
  config.modules = {Required(a)};
  REQUIRE(rex::Init(config));
  CHECK(REX_INTERFACE(IInitExample) != nullptr);
  rex::Shutdown();
  CHECK(REX_INTERFACE(IInitExample) == nullptr);
  CHECK(events.back() == "disconnect a");
  rex::Shutdown();
  REQUIRE(rex::Init(config));
  rex::Shutdown();
}

REX_TEST_CASE("a program that lists no rexgpu never loads it", "[base][init]") {
  bool graphics_seen = true;
  rex::Config config;
  config.on_connected = [&](rex::IInterfaceFactory& factory,
                            rex::IInterfaceFactory&) -> rex::Result<void> {
    graphics_seen = factory.Get<rex::gpu::IGraphicsSystem>() != nullptr;
    return rex::Ok();
  };
  REQUIRE(rex::Init(config));
  CHECK_FALSE(graphics_seen);
  CHECK(REX_INTERFACE(rex::gpu::IGraphicsSystem) == nullptr);
  rex::Shutdown();
}

REX_TEST_CASE("rex::Init runs on_connected after the modules connect and before they init",
              "[base][init]") {
  Events events;
  InitModule a("a", events, false);
  rex::Config config;
  config.modules = {Required(a)};
  config.on_connected = [&](rex::IInterfaceFactory&, rex::IInterfaceFactory&) -> rex::Result<void> {
    events.push_back("callback");
    return rex::Ok();
  };
  REQUIRE(rex::Init(config));
  const Events expected = {"connect a", "callback", "init a"};
  CHECK(events == expected);
  rex::Shutdown();
}

REX_TEST_CASE("pre_init false starts the modules without their PreInit", "[base][init]") {
  PreInitCounter module;
  rex::Config config;
  config.modules = {Required(module)};
  config.pre_init = false;
  REQUIRE(rex::Init(config));
  CHECK(module.pre_inits == 0);
  CHECK(module.inits == 1);
  rex::Shutdown();
  config.pre_init = true;
  REQUIRE(rex::Init(config));
  CHECK(module.pre_inits == 1);
  CHECK(module.inits == 2);
  rex::Shutdown();
}

REX_TEST_CASE("a callback error stops rex::Init before any module inits", "[base][init]") {
  Events events;
  InitModule a("a", events, false);
  rex::Config config;
  config.modules = {Required(a)};
  config.on_connected = [](rex::IInterfaceFactory&, rex::IInterfaceFactory&) -> rex::Result<void> {
    return rex::Err(rex::ErrorCategory::kConfig, "refused");
  };
  auto started = rex::Init(config);
  REQUIRE_FALSE(started);
  CHECK(started.error().message == "refused");
  const Events expected = {"connect a", "disconnect a"};
  CHECK(events == expected);
  rex::Shutdown();
}

REX_TEST_CASE("AppInterfaces::Get never returns a private interface", "[base][init]") {
  Events events;
  InitModule a("a", events, true);
  rex::Config config;
  config.modules = {Required(a)};
  REQUIRE(rex::Init(config));
  CHECK(REX_INTERFACE(rex::ISettingsRegistryControl) == nullptr);
  CHECK(REX_INTERFACE(IInitExample) != nullptr);
  rex::Shutdown();
}

REX_TEST_CASE("the private factory of Init finds the interfaces the public one hides",
              "[base][init]") {
  Events events;
  InitModule a("a", events, true);
  rex::Config config;
  config.modules = {Required(a)};
  rex::ISettingsRegistryControl* public_found = nullptr;
  bool selected = false;
  rex::ISettingsRegistryControl* private_found = nullptr;
  config.on_connected = [&](rex::IInterfaceFactory& factory,
                            rex::IInterfaceFactory& private_factory) -> rex::Result<void> {
    selected = true;
    public_found = factory.Get<rex::ISettingsRegistryControl>();
    private_found = private_factory.Get<rex::ISettingsRegistryControl>();
    return rex::Ok();
  };
  REQUIRE(rex::Init(config));
  CHECK(selected);
  CHECK(public_found == nullptr);
  CHECK(private_found != nullptr);
  rex::Shutdown();
}

REX_TEST_CASE("rex::ShutdownModules leaves AppInterfaces::Get null and the modules disconnected",
              "[base][init]") {
  Events events;
  InitModule a("a", events, true);
  rex::Config config;
  config.modules = {Required(a)};
  rex::ShutdownModules();
  CHECK(events.empty());
  REQUIRE(rex::Init(config));
  CHECK(REX_INTERFACE(IInitExample) != nullptr);
  rex::ShutdownModules();
  CHECK(REX_INTERFACE(IInitExample) == nullptr);
  const Events stopped = {"connect a", "init a", "shutdown a", "disconnect a"};
  CHECK(events == stopped);
  rex::ShutdownModules();
  rex::Shutdown();
  CHECK(events == stopped);
}

REX_TEST_CASE("REX_INTERFACE keeps a found interface until the app changes", "[base][init]") {
  Events events;
  InitModule a("a", events, true);
  rex::Config config;
  config.modules = {Required(a)};
  REQUIRE(rex::Init(config));
  IInitExample* first = REX_INTERFACE(IInitExample);
  const int asked = a.asked;
  CHECK(first != nullptr);
  CHECK(REX_INTERFACE(IInitExample) == first);
  CHECK(a.asked == asked);

  rex::detail::ResetAppInterfaces();
  CHECK(REX_INTERFACE(IInitExample) == first);
  CHECK(a.asked == asked + 1);
  rex::Shutdown();
  CHECK(REX_INTERFACE(IInitExample) == nullptr);

  InitModule b("b", events, true);
  config.modules = {Required(b)};
  REQUIRE(rex::Init(config));
  CHECK(REX_INTERFACE(IInitExample) == static_cast<IInitExample*>(&b));
  CHECK(b.asked == 1);
  rex::Shutdown();
}

REX_TEST_CASE("REX_INTERFACE does not keep a missing interface", "[base][init]") {
  Events events;
  InitModule a("a", events, true);
  a.answers = false;
  rex::Config config;
  config.modules = {Required(a)};
  REQUIRE(rex::Init(config));
  CHECK(REX_INTERFACE(IInitExample) == nullptr);
  a.answers = true;
  CHECK(REX_INTERFACE(IInitExample) != nullptr);
  rex::Shutdown();
}

REX_TEST_CASE("REX_INTERFACE lookup cost", "[base][init][benchmark]") {
  using rex::test::Caller;
  using rex::test::ThreadPool;
  constexpr size_t kCalls = 20000;
  Events events;
  InitModule a("a", events, true);
  rex::Config config;
  config.modules = {Required(a)};
  REQUIRE(rex::Init(config));
  REQUIRE(REX_INTERFACE(IInitExample) == static_cast<IInitExample*>(&a));

  const auto pool = [](int count, bool lookup) {
    return std::make_unique<ThreadPool>(count, [lookup](int, Caller*) {
      std::uintptr_t sum = 0;
      for (size_t i = 0; i < kCalls; ++i) {
        sum += lookup ? reinterpret_cast<std::uintptr_t>(REX_INTERFACE(IInitExample)) : i;
      }
      Catch::Benchmark::keep_memory(&sum);
    });
  };
  auto none_one = pool(1, false);
  auto none_four = pool(4, false);
  auto lookup_one = pool(1, true);
  auto lookup_four = pool(4, true);
  BENCHMARK("baseline: no lookup, 1 thread, 20000 calls") {
    none_one->Run();
  };
  BENCHMARK("baseline: no lookup, 4 threads, 20000 calls each") {
    none_four->Run();
  };
  BENCHMARK("REX_INTERFACE, 1 thread, 20000 calls") {
    lookup_one->Run();
  };
  BENCHMARK("REX_INTERFACE, 4 threads, 20000 calls each") {
    lookup_four->Run();
  };
  rex::Shutdown();
}

namespace {

/** A UI system that counts the calls it takes. */
class CountingUIModule final : public rex::Module, public rex::IUIThread {
 public:
  REX_MODULE_NAME(rex::ModuleName("counting_ui"))
  REX_SERVES(rex::IUIThread)

  bool IsUIThread() const override { return false; }
  void PostTask(rex::MoveOnlyFunction<void()>) override { ++posts; }
  bool RunSynchronous(rex::MoveOnlyFunction<void()>) override {
    ++waits;
    return true;
  }

  int posts = 0;
  int waits = 0;
};

}  // namespace

REX_TEST_CASE("IUIThread runs on the thread of rex::Init while no UI system runs", "[base][init]") {
  CoreModule core;
  rex::Config config;
  config.modules = {Kept(core)};
  REQUIRE(rex::Init(config));
  rex::IUIThread* ui = REX_INTERFACE(rex::IUIThread);
  REQUIRE(ui != nullptr);
  int ran = 0;
  CHECK(ui->IsUIThread());
  ui->PostTask([&ran] { ++ran; });
  const bool waited = ui->RunSynchronous([&ran] { ++ran; });
  CHECK(waited);
  CHECK(ran == 2);
  bool other_is_ui = true;
  bool other_waited = true;
  std::jthread([&] {
    other_is_ui = ui->IsUIThread();
    ui->PostTask([&ran] { ++ran; });
    other_waited = ui->RunSynchronous([&ran] { ++ran; });
  }).join();
  CHECK_FALSE(other_is_ui);
  CHECK_FALSE(other_waited);
  CHECK(ran == 2);
  rex::Shutdown();
}

REX_TEST_CASE("IUIThread goes to the UI system while it runs", "[base][init]") {
  CoreModule core;
  CountingUIModule module;
  rex::Config config;
  config.modules = {Kept(core), Required(module)};
  REQUIRE(rex::Init(config));
  rex::IUIThread* ui = REX_INTERFACE(rex::IUIThread);
  REQUIRE(ui != nullptr);
  CHECK(ui != static_cast<rex::IUIThread*>(&module));
  int ran = 0;
  ui->PostTask([&ran] { ++ran; });
  const bool waited = ui->RunSynchronous([&ran] { ++ran; });
  CHECK(waited);
  CHECK_FALSE(ui->IsUIThread());
  CHECK(module.posts == 1);
  CHECK(module.waits == 1);
  CHECK(ran == 0);
  rex::UnloadNonCoreModules();
  ui->PostTask([&ran] { ++ran; });
  CHECK(module.posts == 1);
  CHECK(ran == 1);
  rex::Shutdown();
}
