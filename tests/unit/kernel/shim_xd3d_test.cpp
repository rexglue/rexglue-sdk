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
#include <chrono>
#include <cstring>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include <rex/guest.h>
#include <rex/kernel/xd3d.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>
#include <rex/ppc/context.h>
#include <rex/ppc/image.h>
#include <rex/ppc/recompiled_code.h>

#include "kernel/title_fixture.h"
#include "kernel/test_access.h"
#include "kernel/title_image.h"
#include "kernel/title_state.h"

REX_EXTERN(rexshim_Direct3D_CreateDevice);
REX_EXTERN(rexshim_D3D__InitializeHardwareDevice);
REX_EXTERN(rexshim_D3D__UninitializeDevice);
REX_EXTERN(rexshim_D3D__XenonGpu_Initialize);
REX_EXTERN(rexshim_D3DDevice_Clear);
REX_EXTERN(rexshim_D3DDevice_SetVertexShader);
REX_EXTERN(rexshim_D3DDevice_Swap);
REX_EXTERN(rexshim_D3DDevice_AddRef);
REX_EXTERN(rexshim_D3DDevice_Release);
REX_EXTERN(rexshim_D3DDevice_SetVerticalBlankCallback);
REX_EXTERN(rexshim_D3DDevice_SetSwapMode);
REX_EXTERN(rexshim_D3DDevice_QuerySwapStatus);
REX_EXTERN(rexshim_D3DDevice_SetSwapCallback);
REX_EXTERN(rexshim_D3D__CDevice__BlockOnSecondaryPosition);
REX_EXTERN(rexshim_D3D__CDevice__BlockOnFence);
REX_EXTERN(rexshim_D3DDevice_BeginIndexedVertices);
REX_EXTERN(rexshim_D3DDevice_BeginVertices);
REX_EXTERN(rexshim_D3DXCreateCubeTextureFromFileInMemoryEx);
REX_EXTERN(rexshim_D3DXCreateTextureFromFileInMemoryEx);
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
    {"D3DDevice_SetSwapMode", OriginalRecord},
    {"D3DDevice_QuerySwapStatus", OriginalRecord},
    {"D3DDevice_SetSwapCallback", OriginalRecord},
    {"XGRegisterPixelShader", OriginalRecord},
    {"XGRegisterVertexShader", OriginalRecord},
    {"D3DDevice_Swap", OriginalSwap},
    {"D3DDevice_SetVerticalBlankCallback", OriginalReturnZero},
    {nullptr, nullptr},
};

constexpr u32 kDisplayType = 1;
constexpr u32 kRecordingType = 2;

// The addresses of the two devices, set by DeviceTitle.
u32 g_display_device = 0;
u32 g_recording_device = 0;
u32 g_gpu_setup_device = 0;

REX_FUNC(OriginalInitializeGPU) {
  g_gpu_setup_device = ctx.r3.u32;
}

REX_FUNC(OriginalReturnOne) {
  ctx.r3.u64 = 1;
}

REX_FUNC(OriginalCreateDevice) {
  const u32 result = ctx.r8.u32;
  const bool recording = ctx.r4.u32 == kRecordingType;
  const u32 address = recording ? g_recording_device : g_display_device;
  ctx.r3.u64 = address;
  ctx.r4.u64 = 0;
  if (recording) {
    rexshim_D3D__XenonGpu_Initialize(ctx, base);
  } else {
    rexshim_D3D__InitializeHardwareDevice(ctx, base);
  }
  *rex::memory::GuestToHostPointer<rex::be_u32*>(base, result) = address;
  ctx.r3.u64 = 0;
}

