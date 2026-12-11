/**
 * @file        tests/modules/reload_module.cpp
 * @brief       Module that serves IReloadService and counts its Connect calls
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "reload_service.h"

namespace {

using rex::test::IReloadService;

int g_connects = 0;
int g_destroyed = 0;

class ReloadObject final : public rex::test::IReloadObject {
 public:
  ~ReloadObject() override { ++g_destroyed; }
};

class ReloadModule final : public rex::IModule, public IReloadService {
 public:
  REX_MODULE_SERVES(IReloadService)

  std::string_view GetName() const override { return "reload"; }
  rex::Result<void> Connect(rex::IInterfaceFactory&) override {
    ++g_connects;
    return {};
  }
  void Disconnect() override {}
  rex::Result<void> Init() override { return {}; }
  void Shutdown() override {}
  rex::IInterface* QueryInterface(std::string_view name, rex::u32 version) override {
    return rex::FindModuleInterface<IReloadService>(*this, name, version);
  }
  int GetConnectCount() const override { return g_connects; }
  int GetDestroyedCount() const override { return g_destroyed; }
  std::unique_ptr<rex::test::IReloadObject> MakeObject() override {
    return std::make_unique<ReloadObject>();
  }
};

}  // namespace

REX_DECLARE_MODULE(ReloadModule)
