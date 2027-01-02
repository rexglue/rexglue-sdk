/**
 * @file        tests/unit/base/module_manager_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <rex/init.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/setting.h>
#include <rex/settings_registry.h>
#include <rex/ui_thread.h>

#include "base/core_unload.h"
#include "modules/test_service.h"

namespace rex::test::module_manager_test {

REX_DECLARE_INTERFACE(IManagedExample, 1)
  virtual int GetValue() const = 0;
};

}  // namespace rex::test::module_manager_test

namespace {

using rex::test::ITestService;
using rex::test::module_manager_test::IManagedExample;

using Events = std::vector<std::string>;

class ManagedModule final : public rex::Module, public IManagedExample {
 public:
  ManagedModule(std::string name, Events& events, bool serves = true)
      : name_(std::move(name)), events_(events), serves_(serves) {}

  const rex::ModuleName& GetName() const override { return module_name_; }
  std::span<const rex::InterfaceType> GetServedInterfaces() const override {
    static constexpr rex::InterfaceType kServed[] = {IManagedExample::kInterface};
    return serves_ ? std::span<const rex::InterfaceType>(kServed)
                   : std::span<const rex::InterfaceType>();
  }
  rex::ModuleRequirements GetRequirements() const override { return {required, {}, after}; }
  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    events_.push_back("connect " + name_);
    connected = true;
    if (on_connect) {
      on_connect(factory);
    }
    return {};
  }
  void Disconnect() override {
    events_.push_back("disconnect " + name_);
    if (on_disconnect) {
      on_disconnect();
    }
    connected = false;
  }
  rex::Result<void> PreInit(rex::IModuleManager& modules) override {
    events_.push_back("preinit " + name_);
    return on_preinit ? on_preinit(modules) : rex::Ok();
  }
  rex::Result<void> Init() override {
    events_.push_back("init " + name_);
    if (on_init) {
      on_init();
    }
    if (fail_init > 0) {
      --fail_init;
      return rex::Err(rex::ErrorCategory::kModule, "init refused");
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
    return rex::FindModuleInterface<IManagedExample>(*this, name, version);
  }
  int GetValue() const override { return 1; }

  IManagedExample* Served() { return this; }

  /** The number of Init calls that fail. */
  int fail_init = 0;
  bool connected = false;
  std::vector<rex::InterfaceType> required;
  std::vector<rex::ModuleName> after;
  std::function<void(rex::IInterfaceFactory&)> on_connect;
  std::function<rex::Result<void>(rex::IModuleManager&)> on_preinit;
  std::function<void()> on_init;
  std::function<void()> on_shutdown;
  std::function<void()> on_disconnect;

 private:
  std::string name_;
  rex::ModuleName module_name_{name_};
  Events& events_;
  bool serves_;
};

/** Registers and loads a module compiled into the program. */
rex::Result<void> StartModule(rex::IModuleManager& modules, ManagedModule& module) {
  REX_TRY_VOID(modules.Register(module));
  return modules.Load(module.GetName());
}

inline constexpr rex::ModuleName kListener{"listener"};
inline constexpr rex::ModuleName kTitle{"title"};
inline constexpr rex::ModuleName kQueue{"queue"};

/** A module that records the module events it gets. */
class Listener final : public rex::Module, public rex::IModuleEvents {
 public:
  explicit Listener(Events& events) : events_(events) {}
  REX_MODULE_NAME(kListener)
  REX_SERVES(rex::IModuleEvents)

  rex::Result<void> CheckModuleUnload(const rex::ModuleName& name) override {
    events_.push_back("check " + std::string(name.GetText()));
    if (name.GetText() == refuses_unload) {
      return rex::Err(rex::ErrorCategory::kRuntime, "in use");
    }
    return {};
  }
  rex::Result<void> OnModuleLoad(const rex::ModuleName& name) override {
    events_.push_back("loaded " + std::string(name.GetText()));
    if (name.GetText() == refuses_load) {
      return rex::Err(rex::ErrorCategory::kRuntime, "not wanted");
    }
    return {};
  }
  void OnModuleUnload(const rex::ModuleName& name) override {
    events_.push_back("unloading " + std::string(name.GetText()));
    if (on_unload) {
      on_unload(name);
    }
  }

  std::string refuses_unload;
  std::string refuses_load;
  std::function<void(const rex::ModuleName&)> on_unload;

 private:
  Events& events_;
};

/** Reports a loaded title, as rexkernel does. */
class FakeTitle final : public rex::Module, public rex::ICoreUnload {
 public:
  REX_MODULE_NAME(kTitle)
  REX_SERVES(rex::ICoreUnload)

  void OnModulesStop(bool) override {}
  bool IsTitleLoaded() const override { return loaded; }
  void SetTitleEndHandler(std::function<void()> handler) override { ended = std::move(handler); }

  bool IsTitleChanging() const override { return changing; }

  /** Ends the title, as rexkernel does. */
  void End() {
    loaded = false;
    if (ended) {
      ended();
    }
  }

  bool loaded = false;
  bool changing = false;
  std::function<void()> ended;
};

/** A UI thread that holds posted tasks until the test runs them. */
class QueuedUI final : public rex::Module, public rex::IUIThread {
 public:
  REX_MODULE_NAME(kQueue)
  REX_SERVES(rex::IUIThread)

