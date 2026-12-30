/**
 * @file        tests/unit/base/module_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <initializer_list>
#include <span>
#include <string_view>
#include <vector>

#include <rex/kernel/object/object_table.h>
#include <rex/module.h>

namespace rex::test::module_test {

REX_DECLARE_INTERFACE(IExample, 3)
  virtual int GetValue() const = 0;
};

REX_DECLARE_INTERFACE(IOther, 1)};

REX_DECLARE_INTERFACE(IRequired, 1)};

REX_DECLARE_INTERFACE(IEarlier, 2)};

REX_DECLARE_INTERFACE(IAlso, 4)};

}  // namespace rex::test::module_test

namespace {

using rex::test::module_test::IAlso;
using rex::test::module_test::IEarlier;
using rex::test::module_test::IExample;
using rex::test::module_test::IOther;
using rex::test::module_test::IRequired;

class FakeExample final : public IExample {
 public:
  int GetValue() const override { return 7; }
};

class FakeOther final : public IOther {};

class DeclaredModule final : public rex::Module, public IExample, public IOther {
 public:
  REX_MODULE_NAME(rex::ModuleName("declared"))
  REX_SERVES(IExample, IOther)
  REX_REQUIRES(IRequired, IAlso)
  REX_START_AFTER_INTERFACE(IEarlier)

  int GetValue() const override { return 5; }
};

class RequiresOnlyModule final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("requires_only"))
  REX_REQUIRES(IRequired)
};

class InitAfterOnlyModule final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("init_after_only"))
  REX_START_AFTER_INTERFACE(IEarlier)
};

class ServedFromModule final : public rex::Module {
 public:
  REX_MODULE_NAME(rex::ModuleName("served_from"))
  REX_SERVES_FROM(Current(), IExample)

  FakeExample* current = nullptr;
  int evaluations = 0;

 private:
  FakeExample& Current() {
    ++evaluations;
    return *current;
  }
};

class RuntimeNamedModule final : public rex::Module {
 public:
  explicit RuntimeNamedModule(std::string_view name) : name_(name) {}

  const rex::ModuleName& GetName() const override { return name_; }
  std::span<const rex::InterfaceType> GetServedInterfaces() const override {
    static constexpr rex::InterfaceType kServed[] = {IOther::kInterface};
    return kServed;
  }
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    return rex::FindModuleInterface<IOther>(other_, name, version);
  }

 private:
  rex::ModuleName name_;
  FakeOther other_;
};

bool SameTypes(std::span<const rex::InterfaceType> types,
               std::initializer_list<rex::InterfaceType> expected) {
  return std::ranges::equal(types, expected,
                            [](const rex::InterfaceType& a, const rex::InterfaceType& b) {
                              return std::string_view(a.name) == b.name && a.version == b.version &&
                                     a.is_private == b.is_private;
                            });
}

class FakeFactory final : public rex::IInterfaceFactory {
 public:
  rex::IInterface* Find(std::string_view name, rex::u32 version) override {
    if (name == IExample::kInterface.name && version == IExample::kInterface.version) {
      return &example_;
    }
    return nullptr;
  }
  std::vector<rex::IInterface*> FindAll(std::string_view name, rex::u32 version) override {
    rex::IInterface* found = Find(name, version);
    return found ? std::vector<rex::IInterface*>{found} : std::vector<rex::IInterface*>{};
  }

 private:
  FakeExample example_;
};

}  // namespace

static_assert(std::string_view(rex::IModule::kInterface.name) == "rex::IModule");
static_assert(std::string_view(rex::kernel::IObjectTable::kInterface.name) ==
              "rex::kernel::IObjectTable");
static_assert(std::string_view(IExample::kInterface.name) == "rex::test::module_test::IExample");
static_assert(!IExample::kInterface.is_private);

REX_TEST_CASE("a declared interface carries its qualified type name and version",
              "[base][module]") {
  CHECK(std::string_view(IExample::kInterface.name) == "rex::test::module_test::IExample");
  CHECK(IExample::kInterface.version == 3);
}

REX_TEST_CASE("the factory finds an interface by its qualified type name", "[base][module]") {
  FakeFactory factory;
  CHECK(factory.Find("rex::test::module_test::IExample", 3) != nullptr);
  CHECK(factory.Find("IExample", 3) == nullptr);
}

REX_TEST_CASE("the factory returns the served interface for the exact version", "[base][module]") {
  FakeFactory factory;
  IExample* example = factory.Get<IExample>();
  REQUIRE(example != nullptr);
  CHECK(example->GetValue() == 7);
}

REX_TEST_CASE("the factory returns null for another name", "[base][module]") {
  FakeFactory factory;
  CHECK(factory.Get<IOther>() == nullptr);
}

REX_TEST_CASE(
    "a module declared with the class body macros reports its name, interfaces and requirements",
    "[base][module]") {
  DeclaredModule module;
  CHECK(module.GetName() == rex::ModuleName("declared"));
  CHECK(SameTypes(module.GetServedInterfaces(), {IExample::kInterface, IOther::kInterface}));
  CHECK(module.QueryInterface(IExample::kInterface.name, IExample::kInterface.version) ==
        static_cast<IExample*>(&module));
  CHECK(module.QueryInterface(IOther::kInterface.name, IOther::kInterface.version) ==
        static_cast<IOther*>(&module));
  CHECK(module.QueryInterface(IExample::kInterface.name, IExample::kInterface.version + 1) ==
        nullptr);
  CHECK(module.QueryInterface(IRequired::kInterface.name, IRequired::kInterface.version) ==
        nullptr);
  const rex::ModuleRequirements requirements = module.GetRequirements();
  CHECK(SameTypes(requirements.required, {IRequired::kInterface, IAlso::kInterface}));
  CHECK(SameTypes(requirements.init_after, {IEarlier::kInterface}));
  FakeFactory factory;
  CHECK(module.Connect(factory));
  CHECK(module.Init());
  module.Shutdown();
  module.Disconnect();
}

REX_TEST_CASE("REX_REQUIRES and REX_START_AFTER_INTERFACE each fill only their own list",
              "[base][module]") {
  RequiresOnlyModule requires_only;
  CHECK(SameTypes(requires_only.GetRequirements().required, {IRequired::kInterface}));
  CHECK(requires_only.GetRequirements().init_after.empty());
  CHECK(requires_only.GetServedInterfaces().empty());
  InitAfterOnlyModule init_after_only;
  CHECK(init_after_only.GetRequirements().required.empty());
  CHECK(SameTypes(init_after_only.GetRequirements().init_after, {IEarlier::kInterface}));
}

REX_TEST_CASE("REX_SERVES_FROM answers from the object its expression gives at each lookup",
              "[base][module]") {
  FakeExample first;
  FakeExample second;
  ServedFromModule module;
  CHECK(SameTypes(module.GetServedInterfaces(), {IExample::kInterface}));
  module.current = &first;
  CHECK(module.QueryInterface(IExample::kInterface.name, IExample::kInterface.version) ==
        static_cast<IExample*>(&first));
  module.current = &second;
  CHECK(module.QueryInterface(IExample::kInterface.name, IExample::kInterface.version) ==
        static_cast<IExample*>(&second));
  CHECK(module.evaluations == 2);
}

REX_TEST_CASE("a Module with a run time name and its own QueryInterface answers as it defines",
              "[base][module]") {
  RuntimeNamedModule module("named_at_run_time");
  CHECK(module.GetName() == rex::ModuleName("named_at_run_time"));
  CHECK(SameTypes(module.GetServedInterfaces(), {IOther::kInterface}));
  CHECK(module.QueryInterface(IOther::kInterface.name, IOther::kInterface.version) != nullptr);
  CHECK(module.QueryInterface(IExample::kInterface.name, IExample::kInterface.version) == nullptr);
  CHECK(module.GetRequirements().required.empty());
  CHECK(module.GetRequirements().init_after.empty());
}

static_assert(rex::ModuleName::IsValid("rexapu-sdl3"));
static_assert(rex::ModuleName::IsValid("A_1.b"));
static_assert(!rex::ModuleName::IsValid(""));
static_assert(!rex::ModuleName::IsValid("."));
static_assert(!rex::ModuleName::IsValid(".."));
static_assert(!rex::ModuleName::IsValid("a/b"));
static_assert(!rex::ModuleName::IsValid("a\\b"));
static_assert(!rex::ModuleName::IsValid("a b"));
static_assert(std::is_trivially_copyable_v<rex::ModuleName>);

REX_TEST_CASE("a module name holds 63 characters and not 64", "[base][module]") {
  const std::string longest(63, 'a');
  REQUIRE(rex::ModuleName::IsValid(longest));
  CHECK(rex::ModuleName(longest).GetText() == longest);
  CHECK_FALSE(rex::ModuleName::IsValid(longest + 'a'));
}
