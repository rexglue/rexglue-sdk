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
#include <rex/kernel/memory_view.h>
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
REX_EXTERN(rexshim_D3D__CDevice__BlockOnSecondaryPosition);
REX_EXTERN(rexshim_D3D__CDevice__BlockOnFence);
REX_EXTERN(rexshim_D3DDevice_BeginIndexedVertices);
REX_EXTERN(rexshim_D3DDevice_DrawIndexedVerticesUP);
REX_EXTERN(rexshim_D3DDevice_BlockOnFence);
REX_EXTERN(rexshim_D3DDevice_EndZPass);
REX_EXTERN(rexshim_D3DDevice_GetPixelShader);
REX_EXTERN(rexshim_D3DDevice_GetVertexShader);
REX_EXTERN(rexshim_D3DDevice_InsertFence);
REX_EXTERN(rexshim_D3DDevice_IsFencePending);
REX_EXTERN(rexshim_D3DDevice_SetRingBufferParameters);
REX_EXTERN(rexshim_D3DDevice_ClearF);
REX_EXTERN(rexshim_D3DDevice_SetPWLGamma);
REX_EXTERN(rexshim_D3DDevice_UnsetAll);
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

std::atomic<u32> g_fence_waits{0};
std::atomic<u32> g_device_fence_waits{0};

REX_FUNC(OriginalBlockOnFence) {
  g_fence_waits.fetch_add(1);
  const u32 fence = ctx.r3.u32;
  ctx.r3.u64 = kDeviceAddress;
  ctx.r4.u64 = fence;
  rexshim_D3D__CDevice__BlockOnFence(ctx, base);
}

REX_FUNC(OriginalDeviceBlockOnFence) {
  g_device_fence_waits.fetch_add(1);
  g_forwarded = {{ctx.r3.u32, ctx.r4.u32}, 0.0};
}

u32 g_stack_argument = 0;

REX_FUNC(OriginalBeginIndexedVertices) {
  g_forwarded = {{ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r9.u32, ctx.r10.u32}, 0.0};
  g_stack_argument = *rex::memory::GuestToHostPointer<rex::be_u32*>(base, ctx.r1.u32 + 0x54);
  ctx.r3.u64 = 7;
}

const rex::ppc::PPCOriginalFunction kOriginals[] = {
    {"D3DDevice_AddRef", OriginalRecord},
    {"D3DDevice_Release", OriginalRecord},
    {"D3D__CDevice__BlockOnFence", OriginalDeviceBlockOnFence},
    {"D3D__CDevice__BlockOnSecondaryPosition", OriginalRecord},
    {"D3DDevice_BeginIndexedVertices", OriginalBeginIndexedVertices},
    {"D3DDevice_DrawIndexedVerticesUP", OriginalBeginIndexedVertices},
    {"D3DDevice_BlockOnFence", OriginalBlockOnFence},
    {"D3DDevice_EndZPass", OriginalRecord},
    {"D3DDevice_GetPixelShader", OriginalRecord},
    {"D3DDevice_GetVertexShader", OriginalRecord},
    {"D3DDevice_InsertFence", OriginalRecord},
    {"D3DDevice_IsFencePending", OriginalRecord},
    {"D3DDevice_SetRingBufferParameters", OriginalRecord},
    {"D3DDevice_ClearF", OriginalRecord},
    {"D3DDevice_SetPWLGamma", OriginalRecord},
    {"D3DDevice_UnsetAll", OriginalRecord},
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

void Attach(rex::test::LoadedTitle& title, std::span<xd3d::DeviceBase* const> devices = {}) {
  const auto attached =
      StateOf(title.runtime)
          .AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}, devices);
  INFO((attached ? std::string() : attached.error().message));
  REQUIRE(attached);
}

class CountingPresentManager final : public xd3d::PresentManagerBase {
 public:
  using PresentManagerBase::PresentManagerBase;

  rex::i32 Swap(u32 texture, u32 scaler) override {
    ++calls;
    return PresentManagerBase::Swap(texture, scaler) + 1;
  }

  int calls = 0;
};

class CountingDevice final : public xd3d::DeviceBase {
 public:
  CountingDevice() {
    auto manager = std::make_unique<CountingPresentManager>(*this);
    present = manager.get();
    SetPresentManager(std::move(manager));
  }

  CountingPresentManager* present = nullptr;
};