  bool IsUIThread() const override { return true; }
  void PostTask(rex::MoveOnlyFunction<void()> fn) override { tasks.push_back(std::move(fn)); }
  bool RunSynchronous(rex::MoveOnlyFunction<void()> fn) override {
    fn();
    return true;
  }

  void RunTasks() {
    std::vector<rex::MoveOnlyFunction<void()>> run = std::move(tasks);
    tasks.clear();
    for (auto& task : run) {
      task();
    }
  }

  std::vector<rex::MoveOnlyFunction<void()>> tasks;
};

/** Runs rex::Init over modules compiled into the program and ends it at the end of the case. */
class Run {
 public:
  explicit Run(const std::vector<rex::IModule*>& modules = {},
               const std::vector<rex::IModule*>& core = {}) {
    for (rex::IModule* module : core) {
      config.modules.push_back({.name = module->GetName(),
                                .is_required = true,
                                .keep_on_reload = true,
                                .compiled_in = module});
    }
    for (rex::IModule* module : modules) {
      config.modules.push_back(
          {.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
  }
  ~Run() { rex::Shutdown(); }

  rex::Result<void> Start() const { return rex::Init(config); }

  static rex::IModuleManager& Modules() {
    rex::IModuleManager* modules = REX_INTERFACE(rex::IModuleManager);
    REQUIRE(modules != nullptr);
    return *modules;
  }

  rex::Config config;
};

/** A driver of the module list, compiled into the program. */
rex::DeclaredModule Driver(ManagedModule& module) {
  return {.name = module.GetName(), .compiled_in = &module};
}

/** A module on demand of the module list, compiled into the program. */
rex::DeclaredModule OnDemand(ManagedModule& module) {
  return {.name = module.GetName(), .is_on_demand = true, .compiled_in = &module};
}

class ChoiceSettings final : public rex::SettingOwner {
 public:
  REX_SETTING(std::string, driver, "", "The drivers of the test");

  ChoiceSettings() : SettingOwner("modulechoice") {}
};

/** A registered driver setting for the length of a test case. */
struct Choice {
  Choice() { REQUIRE(REX_SETTINGS().Register(settings)); }
  ~Choice() {
    CHECK(settings.driver.Reset());
    REX_SETTINGS().Unregister(settings);
  }

  void Set(rex::SettingLayer layer, std::string_view text) {
    REQUIRE(settings.driver.Reset());
    REQUIRE(settings.driver.SetText(layer, text));
  }

  ChoiceSettings settings;
};

bool Mentions(const rex::Result<void>& result, std::string_view text) {
  return !result && result.error().message.find(text) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("Load is Ok for a running module and kNotFound for an unknown name",
              "[base][module]") {
  Events events;
  ManagedModule first("first", events);
  Run run({&first});
  REQUIRE(run.Start());
  events.clear();
  CHECK(Run::Modules().Load(rex::ModuleName("first")));
  CHECK(events.empty());
  auto unknown = Run::Modules().Load(rex::ModuleName("unknown"));
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error().category == rex::ErrorCategory::kNotFound);
}

REX_TEST_CASE("Load connects, preinits and inits a registered module and a library",
              "[base][module]") {
  Events events;
  ManagedModule first("first", events);
  ManagedModule added("added", events);
  Run run({&first});
  REQUIRE(run.Start());
  events.clear();
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(modules.Register(added));
  CHECK(events.empty());
  REQUIRE(modules.Load(rex::ModuleName("added")));
  CHECK(modules.Load(rex::ModuleName("added")));
  CHECK(events == Events{"connect added", "preinit added", "init added"});
  CHECK(modules.GetInterface<IManagedExample>(rex::ModuleName("added")) == added.Served());

  REQUIRE(modules.Load(rex::ModuleName("rexmodule-test-good")));
  CHECK(modules.GetInterface<ITestService>(rex::ModuleName("rexmodule-test-good")) != nullptr);
  CHECK(REX_INTERFACE(ITestService) != nullptr);

  events.clear();
  rex::Shutdown();
  CHECK(events ==
        Events{"shutdown added", "shutdown first", "disconnect added", "disconnect first"});
}

REX_TEST_CASE("modules a PreInit loads run before it and stop after it", "[base][module]") {
  Events events;
  ManagedModule system("system", events);
  ManagedModule first("first", events);
  ManagedModule second("second", events);
  system.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    REX_TRY_VOID(StartModule(modules, first));
    return StartModule(modules, second);
  };
  bool system_connected_at_disconnect = false;
  first.on_disconnect = [&] { system_connected_at_disconnect = system.connected; };
  Run run({&system});
  REQUIRE(run.Start());
  CHECK(events == Events{"connect system", "preinit system", "connect first", "preinit first",
                         "init first", "connect second", "preinit second", "init second",
                         "init system"});
  events.clear();
  rex::Shutdown();
  CHECK(events == Events{"shutdown system", "shutdown second", "shutdown first",
                         "disconnect second", "disconnect first", "disconnect system"});
  CHECK(system_connected_at_disconnect);
}

REX_TEST_CASE("a failed Load unloads what it loaded, in reverse", "[base][module]") {
  Events events;
  ManagedModule parent("parent", events);
  ManagedModule first("first", events);
  ManagedModule second("second", events);
  parent.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    REX_TRY_VOID(StartModule(modules, first));
    return StartModule(modules, second);
  };
  QueuedUI ui;
  Run run({&ui});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();

  second.fail_init = 1;
  CHECK(Mentions(StartModule(modules, parent), "init refused"));
  ui.RunTasks();
  CHECK(events == Events{"connect parent", "preinit parent", "connect first", "preinit first",
                         "init first", "connect second", "preinit second", "init second",
                         "shutdown first", "disconnect second", "disconnect first",
                         "disconnect parent"});
  CHECK(modules.GetInterface<IManagedExample>(rex::ModuleName("first")) == nullptr);

  events.clear();
  parent.fail_init = 1;
  CHECK(Mentions(modules.Load(rex::ModuleName("parent")), "init refused"));
  ui.RunTasks();
  CHECK(events == Events{"connect parent", "preinit parent", "connect first", "preinit first",
                         "init first", "connect second", "preinit second", "init second",
                         "init parent", "shutdown second", "shutdown first", "disconnect second",
                         "disconnect first", "disconnect parent"});
}

REX_TEST_CASE("a listed module Load started early keeps its modules when the outer Load fails",
              "[base][module]") {
  Events events;
  ManagedModule outer("outer", events);
  ManagedModule listed("listed", events);
  ManagedModule middle("middle", events);
  ManagedModule driver("driver", events);
  rex::Result<void> loaded;
  outer.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    loaded = StartModule(modules, middle);
    return rex::Ok();
  };
  middle.fail_init = 1;
  middle.on_preinit = [&](rex::IModuleManager& modules) {
    return modules.Load(rex::ModuleName("listed"));
  };
  listed.on_preinit = [&](rex::IModuleManager& modules) { return StartModule(modules, driver); };
  Run run({&outer, &listed});
  REQUIRE(run.Start());
  CHECK(Mentions(loaded, "init refused"));
  CHECK(events == Events{"connect outer", "connect listed", "preinit outer", "connect middle",
                         "preinit middle", "preinit listed", "connect driver", "preinit driver",
                         "init driver", "init listed", "init middle", "disconnect middle",
                         "init outer"});
}

