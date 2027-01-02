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

constexpr rex::ModuleName kReloadModule{"rexmodule-test-reload"};

using rex::test::IReloadService;

int g_connects = 0;
int g_destroyed = 0;

class ReloadObject final : public rex::test::IReloadObject {
 public:
  ~ReloadObject() override { ++g_destroyed; }
};

class ReloadModule final : public rex::Module, public IReloadService {
 public:
  REX_MODULE_NAME(kReloadModule)
  REX_SERVES(IReloadService)

  rex::Result<void> Connect(rex::IInterfaceFactory&) override {
    ++g_connects;
    return {};
  }
  int GetConnectCount() const override { return g_connects; }
  int GetDestroyedCount() const override { return g_destroyed; }
  std::unique_ptr<rex::test::IReloadObject> MakeObject() override {
    return std::make_unique<ReloadObject>();
  }
};

}  // namespace

REX_DECLARE_MODULE(ReloadModule)
