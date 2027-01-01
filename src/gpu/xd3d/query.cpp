/**
 * @file        gpu/xd3d/query.cpp
 * @brief       Occlusion, event and timestamp queries
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <functional>
#include <ranges>

#include <NRI.h>

#include <Extensions/NRIWrapperVK.h>

#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/math.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include "gpu/xd3d/device_state.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u32 kQueryCount = 1024;
constexpr u64 kQueryBytes = sizeof(u64);
constexpr u32 kIssueEnd = 1;
constexpr u32 kIssueBegin = 2;
constexpr u32 kQueryTypeOffset = 4;
constexpr u32 kEventType = 8;
constexpr u32 kScreenExtentType = 10;
constexpr u32 kExtentAlignment = 8;
constexpr u32 kLockCountStep = 0x100;

// The data of a screen extent query.
struct ScreenExtent {
  be_u32 min_x;
  be_u32 max_x;
  be_u32 min_y;
  be_u32 max_y;
  be_f32 min_z;
  be_f32 max_z;
};
static_assert(sizeof(ScreenExtent) == 0x18);

// The sample counts of an occlusion query.
struct OcclusionCounts {
  be_u32 depth_passed;
  be_u32 depth_failed;
  be_u32 stencil_failed;
  be_u32 total;
};
static_assert(sizeof(OcclusionCounts) == 0x10);

constexpr u32 kFrameQueryCount = 2 * GPUTimestampRing::kSlotCount;

struct QueryResult {
  u64 samples = 0;
  u32 pending = 0;
};

struct Query {
  std::shared_ptr<QueryResult> result = std::make_shared<QueryResult>();
  bool running = false;
  bool issued = false;
  u64 end_value = 0;  // the submit value of the list that ended the query
  bool screen_extent = false;
  u32 extent_width = 0;
  u32 extent_height = 0;
};

struct HostQuery {
  u32 index = 0;
  f64 title_samples_per_host_sample = 1.0;
  std::vector<std::shared_ptr<QueryResult>> results;
  u64 value = 0;
  bool copied = false;
};

}  // namespace

bool TimestampQueries::Init([[maybe_unused]] HostDevice& host, [[maybe_unused]] u32 query_count,
                            [[maybe_unused]] const char* name) {
#if REX_PLATFORM_MAC
  return false;
#else
  const NRIFunctions& nri = GetNRI();
  const nri::DeviceDesc& info = nri.GetDeviceDesc(host.Get());
  if (!info.features.timestamp || info.other.timestampFrequencyHz == 0) {
    return false;
  }
  nri::QueryPool* pool = nullptr;
  if (nri.CreateQueryPool(host.Get(),
                          {.queryType = nri::QueryType::TIMESTAMP, .capacity = query_count},
                          pool) != nri::Result::SUCCESS) {
    return false;
  }
  host_ = &host;
  pool_.reset(pool);
  nri.SetDebugName(pool, name);
  readback_ = host.CreateBuffer({.size = query_count * sizeof(u64),
                                 .structureStride = {},
                                 .usage = {},
                                 .byteAddress = {},
                                 .shared = {}},
                                nri::MemoryLocation::HOST_READBACK, name);
  if (readback_ != nullptr) {
    mapped_ = static_cast<const u8*>(nri.MapBuffer(*readback_, 0, nri::WHOLE_SIZE));
  }
  if (mapped_ == nullptr) {
    Shutdown();
    return false;
  }
  ns_per_tick_ = 1.0e9 / static_cast<f64>(info.other.timestampFrequencyHz);
  return true;
#endif
}

void TimestampQueries::Shutdown() {
  if (host_ != nullptr && host_->IsLost()) {
    Abandon(readback_);
    Abandon(pool_);
  }
  readback_.reset();
  pool_.reset();
  mapped_ = nullptr;
  host_ = nullptr;
}

void TimestampQueries::Reset(CommandList& list, u32 first, u32 count) const {
  list.ResetQueries(*pool_, first, count);
}

void TimestampQueries::Write(CommandList& list, u32 query) const {
  list.EndQuery(*pool_, query);
}

void TimestampQueries::Copy(CommandList& list, u32 first, u32 count) const {
  list.CopyQueries(*pool_, first, count, {readback_.get(), first * sizeof(u64)});
}

bool TimestampQueries::Read(u32 first, std::span<u64> ticks) const {
  if (mapped_ == nullptr || host_->IsLost()) {
    return false;
  }
  std::memcpy(ticks.data(), mapped_ + first * sizeof(u64), ticks.size_bytes());
  return true;
}

f64 GPUFrameTimer::GetMilliseconds() {
  requested_.store(true, std::memory_order_relaxed);
  return milliseconds_.load(std::memory_order_relaxed);
}

void GPUFrameTimer::BeginList(HostDevice& host, CommandList& list, u64 list_number) {
  if (!requested_.load(std::memory_order_relaxed) || unavailable_) {
    return;
  }
  if (!queries_.IsCreated()) {
    if (!queries_.Init(host, kFrameQueryCount, "frame timestamps")) {
      unavailable_ = true;
      REXGPU_WARN("GPU timestamps are not available, the GPU frame time stays at 0");
      return;
    }
    ring_.Configure(64, queries_.GetNsPerTick());
    frames_[frame_index_].incomplete = true;
  }
  const u32 slot = ring_.BeginSubmission(list_number);
  if (slot == GPUTimestampRing::kNoSlot) {
    frames_[frame_index_].incomplete = true;
    return;
  }
  queries_.Reset(list, 2 * slot, 2);
  queries_.Write(list, 2 * slot);
  frames_[frame_index_].lists.push_back(list_number);
}

void GPUFrameTimer::EndList(CommandList& list, u64 list_number) {
  const u32 slot = ring_.SlotOf(list_number);
  if (slot == GPUTimestampRing::kNoSlot) {
    return;
  }
  list.UnbindTargets();
  list.ClosePassAndFlushBarriers();
  queries_.Write(list, 2 * slot + 1);
  queries_.Copy(list, 2 * slot, 2);
}

void GPUFrameTimer::Drop(u64 list_number) {
  if (ring_.SlotOf(list_number) == GPUTimestampRing::kNoSlot) {
    return;
  }
  ring_.Drop(list_number);
  Frame& frame = frames_[frame_index_];
  std::erase(frame.lists, list_number);
  frame.incomplete = true;
}

void GPUFrameTimer::AdvanceFrame() {
  frame_index_ = (frame_index_ + 1) % kFrameCount;
  Frame& frame = frames_[frame_index_];
  for (const u64 list_number : frame.lists) {
    const u32 slot = ring_.SlotOf(list_number);
    std::array<u64, 2> ticks{};
    if (slot != GPUTimestampRing::kNoSlot && queries_.Read(2 * slot, ticks)) {
      ring_.Complete(list_number, ticks[0], ticks[1]);
    } else {
      ring_.Drop(list_number);
    }
  }
  const GPUTimestampRing::Totals totals = ring_.TakeTotals();
  if (!frame.incomplete && !frame.lists.empty() && totals.timed == frame.lists.size()) {
    milliseconds_.store(totals.busy_ns / 1.0e6, std::memory_order_relaxed);
  }
  frame = {};
}

void GPUFrameTimer::Reset() {
  queries_.Shutdown();
  ring_ = {};
  frames_ = {};
  frame_index_ = 0;
  unavailable_ = false;
  milliseconds_.store(0.0, std::memory_order_relaxed);
}

#ifdef REXGLUE_ENABLE_PROFILING
bool ProfileTimestamps::Initialize(u32 query_count, HostDevice& host) {
  host_ = &host;
  return queries_.Init(host, query_count, "profiler timestamps");
}

tracy::GpuContextType ProfileTimestamps::GetContextType() const {
  return host_->IsVulkan() ? tracy::GpuContextType::Vulkan : tracy::GpuContextType::Direct3D12;
}

std::optional<u64> ProfileTimestamps::ReadClock() const {
  const NRIFunctions& nri = GetNRI();
  if (!nri.GetDeviceDesc(host_->Get()).features.calibratedTimestamps) {
    return std::nullopt;
  }
  u64 gpu_ticks = 0;
  u64 cpu_ticks = 0;
  nri.GetCalibratedTimestamps(host_->GetQueue(), gpu_ticks, cpu_ticks);
  if (gpu_ticks == 0) {
    return std::nullopt;
  }
  return gpu_ticks;
}
#endif

namespace {

/** The occlusion queries of the host. NRI starts Vulkan queries without an exact sample count. */
class OcclusionQueries : public NonCopyable {
 public:
  OcclusionQueries() = default;
  ~OcclusionQueries() {
    if (vulkan_pool_ != VK_NULL_HANDLE) {
      destroy_pool_(vulkan_device_, vulkan_pool_, nullptr);
    }
  }

