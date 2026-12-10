/**
 * @file        tests/unit/base/module_loader_test.cpp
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
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <rex/init.h>
#include <rex/module.h>

#include "base/module_loader.h"

namespace rex::test::module_loader_test {

REX_DECLARE_INTERFACE(ILoaderExample, 1)
  virtual int GetValue() const = 0;
};

}  // namespace rex::test::module_loader_test

namespace {

using rex::test::module_loader_test::ILoaderExample;

using Events = std::vector<std::string>;

class LoaderModule final : public rex::IModule, public ILoaderExample {
 public:
  LoaderModule(std::string name, Events& events, bool serves = false)
      : name_(std::move(name)), events_(events), serves_(serves) {}

  std::string_view GetName() const override { return name_; }
  std::span<const rex::InterfaceType> GetRequiredInterfaces() const override { return {}; }
  std::span<const rex::InterfaceType> GetServedInterfaces() const override {
    static constexpr rex::InterfaceType kServed[] = {ILoaderExample::kInterface};
    return serves_ ? std::span<const rex::InterfaceType>(kServed)
                   : std::span<const rex::InterfaceType>();
  }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override {
    events_.push_back("connect " + name_);
    return {};
  }
  void Disconnect() override { events_.push_back("disconnect " + name_); }
  rex::Result<void> Init() override {
    events_.push_back("init " + name_);
    if (fail_init) {
      return rex::Err(rex::ErrorCategory::kModule, "init refused");
    }
    return {};
  }
  void Shutdown() override { events_.push_back("shutdown " + name_); }
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    if (serves_ && name == ILoaderExample::kInterface.name &&
        version == ILoaderExample::kInterface.version) {
      return static_cast<ILoaderExample*>(this);
    }
    return nullptr;
  }
  int GetValue() const override { return 1; }

  bool fail_init = false;

 private:
  std::string name_;
  Events& events_;
  bool serves_;
};

struct Running {
  rex::IInterfaceFactory* pub = nullptr;
  rex::IInterfaceFactory* priv = nullptr;
  rex::IModuleLoader* loader = nullptr;
};

rex::Config MakeConfig(std::vector<rex::IModule*> modules, Running& running) {
  rex::Config config;
  config.code_modules = std::move(modules);
  config.select_plugins =
      [&running](rex::IInterfaceFactory& pub,
                 rex::IInterfaceFactory& priv) -> rex::Result<std::vector<std::string>> {
    running.pub = &pub;
    running.priv = &priv;
    running.loader = priv.Get<rex::IModuleLoader>();
    return std::vector<std::string>{};
  };
  return config;
}

}  // namespace

REX_TEST_CASE("IModuleLoader adds a module that connects and inits immediately", "[base]") {
  Events events;
  LoaderModule first("first", events);
  LoaderModule added("added", events);
  Running running;
  REQUIRE(rex::Init(MakeConfig({&first}, running)));
  REQUIRE(running.loader != nullptr);
  events.clear();
  REQUIRE(running.loader->Add(added));
  const Events expected = {"connect added", "init added"};
  CHECK(events == expected);
  rex::Shutdown();
}

REX_TEST_CASE("A module added through IModuleLoader shuts down before the modules added at Init",
              "[base]") {
  Events events;
  LoaderModule first("first", events);
  LoaderModule added("added", events);
  Running running;
  REQUIRE(rex::Init(MakeConfig({&first}, running)));
  REQUIRE(running.loader->Add(added));
  events.clear();
  rex::Shutdown();
  const Events expected = {"shutdown added", "shutdown first", "disconnect added",
                           "disconnect first"};
  CHECK(events == expected);
}

REX_TEST_CASE(
    "A module that fails Init through IModuleLoader returns the error and is not in the group",
    "[base]") {
  Events events;
  LoaderModule first("first", events);
  LoaderModule failing("failing", events, true);
  failing.fail_init = true;
  Running running;
  REQUIRE(rex::Init(MakeConfig({&first}, running)));
  auto added = running.loader->Add(failing);
  REQUIRE_FALSE(added);
  CHECK(added.error().message.find("init refused") != std::string::npos);
  CHECK(running.pub->Find(ILoaderExample::kInterface.name, ILoaderExample::kInterface.version) ==
        nullptr);
  rex::Shutdown();
  CHECK(std::ranges::count(events, "shutdown failing") == 0);
}

REX_TEST_CASE("A public factory does not find IModuleLoader", "[base]") {
  Events events;
  LoaderModule first("first", events);
  Running running;
  REQUIRE(rex::Init(MakeConfig({&first}, running)));
  CHECK(running.priv->Find(rex::IModuleLoader::kInterface.name,
                           rex::IModuleLoader::kInterface.version) != nullptr);
  CHECK(running.pub->Find(rex::IModuleLoader::kInterface.name,
                          rex::IModuleLoader::kInterface.version) == nullptr);
  rex::Shutdown();
}

REX_TEST_CASE(
    "Lookups on other threads during an IModuleLoader add return null or the added module",
    "[base]") {
  Events events;
  LoaderModule first("first", events);
  LoaderModule added("added", events, true);
  Running running;
  REQUIRE(rex::Init(MakeConfig({&first}, running)));
  constexpr rex::InterfaceType kUnserved{"rex.test.module_loader_test.IUnserved", 1};
  std::atomic<int> torn{0};
  std::atomic<int> started{0};
  std::atomic<int> after_add{0};
  std::atomic<bool> added_done{false};
  const char* capped = nullptr;
  {
    std::vector<std::jthread> threads;
    threads.reserve(4);
    for (int i = 0; i < 4; ++i) {
      threads.emplace_back([&](const std::stop_token& stop) {
        bool counted = false;
        while (!stop.stop_requested()) {
          rex::IInterface* served = running.pub->Find(ILoaderExample::kInterface.name,
                                                      ILoaderExample::kInterface.version);
          rex::IInterface* unserved = running.pub->Find(kUnserved.name, kUnserved.version);
          if (served != nullptr && served != static_cast<ILoaderExample*>(&added)) {
            ++torn;
          }
          if (unserved != nullptr) {
            ++torn;
          }
          if (!counted) {
            counted = true;
            ++started;
          }
          if (added_done.load() && served != nullptr) {
            ++after_add;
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
      REQUIRE(running.loader->Add(added));
      added_done = true;
      for (int i = 0; i < kYieldCap && after_add.load() < 4; ++i) {
        std::this_thread::yield();
      }
      if (after_add.load() < 4) {
        capped = "the lookups never saw the added module";
      }
    }
  }
  rex::Shutdown();
  if (capped) {
    FAIL(capped);
  }
  CHECK(torn.load() == 0);
}
