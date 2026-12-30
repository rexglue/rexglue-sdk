/**
 * @file        tests/object_app.h
 * @brief       An app base for tests that link the module object libraries
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <rex/module.h>
#include <rex/platform.h>

#include "app/lifecycle.h"

namespace rex::app {
class TitleApp;
}  // namespace rex::app

namespace rex::test {

/** Adds the driver modules of the SDK, which the module list of a title app has. */
inline void AddSDKDrivers(std::vector<DeclaredModule>& list) {
#if REX_PLATFORM_WIN32
  list.push_back({.name = modules::kGraphicsXenosD3D12});
#endif
  list.push_back({.name = modules::kGraphicsXenosVulkan});
  list.push_back({.name = modules::kAudioSDL3});
  list.push_back({.name = modules::kInputSDL3});
  list.push_back({.name = modules::kUISDL3});
}

#ifdef REX_TEST_REAL_MODULES

/** The base app, with the modules supplied by the module libraries. */
template <typename Base>
class ObjectApp : public Base {
 public:
  template <typename... Args>
  explicit ObjectApp(Args&&... args) : Base(std::forward<Args>(args)...) {
    app::detail::SetDeclaredModules([this] { return DeclareModules(); });
  }

  ~ObjectApp() override { app::detail::SetDeclaredModules({}); }

 protected:
  /** Returns the module list of the app. */
  virtual std::vector<DeclaredModule> DeclareModules() {
    std::vector<DeclaredModule> list;
    for (const ModuleName& name :
         {modules::kFilesystem, modules::kXAM, modules::kXBDM, modules::kKernel}) {
      list.push_back({.name = name, .is_required = true, .keep_on_reload = true});
    }
    for (const ModuleName& name :
         {modules::kInput, modules::kAudio, modules::kUI, modules::kGraphics}) {
      list.push_back({.name = name, .is_required = true});
    }
    if constexpr (std::is_base_of_v<app::TitleApp, Base>) {
      AddSDKDrivers(list);
    }
    return list;
  }
};

#else

/**
 * The module instances an ObjectApp lists, built before the app base and destroyed after.
 * Defined in object_app.cpp, so the module headers stay out of the tests that include this one.
 */
class ObjectModules {
 public:
  ObjectModules();
  ~ObjectModules();

  /** Returns every module instance above core. */
  std::vector<IModule*> GetAll();

  /** Returns the core module instances, which live until the process ends. */
  static std::vector<IModule*> GetCore();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/**
 * Runs an app over the module objects linked into the test executable and loads only rexgpu from
 * its library. The core modules are objects that live until the process ends.
 */
template <typename Base>
class ObjectApp : private ObjectModules, public Base {
 public:
  template <typename... Args>
  explicit ObjectApp(Args&&... args) : Base(std::forward<Args>(args)...) {
    app::detail::SetDeclaredModules([this] { return DeclareModules(); });
  }

  ~ObjectApp() override { app::detail::SetDeclaredModules({}); }

 protected:
  /** Returns the module list of the app. */
  virtual std::vector<DeclaredModule> DeclareModules() {
    std::vector<DeclaredModule> list;
    for (IModule* module : GetCore()) {
      list.push_back({.name = module->GetName(),
                      .is_required = true,
                      .keep_on_reload = true,
                      .compiled_in = module});
    }
    for (IModule* module : GetAll()) {
      list.push_back({.name = module->GetName(), .is_required = true, .compiled_in = module});
    }
    list.push_back({.name = modules::kGraphics, .is_required = true});
    if constexpr (std::is_base_of_v<app::TitleApp, Base>) {
      AddSDKDrivers(list);
    }
    return list;
  }
};

#endif

}  // namespace rex::test
