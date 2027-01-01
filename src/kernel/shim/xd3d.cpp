/**
 * @file        kernel/shim/xd3d.cpp
 * @brief       The XD3D device, the bodies of its managers that run the title's functions, and
 *              the shims of the group xd3d
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <string_view>

#include <rex/gpu/graphics_system_impl.h>
#include <rex/kernel/xd3d.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/module.h>
#include <rex/kernel/object/kernel_thread.h>
#include <rex/kernel/object/module_object.h>
#include <rex/kernel/object/object_table.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>
#include <rex/ppc/image.h>
#include <rex/xenos/shader_cache.h>

#include "kernel/shim/function.h"
#include "kernel/title_state.h"

namespace rex::kernel::xd3d {

struct ShimFrame {
  FunctionID function;
  ppc::detail::DetourFrame* frame;
  ShimFrame* previous;
};

namespace {

constexpr u32 kRingSize = 0x10000;
constexpr u32 kRingMargin = 0x1000;
constexpr u32 kRecordingDeviceType = 2;
constexpr u32 kAsynchronousSwapsFlag = 0x4;
// The data of the swap callback follows that of the vertical blank callback.
constexpr u32 kSwapDataOffset = 0x10;
constexpr i32 kOutOfMemoryResult = static_cast<i32>(0x8007000E);
constexpr u32 kIndexFormat32 = 6;
constexpr u32 kRecordingDrawAlignment = 0x100;

// The counts of vertical blanks wrap.
constexpr u32 LaterVBlank(u32 first, u32 second) {
  return static_cast<i32>(first - second) >= 0 ? first : second;
}

thread_local constinit ShimFrame* t_shim_frame = nullptr;
constinit std::atomic<DeviceBase*> g_title_device{nullptr};

class ShimScope : public NonCopyable {
 public:
  ShimScope(FunctionID function, ppc::detail::DetourFrame* frame)
      : link_{function, frame, t_shim_frame} {
    t_shim_frame = &link_;
  }

  // A fiber switch inside the shim can move it to another thread.
  __attribute__((noinline)) ~ShimScope() { t_shim_frame = link_.previous; }

 private:
  ShimFrame link_;
};

bool IsShimRunning(FunctionID function) {
  return t_shim_frame != nullptr && t_shim_frame->function == function;
}

DeviceBase& RequireTitleDevice() {
  DeviceBase* device = g_title_device.load(std::memory_order_acquire);
  REX_ASSERT(device != nullptr,
             "A Direct3D function of the title was called while no title is loaded");
  return *device;
}

enum class DeviceCreation : u8 {
  kNone,
  kDisplay,
  kRecording,
};

thread_local constinit DeviceCreation t_device_creation = DeviceCreation::kNone;

class DeviceCreationScope : public NonCopyable {
 public:
  explicit DeviceCreationScope(DeviceCreation creation)
      : previous_(std::exchange(t_device_creation, creation)) {}

  ~DeviceCreationScope() { t_device_creation = previous_; }

 private:
  DeviceCreation previous_;
};

constexpr std::array kDrawFunctions = {
    FunctionID("D3DDevice_Clear"),
    FunctionID("D3DDevice_ClearF"),
    FunctionID("D3DDevice_DrawVertices"),
    FunctionID("D3DDevice_DrawIndexedVertices"),
    FunctionID("D3DDevice_DrawVerticesUP"),
    FunctionID("D3DDevice_DrawIndexedVerticesUP"),
    FunctionID("D3DDevice_BeginVertices"),
    FunctionID("D3DDevice_EndVertices"),
    FunctionID("D3DDevice_BeginIndexedVertices"),
    FunctionID("D3DDevice_EndIndexedVertices"),
    FunctionID("D3DDevice_BeginTiling"),
    FunctionID("D3DDevice_EndTiling"),
    FunctionID("D3DDevice_BeginZPass"),
    FunctionID("D3DDevice_EndZPass"),
    FunctionID("D3DDevice_Resolve"),
};

constexpr std::array kShaderFunctions = {
    FunctionID("D3DDevice_SetVertexShader"),
    FunctionID("D3DDevice_SetPixelShader"),
    FunctionID("D3DDevice_SetVertexDeclaration"),
};

}  // namespace

struct ShimAccess {
  static bool AcceptDisplayDevice(DeviceBase& device, u32 address) {
    if (address == device.GetDeviceAddress() || address == 0) [[likely]] {
      return true;
    }
    if (t_device_creation == DeviceCreation::kDisplay) {
      device.SetDeviceAddress(address);
      return true;
    }
    if (t_device_creation == DeviceCreation::kRecording) {
      return false;
    }
    // A released display device comes back with its address or from Direct3D_CreateDevice. Any
    // other device then records command buffers.
    u64 addresses = device.device_addresses_.load(std::memory_order_relaxed);
    if (static_cast<u32>(addresses) != 0) {
      return false;
    }
    const u32 released = static_cast<u32>(addresses >> 32);
    if (released != 0 && released != address && device.HasOriginal("Direct3D_CreateDevice")) {
      return false;
    }
    return device.device_addresses_.compare_exchange_strong(addresses, address,
                                                            std::memory_order_relaxed);
  }

  template <typename R, typename... Args>
  static R CallOnRecordingDevice(DeviceBase& device, FunctionID function, u32 address,
                                 Args... arguments) {
    if (device.unread_ring_.load(std::memory_order_relaxed) != 0 &&
        RequiresLibraryShaders(function, arguments...)) {
      REXSYS_WARN_FIRST(1,
                        "{} was called on a recording device. The XD3D renderer does not draw "
                        "command buffers",
                        shim::kRegistry[function.index].name);
      if constexpr (std::is_void_v<R>) {
        return;
      } else {
        return R{};
      }
    }
    return device.CallOriginal<R>(function, address, arguments...);
  }

  static bool SkipsRecordedDraws(const DeviceBase& device) {
    return device.unread_ring_.load(std::memory_order_relaxed) != 0;
  }

  // Memory that nothing reads, for a skipped draw of a recording device. 0 on failure.
  static u32 GetRecordingDrawMemory(DeviceBase& device, u32 recording_device, u64 size) {
    if (size == 0 || size > UINT32_MAX) {
      return 0;
    }
    std::lock_guard lock(device.recording_draw_mutex_);
    std::vector<DeviceBase::RecordingDrawMemory>& blocks = device.recording_draw_memory_;
    const auto found =
        std::ranges::find(blocks, recording_device, &DeviceBase::RecordingDrawMemory::device);
    if (found != blocks.end() && found->size >= size) {
      return found->address;
    }
    GuestMemory& memory = device.GetMemory();
    const Result<u32> address = memory.Allocate(static_cast<u32>(size), kRecordingDrawAlignment,
                                                GuestProtect::kReadWrite, GuestHeap::kSystem);
    if (!address) {
      return 0;
    }
    const DeviceBase::RecordingDrawMemory block{
        .device = recording_device, .address = *address, .size = static_cast<u32>(size)};
    if (found == blocks.end()) {
      blocks.push_back(block);
    } else {
      // A device ends its draw before it begins the next one.
      FreeRecordingDrawMemory(memory, *found);
      *found = block;
    }
    return *address;
  }

  static i32 BeginRecordingIndexedVertices(DeviceBase& device, u32 recording_device,
                                           u32 vertex_count, u32 index_count, u32 index_format,
                                           u32 stride, MappedPtr<be_u32> index_data,
                                           MappedPtr<be_u32> vertex_data) {
    if (index_data) {
      *index_data = 0;
    }
    if (vertex_data) {
      *vertex_data = 0;
    }
    const u64 vertex_size = u64{vertex_count} * stride;
    const u64 index_size =
        u64{index_count} * (index_format == kIndexFormat32 ? sizeof(u32) : sizeof(u16));
    if (!index_data || !vertex_data || vertex_size == 0 || index_size == 0 ||
        vertex_size > UINT32_MAX) {
      return kOutOfMemoryResult;
    }
    const u64 index_offset = rex::AlignUp(vertex_size, u64{kRecordingDrawAlignment});
    const u32 address = GetRecordingDrawMemory(device, recording_device, index_offset + index_size);
    if (address == 0) {
      return kOutOfMemoryResult;
    }
    *vertex_data = address;
    *index_data = address + static_cast<u32>(index_offset);
    return 0;
  }

  static void FreeRecordingDrawMemory(GuestMemory& memory,
                                      const DeviceBase::RecordingDrawMemory& block) {
    if (auto freed = memory.Free(block.address); !freed) {
      REXSYS_ERROR("the memory of a recorded draw was not freed, {}", freed.error().message);
    }
  }

  template <typename Class>
  static Class& GetInstance(DeviceBase& device) {
    if constexpr (std::is_same_v<Class, StateManagerBase>) {
      return Resolve(device, device.attached_state_, &DeviceBase::GetStateManager);
    } else if constexpr (std::is_same_v<Class, DrawManagerBase>) {
      return Resolve(device, device.attached_draw_, &DeviceBase::GetDrawManager);
    } else if constexpr (std::is_same_v<Class, TextureManagerBase>) {
      return Resolve(device, device.attached_texture_, &DeviceBase::GetTextureManager);
    } else if constexpr (std::is_same_v<Class, BufferManagerBase>) {
      return Resolve(device, device.attached_buffer_, &DeviceBase::GetBufferManager);
    } else if constexpr (std::is_same_v<Class, ShaderManagerBase>) {
      return Resolve(device, device.attached_shader_, &DeviceBase::GetShaderManager);
    } else if constexpr (std::is_same_v<Class, QueryManagerBase>) {
      return Resolve(device, device.attached_query_, &DeviceBase::GetQueryManager);
    } else if constexpr (std::is_same_v<Class, PresentManagerBase>) {
      return Resolve(device, device.attached_present_, &DeviceBase::GetPresentManager);
    } else {
      static_assert(std::is_same_v<Class, DeviceBase>);
      return device;
    }
  }

 private:
  static bool RequiresLibraryShaders(FunctionID function) {
    return std::ranges::contains(kDrawFunctions, function);
  }
  template <typename First, typename... Args>
  static bool RequiresLibraryShaders(FunctionID function, First first, Args...) {
    if constexpr (std::is_same_v<First, u32>) {
      if (first != 0 && std::ranges::contains(kShaderFunctions, function)) {
        return true;
      }
    }
    return RequiresLibraryShaders(function);
  }

  // A thread that is in a shim while the title detaches calls the getter.
  template <typename Class>
  static Class& Resolve(DeviceBase& device, const std::atomic<Class*>& attached,
                        Class& (DeviceBase::*get)() const) {
    Class* const manager = attached.load(std::memory_order_relaxed);
    return manager != nullptr ? *manager : (device.*get)();
  }
};

}  // namespace rex::kernel::xd3d

namespace rex::kernel {

void SetRunningDevice(xd3d::DeviceBase* device) {
  xd3d::g_title_device.store(device, std::memory_order_release);
}

}  // namespace rex::kernel

#define REX_XD3D_LEADING_COMMA(...) __VA_OPT__(, ) __VA_ARGS__

#define REX_XD3D_SHIM(NAME)                                                                 \
  static_assert(::rex::kernel::shim::IsRegistered(#NAME), #NAME " is not in the registry"); \
  REX_HOOK_RAW(rexshim_##NAME) {                                                            \
    ::rex::ppc::detail::DetourScope scope(ctx, base, false);                                \
    ShimScope shim_scope(#NAME, ctx.detour_frame);                                          \
    ::rex::ppc::GuestToHostThunk<&NAME##_shim>(ctx, base);                                  \
  }

#define REX_XD3D_DEVICE_CALL(NAME, CLASS, RET, CALL, ARGS)                             \
  DeviceBase& title_device = RequireTitleDevice();                                     \
  if (!ShimAccess::AcceptDisplayDevice(title_device, device)) [[unlikely]] {           \
    return ShimAccess::CallOnRecordingDevice<RET>(title_device, #NAME,                 \
                                                  device REX_XD3D_LEADING_COMMA ARGS); \
  }                                                                                    \
  return ShimAccess::GetInstance<CLASS>(title_device).CALL

#define REX_XD3D_SHIM_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)     \
  static RET NAME##_shim(u32 device REX_XD3D_LEADING_COMMA PARAMS) { \
    REX_XD3D_DEVICE_CALL(NAME, CLASS, RET, METHOD ARGS, ARGS);       \
  }                                                                  \
  REX_XD3D_SHIM(NAME)

#define REX_XD3D_ORIGINAL_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)        \
  RET CLASS::METHOD PARAMS {                                                \
    return GetDevice().CallOriginal<RET>(                                   \
        #NAME, GetDevice().GetDeviceAddress() REX_XD3D_LEADING_COMMA ARGS); \
  }

#define REX_XD3D_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)    \
  REX_XD3D_ORIGINAL_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS) \
  REX_XD3D_SHIM_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)

#define REX_XD3D_ANY_DEVICE_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)                  \
  REX_XD3D_ORIGINAL_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)                          \
  static RET NAME##_shim(u32 device REX_XD3D_LEADING_COMMA PARAMS) {                    \
    DeviceBase& title_device = RequireTitleDevice();                                    \
    if (!ShimAccess::AcceptDisplayDevice(title_device, device) &&                       \
        !ShimAccess::SkipsRecordedDraws(title_device)) [[unlikely]] {                   \
      return title_device.CallOriginal<RET>(#NAME, device REX_XD3D_LEADING_COMMA ARGS); \
    }                                                                                   \
    return ShimAccess::GetInstance<CLASS>(title_device).METHOD ARGS;                    \
  }                                                                                     \
  REX_XD3D_SHIM(NAME)

#define REX_XD3D_NO_DEVICE_SHIM_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)   \
  static RET NAME##_shim PARAMS {                                            \
    return ShimAccess::GetInstance<CLASS>(RequireTitleDevice()).METHOD ARGS; \
  }                                                                          \
  REX_XD3D_SHIM(NAME)

#define REX_XD3D_NO_DEVICE_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)        \
  RET CLASS::METHOD PARAMS {                                                 \
    return GetDevice().CallOriginal<RET>(#NAME REX_XD3D_LEADING_COMMA ARGS); \
  }                                                                          \
  REX_XD3D_NO_DEVICE_SHIM_FN(NAME, CLASS, METHOD, RET, PARAMS, ARGS)

#define REX_XD3D_ORIGINAL_SHIM(NAME, PARAMS, ARGS)                                    \
  static u32 NAME##_shim(u32 device REX_XD3D_LEADING_COMMA PARAMS) {                  \
    DeviceBase& title_device = RequireTitleDevice();                                  \
    ShimAccess::AcceptDisplayDevice(title_device, device);                            \
    return title_device.CallOriginal<u32>(#NAME, device REX_XD3D_LEADING_COMMA ARGS); \
  }                                                                                   \
  REX_XD3D_SHIM(NAME)

namespace rex::kernel::xd3d {

ManagerBase::~ManagerBase() = default;

Result<void> ManagerBase::OnAttachTitle() {
  return Ok();
}

void ManagerBase::OnDetachTitle() {}

DeviceBase::DeviceBase()
    : state_(std::make_unique<StateManagerBase>(*this)),
      draw_(std::make_unique<DrawManagerBase>(*this)),
      texture_(std::make_unique<TextureManagerBase>(*this)),
      buffer_(std::make_unique<BufferManagerBase>(*this)),
      shader_(std::make_unique<ShaderManagerBase>(*this)),
      query_(std::make_unique<QueryManagerBase>(*this)),
      present_(std::make_unique<PresentManagerBase>(*this)) {}

DeviceBase::~DeviceBase() = default;

void DeviceBase::SetStateManager(std::unique_ptr<StateManagerBase> manager) {
  REX_ASSERT(memory_ == nullptr,
             "SetStateManager was called while a title is loaded. Call it in the constructor of "
             "the device");
  state_ = std::move(manager);
}

void DeviceBase::SetDrawManager(std::unique_ptr<DrawManagerBase> manager) {
  REX_ASSERT(memory_ == nullptr,
             "SetDrawManager was called while a title is loaded. Call it in the constructor of the "
             "device");
  draw_ = std::move(manager);
}

void DeviceBase::SetTextureManager(std::unique_ptr<TextureManagerBase> manager) {
  REX_ASSERT(memory_ == nullptr,
             "SetTextureManager was called while a title is loaded. Call it in the constructor of "
             "the device");
  texture_ = std::move(manager);
}

void DeviceBase::SetBufferManager(std::unique_ptr<BufferManagerBase> manager) {
  REX_ASSERT(memory_ == nullptr,
             "SetBufferManager was called while a title is loaded. Call it in the constructor of "
             "the device");
  buffer_ = std::move(manager);
}

void DeviceBase::SetShaderManager(std::unique_ptr<ShaderManagerBase> manager) {
  REX_ASSERT(memory_ == nullptr,
             "SetShaderManager was called while a title is loaded. Call it in the constructor of "
             "the device");
  shader_ = std::move(manager);
}

void DeviceBase::SetQueryManager(std::unique_ptr<QueryManagerBase> manager) {
  REX_ASSERT(memory_ == nullptr,
             "SetQueryManager was called while a title is loaded. Call it in the constructor of "
             "the device");
  query_ = std::move(manager);
}

void DeviceBase::SetPresentManager(std::unique_ptr<PresentManagerBase> manager) {
  REX_ASSERT(memory_ == nullptr,
             "SetPresentManager was called while a title is loaded. Call it in the constructor of "
             "the device");
  present_ = std::move(manager);
}

std::array<ManagerBase*, 7> DeviceBase::GetAttachOrder() const {
  return {texture_.get(), buffer_.get(), shader_.get(), state_.get(),
          query_.get(),   draw_.get(),   present_.get()};
}

Result<void> DeviceBase::ReadTitleImage(const ppc::PPCImage& image) {
  for (const ppc::PPCOriginalFunction* row = image.shim_originals;
       row != nullptr && row->name != nullptr; ++row) {
    const shim::Entry* entry = shim::Find(row->name);
    if (entry == nullptr) {
      return Err(ErrorCategory::kRuntime,
                 std::format("the image has the shim function '{}', which this runtime does not "
                             "have. Run rexglue codegen again",
                             row->name));
    }
    originals_[static_cast<size_t>(entry - shim::kRegistry.data())] = row->function;
  }
  constexpr std::string_view kAbsent = "xd3d.absent.";
  for (const ppc::PPCShimConfigValue* row = image.shim_values;
       row != nullptr && row->name != nullptr; ++row) {
    const std::string_view name = row->name;
    if (name == "xd3d.constants_offset") {
      layout_.constants_offset = row->value;
    } else if (name == "xd3d.registers_offset") {
      layout_.registers_offset = row->value;
    } else if (name == "xd3d.dirty_masks_offset") {
      layout_.dirty_masks_offset = row->value;
    } else if (name == "xd3d.ring_buffer_offset") {
      layout_.ring_buffer_offset = row->value;
    } else if (name.starts_with(kAbsent)) {
      if (const shim::Entry* entry = shim::Find(name.substr(kAbsent.size()))) {
        missing_from_title_[static_cast<size_t>(entry - shim::kRegistry.data())] = true;
      }
    }
  }
  if (image.shader_cache != nullptr) {
    shader_cache_ = &image.shader_cache();
  }
  return Ok();
}

Result<void> DeviceBase::AttachTitle(const TitleLaunchInfo& title) {
  memory_ = &title.memory;
  membase_ = rex::memory::GuestMembase(title.memory.GetView().GetVirtualMembase());
  graphics_ = title.graphics;
  video_mode_ = title.video_mode;
  for (std::atomic<bool>& reported : reported_) {
    reported.store(false, std::memory_order_relaxed);
  }
  Result<void> attached = title.image != nullptr ? ReadTitleImage(*title.image) : Ok();
  if (attached) {
    attached = OnAttachTitle();
  }
  for (ManagerBase* manager : GetAttachOrder()) {
    if (!attached) {
      break;
    }
    attached = manager->OnAttachTitle();
  }
  if (!attached) {
    DetachTitle();
    return attached;
  }
  attached_state_.store(&GetStateManager(), std::memory_order_relaxed);
  attached_draw_.store(&GetDrawManager(), std::memory_order_relaxed);
  attached_texture_.store(&GetTextureManager(), std::memory_order_relaxed);
  attached_buffer_.store(&GetBufferManager(), std::memory_order_relaxed);
  attached_shader_.store(&GetShaderManager(), std::memory_order_relaxed);
  attached_query_.store(&GetQueryManager(), std::memory_order_relaxed);
  attached_present_.store(&GetPresentManager(), std::memory_order_relaxed);
  return attached;
}

void DeviceBase::DetachTitle() {
  attached_state_.store(nullptr, std::memory_order_relaxed);
  attached_draw_.store(nullptr, std::memory_order_relaxed);
  attached_texture_.store(nullptr, std::memory_order_relaxed);
  attached_buffer_.store(nullptr, std::memory_order_relaxed);
  attached_shader_.store(nullptr, std::memory_order_relaxed);
  attached_query_.store(nullptr, std::memory_order_relaxed);
  attached_present_.store(nullptr, std::memory_order_relaxed);
  std::array<ManagerBase*, 7> managers = GetAttachOrder();
  std::ranges::reverse(managers);
  for (ManagerBase* manager : managers) {
    manager->OnDetachTitle();
  }
  OnDetachTitle();
  originals_.fill(nullptr);
  missing_from_title_.fill(false);
  layout_ = {};
  if (const u32 ring = unread_ring_.exchange(0, std::memory_order_relaxed);
      ring != 0 && memory_ != nullptr) {
    if (auto freed = memory_->Free(ring); !freed) {
      REXSYS_ERROR("the XD3D command ring was not freed, {}", freed.error().message);
    }
  }
  for (const RecordingDrawMemory& block : recording_draw_memory_) {
    ShimAccess::FreeRecordingDrawMemory(*memory_, block);
  }
  recording_draw_memory_.clear();
  shader_cache_ = nullptr;
  device_addresses_.store(0, std::memory_order_relaxed);
  graphics_ = nullptr;
  memory_ = nullptr;
  membase_ = {};
}

Result<void> DeviceBase::OnAttachTitle() {
  return Ok();
}

void DeviceBase::OnDetachTitle() {}

ShimFrame* GetShimFrame() noexcept {
  return t_shim_frame;
}

void SetShimFrame(ShimFrame* frame) noexcept {
  t_shim_frame = frame;
}

ppc::detail::DetourFrame* DeviceBase::FindShimFrame(FunctionID function) {
  const ShimFrame* innermost = t_shim_frame;
  return innermost != nullptr && innermost->function == function ? innermost->frame : nullptr;
}

void DeviceBase::ReportMissingOriginal(FunctionID function) {
  if (!reported_[function.index].exchange(true, std::memory_order_relaxed)) {
    REXSYS_ERROR(
        "Direct3D function {} was called and the project lists no address for it in [shim]",
        shim::kRegistry[function.index].name);
  }
}

void DeviceBase::ReportNoTitleThread(FunctionID function) {
  if (!reported_[function.index].exchange(true, std::memory_order_relaxed)) {
    REXSYS_ERROR("Direct3D function {} was called on a thread that does not belong to the title",
                 shim::kRegistry[function.index].name);
  }
}

Result<void> DeviceBase::InitializeWithoutRing(MappedPtr<const PresentParameters> parameters) {
  if (layout_.ring_buffer_offset == kNoOffset) {
    return Err(ErrorCategory::kRuntime,
               "the offset of the ring buffer in the device of the title is unknown. Set "
               "ring_buffer_offset in [xd3d]");
  }
  for (const FunctionID function :
       {FunctionID("D3D__XenonGpu_Initialize"), FunctionID("D3D__InitializePresentationParameters"),
        FunctionID("D3D__InitializeApiState")}) {
    if (!HasOriginal(function)) {
      return Err(ErrorCategory::kRuntime,
                 std::format("the XD3D device requires the address of {} in [shim]",
                             shim::kRegistry[function.index].name));
    }
  }
  if (ppc::GetBoundContext().ctx == nullptr) {
    return Err(ErrorCategory::kRuntime, "only a thread of the title can set up the XD3D device");
  }

  GuestMemory& memory = GetMemory();
  const u32 address = GetDeviceAddress();
  REX_TRY_VOID(SetGlobalDevice(address));

  if (unread_ring_.load(std::memory_order_relaxed) == 0) {
    REX_TRY(const u32 ring,
            memory.Allocate(kRingSize, 0x100, GuestProtect::kReadWrite, GuestHeap::kSystem));
    unread_ring_.store(ring, std::memory_order_relaxed);
  }
  if (RewindRing() == 0) {
    return Err(ErrorCategory::kRuntime, "the command ring of the title cannot be set");
  }
  CallOriginal<u32>("D3D__XenonGpu_Initialize", address);
  if (CallOriginal<u32>("D3D__InitializePresentationParameters", address, parameters) == 0) {
    return Err(ErrorCategory::kRuntime,
               "D3D__InitializePresentationParameters of the title failed");
  }
  CallOriginal<u32>("D3D__InitializeApiState", address);
  RewindRing();
  return Ok();
}

u32 DeviceBase::RewindRing() {
  const u32 ring = unread_ring_.load(std::memory_order_relaxed);
  const u32 address = GetDeviceAddress();
  if (ring == 0 || address == 0 || layout_.ring_buffer_offset == kNoOffset) {
    return 0;
  }
  const Result<void> stored =
      GetMemory().Store(address + layout_.ring_buffer_offset,
                        std::array<be_u32, 3>{be_u32(ring), be_u32(ring + kRingSize),
                                              be_u32(ring + kRingSize - kRingMargin)});
  return stored ? ring : 0;
}

Result<void> DeviceBase::SetGlobalDevice(u32 address) const {
  constexpr u16 kGlobalDeviceOrdinal = 0x01BE;
  if (ppc::GetBoundContext().ctx == nullptr) {
    return Err(ErrorCategory::kRuntime, "only a thread of the title can set up the XD3D device");
  }
  TitleRuntime& runtime = kernel::GetCurrentRuntime();
  if (const auto handle = runtime.GetModuleRegistry().FindKernelModule("xboxkrnl.exe")) {
    if (auto module = runtime.GetObjectTable().Get<ModuleObject>(*handle)) {
      if (const u32 variable = module->GetVariable(kGlobalDeviceOrdinal)) {
        return GetMemory().Store(variable, be_u32(address));
      }
    }
  }
  return Ok();
}

i32 DeviceBase::CreateDevice(u32 adapter, u32 type, u32 window, u32 flags,
                             MappedPtr<const PresentParameters> parameters,
                             MappedPtr<be_u32> device) {
  const bool recording = type == kRecordingDeviceType;
  if (!recording) {
    if (parameters) {
      present_->SetPresentParameters(*parameters);
    }
    present_->SetAsynchronousSwaps((flags & kAsynchronousSwapsFlag) != 0);
  }
  const DeviceCreationScope creation(recording ? DeviceCreation::kRecording
                                               : DeviceCreation::kDisplay);
  const i32 result =
      CallOriginal<i32>("Direct3D_CreateDevice", adapter, type, window, flags, parameters, device);
  REXSYS_DEBUG("Direct3D_CreateDevice: type={} flags={:#x} result={:#x}", type, flags,
               static_cast<u32>(result));
  if (!recording && result >= 0 && device && *device != 0) {
    SetDeviceAddress(*device);
  }
  return result;
}

static i32 Direct3D_CreateDevice_shim(u32 adapter, u32 type, u32 window, u32 flags,
                                      MappedPtr<const PresentParameters> parameters,
                                      MappedPtr<be_u32> device) {
  return RequireTitleDevice().CreateDevice(adapter, type, window, flags, parameters, device);
}
REX_XD3D_SHIM(Direct3D_CreateDevice)

i32 DeviceBase::InitializeHardwareDevice(MappedPtr<const PresentParameters> parameters) {
  if (parameters) {
    present_->SetPresentParameters(*parameters);
  }
  return CallOriginal<i32>("D3D__InitializeHardwareDevice", GetDeviceAddress(), parameters);
}
REX_XD3D_SHIM_FN(D3D__InitializeHardwareDevice, DeviceBase, InitializeHardwareDevice, i32,
                 (MappedPtr<const PresentParameters> parameters), (parameters))

void DeviceBase::UninitializeDevice() {
  CallOriginal<void>("D3D__UninitializeDevice", GetDeviceAddress());
  SetDeviceAddress(0);
}
REX_XD3D_SHIM_FN(D3D__UninitializeDevice, DeviceBase, UninitializeDevice, void, (), ())

REX_XD3D_ORIGINAL_SHIM(D3D__XenonGpu_Initialize, (), ())
REX_XD3D_ORIGINAL_SHIM(D3D__InitializePresentationParameters,
                       (MappedPtr<const PresentParameters> parameters), (parameters))
REX_XD3D_ORIGINAL_SHIM(D3D__InitializeApiState, (), ())

i32 DeviceBase::Reset(MappedPtr<const PresentParameters> parameters) {
  if (parameters) {
    present_->SetPresentParameters(*parameters);
  }
  return CallOriginal<i32>("D3DDevice_Reset", GetDeviceAddress(), parameters);
}
REX_XD3D_SHIM_FN(D3DDevice_Reset, DeviceBase, Reset, i32,
                 (MappedPtr<const PresentParameters> parameters), (parameters))

REX_XD3D_FN(D3DDevice_AcquireThreadOwnership, DeviceBase, AcquireThreadOwnership, void, (), ())
REX_XD3D_FN(D3DDevice_ReleaseThreadOwnership, DeviceBase, ReleaseThreadOwnership, void, (), ())
REX_XD3D_FN(D3DDevice_AddRef, DeviceBase, AddReference, u32, (), ())
REX_XD3D_FN(D3DDevice_Release, DeviceBase, ReleaseReference, u32, (), ())
REX_XD3D_FN(D3DDevice_BlockUntilIdle, DeviceBase, BlockUntilIdle, void, (), ())
REX_XD3D_FN(D3DDevice_InsertFence, DeviceBase, InsertFence, u32, (), ())
REX_XD3D_NO_DEVICE_FN(D3DDevice_BlockOnFence, DeviceBase, WaitForFence, void, (u32 fence), (fence))
REX_XD3D_NO_DEVICE_FN(D3DDevice_IsFencePending, DeviceBase, IsFencePending, u32, (u32 fence),
                      (fence))
REX_XD3D_FN(D3DDevice_SetRingBufferParameters, DeviceBase, SetRingBufferParameters, i32,
            (u32 parameters), (parameters))
REX_XD3D_FN(D3D__RingBufferDeviceAllocate, DeviceBase, AllocateRingBuffer, u32,
            (u32 argument1, u32 argument2, u32 argument3), (argument1, argument2, argument3))
REX_XD3D_FN(D3D__CDevice__KickOff, DeviceBase, KickOff, u32, (), ())
REX_XD3D_FN(D3D__CDevice__AddCallsToPrimaryBuffer, DeviceBase, AddCallsToPrimaryBuffer, u32,
            (u32 argument1, u32 argument2), (argument1, argument2))
REX_XD3D_FN(D3D__CDevice__BlockOnFence, DeviceBase, BlockOnFence, u32,
            (u32 fence, u32 argument2, u32 argument3, u32 argument4),
            (fence, argument2, argument3, argument4))
REX_XD3D_FN(D3D__CDevice__BlockOnSecondaryPosition, DeviceBase, BlockOnSecondaryPosition, void,
            (u32 argument1, u32 argument2), (argument1, argument2))
REX_XD3D_NO_DEVICE_FN(D3D__CBlocker__Check, DeviceBase, CheckBlocker, u32, (u32 blocker), (blocker))

REX_XD3D_NO_DEVICE_FN(D3DResource_AddRef, DeviceBase, AddResourceReference, u32, (u32 resource),
                      (resource))
REX_XD3D_NO_DEVICE_FN(D3DResource_Release, DeviceBase, ReleaseResource, u32, (u32 resource),
                      (resource))

void DeviceBase::DestroyResource(u32 resource) {
  const FunctionID function =
      IsShimRunning("D3D__DestroyResource") || !HasOriginal("D3DResource_Destroy")
          ? FunctionID("D3D__DestroyResource")
          : FunctionID("D3DResource_Destroy");
  CallOriginal<void>(function, resource);
}
REX_XD3D_NO_DEVICE_SHIM_FN(D3DResource_Destroy, DeviceBase, DestroyResource, void, (u32 resource),
                           (resource))
REX_XD3D_NO_DEVICE_SHIM_FN(D3D__DestroyResource, DeviceBase, DestroyResource, void, (u32 resource),
                           (resource))

REX_XD3D_NO_DEVICE_FN(D3DResource_Unlock, DeviceBase, UnlockDeviceResource, void,
                      (u32 resource, u32 base_address, u32 mips), (resource, base_address, mips))
REX_XD3D_NO_DEVICE_FN(D3DResource_GetType, DeviceBase, GetResourceType, u32, (u32 resource),
                      (resource))

REX_XD3D_FN(D3D__ResetAllState, StateManagerBase, ResetAllState, void, (u32 argument), (argument))
REX_XD3D_FN(D3D__SetSurfaceInfo, StateManagerBase, SetSurfaceInfo, void, (u32 argument), (argument))
REX_XD3D_FN(D3DDevice_SetViewport, StateManagerBase, SetViewport, void,
            (MappedPtr<const Viewport> viewport), (viewport))
REX_XD3D_FN(D3DDevice_GetViewport, StateManagerBase, GetViewport, void,
            (MappedPtr<Viewport> viewport), (viewport))
REX_XD3D_FN(D3DDevice_SetScissorRect, StateManagerBase, SetScissorRect, void,
            (MappedPtr<const Rect> rect), (rect))
REX_XD3D_FN(D3DDevice_GetScissorRect, StateManagerBase, GetScissorRect, void,
            (MappedPtr<Rect> rect), (rect))
REX_XD3D_FN(D3DDevice_SetClipPlane, StateManagerBase, SetClipPlane, void,
            (u32 index, MappedPtr<const be_f32> plane), (index, plane))
REX_XD3D_FN(D3DDevice_GetClipPlane, StateManagerBase, GetClipPlane, void,
            (u32 index, MappedPtr<be_f32> plane), (index, plane))
REX_XD3D_FN(D3DDevice_SetRenderTarget, StateManagerBase, SetRenderTarget, void,
            (u32 index, u32 surface), (index, surface))
REX_XD3D_FN(D3DDevice_GetRenderTarget, StateManagerBase, GetRenderTarget, u32, (u32 index), (index))
REX_XD3D_FN(D3DDevice_SetDepthStencilSurface, StateManagerBase, SetDepthStencilSurface, void,
            (u32 surface), (surface))
REX_XD3D_FN(D3DDevice_GetDepthStencilSurface, StateManagerBase, GetDepthStencilSurface, u32, (), ())
REX_XD3D_FN(D3DDevice_SetVertexShader, StateManagerBase, SetVertexShader, void, (u32 shader),
            (shader))
REX_XD3D_FN(D3DDevice_GetVertexShader, StateManagerBase, GetVertexShader, void,
            (MappedPtr<be_u32> shader), (shader))
REX_XD3D_FN(D3DDevice_SetPixelShader, StateManagerBase, SetPixelShader, void, (u32 shader),
            (shader))
REX_XD3D_FN(D3DDevice_GetPixelShader, StateManagerBase, GetPixelShader, void,
            (MappedPtr<be_u32> shader), (shader))
REX_XD3D_FN(D3DDevice_SetVertexDeclaration, StateManagerBase, SetVertexDeclaration, void,
            (u32 declaration), (declaration))
REX_XD3D_FN(D3DDevice_GetVertexDeclaration, StateManagerBase, GetVertexDeclaration, u32, (), ())
REX_XD3D_FN(D3DDevice_SetIndices, StateManagerBase, SetIndices, void, (u32 buffer), (buffer))
REX_XD3D_FN(D3DDevice_GetIndices, StateManagerBase, GetIndices, u32, (), ())
REX_XD3D_FN(D3DDevice_SetTexture, StateManagerBase, SetTexture, void,
            (u32 sampler, u32 texture, u64 pending), (sampler, texture, pending))
REX_XD3D_FN(D3DDevice_GetTexture, StateManagerBase, GetTexture, u32, (u32 sampler), (sampler))
REX_XD3D_FN(D3DDevice_SetStreamSource, StateManagerBase, SetStreamSource, void,
            (u32 stream, u32 buffer, u32 offset, u32 stride, u64 pending),
            (stream, buffer, offset, stride, pending))
REX_XD3D_FN(D3DDevice_GetStreamSource, StateManagerBase, GetStreamSource, u32,
            (u32 stream, MappedPtr<be_u32> offset, MappedPtr<be_u32> stride),
            (stream, offset, stride))
REX_XD3D_FN(D3DDevice_UnsetAll, StateManagerBase, UnsetAll, void, (), ())

u32 StateManagerBase::GetRenderState(RenderStateType state) {
  const FunctionID get(shim::kFirstRenderStateEntry + 2 * static_cast<size_t>(state));
  return GetDevice().CallOriginal<u32>(get, GetDevice().GetDeviceAddress());
}

void StateManagerBase::SetRenderState(RenderStateType state, u32 value) {
  const FunctionID set(shim::kFirstRenderStateEntry + 2 * static_cast<size_t>(state) + 1);
  GetDevice().CallOriginal<void>(set, GetDevice().GetDeviceAddress(), value);
}

u32 StateManagerBase::GetSamplerState(u32 sampler, SamplerStateType state) {
  const FunctionID get(shim::kFirstSamplerStateEntry + 2 * static_cast<size_t>(state));
  return GetDevice().CallOriginal<u32>(get, GetDevice().GetDeviceAddress(), sampler);
}

void StateManagerBase::SetSamplerState(u32 sampler, SamplerStateType state, u32 value) {
  const FunctionID set(shim::kFirstSamplerStateEntry + 2 * static_cast<size_t>(state) + 1);
  GetDevice().CallOriginal<void>(set, GetDevice().GetDeviceAddress(), sampler, value);
}

#define REX_XD3D_RENDER_STATE_SHIMS(NAME)                                           \
  static u32 D3DDevice_GetRenderState_##NAME##_shim(u32 device) {                   \
    REX_XD3D_DEVICE_CALL(D3DDevice_GetRenderState_##NAME, StateManagerBase, u32,    \
                         GetRenderState(RenderStateType::k##NAME), ());             \
  }                                                                                 \
  REX_XD3D_SHIM(D3DDevice_GetRenderState_##NAME)                                    \
  static void D3DDevice_SetRenderState_##NAME##_shim(u32 device, u32 value) {       \
    REX_XD3D_DEVICE_CALL(D3DDevice_SetRenderState_##NAME, StateManagerBase, void,   \
                         SetRenderState(RenderStateType::k##NAME, value), (value)); \
  }                                                                                 \
  REX_XD3D_SHIM(D3DDevice_SetRenderState_##NAME)
REX_DETAIL_XD3D_RENDER_STATES(REX_XD3D_RENDER_STATE_SHIMS)
#undef REX_XD3D_RENDER_STATE_SHIMS

#define REX_XD3D_SAMPLER_STATE_SHIMS(NAME)                                                  \
  static u32 D3DDevice_GetSamplerState_##NAME##_shim(u32 device, u32 sampler) {             \
    REX_XD3D_DEVICE_CALL(D3DDevice_GetSamplerState_##NAME, StateManagerBase, u32,           \
                         GetSamplerState(sampler, SamplerStateType::k##NAME), (sampler));   \
  }                                                                                         \
  REX_XD3D_SHIM(D3DDevice_GetSamplerState_##NAME)                                           \
  static void D3DDevice_SetSamplerState_##NAME##_shim(u32 device, u32 sampler, u32 value) { \
    REX_XD3D_DEVICE_CALL(D3DDevice_SetSamplerState_##NAME, StateManagerBase, void,          \
                         SetSamplerState(sampler, SamplerStateType::k##NAME, value),        \
                         (sampler, value));                                                 \
  }                                                                                         \
  REX_XD3D_SHIM(D3DDevice_SetSamplerState_##NAME)
REX_DETAIL_XD3D_SAMPLER_STATES(REX_XD3D_SAMPLER_STATE_SHIMS)
#undef REX_XD3D_SAMPLER_STATE_SHIMS

REX_XD3D_FN(D3DDevice_Clear, DrawManagerBase, Clear, i32,
            (u32 rect_count, MappedPtr<const Rect> rects, u32 flags, u32 color, f64 z, u32 stencil,
             u32 edram_clear),
            (rect_count, rects, flags, color, z, stencil, edram_clear))
REX_XD3D_FN(D3DDevice_ClearF, DrawManagerBase, ClearF, void,
            (u32 flags, MappedPtr<const Rect> rect, MappedPtr<const be_f32> color, f64 z,
             u32 stencil),
            (flags, rect, color, z, stencil))
REX_XD3D_FN(D3DDevice_DrawVertices, DrawManagerBase, DrawVertices, i32,
            (u32 primitive_type, u32 start_vertex, u32 vertex_count),
            (primitive_type, start_vertex, vertex_count))
REX_XD3D_FN(D3DDevice_DrawIndexedVertices, DrawManagerBase, DrawIndexedVertices, i32,
            (u32 primitive_type, i32 base_vertex, u32 start_index, u32 index_count),
            (primitive_type, base_vertex, start_index, index_count))
REX_XD3D_FN(D3DDevice_DrawVerticesUP, DrawManagerBase, DrawVerticesUP, i32,
            (u32 primitive_type, u32 vertex_count, u32 data, u32 stride),
            (primitive_type, vertex_count, data, stride))
REX_XD3D_FN(D3DDevice_DrawIndexedVerticesUP, DrawManagerBase, DrawIndexedVerticesUP, i32,
            (u32 primitive_type, u32 first_vertex, u32 vertex_count, u32 index_count,
             u32 index_data, u32 index_format, u32 vertex_data, u32 stride),
            (primitive_type, first_vertex, vertex_count, index_count, index_data, index_format,
             vertex_data, stride))
REX_XD3D_ORIGINAL_FN(D3DDevice_BeginVertices, DrawManagerBase, BeginVertices, u32,
                     (u32 primitive_type, u32 vertex_count, u32 stride),
                     (primitive_type, vertex_count, stride))
static u32 D3DDevice_BeginVertices_shim(u32 device, u32 primitive_type, u32 vertex_count,
                                        u32 stride) {
  DeviceBase& title_device = RequireTitleDevice();
  if (!ShimAccess::AcceptDisplayDevice(title_device, device)) [[unlikely]] {
    const u32 result = ShimAccess::CallOnRecordingDevice<u32>(
        title_device, "D3DDevice_BeginVertices", device, primitive_type, vertex_count, stride);
    return ShimAccess::SkipsRecordedDraws(title_device)
               ? ShimAccess::GetRecordingDrawMemory(title_device, device,
                                                    u64{vertex_count} * stride)
               : result;
  }
  return ShimAccess::GetInstance<DrawManagerBase>(title_device)
      .BeginVertices(primitive_type, vertex_count, stride);
}
REX_XD3D_SHIM(D3DDevice_BeginVertices)
REX_XD3D_FN(D3DDevice_EndVertices, DrawManagerBase, EndVertices, i32, (), ())
REX_XD3D_ORIGINAL_FN(D3DDevice_BeginIndexedVertices, DrawManagerBase, BeginIndexedVertices, i32,
                     (u32 primitive_type, i32 base_vertex, u32 vertex_count, u32 index_count,
                      u32 index_format, u32 stride, MappedPtr<be_u32> index_data,
                      MappedPtr<be_u32> vertex_data),
                     (primitive_type, base_vertex, vertex_count, index_count, index_format, stride,
                      index_data, vertex_data))
static i32 D3DDevice_BeginIndexedVertices_shim(u32 device, u32 primitive_type, i32 base_vertex,
                                               u32 vertex_count, u32 index_count, u32 index_format,
                                               u32 stride, MappedPtr<be_u32> index_data,
                                               MappedPtr<be_u32> vertex_data) {
  DeviceBase& title_device = RequireTitleDevice();
  if (!ShimAccess::AcceptDisplayDevice(title_device, device)) [[unlikely]] {
    const i32 result = ShimAccess::CallOnRecordingDevice<i32>(
        title_device, "D3DDevice_BeginIndexedVertices", device, primitive_type, base_vertex,
        vertex_count, index_count, index_format, stride, index_data, vertex_data);
    return ShimAccess::SkipsRecordedDraws(title_device)
               ? ShimAccess::BeginRecordingIndexedVertices(title_device, device, vertex_count,
                                                           index_count, index_format, stride,
                                                           index_data, vertex_data)
               : result;
  }
  return ShimAccess::GetInstance<DrawManagerBase>(title_device)
      .BeginIndexedVertices(primitive_type, base_vertex, vertex_count, index_count, index_format,
                            stride, index_data, vertex_data);
}
REX_XD3D_SHIM(D3DDevice_BeginIndexedVertices)
REX_XD3D_FN(D3DDevice_EndIndexedVertices, DrawManagerBase, EndIndexedVertices, void, (), ())
REX_XD3D_FN(D3DDevice_BeginTiling, DrawManagerBase, BeginTiling, i32,
            (u32 flags, u32 count, MappedPtr<const Rect> rects, MappedPtr<const be_f32> clear_color,
             f64 clear_z, u32 clear_stencil),
            (flags, count, rects, clear_color, clear_z, clear_stencil))
REX_XD3D_FN(D3DDevice_EndTiling, DrawManagerBase, EndTiling, i32,
            (u32 resolve_flags, MappedPtr<const Rect> rects, u32 texture,
             MappedPtr<const be_f32> clear_color, f64 clear_z, u32 clear_stencil, u32 parameters),
            (resolve_flags, rects, texture, clear_color, clear_z, clear_stencil, parameters))
REX_XD3D_FN(D3DDevice_BeginZPass, DrawManagerBase, BeginZPass, void, (u32 flags), (flags))
REX_XD3D_FN(D3DDevice_EndZPass, DrawManagerBase, EndZPass, i32, (), ())

REX_XD3D_NO_DEVICE_FN(D3DDevice_CreateTexture, TextureManagerBase, CreateTexture, u32,
                      (u32 width, u32 height, u32 depth, u32 levels, u32 usage, u32 format,
                       u32 pool, u32 type),
                      (width, height, depth, levels, usage, format, pool, type))
REX_XD3D_NO_DEVICE_FN(D3DDevice_CreateSurface, TextureManagerBase, CreateSurface, u32,
                      (u32 width, u32 height, u32 format, u32 multisample, u32 parameters),
                      (width, height, format, multisample, parameters))
REX_XD3D_NO_DEVICE_FN(D3D__SetTextureHeader, TextureManagerBase, SetTextureHeader, void,
                      (u32 type, u32 width, u32 height, u32 depth, u32 levels, u32 usage,
                       u32 format, u32 mip_packing, u32 argument8, u32 argument9, u32 argument10,
                       u32 header, u32 base_size, u32 mip_size),
                      (type, width, height, depth, levels, usage, format, mip_packing, argument8,
                       argument9, argument10, header, base_size, mip_size))
REX_XD3D_NO_DEVICE_FN(XGSurfaceSize, TextureManagerBase, GetSurfaceSize, u32,
                      (u32 width, u32 height, u32 format, u32 multisample),
                      (width, height, format, multisample))
REX_XD3D_NO_DEVICE_FN(D3DSurface_LockRect, TextureManagerBase, LockSurface, void,
                      (u32 surface, MappedPtr<LockedRect> locked, MappedPtr<const Rect> rect,
                       u32 flags),
                      (surface, locked, rect, flags))

void TextureManagerBase::LockRect(u32 texture, u32 level, MappedPtr<LockedRect> locked,
                                  MappedPtr<const Rect> rect, u32 flags) {
  const FunctionID function =
      IsShimRunning("D3DLineTexture_LockRect") || !GetDevice().HasOriginal("D3DTexture_LockRect")
          ? FunctionID("D3DLineTexture_LockRect")
          : FunctionID("D3DTexture_LockRect");
  GetDevice().CallOriginal<void>(function, texture, level, locked, rect, flags);
}
REX_XD3D_NO_DEVICE_SHIM_FN(D3DTexture_LockRect, TextureManagerBase, LockRect, void,
                           (u32 texture, u32 level, MappedPtr<LockedRect> locked,
                            MappedPtr<const Rect> rect, u32 flags),
                           (texture, level, locked, rect, flags))
REX_XD3D_NO_DEVICE_SHIM_FN(D3DLineTexture_LockRect, TextureManagerBase, LockRect, void,
                           (u32 texture, u32 level, MappedPtr<LockedRect> locked,
                            MappedPtr<const Rect> rect, u32 flags),
                           (texture, level, locked, rect, flags))

REX_XD3D_NO_DEVICE_FN(D3D__Lock3DSurface, TextureManagerBase, LockBox, void,
                      (u32 texture, u32 level, MappedPtr<LockedBox> locked,
                       MappedPtr<const Box> box, u32 flags),
                      (texture, level, locked, box, flags))
REX_XD3D_NO_DEVICE_FN(D3DTexture_GetSurfaceLevel, TextureManagerBase, GetSurfaceLevel, u32,
                      (u32 texture, u32 level), (texture, level))
REX_XD3D_NO_DEVICE_FN(D3DSurface_GetDesc, TextureManagerBase, GetSurfaceDesc, void,
                      (u32 surface, MappedPtr<SurfaceDesc> info), (surface, info))
REX_XD3D_NO_DEVICE_FN(D3DTexture_GetLevelDesc, TextureManagerBase, GetLevelDesc, void,
                      (u32 texture, u32 level, MappedPtr<SurfaceDesc> info), (texture, level, info))
REX_XD3D_NO_DEVICE_FN(D3DVolumeTexture_GetLevelDesc, TextureManagerBase, GetVolumeLevelDesc, void,
                      (u32 texture, u32 level, MappedPtr<VolumeDesc> info), (texture, level, info))
REX_XD3D_FN(D3DDevice_Resolve, TextureManagerBase, Resolve, i32,
            (u32 flags, MappedPtr<const Rect> source, u32 texture,
             MappedPtr<const Point> destination, u32 level, u32 slice,
             MappedPtr<const be_f32> clear_color, f64 clear_z, u32 clear_stencil, u32 parameters),
            (flags, source, texture, destination, level, slice, clear_color, clear_z, clear_stencil,
             parameters))
REX_XD3D_ANY_DEVICE_FN(D3DXCreateTextureFromFileInMemoryEx, TextureManagerBase,
                       CreateTextureFromFile, i32,
                       (u32 data, u32 size, u32 width, u32 height, u32 levels, u32 usage,
                        u32 format, u32 pool, u32 filter, u32 mip_filter, u32 color_key,
                        u32 source_info, u32 palette, MappedPtr<be_u32> texture),
                       (data, size, width, height, levels, usage, format, pool, filter, mip_filter,
                        color_key, source_info, palette, texture))
REX_XD3D_ANY_DEVICE_FN(D3DXCreateCubeTextureFromFileInMemoryEx, TextureManagerBase,
                       CreateCubeTextureFromFile, i32,
                       (u32 data, u32 size, u32 edge, u32 levels, u32 usage, u32 format, u32 pool,
                        u32 filter, u32 mip_filter, u32 color_key, u32 source_info, u32 palette,
                        MappedPtr<be_u32> texture),
                       (data, size, edge, levels, usage, format, pool, filter, mip_filter,
                        color_key, source_info, palette, texture))
REX_XD3D_NO_DEVICE_FN(D3DXFillTexture, TextureManagerBase, FillTexture, i32,
                      (u32 texture, u32 callback, u32 data), (texture, callback, data))

REX_XD3D_NO_DEVICE_FN(D3DDevice_CreateVertexBuffer, BufferManagerBase, CreateVertexBuffer, u32,
                      (u32 size, u32 usage, u32 pool), (size, usage, pool))
REX_XD3D_NO_DEVICE_FN(D3DDevice_CreateIndexBuffer, BufferManagerBase, CreateIndexBuffer, u32,
                      (u32 size, u32 usage, u32 format, u32 pool), (size, usage, format, pool))
REX_XD3D_NO_DEVICE_FN(D3DVertexBuffer_Lock, BufferManagerBase, LockVertexBuffer, u32,
                      (u32 buffer, u32 offset, u32 size, u32 flags), (buffer, offset, size, flags))
REX_XD3D_NO_DEVICE_FN(D3DIndexBuffer_Lock, BufferManagerBase, LockIndexBuffer, u32,
                      (u32 buffer, u32 offset, u32 size, u32 flags), (buffer, offset, size, flags))
REX_XD3D_NO_DEVICE_FN(D3DVertexBuffer_Unlock, BufferManagerBase, UnlockVertexBuffer, void,
                      (u32 buffer), (buffer))
REX_XD3D_NO_DEVICE_FN(D3DIndexBuffer_Unlock, BufferManagerBase, UnlockIndexBuffer, void,
                      (u32 buffer), (buffer))
REX_XD3D_NO_DEVICE_FN(XGOffsetResourceAddress, BufferManagerBase, OffsetResourceAddress, void,
                      (u32 resource, u32 base_address), (resource, base_address))

REX_XD3D_NO_DEVICE_FN(D3DDevice_CreateVertexShader, ShaderManagerBase, CreateVertexShader, u32,
                      (u32 function), (function))
REX_XD3D_NO_DEVICE_FN(D3DDevice_CreatePixelShader, ShaderManagerBase, CreatePixelShader, u32,
                      (u32 function), (function))
REX_XD3D_NO_DEVICE_FN(XGRegisterVertexShader, ShaderManagerBase, RegisterVertexShader, void,
                      (u32 shader, u32 physical_address), (shader, physical_address))
REX_XD3D_NO_DEVICE_FN(XGRegisterPixelShader, ShaderManagerBase, RegisterPixelShader, void,
                      (u32 shader, u32 physical_address), (shader, physical_address))
REX_XD3D_NO_DEVICE_FN(D3DDevice_CreateVertexDeclaration, ShaderManagerBase, CreateVertexDeclaration,
                      u32, (MappedPtr<const VertexElement> elements), (elements))
REX_XD3D_FN(D3DDevice_SetShaderGPRAllocation, ShaderManagerBase, SetShaderGPRAllocation, void,
            (u32 flags, u32 vertex_count, u32 pixel_count), (flags, vertex_count, pixel_count))

REX_XD3D_NO_DEVICE_FN(D3DQuery_Issue, QueryManagerBase, Issue, i32, (u32 query, u32 flags),
                      (query, flags))
REX_XD3D_NO_DEVICE_FN(D3DQuery_GetData, QueryManagerBase, GetData, i32,
                      (u32 query, u32 data, u32 size, u32 flags), (query, data, size, flags))
REX_XD3D_NO_DEVICE_FN(D3DQuery_Release, QueryManagerBase, Release, u32, (u32 query), (query))
REX_XD3D_NO_DEVICE_FN(D3DOcclusionQueryBatch_Issue, QueryManagerBase, IssueBatch, void, (u32 batch),
                      (batch))
REX_XD3D_NO_DEVICE_FN(D3DOcclusionQueryBatch_Lock, QueryManagerBase, LockBatch, void, (u32 batch),
                      (batch))
REX_XD3D_FN(D3DDevice_SetScreenExtentQueryMode, QueryManagerBase, SetScreenExtentMode, void,
            (u32 mode), (mode))

i32 PresentManagerBase::Swap(u32 texture, u32 scaler) {
  const i32 result = GetDevice().CallOriginal<i32>("D3DDevice_Swap", GetDevice().GetDeviceAddress(),
                                                   texture, scaler);
  swap_count_.fetch_add(1, std::memory_order_acq_rel);
  return result;
}
REX_XD3D_SHIM_FN(D3DDevice_Swap, PresentManagerBase, Swap, i32, (u32 texture, u32 scaler),
                 (texture, scaler))

REX_XD3D_FN(D3DDevice_Present, PresentManagerBase, Present, void, (), ())
REX_XD3D_FN(D3DDevice_SynchronizeToPresentationInterval, PresentManagerBase,
            SynchronizeToPresentationInterval, void, (), ())

void PresentManagerBase::SetVerticalBlankCallback(u32 callback) {
  callback_.store(callback, std::memory_order_release);
  if (callback != 0 || GetDevice().HasOriginal("D3DDevice_SetVerticalBlankCallback")) {
    GetDevice().CallOriginal<void>("D3DDevice_SetVerticalBlankCallback",
                                   GetDevice().GetDeviceAddress(), callback);
  }
}
REX_XD3D_SHIM_FN(D3DDevice_SetVerticalBlankCallback, PresentManagerBase, SetVerticalBlankCallback,
                 void, (u32 callback), (callback))

void PresentManagerBase::SetSwapMode(u32 asynchronous) {
  SetAsynchronousSwaps(asynchronous != 0);
  GetDevice().CallOriginal<void>("D3DDevice_SetSwapMode", GetDevice().GetDeviceAddress(),
                                 asynchronous);
}
REX_XD3D_SHIM_FN(D3DDevice_SetSwapMode, PresentManagerBase, SetSwapMode, void, (u32 asynchronous),
                 (asynchronous))

REX_XD3D_FN(D3DDevice_QuerySwapStatus, PresentManagerBase, QuerySwapStatus, void,
            (MappedPtr<SwapStatus> status), (status))

void PresentManagerBase::SetSwapCallback(u32 callback) {
  swap_callback_.store(callback, std::memory_order_release);
  if (callback != 0 || GetDevice().HasOriginal("D3DDevice_SetSwapCallback")) {
    GetDevice().CallOriginal<void>("D3DDevice_SetSwapCallback", GetDevice().GetDeviceAddress(),
                                   callback);
  }
}
REX_XD3D_SHIM_FN(D3DDevice_SetSwapCallback, PresentManagerBase, SetSwapCallback, void,
                 (u32 callback), (callback))

REX_XD3D_FN(D3DDevice_InsertCallback, PresentManagerBase, InsertCallback, void,
            (u32 type, u32 callback, u32 context), (type, callback, context))
REX_XD3D_FN(D3DDevice_SetGammaRamp, PresentManagerBase, SetGammaRamp, void, (u32 flags, u32 ramp),
            (flags, ramp))
REX_XD3D_FN(D3DDevice_SetPWLGamma, PresentManagerBase, SetPWLGamma, void, (u32 flags, u32 ramp),
            (flags, ramp))

u32 PresentManagerBase::QueueSwap(u32 vblank, u32 percent_scanned) {
  u32 number = 0;
  u32 last = 0;
  u32 previous = 0;
  {
    std::lock_guard lock(swap_mutex_);
    last = vblank_count_.load(std::memory_order_relaxed);
    previous = last_swap_vblank_.load(std::memory_order_relaxed);
    number = swap_count_.fetch_add(1, std::memory_order_acq_rel) + 1;
  }
  const u32 first = LaterVBlank(last, previous);
  u32 target = LaterVBlank(vblank, first);
  if (const u32 callback = swap_callback_.load(std::memory_order_acquire); callback != 0) {
    const u32 address = callback_data_ + kSwapDataOffset;
    GuestMemory& memory = GetDevice().GetMemory();
    Result<void> ran =
        memory.Store(address, SwapData{.flags = be_u32(HasAsynchronousSwaps() ? 1 : 0),
                                       .swap = be_u32(number),
                                       .last_vblank = be_u32(last),
                                       .last_swap_vblank = be_u32(previous),
                                       .percent_scanned = be_u32(std::min(percent_scanned, 100u)),
                                       .swap_vblank = be_u32(target)});
    if (ran && ppc::GetBoundContext().ctx == nullptr) {
      ran = Err(ErrorCategory::kRuntime, "the swap is not on a thread of the title");
    }
    if (ran) {
      if (const Result<PPCFunc*> function = kernel::GetCurrentRuntime().FindFunction(callback)) {
        ppc::HostToGuestCall<void>(*function, address);
        if (const Result<SwapData> data = memory.Load<SwapData>(address)) {
          const i32 delay = static_cast<i32>(u32{data->swap_vblank} - first);
          target = first + static_cast<u32>(std::clamp(delay, 0, 4));
        }
      } else {
        ran = Err(function.error());
      }
    }
    if (!ran && !swap_callback_failed_.exchange(true, std::memory_order_relaxed)) {
      REXSYS_WARN("the swap callback of the title did not run, {}", ran.error().message);
    }
  }
  std::lock_guard lock(swap_mutex_);
  last_swap_vblank_.store(target, std::memory_order_release);
  if (static_cast<i32>(target - vblank_count_.load(std::memory_order_relaxed)) <= 0) {
    shown_swap_count_.store(number, std::memory_order_release);
    queued_swap_count_ = 0;
    return target;
  }
  if (queued_swap_count_ == queued_swaps_.size()) {
    shown_swap_count_.store(queued_swaps_.front().first, std::memory_order_release);
    std::shift_left(queued_swaps_.begin(), queued_swaps_.end(), 1);
    --queued_swap_count_;
  }
  queued_swaps_[queued_swap_count_++] = {number, target};
  return target;
}

void PresentManagerBase::RaiseVBlank(IGuestInterrupts& interrupts) {
  u32 count = 0;
  u32 swap = 0;
  {
    std::lock_guard lock(swap_mutex_);
    count = vblank_count_.load(std::memory_order_relaxed) + 1;
    u32 reached = 0;
    while (reached < queued_swap_count_ &&
           static_cast<i32>(queued_swaps_[reached].second - count) <= 0) {
      ++reached;
    }
    if (reached != 0) {
      shown_swap_count_.store(queued_swaps_[reached - 1].first, std::memory_order_release);
      std::shift_left(queued_swaps_.begin(), queued_swaps_.end(), reached);
      queued_swap_count_ -= reached;
    }
    swap = HasAsynchronousSwaps() ? GetShownSwapCount() : GetSwapCount();
    vblank_count_.store(count, std::memory_order_release);
  }
  const u32 callback = callback_.load(std::memory_order_acquire);
  if (callback == 0) {
    return;
  }
  Result<void> ran = GetDevice().GetMemory().Store(
      callback_data_, std::array<be_u32, 3>{be_u32(count), be_u32(swap), be_u32(0)});
  if (ran) {
    const std::array<u64, 1> arguments{callback_data_};
    ran = interrupts.RunInterruptRoutine(callback, arguments, 0xFFFFFFFF);
  }
  if (!ran && !callback_failed_.exchange(true, std::memory_order_relaxed)) {
    REXSYS_ERROR("the vertical blank callback of the title failed, {}", ran.error().message);
  }
}

void PresentManagerBase::SetPresentParameters(const PresentParameters& parameters) {
  const u32 rate = parameters.refresh_rate;
  refresh_rate_.store(rate, std::memory_order_relaxed);
  interval_.store(parameters.presentation_interval, std::memory_order_relaxed);
  back_buffer_width_.store(parameters.back_buffer_width, std::memory_order_relaxed);
  back_buffer_height_.store(parameters.back_buffer_height, std::memory_order_relaxed);
  if (gpu::IGraphicsSystemImpl* graphics = GetDevice().GetGraphicsControl()) {
    graphics->SetRefreshRate(rate);
  }
}

Result<void> PresentManagerBase::OnAttachTitle() {
  vblank_count_.store(0, std::memory_order_relaxed);
  swap_count_.store(0, std::memory_order_relaxed);
  callback_failed_.store(false, std::memory_order_relaxed);
  queued_swap_count_ = 0;
  shown_swap_count_.store(0, std::memory_order_relaxed);
  last_swap_vblank_.store(0, std::memory_order_relaxed);
  swap_callback_.store(0, std::memory_order_relaxed);
  swap_callback_failed_.store(false, std::memory_order_relaxed);
  asynchronous_swaps_.store(false, std::memory_order_relaxed);
  REX_TRY(callback_data_,
          GetDevice().GetMemory().Allocate(kSwapDataOffset + sizeof(SwapData), 16,
                                           GuestProtect::kReadWrite, GuestHeap::kSystem));
  return Ok();
}

void PresentManagerBase::OnDetachTitle() {
  if (callback_data_ != 0) {
    if (auto freed = GetDevice().GetMemory().Free(callback_data_); !freed) {
      REXSYS_ERROR("the callback data of the swaps was not freed, {}", freed.error().message);
    }
    callback_data_ = 0;
  }
  callback_.store(0, std::memory_order_relaxed);
  swap_callback_.store(0, std::memory_order_relaxed);
  asynchronous_swaps_.store(false, std::memory_order_relaxed);
  interval_.store(0, std::memory_order_relaxed);
  refresh_rate_.store(0, std::memory_order_relaxed);
  back_buffer_width_.store(0, std::memory_order_relaxed);
  back_buffer_height_.store(0, std::memory_order_relaxed);
}

void PresentManagerBase::WaitForVBlank(u32 count) const {
  while (static_cast<i32>(count - GetVBlankCount()) > 0) {
    KernelThread::SleepFor(std::chrono::microseconds{500});
  }
}

u32 PresentManagerBase::GetVBlanksPerSwap() const {
  const u32 interval = GetPresentationInterval();
  switch (interval) {
    case 0:
    case 1:
      return 1;
    case 2:
      return 2;
    case 4:
      return 3;
    case 0x80000000:
      return 0;
    default:
      REXSYS_WARN_FIRST(1, "The presentation interval 0x{:08X} is unknown, a swap does not wait",
                        interval);
      return 0;
  }
}

DeviceBase* GetTitleDevice() {
  return g_title_device.load(std::memory_order_acquire);
}

}  // namespace rex::kernel::xd3d