class RinglessSetupDevice final : public xd3d::DeviceBase {
 public:
  using DeviceBase::InitializeWithoutRing;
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
  const std::array<xd3d::DeviceBase*, 1> devices{&device};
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

  call(rexshim_D3DDevice_UnsetAll);
  CHECK(g_forwarded.arguments[0] == kDeviceAddress);

  call(rexshim_D3DDevice_SetPWLGamma);
  CHECK(g_forwarded.arguments[2] == kTexture);
  call(rexshim_D3D__CDevice__BlockOnSecondaryPosition);
  CHECK(g_forwarded.arguments[2] == kTexture);

  for (PPCFunc* shim : {rexshim_D3DDevice_GetVertexShader, rexshim_D3DDevice_GetPixelShader}) {
    call(shim);
    CHECK(g_forwarded.arguments[0] == kDeviceAddress);
    CHECK(g_forwarded.arguments[1] == 4);
  }
  for (PPCFunc* shim : {rexshim_D3DDevice_SetRingBufferParameters, rexshim_D3DDevice_EndZPass,
                        rexshim_D3DDevice_InsertFence, rexshim_D3DDevice_IsFencePending}) {
    CHECK(call(shim) == 7);
    CHECK(g_forwarded.arguments[0] == kDeviceAddress);
  }

  for (PPCFunc* shim : {rexshim_XGRegisterVertexShader, rexshim_XGRegisterPixelShader}) {
    call(shim);
    CHECK(g_forwarded.arguments[0] == kDeviceAddress);
    CHECK(g_forwarded.arguments[1] == 4);
  }
}

REX_TEST_CASE("The XD3D fence wait of a title reaches the wait of the device once",
              "[kernel][shim]") {
  const rex::ppc::PPCImage image = MakeImage();
  rex::test::LoadedTitle title(&image);
  Attach(title);

  g_fence_waits = 0;
  g_device_fence_waits = 0;
  PPCContext ctx{};
  ctx.r3.u64 = 9;
  rexshim_D3DDevice_BlockOnFence(ctx,
                                 StateOf(title.runtime).GetAddressSpace()->GetVirtualMembase());

  CHECK(g_fence_waits == 1);
  CHECK(g_device_fence_waits == 1);
  CHECK(g_forwarded.arguments[0] == kDeviceAddress);
  CHECK(g_forwarded.arguments[1] == 9);
}

REX_TEST_CASE("The XD3D shim of indexed vertices passes the argument on the stack",
              "[kernel][shim]") {
  const rex::ppc::PPCImage image = MakeImage();
  rex::test::LoadedTitle title(&image);
  Attach(title);
  u8* base = StateOf(title.runtime).GetAddressSpace()->GetVirtualMembase();
  const auto stack = StateOf(title.runtime)
                         .GetGuestMemory()
                         .Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(stack);

  g_forwarded = {};
  g_stack_argument = 0;
  PPCContext ctx{};
  ctx.r1.u64 = *stack + 0x100;
  ctx.r3.u64 = kDeviceAddress;
  ctx.r4.u64 = 4;
  ctx.r5.u64 = 5;
  ctx.r9.u64 = 8;
  ctx.r10.u64 = kTexture;
  *rex::memory::GuestToHostPointer<rex::be_u32*>(base, ctx.r1.u32 + 0x54) = kCallback;
  rexshim_D3DDevice_BeginIndexedVertices(ctx, base);

  CHECK(ctx.r3.u32 == 7);
  CHECK(g_forwarded.arguments[0] == kDeviceAddress);
  CHECK(g_forwarded.arguments[1] == 4);
  CHECK(g_forwarded.arguments[2] == 5);
  CHECK(g_forwarded.arguments[3] == 8);
  CHECK(g_forwarded.arguments[4] == kTexture);
  CHECK(g_stack_argument == kCallback);

  g_stack_argument = 0;
  ctx.r3.u64 = kDeviceAddress;
  ctx.r10.u64 = kTexture + 4;
  rexshim_D3DDevice_DrawIndexedVerticesUP(ctx, base);
  CHECK(ctx.r3.u32 == 7);
  CHECK(g_forwarded.arguments[4] == kTexture + 4);
  CHECK(g_stack_argument == kCallback);
}

