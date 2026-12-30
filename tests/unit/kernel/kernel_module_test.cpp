/**
 * @file        tests/unit/kernel/kernel_module_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <mutex>
#include <span>
#include <string>
#include <vector>

#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include "base/core_unload.h"
#include "base/module_group.h"
#include "filesystem/filesystem_module.h"
#include "kernel/rexkernel_module.h"
#include "xam/xam_module.h"
#include "xam/xam_bodies.h"
#include "xbdm/xbdm_bodies.h"

extern "C" {
void __imp__CloseHandle(PPCContext& ctx, rex::u8* base);
}

namespace {

int g_body_calls = 0;

void CountingBody(PPCContext&, rex::u8*) {
  ++g_body_calls;
}

class RecordingSink final : public rex::log::ILogSink {
 public:
  void Write(const rex::log::Message& message) override {
    std::lock_guard lock(mutex_);
    lines_.emplace_back(message.text);
  }
  void Flush() override {}

  bool Contains(std::string_view text) {
    std::lock_guard lock(mutex_);
    for (const std::string& line : lines_) {
      if (line.find(text) != std::string::npos) {
        return true;
      }
    }
    return false;
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> lines_;
};

class FakeXAMExports final : public rex::xam::IXAMExports {
 public:
  FakeXAMExports() {
    const rex::xam::XAMExports real;
    for (const rex::xam::XAMExport& body : real.GetExports()) {
      bodies_.push_back({body.name, &CountingBody});
    }
  }
  std::span<const rex::xam::XAMExport> GetExports() const override { return bodies_; }

 private:
  std::vector<rex::xam::XAMExport> bodies_;
};

class EmptyXBDMExports final : public rex::xbdm::IXBDMExports {
 public:
  std::span<const rex::xbdm::XBDMExport> GetExports() const override { return {}; }
};

class FakeControls final : public rex::IInterfaceFactory {
 public:
  rex::IInterface* Find(std::string_view name, rex::u32 version) override {
    if (name == rex::xam::IXAMExports::kInterface.name &&
        version == rex::xam::IXAMExports::kInterface.version) {
      return &xam;
    }
    if (name == rex::xbdm::IXBDMExports::kInterface.name &&
        version == rex::xbdm::IXBDMExports::kInterface.version) {
      return &xbdm;
    }
    return nullptr;
  }
  std::vector<rex::IInterface*> FindAll(std::string_view name, rex::u32 version) override {
    rex::IInterface* found = Find(name, version);
    return found ? std::vector<rex::IInterface*>{found} : std::vector<rex::IInterface*>{};
  }

  FakeXAMExports xam;
  EmptyXBDMExports xbdm;
};

}  // namespace

REX_TEST_CASE(
    "rexkernel connects and inits in a group with settings, logger, filesystem and XAM and no "
    "UI system",
    "[kernel][module]") {
  rex::ModuleGroup group;
  rex::filesystem::FileSystemModule filesystem;
  rex::xam::XAMModule xam;
  rex::kernel::KernelModule kernel;
  REQUIRE(group.Add(filesystem));
  REQUIRE(group.Add(xam));
  REQUIRE(group.Add(kernel));
  REQUIRE(group.Connect());
  kernel.SetControls(group.GetPrivateFactory());
  REQUIRE(group.Init());
  group.Shutdown();
  group.Disconnect();
}

REX_TEST_CASE("rexkernel fails to connect without XAM, naming the XAM interface it requires",
              "[kernel][module]") {
  rex::ModuleGroup group;
  rex::filesystem::FileSystemModule filesystem;
  rex::kernel::KernelModule kernel;
  REQUIRE(group.Add(filesystem));
  REQUIRE(group.Add(kernel));
  const auto connected = group.Connect();
  REQUIRE_FALSE(connected);
  CHECK(connected.error().message.find(rex::xam::IXAMLanguageDetector::kInterface.name) !=
        std::string::npos);
}

REX_TEST_CASE("rexkernel added before XAM connects after it", "[kernel][module]") {
  rex::ModuleGroup group;
  rex::filesystem::FileSystemModule filesystem;
  rex::kernel::KernelModule kernel;
  rex::xam::XAMModule xam;
  REQUIRE(group.Add(filesystem));
  REQUIRE(group.Add(kernel));
  REQUIRE(group.Add(xam));
  REQUIRE(group.Connect());
  const rex::kernel::KernelServices* services = rex::kernel::GetKernelServices();
  REQUIRE(services != nullptr);
  CHECK(services->language != nullptr);
  group.Disconnect();
}

REX_TEST_CASE("rexkernel unbinds its XAM forwards when its Init fails after binding them",
              "[kernel][module]") {
  RecordingSink sink;
  const rex::ScopeGuard attached = REX_LOGGER().AddSink(sink);
  FakeControls controls;
  rex::ModuleGroup group;
  rex::filesystem::FileSystemModule filesystem;
  rex::xam::XAMModule xam;
  rex::kernel::KernelModule kernel;
  REQUIRE(group.Add(filesystem));
  REQUIRE(group.Add(xam));
  REQUIRE(group.Add(kernel));
  REQUIRE(group.Connect());
  kernel.SetControls(controls);
  REQUIRE_FALSE(group.Init());

  g_body_calls = 0;
  PPCContext ctx{};
  __imp__CloseHandle(ctx, nullptr);
  CHECK(g_body_calls == 0);
  CHECK(sink.Contains("__imp__CloseHandle was called"));
}

REX_TEST_CASE("rexkernel serves ICoreUnload through the private factory only", "[kernel][module]") {
  rex::ModuleGroup group;
  rex::filesystem::FileSystemModule filesystem;
  rex::xam::XAMModule xam;
  rex::kernel::KernelModule kernel;
  REQUIRE(group.Add(filesystem));
  REQUIRE(group.Add(xam));
  REQUIRE(group.Add(kernel));
  REQUIRE(group.Connect());
  CHECK(group.Get<rex::ICoreUnload>() == nullptr);
  CHECK(group.FindAll<rex::ICoreUnload>().empty());
  CHECK(group.GetPrivateFactory().Get<rex::ICoreUnload>() ==
        static_cast<rex::ICoreUnload*>(&kernel));
  group.Disconnect();
}