REX_TEST_CASE("a listed module that fails when Load starts it early starts in the later pass",
              "[base][module]") {
  Events events;
  ManagedModule outer("outer", events);
  ManagedModule listed("listed", events);
  rex::Result<void> loaded;
  outer.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    loaded = modules.Load(rex::ModuleName("listed"));
    return rex::Ok();
  };
  listed.fail_init = 1;
  Run run({&outer, &listed});
  REQUIRE(run.Start());
  CHECK(Mentions(loaded, "init refused"));
  CHECK(events == Events{"connect outer", "connect listed", "preinit outer", "preinit listed",
                         "init listed", "preinit listed", "init outer", "init listed"});
}

REX_TEST_CASE("modules that load each other fail with their names", "[base][module]") {
  Events events;
  ManagedModule a("a", events);
  ManagedModule b("b", events);
  ManagedModule self("self", events);
  a.on_preinit = [&](rex::IModuleManager& modules) { return StartModule(modules, b); };
  b.on_preinit = [&](rex::IModuleManager& modules) { return modules.Load(rex::ModuleName("a")); };
  self.on_preinit = [&](rex::IModuleManager& modules) {
    return modules.Load(rex::ModuleName("self"));
  };
  Run run;
  REQUIRE(run.Start());
  CHECK(Mentions(StartModule(Run::Modules(), a), "the modules 'a', 'b' load each other"));
  CHECK(Mentions(StartModule(Run::Modules(), self), "module 'self' loads itself"));
}

REX_TEST_CASE("Load and Register fail on another thread", "[base][module]") {
  Events events;
  ManagedModule added("added", events);
  Run run;
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  rex::Result<void> registered;
  rex::Result<void> loaded;
  std::jthread([&] {
    registered = modules.Register(added);
    loaded = modules.Load(rex::ModuleName("rexmodule-test-good"));
  }).join();
  CHECK(Mentions(registered, "rex::IUIThread::RunSynchronous"));
  CHECK(Mentions(loaded, "rex::IUIThread::RunSynchronous"));
  CHECK(events.empty());
}

REX_TEST_CASE("Load is refused outside PreInit, Init and the running program", "[base][module]") {
  Events events;
  ManagedModule core("core", events);
  ManagedModule above("above", events);
  ManagedModule added("added", events);
  ManagedModule late("late", events);
  const rex::ModuleName good("rexmodule-test-good");
  rex::IModuleManager* modules = nullptr;
  Events refused;
  const auto attempt = [&](std::string_view from) {
    if (Mentions(modules->Load(good), "cannot be loaded now")) {
      refused.emplace_back(from);
    }
  };
  core.on_connect = [&](rex::IInterfaceFactory& factory) {
    modules = factory.Get<rex::IModuleManager>();
    attempt("core connect");
    if (!modules->Register(added)) {
      refused.emplace_back("core register");
    }
  };
  core.on_init = [&] { attempt("core init"); };
  above.on_connect = [&](rex::IInterfaceFactory&) { attempt("connect"); };
  above.on_shutdown = [&] { attempt("shutdown"); };
  above.on_disconnect = [&] { attempt("disconnect"); };
  QueuedUI ui;
  Run run({&above, &ui}, {&core});
  REQUIRE(run.Start());
  CHECK(std::ranges::count(events, "preinit core") == 0);
  CHECK(std::ranges::count(events, "preinit above") == 1);
  late.on_connect = [&](rex::IInterfaceFactory&) { attempt("late connect"); };
  late.on_disconnect = [&] { attempt("late disconnect"); };
  late.fail_init = 1;
  CHECK(Mentions(StartModule(Run::Modules(), late), "init refused"));
  ui.RunTasks();
  rex::UnloadNonCoreModules();
  attempt("unloaded");
  CHECK_FALSE(modules->Register(added));
  CHECK(refused == Events{"core connect", "core register", "connect", "core init", "late connect",
                          "late disconnect", "shutdown", "disconnect", "unloaded"});
}