  bool Init(HostDevice& host) {
    if (host.IsVulkan()) {
      return InitVulkan(host);
    }
    pool_ = host.CreateQueryPool({.queryType = nri::QueryType::OCCLUSION, .capacity = kQueryCount},
                                 kName);
    return pool_ != nullptr;
  }

  void Begin(CommandList& list, u32 index) const {
    list.ResetQueries(*pool_, index, 1);
    if (vulkan_pool_ == VK_NULL_HANDLE) {
      list.BeginQuery(*pool_, index);
      return;
    }
    list.BeginNativeQuery(&BeginVulkanQuery, this, index);
  }

  void End(CommandList& list, u32 index) const { list.EndQuery(*pool_, index); }

  void Copy(CommandList& list, u32 first, u32 count, const BufferRef& destination) const {
    list.CopyQueries(*pool_, first, count, destination);
  }

 private:
  static constexpr const char* kName = "occlusion queries";

  static void BeginVulkanQuery(const void* context, nri::CommandBuffer& buffer, u32 index) {
    const auto& queries = *static_cast<const OcclusionQueries*>(context);
    queries.begin_query_(
        static_cast<VkCommandBuffer>(GetNRI().GetCommandBufferNativeObject(&buffer)),
        queries.vulkan_pool_, index, queries.control_);
  }

