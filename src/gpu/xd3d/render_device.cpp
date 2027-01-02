/**
 * @file        gpu/xd3d/render_device.cpp
 * @brief       RenderDevice, the resource registry and the guest heap
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <format>
#include <tuple>
#include <utility>

#include <rex/assert.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>

#include "gpu/xd3d/device_state.h"
#include "kernel/shim/function.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u32 kGuestHeapSize = 64 * 1024 * 1024;
constexpr u32 kGuestHeapPageSize = 64 * 1024;
constexpr u32 kResourceTypeMask = 0xF;
#ifdef REXGLUE_ENABLE_PROFILING
constexpr u32 kZonesPerList = 256;
#endif

kernel::xd3d::ResourceHeader* HeaderAt(const kernel::xd3d::DeviceBase& device, u32 address) {
  return device.GetMemory().GetView().TranslateVirtual<kernel::xd3d::ResourceHeader*>(address);
}

template <typename Resource>
Resource* FindResource(const RendererMutex& mutex,
                       const std::unordered_map<u32, std::unique_ptr<Resource>>& registry,
                       u32 address) {
  REX_ASSERT(mutex.IsHeldByCurrentThread(), "A resource lookup requires the renderer mutex");
  const auto found = registry.find(address);
  return found != registry.end() ? found->second.get() : nullptr;
}

// Returns the index of the entry of the address, or of the unused entry where it belongs.
size_t FindTextureEntry(const std::vector<TextureEntry>& entries, u32 address) {
  constexpr u32 kHashFactor = 0x9E3779B1;
  const size_t mask = entries.size() - 1;
  size_t index = (address * kHashFactor) >> (32 - std::countr_zero(entries.size()));
  while (entries[index].address != 0 && entries[index].address != address) {
    index = (index + 1) & mask;
  }
  return index;
}

}  // namespace

RenderDevice::Impl::Impl(RenderDevice& owner) : owner(owner) {}

HostTexture* RenderDevice::Impl::FindTexture(u32 address) const {
  REX_ASSERT(mutex.IsHeldByCurrentThread(), "A resource lookup requires the renderer mutex");
  return texture_entries[FindTextureEntry(texture_entries, address)].texture;
}

void RenderDevice::Impl::AddTexture(u32 address, std::unique_ptr<HostTexture> texture) {
  HostTexture* const added = texture.get();
  ++title_header_serial;
  textures[address] = std::move(texture);
  const size_t index = FindTextureEntry(texture_entries, address);
  if (texture_entries[index].address == 0) {
    if ((texture_entry_count + 1) * 2 > texture_entries.size()) {
      texture_entries = std::vector<TextureEntry>(
          std::max(texture_entries.size(), std::bit_ceil(textures.size() * 4)));
      for (const auto& [title_address, other] : textures) {
        texture_entries[FindTextureEntry(texture_entries, title_address)] = {
            .address = title_address, .texture = other.get()};
      }
      texture_entry_count = textures.size();
      return;
    }
    ++texture_entry_count;
  }
  texture_entries[index] = {.address = address, .texture = added};
}

std::unique_ptr<HostTexture> RenderDevice::Impl::RemoveTexture(u32 address) {
  const auto found = textures.find(address);
  if (found == textures.end()) {
    return nullptr;
  }
  std::unique_ptr<HostTexture> texture = std::move(found->second);
  textures.erase(found);
  texture_entries[FindTextureEntry(texture_entries, address)].texture = nullptr;
  ++title_header_serial;
  return texture;
}

void RenderDevice::Impl::ClearTextures() {
  textures.clear();
  ++title_header_serial;
  std::ranges::fill(texture_entries, TextureEntry{});
  texture_entry_count = 0;
}

BufferResource* RenderDevice::Impl::FindBuffer(u32 address) const {
  return FindResource(mutex, buffers, address);
}

ShaderResource* RenderDevice::Impl::FindShader(u32 address) const {
  return FindResource(mutex, shaders, address);
}

VertexDeclarationResource* RenderDevice::Impl::FindDeclaration(u32 address) const {
  return FindResource(mutex, declarations, address);
}

u32 RenderDevice::Impl::AllocateGuestMemory(u32 size, u32 alignment) {
  std::lock_guard lock(heap_mutex);
  if (heap == nullptr) {
    return 0;
  }
  const bool aligned = alignment > kernel::GuestAllocator::kBlockAlignment;
  void* block = heap->Allocate(aligned ? size + alignment : size);
  if (block == nullptr) {
    full_heap_request = size;
    return 0;
  }
  const Result<u32> address = owner.GetMemory().HostToGuestAddress(block);
  if (!address) {
    heap->Free(block);
    return 0;
  }
  if (!aligned) {
    return *address;
  }
  const u32 result = (*address + alignment - 1) & ~(alignment - 1);
  aligned_allocations.emplace(result, *address);
  return result;
}

void RenderDevice::Impl::FreeGuestMemory(u32 address) {
  std::lock_guard lock(heap_mutex);
  if (heap == nullptr || address == 0) {
    return;
  }
  if (const auto found = aligned_allocations.find(address); found != aligned_allocations.end()) {
    address = found->second;
    aligned_allocations.erase(found);
  }
  if (heap->Contains(address)) {
    heap->Free(owner.GetMemory().GetView().TranslateVirtual<u8*>(address));
  }
}

u32 RenderDevice::Impl::CreateResourceHeader(u32 size, u32 type) {
  const u32 address = AllocateGuestMemory(size, kernel::GuestAllocator::kBlockAlignment);
  if (address == 0) {
    return 0;
  }
  ResetResourceHeader(address, size, type);
  return address;
}

void RenderDevice::Impl::ResetResourceHeader(u32 address, u32 size, u32 type) const {
  std::memset(owner.GetMemory().GetView().TranslateVirtual<u8*>(address), 0, size);
  kernel::xd3d::ResourceHeader* header = HeaderAt(owner, address);
  header->common = type;
  header->reference_count = 1;
}

void RenderDevice::Impl::ReleaseAutomaticSurface(u32& automatic) {
  const u32 surface = std::exchange(automatic, 0);
  const HostTexture* texture = surface != 0 ? FindTexture(surface) : nullptr;
  if (texture != nullptr && !IsTitleHeader(*texture)) {
    owner.ReleaseResource(surface);
  }
}

void RenderDevice::Impl::QueueDestroy(u32 address) {
  std::lock_guard lock(destroy_mutex);
  destroy_queue.push_back(address);
}

void RenderDevice::Impl::CancelDestroy(u32 address) {
  std::lock_guard lock(destroy_mutex);
  std::erase(destroy_queue, address);
}

void RenderDevice::Impl::DrainDestroyQueue() {
  std::vector<u32> queue;
  {
    std::lock_guard lock(destroy_mutex);
    queue.swap(destroy_queue);
  }
  for (const u32 address : queue) {
    if (HostTexture* texture = FindTexture(address)) {
      owner.GetStateManager().GetImpl().UnbindTexture(*texture);
      owner.GetTextureManager().GetImpl().Destroy(*texture);
    } else if (BufferResource* buffer = FindBuffer(address)) {
      owner.GetStateManager().GetImpl().UnbindBuffer(address);
      frames.DestroyDeferred(std::move(buffer->buffer));
      if (buffer->vertex_buffer_slot != 0) {
        frames.FreeVertexBufferSlotDeferred(buffer->vertex_buffer_slot);
      }
      FreeGuestMemory(buffer->data_address);
      owner.GetBufferManager().GetImpl().DestroyDynamicBuffer(address);
      owner.GetBufferManager().GetImpl().ResetRecentRanges();
      buffers.erase(address);
    } else if (shaders.erase(address) == 0) {
      std::unique_lock lock(registry_mutex);
      if (declarations.erase(address) == 0) {
        continue;
      }
    }
    FreeGuestMemory(address);
    texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
}

void RenderDevice::Impl::DestroyReleasedResources() {
  // Twice, because a level surface queues its texture when it is destroyed.
  DrainDestroyQueue();
  DrainDestroyQueue();
  owner.GetDrawManager().GetImpl().MarkAllDirty();
}

void RenderDevice::Impl::ReportFullHeap() const {
  REXGPU_ERROR("The guest heap of the renderer has no room for {} bytes", full_heap_request);
}

CommandList* RenderDevice::Impl::BeginCommandList() {
  CommandList* list = frames.GetList();
  if (list != nullptr && frames.GetListNumber() != open_list_number) {
    open_list_number = frames.GetListNumber();
    frame_timer.BeginList(host, *list, open_list_number);
#ifdef REXGLUE_ENABLE_PROFILING
    static constexpr tracy::SourceLocationData kListLocation{
        "Command list", TracyFunction, TracyFile, static_cast<uint32_t>(TracyLine), 0};
    profile_zones.BeginSubmission(list, open_list_number, kZonesPerList, &kListLocation);
#endif
    for (OpenEvent& event : open_events) {
      list->BeginEvent(event.name.c_str());
#ifdef REXGLUE_ENABLE_PROFILING
      event.zone = profile_zones.Begin(std::string_view(event.name));
#endif
    }
    owner.GetQueryManager().GetImpl().ResumeQueries(*list);
  }
  return list;
}

u64 RenderDevice::Impl::SubmitList() {
  if (!frames.IsOpen()) {
    return 0;
  }
  const u64 list_number = frames.GetListNumber();
  if (CommandList* list = frames.GetList()) {
    owner.GetQueryManager().GetImpl().OnListClosing(*list);
    for (auto event = open_events.rbegin(); event != open_events.rend(); ++event) {
      list->EndEvent();
#ifdef REXGLUE_ENABLE_PROFILING
      profile_zones.End(event->zone);
      event->zone = 0;
#endif
    }
    frame_timer.EndList(*list, list_number);
#ifdef REXGLUE_ENABLE_PROFILING
    profile_zones.EndSubmission();
#endif
  }
  const u64 value = frames.Submit();
  if (value == 0) {
    frame_timer.Drop(list_number);
#ifdef REXGLUE_ENABLE_PROFILING
    profile_zones.Stop();
#endif
  }
  owner.GetQueryManager().GetImpl().OnSubmitted(value);
  return value;
}

void RenderDevice::Impl::AdvanceFrame() {
  SubmitList();
  frames.AdvanceFrame();
  UpdateStatistics();
  frame_timer.AdvanceFrame();
#ifdef REXGLUE_ENABLE_PROFILING
  frame_last_lists[frame_index] = open_list_number;
  frame_index = (frame_index + 1) % kFrameCount;
  profile_zones.CompleteSubmissions(host.IsLost() ? UINT64_MAX : frame_last_lists[frame_index]);
#endif
}

void RenderDevice::Impl::UpdateStatistics() {
  using Milliseconds = std::chrono::duration<f64, std::milli>;
  const FrameWork work = frames.TakeWork();
  const FrameStatistics frame{
      .frame = ++frame_count,
      .command_thread_ms = Milliseconds(work.command_thread).count(),
      .gpu_wait_ms = Milliseconds(work.gpu_wait).count(),
      .pipeline_wait_ms = Milliseconds(std::exchange(pipeline_wait, {})).count(),
      .pipeline_waits = std::exchange(pipeline_waits, 0),
      .draws = work.draws,
      .copies = work.copies,
      .uploaded_bytes = work.uploaded_bytes};
  std::lock_guard lock(statistics_mutex);
  statistics = frame;
}

void RenderDevice::Impl::ResetStatistics() {
  std::ignore = frames.TakeWork();
  pipeline_wait = {};
  pipeline_waits = 0;
  frame_count = 0;
  std::lock_guard lock(statistics_mutex);
  statistics.reset();
}

RenderDevice::RenderDevice() : impl_(std::make_unique<Impl>(*this)) {
  SetStateManager(std::make_unique<StateManager>(*this));
  SetDrawManager(std::make_unique<DrawManager>(*this));
  SetTextureManager(std::make_unique<TextureManager>(*this));
  SetBufferManager(std::make_unique<BufferManager>(*this));
  SetShaderManager(std::make_unique<ShaderManager>(*this));
  SetQueryManager(std::make_unique<QueryManager>(*this));
  SetPresentManager(std::make_unique<PresentManager>(*this));
}

RenderDevice::~RenderDevice() {
  if (!impl_->abandoned && !impl_->host.IsLost()) {
    return;
  }
  // A stopped thread can hold the host objects, and no wait ends on a lost device.
  Abandon(GetPresentManager().GetImpl().overlay);
  Abandon(GetPresentManager().GetImpl().present);
  Abandon(GetQueryManager().GetImpl().queries);
  Abandon(GetDrawManager().GetImpl().fullscreen);
  Abandon(GetDrawManager().GetImpl().constants);
  Abandon(GetDrawManager().GetImpl().draws);
  Abandon(GetShaderManager().GetImpl().pipelines);
  Abandon(GetShaderManager().GetImpl().shaders);
  Abandon(GetBufferManager().GetImpl().buffers);
  Abandon(GetTextureManager().GetImpl().textures);
  Abandon(impl_);
}

void detail::DestroyRenderDevice(std::unique_ptr<RenderDevice> device) {
  if (device != nullptr && (device->GetImpl().abandoned || device->GetImpl().host.IsLost())) {
    Abandon(device);
  }
}

StateManager& RenderDevice::GetStateManager() const {
  return static_cast<StateManager&>(kernel::xd3d::DeviceBase::GetStateManager());
}

DrawManager& RenderDevice::GetDrawManager() const {
  return static_cast<DrawManager&>(kernel::xd3d::DeviceBase::GetDrawManager());
}

TextureManager& RenderDevice::GetTextureManager() const {
  return static_cast<TextureManager&>(kernel::xd3d::DeviceBase::GetTextureManager());
}

BufferManager& RenderDevice::GetBufferManager() const {
  return static_cast<BufferManager&>(kernel::xd3d::DeviceBase::GetBufferManager());
}

ShaderManager& RenderDevice::GetShaderManager() const {
  return static_cast<ShaderManager&>(kernel::xd3d::DeviceBase::GetShaderManager());
}

QueryManager& RenderDevice::GetQueryManager() const {
  return static_cast<QueryManager&>(kernel::xd3d::DeviceBase::GetQueryManager());
}

PresentManager& RenderDevice::GetPresentManager() const {
  return static_cast<PresentManager&>(kernel::xd3d::DeviceBase::GetPresentManager());
}

void RenderDevice::SetStateManager(std::unique_ptr<StateManager> manager) {
  kernel::xd3d::DeviceBase::SetStateManager(std::move(manager));
}

void RenderDevice::SetDrawManager(std::unique_ptr<DrawManager> manager) {
  kernel::xd3d::DeviceBase::SetDrawManager(std::move(manager));
}

void RenderDevice::SetTextureManager(std::unique_ptr<TextureManager> manager) {
  kernel::xd3d::DeviceBase::SetTextureManager(std::move(manager));
}

void RenderDevice::SetBufferManager(std::unique_ptr<BufferManager> manager) {
  kernel::xd3d::DeviceBase::SetBufferManager(std::move(manager));
}

void RenderDevice::SetShaderManager(std::unique_ptr<ShaderManager> manager) {
  kernel::xd3d::DeviceBase::SetShaderManager(std::move(manager));
}

void RenderDevice::SetQueryManager(std::unique_ptr<QueryManager> manager) {
  kernel::xd3d::DeviceBase::SetQueryManager(std::move(manager));
}

void RenderDevice::SetPresentManager(std::unique_ptr<PresentManager> manager) {
  kernel::xd3d::DeviceBase::SetPresentManager(std::move(manager));
}

void RenderDevice::BeginGPUEvent(std::string_view name) {
  Impl& impl = GetImpl();
  std::lock_guard lock(impl.mutex);
  if (!impl.IsRunning()) {
    return;
  }
  impl.open_events.push_back({.name = std::string(name), .zone = 0});
  Impl::OpenEvent& event = impl.open_events.back();
  if (impl.frames.IsOpen()) {
    if (CommandList* list = impl.frames.GetList()) {
      list->BeginEvent(event.name.c_str());
#ifdef REXGLUE_ENABLE_PROFILING
      event.zone = impl.profile_zones.Begin(std::string_view(event.name));
#endif
    }
  }
}

void RenderDevice::EndGPUEvent() {
  Impl& impl = GetImpl();
  std::lock_guard lock(impl.mutex);
  if (!impl.IsRunning() || impl.open_events.empty()) {
    return;
  }
  if (impl.frames.IsOpen()) {
    if (CommandList* list = impl.frames.GetList()) {
      list->EndEvent();
#ifdef REXGLUE_ENABLE_PROFILING
      impl.profile_zones.End(impl.open_events.back().zone);
#endif
    }
  }
  impl.open_events.pop_back();
}

std::optional<f64> RenderDevice::GetGPUFrameTime() const {
  const f64 milliseconds = GetImpl().frame_timer.GetMilliseconds();
  if (milliseconds == 0.0) {
    return std::nullopt;
  }
  return milliseconds;
}

std::optional<FrameStatistics> RenderDevice::GetFrameStatistics() const {
  const Impl& impl = GetImpl();
  std::lock_guard lock(impl.statistics_mutex);
  return impl.statistics;
}

bool RenderDevice::IsVulkan() const {
  return GetImpl().host.IsVulkan();
}

bool RenderDevice::HasComparisonSampler() const {
  return GetImpl().host.HasComparisonSampler();
}

i32 RenderDevice::InitializeHardwareDevice(
    MappedPtr<const kernel::xd3d::PresentParameters> parameters) {
  if (parameters) {
    GetPresentManager().SetPresentParameters(*parameters);
  }
  // Before the functions of the title, which can create surfaces.
  {
    Impl& impl = GetImpl();
    std::lock_guard lock(impl.mutex);
    if (impl.IsRunning()) {
      GetPresentManager().GetImpl().UpdateFrameSize(false);
    }
  }
  GetImpl().references = 1;
  if (const Result<void> result = InitializeWithoutRing(parameters); !result) {
    REXGPU_ERROR("{}", result.error().message);
    return 0;
  }
  if (HasOriginal("D3DDevice_ReleaseThreadOwnership")) {
    kernel::xd3d::DeviceBase::ReleaseThreadOwnership();
  }
  Impl& impl = GetImpl();
  std::lock_guard lock(impl.mutex);
  if (impl.IsRunning()) {
    // The setup of the title binds its back buffer and depth surface.
    StateManager::Impl& states = GetStateManager().GetImpl();
    states.auto_back_buffer = states.targets[0];
    states.auto_depth = states.depth;
  }
  return 1;
}

void RenderDevice::UninitializeDevice() {
  {
    Impl& impl = GetImpl();
    std::lock_guard lock(impl.mutex);
    if (impl.IsAttached()) {
      StateManager::Impl& states = GetStateManager().GetImpl();
      // Nothing stays bound, so the next setup takes only its own surfaces as the automatic ones.
      for (u32& target : states.targets) {
        states.SetTargetAddress(target, 0);
      }
      states.SetTargetAddress(states.depth, 0);
      impl.ReleaseAutomaticSurface(states.auto_back_buffer);
      impl.ReleaseAutomaticSurface(states.auto_depth);
    }
  }
  // Clears the callbacks before the device address, which the functions of the title read.
  GetPresentManager().SetVerticalBlankCallback(0);
  GetPresentManager().SetSwapCallback(0);
  if (const Result<void> result = SetGlobalDevice(0); !result) {
    REXGPU_ERROR("{}", result.error().message);
  }
  SetDeviceAddress(0);
}

i32 RenderDevice::Reset(MappedPtr<const kernel::xd3d::PresentParameters> parameters) {
  if (parameters) {
    GetPresentManager().SetPresentParameters(*parameters);
  }
  Impl& impl = GetImpl();
  u32 back_buffer = 0;
  u32 depth = 0;
  PixelSize frame;
  {
    std::lock_guard lock(impl.mutex);
    if (!impl.IsRunning()) {
      return 0;
    }
    PresentManager::Impl& present = GetPresentManager().GetImpl();
    present.UpdateFrameSize(false);
    back_buffer = GetStateManager().GetImpl().auto_back_buffer;
    depth = GetStateManager().GetImpl().auto_depth;
    std::lock_guard size_lock(present.frame_size_mutex);
    frame = present.title_size;
  }
  if (parameters) {
    const kernel::xd3d::PresentParameters& values = *parameters;
    TextureManager::Impl& textures = GetTextureManager().GetImpl();
    textures.ResetSurface(back_buffer, values.back_buffer_width, values.back_buffer_height,
                          values.back_buffer_format, values.multisample_type);
    if (values.auto_depth_stencil == 0) {
      std::lock_guard lock(impl.mutex);
      if (impl.IsRunning()) {
        StateManager::Impl& states = GetStateManager().GetImpl();
        if (states.depth == states.auto_depth) {
          states.SetTargetAddress(states.depth, 0);
        }
        impl.ReleaseAutomaticSurface(states.auto_depth);
      }
    } else if (depth != 0) {
      textures.ResetSurface(depth, values.back_buffer_width, values.back_buffer_height,
                            values.auto_depth_stencil_format, values.multisample_type);
    } else {
      const u32 width = values.back_buffer_width;
      const u32 height = values.back_buffer_height;
      const u32 surface = GetTextureManager().CreateSurface(
          width != 0 ? width : frame.width, height != 0 ? height : frame.height,
          values.auto_depth_stencil_format, values.multisample_type, 0);
      if (surface != 0) {
        GetStateManager().SetDepthStencilSurface(surface);
        std::lock_guard lock(impl.mutex);
        if (impl.IsRunning()) {
          GetStateManager().GetImpl().auto_depth = surface;
        }
      }
    }
  }
  std::lock_guard lock(impl.mutex);
  if (impl.IsRunning()) {
    GetStateManager().GetImpl().SetDefaultViewport();
  }
  return 0;
}

void RenderDevice::AcquireThreadOwnership() {}

void RenderDevice::ReleaseThreadOwnership() {}

u32 RenderDevice::AddReference() {
  return GetImpl().references.fetch_add(1) + 1;
}

u32 RenderDevice::ReleaseReference() {
  std::atomic<u32>& references = GetImpl().references;
  u32 count = references.load();
  while (count != 0 && !references.compare_exchange_weak(count, count - 1)) {}
  if (count == 1) {
    UninitializeDevice();
  }
  return count != 0 ? count - 1 : 0;
}

void RenderDevice::BlockUntilIdle() {}

u32 RenderDevice::InsertFence() {
  return GetImpl().fence_count.fetch_add(1, std::memory_order_relaxed) + 1;
}

void RenderDevice::WaitForFence([[maybe_unused]] u32 fence) {}

u32 RenderDevice::IsFencePending([[maybe_unused]] u32 fence) {
  return 0;
}

i32 RenderDevice::SetRingBufferParameters([[maybe_unused]] u32 parameters) {
  return 0;
}

u32 RenderDevice::AllocateRingBuffer([[maybe_unused]] u32 argument1, [[maybe_unused]] u32 argument2,
                                     [[maybe_unused]] u32 argument3) {
  return 0;
}

u32 RenderDevice::KickOff() {
  return RewindRing();
}

u32 RenderDevice::AddCallsToPrimaryBuffer([[maybe_unused]] u32 argument1,
                                          [[maybe_unused]] u32 argument2) {
  return 0;
}

u32 RenderDevice::BlockOnFence([[maybe_unused]] u32 fence, [[maybe_unused]] u32 argument2,
                               [[maybe_unused]] u32 argument3, [[maybe_unused]] u32 argument4) {
  return 0;
}

void RenderDevice::BlockOnSecondaryPosition([[maybe_unused]] u32 argument1,
                                            [[maybe_unused]] u32 argument2) {}

u32 RenderDevice::CheckBlocker([[maybe_unused]] u32 blocker) {
  return 1;
}

u32 RenderDevice::AddResourceReference(u32 resource) {
  Impl& impl = GetImpl();
  std::unique_lock lock(impl.mutex);
  const HostTexture* texture = impl.FindTexture(resource);
  const bool known = (texture != nullptr && !IsTitleHeader(*texture)) ||
                     impl.FindBuffer(resource) || impl.FindShader(resource) ||
                     impl.FindDeclaration(resource);
  if (!known) {
    lock.unlock();
    return kernel::xd3d::DeviceBase::AddResourceReference(resource);
  }
  kernel::xd3d::ResourceHeader* header = HeaderAt(*this, resource);
  const u32 count = header->reference_count + 1;
  header->reference_count = count;
  return count;
}

u32 RenderDevice::ReleaseResource(u32 resource) {
  Impl& impl = GetImpl();
  std::unique_lock lock(impl.mutex);
  HostTexture* texture = impl.FindTexture(resource);
  const bool known = (texture != nullptr && !IsTitleHeader(*texture)) ||
                     impl.FindBuffer(resource) || impl.FindShader(resource) ||
                     impl.FindDeclaration(resource);
  if (!known) {
    lock.unlock();
    return kernel::xd3d::DeviceBase::ReleaseResource(resource);
  }
  kernel::xd3d::ResourceHeader* header = HeaderAt(*this, resource);
  const u32 count = header->reference_count;
  if (count == 0) {
    return 0;
  }
  header->reference_count = count - 1;
  if (count == 1) {
    if (texture != nullptr) {
      GetTextureManager().GetImpl().ReleaseSurface(*texture);
    }
    impl.QueueDestroy(resource);
  }
  return count - 1;
}

void RenderDevice::DestroyResource(u32 resource) {
  Impl& impl = GetImpl();
  std::unique_lock lock(impl.mutex);
  GetTextureManager().GetImpl().CancelLoad(resource);
  HostTexture* texture = impl.FindTexture(resource);
  const bool mirror = texture != nullptr && IsTitleHeader(*texture);
  const bool known = texture != nullptr || impl.FindBuffer(resource) || impl.FindShader(resource) ||
                     impl.FindDeclaration(resource);
  if (known) {
    if (texture != nullptr) {
      GetTextureManager().GetImpl().ReleaseSurface(*texture);
      texture->released |= mirror;
      // SetTexture returns a texture again only while this serial is equal.
      impl.title_header_serial += mirror ? 1 : 0;
    }
    impl.QueueDestroy(resource);
  }
  lock.unlock();
  if (!known || mirror) {
    kernel::xd3d::DeviceBase::DestroyResource(resource);
  }
}

void RenderDevice::UnlockDeviceResource(u32 resource, u32 base_address, u32 mips) {
  Impl& impl = GetImpl();
  std::unique_lock lock(impl.mutex);
  if (HostTexture* texture = impl.FindTexture(resource)) {
    const bool from_title_header = texture->from_title_header;
    if (impl.IsRunning()) {
      GetTextureManager().GetImpl().Unlock(*texture, base_address, mips);
    }
    if (from_title_header) {
      lock.unlock();
      kernel::xd3d::DeviceBase::UnlockDeviceResource(resource, base_address, mips);
    }
    return;
  }
  if (const BufferResource* buffer = impl.FindBuffer(resource)) {
    const bool index = buffer->is_index_buffer;
    lock.unlock();
    if (index) {
      GetBufferManager().UnlockIndexBuffer(resource);
    } else {
      GetBufferManager().UnlockVertexBuffer(resource);
    }
    return;
  }
  if (impl.IsRunning()) {
    GetTextureManager().GetImpl().ReloadSharedTextures(resource);
  }
  lock.unlock();
  kernel::xd3d::DeviceBase::UnlockDeviceResource(resource, base_address, mips);
  GetBufferManager().GetImpl().UploadRendererBuffer(resource);
}

u32 RenderDevice::GetResourceType(u32 resource) {
  Impl& impl = GetImpl();
  if (!HasOriginal("D3DResource_GetType") && impl.IsAttached()) {
    std::lock_guard lock(impl.mutex);
    if (impl.FindTexture(resource) || impl.FindBuffer(resource) || impl.FindShader(resource) ||
        impl.FindDeclaration(resource)) {
      return HeaderAt(*this, resource)->common & kResourceTypeMask;
    }
  }
  return kernel::xd3d::DeviceBase::GetResourceType(resource);
}

Result<void> RenderDevice::OnAttachTitle() {
  Impl& impl = GetImpl();
  if (impl.host.IsLost()) {
    return Err(ErrorCategory::kRuntime, "the graphics device was lost. Restart the program");
  }
  if (!impl.host.IsCreated()) {
    return Err(ErrorCategory::kRuntime,
               "the XD3D renderer did not start. Add rex::gpu-xd3d to SUPPORTED_DRIVERS of the "
               "program");
  }
  for (const std::string_view name : kernel::shim::kXD3DRequiredFunctions) {
    const kernel::xd3d::FunctionID function(
        static_cast<size_t>(kernel::shim::Find(name) - kernel::shim::kRegistry.data()));
    if (!HasOriginal(function) && !IsMissingFromTitle(function)) {
      return Err(ErrorCategory::kRuntime,
                 std::format("the XD3D renderer requires the address of {} in [shim]", name));
    }
  }
  const kernel::xd3d::DeviceLayout& layout = GetLayout();
  const std::pair<const char*, u32> values[] = {{"constants_offset", layout.constants_offset},
                                                {"registers_offset", layout.registers_offset},
                                                {"dirty_masks_offset", layout.dirty_masks_offset}};
  for (const auto& [name, value] : values) {
    if (value == kernel::xd3d::kNoOffset) {
      return Err(ErrorCategory::kRuntime,
                 std::format("the XD3D renderer requires {} in [xd3d]", name));
    }
  }
  if (impl.abandoned) {
    return Err(
        ErrorCategory::kRuntime,
        "the XD3D renderer did not stop when the last title was unloaded. Restart the program");
  }
  REX_TRY(auto heap, kernel::GuestAllocator::Create(GetMemory(), kGuestHeapSize, kGuestHeapPageSize,
                                                    /*physical=*/false, kGuestHeapPageSize, 0,
                                                    kernel::GuestPool::kTitle));
  {
    std::lock_guard lock(impl.mutex);
    impl.heap = std::move(heap);
    impl.aligned_allocations.clear();
    impl.ClearTextures();
    impl.buffers.clear();
    impl.shaders.clear();
    {
      std::unique_lock registry_lock(impl.registry_mutex);
      impl.declarations.clear();
      impl.title_declarations.clear();
    }
    impl.destroy_queue.clear();
    impl.open_events.clear();
    impl.texture_generation.fetch_add(1, std::memory_order_relaxed);
    impl.frames.EnableLists();
    impl.state_manager = &GetStateManager().GetImpl();
    impl.texture_manager = &GetTextureManager().GetImpl();
    impl.buffer_manager = &GetBufferManager().GetImpl();
    impl.shader_manager = &GetShaderManager().GetImpl();
    impl.query_manager = &GetQueryManager().GetImpl();
    impl.title_memory = &GetMemory();
    impl.title_view = &impl.attached_view.emplace(GetMemory().GetView());
#ifdef REXGLUE_ENABLE_PROFILING
    impl.frame_last_lists = {};
    impl.profile_zones.Initialize("XD3D renderer", impl.host);
#endif
    impl.stopped.store(false, std::memory_order_release);
  }
  return Ok();
}

