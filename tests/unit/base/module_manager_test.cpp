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

#include "modules/test_service.h"

namespace rex::test::module_manager_test {

inline constexpr rex::ModuleName kSystem{"sys"};

REX_DECLARE_INTERFACE(IManagedExample, 1)
  REX_DRIVER_OF(kSystem)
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
  rex::ModuleNeeds GetNeeds() const override { return {required, {}, after}; }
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

/** Runs rex::Init over modules compiled into the program and ends it at the end of the case. */
class Run {
 public:
  explicit Run(std::vector<rex::IModule*> modules = {}, std::vector<rex::IModule*> core = {}) {
    config.code_modules = std::move(modules);
    config.core_code_modules = std::move(core);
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
  Run run;
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();

  second.fail_init = 1;
  CHECK(Mentions(StartModule(modules, parent), "init refused"));
  CHECK(events == Events{"connect parent", "preinit parent", "connect first", "preinit first",
                         "init first", "connect second", "preinit second", "init second",
                         "disconnect second", "shutdown first", "disconnect first",
                         "disconnect parent"});
  CHECK(modules.GetInterface<IManagedExample>(rex::ModuleName("first")) == nullptr);

  events.clear();
  parent.fail_init = 1;
  CHECK(Mentions(modules.Load(rex::ModuleName("parent")), "init refused"));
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
  Run run({&above}, {&core});
  REQUIRE(run.Start());
  CHECK(std::ranges::count(events, "preinit core") == 0);
  CHECK(std::ranges::count(events, "preinit above") == 1);
  late.on_connect = [&](rex::IInterfaceFactory&) { attempt("late connect"); };
  late.on_disconnect = [&] { attempt("late disconnect"); };
  late.fail_init = 1;
  CHECK(Mentions(StartModule(Run::Modules(), late), "init refused"));
  rex::UnloadToCore();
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

  rex::UnloadToCore();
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
  std::string choice = "first";
  system.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    REX_TRY_VOID(modules.Register(first));
    REX_TRY_VOID(modules.Register(second));
    REX_TRY_VOID(rex::LoadFirst<IManagedExample>(modules, choice));
    return rex::Ok();
  };
  Run run({&system}, {&core});
  REQUIRE(run.Start());
  CHECK(std::ranges::count(events, "init sys-first") == 1);
  rex::UnloadToCore();
  choice = "second";
  events.clear();
  REQUIRE(run.Start());
  CHECK(std::ranges::count(events, "init sys-first") == 0);
  CHECK(std::ranges::count(events, "init sys-second") == 1);
}

REX_TEST_CASE("LoadFirst takes the name after the system first and the plain name on kNotFound",
              "[base][module]") {
  Events events;
  ManagedModule joined("sys-a", events);
  ManagedModule plain_a("a", events);
  ManagedModule failing("sys-b", events);
  ManagedModule plain_b("b", events);
  ManagedModule plain_c("c", events);
  failing.fail_init = 2;
  Run run;
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  for (ManagedModule* module : {&joined, &plain_a, &failing, &plain_b, &plain_c}) {
    REQUIRE(modules.Register(*module));
  }
  auto first = rex::LoadFirst<IManagedExample>(modules, "a");
  REQUIRE(first);
  CHECK(*first == joined.Served());

  auto refused = rex::LoadFirst<IManagedExample>(modules, "b");
  REQUIRE_FALSE(refused);
  CHECK(refused.error().message.find("init refused") != std::string::npos);
  CHECK(std::ranges::count(events, "connect b") == 0);

  rex::log::LogCaptureSink sink;
  {
    auto sink_guard = REX_LOGGER().AddSink(sink);
    auto next = rex::LoadFirst<IManagedExample>(modules, " b , c ");
    REQUIRE(next);
    CHECK(*next == plain_c.Served());
  }
  std::vector<rex::log::CapturedMessage> lines;
  sink.CopySince(0, lines);
  CHECK(std::ranges::count(lines, refused.error().message, &rex::log::CapturedMessage::text) == 1);

  const rex::ModuleName names[] = {rex::ModuleName("missing"), rex::ModuleName("a")};
  auto listed = rex::LoadFirst<IManagedExample>(modules, names);
  REQUIRE(listed);
  CHECK(*listed == plain_a.Served());
}

REX_TEST_CASE("LoadFirst and LoadAll check the names of a setting", "[base][module]") {
  Events events;
  ManagedModule driver("sys-a", events);
  ManagedModule other("sys-other", events, false);
  Run run;
  REQUIRE(run.Start());
  rex::IModuleManager& modules = Run::Modules();
  REQUIRE(modules.Register(driver));
  REQUIRE(modules.Register(other));

  for (std::string_view nothing : {"", "none"}) {
    auto loaded = rex::LoadFirst<IManagedExample>(modules, nothing);
    REQUIRE(loaded);
    CHECK(*loaded == nullptr);
  }

  auto separator = rex::LoadFirst<IManagedExample>(modules, "a,../a");
  REQUIRE_FALSE(separator);
  CHECK(separator.error().message == "'../a' is not a module name");
  CHECK(events.empty());

  const auto all = rex::LoadAll<IManagedExample>(modules, "a,x/y,other,missing");
  CHECK(all.interfaces == std::vector<IManagedExample*>{driver.Served()});
  REQUIRE(all.errors.size() == 3);
  CHECK(all.errors[0].message == "'x/y' is not a module name");
  CHECK(all.errors[1].message.find("module 'sys-other' does not serve") != std::string::npos);
  CHECK(all.errors[2].category == rex::ErrorCategory::kNotFound);
  CHECK(std::ranges::count(events, "shutdown sys-other") == 0);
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

REX_TEST_CASE("a failed Load leaves the modules a listed module started early may use",
              "[base][module]") {
  Events events;
  ManagedModule outer("outer", events);
  ManagedModule listed("listed", events);
  ManagedModule middle("middle", events);
  ManagedModule driver("driver", events);
  outer.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    CHECK_FALSE(StartModule(modules, middle));
    return rex::Ok();
  };
  middle.fail_init = 1;
  middle.on_preinit = [&](rex::IModuleManager& modules) -> rex::Result<void> {
    REX_TRY_VOID(StartModule(modules, driver));
    return modules.Load(rex::ModuleName("listed"));
  };
  Run run({&outer, &listed});
  REQUIRE(run.Start());
  CHECK(driver.connected);
  CHECK(Run::Modules().GetInterface<IManagedExample>(rex::ModuleName("driver")) == driver.Served());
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