REX_TEST_CASE("Register takes one object for a name and resets with the run", "[base][module]") {
  Events events;
  ManagedModule core("core", events);
  ManagedModule added("added", events);
  ManagedModule twin("added", events);
  ManagedModule other_core("core", events);
  Run run({}, {&core});
  REQUIRE(run.Start());
  CHECK(Run::Modules().Register(added));
  CHECK(Run::Modules().Register(added));
  CHECK(Mentions(Run::Modules().Register(twin), "another module has the name"));
  CHECK(Mentions(Run::Modules().Register(other_core), "another module has the name"));

  rex::UnloadNonCoreModules();
  REQUIRE(run.Start());
  auto loaded = Run::Modules().Load(rex::ModuleName("added"));
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().category == rex::ErrorCategory::kNotFound);
}

REX_TEST_CASE("a PreInit that runs again loads what the changed choice names", "[base][module]") {
  Events events;
  ManagedModule core("core", events);
  ManagedModule system("system", events);
  ManagedModule first("sys-first", events);
  ManagedModule second("sys-second", events);
  std::string choice = "sys-first";
  system.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    REX_TRY_VOID(modules.Register(first));
    REX_TRY_VOID(modules.Register(second));
    const rex::ModuleName names[] = {rex::ModuleName(choice)};
    REX_TRY_VOID(rex::LoadFirstModule<IManagedExample>(modules, names));
    return rex::Ok();
  };
  Run run({&system}, {&core});
  REQUIRE(run.Start());
  CHECK(std::ranges::count(events, "init sys-first") == 1);
  rex::UnloadNonCoreModules();
  choice = "sys-second";
  events.clear();
  REQUIRE(run.Start());
  CHECK(std::ranges::count(events, "init sys-first") == 0);
  CHECK(std::ranges::count(events, "init sys-second") == 1);
}

REX_TEST_CASE("LoadFirstModule takes the next name when a module fails and logs the failure once",
              "[base][module]") {
  Events events;
  ManagedModule failing("sys-b", events);
  ManagedModule good("sys-c", events);
  ManagedModule plain("a", events);
  failing.fail_init = 2;
  Choice choice;
  Run run;
  run.config.modules = {Driver(failing), Driver(good)};
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();

  choice.Set(rex::SettingLayer::kTitle, "sys-b");
  auto refused = rex::LoadFirstModule<IManagedExample>(modules, choice.settings.driver);
  REQUIRE_FALSE(refused);
  CHECK(refused.error().message.find("init refused") != std::string::npos);

  rex::log::LogCaptureSink sink;
  {
    auto sink_guard = REX_LOGGER().AddSink(sink);
    choice.Set(rex::SettingLayer::kTitle, " sys-b , sys-c ");
    auto next = rex::LoadFirstModule<IManagedExample>(modules, choice.settings.driver);
    REQUIRE(next);
    CHECK(*next == good.Served());
  }
  std::vector<rex::log::CapturedMessage> lines;
  sink.CopySince(0, lines);
  CHECK(std::ranges::count(lines, refused.error().message, &rex::log::CapturedMessage::text) == 1);

  REQUIRE(modules.Register(plain));
  const rex::ModuleName names[] = {rex::ModuleName("missing"), rex::ModuleName("a")};
  auto listed = rex::LoadFirstModule<IManagedExample>(modules, names);
  REQUIRE(listed);
  CHECK(*listed == plain.Served());
}

REX_TEST_CASE("FindDeclaredModules gives the drivers that serve an interface in list order",
              "[base][module]") {
  Events events;
  ManagedModule required("required", events);
  ManagedModule second("sys-b", events);
  ManagedModule first("sys-a", events);
  ManagedModule other("sys-other", events, false);
  ManagedModule demand("sys-demand", events);
  Run run;
  run.config.modules = {{.name = required.GetName(), .is_required = true, .compiled_in = &required},
                        Driver(second),
                        Driver(other),
                        OnDemand(demand),
                        Driver(first)};
  REQUIRE(run.Start());
  events.clear();
  const std::vector<rex::ModuleName> found =
      Run::Modules().FindDeclaredModules(IManagedExample::kInterface);
  CHECK(found == std::vector<rex::ModuleName>{rex::ModuleName("sys-b"), rex::ModuleName("sys-a")});
  CHECK(events.empty());
}

REX_TEST_CASE("an empty driver setting takes the declared drivers and none loads nothing",
              "[base][module]") {
  Events events;
  ManagedModule first("sys-a", events);
  ManagedModule second("sys-b", events);
  ManagedModule demand("sys-demand", events);
  first.fail_init = 1;
  Choice choice;
  Run run;
  run.config.modules = {Driver(first), Driver(second), OnDemand(demand)};
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();

  choice.Set(rex::SettingLayer::kTitle, "none");
  auto nothing = rex::LoadFirstModule<IManagedExample>(modules, choice.settings.driver);
  REQUIRE(nothing);
  CHECK(*nothing == nullptr);
  CHECK(events.empty());

  choice.Set(rex::SettingLayer::kTitle, "");
  auto loaded = rex::LoadFirstModule<IManagedExample>(modules, choice.settings.driver);
  REQUIRE(loaded);
  CHECK(*loaded == second.Served());

  const auto all = rex::LoadAllModules<IManagedExample>(modules, choice.settings.driver);
  CHECK(all.interfaces == std::vector<IManagedExample*>{first.Served(), second.Served()});
  CHECK(all.errors.empty());
  CHECK(std::ranges::count(events, "init sys-demand") == 0);

  choice.Set(rex::SettingLayer::kTitle, "sys-demand");
  auto demanded = rex::LoadFirstModule<IManagedExample>(modules, choice.settings.driver);
  REQUIRE(demanded);
  CHECK(*demanded == demand.Served());
}

