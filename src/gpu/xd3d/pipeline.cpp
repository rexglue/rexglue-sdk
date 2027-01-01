/**
 * @file        gpu/xd3d/pipeline.cpp
 * @brief       Pipeline keys, the pipeline cache, its workers and its files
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
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <system_error>
#include <thread>
#include <utility>

#include <rex/hash.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/log_category.h>
#include <rex/path_settings.h>
#include <rex/platform.h>
#include <rex/platform/file.h>
#include <rex/platform/perf.h>
#include <rex/platform/thread.h>

#if REX_PLATFORM_WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef OpenEvent
#endif

#include "gpu/xd3d/device_state.h"
#include "xenos/raster_state.h"

namespace rex::gpu::xd3d {

namespace {

constexpr u32 kPipelineListMagic = 0x4C504452;
constexpr u32 kMaxUnusedRuns = 64;
constexpr u64 kQueuedPipeline = u64{1} << 32;  // in pipeline_progress
constexpr auto kSaveInterval = std::chrono::seconds(10);
constexpr std::chrono::seconds kFirstRetryDelay{1};
constexpr std::chrono::seconds kLastRetryDelay{64};
constexpr const char* kVulkanCacheFile = "vulkan_pipeline_cache.bin";

struct PipelineListHeader {
  u32 magic;
  u32 version;
  u32 key_size;
  u32 declaration_count;
  u64 layout_hash;
  u32 key_count;
  u32 run;  // raised by each start that reads the list
};

REX_PACKED_STRUCT(PipelineListKey, {
  PipelineKey key;
  u32 last_run = 0;  // the last run in which a draw used the pipeline
});
static_assert(sizeof(PipelineListKey) == sizeof(PipelineKey) + sizeof(u32));

struct PipelineListDeclaration {
  u64 hash;
  std::array<u32, kVertexInputCount> types;
  std::array<VertexInputLocation, kVertexInputCount> sources;
};
static_assert(std::is_trivially_copyable_v<PipelineListDeclaration>);

enum class BuildState : u8 { kUnbuilt, kQueued, kBuilding, kBuilt };

struct PipelineEntry {
  BuildState state = BuildState::kUnbuilt;
  bool requested = false;  // in requested_keys
  bool prepared = false;   // in prepared_keys
  bool listed = false;     // in the pipeline list file
  bool used = false;       // by a draw of this run
  u32 last_run = 0;        // as in PipelineListKey
  bool pending = false;    // in the total of pipeline_progress and not in its built count
  bool shader_changed = false;
  bool awaited = false;
  u32 worker = 0;
  std::chrono::seconds retry_delay{0};
  std::chrono::steady_clock::time_point retry_time;
  NRIPtr<nri::Pipeline> pipeline;
};

using PipelineMap = std::unordered_map<PipelineKey, PipelineEntry, rex::XXHasher<PipelineKey>>;

}  // namespace

struct PipelineData {
  // Guards the members from entries to last_save.
  std::mutex mutex;
  std::condition_variable_any wake;
  std::condition_variable_any save_wake;
  std::condition_variable built;
  PipelineMap entries;
  std::vector<PipelineMap::value_type*> ordered_entries;  // in the order of first use
  // The workers empty requested_keys first, then prepared_keys, then saved_keys.
  std::deque<PipelineKey> requested_keys;
  std::deque<PipelineKey> prepared_keys;
  std::deque<PipelineKey> saved_keys;
  std::vector<NRIPtr<nri::Pipeline>> replaced_pipelines;
  bool running = false;
  bool list_dirty = false;
  bool cache_dirty = false;
  bool save_requested = false;
  u32 run = 1;  // as in PipelineListHeader
  std::chrono::steady_clock::time_point last_save;

  NRIPtr<nri::PipelineCache> cache;
  u64 cache_size = 0;  // the size of the cache data in the file
  std::filesystem::path folder;
  u32 title_id = 0;
  u64 layout_hash = 0;
  // The last members, to join the threads before the members they read are destroyed.
  std::vector<std::jthread> workers;
  std::jthread file_thread;
};

void DataDeleter::operator()(PipelineData* manager_data) const {
  delete manager_data;
}

DataPtr<PipelineData> CreatePipelineData() {
  return DataPtr<PipelineData>(new PipelineData());
}

u64 GetGeometryShaderHash(nri::Topology topology, bool rectangle_list, bool clip_planes) {
  if (rectangle_list) {
    return xenos::kRectangleGeometryShaderHash;
  }
  switch (topology) {
    case nri::Topology::POINT_LIST:
      return clip_planes ? xenos::kClipPlanePointGeometryShaderHash
                         : xenos::kPointGeometryShaderHash;
    case nri::Topology::LINE_LIST:
    case nri::Topology::LINE_STRIP:
      return clip_planes ? xenos::kClipPlaneLineGeometryShaderHash : 0;
    default:
      return clip_planes ? xenos::kClipPlaneGeometryShaderHash : 0;
  }
}

namespace {

u32 GetWorkerCount() {
  const u32 processors = rex::platform::GetLogicalProcessorCount();
  const u32 count = processors * 2 / 3;
  return std::max(processors > 5 ? std::min(count, processors - 3) : count, 2u);
}

// 0 for a pipeline without a geometry shader.
u64 GetGeometryShader(const PipelineKey& key) {
  return GetGeometryShaderHash(key.topology, key.rectangle_list, key.clip_planes);
}

std::string GetPipelineName(const PipelineKey& key) {
  return std::format("{:016X} {:016X}", u64{key.vertex_shader_hash}, u64{key.pixel_shader_hash});
}

f64 GetMillisecondsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
}

std::filesystem::path GetPipelineListPath(const PipelineData& manager_data) {
  return manager_data.folder / std::format("{:08X}_pipelines.bin", manager_data.title_id);
}

template <typename Shaders>
NRIPtr<nri::Pipeline> BuildPipeline(HostDevice& host, Shaders& shaders,
                                    const PipelineData& manager_data, const PipelineKey& key) {
  const std::shared_ptr<const VertexDeclarationResource> declaration =
      shaders.GetDeclaration(key.declaration);
  if (declaration == nullptr) {
    return nullptr;
  }
  std::array<nri::ShaderDesc, 3> stages{};
  u32 stage_count = 0;
  // The functions of a Metal library that shadergen names by default.
  const bool metal = host.IsMetal();
  const bool points = key.topology == nri::Topology::POINT_LIST;
  const auto add_stage = [&](nri::StageBits stage, std::span<const u8> bytes) {
    const char* entry = "main";
    if (metal) {
      entry = stage == nri::StageBits::VERTEX_SHADER && points ? "shaderMainPoints" : "shaderMain";
    }
    stages[stage_count++] = MakeShaderDesc(stage, bytes, entry);
  };
  const std::span<const u8> vertex = shaders.GetBytecode(key.vertex_shader_hash, true);
  if (vertex.empty()) {
    return nullptr;
  }
  add_stage(nri::StageBits::VERTEX_SHADER, vertex);
  const bool requires_geometry_shader = key.rectangle_list || key.clip_planes;
  const u64 geometry_shader = GetGeometryShader(key);
  if (geometry_shader != 0 && (requires_geometry_shader || host.HasGeometryShader())) {
    const std::span<const u8> geometry = shaders.GetBytecode(geometry_shader, true);
    if (!geometry.empty()) {
      add_stage(nri::StageBits::GEOMETRY_SHADER, geometry);
    } else if (requires_geometry_shader) {
      return nullptr;
    }
  }
  if (key.pixel_shader_hash != 0) {
    const std::span<const u8> pixel = shaders.GetBytecode(key.pixel_shader_hash, key.alpha_test);
    if (pixel.empty()) {
      return nullptr;
    }
    add_stage(nri::StageBits::FRAGMENT_SHADER, pixel);
  }

  std::vector<nri::VertexAttributeDesc> attributes = declaration->attributes;
  if (metal) {
    // A Metal function takes attribute i from entry i of the list.
    std::ranges::stable_sort(attributes, {}, [](const nri::VertexAttributeDesc& attribute) {
      return attribute.vk.location;
    });
  }
  std::array<nri::VertexStreamDesc, kernel::xd3d::kStreamCount> streams{};
  std::array<u8, kernel::xd3d::kStreamCount> stream_of_slot{};
  u8 stream_count = 0;
  for (nri::VertexAttributeDesc& attribute : attributes) {
    const u32 slot = attribute.streamIndex;
    if (slot >= kernel::xd3d::kStreamCount) {
      return nullptr;
    }
    if (stream_of_slot[slot] == 0) {
      streams[stream_count] = {.bindingSlot = static_cast<u16>(slot),
                               .stepRate = nri::VertexStreamStepRate::PER_VERTEX,
                               .stride = key.vertex_strides[slot]};
      stream_of_slot[slot] = ++stream_count;
    }
    attribute.streamIndex = static_cast<u16>(stream_of_slot[slot] - 1);
  }
  const nri::VertexInputDesc vertex_input{.attributes = attributes.data(),
                                          .attributeNum = static_cast<u8>(attributes.size()),
                                          .streams = streams.data(),
                                          .streamNum = stream_count};
  const nri::MultisampleDesc multisample{
      .sampleMask = key.sample_mask != 0 ? key.sample_mask : u32{nri::ALL},
      .sampleNum = key.sample_count,
      .alphaToCoverage = key.alpha_to_coverage,
      .sampleLocations = {}};

  std::array<nri::ColorAttachmentDesc, kernel::xd3d::kRenderTargetCount> colors{};
  u32 color_count = 0;
  while (color_count < kernel::xd3d::kRenderTargetCount &&
         key.color_formats[color_count] != nri::Format::UNKNOWN) {
    const BlendKey& blend = key.blend[color_count];
    colors[color_count] = {
        .format = key.color_formats[color_count],
        .colorBlend = {blend.source, blend.destination, blend.op},
        .alphaBlend = {blend.source_alpha, blend.destination_alpha, blend.op_alpha},
        .colorWriteMask = static_cast<nri::ColorWriteBits>(blend.write_mask),
        .blendEnabled = blend.enable};
    ++color_count;
  }

  nri::GraphicsPipelineDesc desc{};
  desc.pipelineLayout = &host.GetPipelineLayout();
  desc.vertexInput = &vertex_input;
  desc.multisample = &multisample;
  desc.shaders = stages.data();
  desc.shaderNum = stage_count;
  desc.cache = manager_data.cache.get();
  desc.inputAssembly.topology = key.topology;
  if (key.primitive_restart) {
    desc.inputAssembly.primitiveRestart = nri::PrimitiveRestart::INDICES_UINT16;
  }
  desc.rasterization.depthBias.constant = static_cast<f32>(key.depth_bias);
  desc.rasterization.depthBias.slope = key.depth_bias_slope;
  desc.rasterization.fillMode = key.fill_mode;
  desc.rasterization.cullMode = key.cull_mode;
  desc.rasterization.frontCounterClockwise = key.front_counter_clockwise;
  desc.rasterization.depthClamp = key.depth_clamp;

  nri::OutputMergerDesc& output = desc.outputMerger;
  if (color_count != 0) {
    output.colors = colors.data();
    output.colorNum = color_count;
  }
  output.depthStencilFormat = key.depth_format;
  if (key.depth_test) {
    output.depth.compareOp = key.depth_function;
    output.depth.write = key.depth_write;
  }
  if (key.stencil_test) {
    output.stencil.front = {.compareOp = key.stencil_function,
                            .failOp = key.stencil_fail,
                            .passOp = key.stencil_pass,
                            .depthFailOp = key.stencil_depth_fail,
                            .writeMask = key.stencil_write_mask,
                            .compareMask = key.stencil_read_mask};
    output.stencil.back = output.stencil.front;
    if (key.stencil_two_sided) {
      output.stencil.back.compareOp = key.back_stencil_function;
      output.stencil.back.failOp = key.back_stencil_fail;
      output.stencil.back.passOp = key.back_stencil_pass;
      output.stencil.back.depthFailOp = key.back_stencil_depth_fail;
    }
  }
  return host.CreatePipeline(desc, GetPipelineName(key));
}

// Requires the pipeline mutex, which it releases while the pipeline is built.
template <typename Shaders>
void BuildEntry(HostDevice& host, Shaders& shaders, PipelineData& manager_data,
                const PipelineKey& key, PipelineEntry& entry, std::unique_lock<std::mutex>& lock) {
  entry.state = BuildState::kBuilding;
  NRIPtr<nri::Pipeline> pipeline;
  do {
    entry.shader_changed = false;
    lock.unlock();
    pipeline = BuildPipeline(host, shaders, manager_data, key);
    lock.lock();
  } while (entry.shader_changed);
  if (pipeline != nullptr) {
    entry.state = BuildState::kBuilt;
    entry.retry_delay = {};
    if (manager_data.cache != nullptr) {
      manager_data.cache_dirty = true;
    }
  } else {
    entry.state = host.IsLost() ? BuildState::kQueued : BuildState::kUnbuilt;
  }
  entry.pipeline = std::move(pipeline);
  if (std::exchange(entry.pending, false)) {
    shaders.pipeline_progress.fetch_add(1, std::memory_order_relaxed);
  }
  manager_data.built.notify_all();
}

// Requires the pipeline mutex.
PipelineEntry& GetEntry(PipelineData& manager_data, const PipelineKey& key) {
  const auto [found, inserted] = manager_data.entries.try_emplace(key);
  if (inserted) {
    manager_data.ordered_entries.push_back(&*found);
  }
  return found->second;
}

// Requires the pipeline mutex. The list file holds the pipelines that a draw used.
const nri::Pipeline* UseEntry(PipelineData& manager_data, PipelineEntry& entry) {
  entry.used = true;
  if (!entry.listed || entry.last_run != manager_data.run) {
    manager_data.list_dirty = true;
  }
  entry.last_run = manager_data.run;
  return entry.pipeline.get();
}

// Requires the pipeline mutex.
void SetQueued(std::atomic<u64>& progress, PipelineEntry& entry) {
  entry.state = BuildState::kQueued;
  if (!entry.pending) {
    entry.pending = true;
    progress.fetch_add(kQueuedPipeline, std::memory_order_relaxed);
  }
}

// Requires the pipeline mutex.
void QueueRequestedKey(std::atomic<u64>& progress, PipelineData& manager_data,
                       const PipelineKey& key, PipelineEntry& entry) {
  SetQueued(progress, entry);
  if (!entry.requested) {
    entry.requested = true;
    manager_data.requested_keys.push_back(key);
  }
}

// Equal pipelines have equal keys. A pipeline does not use the depth bias without the depth test,
// or the blend factors of a target that it does not write.
void NormalizeKey(PipelineKey& key) {
  if (!key.depth_test) {
    key.depth_bias = 0;
    key.depth_bias_slope = 0.0f;
  }
  for (BlendKey& blend : key.blend) {
    if (blend.write_mask == 0) {
      blend = {.write_mask = 0};
    }
  }
}

template <typename Shaders>
Result<void> ReadPipelineList(PipelineData& manager_data, Shaders& shaders,
                              std::span<const std::byte> list, bool saved) {
  PipelineListHeader header;
  if (list.size() < sizeof(header)) {
    return Err(ErrorCategory::kFormat, "the pipeline list is too short");
  }
  std::memcpy(&header, list.data(), sizeof(header));
  if (header.magic != kPipelineListMagic || header.version != kPipelineKeyVersion ||
      header.key_size != sizeof(PipelineKey) || header.layout_hash != manager_data.layout_hash) {
    return Err(ErrorCategory::kFormat,
               "the pipeline list was saved by another version of the renderer or for another "
               "shader layout");
  }
  const u64 size = sizeof(header) +
                   u64{header.declaration_count} * sizeof(PipelineListDeclaration) +
                   u64{header.key_count} * sizeof(PipelineListKey);
  if (list.size() != size) {
    return Err(ErrorCategory::kFormat, "the pipeline list has the wrong size");
  }
  const std::byte* at = list.data() + sizeof(header);
  for (u32 i = 0; i < header.declaration_count; ++i, at += sizeof(PipelineListDeclaration)) {
    PipelineListDeclaration declaration;
    std::memcpy(&declaration, at, sizeof(declaration));
    shaders.AddDeclaration(declaration.hash, declaration.types, declaration.sources);
  }
  const u32 run = header.run + 1;
  std::vector<PipelineListKey> listed_keys;
  listed_keys.reserve(header.key_count);
  for (u32 i = 0; i < header.key_count; ++i, at += sizeof(PipelineListKey)) {
    PipelineListKey listed_key;
    std::memcpy(&listed_key, at, sizeof(listed_key));
    // Unsigned, a last run above the present one counts as old.
    if (saved && run - listed_key.last_run > kMaxUnusedRuns) {
      continue;
    }
    NormalizeKey(listed_key.key);
    if (shaders.GetDeclaration(listed_key.key.declaration) != nullptr) {
      listed_keys.push_back(listed_key);
    }
  }
  {
    std::lock_guard lock(manager_data.mutex);
    if (saved) {
      manager_data.run = run;
      manager_data.list_dirty = true;
    }
    std::vector<PipelineKey> saved_keys;
    for (const PipelineListKey& listed_key : listed_keys) {
      const PipelineKey& key = listed_key.key;
      PipelineEntry& entry = GetEntry(manager_data, key);
      if (saved) {
        if (!entry.listed || run - listed_key.last_run < run - entry.last_run) {
          entry.last_run = listed_key.last_run;
        }
        entry.listed = true;
        if (entry.state == BuildState::kUnbuilt) {
          SetQueued(shaders.pipeline_progress, entry);
          saved_keys.push_back(key);
        }
      } else if (entry.state == BuildState::kUnbuilt || entry.state == BuildState::kQueued) {
        SetQueued(shaders.pipeline_progress, entry);
        if (!entry.requested && !entry.prepared) {
          entry.prepared = true;
          manager_data.prepared_keys.push_back(key);
        }
      }
    }
    std::ranges::stable_sort(saved_keys, {}, [&manager_data, run](const PipelineKey& key) {
      return run - manager_data.entries.at(key).last_run;
    });
    manager_data.saved_keys.insert(manager_data.saved_keys.end(), saved_keys.begin(),
                                   saved_keys.end());
  }
  manager_data.wake.notify_all();
  return Ok();
}

template <typename Shaders>
void WritePipelineList(PipelineData& manager_data, Shaders& shaders) {
  std::vector<PipelineListKey> listed_keys;
  u32 run = 0;
  {
    std::lock_guard lock(manager_data.mutex);
    if (!std::exchange(manager_data.list_dirty, false) || manager_data.folder.empty()) {
      return;
    }
    run = manager_data.run;
    listed_keys.reserve(manager_data.ordered_entries.size());
    for (PipelineMap::value_type* const ordered : manager_data.ordered_entries) {
      auto& [key, entry] = *ordered;
      // A listed pipeline stays when it cannot be built, the shaders of the project can be later.
      entry.listed = entry.listed || (entry.used && entry.state != BuildState::kUnbuilt);
      if (entry.listed) {
        listed_keys.push_back({.key = key, .last_run = entry.last_run});
      }
    }
  }
  std::unordered_map<u64, PipelineListDeclaration> declarations;
  for (const PipelineListKey& listed_key : listed_keys) {
    const u64 hash = listed_key.key.declaration;
    if (declarations.contains(hash)) {
      continue;
    }
    if (const auto declaration = shaders.GetDeclaration(hash)) {
      declarations.emplace(
          hash, PipelineListDeclaration{
                    .hash = hash, .types = declaration->types, .sources = declaration->sources});
    }
  }
  const PipelineListHeader header{.magic = kPipelineListMagic,
                                  .version = kPipelineKeyVersion,
                                  .key_size = sizeof(PipelineKey),
                                  .declaration_count = static_cast<u32>(declarations.size()),
                                  .layout_hash = manager_data.layout_hash,
                                  .key_count = static_cast<u32>(listed_keys.size()),
                                  .run = run};
  std::vector<u8> data;
  const auto append = [&data](const void* source, size_t size) {
    const auto* bytes = static_cast<const u8*>(source);
    data.insert(data.end(), bytes, bytes + size);
  };
  append(&header, sizeof(header));
  for (const auto& [hash, declaration] : declarations) {
    append(&declaration, sizeof(declaration));
  }
  append(listed_keys.data(), listed_keys.size() * sizeof(PipelineListKey));
  if (const Result<void> written =
          rex::platform::WriteHostFile(GetPipelineListPath(manager_data), data);
      !written) {
    REXGPU_WARN_FIRST(3, "The pipeline list was not written, {}", written.error().message);
    std::lock_guard lock(manager_data.mutex);
    manager_data.list_dirty = true;
  }
}

u64 GetCacheSize(const PipelineData& manager_data) {
  u64 size = 0;
  return manager_data.cache != nullptr &&
                 GetNRI().GetPipelineCacheData(*manager_data.cache, nullptr, size) ==
                     nri::Result::SUCCESS
             ? size
             : 0;
}

void WriteVulkanCache(PipelineData& manager_data) {
  {
    std::lock_guard lock(manager_data.mutex);
    if (!std::exchange(manager_data.cache_dirty, false) || manager_data.folder.empty()) {
      return;
    }
  }
  u64 size = GetCacheSize(manager_data);
  if (size <= manager_data.cache_size) {
    return;
  }
  std::vector<u8> blob(size);
  if (GetNRI().GetPipelineCacheData(*manager_data.cache, blob.data(), size) !=
      nri::Result::SUCCESS) {
    return;
  }
  blob.resize(size);
  if (const Result<void> written =
          rex::platform::WriteHostFile(manager_data.folder / kVulkanCacheFile, blob);
      !written) {
    REXGPU_WARN_FIRST(3, "The Vulkan pipeline cache was not written, {}", written.error().message);
    std::lock_guard lock(manager_data.mutex);
    manager_data.cache_dirty = true;
    return;
  }
  manager_data.cache_size = size;
}

template <typename Shaders>
void WritePipelineFiles(PipelineData& manager_data, Shaders& shaders) {
  WritePipelineList(manager_data, shaders);
  WriteVulkanCache(manager_data);
}

}  // namespace

Result<void> ShaderManager::Impl::StartPipelineThreads() {
  if (pipelines == nullptr) {
    pipelines = CreatePipelineData();
  }
  StopPipelineThreads();
  RenderDevice& device = owner.GetRenderDevice();
  HostDevice& host = device.GetImpl().host;
  PipelineData& manager_data = *pipelines;

  const std::span<const xenos::ShaderVertexInput> inputs = GetLayout().inputs;
  static_assert(sizeof(xenos::ShaderVertexInput) == 4);
  manager_data.layout_hash = HashXXH3(
      std::span<const u8>(reinterpret_cast<const u8*>(inputs.data()), inputs.size_bytes()));
  const std::filesystem::path& root = REX_PATHS().cache_root.Get();
  manager_data.folder = root.empty() ? std::filesystem::path() : root / "xd3d";
  const kernel::TitleRuntime* runtime = kernel::GetProcessRuntime();
  manager_data.title_id = runtime != nullptr ? runtime->GetTitleID() : 0;
  {
    std::lock_guard lock(manager_data.mutex);
    manager_data.last_save = std::chrono::steady_clock::now();
    manager_data.run = 1;
    manager_data.running = true;
  }

  if (host.IsVulkan()) {
    std::vector<u8> blob;
    if (!manager_data.folder.empty()) {
      if (auto read = rex::platform::ReadHostFile(manager_data.folder / kVulkanCacheFile)) {
        blob = std::move(*read);
      }
    }
    const auto create = [&](std::span<const u8> data) {
      nri::PipelineCache* created = nullptr;
      const nri::PipelineCacheDesc desc{.data = data.empty() ? nullptr : data.data(),
                                        .size = data.size()};
      if (GetNRI().CreatePipelineCache(host.Get(), desc, created) == nri::Result::SUCCESS) {
        manager_data.cache.reset(created);
      }
    };
    create(blob);
    if (manager_data.cache == nullptr && !blob.empty()) {
      create({});
    }
    manager_data.cache_size = GetCacheSize(manager_data);
  }

  if (!manager_data.folder.empty()) {
    const std::filesystem::path path = GetPipelineListPath(manager_data);
    if (auto read = rex::platform::ReadHostFile(path)) {
      if (const Result<void> result = ReadPipelineList(
              manager_data, *this, std::as_bytes(std::span<const u8>(*read)), true);
          !result) {
        REXGPU_INFO("The saved pipeline list was removed, {}", result.error().message);
        std::error_code error;
        std::filesystem::remove(path, error);
      }
    }
  }

  const u32 count = GetWorkerCount();
  for (u32 i = 0; i < count; ++i) {
    manager_data.workers.push_back(rex::platform::StartHostThread(
        "xd3d pipelines", [this, i, &manager_data, &host](const std::stop_token& stop) {
          rex::platform::SetCurrentThreadPriority(rex::platform::ThreadPriority::kLowest);
          std::unique_lock lock(manager_data.mutex);
          while (manager_data.wake.wait(lock, stop, [&manager_data] {
            return !manager_data.requested_keys.empty() || !manager_data.prepared_keys.empty() ||
                   !manager_data.saved_keys.empty();
          }) && !stop.stop_requested()) {
            const bool requested = !manager_data.requested_keys.empty();
            const bool prepared = !requested && !manager_data.prepared_keys.empty();
            std::deque<PipelineKey>& queue = requested  ? manager_data.requested_keys
                                             : prepared ? manager_data.prepared_keys
                                                        : manager_data.saved_keys;
            const PipelineKey key = queue.front();
            queue.pop_front();
            PipelineEntry& entry = manager_data.entries.at(key);
            if (requested) {
              entry.requested = false;
            } else if (prepared) {
              entry.prepared = false;
            }
            if (entry.state != BuildState::kQueued) {
              continue;
            }
            entry.worker = i;
            BuildEntry(host, *this, manager_data, key, entry, lock);
            if (std::exchange(entry.awaited, false)) {
              rex::platform::SetCurrentThreadPriority(rex::platform::ThreadPriority::kLowest);
            }
          }
        }));
  }
  manager_data.file_thread = rex::platform::StartHostThread(
      "xd3d pipeline files", [this, &manager_data](const std::stop_token& stop) {
        std::unique_lock lock(manager_data.mutex);
        while (manager_data.save_wake.wait(
            lock, stop, [&manager_data] { return manager_data.save_requested; })) {
          lock.unlock();
          WritePipelineFiles(manager_data, *this);
          lock.lock();
          manager_data.save_requested = false;
        }
      });
  return Ok();
}

const nri::Pipeline* ShaderManager::Impl::GetPipeline(const PipelineKey& key) {
  if (pipelines == nullptr) {
    return nullptr;
  }
  PipelineData& manager_data = *pipelines;
  std::unique_lock lock(manager_data.mutex);
  PipelineEntry& entry = GetEntry(manager_data, key);
  if (entry.state == BuildState::kBuilt) {
    return UseEntry(manager_data, entry);
  }
  const auto start = std::chrono::steady_clock::now();
  if (entry.state == BuildState::kUnbuilt && start < entry.retry_time) {
    return nullptr;
  }
  [[maybe_unused]] const std::string name = GetPipelineName(key);
  if (entry.state == BuildState::kBuilding) {
    REX_PROFILE_SCOPE_TEXT("ShaderManager::WaitForPipeline", name.c_str());
#if REX_PLATFORM_WIN32
    entry.awaited = true;
    SetThreadPriority(manager_data.workers[entry.worker].native_handle(), THREAD_PRIORITY_NORMAL);
#endif
    manager_data.built.wait(lock, [&entry] { return entry.state != BuildState::kBuilding; });
    if (entry.state == BuildState::kBuilt) {
      const nri::Pipeline* const pipeline = UseEntry(manager_data, entry);
      lock.unlock();
      REXGPU_INFO(
          "A draw waited {:.1f} ms for the pipeline of vertex shader {:016X} and pixel "
          "shader {:016X}",
          GetMillisecondsSince(start), u64{key.vertex_shader_hash}, u64{key.pixel_shader_hash});
      return pipeline;
    }
  }
  const bool queued = entry.state == BuildState::kQueued;
  {
    REX_PROFILE_SCOPE_TEXT("ShaderManager::BuildPipeline", name.c_str());
    BuildEntry(owner.GetRenderDevice().GetImpl().host, *this, manager_data, key, entry, lock);
  }
  const nri::Pipeline* const pipeline =
      entry.pipeline != nullptr ? UseEntry(manager_data, entry) : nullptr;
  const bool first_failure = pipeline == nullptr && entry.retry_delay == std::chrono::seconds(0);
  if (pipeline == nullptr) {
    entry.retry_delay = std::clamp(entry.retry_delay * 2, kFirstRetryDelay, kLastRetryDelay);
    entry.retry_time = std::chrono::steady_clock::now() + entry.retry_delay;
  }
  lock.unlock();
  if (pipeline != nullptr) {
    REXGPU_INFO(
        "A draw built the {} pipeline of vertex shader {:016X} and pixel shader {:016X} "
        "in {:.1f} ms",
        queued ? "queued" : "unknown", u64{key.vertex_shader_hash}, u64{key.pixel_shader_hash},
        GetMillisecondsSince(start));
  } else if (first_failure) {
    REXGPU_ERROR(
        "Creating the pipeline of vertex shader {:016X} and pixel shader {:016X} failed, "
        "draws with it are skipped until a later attempt succeeds",
        u64{key.vertex_shader_hash}, u64{key.pixel_shader_hash});
  }
  return pipeline;
}

void ShaderManager::Impl::RebuildPipelines(u64 shader) {
  if (pipelines == nullptr) {
    return;
  }
  PipelineData& manager_data = *pipelines;
  {
    std::lock_guard lock(manager_data.mutex);
    if (!manager_data.running) {
      return;
    }
    for (auto& [key, entry] : manager_data.entries) {
      if (key.vertex_shader_hash != shader && key.pixel_shader_hash != shader &&
          GetGeometryShader(key) != shader) {
        continue;
      }
      if (entry.state == BuildState::kBuilding) {
        entry.shader_changed = true;
        continue;
      }
      if (entry.pipeline != nullptr) {
        manager_data.replaced_pipelines.push_back(std::move(entry.pipeline));
      }
      entry.retry_delay = {};
      entry.retry_time = {};
      QueueRequestedKey(pipeline_progress, manager_data, key, entry);
    }
    pipeline_generation.fetch_add(1, std::memory_order_release);
  }
  manager_data.wake.notify_all();
}

void ShaderManager::Impl::SavePipelines() const {
  if (pipelines == nullptr) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard lock(pipelines->mutex);
    if (!pipelines->running || pipelines->save_requested ||
        (!pipelines->list_dirty && !pipelines->cache_dirty) ||
        now - pipelines->last_save < kSaveInterval) {
      return;
    }
    pipelines->save_requested = true;
    pipelines->last_save = now;
  }
  pipelines->save_wake.notify_one();
}

void ShaderManager::Impl::StopPipelineThreads() {
  if (pipelines == nullptr) {
    return;
  }
  PipelineData& manager_data = *pipelines;
  {
    std::lock_guard lock(manager_data.mutex);
    manager_data.running = false;
  }
  for (std::jthread& worker : manager_data.workers) {
    worker.request_stop();
  }
  manager_data.workers.clear();
  manager_data.file_thread = {};
  WritePipelineFiles(manager_data, *this);
  std::lock_guard lock(manager_data.mutex);
  manager_data.requested_keys.clear();
  manager_data.prepared_keys.clear();
  manager_data.saved_keys.clear();
  manager_data.ordered_entries.clear();
  manager_data.entries.clear();
  pipeline_progress.store(0, std::memory_order_relaxed);
  manager_data.replaced_pipelines.clear();
  manager_data.list_dirty = false;
  manager_data.cache_dirty = false;
  manager_data.cache.reset();
}

bool ShaderManager::Impl::UsesClipPlanes(const DrawCallState& state, xenos::PrimitiveType primitive,
                                         nri::Topology topology) const {
  // The console clips no rectangle by the user clip planes.
  if (state.clip_plane_mask == 0 || primitive == xenos::PrimitiveType::kRectangleList) {
    return false;
  }
  // The vertex functions of Metal write the clip distances.
  if (owner.GetRenderDevice().GetImpl().host.IsMetal()) {
    return false;
  }
  if (!owner.GetRenderDevice().GetImpl().host.HasGeometryShader() ||
      GetBytecode(GetGeometryShaderHash(topology, false, true), true).empty()) {
    REXGPU_WARN_FIRST(1, "user clip planes require geometry shaders and are ignored");
    return false;
  }
  return true;
}

PipelineKey ShaderManager::Impl::MakePipelineKey(const DrawCallState& state,
                                                 const VertexDeclarationResource& declaration,
                                                 const PipelineDrawInfo& draw_info) {
  PipelineKey key;
  key.vertex_shader_hash = state.vertex_shader_hash;
  key.pixel_shader_hash = state.pixel_shader_hash;
  key.declaration = declaration.hash;
  key.rectangle_list = draw_info.rectangle_list;
  key.clip_planes = draw_info.clip_planes;
  key.topology = draw_info.topology;
  key.primitive_restart =
      draw_info.primitive_restart && (draw_info.topology == nri::Topology::LINE_STRIP ||
                                      draw_info.topology == nri::Topology::TRIANGLE_STRIP);
  key.sample_count = draw_info.sample_count;
  key.sample_mask = draw_info.sample_mask;
  key.alpha_test = state.alpha_test;
  key.alpha_to_coverage = state.alpha_to_coverage;
  // The console clips no rectangle at the near and far planes.
  key.depth_clamp = state.depth_clamp || draw_info.rectangle_list;
  for (u32 left = declaration.stream_mask; left != 0; left &= left - 1) {
    const u32 slot = static_cast<u32>(std::countr_zero(left));
    key.vertex_strides[slot] = static_cast<u16>(draw_info.strides[slot]);
  }

  const bool polygonal = draw_info.topology == nri::Topology::TRIANGLE_LIST ||
                         draw_info.topology == nri::Topology::TRIANGLE_STRIP;
  if (polygonal && !draw_info.rectangle_list) {
    key.cull_mode = state.cull_back    ? nri::CullMode::BACK
                    : state.cull_front ? nri::CullMode::FRONT
                                       : nri::CullMode::NONE;
    key.front_counter_clockwise = !state.front_clockwise;
    key.fill_mode = state.wireframe ? nri::FillMode::WIREFRAME : nri::FillMode::SOLID;
  }

  for (u32 i = 0; i < kernel::xd3d::kRenderTargetCount; ++i) {
    key.color_formats[i] = draw_info.colors[i];
    BlendKey blend;
    if (draw_info.colors[i] != nri::Format::UNKNOWN) {
      const BlendState& source = state.blend[i];
      blend.write_mask = source.write_mask;
      blend.enable = source.enable;
      if (source.enable) {
        blend.op = GetNRIBlendOp(source.op);
        blend.op_alpha = GetNRIBlendOp(source.op_alpha);
        if (xenos::IsBlendMinMax(source.op)) {
          blend.destination = nri::BlendFactor::ONE;
        } else {
          blend.source = GetNRIBlendFactor(source.source);
          blend.destination = GetNRIBlendFactor(source.destination);
        }
        if (xenos::IsBlendMinMax(source.op_alpha)) {
          blend.destination_alpha = nri::BlendFactor::ONE;
        } else {
          blend.source_alpha = GetNRIBlendFactor(xenos::GetAlphaSlotFactor(source.source_alpha));
          blend.destination_alpha =
              GetNRIBlendFactor(xenos::GetAlphaSlotFactor(source.destination_alpha));
        }
      }
    }
    key.blend[i] = blend;
  }

  key.depth_format = draw_info.depth;
  const bool depth = draw_info.depth != nri::Format::UNKNOWN;
  key.depth_test = depth && state.depth_test;
  key.depth_write = key.depth_test && state.depth_write;
  key.depth_function =
      key.depth_test ? GetNRICompareOp(state.depth_function) : nri::CompareOp::ALWAYS;
  if (depth) {
    const auto format = draw_info.depth == nri::Format::D32_SFLOAT ||
                                draw_info.depth == nri::Format::D32_SFLOAT_S8_UINT
                            ? xenos::DepthRenderTargetFormat::kD24FS8
                            : xenos::DepthRenderTargetFormat::kD24S8;
    key.depth_bias = draw_state::GetD3D10IntegerPolygonOffset(format, state.depth_bias);
    key.depth_bias_slope = state.depth_bias_slope;
  }
  key.stencil_test = depth && state.stencil_test;
  if (key.stencil_test) {
    const StencilFace& front = state.stencil_front;
    const StencilFace& back = state.stencil_back;
    key.stencil_function = GetNRICompareOp(front.function);
    key.stencil_fail = GetNRIStencilOp(front.fail);
    key.stencil_depth_fail = GetNRIStencilOp(front.depth_fail);
    key.stencil_pass = GetNRIStencilOp(front.pass);
    key.back_stencil_function = GetNRICompareOp(back.function);
    key.back_stencil_fail = GetNRIStencilOp(back.fail);
    key.back_stencil_depth_fail = GetNRIStencilOp(back.depth_fail);
    key.back_stencil_pass = GetNRIStencilOp(back.pass);
    key.stencil_two_sided = front.function != back.function || front.fail != back.fail ||
                            front.depth_fail != back.depth_fail || front.pass != back.pass;
    key.stencil_read_mask = state.stencil_read_mask;
    key.stencil_write_mask = state.stencil_write_mask;
  }
  NormalizeKey(key);
  return key;
}

void ShaderManager::PreparePipeline(const PipelineRequest& request) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  Impl& impl = GetImpl();
  if (!device.IsRunning() || impl.pipelines == nullptr || request.state.vertex_shader_hash == 0) {
    return;
  }
  u64 hash = 0;
  if (request.elements.empty()) {
    std::shared_lock registry_lock(device.registry_mutex);
    const auto found = device.declarations.find(request.vertex_declaration);
    if (found == device.declarations.end()) {
      return;
    }
    hash = found->second->hash;
  }
  PipelineDrawInfo draw_info;
  if (!GetDirectTopology(request.primitive, draw_info.topology)) {
    draw_info.topology = GetListTopology(request.primitive);
  }
  draw_info.rectangle_list = request.primitive == xenos::PrimitiveType::kRectangleList;
  draw_info.primitive_restart = request.primitive_restart;
  draw_info.clip_planes = impl.UsesClipPlanes(request.state, request.primitive, draw_info.topology);
  draw_info.strides = request.strides;
  for (u32 i = 0; i < kernel::xd3d::kRenderTargetCount; ++i) {
    if (request.render_target_formats[i] != HostFormat::kUnknown) {
      draw_info.colors[i] = GetNRIFormat(request.render_target_formats[i]);
    }
  }
  if (request.depth_format != HostFormat::kUnknown) {
    draw_info.depth = GetNRIFormat(request.depth_format);
  }
  draw_info.sample_count = static_cast<u8>(request.sample_count);
  PipelineData& manager_data = *impl.pipelines;
  {
    std::lock_guard lock(manager_data.mutex);
    if (!manager_data.running) {
      return;
    }
    // Under the lock, the end of the title clears the declarations after this one is added.
    if (!request.elements.empty()) {
      hash = impl.AddElementDeclaration(request.elements);
    }
    const std::shared_ptr<const VertexDeclarationResource> declaration = impl.GetDeclaration(hash);
    if (declaration == nullptr) {
      return;
    }
    const PipelineKey key = Impl::MakePipelineKey(request.state, *declaration, draw_info);
    PipelineEntry& entry = GetEntry(manager_data, key);
    if (entry.state != BuildState::kBuilding && entry.state != BuildState::kBuilt &&
        std::chrono::steady_clock::now() >= entry.retry_time) {
      QueueRequestedKey(impl.pipeline_progress, manager_data, key, entry);
    }
  }
  manager_data.wake.notify_all();
}

Result<void> ShaderManager::PreparePipelines(std::span<const std::byte> list) {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsRunning() || impl.pipelines == nullptr) {
    return Err(ErrorCategory::kRuntime, "PreparePipelines works only while a title is loaded");
  }
  return ReadPipelineList(*impl.pipelines, impl, list, false);
}

PipelineProgress ShaderManager::GetPipelineProgress() const {
  // A renderer that did not stop keeps its workers after the title.
  if (!GetRenderDevice().GetImpl().IsAttached()) {
    return {};
  }
  const u64 progress = GetImpl().pipeline_progress.load(std::memory_order_relaxed);
  return {.built = static_cast<u32>(progress), .total = static_cast<u32>(progress >> 32)};
}

}  // namespace rex::gpu::xd3d
