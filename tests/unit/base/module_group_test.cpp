/**
 * @file        tests/unit/base/module_group_test.cpp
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
#include <format>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/platform/dynlib.h>
#include <rex/platform/file.h>
#include <rex/settings_registry.h>

#include "base/library_name.h"
#include "base/module_group.h"
#include "crash_child_runner.h"
#include "modules/reload_service.h"
#include "modules/test_service.h"

namespace rex::test::module_group_test {

REX_DECLARE_INTERFACE(IExample, 3)
  virtual int GetValue() const = 0;
};

REX_DECLARE_PRIVATE_INTERFACE(IHidden, 1)
  virtual int GetValue() const = 0;
};

}  // namespace rex::test::module_group_test

namespace {

using rex::test::IReloadService;
using rex::test::ITestService;
using rex::test::module_group_test::IExample;
using rex::test::module_group_test::IHidden;

static_assert(std::string_view(IHidden::kInterface.name) ==
              "rex::test::module_group_test::IHidden");
static_assert(IHidden::kInterface.is_private);

class FakeHidden final : public IHidden {
 public:
  int GetValue() const override { return 9; }
};

class FakeModule final : public rex::IModule, public IExample {
 public:
  FakeModule(std::string name, std::vector<std::string>& events, int value = 0)
      : name_(std::move(name)), events_(events), value_(value) {}

  std::string_view GetName() const override { return name_; }
  std::span<const rex::InterfaceType> GetRequiredInterfaces() const override { return required; }
  std::span<const rex::InterfaceType> GetServedInterfaces() const override {
    static constexpr rex::InterfaceType kServed[] = {IExample::kInterface};
    return serves ? std::span<const rex::InterfaceType>(kServed)
                  : std::span<const rex::InterfaceType>();
  }
  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    events_.push_back("connect " + name_);
    seen = factory.Get<IExample>();
    kept = &factory;
    if (fail_connect) {
      return rex::Err(rex::ErrorCategory::kModule, "refused connect");
    }
    return {};
  }
  void Disconnect() override { events_.push_back("disconnect " + name_); }
  rex::Result<void> Init() override {
    events_.push_back("init " + name_);
    seen_at_init = kept ? kept->Get<IExample>() : nullptr;
    if (fail_init) {
      return rex::Err(rex::ErrorCategory::kModule, "refused init");
    }
    return {};
  }
  void Shutdown() override { events_.push_back("shutdown " + name_); }
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    ++asked;
    if (serves && name == IExample::kInterface.name && version == IExample::kInterface.version) {
      return static_cast<IExample*>(this);
    }
    return nullptr;
  }
  int GetValue() const override { return value_; }

  bool fail_connect = false;
  bool fail_init = false;
  bool serves = false;
  int asked = 0;
  std::vector<rex::InterfaceType> required;
  IExample* seen = nullptr;
  IExample* seen_at_init = nullptr;
  rex::IInterfaceFactory* kept = nullptr;

 private:
  std::string name_;
  std::vector<std::string>& events_;
  int value_;
};

class BaseServicesModule final : public rex::IModule {
 public:
  std::string_view GetName() const override { return "base_services"; }
  std::span<const rex::InterfaceType> GetRequiredInterfaces() const override {
    static constexpr rex::InterfaceType kRequired[] = {rex::ISettingsRegistry::kInterface,
                                                       rex::ILogger::kInterface};
    return kRequired;
  }
  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    settings = factory.Get<rex::ISettingsRegistry>();
    logger = factory.Get<rex::ILogger>();
    return {};
  }
  void Disconnect() override {}
  rex::Result<void> Init() override { return {}; }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view, rex::u32) override { return nullptr; }

  rex::ISettingsRegistry* settings = nullptr;
  rex::ILogger* logger = nullptr;
};

using Events = std::vector<std::string>;

}  // namespace

REX_TEST_CASE("connect and init run in list order and the reverse undoes them", "[base][module]") {
  Events events;
  FakeModule a("a", events);
  FakeModule b("b", events);
  FakeModule c("c", events);
  {
    rex::ModuleGroup group;
    REQUIRE(group.Add(a));
    REQUIRE(group.Add(b));
    REQUIRE(group.Add(c));
    REQUIRE(group.Connect());
    REQUIRE(group.Init());
    group.Shutdown();
    group.Disconnect();
  }
  const Events expected = {"connect a",  "connect b",    "connect c",    "init a",
                           "init b",     "init c",       "shutdown c",   "shutdown b",
                           "shutdown a", "disconnect c", "disconnect b", "disconnect a"};
  CHECK(events == expected);
}

REX_TEST_CASE("a failing connect unwinds the earlier modules only", "[base][module]") {
  Events events;
  FakeModule a("a", events);
  FakeModule b("b", events);
  FakeModule c("c", events);
  b.fail_connect = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.Add(b));
  REQUIRE(group.Add(c));
  auto connected = group.Connect();
  REQUIRE_FALSE(connected);
  CHECK(connected.error().message.find("'b'") != std::string::npos);
  const Events expected = {"connect a", "connect b", "disconnect a"};
  CHECK(events == expected);
}

REX_TEST_CASE("a failing init shuts down the earlier modules and disconnects all",
              "[base][module]") {
  Events events;
  FakeModule a("a", events);
  FakeModule b("b", events);
  FakeModule c("c", events);
  b.fail_init = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.Add(b));
  REQUIRE(group.Add(c));
  REQUIRE(group.Connect());
  auto started = group.Init();
  REQUIRE_FALSE(started);
  CHECK(started.error().message.find("'b'") != std::string::npos);
  const Events expected = {"connect a",  "connect b",    "connect c",    "init a",      "init b",
                           "shutdown a", "disconnect c", "disconnect b", "disconnect a"};
  CHECK(events == expected);
}

REX_TEST_CASE("a missing required interface fails connect naming it", "[base][module]") {
  Events events;
  FakeModule user("user", events);
  user.required.push_back(IExample::kInterface);
  rex::ModuleGroup group;
  REQUIRE(group.Add(user));
  auto connected = group.Connect();
  REQUIRE_FALSE(connected);
  CHECK(connected.error().message.find(IExample::kInterface.name) != std::string::npos);
  CHECK(connected.error().message.find("version 3") != std::string::npos);
  CHECK(events.empty());
}

REX_TEST_CASE("a required interface served by an earlier module connects", "[base][module]") {
  Events events;
  FakeModule provider("provider", events, 9);
  provider.serves = true;
  FakeModule user("user", events);
  user.required.push_back(IExample::kInterface);
  rex::ModuleGroup group;
  REQUIRE(group.Add(provider));
  REQUIRE(group.Add(user));
  REQUIRE(group.Connect());
  REQUIRE(user.seen != nullptr);
  CHECK(user.seen->GetValue() == 9);
}

REX_TEST_CASE("a required interface served only at another version fails connect naming both",
              "[base][module]") {
  Events events;
  FakeModule provider("provider", events, 9);
  provider.serves = true;
  FakeModule user("user", events);
  user.required.push_back({IExample::kInterface.name, IExample::kInterface.version + 1});
  rex::ModuleGroup group;
  REQUIRE(group.Add(provider));
  REQUIRE(group.Add(user));
  auto connected = group.Connect();
  REQUIRE_FALSE(connected);
  CHECK(connected.error().message ==
        std::format("module 'user' requires {} version 4, and the host and the earlier modules "
                    "serve it only at version 3",
                    IExample::kInterface.name));
}

REX_TEST_CASE("a required interface served only by a later module fails connect",
              "[base][module]") {
  Events events;
  FakeModule user("user", events);
  user.required.push_back(IExample::kInterface);
  FakeModule provider("provider", events);
  provider.serves = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(user));
  REQUIRE(group.Add(provider));
  CHECK_FALSE(group.Connect());
}

REX_TEST_CASE("find returns the served version and null for a name nothing serves",
              "[base][module]") {
  Events events;
  FakeModule provider("provider", events, 5);
  provider.serves = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(provider));
  REQUIRE(group.Connect());
  CHECK(group.Find(IExample::kInterface.name, IExample::kInterface.version) != nullptr);
  CHECK(group.Find("rex::test::module_group_test::IMissing", IExample::kInterface.version) ==
        nullptr);
  CHECK(group.FindAll("rex::test::module_group_test::IMissing", IExample::kInterface.version)
            .empty());
}

REX_TEST_CASE("a lookup of a name served only at another version stops the program",
              "[base][module][crash_report]") {
  const auto result = rex::test::RunChild("interface-version-miss");
  CHECK(result.status != 0);
  CHECK_FALSE(result.Has("lookup returned null"));
  CHECK(
      result.Has("a lookup asked for rex::test::crash_child::IVersioned version 2, which is "
                 "served only at version 1. Rebuild the program and its modules against the "
                 "installed SDK. builds: host " REXGLUE_BUILD_IDENTITY));
}

REX_TEST_CASE("a module's lookup of a name served only at another version stops the program",
              "[base][module][crash_report]") {
  const auto result = rex::test::RunChild("interface-version-miss-module");
  CHECK(result.status != 0);
  CHECK_FALSE(result.Has("module lookup returned null"));
  CHECK(
      result.Has("module 'newer_user' asked for rex::test::crash_child::IVersioned version 2, "
                 "which is served only at version 1."));
}

REX_TEST_CASE("find all of a name served only at another version stops the program",
              "[base][module][crash_report]") {
  const auto result = rex::test::RunChild("interface-version-miss-all");
  CHECK(result.status != 0);
  CHECK_FALSE(result.Has("lookup returned nothing"));
  CHECK(
      result.Has("a lookup asked for rex::test::crash_child::IVersioned version 2, which is "
                 "served only at version 1."));
}

REX_TEST_CASE("host served interfaces win over module interfaces", "[base][module]") {
  Events events;
  FakeModule host("host", events, 1);
  FakeModule provider("provider", events, 2);
  provider.serves = true;
  rex::ModuleGroup group;
  group.Serve(static_cast<IExample&>(host), IExample::kInterface);
  REQUIRE(group.Add(provider));
  REQUIRE(group.Connect());
  auto* found = group.Get<IExample>();
  REQUIRE(found != nullptr);
  CHECK(found->GetValue() == 1);
}

REX_TEST_CASE("find all lists the serving modules in list order", "[base][module]") {
  Events events;
  FakeModule first("first", events, 1);
  first.serves = true;
  FakeModule skipped("skipped", events, 2);
  FakeModule last("last", events, 3);
  last.serves = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(first));
  REQUIRE(group.Add(skipped));
  REQUIRE(group.Add(last));
  REQUIRE(group.Connect());
  const auto all = group.FindAll<IExample>();
  REQUIRE(all.size() == 2);
  CHECK(all[0]->GetValue() == 1);
  CHECK(all[1]->GetValue() == 3);
}

REX_TEST_CASE("a module added after connect and init is connected and inited", "[base][module]") {
  Events events;
  FakeModule a("a", events);
  FakeModule late("late", events);
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  REQUIRE(group.Add(late));
  const Events expected = {"connect a", "init a", "connect late", "init late"};
  CHECK(events == expected);
}

REX_TEST_CASE("a late module that fails to connect is removed", "[base][module]") {
  Events events;
  FakeModule a("a", events);
  FakeModule late("late", events);
  late.fail_connect = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.Connect());
  CHECK_FALSE(group.Add(late));
  group.Disconnect();
  const Events expected = {"connect a", "connect late", "disconnect a"};
  CHECK(events == expected);
}

REX_TEST_CASE("the destructor unwinds once", "[base][module]") {
  Events events;
  FakeModule a("a", events);
  FakeModule b("b", events);
  {
    rex::ModuleGroup group;
    REQUIRE(group.Add(a));
    REQUIRE(group.Add(b));
    REQUIRE(group.Connect());
    REQUIRE(group.Init());
    group.Shutdown();
  }
  const Events expected = {"connect a",  "connect b",  "init a",       "init b",
                           "shutdown b", "shutdown a", "disconnect b", "disconnect a"};
  CHECK(events == expected);
}

REX_TEST_CASE("load serves the interfaces of a module by name", "[base][module]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexmodule-test-good"));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  auto* service = group.Get<ITestService>();
  REQUIRE(service != nullptr);
  CHECK(service->GetValue() == 42);
  CHECK(group.FindAll<ITestService>().size() == 1);
}

REX_TEST_CASE("load keeps a module loaded twice once", "[base][module]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexmodule-test-good"));
  REQUIRE(group.Load("rexmodule-test-good"));
  REQUIRE(group.Connect());
  CHECK(group.FindAll<ITestService>().size() == 1);
}

REX_TEST_CASE("load accepts a module that reports another SDK build", "[base][module]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexmodule-test-otherbuild"));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  auto* service = group.Get<ITestService>();
  REQUIRE(service != nullptr);
  CHECK(service->GetValue() == 7);
}

REX_TEST_CASE("load accepts a module that reports no build", "[base][module]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexmodule-test-unknownbuild"));
  REQUIRE(group.Connect());
  CHECK(group.Get<ITestService>() != nullptr);
}

REX_TEST_CASE("load refuses a library that is no module and names the symbol", "[base][module]") {
  rex::ModuleGroup group;
  auto loaded = group.Load("rexmod-test-nomodule");
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find(rex::kCreateInterfaceSymbol) != std::string::npos);
}

REX_TEST_CASE("a module that requires a version nobody serves fails to connect", "[base][module]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexmodule-test-needsnewer"));
  auto connected = group.Connect();
  REQUIRE_FALSE(connected);
  CHECK(connected.error().message.find("requires") != std::string::npos);
  CHECK(connected.error().message.find("version 2") != std::string::npos);
  // The host and the module report the same build, so no line names the builds.
  CHECK(connected.error().message.find("builds:") == std::string::npos);
}

REX_TEST_CASE("a module that serves another version of IModule is refused naming both versions",
              "[base][module]") {
  rex::ModuleGroup group;
  auto loaded = group.Load("rexmodule-test-othermodule");
  REQUIRE_FALSE(loaded);
  const std::string& message = loaded.error().message;
  CHECK(message.find("rexmodule-test-othermodule") != std::string::npos);
  CHECK(message.find(std::format("serves {} version 1, and this host needs version {}",
                                 rex::IModule::kInterface.name,
                                 rex::IModule::kInterface.version)) != std::string::npos);
  CHECK(message.find("builds:") == std::string::npos);
}

REX_TEST_CASE("a failure names the builds when the host and the modules differ", "[base][module]") {
  rex::ModuleGroup group;
  REQUIRE(group.Load("rexmodule-test-otherbuild"));
  REQUIRE(group.Load("rexmodule-test-unknownbuild"));
  REQUIRE(group.Load("rexmodule-test-needsnewer"));
  auto connected = group.Connect();
  REQUIRE_FALSE(connected);
  const std::string& message = connected.error().message;
  const size_t line = message.find("builds: host ");
  REQUIRE(line != std::string::npos);
  const std::string builds = message.substr(line);
  CHECK(builds.find(REXGLUE_BUILD_IDENTITY) != std::string::npos);
  CHECK(builds.find("rexmodule-test-otherbuild 0.0.0-other") != std::string::npos);
  CHECK(builds.find("rexmodule-test-unknownbuild unknown") != std::string::npos);
  CHECK(builds.find("rexmodule-test-needsnewer " REXGLUE_BUILD_IDENTITY) != std::string::npos);
  CHECK(message.find("requires rex::test::ITestService version 2, and the host and the earlier "
                     "modules serve it only at version 1") != std::string::npos);
  // The line ends the message.
  CHECK(builds.find('\n') == std::string::npos);

  rex::ModuleGroup refused;
  REQUIRE(refused.Load("rexmodule-test-otherbuild"));
  auto other = refused.Load("rexmodule-test-othermodule");
  REQUIRE_FALSE(other);
  CHECK(other.error().message.find("builds: host ") != std::string::npos);
  CHECK(other.error().message.find("rexmodule-test-othermodule " REXGLUE_BUILD_IDENTITY) !=
        std::string::npos);
}

REX_TEST_CASE("load reports a module that is not there", "[base][module]") {
  rex::ModuleGroup group;
  auto loaded = group.Load("rexmodule-test-missing");
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().message.find("rexmodule-test-missing") != std::string::npos);
}

REX_TEST_CASE("a batch connects all in order, then inits all, and Init finds later modules",
              "[base][module]") {
  Events events;
  FakeModule a("a", events);
  FakeModule b("b", events, 7);
  b.serves = true;
  rex::ModuleGroup group;
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  rex::IModule* const batch[] = {&a, &b};
  REQUIRE(group.Add(batch));
  const Events expected = {"connect a", "connect b", "init a", "init b"};
  CHECK(events == expected);
  CHECK(a.seen == nullptr);
  REQUIRE(a.seen_at_init != nullptr);
  CHECK(a.seen_at_init->GetValue() == 7);
}

REX_TEST_CASE("a failing batch shuts down and removes the whole batch", "[base][module]") {
  Events events;
  FakeModule keep("keep", events);
  FakeModule a("a", events);
  FakeModule b("b", events);
  b.fail_init = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(keep));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  events.clear();
  const size_t count = group.GetModuleCount();
  rex::IModule* const batch[] = {&a, &b};
  auto added = group.Add(batch);
  REQUIRE_FALSE(added);
  CHECK(added.error().message.find("'b'") != std::string::npos);
  CHECK(group.GetModuleCount() == count);
  const Events expected = {"connect a",  "connect b",    "init a",      "init b",
                           "shutdown a", "disconnect b", "disconnect a"};
  CHECK(events == expected);
}

REX_TEST_CASE("UnloadToCore shuts down and disconnects the modules above core, last added first",
              "[base][module]") {
  Events events;
  FakeModule a("A", events);
  FakeModule b("B", events);
  FakeModule c("C", events);
  a.serves = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.ConnectCore());
  REQUIRE(group.Add(b));
  REQUIRE(group.Add(c));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  events.clear();
  group.UnloadToCore();
  const Events expected = {"shutdown C", "shutdown B", "disconnect C", "disconnect B"};
  CHECK(events == expected);
  CHECK(group.GetModuleCount() == 3);
  CHECK(group.Get<IExample>() == static_cast<IExample*>(&a));
  group.RemoveUnloaded();
  CHECK(group.GetModuleCount() == 1);
  events.clear();
  group.Disconnect();
  const Events rest = {"shutdown A", "disconnect A"};
  CHECK(events == rest);
}

REX_TEST_CASE("a module added after UnloadToCore starts with the next Connect and Init",
              "[base][module]") {
  Events events;
  FakeModule a("A", events);
  FakeModule b("B", events);
  FakeModule d("D", events, 7);
  d.serves = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.ConnectCore());
  REQUIRE(group.Add(b));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  group.UnloadToCore();
  group.RemoveUnloaded();
  events.clear();
  REQUIRE(group.Add(d));
  CHECK(events.empty());
  CHECK(group.Get<IExample>() == nullptr);
  REQUIRE(group.Connect());
  const Events connected = {"connect D"};
  CHECK(events == connected);
  REQUIRE(group.Init());
  const Events inited = {"connect D", "init D"};
  CHECK(events == inited);
  auto* found = group.Get<IExample>();
  REQUIRE(found != nullptr);
  CHECK(found->GetValue() == 7);
  group.Disconnect();
}

REX_TEST_CASE("a failed Connect above core leaves the core connected", "[base][module]") {
  Events events;
  FakeModule a("A", events);
  FakeModule b("B", events);
  FakeModule d("D", events);
  d.fail_connect = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.ConnectCore());
  REQUIRE(group.Add(b));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  group.UnloadToCore();
  group.RemoveUnloaded();
  REQUIRE(group.Add(d));
  events.clear();
  REQUIRE_FALSE(group.Connect());
  const Events expected = {"connect D"};
  CHECK(events == expected);
  group.UnloadToCore();
  events.clear();
  group.Disconnect();
  const Events rest = {"shutdown A", "disconnect A"};
  CHECK(events == rest);
}

REX_TEST_CASE("a failed Init above core leaves the core inited", "[base][module]") {
  Events events;
  FakeModule a("A", events);
  FakeModule b("B", events);
  FakeModule d("D", events);
  d.fail_init = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.ConnectCore());
  REQUIRE(group.Add(b));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  group.UnloadToCore();
  group.RemoveUnloaded();
  REQUIRE(group.Add(d));
  REQUIRE(group.Connect());
  events.clear();
  REQUIRE_FALSE(group.Init());
  const Events expected = {"init D", "disconnect D"};
  CHECK(events == expected);
  group.UnloadToCore();
  events.clear();
  group.Disconnect();
  const Events rest = {"shutdown A", "disconnect A"};
  CHECK(events == rest);
}

REX_TEST_CASE("a failed Init above core unwinds only the modules above core", "[base][module]") {
  Events events;
  FakeModule a("A", events);
  FakeModule d("D", events);
  d.fail_init = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.ConnectCore());
  REQUIRE(group.Add(d));
  REQUIRE(group.Connect());
  events.clear();
  REQUIRE_FALSE(group.Init());
  const Events expected = {"init A", "init D", "disconnect D"};
  CHECK(events == expected);
  events.clear();
  group.Disconnect();
  const Events rest = {"shutdown A", "disconnect A"};
  CHECK(events == rest);
}

REX_TEST_CASE("UnloadToCore keeps the libraries mapped and RemoveUnloaded closes them",
              "[base][module]") {
  Events events;
  FakeModule a("A", events);
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.ConnectCore());
  REQUIRE(group.Load("rexmodule-test-reload"));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  REQUIRE(group.GetModuleCount() == 2);
  auto* service = group.Get<IReloadService>();
  REQUIRE(service != nullptr);
  CHECK(service->GetConnectCount() == 1);
  std::unique_ptr<rex::test::IReloadObject> held = service->MakeObject();
  group.UnloadToCore();
  CHECK(group.GetModuleCount() == 2);
  CHECK(group.Get<IReloadService>() == nullptr);
  held.reset();
  CHECK(service->GetDestroyedCount() == 1);
  group.RemoveUnloaded();
  CHECK(group.GetModuleCount() == 1);
  REQUIRE(group.Load("rexmodule-test-reload"));
  CHECK(group.GetModuleCount() == 2);
  REQUIRE(group.Connect());
  auto* reloaded = group.Get<IReloadService>();
  REQUIRE(reloaded != nullptr);
  CHECK(reloaded->GetConnectCount() == 1);
  CHECK(reloaded->GetDestroyedCount() == 0);
  group.Disconnect();
}

REX_TEST_CASE("Find skips a disconnected module", "[base][module]") {
  Events events;
  FakeModule a("A", events, 5);
  a.serves = true;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  CHECK(group.Get<IExample>() == nullptr);
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  CHECK(group.Get<IExample>() != nullptr);
  group.Disconnect();
  const int asked = a.asked;
  CHECK(group.Get<IExample>() == nullptr);
  CHECK(group.FindAll<IExample>().empty());
  CHECK(a.asked == asked);
}

REX_TEST_CASE("a module finds ISettingsRegistry and ILogger at Connect", "[base][module]") {
  BaseServicesModule module;
  rex::ModuleGroup group;
  REQUIRE(group.Add(module));
  REQUIRE(group.Connect());
  CHECK(module.settings == static_cast<rex::ISettingsRegistry*>(&REX_SETTINGS()));
  CHECK(module.logger == static_cast<rex::ILogger*>(&REX_LOGGER()));
  group.Disconnect();
}

class HiddenModule final : public rex::IModule, public IHidden {
 public:
  REX_MODULE_SERVES(IHidden)

  std::string_view GetName() const override { return "hidden"; }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override { return {}; }
  void Disconnect() override {}
  rex::Result<void> Init() override { return {}; }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    return rex::FindModuleInterface<IHidden>(*this, name, version);
  }
  int GetValue() const override { return 9; }
};

REX_TEST_CASE("a code module's private interface is not found by the public factory",
              "[base][module]") {
  HiddenModule module;
  rex::ModuleGroup group;
  REQUIRE(group.Add(module));
  REQUIRE(group.Connect());
  CHECK(group.Get<IHidden>() == nullptr);
  CHECK(group.FindAll(IHidden::kInterface.name, IHidden::kInterface.version).empty());
  IHidden* found = group.GetPrivateFactory().Get<IHidden>();
  REQUIRE(found != nullptr);
  CHECK(found->GetValue() == 9);
  group.Disconnect();
}

REX_TEST_CASE("the private factory finds a private interface a module serves", "[base][module]") {
  FakeHidden hidden;
  rex::ModuleGroup group;
  group.Serve(hidden, IHidden::kInterface);
  CHECK(group.Get<IHidden>() == nullptr);
  CHECK(group.FindAll(IHidden::kInterface.name, IHidden::kInterface.version).empty());
  IHidden* found = group.GetPrivateFactory().Get<IHidden>();
  REQUIRE(found != nullptr);
  CHECK(found->GetValue() == 9);
}

REX_TEST_CASE("the private interfaces of an unloaded module are not found", "[base][module]") {
  Events events;
  FakeModule a("A", events);
  HiddenModule hidden;
  rex::ModuleGroup group;
  REQUIRE(group.Add(a));
  REQUIRE(group.ConnectCore());
  REQUIRE(group.Add(hidden));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  REQUIRE(group.GetPrivateFactory().Get<IHidden>() != nullptr);
  group.UnloadToCore();
  CHECK(group.GetPrivateFactory().Get<IHidden>() == nullptr);
  group.Disconnect();
}

REX_TEST_CASE("the private factory skips a module that is listed and disconnected",
              "[base][module]") {
  HiddenModule hidden;
  rex::ModuleGroup group;
  REQUIRE(group.Add(hidden));
  CHECK(group.GetPrivateFactory().Get<IHidden>() == nullptr);
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  CHECK(group.GetPrivateFactory().Get<IHidden>() != nullptr);
  group.Disconnect();
  CHECK(group.GetPrivateFactory().Get<IHidden>() == nullptr);
  CHECK(group.GetPrivateFactory()
            .FindAll(IHidden::kInterface.name, IHidden::kInterface.version)
            .empty());
}

REX_TEST_CASE("a private interface asked at another version through the public factory is null",
              "[base][module]") {
  HiddenModule module;
  rex::ModuleGroup group;
  REQUIRE(group.Add(module));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  CHECK(group.Find(IHidden::kInterface.name, IHidden::kInterface.version + 1) == nullptr);
  CHECK(group.FindAll(IHidden::kInterface.name, IHidden::kInterface.version + 1).empty());
  group.Disconnect();
}

class TwoVersionModule final : public rex::IModule {
 public:
  static constexpr rex::InterfaceType kNewer{IExample::kInterface.name,
                                             IExample::kInterface.version + 1};

  std::string_view GetName() const override { return "two_versions"; }
  std::span<const rex::InterfaceType> GetServedInterfaces() const override {
    static constexpr rex::InterfaceType kServed[] = {IExample::kInterface, kNewer};
    return kServed;
  }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override { return {}; }
  void Disconnect() override {}
  rex::Result<void> Init() override { return {}; }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    if (name != IExample::kInterface.name) {
      return nullptr;
    }
    if (version == IExample::kInterface.version) {
      return &older_;
    }
    return version == kNewer.version ? &newer_ : nullptr;
  }

 private:
  class Value final : public IExample {
   public:
    explicit Value(int value) : value_(value) {}
    int GetValue() const override { return value_; }

   private:
    int value_;
  };

  Value older_{3};
  Value newer_{4};
};

REX_TEST_CASE("a name served at two versions is found at each", "[base][module]") {
  TwoVersionModule module;
  rex::ModuleGroup group;
  REQUIRE(group.Add(module));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  for (const rex::u32 version : {IExample::kInterface.version, TwoVersionModule::kNewer.version}) {
    auto* found = static_cast<IExample*>(group.Find(IExample::kInterface.name, version));
    REQUIRE(found != nullptr);
    CHECK(found->GetValue() == static_cast<int>(version));
    const auto all = group.FindAll(IExample::kInterface.name, version);
    REQUIRE(all.size() == 1);
    CHECK(all[0] == found);
  }
  group.Disconnect();
}

class UnlistedModule final : public rex::IModule, public IExample {
 public:
  std::string_view GetName() const override { return "unlisted"; }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override { return {}; }
  void Disconnect() override {}
  rex::Result<void> Init() override { return {}; }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    return rex::FindModuleInterface<IExample>(*this, name, version);
  }
  int GetValue() const override { return 4; }
};

REX_TEST_CASE("an interface a module answers without listing is never found", "[base][module]") {
  UnlistedModule module;
  rex::ModuleGroup group;
  REQUIRE(group.Add(module));
  REQUIRE(group.Connect());
  CHECK(group.Find(IExample::kInterface.name, IExample::kInterface.version) == nullptr);
  CHECK(group.FindAll(IExample::kInterface.name, IExample::kInterface.version).empty());
  group.Disconnect();
}

/** Serves IExample and reports what lookups find while it connects, inits and disconnects. */
class WatchedModule final : public rex::IModule, public IExample {
 public:
  WatchedModule(rex::ModuleGroup& group, FakeModule& other) : group_(group), other_(other) {}