REX_TEST_CASE("a name that is not in the module list fails from every layer but the config file",
              "[base][module]") {
  Events events;
  ManagedModule first("sys-a", events);
  ManagedModule demand("sys-demand", events);
  Choice choice;
  Run run;
  run.config.modules = {Driver(first), OnDemand(demand)};
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  events.clear();
  for (const rex::SettingLayer layer : {rex::SettingLayer::kTitle, rex::SettingLayer::kEnvironment,
                                        rex::SettingLayer::kCommandLine}) {
    choice.Set(layer, "sys-a,nosuch");
    auto loaded = rex::LoadFirstModule<IManagedExample>(modules, choice.settings.driver);
    REQUIRE_FALSE(loaded);
    CHECK(loaded.error().category == rex::ErrorCategory::kConfig);
    CHECK(loaded.error().message ==
          "modulechoice.driver gives 'nosuch', which is not a module of this program. The "
          "modules for this setting are sys-a, sys-demand");
    const auto all = rex::LoadAllModules<IManagedExample>(modules, choice.settings.driver);
    CHECK(all.interfaces.empty());
    CHECK(all.errors.size() == 1);
  }
  CHECK(events.empty());
}

REX_TEST_CASE("an unknown name of the config file is ignored with a warning", "[base][module]") {
  Events events;
  ManagedModule first("sys-a", events);
  ManagedModule second("sys-b", events);
  Choice choice;
  Run run;
  run.config.modules = {Driver(first), Driver(second)};
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);

  choice.Set(rex::SettingLayer::kFile, "sys-b,nosuch");
  auto known = rex::LoadFirstModule<IManagedExample>(modules, choice.settings.driver);
  REQUIRE(known);
  CHECK(*known == second.Served());

  choice.Set(rex::SettingLayer::kFile, "nosuch");
  auto declared = rex::LoadFirstModule<IManagedExample>(modules, choice.settings.driver);
  REQUIRE(declared);
  CHECK(*declared == first.Served());

  std::vector<rex::log::CapturedMessage> lines;
  sink.CopySince(0, lines);
  CHECK(std::ranges::count_if(lines, [](const rex::log::CapturedMessage& line) {
          return line.text.find("gives 'nosuch'") != std::string::npos;
        }) == 2);
}

REX_TEST_CASE("a declared module that does not serve the interface fails by name",
              "[base][module]") {
  Events events;
  ManagedModule first("sys-a", events);
  ManagedModule other("sys-other", events, false);
  Choice choice;
  Run run;
  run.config.modules = {Driver(first), Driver(other)};
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();

  choice.Set(rex::SettingLayer::kTitle, "sys-other,sys-a");
  const auto all = rex::LoadAllModules<IManagedExample>(modules, choice.settings.driver);
  CHECK(all.interfaces == std::vector<IManagedExample*>{first.Served()});
  REQUIRE(all.errors.size() == 1);
  CHECK(all.errors[0].message.find("module 'sys-other' does not serve") != std::string::npos);
}

REX_TEST_CASE("a driver library that cannot be opened fails only without another driver",
              "[base][module]") {
  Events events;
  ManagedModule first("sys-a", events);
  const rex::DeclaredModule missing{.name = rex::ModuleName("rexmod-test-nomodule-missing")};
  Choice choice;
  choice.Set(rex::SettingLayer::kTitle, "");
  Run run;

  SECTION("alone") {
    run.config.modules = {missing};
    REQUIRE(run.Start());
    auto loaded = rex::LoadFirstModule<IManagedExample>(Run::Modules(), choice.settings.driver);
    REQUIRE_FALSE(loaded);
    CHECK(loaded.error().message.find("rexmod-test-nomodule-missing") != std::string::npos);
  }
  SECTION("with another driver") {
    run.config.modules = {missing, Driver(first)};
    REQUIRE(run.Start());
    auto loaded = rex::LoadFirstModule<IManagedExample>(Run::Modules(), choice.settings.driver);
    REQUIRE(loaded);
    CHECK(*loaded == first.Served());
  }
}

REX_TEST_CASE("FindInterface answers only for an inited module at its version", "[base][module]") {
  Events events;
  ManagedModule system("system", events);
  ManagedModule listed("listed", events);
  const rex::ModuleName name("listed");
  bool found_before_init = true;
  system.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    found_before_init = modules.GetInterface<IManagedExample>(name) != nullptr;
    return rex::Ok();
  };
  Run run({&system, &listed});
  REQUIRE(run.Start());
  CHECK_FALSE(found_before_init);
  rex::IModuleManager& modules = Run::Modules();
  CHECK(modules.GetInterface<IManagedExample>(name) == listed.Served());
  const rex::InterfaceType newer{IManagedExample::kInterface.name,
                                 IManagedExample::kInterface.version + 1};
  CHECK(modules.FindInterface(name, newer) == nullptr);
  CHECK(modules.GetInterface<IManagedExample>(rex::ModuleName("unknown")) == nullptr);
}