REX_TEST_CASE("A Direct3D call without an original or a title thread returns zero",
              "[kernel][shim]") {
  const rex::ppc::PPCImage image = MakeImage();
  rex::test::LoadedTitle title(&image);
  Attach(title);
  xd3d::DeviceBase* device = xd3d::GetTitleDevice();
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
  xd3d::DeviceBase* device = xd3d::GetTitleDevice();
  REQUIRE(device != nullptr);
  xd3d::PresentManagerBase& present = device->GetPresentManager();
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
  xd3d::DeviceBase* device = xd3d::GetTitleDevice();
  REQUIRE(device != nullptr);
  CHECK_FALSE(device->HasOriginal("D3DDevice_Swap"));
  CHECK(device->GetLayout().ring_buffer_offset == xd3d::kNoOffset);
}

REX_TEST_CASE("The XD3D device returns its structures only for a title and a device address",
              "[kernel][shim]") {
  const rex::ppc::PPCShimConfigValue first_values[] = {
      {"xd3d.constants_offset", 0x40},
      {"xd3d.registers_offset", 0x80},
      {"xd3d.dirty_masks_offset", 0xC0},
      {nullptr, 0},
  };
  const rex::ppc::PPCShimConfigValue second_values[] = {
      {"xd3d.constants_offset", 0x100},
      {"xd3d.registers_offset", 0x140},
      {"xd3d.dirty_masks_offset", 0x180},
      {nullptr, 0},
  };
  rex::ppc::PPCImage image = MakeImage();
  rex::test::LoadedTitle title;
  auto& memory = StateOf(title.runtime).GetGuestMemory();
  const rex::kernel::MemoryView view = memory.GetView();
  xd3d::DeviceBase device;
  const auto check_null = [&device] {
    CHECK(device.GetConstants() == nullptr);
    CHECK(device.GetRegisters() == nullptr);
    CHECK(device.GetDirtyMasks() == nullptr);
  };
  const auto check_offsets = [&device, &view](u32 constants, u32 registers, u32 masks) {
    CHECK(reinterpret_cast<const u8*>(device.GetConstants()) ==
          view.TranslateVirtual<const u8*>(kDeviceAddress + constants));
    CHECK(reinterpret_cast<const u8*>(device.GetRegisters()) ==
          view.TranslateVirtual<const u8*>(kDeviceAddress + registers));
    CHECK(reinterpret_cast<const u8*>(device.GetDirtyMasks()) ==
          view.TranslateVirtual<const u8*>(kDeviceAddress + masks));
  };
  device.SetDeviceAddress(kDeviceAddress);
  check_null();

  image.shim_values = first_values;
  REQUIRE(device.AttachTitle({memory, &image, nullptr, rex::VideoMode{}}));
  check_offsets(0x40, 0x80, 0xC0);
  device.DetachTitle();
  check_null();

  image.shim_values = second_values;
  REQUIRE(device.AttachTitle({memory, &image, nullptr, rex::VideoMode{}}));
  check_null();
  device.SetDeviceAddress(kDeviceAddress);
  check_offsets(0x100, 0x140, 0x180);
  device.DetachTitle();
}

REX_TEST_CASE("An XD3D attach reports a function the runtime does not have", "[kernel][shim]") {
  rex::ppc::PPCImage image = MakeImage();
  image.shim_originals = kUnknownOriginals;
  rex::test::LoadedTitle title;
  xd3d::DeviceBase device;

  const auto attached = device.AttachTitle(
      {StateOf(title.runtime).GetGuestMemory(), &image, nullptr, rex::VideoMode{}});

  REQUIRE_FALSE(attached);
  CHECK(attached.error().message.contains("D3DDevice_Unknown"));
  device.DetachTitle();
  device.DetachTitle();
}

REX_TEST_CASE("A title does not attach when two modules provide an XD3D device", "[kernel][shim]") {
  xd3d::DeviceBase first;
  xd3d::DeviceBase second;
  rex::test::LoadedTitle title;
  const std::array<xd3d::DeviceBase*, 2> devices{&first, &second};

  const auto attached =
      StateOf(title.runtime)
          .AttachSystems(nullptr, nullptr, nullptr, nullptr, nullptr, rex::VideoMode{}, devices);

  REQUIRE_FALSE(attached);
  CHECK(attached.error().message.contains("modules provide an XD3D device"));
}

REX_TEST_CASE("An XD3D setup without a ring reports what it requires", "[kernel][shim]") {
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