  bool InitVulkan(HostDevice& host) {
    const NRIFunctions& nri = GetNRI();
    nri::Device& device = host.Get();
    nri::WrapperVKInterface wrapper{};
    if (nri::nriGetInterface(device, NRI_INTERFACE(nri::WrapperVKInterface), &wrapper) !=
        nri::Result::SUCCESS) {
      return false;
    }
    const auto instance_proc =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(wrapper.GetInstanceProcAddrVK(device));
    const auto device_proc =
        reinterpret_cast<PFN_vkGetDeviceProcAddr>(wrapper.GetDeviceProcAddrVK(device));
    vulkan_device_ = static_cast<VkDevice>(nri.GetDeviceNativeObject(&device));
    const auto get_features = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures>(instance_proc(
        static_cast<VkInstance>(wrapper.GetInstanceVK(device)), "vkGetPhysicalDeviceFeatures"));
    const auto create_pool =
        reinterpret_cast<PFN_vkCreateQueryPool>(device_proc(vulkan_device_, "vkCreateQueryPool"));
    destroy_pool_ =
        reinterpret_cast<PFN_vkDestroyQueryPool>(device_proc(vulkan_device_, "vkDestroyQueryPool"));
    begin_query_ =
        reinterpret_cast<PFN_vkCmdBeginQuery>(device_proc(vulkan_device_, "vkCmdBeginQuery"));
    if (get_features == nullptr || create_pool == nullptr || destroy_pool_ == nullptr ||
        begin_query_ == nullptr) {
      return false;
    }

    VkPhysicalDeviceFeatures features{};
    get_features(static_cast<VkPhysicalDevice>(wrapper.GetPhysicalDeviceVK(device)), &features);
    if (features.occlusionQueryPrecise != VK_FALSE) {
      control_ = VK_QUERY_CONTROL_PRECISE_BIT;
    } else {
      REXGPU_WARN(
          "The Vulkan device has no exact occlusion counts, a visible query can return any "
          "count above 0");
    }

    VkQueryPoolCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
    info.queryType = VK_QUERY_TYPE_OCCLUSION;
    info.queryCount = kQueryCount;
    if (create_pool(vulkan_device_, &info, nullptr, &vulkan_pool_) != VK_SUCCESS) {
      vulkan_pool_ = VK_NULL_HANDLE;
      return false;
    }
    nri::QueryPoolVKDesc desc{};
    desc.vkQueryPool = reinterpret_cast<VKNonDispatchableHandle>(vulkan_pool_);
    desc.vkQueryType = VK_QUERY_TYPE_OCCLUSION;
    nri::QueryPool* pool = nullptr;
    if (wrapper.CreateQueryPoolVK(device, desc, pool) != nri::Result::SUCCESS) {
      return false;
    }
    pool_.reset(pool);
    nri.SetDebugName(pool, kName);
    return true;
  }