REX_TEST_CASE("lookups on other threads during a Load return null or the loaded module",
              "[base][module]") {
  Events events;
  ManagedModule first("first", events, false);
  ManagedModule added("added", events);
  Run run({&first});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(modules.Register(added));
  rex::IInterfaceFactory* factory = rex::detail::GetAppInterfaceFactory();
  REQUIRE(factory != nullptr);
  constexpr rex::InterfaceType kUnserved{"rex.test.module_manager_test.IUnserved", 1};
  std::atomic<int> torn{0};
  std::atomic<int> started{0};
  std::atomic<int> after_load{0};
  std::atomic<bool> load_done{false};
  const char* capped = nullptr;
  {
    std::vector<std::jthread> threads;
    threads.reserve(4);
    for (int i = 0; i < 4; ++i) {
      threads.emplace_back([&](const std::stop_token& stop) {
        bool counted = false;
        while (!stop.stop_requested()) {
          rex::IInterface* served =
              factory->Find(IManagedExample::kInterface.name, IManagedExample::kInterface.version);
          rex::IInterface* unserved = factory->Find(kUnserved.name, kUnserved.version);
          if (served != nullptr && served != added.Served()) {
            ++torn;
          }
          if (unserved != nullptr) {
            ++torn;
          }
          if (!counted) {
            counted = true;
            ++started;
          }
          if (load_done.load() && served != nullptr) {
            ++after_load;
          }
        }
      });
    }
    constexpr int kYieldCap = 5000000;
    for (int i = 0; i < kYieldCap && started.load() < 4; ++i) {
      std::this_thread::yield();
    }
    if (started.load() < 4) {
      capped = "the lookup threads did not start";
    } else {
      REQUIRE(modules.Load(rex::ModuleName("added")));
      load_done = true;
      for (int i = 0; i < kYieldCap && after_load.load() < 4; ++i) {
        std::this_thread::yield();
      }
      if (after_load.load() < 4) {
        capped = "the lookups never saw the loaded module";
      }
    }
  }
  if (capped) {
    FAIL(capped);
  }
  CHECK(torn.load() == 0);
}

REX_TEST_CASE("a module that Load loads for a starting module finds that module",
              "[base][module]") {
  Events events;
  ManagedModule system("system", events);
  ManagedModule driver("driver", events, false);
  IManagedExample* found = nullptr;
  system.on_preinit = [&](rex::IModuleManager& modules) { return StartModule(modules, driver); };
  driver.required = {IManagedExample::kInterface};
  driver.after = {rex::ModuleName("system")};
  driver.on_connect = [&](rex::IInterfaceFactory& factory) {
    found = factory.Get<IManagedExample>();
  };
  Run run;
  REQUIRE(run.Start());
  REQUIRE(StartModule(Run::Modules(), system));
  CHECK(found == system.Served());
}

REX_TEST_CASE("a failed Load during the start tells a listed module that its modules unload",
              "[base][module]") {
  Events events;
  ManagedModule outer("outer", events);
  ManagedModule middle("middle", events);
  ManagedModule driver("driver", events);
  Listener listener(events);
  const rex::ModuleName name("driver");
  outer.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    CHECK_FALSE(StartModule(modules, middle));
    return rex::Ok();
  };
  middle.fail_init = 1;
  middle.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    REX_TRY_VOID(StartModule(modules, driver));
    return modules.Load(kListener);
  };
  bool found_while_unloading = false;
  listener.on_unload = [&](const rex::ModuleName& module) {
    found_while_unloading = Run::Modules().GetInterface<IManagedExample>(module) != nullptr;
  };
  Run run({&outer, &listener});
  REQUIRE(run.Start());
  CHECK(std::ranges::count(events, "unloading driver") == 1);
  CHECK(found_while_unloading);
  CHECK(Run::Modules().GetInterface<IManagedExample>(name) == nullptr);
  CHECK_FALSE(driver.connected);
  CHECK_FALSE(middle.connected);
}

REX_TEST_CASE("a run without PreInit calls it again for a module that failed when loaded early",
              "[base][module]") {
  Events events;
  ManagedModule outer("outer", events);
  ManagedModule listed("listed", events);
  outer.on_init = [&] { CHECK_FALSE(Run::Modules().Load(rex::ModuleName("listed"))); };
  listed.fail_init = 1;
  Run run({&outer, &listed});
  run.config.pre_init = false;
  REQUIRE(run.Start());
  CHECK(events == Events{"connect outer", "connect listed", "init outer", "preinit listed",
                         "init listed", "preinit listed", "init listed"});
}

