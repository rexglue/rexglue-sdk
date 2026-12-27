/**
 * @file        tests/unit/kernel/shim_xd3d_test.cpp
 * @brief       The XD3D device of a title and the shims that call its managers
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <atomic>
#include <memory>
#include <span>
#include <string_view>

#include <rex/guest.h>
#include <rex/kernel/xd3d.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>
#include <rex/ppc/image.h>
#include <rex/ppc/recompiled_code.h>

#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "kernel/title_state.h"

REX_EXTERN(rexshim_D3DDevice_Swap);
REX_EXTERN(rexshim_D3DDevice_AddRef);
REX_EXTERN(rexshim_D3DDevice_Release);
REX_EXTERN(rexshim_D3DDevice_SetVerticalBlankCallback);
REX_EXTERN(rexshim_D3DDevice_BlockOnSecondaryPosition);
REX_EXTERN(rexshim_D3DDevice_ClearF);
REX_EXTERN(rexshim_D3DDevice_SetPWLGamma);
REX_EXTERN(rexshim_XGRegisterPixelShader);
REX_EXTERN(rexshim_XGRegisterVertexShader);

namespace {

namespace xd3d = rex::kernel::xd3d;

constexpr u32 kDeviceAddress = 0x82000200;
constexpr u32 kCallback = 0x82000100;
constexpr u32 kTexture = 0x82000300;
constexpr u32 kRingOffset = 0x30;

std::atomic<u32> g_swap_calls{0};
std::atomic<u32> g_swap_device{0};
std::atomic<u32> g_swap_texture{0};

REX_FUNC(OriginalSwap) {
  g_swap_calls.fetch_add(1);
  g_swap_device = ctx.r3.u32;
  g_swap_texture = ctx.r4.u32;
  ctx.r3.u64 = 7;
}

REX_FUNC(OriginalReturnZero) {
  ctx.r3.u64 = 0;
}

struct ForwardedCall {
  std::array<u32, 6> arguments{};
  f64 z = 0.0;
};
ForwardedCall g_forwarded;

REX_FUNC(OriginalRecord) {
  g_forwarded = {{ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32},
                 ctx.f1.f64};
  ctx.r3.u64 = 7;
}

const rex::ppc::PPCOriginalFunction kOriginals[] = {
    {"D3DDevice_AddRef", OriginalRecord},
    {"D3DDevice_Release", OriginalRecord},
    {"D3DDevice_BlockOnSecondaryPosition", OriginalRecord},
    {"D3DDevice_ClearF", OriginalRecord},
    {"D3DDevice_SetPWLGamma", OriginalRecord},
    {"XGRegisterPixelShader", OriginalRecord},
    {"XGRegisterVertexShader", OriginalRecord},
    {"D3DDevice_Swap", OriginalSwap},
    {"D3DDevice_SetVerticalBlankCallback", OriginalReturnZero},
    {nullptr, nullptr},
};

const rex::ppc::PPCOriginalFunction kUnknownOriginals[] = {
    {"D3DDevice_Unknown", OriginalReturnZero},
    {nullptr, nullptr},
};

const rex::ppc::PPCShimConfigValue kValues[] = {
    {"xd3d.ring_buffer_offset", kRingOffset},
    {"xd3d.absent.D3DDevice_SetViewport", 1},
    {nullptr, 0},
};

rex::ppc::PPCImage MakeImage() {
  rex::ppc::PPCImage image = rex::test::MakeTitleImage();
  image.shim_originals = kOriginals;
  image.shim_values = kValues;
  return image;
}

void Attach(rex::test::LoadedTitle& title, std::span<xd3d::Device* const> devices = {}) {
  const auto attached =
      StateOf(title.runtime)
          .AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}, devices);
  INFO((attached ? std::string() : attached.error().message));
  REQUIRE(attached);
}

class CountingPresentManager final : public xd3d::PresentManager {
 public:
  using PresentManager::PresentManager;

  rex::i32 Swap(u32 texture, u32 scaler) override {
    ++calls;
    return PresentManager::Swap(texture, scaler) + 1;
  }

  int calls = 0;
};

class CountingDevice final : public xd3d::Device {
 public:
  CountingDevice() {
    auto manager = std::make_unique<CountingPresentManager>(*this);
    present = manager.get();
    SetPresentManager(std::move(manager));
  }

  CountingPresentManager* present = nullptr;
};

class RinglessSetupDevice final : public xd3d::Device {
 public:
  using Device::InitializeWithoutRing;
};

class RecordingInterrupts final : public rex::IGuestInterrupts {
 public:
  rex::Result<void> RaiseGraphicsInterrupt(u32, u32) override { return {}; }

  rex::Result<void> RunInterruptRoutine(u32 routine, std::span<const u64> arguments, u32) override {
    ++calls;
    address = routine;
    data = arguments.empty() ? 0 : static_cast<u32>(arguments.front());
    return {};
  }

  rex::Result<rex::ScopeGuard> StartHostThread(
      std::string_view, rex::MoveOnlyFunction<void(std::stop_token)>) override {
    return rex::Err<rex::ScopeGuard>(rex::ErrorCategory::kRuntime, "no host threads");
  }

  int calls = 0;
  u32 address = 0;
  u32 data = 0;
};

}  // namespace

REX_TEST_CASE("An XD3D shim calls the replaced manager and the base manager calls the original",
              "[kernel][shim]") {
  const rex::ppc::PPCImage image = MakeImage();
  CountingDevice device;
  rex::test::LoadedTitle title(&image);
  const std::array<xd3d::Device*, 1> devices{&device};
  Attach(title, devices);
  CHECK(xd3d::GetTitleDevice() == &device);

  g_swap_calls = 0;
  PPCContext ctx{};
  ctx.r3.u64 = kDeviceAddress;
  ctx.r4.u64 = kTexture;
  rexshim_D3DDevice_Swap(ctx, StateOf(title.runtime).GetAddressSpace()->GetVirtualMembase());

  CHECK(device.present->calls == 1);
  CHECK(g_swap_calls == 1);
  CHECK(g_swap_device == kDeviceAddress);
  CHECK(g_swap_texture == kTexture);
  CHECK(ctx.r3.u32 == 8);
  CHECK(device.GetDeviceAddress() == kDeviceAddress);
  CHECK(device.GetPresentManager().GetSwapCount() == 1);
}

REX_TEST_CASE("The XD3D base managers pass the arguments of the shims to the originals",
              "[kernel][shim]") {
  const rex::ppc::PPCImage image = MakeImage();
  rex::test::LoadedTitle title(&image);
  Attach(title);
  u8* base = StateOf(title.runtime).GetAddressSpace()->GetVirtualMembase();

  const auto call = [base](PPCFunc* shim) {
    g_forwarded = {};
    PPCContext ctx{};
    ctx.r3.u64 = kDeviceAddress;
    ctx.r4.u64 = 4;
    ctx.r5.u64 = kTexture;
    ctx.r6.u64 = kCallback;
    ctx.r7.u64 = 7;
    ctx.r8.u64 = 8;
    ctx.f1.f64 = 0.5;
    shim(ctx, base);
    return ctx.r3.u32;
  };

  call(rexshim_D3DDevice_ClearF);
  CHECK(g_forwarded.arguments[0] == kDeviceAddress);
  CHECK(g_forwarded.arguments[1] == 4);
  CHECK(g_forwarded.arguments[2] == kTexture);
  CHECK(g_forwarded.arguments[3] == kCallback);
  CHECK(g_forwarded.arguments[5] == 8);
  CHECK(g_forwarded.z == 0.5);

  for (PPCFunc* shim : {rexshim_D3DDevice_AddRef, rexshim_D3DDevice_Release}) {
    CHECK(call(shim) == 7);
    CHECK(g_forwarded.arguments[0] == kDeviceAddress);
  }

  call(rexshim_D3DDevice_SetPWLGamma);
  CHECK(g_forwarded.arguments[2] == kTexture);
  call(rexshim_D3DDevice_BlockOnSecondaryPosition);
  CHECK(g_forwarded.arguments[2] == kTexture);

  for (PPCFunc* shim : {rexshim_XGRegisterVertexShader, rexshim_XGRegisterPixelShader}) {
    call(shim);
    CHECK(g_forwarded.arguments[0] == kDeviceAddress);
    CHECK(g_forwarded.arguments[1] == 4);
  }
}

REX_TEST_CASE("A Direct3D call without an original or a title thread returns zero",
              "[kernel][shim]") {
  const rex::ppc::PPCImage image = MakeImage();
  rex::test::LoadedTitle title(&image);
  Attach(title);
  xd3d::Device* device = xd3d::GetTitleDevice();
  REQUIRE(device != nullptr);

  CHECK_FALSE(device->HasOriginal("D3DDevice_GetViewport"));
  CHECK(device->CallOriginal<u32>("D3DDevice_GetViewport") == 0);

  g_swap_calls = 0;
  CHECK(device->HasOriginal("D3DDevice_Swap"));
  CHECK(device->CallOriginal<u32>("D3DDevice_Swap", 0u, 0u, 0u) == 0);
  CHECK(g_swap_calls == 0);

  CHECK(device->GetLayout().ring_buffer_offset == kRingOffset);
  CHECK(device->GetLayout().registers_offset == xd3d::kNoOffset);
  CHECK(device->IsMissingFromTitle("D3DDevice_SetViewport"));
  CHECK_FALSE(device->IsMissingFromTitle("D3DDevice_GetViewport"));
}

REX_TEST_CASE("The XD3D device counts vertical blanks and calls the title's callback",
              "[kernel][shim]") {
  const rex::ppc::PPCImage image = MakeImage();
  rex::test::LoadedTitle title(&image);
  Attach(title);
  xd3d::Device* device = xd3d::GetTitleDevice();
  REQUIRE(device != nullptr);
  xd3d::PresentManager& present = device->GetPresentManager();
  RecordingInterrupts interrupts;

  present.RaiseVBlank(interrupts);
  CHECK(present.GetVBlankCount() == 1);
  CHECK(interrupts.calls == 0);

  PPCContext ctx{};
  ctx.r3.u64 = kDeviceAddress;
  ctx.r4.u64 = kCallback;
  rexshim_D3DDevice_SetVerticalBlankCallback(
      ctx, StateOf(title.runtime).GetAddressSpace()->GetVirtualMembase());
  present.RaiseVBlank(interrupts);

  CHECK(interrupts.calls == 1);
  CHECK(interrupts.address == kCallback);
  REQUIRE(interrupts.data != 0);
  auto& memory = StateOf(title.runtime).GetGuestMemory();
  using VBlankData = std::array<rex::be_u32, 3>;
  const auto data = memory.Load<VBlankData>(interrupts.data);
  REQUIRE(data);
  CHECK(u32{(*data)[0]} == 2);
  CHECK(u32{(*data)[1]} == 0);

  xd3d::PresentParameters parameters{};
  parameters.refresh_rate = 50;
  parameters.presentation_interval = 2;
  present.SetPresentParameters(parameters);
  CHECK(present.GetRefreshRate() == 50);
  CHECK(present.GetPresentationInterval() == 2);

  device->DetachTitle();
  CHECK_FALSE(memory.GetReadOnlySpan(interrupts.data, sizeof(VBlankData)));
  CHECK(present.GetPresentationInterval() == 0);
}

REX_TEST_CASE("An XD3D device attaches without recompiled code", "[kernel][shim]") {
  rex::test::LoadedTitle title;
  Attach(title);
  xd3d::Device* device = xd3d::GetTitleDevice();
  REQUIRE(device != nullptr);
  CHECK_FALSE(device->HasOriginal("D3DDevice_Swap"));
  CHECK(device->GetLayout().ring_buffer_offset == xd3d::kNoOffset);
}

REX_TEST_CASE("An XD3D attach reports a function the runtime does not have", "[kernel][shim]") {
  rex::ppc::PPCImage image = MakeImage();
  image.shim_originals = kUnknownOriginals;
  rex::test::LoadedTitle title;
  xd3d::Device device;

  const auto attached = device.AttachTitle(
      {StateOf(title.runtime).GetGuestMemory(), &image, nullptr, rex::VideoMode{}});

  REQUIRE_FALSE(attached);
  CHECK(attached.error().message.contains("D3DDevice_Unknown"));
  device.DetachTitle();
  device.DetachTitle();
}

REX_TEST_CASE("A title does not attach when two modules provide an XD3D device", "[kernel][shim]") {
  xd3d::Device first;
  xd3d::Device second;
  rex::test::LoadedTitle title;
  const std::array<xd3d::Device*, 2> devices{&first, &second};

  const auto attached =
      StateOf(title.runtime)
          .AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}, devices);

  REQUIRE_FALSE(attached);
  CHECK(attached.error().message.contains("modules provide an XD3D device"));
}

REX_TEST_CASE("An XD3D setup without a ring reports what it needs", "[kernel][shim]") {
  rex::ppc::PPCImage image = MakeImage();
  rex::test::LoadedTitle title;
  auto& memory = StateOf(title.runtime).GetGuestMemory();
  RinglessSetupDevice device;

  REQUIRE(device.AttachTitle({memory, &image, nullptr, rex::VideoMode{}}));
  auto setup = device.InitializeWithoutRing(nullptr);
  REQUIRE_FALSE(setup);
  CHECK(setup.error().message.contains("D3D__XenonGpu_Initialize"));
  device.DetachTitle();

  image.shim_values = nullptr;
  REQUIRE(device.AttachTitle({memory, &image, nullptr, rex::VideoMode{}}));
  setup = device.InitializeWithoutRing(nullptr);
  REQUIRE_FALSE(setup);
  CHECK(setup.error().message.contains("ring"));
  device.DetachTitle();
}