  VkDevice vulkan_device_ = VK_NULL_HANDLE;
  VkQueryPool vulkan_pool_ = VK_NULL_HANDLE;
  VkQueryControlFlags control_ = 0;
  PFN_vkDestroyQueryPool destroy_pool_ = nullptr;
  PFN_vkCmdBeginQuery begin_query_ = nullptr;
  NRIPtr<nri::QueryPool> pool_;
};

}  // namespace

// The draws between two calls of D3DOcclusionQueryBatch_Issue.
struct QuerySlot {
  std::shared_ptr<Query> passed = std::make_shared<Query>();
  std::shared_ptr<Query> covered = std::make_shared<Query>();
};

struct QueryManagerData {
  OcclusionQueries host_queries;
  NRIPtr<nri::Buffer> readback;
  const u8* mapped = nullptr;
  std::unordered_map<u32, std::shared_ptr<Query>> queries;
  std::vector<std::shared_ptr<Query>> running_queries;
  std::vector<std::shared_ptr<Query>> suspended_queries;    // during a covered draw
  std::unordered_map<u32, std::vector<QuerySlot>> batches;  // the closed slots and the open one
  std::optional<QuerySlot> open_slot;
  std::optional<HostQuery> open_query;
  std::deque<HostQuery> closed_queries;
  u32 next = 0;
};

void DataDeleter::operator()(QueryManagerData* manager_data) const {
  delete manager_data;
}

DataPtr<QueryManagerData> CreateQueryManagerData() {
  return DataPtr<QueryManagerData>(new QueryManagerData());
}

struct OcclusionQuery::Impl {
  std::function<void(bool begin)> issue;
  std::function<std::optional<u64>()> result;
};