  std::string_view GetName() const override { return "watched"; }
  std::span<const rex::InterfaceType> GetServedInterfaces() const override {
    static constexpr rex::InterfaceType kServed[] = {IExample::kInterface};
    return kServed;
  }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override { return {}; }
  void Disconnect() override { found_at_disconnect = FoundByGroup(); }
  rex::Result<void> Init() override {
    found_by_group_in_init = FoundByGroup();
    found_by_other_in_init = FoundByOther();
    if (fail_init) {
      return rex::Err(rex::ErrorCategory::kModule, "refused init");
    }
    return {};
  }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    return rex::FindModuleInterface<IExample>(*this, name, version);
  }
  int GetValue() const override { return 77; }

  bool Serves(const std::vector<IExample*>& found) const {
    return std::ranges::find(found, static_cast<const IExample*>(this)) != found.end();
  }
  bool FoundByGroup() const {
    const IExample* self = this;
    return group_.Find(IExample::kInterface.name, IExample::kInterface.version) ==
               static_cast<const rex::IInterface*>(self) ||
           group_.GetPrivateFactory().Find(IExample::kInterface.name,
                                           IExample::kInterface.version) ==
               static_cast<const rex::IInterface*>(self) ||
           Serves(group_.FindAll<IExample>());
  }
  bool FoundByOther() const {
    rex::IInterfaceFactory* factory = other_.kept;
    return factory->Get<IExample>() == this || Serves(factory->FindAll<IExample>());
  }

  bool fail_init = false;
  bool found_by_group_in_init = true;
  bool found_by_other_in_init = true;
  bool found_at_disconnect = true;

 private:
  rex::ModuleGroup& group_;
  FakeModule& other_;
};