const rex::ppc::PPCOriginalFunction kDeviceOriginals[] = {
    {"Direct3D_CreateDevice", OriginalCreateDevice},
    {"D3D__InitializeHardwareDevice", OriginalReturnOne},
    {"D3D__InitializePresentationParameters", OriginalReturnOne},
    {"D3D__InitializeApiState", OriginalReturnOne},
    {"D3D__UninitializeDevice", OriginalRecord},
    {"D3D__XenonGpu_Initialize", OriginalInitializeGPU},
    {"D3DDevice_Clear", OriginalRecord},
    {"D3DDevice_SetVertexShader", OriginalRecord},
    {"D3DDevice_Swap", OriginalSwap},
    {"D3DXCreateCubeTextureFromFileInMemoryEx", OriginalRecord},
    {"D3DXCreateTextureFromFileInMemoryEx", OriginalRecord},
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

class QueuingPresentManager final : public xd3d::PresentManagerBase {
 public:
  using PresentManagerBase::PresentManagerBase;
  using PresentManagerBase::QueueSwap;
};

class QueuingDevice final : public xd3d::DeviceBase {
 public:
  QueuingDevice() {
    auto manager = std::make_unique<QueuingPresentManager>(*this);
    present = manager.get();
    SetPresentManager(std::move(manager));
  }

  QueuingPresentManager* present = nullptr;
};

class RinglessDevice final : public xd3d::DeviceBase {
 public:
  rex::i32 InitializeHardwareDevice(
      rex::memory::MappedPtr<const xd3d::PresentParameters> parameters) override {
    return InitializeWithoutRing(parameters) ? 1 : 0;
  }
};

// A loaded title with a thread state and the memory of a display and a recording device.
class DeviceTitle {
 public:
  explicit DeviceTitle(xd3d::DeviceBase& device) : image_(MakeDeviceImage()), title_(&image_) {
    const std::array<xd3d::DeviceBase*, 1> devices{&device};
    Attach(title_, devices);
    const auto memory = StateOf(title_.runtime)
                            .GetGuestMemory()
                            .Allocate(0x10000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
    REQUIRE(memory);
    g_display_device = *memory;
    g_recording_device = *memory + 0x1000;
    result_ = *memory + 0x2000;
    state_.emplace(0, *memory + 0xF000, 0, StateOf(title_.runtime).GetAddressSpace(),
                   &title_.runtime);
    previous_ = rex::kernel::ThreadState::Get();
    rex::kernel::ThreadState::Bind(&*state_);
  }

  ~DeviceTitle() { rex::kernel::ThreadState::Bind(previous_); }

  void Create(u32 type, u32 flags) {
    PPCContext& ctx = *rex::ppc::GetBoundContext().ctx;
    ctx.r7.u64 = 0;
    ctx.r8.u64 = result_;
    Call(rexshim_Direct3D_CreateDevice, 0, type, 0, flags);
    CHECK(ctx.r3.u32 == 0);
  }

  u32 Call(PPCFunc& shim, u32 first, u32 second = 0, u32 third = 0, u32 fourth = 0) {
    const rex::ppc::BoundContext bound = rex::ppc::GetBoundContext();
    bound.ctx->r3.u64 = first;
    bound.ctx->r4.u64 = second;
    bound.ctx->r5.u64 = third;
    bound.ctx->r6.u64 = fourth;
    shim(*bound.ctx, bound.base);
    return bound.ctx->r3.u32;
  }

 private:
  static rex::ppc::PPCImage MakeDeviceImage() {
    rex::ppc::PPCImage image = rex::test::MakeTitleImage();
    image.shim_originals = kDeviceOriginals;
    image.shim_values = kValues;
    return image;
  }

  rex::ppc::PPCImage image_;
  rex::test::LoadedTitle title_;
  std::optional<rex::kernel::ThreadState> state_;
  rex::kernel::ThreadState* previous_ = nullptr;
  u32 result_ = 0;
};

// A loaded title with a thread state, which can run a swap callback.
class SwapTitle {
 public:
  explicit SwapTitle(PPCFunc* callback) : image_(MakeImage()), title_(&image_) {
    const std::array<xd3d::DeviceBase*, 1> devices{&device_};
    Attach(title_, devices);
    const auto stack = StateOf(title_.runtime)
                           .GetGuestMemory()
                           .Allocate(0x10000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
    REQUIRE(stack);
    state_.emplace(0, *stack + 0xF000, 0, StateOf(title_.runtime).GetAddressSpace(),
                   &title_.runtime);
    previous_ = rex::kernel::ThreadState::Get();
    rex::kernel::ThreadState::Bind(&*state_);
    rex::kernel::FunctionDispatcher& dispatcher =
        rex::kernel::GetFunctionDispatcher(title_.runtime);
    const u32 address = dispatcher.AllocateThunk(callback, 0);
    REQUIRE(address != 0);
    GetPresent().SetSwapCallback(address);
  }

  ~SwapTitle() { rex::kernel::ThreadState::Bind(previous_); }

  QueuingPresentManager& GetPresent() const { return *device_.present; }

 private:
  rex::ppc::PPCImage image_;
  QueuingDevice device_;
  rex::test::LoadedTitle title_;
  std::optional<rex::kernel::ThreadState> state_;
  rex::kernel::ThreadState* previous_ = nullptr;
};

struct SeenSwap {
  u32 flags = 0;
  u32 swap = 0;
  u32 last_vblank = 0;
  u32 last_swap_vblank = 0;
  u32 percent_scanned = 0;
  u32 swap_vblank = 0;
};
SeenSwap g_seen_swap;
std::optional<u32> g_new_swap_vblank;

REX_FUNC(SeeSwap) {
  auto* data = rex::memory::GuestToHostPointer<xd3d::SwapData*>(base, ctx.r3.u32);
  g_seen_swap = {data->flags,           data->swap,       data->last_vblank, data->last_swap_vblank,
                 data->percent_scanned, data->swap_vblank};
  if (g_new_swap_vblank) {
    data->swap_vblank = *g_new_swap_vblank;
  }
}

xd3d::PresentManagerBase* g_blank_present = nullptr;
std::atomic<bool> g_blank_raised{false};
std::future<void> g_blank;

REX_FUNC(RaiseBlankOnAnotherThread) {
  g_blank = std::async(std::launch::async, [] {
    RecordingInterrupts interrupts;
    g_blank_present->RaiseVBlank(interrupts);
  });
  g_blank_raised = g_blank.wait_for(std::chrono::seconds{5}) == std::future_status::ready;
}

}  // namespace

REX_TEST_CASE("An XD3D swap is shown at its vertical blank", "[kernel][shim]") {
  QueuingDevice device;
  rex::test::LoadedTitle title;
  const std::array<xd3d::DeviceBase*, 1> devices{&device};
  Attach(title, devices);
  QueuingPresentManager& present = *device.present;
  RecordingInterrupts interrupts;

  CHECK(present.QueueSwap(2, 0) == 2);
  present.RaiseVBlank(interrupts);
  CHECK(present.GetShownSwapCount() == 0);
  present.RaiseVBlank(interrupts);
  CHECK(present.GetShownSwapCount() == 1);
  CHECK(present.GetLastSwapVBlank() == 2);
}

REX_TEST_CASE("A late XD3D swap is shown immediately", "[kernel][shim]") {
  QueuingDevice device;
  rex::test::LoadedTitle title;
  const std::array<xd3d::DeviceBase*, 1> devices{&device};
  Attach(title, devices);
  QueuingPresentManager& present = *device.present;
  RecordingInterrupts interrupts;
  for (int i = 0; i < 3; ++i) {
    present.RaiseVBlank(interrupts);
  }

  CHECK(present.QueueSwap(1, 0) == 3);
  CHECK(present.GetShownSwapCount() == 1);
}

REX_TEST_CASE("A full XD3D swap queue shows its oldest swap", "[kernel][shim]") {
  QueuingDevice device;
  rex::test::LoadedTitle title;
  const std::array<xd3d::DeviceBase*, 1> devices{&device};
  Attach(title, devices);

  for (int i = 0; i < 17; ++i) {
    device.present->QueueSwap(5, 0);
  }

  CHECK(device.present->GetShownSwapCount() == 1);
}

REX_TEST_CASE("The vertical blank counts of XD3D swaps wrap", "[kernel][shim]") {
  QueuingDevice device;
  rex::test::LoadedTitle title;
  const std::array<xd3d::DeviceBase*, 1> devices{&device};
  Attach(title, devices);

  device.present->QueueSwap(0x7FFFFFFF, 0);
  CHECK(device.present->QueueSwap(0xFFFFFFFE, 0) == 0xFFFFFFFE);
  CHECK(device.present->QueueSwap(2, 0) == 2);
}

REX_TEST_CASE("The XD3D vertical blank data gives the swap of the swap mode", "[kernel][shim]") {
  const rex::ppc::PPCImage image = MakeImage();
  QueuingDevice device;
  rex::test::LoadedTitle title(&image);
  const std::array<xd3d::DeviceBase*, 1> devices{&device};
  Attach(title, devices);
  QueuingPresentManager& present = *device.present;
  RecordingInterrupts interrupts;
  present.SetVerticalBlankCallback(kCallback);
  present.QueueSwap(3, 0);
  const auto raise = [&] {
    present.RaiseVBlank(interrupts);
    const auto data =
        StateOf(title.runtime).GetGuestMemory().Load<std::array<rex::be_u32, 3>>(interrupts.data);
    REQUIRE(data);
    return u32{(*data)[1]};
  };

  CHECK(raise() == 1);
  present.SetSwapMode(1);
  CHECK(raise() == 0);
  CHECK(raise() == 1);
}

REX_TEST_CASE("An XD3D title that attaches again has no swaps and synchronous swaps",
              "[kernel][shim]") {
  rex::test::LoadedTitle title;
  auto& memory = StateOf(title.runtime).GetGuestMemory();
  QueuingDevice device;
  const rex::ppc::PPCImage image = MakeImage();
  RecordingInterrupts interrupts;
  REQUIRE(device.AttachTitle({memory, &image, nullptr, rex::VideoMode{}}));
  device.present->QueueSwap(2, 0);
  device.present->SetSwapMode(1);
  device.DetachTitle();
  REQUIRE(device.AttachTitle({memory, &image, nullptr, rex::VideoMode{}}));

  device.present->RaiseVBlank(interrupts);
  device.present->RaiseVBlank(interrupts);

  CHECK(device.present->GetSwapCount() == 0);
  CHECK(device.present->GetShownSwapCount() == 0);
  CHECK(device.present->GetLastSwapVBlank() == 0);
  CHECK_FALSE(device.present->HasAsynchronousSwaps());
  device.DetachTitle();
}

REX_TEST_CASE("The creation flags of an XD3D device select the swap mode", "[kernel][shim]") {
  constexpr u32 kHardware = 1;
  constexpr u32 kAsynchronousSwaps = 0x4;
  rex::test::LoadedTitle title;
  Attach(title);
  xd3d::DeviceBase* device = xd3d::GetTitleDevice();
  REQUIRE(device != nullptr);

  device->CreateDevice(0, kHardware, 0, kAsynchronousSwaps, {}, {});
  CHECK(device->GetPresentManager().HasAsynchronousSwaps());
  device->CreateDevice(0, kHardware, 0, 0, {}, {});
  CHECK_FALSE(device->GetPresentManager().HasAsynchronousSwaps());
}

REX_TEST_CASE("The XD3D swap callback gets the data of its swap", "[kernel][shim]") {
  g_seen_swap = {};
  g_new_swap_vblank.reset();
  SwapTitle title(&SeeSwap);
  QueuingPresentManager& present = title.GetPresent();
  RecordingInterrupts interrupts;
  present.QueueSwap(2, 0);
  present.RaiseVBlank(interrupts);

  present.QueueSwap(4, 150);

  CHECK(g_seen_swap.flags == 0);
  CHECK(g_seen_swap.swap == 2);
  CHECK(g_seen_swap.last_vblank == 1);
  CHECK(g_seen_swap.last_swap_vblank == 2);
  CHECK(g_seen_swap.percent_scanned == 100);
  CHECK(g_seen_swap.swap_vblank == 4);
}

REX_TEST_CASE("The XD3D swap callback moves its swap within four vertical blanks",
              "[kernel][shim]") {
  SwapTitle title(&SeeSwap);
  QueuingPresentManager& present = title.GetPresent();

  g_new_swap_vblank = 2;
  CHECK(present.QueueSwap(1, 0) == 2);
  g_new_swap_vblank = 40;
  CHECK(present.QueueSwap(3, 0) == 6);
  g_new_swap_vblank = 0;
  CHECK(present.QueueSwap(7, 0) == 6);
  g_new_swap_vblank.reset();
}

REX_TEST_CASE("The XD3D swap callback runs without the lock of the swaps", "[kernel][shim]") {
  g_blank_raised = false;
  SwapTitle title(&RaiseBlankOnAnotherThread);
  g_blank_present = &title.GetPresent();

  title.GetPresent().QueueSwap(1, 0);

  CHECK(g_blank_raised);
  g_blank.get();
}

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

REX_TEST_CASE("The managers of an XD3D device get no call on a recording device",
              "[kernel][shim]") {
  CountingDevice device;
  DeviceTitle title(device);

  title.Create(kDisplayType, 0x4);
  CHECK(device.GetDeviceAddress() == g_display_device);
  title.Create(kRecordingType, 0);
  CHECK(g_gpu_setup_device == g_recording_device);
  CHECK(device.GetDeviceAddress() == g_display_device);
  CHECK(device.GetPresentManager().HasAsynchronousSwaps());

  title.Call(rexshim_D3DDevice_Swap, g_recording_device);
  CHECK(g_swap_device == g_recording_device);
  CHECK(device.present->calls == 0);
  title.Call(rexshim_D3DDevice_Swap, g_display_device);
  CHECK(g_swap_device == g_display_device);
  CHECK(device.present->calls == 1);
  g_forwarded = {};
  title.Call(rexshim_D3DDevice_Clear, g_recording_device);
  CHECK(g_forwarded.arguments[0] == g_recording_device);

  title.Call(rexshim_D3D__UninitializeDevice, g_recording_device);
  CHECK(g_forwarded.arguments[0] == g_recording_device);
  CHECK(device.GetDeviceAddress() == g_display_device);
  title.Call(rexshim_D3D__UninitializeDevice, g_display_device);
  CHECK(device.GetDeviceAddress() == 0);
}

REX_TEST_CASE("The XD3D create from file shims pass a recording device to the title",
              "[kernel][shim]") {
  CountingDevice device;
  DeviceTitle title(device);
  title.Create(kDisplayType, 0);
  title.Create(kRecordingType, 0);

  for (PPCFunc* shim : {rexshim_D3DXCreateTextureFromFileInMemoryEx,
                        rexshim_D3DXCreateCubeTextureFromFileInMemoryEx}) {
    g_forwarded = {};
    title.Call(*shim, g_recording_device, kTexture);
    CHECK(g_forwarded.arguments[0] == g_recording_device);
    CHECK(g_forwarded.arguments[1] == kTexture);
    title.Call(*shim, g_display_device);
    CHECK(g_forwarded.arguments[0] == g_display_device);
  }
}

REX_TEST_CASE("An XD3D create from file shim takes the device of the caller as the display device",
              "[kernel][shim]") {
  CountingDevice device;
  DeviceTitle title(device);
  REQUIRE(device.GetDeviceAddress() == 0);

  g_forwarded = {};
  title.Call(rexshim_D3DXCreateTextureFromFileInMemoryEx, g_display_device, kTexture);

  CHECK(device.GetDeviceAddress() == g_display_device);
  CHECK(g_forwarded.arguments[0] == g_display_device);
  CHECK(g_forwarded.arguments[1] == kTexture);
}

REX_TEST_CASE("A released XD3D display device is not replaced by a recording device",
              "[kernel][shim]") {
  CountingDevice device;
  DeviceTitle title(device);
  title.Create(kDisplayType, 0);
  title.Create(kRecordingType, 0);
  title.Call(rexshim_D3D__UninitializeDevice, g_display_device);
  REQUIRE(device.GetDeviceAddress() == 0);

  title.Call(rexshim_D3DDevice_Swap, g_recording_device);
  CHECK(g_swap_device == g_recording_device);
  CHECK(device.present->calls == 0);
  CHECK(device.GetDeviceAddress() == 0);

  title.Call(rexshim_D3DDevice_Swap, g_display_device);
  CHECK(device.present->calls == 1);
  CHECK(device.GetDeviceAddress() == g_display_device);
}

REX_TEST_CASE("An XD3D device without a ring runs no draw of a recording device",
              "[kernel][shim]") {
  constexpr u32 kShader = 0x1234;
  RinglessDevice device;
  DeviceTitle title(device);
  title.Create(kDisplayType, 0);
  REQUIRE(device.GetDeviceAddress() == g_display_device);
  title.Create(kRecordingType, 0);

  g_forwarded = {};
  CHECK(title.Call(rexshim_D3DDevice_Clear, g_recording_device) == 0);
  title.Call(rexshim_D3DDevice_SetVertexShader, g_recording_device, kShader);
  CHECK(g_forwarded.arguments[0] == 0);

  title.Call(rexshim_D3DDevice_SetVertexShader, g_recording_device, 0);
  CHECK(g_forwarded.arguments[0] == g_recording_device);
  title.Call(rexshim_D3DDevice_Clear, g_display_device);
  CHECK(g_forwarded.arguments[0] == g_display_device);

  // The title writes the vertices and indices of a skipped draw to the memory it gets.
  const rex::ppc::BoundContext bound = rex::ppc::GetBoundContext();
  const auto word = [&bound](u32 address) {
    return rex::memory::GuestToHostPointer<rex::be_u32*>(bound.base, address);
  };
  const auto write = [&bound](u32 address, u32 size) {
    std::memset(rex::memory::GuestToHostPointer<u8*>(bound.base, address), 0xAB, size);
  };
  constexpr u32 kStride = 16;
  const u32 vertices =
      title.Call(rexshim_D3DDevice_BeginVertices, g_recording_device, 4, 0x1000, kStride);
  REQUIRE(vertices != 0);
  write(vertices, 0x1000 * kStride);
  CHECK(title.Call(rexshim_D3DDevice_BeginVertices, g_recording_device, 4, 0, kStride) == 0);

  const u32 index_pointer = g_display_device + 0x3000;
  const u32 vertex_pointer = index_pointer + 4;
  *word(bound.ctx->r1.u32 + 0x54) = vertex_pointer;
  const auto begin_indexed = [&](u32 index_count) {
    *word(index_pointer) = 0xFFFFFFFF;
    *word(vertex_pointer) = 0xFFFFFFFF;
    bound.ctx->r7.u64 = index_count;
    bound.ctx->r8.u64 = 1;
    bound.ctx->r9.u64 = kStride;
    bound.ctx->r10.u64 = index_pointer;
    return title.Call(rexshim_D3DDevice_BeginIndexedVertices, g_recording_device, 4, 0, 4);
  };
  CHECK(begin_indexed(6) == 0);
  const u32 index_data = *word(index_pointer);
  const u32 vertex_data = *word(vertex_pointer);
  REQUIRE(vertex_data != 0);
  CHECK(index_data >= vertex_data + 4 * kStride);
  write(vertex_data, 4 * kStride);
  write(index_data, 6 * sizeof(u16));

  CHECK(begin_indexed(0) == 0x8007000E);
  CHECK(*word(index_pointer) == 0);
  CHECK(*word(vertex_pointer) == 0);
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

  for (PPCFunc* shim : {rexshim_D3DDevice_SetSwapMode, rexshim_D3DDevice_QuerySwapStatus,
                        rexshim_D3DDevice_SetSwapCallback}) {
    call(shim);
    CHECK(g_forwarded.arguments[0] == kDeviceAddress);
    CHECK(g_forwarded.arguments[1] == 4);
  }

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