OcclusionQuery::OcclusionQuery(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

OcclusionQuery::~OcclusionQuery() {
  impl_->issue(false);
}

void OcclusionQuery::Begin() {
  impl_->issue(true);
}

void OcclusionQuery::End() {
  impl_->issue(false);
}

std::optional<u64> OcclusionQuery::GetResult() const {
  return impl_->result();
}

namespace {

template <typename Device>
void CollectResults(QueryManagerData& manager_data, Device& device) {
  while (!manager_data.closed_queries.empty()) {
    const HostQuery& host_query = manager_data.closed_queries.front();
    if (host_query.value == 0 || !device.frames.IsComplete(host_query.value)) {
      return;
    }
    u64 samples = 0;
    std::memcpy(&samples, manager_data.mapped + host_query.index * kQueryBytes, sizeof(samples));
    const u64 title_samples =
        std::max<u64>(static_cast<u64>(std::llround(static_cast<f64>(samples) *
                                                    host_query.title_samples_per_host_sample)),
                      samples != 0 ? 1 : 0);
    for (const auto& result : host_query.results) {
      result->samples += title_samples;
      --result->pending;
    }
    manager_data.closed_queries.pop_front();
  }
}

void EndHostQuery(QueryManagerData& manager_data, CommandList& list) {
  if (!manager_data.open_query) {
    return;
  }
  list.ClosePassAndFlushBarriers();
  manager_data.host_queries.End(list, manager_data.open_query->index);
  manager_data.closed_queries.push_back(std::move(*manager_data.open_query));
  manager_data.open_query.reset();
}

template <typename Device, typename States>
void BeginHostQuery(QueryManagerData& manager_data, Device& device, const States& states,
                    CommandList& list) {
  if (manager_data.open_query || manager_data.running_queries.empty() ||
      manager_data.mapped == nullptr) {
    return;
  }
  CollectResults(manager_data, device);
  if (manager_data.closed_queries.size() >= kQueryCount) {
    REXGPU_WARN_FIRST(1, "all occlusion queries of the host are in flight, samples are lost");
    return;
  }
  HostQuery host_query;
  host_query.index = manager_data.next;
  manager_data.next = (manager_data.next + 1) % kQueryCount;
  const HostTexture* target = states.FindMainTarget();
  if (target != nullptr) {
    const f64 host_samples = static_cast<f64>(target->scale_x) * target->scale_y *
                             std::max(target->info.sample_count, 1u);
    host_query.title_samples_per_host_sample =
        static_cast<f64>(std::max(target->title_sample_count, 1u)) / host_samples;
  }
  for (const auto& query : manager_data.running_queries) {
    ++query->result->pending;
    host_query.results.push_back(query->result);
  }
  manager_data.host_queries.Begin(list, host_query.index);
  manager_data.open_query = std::move(host_query);
}

template <typename Device, typename States>
void IssueQuery(QueryManagerData& manager_data, Device& device, const States& states,
                const std::shared_ptr<Query>& query, bool begin) {
  if (!begin && !query->running) {
    return;
  }
  CommandList* list = device.GetCommandList();
  if (list == nullptr) {
    return;
  }
  EndHostQuery(manager_data, *list);
  if (query->running) {
    std::erase(manager_data.running_queries, query);
    query->running = false;
  }
  if (begin) {
    query->result = std::make_shared<QueryResult>();
    query->running = true;
    query->issued = true;
    manager_data.running_queries.push_back(query);
  }
  BeginHostQuery(manager_data, device, states, *list);
}

// Returns 0 for a query that the title cannot read.
u32 GetQueryType(const kernel::MemoryView& memory, u32 query) {
  const auto* type = memory.TryTranslateVirtual<const be_u32*>(query + kQueryTypeOffset);
  return type != nullptr ? u32{*type} : 0;
}

template <typename Device>
void SetEndValue(Query& query, const Device& device) {
  query.end_value =
      device.frames.IsOpen() ? device.frames.GetSubmitValue() : device.frames.GetSubmitValue() - 1;
}

// Returns true for a finished query. Submits the open list when it ends the query.
template <typename Device>
bool PollQuery(const Query& query, Device& device, bool event) {
  const bool finished = event ? device.frames.IsComplete(query.end_value)
                              : !query.running && query.result->pending == 0;
  if (!finished && device.frames.IsOpen() && query.end_value == device.frames.GetSubmitValue()) {
    device.SubmitList();
  }
  return finished;
}

// The host does not report the bounds of the draws. The extent is the target of the query.
void ExtendToTarget(Query& query, const HostTexture* target) {
  if (target != nullptr) {
    query.extent_width = std::max(query.extent_width, target->title_width);
    query.extent_height = std::max(query.extent_height, target->title_height);
  }
}

}  // namespace

void QueryManager::Impl::ResumeQueries(CommandList& list) const {
  if (queries == nullptr) {
    return;
  }
  RenderDevice& device = owner.GetRenderDevice();
  BeginHostQuery(*queries, device.GetImpl(), device.GetStateManager().GetImpl(), list);
}

void QueryManager::Impl::SuspendQueries(CommandList& list) const {
  if (queries != nullptr) {
    EndHostQuery(*queries, list);
  }
}

bool QueryManager::Impl::HasOpenSlot() const {
  return queries != nullptr && queries->open_slot.has_value();
}

void QueryManager::Impl::BeginCoveredDraw(CommandList& list) const {
  const std::optional<QuerySlot>& slot = queries->open_slot;
  if (!slot) {
    return;
  }
  EndHostQuery(*queries, list);
  queries->suspended_queries = std::exchange(queries->running_queries, {slot->covered});
  ResumeQueries(list);
}

void QueryManager::Impl::EndCoveredDraw(CommandList& list) const {
  EndHostQuery(*queries, list);
  queries->running_queries = std::exchange(queries->suspended_queries, {});
  ResumeQueries(list);
}

void QueryManager::Impl::CloseSlot() const {
  if (queries == nullptr) {
    return;
  }
  std::optional<QuerySlot>& slot = queries->open_slot;
  if (!slot) {
    return;
  }
  const std::shared_ptr<Query> passed = slot->passed;
  slot.reset();
  RenderDevice& device = owner.GetRenderDevice();
  device.GetDrawManager().GetImpl().query_slot_open = false;
  IssueQuery(*queries, device.GetImpl(), device.GetStateManager().GetImpl(), passed, false);
}

bool QueryManager::Impl::HasRunningQueries() const {
  return queries != nullptr && !queries->running_queries.empty();
}

void QueryManager::Impl::OnListClosing(CommandList& list) const {
  if (queries == nullptr) {
    return;
  }
  EndHostQuery(*queries, list);
  for (HostQuery& host_query : queries->closed_queries) {
    if (!host_query.copied) {
      queries->host_queries.Copy(list, host_query.index, 1,
                                 {queries->readback.get(), host_query.index * kQueryBytes});
      host_query.copied = true;
    }
  }
}

void QueryManager::Impl::OnSubmitted(u64 value) const {
  if (queries == nullptr) {
    return;
  }
  for (HostQuery& host_query : queries->closed_queries) {
    if (host_query.value != 0) {
      continue;
    }
    if (value != 0) {
      host_query.value = value;
      continue;
    }
    for (const auto& result : host_query.results) {
      --result->pending;
    }
    host_query.results.clear();
    host_query.value = 1;
  }
}

QueryManager::Impl::Impl(QueryManager& owner) : owner(owner), queries(CreateQueryManagerData()) {}

QueryManager::QueryManager(RenderDevice& device)
    : kernel::xd3d::QueryManagerBase(device), impl_(std::make_unique<Impl>(*this)) {}

QueryManager::~QueryManager() = default;

std::unique_ptr<OcclusionQuery> QueryManager::CreateOcclusionQuery() {
  {
    RenderDevice::Impl& device = GetRenderDevice().GetImpl();
    std::lock_guard lock(device.mutex);
    if (!device.IsRunning()) {
      return nullptr;
    }
  }
  auto query = std::make_shared<Query>();
  auto state = std::make_unique<OcclusionQuery::Impl>();
  state->issue = [this, query](bool begin) {
    RenderDevice& render_device = GetRenderDevice();
    RenderDevice::Impl& device = render_device.GetImpl();
    // After a failed stop, a thread of the title holds the mutex forever.
    if (!device.IsAttached()) {
      return;
    }
    std::lock_guard lock(device.mutex);
    Impl& self = GetImpl();
    if (device.IsRunning() && self.queries != nullptr) {
      IssueQuery(*self.queries, device, render_device.GetStateManager().GetImpl(), query, begin);
    }
  };
  state->result = [this, query]() -> std::optional<u64> {
    RenderDevice::Impl& device = GetRenderDevice().GetImpl();
    if (!device.IsAttached()) {
      return std::nullopt;
    }
    std::lock_guard lock(device.mutex);
    Impl& self = GetImpl();
    if (!device.IsRunning() || self.queries == nullptr) {
      return std::nullopt;
    }
    CollectResults(*self.queries, device);
    if (!query->issued || query->running || query->result->pending != 0) {
      return std::nullopt;
    }
    return query->result->samples;
  };
  return std::unique_ptr<OcclusionQuery>(new OcclusionQuery(std::move(state)));
}

i32 QueryManager::Issue(u32 query, u32 flags) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsRunning() || impl.queries == nullptr || query == 0) {
    return 0;
  }
  const auto& states = render_device.GetStateManager().GetImpl();
  const u32 type = GetQueryType(render_device.GetMemory().GetView(), query);
  std::shared_ptr<Query>& entry = impl.queries->queries[query];
  if (entry == nullptr) {
    entry = std::make_shared<Query>();
  }
  if (type == kEventType) {
    if ((flags & (kIssueBegin | kIssueEnd)) == kIssueEnd) {
      entry->issued = true;
      SetEndValue(*entry, device);
    }
    return 0;
  }
  if ((flags & kIssueBegin) != 0) {
    entry->screen_extent = type == kScreenExtentType;
    entry->extent_width = 0;
    entry->extent_height = 0;
  }
  if (entry->screen_extent) {
    REXGPU_WARN_FIRST(1, "A screen extent query returns the size of the render target");
    ExtendToTarget(*entry, states.FindMainTarget());
  }
  if ((flags & kIssueBegin) != 0) {
    IssueQuery(*impl.queries, device, states, entry, true);
  } else if ((flags & kIssueEnd) != 0) {
    IssueQuery(*impl.queries, device, states, entry, false);
    SetEndValue(*entry, device);
  }
  return 0;
}