REX_TEST_CASE("Unload shuts a loaded module down and Load starts it again", "[base][module]") {
  Events events;
  ManagedModule first("first", events);
  ManagedModule added("added", events);
  Listener listener(events);
  QueuedUI ui;
  Run run({&first, &listener, &ui});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  const rex::ModuleName name("added");
  CHECK(modules.Unload(name).error().category == rex::ErrorCategory::kNotFound);
  events.clear();
  REQUIRE(StartModule(modules, added));
  CHECK(events == Events{"connect added", "preinit added", "init added", "loaded added"});
  CHECK(Mentions(modules.Unload(rex::ModuleName("first")), "of the module list"));

  bool found_while_unloading = false;
  listener.on_unload = [&](const rex::ModuleName& module) {
    found_while_unloading = modules.GetInterface<IManagedExample>(module) != nullptr;
  };
  events.clear();
  REQUIRE(modules.Unload(name));
  CHECK(found_while_unloading);
  CHECK(events == Events{"check added", "unloading added", "shutdown added"});
  CHECK(modules.GetInterface<IManagedExample>(name) == nullptr);
  CHECK(modules.Unload(name).error().category == rex::ErrorCategory::kNotFound);

  events.clear();
  ui.RunTasks();
  CHECK(events == Events{"disconnect added"});

  events.clear();
  REQUIRE(modules.Load(name));
  CHECK(events == Events{"connect added", "preinit added", "init added", "loaded added"});

  const rex::ModuleName library("rexmodule-test-good");
  for (int i = 0; i < 2; ++i) {
    REQUIRE(modules.Load(library));
    CHECK(modules.GetInterface<ITestService>(library) != nullptr);
    REQUIRE(modules.Unload(library));
    ui.RunTasks();
    CHECK(REX_INTERFACE(ITestService) == nullptr);
  }
}

REX_TEST_CASE("a Load before the posted close starts the same module again", "[base][module]") {
  Events events;
  ManagedModule added("added", events);
  QueuedUI ui;
  Run run({&ui});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(StartModule(modules, added));
  REQUIRE(modules.Unload(added.GetName()));
  events.clear();
  REQUIRE(modules.Load(added.GetName()));
  CHECK(events == Events{"disconnect added", "connect added", "preinit added", "init added"});
  events.clear();
  ui.RunTasks();
  CHECK(events.empty());
}

REX_TEST_CASE("a posted close leaves a module that unloads after it was posted", "[base][module]") {
  Events events;
  ManagedModule first("first", events);
  ManagedModule second("second", events);
  QueuedUI ui;
  Run run({&ui});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(StartModule(modules, first));
  REQUIRE(StartModule(modules, second));
  events.clear();
  REQUIRE(modules.Unload(first.GetName()));
  ui.PostTask([&] { events.emplace_back("task"); });
  REQUIRE(modules.Unload(second.GetName()));
  ui.RunTasks();
  CHECK(events == Events{"shutdown first", "shutdown second", "disconnect first", "task",
                         "disconnect second"});
}

REX_TEST_CASE("a task posted by a module that fails to load runs before its Disconnect",
              "[base][module]") {
  Events events;
  ManagedModule outer("outer", events);
  ManagedModule failing("failing", events);
  QueuedUI ui;
  failing.fail_init = 1;
  failing.on_init = [&] { ui.PostTask([&] { events.emplace_back("task"); }); };
  bool during_start = false;
  SECTION("while the program runs") {}
  SECTION("during the start") {
    during_start = true;
    outer.on_init = [&] { CHECK_FALSE(StartModule(Run::Modules(), failing)); };
  }
  Run run({&ui, &outer});
  REQUIRE(run.Start());
  if (!during_start) {
    events.clear();
    CHECK_FALSE(StartModule(Run::Modules(), failing));
  }
  CHECK(std::ranges::count(events, "disconnect failing") == 0);
  events.clear();
  ui.RunTasks();
  CHECK(events == Events{"task", "disconnect failing"});
}

REX_TEST_CASE("without a UI an unloaded module stays in memory", "[base][module]") {
  Events events;
  ManagedModule added("added", events);
  Run run;
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(StartModule(modules, added));
  events.clear();
  REQUIRE(modules.Unload(added.GetName()));
  CHECK(events == Events{"shutdown added"});
  events.clear();
  REQUIRE(modules.Load(added.GetName()));
  CHECK(events == Events{"disconnect added", "connect added", "preinit added", "init added"});
}

REX_TEST_CASE("modules a module loaded leave with it unless another loaded them too",
              "[base][module]") {
  Events events;
  ManagedModule parent("parent", events);
  ManagedModule other("other", events);
  ManagedModule own("own", events);
  ManagedModule shared("shared", events);
  parent.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    REX_TRY_VOID(StartModule(modules, own));
    return StartModule(modules, shared);
  };
  other.on_preinit = [&](rex::IModuleManager& modules) {
    return modules.Load(rex::ModuleName("shared"));
  };
  QueuedUI ui;
  Run run({&ui});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(StartModule(modules, parent));
  REQUIRE(StartModule(modules, other));
  events.clear();
  REQUIRE(modules.Unload(parent.GetName()));
  ui.RunTasks();
  CHECK(events == Events{"shutdown parent", "shutdown own", "disconnect own", "disconnect parent"});
  CHECK(modules.GetInterface<IManagedExample>(shared.GetName()) != nullptr);
}

REX_TEST_CASE("a refused Unload changes nothing", "[base][module]") {
  Events events;
  ManagedModule provider("provider", events);
  ManagedModule user("user", events);
  Listener listener(events);
  user.required = {IManagedExample::kInterface};
  Run run({&listener});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(StartModule(modules, provider));
  listener.refuses_unload = "provider";
  events.clear();
  CHECK(Mentions(modules.Unload(provider.GetName()), "module 'listener' refused, in use"));
  CHECK(events == Events{"check provider"});
  CHECK(modules.GetInterface<IManagedExample>(provider.GetName()) != nullptr);

  listener.refuses_unload.clear();
  REQUIRE(StartModule(modules, user));
  events.clear();
  CHECK(Mentions(modules.Unload(provider.GetName()), "module 'user' requires module 'provider'"));
  CHECK(events.empty());
}