REX_TEST_CASE("A lookup in a running group does not return a module before its Init returns",
              "[base]") {
  Events events;
  FakeModule early("early", events);
  rex::ModuleGroup group;
  WatchedModule late(group, early);
  REQUIRE(group.Add(early));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  REQUIRE(group.Add(late));
  CHECK_FALSE(late.found_by_group_in_init);
  CHECK_FALSE(late.found_by_other_in_init);
  CHECK(late.FoundByGroup());
  CHECK(late.FoundByOther());
  group.Disconnect();
}

REX_TEST_CASE("A lookup does not return a module whose Init failed", "[base]") {
  Events events;
  FakeModule early("early", events);
  rex::ModuleGroup group;
  WatchedModule late(group, early);
  late.fail_init = true;
  REQUIRE(group.Add(early));
  REQUIRE(group.Connect());
  REQUIRE(group.Init());
  CHECK_FALSE(group.Add(late));
  CHECK_FALSE(late.found_by_group_in_init);
  CHECK_FALSE(late.found_at_disconnect);
  CHECK_FALSE(late.FoundByGroup());
  CHECK_FALSE(late.FoundByOther());
  group.Disconnect();
}

REX_TEST_CASE("module group lookup cost", "[base][module][benchmark]") {
  constexpr size_t kModules = 10;
  constexpr size_t kLookups = 10000;
  Events events;
  std::vector<std::unique_ptr<FakeModule>> modules;
  rex::ModuleGroup group;
  for (size_t i = 0; i < kModules; ++i) {
    modules.push_back(std::make_unique<FakeModule>(std::format("module{}", i), events, 1));
    modules.back()->serves = i == kModules - 1;
    REQUIRE(group.Add(*modules.back()));
  }
  REQUIRE(group.Connect());
  const char* const listed = IExample::kInterface.name;
  const char* const missing = "rex::test::module_group_test::IMissing";
  const rex::u32 version = IExample::kInterface.version;
  REQUIRE(group.Find(listed, version) != nullptr);
  REQUIRE(group.Find(missing, version) == nullptr);
  BENCHMARK("baseline: 10000 iterations with no lookup") {
    for (size_t i = 0; i < kLookups; ++i) {
      Catch::Benchmark::keep_memory(&i);
    }
  };
  BENCHMARK("Find of a name the last of 10 modules lists, 10000 lookups") {
    for (size_t i = 0; i < kLookups; ++i) {
      Catch::Benchmark::keep_memory(group.Find(listed, version));
    }
  };
  BENCHMARK("Find of a name nobody serves, 10 modules, 10000 lookups") {
    for (size_t i = 0; i < kLookups; ++i) {
      Catch::Benchmark::keep_memory(group.Find(missing, version));
    }
  };
  group.Disconnect();
}