i32 QueryManager::GetData(u32 query, u32 data, u32 size, [[maybe_unused]] u32 flags) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsAttached() || impl.queries == nullptr || query == 0) {
    return 0;
  }
  QueryManagerData& manager_data = *impl.queries;
  const kernel::MemoryView view = render_device.GetMemory().GetView();
  const u32 type = GetQueryType(view, query);
  const bool lost = device.host.IsLost();
  const auto write = [&view, data](const auto& value) {
    if (data != 0) {
      std::memcpy(view.TranslateVirtual<u8*>(data), &value, sizeof(value));
    }
  };

  if (type == kEventType) {
    std::shared_ptr<Query>& entry = manager_data.queries[query];
    if (entry == nullptr) {
      entry = std::make_shared<Query>();
    }
    if (!entry->issued) {
      // The title library ends an event query when it creates the query.
      entry->issued = true;
      SetEndValue(*entry, device);
    }
    write(be_u32(1));
    return lost || PollQuery(*entry, device, true) ? 0 : 1;
  }

  const auto found = manager_data.queries.find(query);
  const Query* entry =
      found != manager_data.queries.end() && found->second->issued ? found->second.get() : nullptr;
  if (!lost) {
    CollectResults(manager_data, device);
  }
  const bool finished = lost || entry == nullptr || PollQuery(*entry, device, false);
  const u64 samples = !lost && finished && entry != nullptr ? entry->result->samples : 0;

  if (type == kScreenExtentType) {
    if (finished && size >= sizeof(ScreenExtent)) {
      ScreenExtent extent{};
      if (samples != 0) {
        extent.max_x = rex::AlignUp(entry->extent_width, kExtentAlignment);
        extent.max_y = rex::AlignUp(entry->extent_height, kExtentAlignment);
        extent.max_z = 1.0f;
      }
      write(extent);
    }
    return finished ? 0 : 1;
  }

  OcclusionCounts counts{};
  if (!finished) {
    counts.depth_passed = 1;
    counts.total = 1;
  } else {
    counts.depth_passed = lost ? 1 : static_cast<u32>(std::min<u64>(samples, UINT32_MAX));
  }
  if (size >= sizeof(OcclusionCounts) && !lost) {
    write(counts);
  } else {
    write(counts.depth_passed);
  }
  return finished ? 0 : 1;
}