REX_TEST_CASE("Unload is refused while a module starts or stops", "[base][module]") {
  Events events;
  ManagedModule first("first", events);
  ManagedModule added("added", events);
  Run run({&first});
  rex::Result<void> starting;
  rex::Result<void> stopping;
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(StartModule(modules, added));
  ManagedModule second("second", events);
  second.on_init = [&] { starting = modules.Unload(added.GetName()); };
  second.on_shutdown = [&] { stopping = modules.Unload(added.GetName()); };
  REQUIRE(StartModule(modules, second));
  CHECK(Mentions(starting, "cannot be unloaded now"));
  REQUIRE(modules.Unload(second.GetName()));
  CHECK(Mentions(stopping, "cannot be unloaded now"));
}

REX_TEST_CASE("an error of OnModuleLoad fails Load and unloads what it loaded", "[base][module]") {
  Events events;
  ManagedModule parent("parent", events);
  ManagedModule child("child", events);
  Listener listener(events);
  parent.on_preinit = [&](rex::IModuleManager& modules) { return StartModule(modules, child); };
  QueuedUI ui;
  Run run({&listener, &ui});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  listener.refuses_load = "parent";
  events.clear();
  CHECK(Mentions(StartModule(modules, parent), "module 'listener' refused it, not wanted"));
  ui.RunTasks();
  CHECK(events == Events{"connect parent", "preinit parent", "connect child", "preinit child",
                         "init child", "init parent", "loaded child", "loaded parent",
                         "unloading parent", "unloading child", "shutdown parent", "shutdown child",
                         "disconnect child", "disconnect parent"});
  CHECK(modules.GetInterface<IManagedExample>(child.GetName()) == nullptr);
}

REX_TEST_CASE("an unload with a title loaded keeps the module for the next Load",
              "[base][module]") {
  Events events;
  ManagedModule added("added", events);
  ManagedModule failing("failing", events);
  FakeTitle title;
  QueuedUI ui;
  Run run({&title, &ui});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(StartModule(modules, added));
  title.loaded = true;
  title.changing = true;
  CHECK(Mentions(modules.Unload(added.GetName()), "while a title launches or unloads"));
  title.changing = false;
  const IManagedExample* held = modules.GetInterface<IManagedExample>(added.GetName());
  events.clear();
  REQUIRE(modules.Unload(added.GetName()));
  CHECK(held->GetValue() == 1);
  CHECK(events == Events{"shutdown added"});
  CHECK(added.connected);
  CHECK(modules.GetInterface<IManagedExample>(added.GetName()) == nullptr);
  CHECK(REX_INTERFACE(IManagedExample) == nullptr);

  for (int repeat = 0; repeat < 3; ++repeat) {
    events.clear();
    REQUIRE(modules.Load(added.GetName()));
    CHECK(events == Events{"disconnect added", "connect added", "preinit added", "init added"});
    CHECK(modules.GetInterface<IManagedExample>(added.GetName()) == held);
    REQUIRE(modules.Unload(added.GetName()));
  }
  REQUIRE(modules.Load(added.GetName()));

  SECTION("a failed Load retires what it added") {
    failing.fail_init = 1;
    events.clear();
    CHECK(Mentions(StartModule(modules, failing), "init refused"));
    CHECK(events == Events{"connect failing", "preinit failing", "init failing"});
    CHECK(failing.connected);
    events.clear();
    REQUIRE(modules.Load(failing.GetName()));
    CHECK(events ==
          Events{"disconnect failing", "connect failing", "preinit failing", "init failing"});
  }
  SECTION("the end of the title closes the retired modules from a posted task") {
    REQUIRE(modules.Unload(added.GetName()));
    CHECK(ui.tasks.empty());
    events.clear();
    title.End();
    CHECK(events.empty());
    ui.RunTasks();
    CHECK(events == Events{"disconnect added"});
  }
}

REX_TEST_CASE("a close posted before a title loads runs after the title ends", "[base][module]") {
  Events events;
  ManagedModule added("added", events);
  FakeTitle title;
  QueuedUI ui;
  Run run({&title, &ui});
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(StartModule(modules, added));
  REQUIRE(modules.Unload(added.GetName()));
  title.loaded = true;
  events.clear();
  ui.RunTasks();
  CHECK(events.empty());
  title.End();
  ui.RunTasks();
  CHECK(events == Events{"disconnect added"});
}

REX_TEST_CASE("the start fails when a listed module uses a module that a failed Load unloads",
              "[base][module]") {
  Events events;
  ManagedModule outer("outer", events);
  ManagedModule listed("listed", events);
  ManagedModule middle("middle", events);
  ManagedModule provider("provider", events);
  middle.fail_init = 1;
  listed.on_preinit = [&](rex::IModuleManager& modules) {
    return modules.Load(rex::ModuleName("provider"));
  };
  middle.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    REX_TRY_VOID(StartModule(modules, provider));
    return modules.Load(rex::ModuleName("listed"));
  };
  outer.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    CHECK_FALSE(StartModule(modules, middle).has_value());
    return rex::Ok();
  };
  Run run({&outer, &listed});
  auto started = run.Start();
  CHECK(Mentions(started, "module 'listed' of the module list requires module"));
}