void RenderDevice::OnDetachTitle() {
  Impl& impl = GetImpl();
  impl.stopped.store(true, std::memory_order_release);
  if (impl.abandoned) {
    return;
  }
  std::lock_guard lock(impl.mutex);
  impl.state_manager = nullptr;
  impl.texture_manager = nullptr;
  impl.buffer_manager = nullptr;
  impl.shader_manager = nullptr;
  impl.query_manager = nullptr;
  impl.title_memory = nullptr;
  impl.title_view = nullptr;
  impl.attached_view.reset();
  impl.ClearTextures();
  impl.buffers.clear();
  impl.shaders.clear();
  {
    std::unique_lock registry_lock(impl.registry_mutex);
    impl.declarations.clear();
    impl.title_declarations.clear();
  }
  impl.destroy_queue.clear();
  impl.aligned_allocations.clear();
  impl.open_events.clear();
  impl.references = 0;
#ifdef REXGLUE_ENABLE_PROFILING
  if (!impl.frames.IsOpen() && impl.frames.IsComplete(impl.frames.GetSubmitValue() - 1)) {
    impl.profile_zones.CompleteSubmissions(impl.open_list_number);
  }
  impl.profile_zones.Shutdown();
#endif
  impl.frame_timer.Reset();
  impl.ResetStatistics();
  impl.heap.reset();
  impl.frames.DestroyCompleted();
}

RenderDevice* GetTitleRenderDevice() {
  return dynamic_cast<RenderDevice*>(kernel::xd3d::GetTitleDevice());
}

}  // namespace rex::gpu::xd3d