u32 QueryManager::Release(u32 query) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  Impl& impl = GetImpl();
  std::lock_guard release_lock(impl.release_mutex);
  // Another thread can get a new query at this address as soon as the title frees this one.
  std::shared_ptr<Query> released;
  {
    std::lock_guard lock(device.mutex);
    if (impl.queries != nullptr) {
      if (auto entry = impl.queries->queries.extract(query)) {
        released = std::move(entry.mapped());
      }
    }
  }
  const u32 references = kernel::xd3d::QueryManagerBase::Release(query);
  if (released == nullptr) {
    return references;
  }
  std::lock_guard lock(device.mutex);
  if (impl.queries == nullptr ||
      (references != 0 && impl.queries->queries.try_emplace(query, released).second)) {
    return references;
  }
  // A freed or replaced query must stop counting.
  if (device.IsRunning()) {
    IssueQuery(*impl.queries, device, render_device.GetStateManager().GetImpl(), released, false);
  }
  return references;
}

u32 QueryManager::IssueBatch(u32 batch) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  auto* const header = render_device.GetMemory()
                           .GetView()
                           .TryTranslateVirtual<kernel::xd3d::OcclusionQueryBatchHeader*>(batch);
  if (header == nullptr || batch == 0) {
    return 0;
  }
  const u32 issued = header->issued_count;
  header->issued_count = issued + 1;
  if (impl.queries == nullptr) {
    return issued;
  }
  std::vector<QuerySlot>& slots = impl.queries->batches[batch];
  slots.resize(std::min<size_t>(slots.size(), issued));
  if (!device.IsRunning()) {
    return issued;
  }
  impl.CloseSlot();
  if (issued >= header->slot_count) {
    return issued;
  }
  // The first issue only begins the first slot.
  if (issued + 1 < header->slot_count) {
    slots.resize(issued);
    const QuerySlot& slot = slots.emplace_back();
    IssueQuery(*impl.queries, device, render_device.GetStateManager().GetImpl(), slot.passed, true);
    impl.queries->open_slot = slot;
    render_device.GetDrawManager().GetImpl().query_slot_open = true;
  }
  header->next_slot = header->next_slot + header->slot_size;
  return issued;
}

u32 QueryManager::LockBatch(u32 batch) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  const kernel::MemoryView view = render_device.GetMemory().GetView();
  auto* const header = view.TryTranslateVirtual<kernel::xd3d::OcclusionQueryBatchHeader*>(batch);
  if (header == nullptr || batch == 0) {
    return 0;
  }
  be_u32& common = header->resource.common;
  u32 current = common.Load(std::memory_order_relaxed);
  while (!common.CompareExchange(current, current + kLockCountStep, std::memory_order_acq_rel)) {}
  const u32 counts_address = header->uncached_counts;
  if (!device.IsAttached() || impl.queries == nullptr) {
    return counts_address;
  }
  QueryManagerData& manager_data = *impl.queries;
  const u32 issued = std::min(u32{header->issued_count}, u32{header->slot_count});
  std::vector<QuerySlot>& slots = manager_data.batches[batch];
  const auto is_finished = [&slots, issued] {
    return std::ranges::all_of(
        slots | std::views::take(issued == 0 ? 0 : issued - 1), [](const QuerySlot& slot) {
          return slot.passed->result->pending == 0 && slot.covered->result->pending == 0;
        });
  };
  if (device.IsRunning()) {
    impl.CloseSlot();
    CollectResults(manager_data, device);
    if (!is_finished()) {
      if (device.frames.IsOpen()) {
        device.SubmitList();
      }
      device.frames.WaitIdle();
      CollectResults(manager_data, device);
    }
  }
  const bool finished = device.IsRunning() && is_finished();
  kernel::xd3d::OcclusionQueryCounts counts{};
  for (u32 i = 0; i < issued; ++i) {
    if (finished && i != 0 && i <= slots.size()) {
      const u64 passed = slots[i - 1].passed->result->samples;
      counts.passed[0] += static_cast<u32>(passed);
      counts.total[0] += static_cast<u32>(std::max(passed, slots[i - 1].covered->result->samples));
    }
    auto* const memory = view.TryTranslateVirtual<u8*>(header->counts + i * header->slot_size);
    if (memory == nullptr) {
      return counts_address;
    }
    // The first tile has the counts of the whole target.
    std::memset(memory, 0, header->slot_size);
    std::memcpy(memory, &counts, std::min<size_t>(sizeof(counts), header->slot_size));
  }
  return counts_address;
}

void QueryManager::SetScreenExtentMode([[maybe_unused]] u32 mode) {}

Result<void> QueryManager::OnAttachTitle() {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  impl.queries = CreateQueryManagerData();
  QueryManagerData& manager_data = *impl.queries;
  const bool created = manager_data.host_queries.Init(device.host);
  manager_data.readback =
      device.host.CreateBuffer({.size = kQueryCount * kQueryBytes,
                                .structureStride = {},
                                .usage = {},
                                .byteAddress = {},
                                .shared = {}},
                               nri::MemoryLocation::HOST_READBACK, "occlusion results");
  if (!created || manager_data.readback == nullptr) {
    return Err(ErrorCategory::kRuntime, "creating the occlusion queries failed");
  }
  manager_data.mapped =
      static_cast<const u8*>(GetNRI().MapBuffer(*manager_data.readback, 0, nri::WHOLE_SIZE));
  if (manager_data.mapped == nullptr) {
    return Err(ErrorCategory::kRuntime, "mapping the occlusion results failed");
  }
  return Ok();
}

void QueryManager::OnDetachTitle() {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  if (device.abandoned) {
    return;
  }
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (impl.queries == nullptr) {
    return;
  }
  QueryManagerData& manager_data = *impl.queries;
  manager_data.queries.clear();
  manager_data.running_queries.clear();
  manager_data.suspended_queries.clear();
  manager_data.batches.clear();
  manager_data.open_slot.reset();
  GetRenderDevice().GetDrawManager().GetImpl().query_slot_open = false;
  manager_data.open_query.reset();
  manager_data.closed_queries.clear();
}

}  // namespace rex::gpu::xd3d
