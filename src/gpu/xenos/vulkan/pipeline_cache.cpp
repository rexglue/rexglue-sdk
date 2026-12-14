/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>

#ifndef XXH_INLINE_ALL
#define XXH_INLINE_ALL
#endif
#include <xxhash.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <format>

#include <rex/assert.h>
#include <rex/chrono.h>
#include <rex/platform/perf.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/bit.h>
#include <rex/platform/thread.h>
#include <rex/platform/sync.h>
#include <rex/memory.h>
#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline_priority.h"
#include "gpu/xenos/pipeline_storage.h"
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/pipeline/shader/translation_threads.h"
#include "gpu/xenos/texture_fetch_2d_as_3d.h"
#include <rex/string/text.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/vulkan/command_processor.h"
#include "gpu/xenos/vulkan/geometry_shader_distances.h"
#include "gpu/xenos/vulkan/pipeline_cache.h"
#include "gpu/xenos/vulkan/rendering_attachments.h"
#include "gpu/xenos/vulkan/shader.h"
#include "gpu/xenos/vulkan/tessellation_glsl.h"
#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>
#include <rex/xenos/state.h>
#include <rex/hash.h>
#include <rex/math.h>
#include <rex/types.h>
#include "gpu/xenos/host/vulkan/vulkan_objects.h"

namespace rex::gpu::vulkan {

VulkanPipelineCache::VulkanPipelineCache(VulkanCommandProcessor& command_processor,
                                         const xenos::RegisterFile& register_file,
                                         VulkanRenderTargetCache& render_target_cache,
                                         VkShaderStageFlags guest_shader_vertex_stages)
    : command_processor_(command_processor),
      register_file_(register_file),
      render_target_cache_(render_target_cache),
      guest_shader_vertex_stages_(guest_shader_vertex_stages),
      unknown_memexport_streams_written_(
          command_processor.GetXenosSettings().memexport_unknown_streams.Get()),
      memexport_console_conversion_(
          command_processor.GetXenosSettings().memexport_console_conversion.Get()),
      register_gradient_aniso_(
          command_processor.GetXenosSettings().texture_register_gradient_aniso.Get()),
      resolution_scale_param_gen_guest_pixel_(
          command_processor.GetXenosSettings().resolution_scale_param_gen_guest_pixel.Get()),
      resolution_scale_param_gen_texel_fraction_(
          command_processor.GetXenosSettings().resolution_scale_param_gen_texel_fraction.Get()),
      resolution_scale_vertex_fetch_guest_center_(
          command_processor.GetXenosSettings().resolution_scale_vertex_fetch_guest_center.Get()),
      subgroup_vote_control_flow_(
          command_processor.GetVulkanSettings().subgroup_vote_control_flow.Get()),
      interlock_fixed_point_blend_(
          command_processor.GetXenosSettings().interlock_fixed_point_blend.Get()),
      interlock_zpd_counter_(command_processor.IsZpdInterlockCounterUsed()),
      host_render_target_exact_unorm_(
          command_processor.GetXenosSettings().host_render_target_exact_unorm.Get()),
      fetch_2d_as_3d_(command_processor.GetXenosSettings().texture_fetch_2d_as_3d.Get()),
      texture_fixed_guest_values_(
          command_processor.GetXenosSettings().texture_fixed_guest_values.Get()),
      texture_point_snap_(command_processor.GetXenosSettings().texture_point_snap.Get()),
      texture_tri_clamp_(command_processor.GetXenosSettings().texture_tri_clamp.Get()),
      scaled_texture_offsets_(
          command_processor.GetXenosSettings().draw_resolution_scaled_texture_offsets.Get()) {}

void VulkanPipelineCache::AnalyzeShaderUCode(Shader& shader) {
  if (shader.IsUcodeAnalyzed()) {
    return;
  }
  shader.AnalyzeUcode(ucode_disasm_buffer_,
                      command_processor_.GetXenosSettings().dump_shaders.Get());
}

VulkanPipelineCache::~VulkanPipelineCache() {
  log::NoThrow(log::gpu, [this] { Shutdown(); });
}

std::unique_ptr<SPIRVShaderTranslator> VulkanPipelineCache::CreateShaderTranslator() const {
  SPIRVShaderTranslator::Features features(command_processor_.GetVulkanDevice());
  features.interlock_quad_swaps = render_target_cache_.IsPixelShaderInterlockQuadSwapUsed();
  auto translator = std::make_unique<SPIRVShaderTranslator>(
      features, render_target_cache_.IsMSAA2xAttachmentsSupported(),
      render_target_cache_.IsMSAA2xNoAttachmentsSupported(),
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock,
      render_target_cache_.GetDrawResolutionScaleX(),
      render_target_cache_.GetDrawResolutionScaleY());
  translator->SetUnknownMemExportStreamsWritten(unknown_memexport_streams_written_);
  translator->SetMemExportConsoleConversion(memexport_console_conversion_);
  translator->SetRegisterGradientAniso(register_gradient_aniso_);
  translator->SetResolutionScaleParamGenGuestPixel(resolution_scale_param_gen_guest_pixel_);
  translator->SetResolutionScaleParamGenTexelFraction(resolution_scale_param_gen_texel_fraction_);
  translator->SetResolutionScaleVertexFetchGuestCenter(resolution_scale_vertex_fetch_guest_center_);
  translator->SetFloat16RenderTargetBits(render_target_cache_.IsFloat16RenderTargetBitsUsed());
  translator->SetFixed16S5Point10(render_target_cache_.IsFixed16S5Point10());
  translator->SetFixed16RemapPerChannel(render_target_cache_.IsFixed16RemapPerChannel());
  translator->SetSubgroupVoteControlFlow(subgroup_vote_control_flow_);
  translator->SetWindowOffsetInEDRAMBase(render_target_cache_.IsWindowOffsetInEDRAMBase());
  translator->SetInterlockFixedPointBlend(interlock_fixed_point_blend_);
  translator->SetInterlockZpdCounter(interlock_zpd_counter_);
  translator->SetHostRenderTargetExactUnorm(host_render_target_exact_unorm_ &&
                                            render_target_cache_.GetPath() ==
                                                RenderTargetCache::Path::kHostRenderTargets);
  translator->SetFetch2DAs3D(fetch_2d_as_3d_);
  translator->SetTextureFixedGuestValues(texture_fixed_guest_values_);
  translator->SetTexturePointSnap(texture_point_snap_);
  translator->SetTextureTriClamp(texture_tri_clamp_);
  translator->SetScaledTextureOffsets(scaled_texture_offsets_);
  return translator;
}

bool VulkanPipelineCache::Initialize() {
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();

  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;

  shader_translator_ = CreateShaderTranslator();

  if (edram_fragment_shader_interlock) {
    std::vector<u8> depth_only_fragment_shader_code =
        shader_translator_->CreateDepthOnlyFragmentShader();
    depth_only_fragment_shader_ = gpu::vulkan::objects::CreateShaderModule(
        vulkan_device, reinterpret_cast<const u32*>(depth_only_fragment_shader_code.data()),
        depth_only_fragment_shader_code.size());
    if (depth_only_fragment_shader_ == VK_NULL_HANDLE) {
      REXGPU_FAIL(false,
                  "VulkanPipelineCache: Failed to create the depth/stencil-only "
                  "fragment shader for the fragment shader interlock render backend "
                  "implementation");
    }
  } else {
    std::vector<u8> depth_float24_truncate_fragment_shader_code =
        shader_translator_->CreateDepthOnlyFragmentShader(
            SPIRVShaderTranslator::Modification::DepthStencilMode::kFloat24Truncating);
    depth_float24_truncate_fragment_shader_ = gpu::vulkan::objects::CreateShaderModule(
        vulkan_device,
        reinterpret_cast<const u32*>(depth_float24_truncate_fragment_shader_code.data()),
        depth_float24_truncate_fragment_shader_code.size());
    if (depth_float24_truncate_fragment_shader_ == VK_NULL_HANDLE) {
      REXGPU_FAIL(false,
                  "VulkanPipelineCache: Failed to create the float24 truncating "
                  "depth-only fragment shader");
    }
    std::vector<u8> depth_float24_round_fragment_shader_code =
        shader_translator_->CreateDepthOnlyFragmentShader(
            SPIRVShaderTranslator::Modification::DepthStencilMode::kFloat24Rounding);
    depth_float24_round_fragment_shader_ = gpu::vulkan::objects::CreateShaderModule(
        vulkan_device,
        reinterpret_cast<const u32*>(depth_float24_round_fragment_shader_code.data()),
        depth_float24_round_fragment_shader_code.size());
    if (depth_float24_round_fragment_shader_ == VK_NULL_HANDLE) {
      REXGPU_FAIL(false,
                  "VulkanPipelineCache: Failed to create the float24 rounding "
                  "depth-only fragment shader");
    }
  }

  {
    VkPipelineCacheCreateInfo pipeline_cache_create_info = {};
    pipeline_cache_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
    if (vulkan_device->GetFunctions().vkCreatePipelineCache(vulkan_device->GetDevice(),
                                                            &pipeline_cache_create_info, nullptr,
                                                            &vk_pipeline_cache_) != VK_SUCCESS) {
      REXGPU_WARN("VulkanPipelineCache: Failed to create the Vulkan pipeline cache");
      vk_pipeline_cache_ = VK_NULL_HANDLE;
    }
  }

  u32 logical_processor_count = rex::platform::GetLogicalProcessorCount();
  if (!logical_processor_count) {
    logical_processor_count = 6;
  }
  creation_threads_busy_ = 0;
  creation_completion_event_ = rex::platform::Event::CreateManualResetEvent(true);
  REX_ASSERT(creation_completion_event_ != nullptr);
  creation_completion_set_event_ = false;
  creation_threads_shutdown_from_ = SIZE_MAX;
  if (command_processor_.GetVulkanSettings().pipeline_creation_threads.Get() != 0) {
    size_t creation_thread_count;
    if (command_processor_.GetVulkanSettings().pipeline_creation_threads.Get() < 0) {
      creation_thread_count = std::max(logical_processor_count * 3 / 4, static_cast<u32>(1));
    } else {
      creation_thread_count = std::min(
          static_cast<u32>(command_processor_.GetVulkanSettings().pipeline_creation_threads.Get()),
          logical_processor_count);
    }
    for (size_t i = 0; i < creation_thread_count; ++i) {
      std::unique_ptr<rex::platform::Thread> creation_thread =
          rex::platform::Thread::Create({}, [this, i]() { CreationThread(i); });
      REX_ASSERT(creation_thread != nullptr);
      creation_thread->SetName("Vulkan Pipelines");
      creation_threads_.push_back(std::move(creation_thread));
    }
  }

  return true;
}

void VulkanPipelineCache::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                                  u32 title_id, bool blocking) {
  ShutdownShaderStorage();

  auto shader_storage_root = cache_root / "shaders";
  auto shader_storage_shareable_root = shader_storage_root / "shareable";
  std::error_code storage_ec;
  if (!std::filesystem::exists(shader_storage_shareable_root, storage_ec) && !storage_ec) {
    if (!std::filesystem::create_directories(shader_storage_shareable_root, storage_ec) &&
        !storage_ec) {
      storage_ec = std::make_error_code(std::errc::io_error);
    }
  }
  if (storage_ec) {
    REXGPU_ERROR(
        "Failed to create the shareable shader storage directory, persistent "
        "shader storage will be disabled: {}, {}",
        rex::string::PathToUTF8(shader_storage_shareable_root), storage_ec.message());
    return;
  }

  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;

  if (command_processor_.GetVulkanSettings().pipeline_cache_storage.Get()) {
    pipeline_cache_file_path_ = shader_storage_shareable_root /
                                std::format("{:08X}.{}.vk.pcache", title_id,
                                            edram_fragment_shader_interlock ? "fsi" : "fbo");
    LoadPipelineCacheFile();
  }

  std::vector<PipelineStoredDescription> pipeline_stored_descriptions;
  std::set<std::pair<u64, u64>> shader_translations_needed;
  auto pipeline_storage_file_path =
      shader_storage_shareable_root /
      std::format("{:08X}.{}.vk.xpso", title_id, edram_fragment_shader_interlock ? "fsi" : "fbo");
  storage_.pipeline_file_path = pipeline_storage_file_path;
  if (!platform::OpenStorageFile(storage_.pipeline_file, pipeline_storage_file_path)) {
    REXGPU_ERROR(
        "Failed to open the Vulkan pipeline description storage file for "
        "writing, persistent shader storage will be disabled: {}",
        rex::string::PathToUTF8(pipeline_storage_file_path));
    return;
  }
  storage_.pipeline_file_flush_needed = false;
  // 'XEPS'.
  const u32 pipeline_storage_magic = 0x53504558;
  const u32 pipeline_storage_magic_api = edram_fragment_shader_interlock ? 1u : 0u;
  const u32 pipeline_storage_version = pipeline_storage::CombineVersions(
      PipelineDescription::kVersion, SPIRVShaderTranslator::Modification::kVersion);
  struct {
    u32 magic;
    u32 magic_api;
    be_u32 version;
  } pipeline_storage_file_header;
  if (platform::ReadStorageFile(storage_.pipeline_file, &pipeline_storage_file_header,
                                sizeof(pipeline_storage_file_header)) ==
          sizeof(pipeline_storage_file_header) &&
      pipeline_storage_file_header.magic == pipeline_storage_magic &&
      pipeline_storage_file_header.magic_api == pipeline_storage_magic_api &&
      pipeline_storage_file_header.version == pipeline_storage_version) {
    const u64 pipeline_storage_file_end = platform::GetStorageFileSize(pipeline_storage_file_path);
    size_t pipeline_storage_expected_count = static_cast<size_t>(
        pipeline_storage_file_end >= sizeof(pipeline_storage_file_header)
            ? (pipeline_storage_file_end - sizeof(pipeline_storage_file_header)) /
                  sizeof(PipelineStoredDescription)
            : 0);
    if (pipeline_storage_expected_count) {
      pipeline_stored_descriptions.resize(pipeline_storage_expected_count);
      pipeline_stored_descriptions.resize(
          platform::ReadStorageFile(
              storage_.pipeline_file, pipeline_stored_descriptions.data(),
              pipeline_storage_expected_count * sizeof(PipelineStoredDescription)) /
          sizeof(PipelineStoredDescription));
      size_t pipeline_storage_read_count = pipeline_stored_descriptions.size();
      size_t pipeline_storage_kept_count = 0;
      size_t pipeline_storage_skipped_unsupported_count = 0;
      size_t pipeline_storage_skipped_generic_count = 0;
      size_t pipeline_storage_skipped_corrupted_count = 0;
      for (size_t i = 0; i < pipeline_storage_read_count; ++i) {
        const PipelineStoredDescription pipeline_stored_description =
            pipeline_stored_descriptions[i];
        if (XXH3_64bits(&pipeline_stored_description.description,
                        sizeof(pipeline_stored_description.description)) !=
            pipeline_stored_description.description_hash) {
          pipeline_storage_skipped_corrupted_count = pipeline_storage_read_count - i;
          pipeline_storage_read_count = i;
          break;
        }
        if (!IsPipelineSupported(pipeline_stored_description.description)) {
          ++pipeline_storage_skipped_unsupported_count;
          continue;
        }
        if (edram_fragment_shader_interlock &&
            pipeline_stored_description.description.pixel_shader_hash &&
            !SPIRVShaderTranslator::IsInterlockPixelModificationRequested(
                SPIRVShaderTranslator::Modification(
                    pipeline_stored_description.description.pixel_shader_modification))) {
          ++pipeline_storage_skipped_generic_count;
          continue;
        }
        pipeline_stored_descriptions[pipeline_storage_kept_count++] = pipeline_stored_description;
        shader_translations_needed.emplace(
            pipeline_stored_description.description.vertex_shader_hash,
            pipeline_stored_description.description.vertex_shader_modification);
        if (pipeline_stored_description.description.pixel_shader_hash) {
          shader_translations_needed.emplace(
              pipeline_stored_description.description.pixel_shader_hash,
              pipeline_stored_description.description.pixel_shader_modification);
        }
      }
      pipeline_stored_descriptions.resize(pipeline_storage_kept_count);
      if (pipeline_storage_skipped_unsupported_count || pipeline_storage_skipped_generic_count) {
        // Truncating would keep the skipped descriptions on disk and drop later kept ones.
        pipeline_storage::RewriteDescriptions(
            storage_.pipeline_file, storage_.pipeline_file_path,
            sizeof(pipeline_storage_file_header),
            std::span<const PipelineStoredDescription>(pipeline_stored_descriptions));
      }
      if (pipeline_storage_skipped_unsupported_count || pipeline_storage_skipped_generic_count ||
          pipeline_storage_skipped_corrupted_count) {
        REXGPU_INFO(
            "VulkanPipelineCache: Pipeline storage filtering kept {} descriptions (skipped {} "
            "unsupported, {} generic interlock, {} corrupted)",
            pipeline_storage_kept_count, pipeline_storage_skipped_unsupported_count,
            pipeline_storage_skipped_generic_count, pipeline_storage_skipped_corrupted_count);
      }
    }
  }

  auto shader_storage_file_path =
      shader_storage_shareable_root / std::format("{:08X}.xsh", title_id);
  storage_.shader_file_path = shader_storage_file_path;
  if (!platform::OpenStorageFile(storage_.shader_file, shader_storage_file_path)) {
    REXGPU_ERROR(
        "Failed to open the title shader storage file for writing, persistent "
        "shader storage will be disabled: {}",
        rex::string::PathToUTF8(shader_storage_file_path));
    storage_.pipeline_file.close();
    return;
  }
  ++storage_.shader_index;
  storage_.shader_file_flush_needed = false;
  struct {
    u32 magic;
    be_u32 version;
  } shader_storage_file_header;
  // 'XESH'.
  const u32 shader_storage_magic = 0x48534558;
  if (platform::ReadStorageFile(storage_.shader_file, &shader_storage_file_header,
                                sizeof(shader_storage_file_header)) ==
          sizeof(shader_storage_file_header) &&
      shader_storage_file_header.magic == shader_storage_magic &&
      shader_storage_file_header.version == ShaderStoredHeader::kVersion) {
    u64 shader_storage_valid_bytes = sizeof(shader_storage_file_header);
    ShaderStoredHeader shader_header;
    std::vector<u32> ucode_dwords;
    ucode_dwords.reserve(0xFFFF);
    while (true) {
      if (platform::ReadStorageFile(storage_.shader_file, &shader_header, sizeof(shader_header)) !=
          sizeof(shader_header)) {
        break;
      }
      size_t ucode_byte_count = shader_header.ucode_dword_count * sizeof(u32);
      ucode_dwords.resize(shader_header.ucode_dword_count);
      if (shader_header.ucode_dword_count &&
          platform::ReadStorageFile(storage_.shader_file, ucode_dwords.data(), ucode_byte_count) !=
              ucode_byte_count) {
        break;
      }
      u64 ucode_data_hash = XXH3_64bits(ucode_dwords.data(), ucode_byte_count);
      if (shader_header.ucode_data_hash != ucode_data_hash) {
        break;
      }
      shader_storage_valid_bytes += sizeof(shader_header) + ucode_byte_count;
      VulkanShader* shader = LoadShader(shader_header.type, ucode_dwords.data(),
                                        shader_header.ucode_dword_count, ucode_data_hash);
      if (shader->GetUcodeStorageIndex() == storage_.shader_index) {
        continue;
      }
      shader->SetUcodeStorageIndex(storage_.shader_index);
    }
    platform::ResetStorageFile(storage_.shader_file, storage_.shader_file_path,
                               shader_storage_valid_bytes);
  } else {
    platform::ResetStorageFile(storage_.shader_file, storage_.shader_file_path, 0);
    shader_storage_file_header.magic = shader_storage_magic;
    shader_storage_file_header.version = ShaderStoredHeader::kVersion;
    platform::AppendStorageFile(storage_.shader_file, &shader_storage_file_header,
                                sizeof(shader_storage_file_header));
  }

  if (!blocking && !pipeline_stored_descriptions.empty() &&
      command_processor_.GetXenosSettings().pipeline_storage_background_warmup.Get()) {
    // The loops below then find every stored pipeline queued and translate nothing.
    StartStorageWarmUp(pipeline_stored_descriptions, shader_translations_needed);
    shader_translations_needed.clear();
  }

  u64 shader_translation_start = rex::Clock::GetHostTickCount();
  // One group per shader, so only one thread changes the translations of a shader.
  struct TranslationGroup {
    VulkanShader* shader;
    std::set<std::pair<u64, u64>>::const_iterator begin;
    std::set<std::pair<u64, u64>>::const_iterator end;
  };
  std::vector<TranslationGroup> translation_groups;
  for (auto it = shader_translations_needed.cbegin(); it != shader_translations_needed.cend();) {
    auto group_end = std::next(it);
    while (group_end != shader_translations_needed.cend() && group_end->first == it->first) {
      ++group_end;
    }
    if (auto shader_it = shaders_.find(it->first); shader_it != shaders_.end()) {
      translation_groups.push_back({shader_it->second.get(), it, group_end});
    }
    it = group_end;
  }
  struct TranslationThreadState {
    std::unique_ptr<SPIRVShaderTranslator> translator;
    string::StringBuffer ucode_disasm_buffer;
  };
  const std::string dump_shaders_path = command_processor_.GetXenosSettings().dump_shaders.Get();
  std::atomic<size_t> shaders_translated{0};
  RunTranslationGroups(
      translation_groups.size(), std::max<size_t>(rex::platform::GetLogicalProcessorCount(), 2) - 1,
      [this] {
        auto state = std::make_unique<TranslationThreadState>();
        state->translator = CreateShaderTranslator();
        return state;
      },
      [&](TranslationThreadState& state, size_t group_index) {
        const TranslationGroup& group = translation_groups[group_index];
        VulkanShader* shader = group.shader;
        if (!shader->IsUcodeAnalyzed()) {
          shader->AnalyzeUcode(state.ucode_disasm_buffer, dump_shaders_path);
        }
        for (auto it = group.begin; it != group.end; ++it) {
          bool translation_is_new = false;
          auto* translation = static_cast<VulkanShader::VulkanTranslation*>(
              shader->GetOrCreateTranslation(it->second, &translation_is_new));
          if (translation->IsTranslated()) {
            continue;
          }
          if (TranslateAnalyzedShader(*state.translator, *translation)) {
            shaders_translated.fetch_add(1, std::memory_order_relaxed);
          } else if (translation_is_new) {
            shader->DestroyTranslation(it->second);
          }
        }
      });
  if (!shader_translations_needed.empty()) {
    REXGPU_INFO("Translated {} shaders from the Vulkan storage in {} milliseconds",
                shaders_translated.load(),
                (rex::Clock::GetHostTickCount() - shader_translation_start) * 1000 /
                    rex::Clock::GetHostTickFrequency());
  }

  u64 pipeline_creation_start = rex::Clock::GetHostTickCount();
  std::vector<PipelineCreationArguments> pipeline_creations;
  pipeline_creations.reserve(pipeline_stored_descriptions.size());
  for (const PipelineStoredDescription& pipeline_stored_description :
       pipeline_stored_descriptions) {
    const PipelineDescription& pipeline_description = pipeline_stored_description.description;

    auto find_it = pipelines_.find(pipeline_description);
    if (find_it != pipelines_.end()) {
      continue;
    }
    auto& pipeline = *pipelines_.emplace(pipeline_description, Pipeline()).first;
    pipeline.second.failure.MarkFromStorage();
    PipelineCreationArguments creation_arguments;
    if (!TryGetPipelineCreationArgumentsForDescription(pipeline_description, &pipeline,
                                                       creation_arguments)) {
      pipelines_.erase(pipeline_description);
      continue;
    }
    creation_arguments.priority =
        GetStoredPipelinePriority(pipeline_description, creation_arguments);
    pipeline_creations.push_back(creation_arguments);
  }

  if (!pipeline_creations.empty()) {
    size_t creation_thread_count = GetStorageCreationThreadCount();
    if (!blocking) {
      // No deferred pipeline handles at draw time, so preload completes even when not blocking.
      creation_thread_count = std::max(creation_thread_count, static_cast<size_t>(1));
    }
    creation_thread_count = std::min(creation_thread_count, pipeline_creations.size());

    std::atomic<size_t> next_creation_index(0);
    std::atomic<size_t> created_pipeline_count(0);
    auto creation_worker = [this, &pipeline_creations, &next_creation_index,
                            &created_pipeline_count]() {
      while (true) {
        size_t creation_index = next_creation_index.fetch_add(1);
        if (creation_index >= pipeline_creations.size()) {
          break;
        }
        if (CreatePipeline(pipeline_creations[creation_index])) {
          created_pipeline_count.fetch_add(1);
        } else {
          pipeline_creations[creation_index].pipeline->second.failure.MarkFailed();
        }
      }
    };

    if (creation_thread_count <= 1) {
      creation_worker();
    } else {
      std::vector<std::unique_ptr<rex::platform::Thread>> creation_threads;
      creation_threads.reserve(creation_thread_count);
      for (size_t i = 0; i < creation_thread_count; ++i) {
        std::unique_ptr<rex::platform::Thread> creation_thread =
            rex::platform::Thread::Create({}, creation_worker);
        REX_ASSERT(creation_thread != nullptr);
        creation_thread->SetName("Vulkan Pipelines");
        creation_threads.push_back(std::move(creation_thread));
      }
      for (const auto& creation_thread : creation_threads) {
        rex::platform::Wait(creation_thread.get(), false);
      }
    }

    REXGPU_INFO(
        "Created {} graphics pipelines from Vulkan storage ({} requested) in {} milliseconds",
        created_pipeline_count.load(), pipeline_creations.size(),
        (rex::Clock::GetHostTickCount() - pipeline_creation_start) * 1000 /
            rex::Clock::GetHostTickFrequency());
  }

  platform::ResetStorageFile(
      storage_.pipeline_file, storage_.pipeline_file_path,
      static_cast<u64>(sizeof(pipeline_storage_file_header) +
                       sizeof(PipelineStoredDescription) * pipeline_stored_descriptions.size()));
  if (pipeline_stored_descriptions.empty()) {
    platform::ResetStorageFile(storage_.pipeline_file, storage_.pipeline_file_path, 0);
    pipeline_storage_file_header.magic = pipeline_storage_magic;
    pipeline_storage_file_header.magic_api = pipeline_storage_magic_api;
    pipeline_storage_file_header.version = pipeline_storage_version;
    platform::AppendStorageFile(storage_.pipeline_file, &pipeline_storage_file_header,
                                sizeof(pipeline_storage_file_header));
  }

  storage_.cache_root = cache_root;
  storage_.title_id = title_id;

  storage_.write_flush_shaders = false;
  storage_.write_flush_pipelines = false;
  storage_.write_thread_shutdown = false;
  storage_.write_thread = rex::platform::Thread::Create({}, [this]() { StorageWriteThread(); });
  REX_ASSERT(storage_.write_thread != nullptr);
  storage_.write_thread->SetName("Vulkan Storage writer");
}

void VulkanPipelineCache::ShutdownShaderStorage() {
  storage_.Shutdown();
  SavePipelineCacheFile();
}

void VulkanPipelineCache::LoadPipelineCacheFile() {
  std::ifstream file(pipeline_cache_file_path_, std::ios::binary);
  if (!file) {
    return;
  }
  std::vector<char> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (data.empty()) {
    return;
  }
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  VkPipelineCacheCreateInfo pipeline_cache_create_info = {};
  pipeline_cache_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
  pipeline_cache_create_info.initialDataSize = data.size();
  pipeline_cache_create_info.pInitialData = data.data();
  VkPipelineCache loaded_cache;
  if (dfn.vkCreatePipelineCache(device, &pipeline_cache_create_info, nullptr, &loaded_cache) !=
      VK_SUCCESS) {
    REXGPU_WARN("VulkanPipelineCache: Failed to load the Vulkan pipeline cache from {}",
                rex::string::PathToUTF8(pipeline_cache_file_path_));
    return;
  }
  AwaitPipelineCreation();
  if (vk_pipeline_cache_ != VK_NULL_HANDLE) {
    dfn.vkDestroyPipelineCache(device, vk_pipeline_cache_, nullptr);
  }
  vk_pipeline_cache_ = loaded_cache;
  REXGPU_INFO("Loaded {} bytes of Vulkan pipeline cache from {}", data.size(),
              rex::string::PathToUTF8(pipeline_cache_file_path_));
}

void VulkanPipelineCache::SavePipelineCacheFile() {
  if (pipeline_cache_file_path_.empty() || vk_pipeline_cache_ == VK_NULL_HANDLE) {
    pipeline_cache_file_path_.clear();
    return;
  }
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  size_t data_size = 0;
  std::vector<char> data;
  if (dfn.vkGetPipelineCacheData(device, vk_pipeline_cache_, &data_size, nullptr) == VK_SUCCESS &&
      data_size) {
    data.resize(data_size);
    if (dfn.vkGetPipelineCacheData(device, vk_pipeline_cache_, &data_size, data.data()) !=
        VK_SUCCESS) {
      data.clear();
    }
    data.resize(std::min(data.size(), data_size));
  }
  if (!data.empty()) {
    // Written aside first, so a run ending midway keeps the previous file.
    std::filesystem::path temp_path = pipeline_cache_file_path_;
    temp_path += ".tmp";
    {
      std::ofstream file(temp_path, std::ios::binary | std::ios::trunc);
      file.write(data.data(), static_cast<std::streamsize>(data.size()));
    }
    std::error_code rename_ec;
    std::filesystem::rename(temp_path, pipeline_cache_file_path_, rename_ec);
    if (rename_ec) {
      REXGPU_WARN("VulkanPipelineCache: Failed to save the Vulkan pipeline cache to {}: {}",
                  rex::string::PathToUTF8(pipeline_cache_file_path_), rename_ec.message());
    }
  }
  pipeline_cache_file_path_.clear();
}

void VulkanPipelineCache::EndSubmission() {
  REX_PROFILE_SCOPE("gpu");
  // The submission's commands bind these once executed. Still queued ones are created here.
  if (!late_bound_pipelines_.empty()) {
    for (auto* pipeline : late_bound_pipelines_) {
      AwaitPendingPipeline(*pipeline, false);
    }
    late_bound_pipelines_.clear();
  }
  if (storage_.shader_file_flush_needed || storage_.pipeline_file_flush_needed) {
    {
      std::lock_guard<std::mutex> lock(storage_.write_request_lock);
      if (storage_.shader_file_flush_needed) {
        storage_.write_flush_shaders = true;
      }
      if (storage_.pipeline_file_flush_needed) {
        storage_.write_flush_pipelines = true;
      }
    }
    storage_.write_request_cond.notify_one();
    storage_.shader_file_flush_needed = false;
    storage_.pipeline_file_flush_needed = false;
  }
  if (storage_warmup_.GetThreadCount() && storage_warmup_.JoinIfFinished()) {
    REXGPU_INFO("Vulkan storage warm-up finished in {} milliseconds",
                (rex::Clock::GetHostTickCount() - storage_warmup_start_) * 1000 /
                    rex::Clock::GetHostTickFrequency());
  }
}

void VulkanPipelineCache::Shutdown() {
  // Shut down creation threads before destroying any pipelines they may touch.
  storage_warmup_.Stop();
  if (!creation_threads_.empty()) {
    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      creation_threads_shutdown_from_ = 0;
    }
    creation_request_cond_.notify_all();
    for (auto& thread : creation_threads_) {
      rex::platform::Wait(thread.get(), false);
    }
    creation_threads_.clear();
  }
  {
    std::lock_guard<std::mutex> lock(creation_request_lock_);
    while (!creation_queue_.empty()) {
      creation_queue_.pop();
    }
    creation_threads_busy_ = 0;
    creation_completion_set_event_ = false;
    creation_threads_shutdown_from_ = SIZE_MAX;
  }
  creation_completion_event_.reset();

  ShutdownShaderStorage();

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  last_pipeline_ = nullptr;
  late_bound_pipelines_.clear();
  for (const auto& pipeline_pair : pipelines_) {
    VkPipeline pipeline = pipeline_pair.second.pipeline.load(std::memory_order_acquire);
    if (pipeline != VK_NULL_HANDLE) {
      dfn.vkDestroyPipeline(device, pipeline, nullptr);
    }
  }
  pipelines_.clear();
  gpu::vulkan::objects::DestroyAndNullHandle(dfn.vkDestroyPipelineCache, device,
                                             vk_pipeline_cache_);

  gpu::vulkan::objects::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                             depth_only_fragment_shader_);
  gpu::vulkan::objects::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                             depth_float24_truncate_fragment_shader_);
  gpu::vulkan::objects::DestroyAndNullHandle(dfn.vkDestroyShaderModule, device,
                                             depth_float24_round_fragment_shader_);
  if (tessellation_indexed_vertex_shader_ != VK_NULL_HANDLE) {
    dfn.vkDestroyShaderModule(device, tessellation_indexed_vertex_shader_, nullptr);
    tessellation_indexed_vertex_shader_ = VK_NULL_HANDLE;
  }
  if (tessellation_adaptive_vertex_shader_ != VK_NULL_HANDLE) {
    dfn.vkDestroyShaderModule(device, tessellation_adaptive_vertex_shader_, nullptr);
    tessellation_adaptive_vertex_shader_ = VK_NULL_HANDLE;
  }
  tessellation_indexed_vertex_shader_attempted_ = false;
  tessellation_adaptive_vertex_shader_attempted_ = false;
  for (const auto& tessellation_control_shader_pair : tessellation_control_shaders_) {
    if (tessellation_control_shader_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, tessellation_control_shader_pair.second, nullptr);
    }
  }
  tessellation_control_shaders_.clear();
  for (const auto& geometry_shader_pair : geometry_shaders_) {
    if (geometry_shader_pair.second != VK_NULL_HANDLE) {
      dfn.vkDestroyShaderModule(device, geometry_shader_pair.second, nullptr);
    }
  }
  geometry_shaders_.clear();

  shaders_.clear();
  storage_.shader_index = 0;
  texture_binding_layout_map_.clear();
  texture_binding_layouts_.clear();

  shader_translator_.reset();
}

VulkanShader* VulkanPipelineCache::LoadShader(xenos::ShaderType shader_type,
                                              const u32* host_address, u32 dword_count) {
  return LoadShader(shader_type, host_address, dword_count,
                    XXH3_64bits(host_address, dword_count * sizeof(u32)));
}

VulkanShader* VulkanPipelineCache::LoadShader(xenos::ShaderType shader_type,
                                              const u32* host_address, u32 dword_count,
                                              u64 data_hash) {
  auto it = shaders_.find(data_hash);
  if (it != shaders_.end()) {
    return it->second.get();
  }
  auto shader = std::make_unique<VulkanShader>(command_processor_.GetVulkanDevice(), shader_type,
                                               data_hash, host_address, dword_count);
  VulkanShader* raw = shader.get();
  shaders_.emplace(data_hash, std::move(shader));
  return raw;
}

draw_state::DrawClippingHost VulkanPipelineCache::GetDrawClippingHost() const {
  const auto& device_properties = command_processor_.GetVulkanDevice()->GetProperties();
  return draw_state::DrawClippingHost{device_properties.depthClamp != 0,
                                      device_properties.shaderClipDistance != 0,
                                      device_properties.shaderCullDistance != 0};
}

bool VulkanPipelineCache::IsGeometryShaderUsed(
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result) {
  if (primitive_processing_result.IsTessellated() ||
      primitive_processing_result.host_vertex_shader_type !=
          Shader::HostVertexShaderType::kVertex) {
    return false;
  }
  switch (primitive_processing_result.host_primitive_type) {
    case xenos::PrimitiveType::kPointList:
    case xenos::PrimitiveType::kRectangleList:
    case xenos::PrimitiveType::kQuadList:
      return true;
    default:
      return false;
  }
}

u32 VulkanPipelineCache::GetCurrentFlatInterpolators(
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    u32 interpolator_mask) const {
  if (!command_processor_.GetVulkanSettings().flat_interpolation.Get()) {
    return 0;
  }
  const auto& device_properties = command_processor_.GetVulkanDevice()->GetProperties();
  draw_state::FlatInterpolationHost host;
  host.copies_supported =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets;
  host.geometry_shader = IsGeometryShaderUsed(primitive_processing_result);
  host.max_output_locations = (primitive_processing_result.IsTessellated()
                                   ? device_properties.maxTessellationEvaluationOutputComponents
                                   : device_properties.maxVertexOutputComponents) /
                              4;
  host.max_input_locations = device_properties.maxFragmentInputComponents / 4;
  return draw_state::GetFlatInterpolatorCopies(register_file_, interpolator_mask, host);
}

SPIRVShaderTranslator::Modification VulkanPipelineCache::GetCurrentVertexShaderModification(
    const Shader& shader, Shader::HostVertexShaderType host_vertex_shader_type,
    u32 interpolator_mask, bool ps_param_gen_used, bool flat_interpolator_copies) const {
  REX_ASSERT(shader.GetType() == xenos::ShaderType::kVertex);
  REX_ASSERT(shader.IsUcodeAnalyzed());
  const auto& regs = register_file_;
  const auto& device_properties = command_processor_.GetVulkanDevice()->GetProperties();

  SPIRVShaderTranslator::Modification modification(
      shader_translator_->GetDefaultVertexShaderModification(
          shader.GetDynamicAddressableRegisterCount(
              regs.Get<xenos::reg::SQ_PROGRAM_CNTL>().vs_num_reg),
          host_vertex_shader_type));

  modification.vertex.interpolator_mask = interpolator_mask;
  if (Shader::IsHostVertexShaderTypeDomain(host_vertex_shader_type)) {
    modification.vertex.tessellation_mode =
        static_cast<u32>(regs.Get<xenos::reg::VGT_HOS_CNTL>().tess_mode);
  } else {
    modification.vertex.tessellation_mode = 0;
  }

  auto pa_cl_clip_cntl = regs.Get<xenos::reg::PA_CL_CLIP_CNTL>();
  const VertexDistanceModes distance_modes = GetVertexDistanceModes(
      pa_cl_clip_cntl.clip_disable ? 0 : pa_cl_clip_cntl.ucp_ena,
      pa_cl_clip_cntl.ucp_cull_only_ena != 0,
      (shader.GetWritesPointSizeEdgeFlagKillVertex() & 0b100) != 0,
      pa_cl_clip_cntl.vtx_kill_or != 0, device_properties.shaderClipDistance,
      device_properties.shaderCullDistance,
      ParseCullDistanceEmulation(
          command_processor_.GetVulkanSettings().cull_distance_emulation.Get()));
  modification.vertex.user_clip_plane_cull = static_cast<u32>(distance_modes.user_clip_plane_cull);
  modification.vertex.user_clip_plane_count = rex::BitCount(distance_modes.user_clip_planes);
  modification.vertex.point_ps_ucp_mode = pa_cl_clip_cntl.ps_ucp_mode;
  modification.vertex.vertex_kill_and = static_cast<u32>(distance_modes.vertex_kill_and);
  modification.vertex.cull_distances_as_clip =
      static_cast<u32>(distance_modes.cull_distances_as_clip);
  const draw_state::DrawClipping clipping = draw_state::GetDrawClipping(
      regs, command_processor_.GetXenosSettings().guard_band.Get(), GetDrawClippingHost());
  modification.vertex.z_clip_distances = static_cast<u32>(clipping.z_clip_distances);
  modification.vertex.z_clip_near_at_minus_w = static_cast<u32>(clipping.z_clip_near_at_minus_w);
  modification.vertex.guard_band_clip_distances =
      static_cast<u32>(clipping.guard_band_clip_distances);
  modification.vertex.discard_band_cull_distances =
      static_cast<u32>(clipping.discard_band_cull_distances);
  modification.vertex.fetch_2d_as_3d = static_cast<u32>(
      shader_translator_->IsFetch2DAs3DPossible(false) && IsShaderFetching2DFrom3D(shader, regs));

  if (host_vertex_shader_type == Shader::HostVertexShaderType::kPointListAsTriangleStrip) {
    modification.vertex.output_point_parameters = static_cast<u32>(ps_param_gen_used);
  } else {
    modification.vertex.output_point_parameters = static_cast<u32>(
        (shader.GetWritesPointSizeEdgeFlagKillVertex() & 0b001) &&
        regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList);
  }

  modification.vertex.flat_interpolator_copies = static_cast<u32>(flat_interpolator_copies);

  modification.vertex.gen_index_vtx = static_cast<u32>(draw_state::IsVertexGenIndexWritten(
      regs, command_processor_.GetVulkanSettings().vertex_gen_index.Get(),
      host_vertex_shader_type));
  modification.vertex.persp_corr_dis = static_cast<u32>(draw_state::IsPerspectiveCorrectionDisabled(
      regs, command_processor_.GetVulkanSettings().screen_space_interpolation.Get(),
      interpolator_mask));

  return modification;
}

SPIRVShaderTranslator::Modification VulkanPipelineCache::GetCurrentPixelShaderModification(
    const Shader& shader, u32 interpolator_mask, u32 param_gen_pos,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, bool interpolators_flat) const {
  REX_ASSERT(shader.GetType() == xenos::ShaderType::kPixel);
  REX_ASSERT(shader.IsUcodeAnalyzed());
  const auto& regs = register_file_;

  SPIRVShaderTranslator::Modification modification(
      shader_translator_->GetDefaultPixelShaderModification(
          shader.GetDynamicAddressableRegisterCount(
              regs.Get<xenos::reg::SQ_PROGRAM_CNTL>().ps_num_reg)));

  modification.pixel.interpolator_mask = interpolator_mask;
  modification.pixel.interpolators_centroid =
      interpolator_mask & ~xenos::GetInterpolatorSamplingPattern(
                              regs.Get<xenos::reg::RB_SURFACE_INFO>().msaa_samples,
                              regs.Get<xenos::reg::SQ_CONTEXT_MISC>().sc_sample_cntl,
                              regs.Get<xenos::reg::SQ_INTERPOLATOR_CNTL>().sampling_pattern);

  if (param_gen_pos < xenos::kMaxInterpolators) {
    modification.pixel.param_gen_enable = 1;
    modification.pixel.param_gen_interpolator = param_gen_pos;
    modification.pixel.param_gen_point = static_cast<u32>(
        regs.Get<xenos::reg::VGT_DRAW_INITIATOR>().prim_type == xenos::PrimitiveType::kPointList);
  } else {
    modification.pixel.param_gen_enable = 0;
    modification.pixel.param_gen_interpolator = 0;
    modification.pixel.param_gen_point = 0;
  }

  // Same bit on both render target paths.
  const auto& vulkan_settings = command_processor_.GetVulkanSettings();
  modification.pixel.precise_interpolation = static_cast<u32>(
      vulkan_settings.fragment_barycentric.Get() &&
      command_processor_.GetVulkanDevice()->GetProperties().fragmentShaderBarycentric &&
      draw_state::IsRasterizedAsFilledTriangles(
          regs, command_processor_.GetVulkanDevice()->GetProperties().fillModeNonSolid,
          vulkan_settings.tessellation_wireframe.Get()));

  if (render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    using DepthStencilMode = SPIRVShaderTranslator::Modification::DepthStencilMode;
    if ((render_target_cache_.IsDepthFloat24ConvertedInPixelShader() ||
         render_target_cache_.IsDrawDepthFloat24Converted()) &&
        normalized_depth_control.z_enable &&
        regs.Get<xenos::reg::RB_DEPTH_INFO>().depth_format ==
            xenos::DepthRenderTargetFormat::kD24FS8) {
      modification.pixel.depth_stencil_mode = render_target_cache_.IsDepthFloat24Rounded()
                                                  ? DepthStencilMode::kFloat24Rounding
                                                  : DepthStencilMode::kFloat24Truncating;
    } else {
      if (shader.IsImplicitEarlyZWriteAllowed() &&
          (!shader.IsColorTargetWritten(0) ||
           !draw_state::IsCoverageAlphaDependent(regs.Get<xenos::reg::RB_COLORCONTROL>()))) {
        modification.pixel.depth_stencil_mode = DepthStencilMode::kEarlyHint;
      } else {
        modification.pixel.depth_stencil_mode = DepthStencilMode::kNoModifiers;
      }
    }
    // The command processor remaps 16-bit fixed colors under the same condition.
    const draw_state::MinMaxSourceAlphaPremultiplyMasks premultiply =
        draw_state::GetMinMaxSourceAlphaPremultiplyMasks(
            regs, draw_state::GetNormalizedColorMask(regs, shader.GetWritesColorTargets()),
            !render_target_cache_.IsFixedRG16TruncatedToMinus1To1(),
            !render_target_cache_.IsFixedRGBA16TruncatedToMinus1To1(),
            render_target_cache_.IsFixed16RemapPerChannel());
    modification.pixel.premultiply_color_by_source_alpha = premultiply.color;
    modification.pixel.premultiply_alpha_by_source_alpha = premultiply.alpha;
    modification.pixel.premultiply_source_alpha_fixed16_scaled = premultiply.fixed16_scaled;
    modification.pixel.rt0_dual_source_blend = static_cast<u32>(
        command_processor_.GetVulkanSettings().dual_source_blend.Get() &&
        command_processor_.GetVulkanDevice()->GetProperties().SupportsDualSourceBlend() &&
        draw_state::IsRT0DualSourceBlendNeeded(
            regs, shader.GetWritesColorTargets(),
            !render_target_cache_.IsFixedRG16TruncatedToMinus1To1(),
            !render_target_cache_.IsFixedRGBA16TruncatedToMinus1To1(),
            render_target_cache_.IsFixed16RemapPerChannel()));
    modification.pixel.interpolators_flat = static_cast<u32>(interpolators_flat);
    modification.pixel.fetch_2d_as_3d = static_cast<u32>(
        shader_translator_->IsFetch2DAs3DPossible(true) && IsShaderFetching2DFrom3D(shader, regs));
  } else {
    SPIRVShaderTranslator::SetInterlockPixelModification(
        modification,
        draw_state::GetInterlockPixelShaderSpecialization(
            regs, normalized_depth_control,
            draw_state::GetNormalizedColorMask(regs, shader.GetWritesColorTargets())));
  }

  return modification;
}

bool VulkanPipelineCache::TranslateShaders(VulkanShader::VulkanTranslation* vertex_shader,
                                           VulkanShader::VulkanTranslation* pixel_shader,
                                           bool* translation_deferred_out) {
  // Edge flags are unsupported for polygon primitives.
  REX_ASSERT(register_file_.Get<xenos::reg::SQ_PROGRAM_CNTL>().vs_export_mode !=
                 xenos::VertexShaderExportMode::kPosition2VectorsEdge &&
             register_file_.Get<xenos::reg::SQ_PROGRAM_CNTL>().vs_export_mode !=
                 xenos::VertexShaderExportMode::kPosition2VectorsEdgeKill);
  REX_ASSERT(!(register_file_.Get<xenos::reg::SQ_PROGRAM_CNTL>().gen_index_vtx) ||
             command_processor_.GetVulkanSettings().vertex_gen_index.Get());
  if (translation_deferred_out) {
    *translation_deferred_out = false;
    // Read once: the draw is skipped on this snapshot even if a creation thread finishes now.
    bool vertex_shader_translated = vertex_shader->IsTranslated();
    bool pixel_shader_translated = !pixel_shader || pixel_shader->IsTranslated();
    if (ShouldDeferShaderTranslation(
            command_processor_.GetVulkanSettings().async_shader_translation.Get(),
            command_processor_.GetXenosSettings().async_shader_compilation.Get() &&
                !IsStorageWarmUpRunning(),
            !creation_threads_.empty(), AreAsyncPipelineShadersAllowed(vertex_shader, pixel_shader),
            vertex_shader_translated, pixel_shader_translated)) {
      if ((vertex_shader_translated && !vertex_shader->IsValid()) ||
          (pixel_shader && pixel_shader_translated && !pixel_shader->IsValid())) {
        return false;
      }
      vertex_shader->GetShader().AnalyzeUcode(
          ucode_disasm_buffer_, command_processor_.GetXenosSettings().dump_shaders.Get());
      if (pixel_shader) {
        pixel_shader->GetShader().AnalyzeUcode(
            ucode_disasm_buffer_, command_processor_.GetXenosSettings().dump_shaders.Get());
      }
      *translation_deferred_out = true;
      return true;
    }
  }
  if (!vertex_shader->IsTranslated()) {
    vertex_shader->GetShader().AnalyzeUcode(
        ucode_disasm_buffer_, command_processor_.GetXenosSettings().dump_shaders.Get());
    if (!TranslateClaimed(*shader_translator_, *vertex_shader)) {
      REXGPU_FAIL(false, "Failed to translate the vertex shader!");
    }
  }
  if (!vertex_shader->IsValid()) {
    return false;
  }
  if (pixel_shader != nullptr) {
    if (!pixel_shader->IsTranslated()) {
      pixel_shader->GetShader().AnalyzeUcode(
          ucode_disasm_buffer_, command_processor_.GetXenosSettings().dump_shaders.Get());
      if (!TranslateClaimed(*shader_translator_, *pixel_shader)) {
        REXGPU_FAIL(false, "Failed to translate the pixel shader!");
      }
    }
    if (!pixel_shader->IsValid()) {
      return false;
    }
  }
  return true;
}

bool VulkanPipelineCache::AreAsyncPipelineShadersAllowed(
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader) const {
  REX_ASSERT(vertex_shader->GetShader().IsUcodeAnalyzed());
  return draw_state::AreAsyncPipelineShadersAllowed(
      vertex_shader->GetShader(), pixel_shader ? &pixel_shader->GetShader() : nullptr,
      command_processor_.GetVulkanSettings().async_vertex_only_pipelines.Get());
}

bool VulkanPipelineCache::TranslateClaimed(SPIRVShaderTranslator& translator,
                                           VulkanShader::VulkanTranslation& translation) {
  translation_claims_.TranslateOnce(&translation.GetShader(), translation,
                                    [&] { TranslateAnalyzedShader(translator, translation); });
  return translation.IsTranslated() && translation.IsValid();
}

bool VulkanPipelineCache::ConfigurePipeline(
    VulkanShader::VulkanTranslation* vertex_shader, VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, u32 normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key, VkPipeline& pipeline_out,
    const IPipelineLayoutProvider*& pipeline_layout_out, void** pipeline_handle_out,
    bool translation_deferred, bool skip_allowed) {
  REX_PROFILE_SCOPE("gpu");

  REX_ASSERT(!translation_deferred || pixel_shader != nullptr ||
             !vertex_shader->GetShader().GetMemExportEMWritten());
  if (!translation_deferred && !TranslateShaders(vertex_shader, pixel_shader)) {
    return false;
  }
  if (storage_.shader_file.is_open() &&
      vertex_shader->GetShader().GetUcodeStorageIndex() != storage_.shader_index) {
    vertex_shader->GetShader().SetUcodeStorageIndex(storage_.shader_index);
    REX_ASSERT(storage_.write_thread != nullptr);
    storage_.shader_file_flush_needed = true;
    {
      std::lock_guard<std::mutex> lock(storage_.write_request_lock);
      storage_.write_shader_queue.push_back(&vertex_shader->GetShader());
    }
    storage_.write_request_cond.notify_all();
  }
  if (pixel_shader && storage_.shader_file.is_open() &&
      pixel_shader->GetShader().GetUcodeStorageIndex() != storage_.shader_index) {
    pixel_shader->GetShader().SetUcodeStorageIndex(storage_.shader_index);
    REX_ASSERT(storage_.write_thread != nullptr);
    storage_.shader_file_flush_needed = true;
    {
      std::lock_guard<std::mutex> lock(storage_.write_request_lock);
      storage_.write_shader_queue.push_back(&pixel_shader->GetShader());
    }
    storage_.write_request_cond.notify_all();
  }

  PipelineDescription description;
  if (!GetCurrentStateDescription(vertex_shader, pixel_shader, primitive_processing_result,
                                  normalized_depth_control, normalized_color_mask, render_pass_key,
                                  description)) {
    REXGPU_FAIL(false,
                "VulkanPipelineCache: GetCurrentStateDescription failed "
                "(guest_prim={}, host_prim={}, host_vs_type={}, tess_mode={}, host_reset={}, "
                "render_pass_key=0x{:08X})",
                static_cast<u32>(primitive_processing_result.guest_primitive_type),
                static_cast<u32>(primitive_processing_result.host_primitive_type),
                static_cast<u32>(primitive_processing_result.host_vertex_shader_type),
                static_cast<u32>(primitive_processing_result.tessellation_mode),
                static_cast<u32>(primitive_processing_result.host_primitive_reset_enabled),
                render_pass_key.key);
  }
  const XenosSettings& xenos_settings = command_processor_.GetXenosSettings();
  bool async_allowed = draw_state::IsAsyncPipelineCreationAllowed(
      vertex_shader->GetShader(), pixel_shader ? &pixel_shader->GetShader() : nullptr,
      xenos_settings.async_memexport_sync.Get());
  // The command processor translates now the shaders of a draw that must not be skipped.
  REX_ASSERT(!translation_deferred || (skip_allowed && async_allowed));
  LateBindDraw late_bind;
  late_bind.enabled = command_processor_.GetVulkanSettings().late_bind_awaited_pipelines.Get();
  late_bind.has_creation_threads = !creation_threads_.empty();
  late_bind.translation_deferred = translation_deferred;
  // A pending pipeline is being created on a creation thread. Its draws are skipped, wait, or bind
  // it late.
  auto await_if_queued = [&](const std::pair<const PipelineDescription, Pipeline>& queued) {
    if (translation_deferred) {
      return;
    }
    auto& pending = const_cast<std::pair<const PipelineDescription, Pipeline>&>(queued);
    const bool needs_pipeline = !skip_allowed || !MayDrawSkipPendingPipeline() ||
                                (!async_allowed && xenos_settings.async_expedite.Get());
    if (late_bind.enabled && pending.second.is_placeholder.load(std::memory_order_acquire)) {
      LateBindDraw pending_late_bind = late_bind;
      pending_late_bind.needs_pipeline = needs_pipeline;
      pending_late_bind.bound_late_in_submission =
          pending.second.late_bound_submission == command_processor_.GetCurrentSubmission();
      // Left to a creation thread to translate, the layout is picked from the shaders here.
      const IPipelineLayoutProvider* pending_layout =
          pending.second.pipeline_layout.load(std::memory_order_acquire);
      if (!pending_layout &&
          (pending_late_bind.needs_pipeline || pending_late_bind.bound_late_in_submission)) {
        pending_layout = GetPipelineLayoutForShaders(vertex_shader, pixel_shader);
      }
      pending_late_bind.layout_known = pending_layout != nullptr;
      if (IsPipelineLateBound(pending_late_bind)) {
        if (!pending.second.pipeline_layout.load(std::memory_order_acquire)) {
          pending.second.pipeline_layout.store(pending_layout, std::memory_order_release);
        }
        BindPendingPipelineLate(pending);
        return;
      }
    }
    if (needs_pipeline) {
      AwaitPendingPipeline(pending);
    } else if (!async_allowed && queued.second.is_placeholder.load(std::memory_order_acquire)) {
      AwaitPipelineCreation();
    }
  };
  if (last_pipeline_ && last_pipeline_->first == description) {
    await_if_queued(*last_pipeline_);
    bool last_pending = last_pipeline_->second.is_placeholder.load(std::memory_order_acquire);
    VkPipeline last_pipeline = last_pipeline_->second.pipeline.load(std::memory_order_acquire);
    const IPipelineLayoutProvider* last_pipeline_layout =
        last_pipeline_->second.pipeline_layout.load(std::memory_order_acquire);
    // A pending pipeline has no layout yet when a creation thread translates its shaders.
    if (last_pending || (last_pipeline != VK_NULL_HANDLE && last_pipeline_layout != nullptr)) {
      pipeline_out = last_pipeline;
      pipeline_layout_out = last_pipeline_layout;
      if (pipeline_handle_out) {
        *pipeline_handle_out = const_cast<Pipeline*>(&last_pipeline_->second);
      }
      return true;
    }
  }

  // A deferred translation is created asynchronously even if the setting changed since.
  // Nothing is skipped while the storage warm-up runs, so new pipelines are created here then.
  // A draw that cannot be skipped creates its pipeline now.
  bool use_async = translation_deferred ||
                   (xenos_settings.async_shader_compilation.Get() && !creation_threads_.empty() &&
                    AreAsyncPipelineShadersAllowed(vertex_shader, pixel_shader) &&
                    !IsStorageWarmUpRunning() && skip_allowed && async_allowed);
  u8 async_priority = pipeline_priority::kPriorityLowest;
  if (use_async) {
    u32 bound_rts = pipeline_priority::GetBoundRTMaskFromNormalizedColorMask(normalized_color_mask);
    u32 shader_writes_color_targets =
        pixel_shader ? pixel_shader->GetShader().GetWritesColorTargets() : 0;
    bool shader_writes_depth = pixel_shader ? pixel_shader->GetShader().IsDepthWritten()
                                            : normalized_depth_control.z_write_enable != 0;
    async_priority = pipeline_priority::CalculatePipelinePriority(
        bound_rts, shader_writes_color_targets, shader_writes_depth);
  }

  auto it = pipelines_.find(description);
  if (it != pipelines_.end()) {
    REX_PERF_INC("pipeline_cache_hits");
    await_if_queued(*it);
    bool pending = it->second.is_placeholder.load(std::memory_order_acquire);
    VkPipeline found_pipeline = it->second.pipeline.load(std::memory_order_acquire);
    if (!pending && found_pipeline == VK_NULL_HANDLE) {
      // A failed pipeline is not created again, except once for a stored one.
      switch (it->second.failure.Resolve(pending, false)) {
        case FailedPipelineAction::kFail:
          return false;
        case FailedPipelineAction::kRebuild:
          REXGPU_WARN("Rebuilding a stored pipeline that failed to create (VS {:016X}, PS {:016X})",
                      description.vertex_shader_hash, description.pixel_shader_hash);
          break;
        case FailedPipelineAction::kNone:
          break;
      }
      PipelineCreationArguments creation_arguments;
      if (!TryGetPipelineCreationArgumentsForDescription(description, &*it, creation_arguments,
                                                         translation_deferred)) {
        it->second.failure.MarkFailed();
        return false;
      }
      if (translation_deferred) {
        // Untranslated shaders cannot be created here, a creation thread retries.
        creation_arguments.priority = async_priority;
        QueuePipelineCreation(creation_arguments);
        pending = true;
      } else {
        if (!CreatePipeline(creation_arguments)) {
          it->second.failure.MarkFailed();
          return false;
        }
        REX_PERF_INC("pipelines_created_on_gpu_thread");
        found_pipeline = it->second.pipeline.load(std::memory_order_acquire);
      }
    }
    const IPipelineLayoutProvider* found_pipeline_layout =
        it->second.pipeline_layout.load(std::memory_order_acquire);
    last_pipeline_ = &*it;
    pipeline_out = found_pipeline;
    pipeline_layout_out = found_pipeline_layout;
    if (pipeline_handle_out) {
      *pipeline_handle_out = &it->second;
    }
    return pending || (pipeline_out != VK_NULL_HANDLE && pipeline_layout_out != nullptr);
  }

  REX_PERF_INC("pipeline_cache_misses");
  auto& pipeline = *pipelines_.emplace(description, Pipeline()).first;
  PipelineCreationArguments creation_arguments_real;
  // A failed pipeline stays in the map, failed, so later draws do not create it again.
  if (!TryGetPipelineCreationArgumentsForDescription(
          description, &pipeline, creation_arguments_real, translation_deferred)) {
    pipeline.second.failure.MarkFailed();
    return false;
  }

  late_bind.needs_pipeline = true;
  late_bind.layout_known = creation_arguments_real.pipeline_layout != nullptr;
  const bool late_bound = !use_async && IsPipelineLateBound(late_bind);
  if (use_async) {
    creation_arguments_real.priority = async_priority;
    QueuePipelineCreation(creation_arguments_real);
  } else if (late_bound) {
    creation_arguments_real.priority = pipeline_priority::kPriorityAwaited;
    QueuePipelineCreation(creation_arguments_real);
    BindPendingPipelineLate(pipeline);
  } else {
    if (!CreatePipeline(creation_arguments_real)) {
      pipeline.second.failure.MarkFailed();
      return false;
    }
    REX_PERF_INC("pipelines_created_on_gpu_thread");
  }

  if (storage_.pipeline_file.is_open()) {
    REX_ASSERT(storage_.write_thread != nullptr);
    storage_.pipeline_file_flush_needed = true;
    {
      std::lock_guard<std::mutex> lock(storage_.write_request_lock);
      storage_.write_pipeline_queue.emplace_back();
      PipelineStoredDescription& stored_description = storage_.write_pipeline_queue.back();
      stored_description.description_hash = description.GetHash();
      stored_description.description = description;
    }
    storage_.write_request_cond.notify_all();
  }
  last_pipeline_ = &pipeline;
  pipeline_out = pipeline.second.pipeline.load(std::memory_order_acquire);
  pipeline_layout_out = pipeline.second.pipeline_layout.load(std::memory_order_acquire);
  if (pipeline_handle_out) {
    *pipeline_handle_out = &pipeline.second;
  }
  return use_async || late_bound ||
         (pipeline_out != VK_NULL_HANDLE && pipeline_layout_out != nullptr);
}

void VulkanPipelineCache::QueuePipelineCreation(
    const PipelineCreationArguments& creation_arguments) {
  // Draws are skipped until a creation thread creates the pipeline. The layout is null while the
  // creation thread still has to translate the shaders.
  Pipeline& pipeline = creation_arguments.pipeline->second;
  pipeline.pipeline_layout.store(creation_arguments.pipeline_layout, std::memory_order_release);
  pipeline.creation_taken.store(false, std::memory_order_relaxed);
  pipeline.is_placeholder.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(creation_request_lock_);
    creation_queue_.push(creation_arguments);
  }
  creation_request_cond_.notify_one();
}

u8 VulkanPipelineCache::GetStoredPipelinePriority(
    const PipelineDescription& description, const PipelineCreationArguments& creation_arguments) {
  u32 bound_rts = 0;
  for (u32 i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (description.render_targets[i].color_write_mask) {
      bound_rts |= static_cast<u32>(1) << i;
    }
  }
  u32 shader_writes_color_targets =
      creation_arguments.pixel_shader
          ? creation_arguments.pixel_shader->GetShader().GetWritesColorTargets()
          : 0;
  bool shader_writes_depth = creation_arguments.pixel_shader
                                 ? creation_arguments.pixel_shader->GetShader().IsDepthWritten()
                                 : description.depth_write_enable != 0;
  return pipeline_priority::CalculatePipelinePriority(bound_rts, shader_writes_color_targets,
                                                      shader_writes_depth);
}

size_t VulkanPipelineCache::GetStorageCreationThreadCount() const {
  u32 logical_processor_count = rex::platform::GetLogicalProcessorCount();
  if (!logical_processor_count) {
    logical_processor_count = 6;
  }
  const i32 setting = command_processor_.GetVulkanSettings().pipeline_creation_threads.Get();
  if (setting == 0) {
    return 1;
  }
  if (setting < 0) {
    return std::max(logical_processor_count * 3 / 4, static_cast<u32>(1));
  }
  return std::min(static_cast<u32>(setting), logical_processor_count);
}

bool VulkanPipelineCache::MayDrawSkipPendingPipeline() const {
  return pipeline_storage::MayDrawSkipPendingPipeline(
      command_processor_.GetXenosSettings().async_shader_compilation.Get(),
      IsStorageWarmUpRunning());
}

void VulkanPipelineCache::AwaitPendingPipeline(
    std::pair<const PipelineDescription, Pipeline>& pipeline, bool count_await) {
  if (count_await && pipeline.second.is_placeholder.load(std::memory_order_acquire)) {
    ++draw_pipeline_awaits_;
  }
  bool created_here = pipeline_storage::AwaitQueuedCreation(
      pipeline.second.is_placeholder, pipeline.second.creation_taken, [&] {
        PipelineCreationArguments creation_arguments;
        if (!TryGetPipelineCreationArgumentsForDescription(pipeline.first, &pipeline,
                                                           creation_arguments) ||
            !CreatePipeline(creation_arguments)) {
          pipeline.second.pipeline.store(VK_NULL_HANDLE, std::memory_order_release);
          pipeline.second.failure.MarkFailed();
        }
      });
  if (created_here && pipeline.second.pipeline.load(std::memory_order_acquire) != VK_NULL_HANDLE) {
    REX_PERF_INC("pipelines_created_on_gpu_thread");
  }
}

void VulkanPipelineCache::AwaitPipelineCreation() {
  // The warm-up threads leave once the queue is empty.
  storage_warmup_.Join();
  if (creation_threads_.empty()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(creation_request_lock_);
    if (creation_queue_.empty() && creation_threads_busy_ == 0) {
      return;
    }
    // The last creation thread to go idle sets the event.
    creation_completion_event_->Reset();
    creation_completion_set_event_ = true;
  }
  creation_request_cond_.notify_all();
  rex::platform::Wait(creation_completion_event_.get(), false);
}

void VulkanPipelineCache::GetPipelineAndLayoutByHandle(
    void* handle, VkPipeline& pipeline_out, const IPipelineLayoutProvider*& pipeline_layout_out,
    bool* is_placeholder_out, bool* late_bound_out) const {
  if (late_bound_out) {
    *late_bound_out = false;
  }
  if (!handle) {
    pipeline_out = VK_NULL_HANDLE;
    pipeline_layout_out = nullptr;
    if (is_placeholder_out) {
      *is_placeholder_out = false;
    }
    return;
  }
  const auto* pipeline = reinterpret_cast<const Pipeline*>(handle);
  // Creation threads clear the flag after storing the real pipeline and layout.
  bool is_placeholder = pipeline->is_placeholder.load(std::memory_order_acquire);
  pipeline_out = pipeline->pipeline.load(std::memory_order_acquire);
  pipeline_layout_out = pipeline->pipeline_layout.load(std::memory_order_acquire);
  if (is_placeholder_out) {
    *is_placeholder_out = is_placeholder;
  }
  if (late_bound_out) {
    *late_bound_out = is_placeholder && pipeline_layout_out &&
                      pipeline->late_bound_submission == command_processor_.GetCurrentSubmission();
  }
}

void VulkanPipelineCache::BindPendingPipelineLate(
    std::pair<const PipelineDescription, Pipeline>& pipeline) {
  const u64 submission = command_processor_.GetCurrentSubmission();
  if (pipeline.second.late_bound_submission == submission) {
    return;
  }
  pipeline.second.late_bound_submission = submission;
  late_bound_pipelines_.push_back(&pipeline);
  ++draw_pipeline_awaits_;
  REX_PERF_INC("pipelines_bound_late");
  std::lock_guard<std::mutex> lock(creation_request_lock_);
  creation_queue_.UpdateQueued(
      [&pipeline](const PipelineCreationArguments& request) {
        return request.pipeline == &pipeline;
      },
      [](PipelineCreationArguments& request) {
        request.priority = pipeline_priority::kPriorityAwaited;
      });
}

bool VulkanPipelineCache::TranslateAnalyzedShader(SPIRVShaderTranslator& translator,
                                                  VulkanShader::VulkanTranslation& translation) {
  REX_PROFILE_SCOPE("gpu");
  // Every return path must call MarkTranslated, or the shader is translated again on every draw.
  VulkanShader& shader = static_cast<VulkanShader&>(translation.GetShader());

  if (!translator.TranslateAnalyzedShader(translation)) {
    translation.MarkTranslated();
    REXGPU_FAIL(false, "Shader {:016X} translation failed, marking as ignored",
                shader.GetUcodeDataHash());
  }
  if (const std::string dump_path = command_processor_.GetXenosSettings().dump_shaders.Get();
      !dump_path.empty()) {
    translation.DumpTranslation(dump_path, "vulkan");
  }
  if (translation.GetOrCreateShaderModule() == VK_NULL_HANDLE) {
    translation.MarkTranslated();
    return false;
  }

  if (shader.EnterBindingLayoutUserUIDSetup()) {
    size_t texture_binding_layout_uid = kLayoutUIDEmpty;
    const std::vector<VulkanShader::TranslatedTextureBinding>& texture_bindings =
        shader.GetTextureBindingsAfterTranslation();
    size_t texture_binding_count = texture_bindings.size();
    if (texture_binding_count) {
      size_t texture_binding_layout_bytes =
          texture_binding_count * sizeof(*texture_bindings.data());
      u64 texture_binding_layout_hash =
          XXH3_64bits(texture_bindings.data(), texture_binding_layout_bytes);
      std::lock_guard<std::mutex> layouts_lock(layouts_mutex_);
      auto found_range = texture_binding_layout_map_.equal_range(texture_binding_layout_hash);
      for (auto it = found_range.first; it != found_range.second; ++it) {
        if (it->second.vector_span_length == texture_binding_count &&
            !std::memcmp(texture_binding_layouts_.data() + it->second.vector_span_offset,
                         texture_bindings.data(), texture_binding_layout_bytes)) {
          texture_binding_layout_uid = it->second.uid;
          break;
        }
      }
      if (texture_binding_layout_uid == kLayoutUIDEmpty) {
        static_assert(kLayoutUIDEmpty == 0,
                      "Layout UID is size + 1 because it's assumed that 0 is the UID for "
                      "an empty layout");
        texture_binding_layout_uid = texture_binding_layout_map_.size() + 1;
        LayoutUID new_uid;
        new_uid.uid = texture_binding_layout_uid;
        new_uid.vector_span_offset = texture_binding_layouts_.size();
        new_uid.vector_span_length = texture_binding_count;
        texture_binding_layouts_.resize(new_uid.vector_span_offset + texture_binding_count);
        std::memcpy(texture_binding_layouts_.data() + new_uid.vector_span_offset,
                    texture_bindings.data(), texture_binding_layout_bytes);
        texture_binding_layout_map_.emplace(texture_binding_layout_hash, new_uid);
      }
    }
    shader.SetTextureBindingLayoutUserUID(texture_binding_layout_uid);

    // Only the sampler count decides layout compatibility, fetch parameters are overrides.
    static_assert(kLayoutUIDEmpty == 0,
                  "Empty layout UID is assumed to be 0 because for bindful samplers, the "
                  "UID is their count");
    shader.SetSamplerBindingLayoutUserUID(shader.GetSamplerBindingsAfterTranslation().size());
    shader.PublishBindingLayoutUserUIDs();
  }

  translation.MarkTranslated();
  return true;
}

void VulkanPipelineCache::WritePipelineRenderTargetDescription(
    xenos::reg::RB_BLENDCONTROL blend_control, u32 write_mask,
    PipelineRenderTarget& render_target_out) const {
  if (write_mask) {
    REX_ASSERT((write_mask & ~static_cast<u32>(0b1111)) == 0);
    const bool constant_alpha_color_factors =
        command_processor_.GetVulkanDevice()->GetProperties().constantAlphaColorBlendFactors;
    render_target_out.src_color_blend_factor =
        GetColorBlendFactor(blend_control.color_srcblend, constant_alpha_color_factors);
    render_target_out.dst_color_blend_factor =
        GetColorBlendFactor(blend_control.color_destblend, constant_alpha_color_factors);
    render_target_out.color_blend_op = blend_control.color_comb_fcn;
    render_target_out.src_alpha_blend_factor = GetAlphaBlendFactor(blend_control.alpha_srcblend);
    render_target_out.dst_alpha_blend_factor = GetAlphaBlendFactor(blend_control.alpha_destblend);
    render_target_out.alpha_blend_op = blend_control.alpha_comb_fcn;
  } else {
    render_target_out.src_color_blend_factor = PipelineBlendFactor::kOne;
    render_target_out.dst_color_blend_factor = PipelineBlendFactor::kZero;
    render_target_out.color_blend_op = xenos::BlendOp::kAdd;
    render_target_out.src_alpha_blend_factor = PipelineBlendFactor::kOne;
    render_target_out.dst_alpha_blend_factor = PipelineBlendFactor::kZero;
    render_target_out.alpha_blend_op = xenos::BlendOp::kAdd;
  }
  render_target_out.color_write_mask = write_mask;
}

bool VulkanPipelineCache::GetCurrentStateDescription(
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader,
    const PrimitiveProcessor::ProcessingResult& primitive_processing_result,
    xenos::reg::RB_DEPTHCONTROL normalized_depth_control, u32 normalized_color_mask,
    VulkanRenderTargetCache::RenderPassKey render_pass_key,
    PipelineDescription& description_out) const {
  description_out.Reset();

  const gpu::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->GetProperties();

  const xenos::RegisterFile& regs = register_file_;
  auto pa_su_sc_mode_cntl = regs.Get<xenos::reg::PA_SU_SC_MODE_CNTL>();

  description_out.vertex_shader_hash = vertex_shader->GetShader().GetUcodeDataHash();
  description_out.vertex_shader_modification = vertex_shader->GetModification();
  SPIRVShaderTranslator::Modification vertex_shader_modification(
      description_out.vertex_shader_modification);
  Shader::HostVertexShaderType host_vertex_shader_type =
      vertex_shader_modification.vertex.host_vertex_shader_type;
  if (pixel_shader) {
    description_out.pixel_shader_hash = pixel_shader->GetShader().GetUcodeDataHash();
    description_out.pixel_shader_modification = pixel_shader->GetModification();
    SPIRVShaderTranslator::Modification pixel_shader_modification(
        description_out.pixel_shader_modification);
    description_out.sample_rate_shading = SPIRVShaderTranslator::IsSampleRateShading(
        pixel_shader_modification,
        render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock,
        pixel_shader->GetShader().IsDepthWritten());
  }
  description_out.render_pass_key = render_pass_key;
  description_out.depth_float24_convert = static_cast<u32>(
      !pixel_shader &&
      render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets &&
      (render_target_cache_.IsDepthFloat24ConvertedInPixelShader() ||
       render_target_cache_.IsDrawDepthFloat24Converted()));

  bool tessellated = primitive_processing_result.IsTessellated();
  PipelineGeometryShader geometry_shader = PipelineGeometryShader::kNone;
  PipelinePrimitiveTopology primitive_topology;
  if (tessellated) {
    switch (primitive_processing_result.host_primitive_type) {
      case xenos::PrimitiveType::kTriangleList:
      case xenos::PrimitiveType::kQuadList:
      case xenos::PrimitiveType::kTrianglePatch:
      case xenos::PrimitiveType::kQuadPatch:
        primitive_topology = PipelinePrimitiveTopology::kPatchList;
        break;
      default:
        return false;
    }
    description_out.tessellation_mode = primitive_processing_result.tessellation_mode;
  } else {
    if (host_vertex_shader_type == Shader::HostVertexShaderType::kPointListAsTriangleStrip ||
        host_vertex_shader_type == Shader::HostVertexShaderType::kRectangleListAsTriangleStrip) {
      if (primitive_processing_result.host_primitive_type != xenos::PrimitiveType::kTriangleStrip ||
          !primitive_processing_result.host_primitive_reset_enabled) {
        REX_ASSERT_ALWAYS();
        return false;
      }
      primitive_topology = PipelinePrimitiveTopology::kTriangleStrip;
    } else {
      switch (primitive_processing_result.host_primitive_type) {
        case xenos::PrimitiveType::kPointList:
          geometry_shader = PipelineGeometryShader::kPointList;
          primitive_topology = PipelinePrimitiveTopology::kPointList;
          break;
        case xenos::PrimitiveType::kLineList:
          primitive_topology = PipelinePrimitiveTopology::kLineList;
          break;
        case xenos::PrimitiveType::kLineStrip:
          primitive_topology = PipelinePrimitiveTopology::kLineStrip;
          break;
        case xenos::PrimitiveType::kTriangleList:
          primitive_topology = PipelinePrimitiveTopology::kTriangleList;
          break;
        case xenos::PrimitiveType::kTriangleFan:
          // Primitive processing converts triangle fans to triangle lists.
          REX_ASSERT_ALWAYS();
          return false;
        case xenos::PrimitiveType::kTriangleStrip:
          primitive_topology = PipelinePrimitiveTopology::kTriangleStrip;
          break;
        case xenos::PrimitiveType::kRectangleList:
          geometry_shader = PipelineGeometryShader::kRectangleList;
          primitive_topology = PipelinePrimitiveTopology::kTriangleList;
          break;
        case xenos::PrimitiveType::kQuadList:
          geometry_shader = PipelineGeometryShader::kQuadList;
          primitive_topology = PipelinePrimitiveTopology::kLineListWithAdjacency;
          break;
        default:
          return false;
      }
    }
  }
  description_out.geometry_shader = geometry_shader;
  description_out.primitive_topology = primitive_topology;
  description_out.primitive_restart = primitive_processing_result.host_primitive_reset_enabled;
  description_out.provoking_vertex_last = static_cast<u32>(draw_state::IsHostProvokingVertexLast(
      regs,
      pixel_shader &&
          SPIRVShaderTranslator::AreInterpolatorsFlat(
              SPIRVShaderTranslator::Modification(description_out.pixel_shader_modification),
              render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock),
      device_properties.SupportsProvokingVertexLastPerPipeline()));

  description_out.depth_clamp_enable =
      device_properties.depthClamp &&
      draw_state::GetDrawClipping(regs, command_processor_.GetXenosSettings().guard_band.Get(),
                                  GetDrawClippingHost(), false)
          .depth_clamped;

  // Tessellated patch draws are always polygonal, even when the major mode is not explicit.
  bool primitive_polygonal = tessellated ? true : draw_state::IsPrimitivePolygonal(regs);
  bool rasterization_enabled = draw_state::IsRasterizationDone(
      regs, primitive_polygonal, pixel_shader && pixel_shader->GetShader().GetMemExportEMWritten());
  if (!rasterization_enabled) {
    description_out.rasterizer_discard = 1;
    return true;
  }
  description_out.center_sample_locations =
      static_cast<u32>(render_target_cache_.IsDrawAtPixelCenter(regs, render_pass_key));
  if (primitive_polygonal) {
    // A polygon mode serves both faces, the lowest type (points lowest, triangles highest) wins.
    bool cull_front = pa_su_sc_mode_cntl.cull_front;
    bool cull_back = pa_su_sc_mode_cntl.cull_back;
    description_out.cull_front = cull_front;
    description_out.cull_back = cull_back;
    if (device_properties.fillModeNonSolid) {
      xenos::PolygonType polygon_type = xenos::PolygonType::kTriangles;
      if (!cull_front) {
        polygon_type = std::min(polygon_type, pa_su_sc_mode_cntl.polymode_front_ptype);
      }
      if (!cull_back) {
        polygon_type = std::min(polygon_type, pa_su_sc_mode_cntl.polymode_back_ptype);
      }
      if (pa_su_sc_mode_cntl.poly_mode != xenos::PolygonModeEnable::kDualMode) {
        polygon_type = xenos::PolygonType::kTriangles;
      }
      switch (polygon_type) {
        case xenos::PolygonType::kPoints:
        case xenos::PolygonType::kLines:
          description_out.polygon_mode = PipelinePolygonMode::kLine;
          break;
        case xenos::PolygonType::kTriangles:
          description_out.polygon_mode = PipelinePolygonMode::kFill;
          break;
        default:
          REX_UNHANDLED_CASE(polygon_type);
          return false;
      }
    } else {
      description_out.polygon_mode = PipelinePolygonMode::kFill;
    }
    description_out.front_face_clockwise = pa_su_sc_mode_cntl.face != 0;
  } else {
    description_out.polygon_mode = PipelinePolygonMode::kFill;
  }
  if (tessellated && command_processor_.GetVulkanSettings().tessellation_wireframe.Get() &&
      device_properties.fillModeNonSolid) {
    description_out.polygon_mode = PipelinePolygonMode::kLine;
  }

  if (render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    if (render_pass_key.depth_and_color_used & 1) {
      if (normalized_depth_control.z_enable) {
        description_out.depth_write_enable = normalized_depth_control.z_write_enable;
        description_out.depth_compare_op = normalized_depth_control.zfunc;
      } else {
        description_out.depth_compare_op = xenos::CompareFunction::kAlways;
      }
      if (normalized_depth_control.stencil_enable) {
        description_out.stencil_test_enable = 1;
        description_out.stencil_front_fail_op = normalized_depth_control.stencilfail;
        description_out.stencil_front_pass_op = normalized_depth_control.stencilzpass;
        description_out.stencil_front_depth_fail_op = normalized_depth_control.stencilzfail;
        description_out.stencil_front_compare_op = normalized_depth_control.stencilfunc;
        if (primitive_polygonal && normalized_depth_control.backface_enable) {
          description_out.stencil_back_fail_op = normalized_depth_control.stencilfail_bf;
          description_out.stencil_back_pass_op = normalized_depth_control.stencilzpass_bf;
          description_out.stencil_back_depth_fail_op = normalized_depth_control.stencilzfail_bf;
          description_out.stencil_back_compare_op = normalized_depth_control.stencilfunc_bf;
        } else {
          description_out.stencil_back_fail_op = description_out.stencil_front_fail_op;
          description_out.stencil_back_pass_op = description_out.stencil_front_pass_op;
          description_out.stencil_back_depth_fail_op = description_out.stencil_front_depth_fail_op;
          description_out.stencil_back_compare_op = description_out.stencil_front_compare_op;
        }
      }
    }

    u32 render_pass_color_rts = render_pass_key.depth_and_color_used >> 1;
    REX_ASSERT(device_properties.independentBlend);
    u32 render_pass_color_rts_remaining = render_pass_color_rts;
    u32 color_rt_index;
    while (rex::bit_scan_forward(render_pass_color_rts_remaining, &color_rt_index)) {
      render_pass_color_rts_remaining &= ~(static_cast<u32>(1) << color_rt_index);
      WritePipelineRenderTargetDescription(
          regs.Get<xenos::reg::RB_BLENDCONTROL>(
              xenos::reg::RB_BLENDCONTROL::kRTRegisterIndices[color_rt_index]),
          (normalized_color_mask >> (color_rt_index * 4)) & 0b1111,
          description_out.render_targets[color_rt_index]);
    }
  }

  return true;
}

bool VulkanPipelineCache::IsPipelineSupported(const PipelineDescription& description) const {
  VkShaderStageFlags vertex_shader_stage =
      Shader::IsHostVertexShaderTypeDomain(
          SPIRVShaderTranslator::Modification(description.vertex_shader_modification)
              .vertex.host_vertex_shader_type)
          ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT
          : VK_SHADER_STAGE_VERTEX_BIT;
  if (!(guest_shader_vertex_stages_ & vertex_shader_stage)) {
    return false;
  }

  const gpu::vulkan::VulkanDevice::Properties& device_properties =
      command_processor_.GetVulkanDevice()->GetProperties();

  if (!device_properties.geometryShader &&
      description.geometry_shader != PipelineGeometryShader::kNone) {
    return false;
  }

  // Stored pipelines may come from another device or cull distance emulation setting.
  const SPIRVShaderTranslator::Modification vertex_shader_modification(
      description.vertex_shader_modification);
  if ((!device_properties.shaderClipDistance &&
       vertex_shader_modification.GetVertexClipDistanceCount()) ||
      (!device_properties.shaderCullDistance &&
       vertex_shader_modification.GetVertexCullDistanceCount())) {
    return false;
  }

  if (description.primitive_topology == PipelinePrimitiveTopology::kTriangleFan) {
    return false;
  }

  if (description.provoking_vertex_last &&
      !device_properties.SupportsProvokingVertexLastPerPipeline()) {
    return false;
  }

  if (!device_properties.depthClamp && description.depth_clamp_enable) {
    return false;
  }

  if (!device_properties.pointPolygons && description.polygon_mode == PipelinePolygonMode::kPoint) {
    return false;
  }

  if (!device_properties.fillModeNonSolid &&
      description.polygon_mode != PipelinePolygonMode::kFill) {
    return false;
  }

  REX_ASSERT(device_properties.independentBlend);

  if (description.render_pass_key.color_float16_bits &&
      !render_target_cache_.IsFloat16RenderTargetBitsUsed()) {
    return false;
  }

  if (!device_properties.SupportsDualSourceBlend() && description.pixel_shader_hash &&
      render_target_cache_.GetPath() == RenderTargetCache::Path::kHostRenderTargets &&
      SPIRVShaderTranslator::Modification(description.pixel_shader_modification)
          .pixel.rt0_dual_source_blend) {
    return false;
  }

  // Stored flat interpolator copies must fit this device and come from the vertex shader.
  if (description.pixel_shader_hash) {
    const SPIRVShaderTranslator::Modification pixel_shader_modification(
        description.pixel_shader_modification);
    if (SPIRVShaderTranslator::AreInterpolatorsFlat(
            pixel_shader_modification,
            render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock)) {
      const u32 locations = 2 * rex::BitCount(pixel_shader_modification.pixel.interpolator_mask);
      const u32 max_output_components =
          vertex_shader_stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT
              ? device_properties.maxTessellationEvaluationOutputComponents
              : device_properties.maxVertexOutputComponents;
      if (description.geometry_shader != PipelineGeometryShader::kNone ||
          locations > max_output_components / 4 ||
          locations > device_properties.maxFragmentInputComponents / 4) {
        return false;
      }
    }
  }

  if (!device_properties.constantAlphaColorBlendFactors) {
    u32 color_rts_remaining = description.render_pass_key.depth_and_color_used >> 1;
    u32 color_rt_index;
    while (rex::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
      color_rts_remaining &= ~(static_cast<u32>(1) << color_rt_index);
      const PipelineRenderTarget& color_rt = description.render_targets[color_rt_index];
      if (color_rt.src_color_blend_factor == PipelineBlendFactor::kConstantAlpha ||
          color_rt.src_color_blend_factor == PipelineBlendFactor::kOneMinusConstantAlpha ||
          color_rt.dst_color_blend_factor == PipelineBlendFactor::kConstantAlpha ||
          color_rt.dst_color_blend_factor == PipelineBlendFactor::kOneMinusConstantAlpha) {
        return false;
      }
    }
  }

  return true;
}

u32 VulkanPipelineCache::GetTessellationPatchControlPointCount(
    Shader::HostVertexShaderType host_vertex_shader_type,
    xenos::TessellationMode tessellation_mode) {
  switch (tessellation_mode) {
    case xenos::TessellationMode::kDiscrete:
    case xenos::TessellationMode::kContinuous:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kTriangleDomainCPIndexed:
          return 3;
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return 1;
        case Shader::HostVertexShaderType::kQuadDomainCPIndexed:
          return 4;
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return 1;
        default:
          return 0;
      }
    case xenos::TessellationMode::kAdaptive:
      switch (host_vertex_shader_type) {
        case Shader::HostVertexShaderType::kTriangleDomainPatchIndexed:
          return 3;
        case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
          return 4;
        default:
          return 0;
      }
    default:
      return 0;
  }
}

VkShaderModule VulkanPipelineCache::GetTessellationVertexShader(bool adaptive) {
  bool& attempted = adaptive ? tessellation_adaptive_vertex_shader_attempted_
                             : tessellation_indexed_vertex_shader_attempted_;
  VkShaderModule& shader_module =
      adaptive ? tessellation_adaptive_vertex_shader_ : tessellation_indexed_vertex_shader_;
  if (attempted) {
    return shader_module;
  }
  attempted = true;

  std::vector<u32> shader_spirv;
  std::string compile_error;
  std::string source = adaptive ? GetTessellationAdaptiveVertexShaderGLSL()
                                : GetTessellationIndexedVertexShaderGLSL();
  if (!command_processor_.CompileGLSLToSPIRV(VK_SHADER_STAGE_VERTEX_BIT, source, shader_spirv,
                                             compile_error)) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to compile tessellation {} vertex "
        "shader: {}",
        adaptive ? "adaptive" : "indexed", compile_error);
    shader_module = VK_NULL_HANDLE;
    return shader_module;
  }

  shader_module = gpu::vulkan::objects::CreateShaderModule(
      command_processor_.GetVulkanDevice(), shader_spirv.data(), sizeof(u32) * shader_spirv.size());
  if (shader_module == VK_NULL_HANDLE) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to create tessellation {} vertex "
        "shader module",
        adaptive ? "adaptive" : "indexed");
  }
  return shader_module;
}

VkShaderModule VulkanPipelineCache::GetTessellationControlShader(
    Shader::HostVertexShaderType host_vertex_shader_type,
    xenos::TessellationMode tessellation_mode) {
  TessellationControlShaderKey key;
  key.host_vertex_shader_type = host_vertex_shader_type;
  key.tessellation_mode = tessellation_mode;
  auto it = tessellation_control_shaders_.find(key);
  if (it != tessellation_control_shaders_.end()) {
    return it->second;
  }

  u32 input_control_points =
      GetTessellationPatchControlPointCount(host_vertex_shader_type, tessellation_mode);
  u32 output_control_points = 0;
  if (tessellation_mode == xenos::TessellationMode::kAdaptive ||
      IsPatchIndexedHostVertexShaderType(host_vertex_shader_type)) {
    output_control_points = 1;
  } else if (IsTriangleDomainHostVertexShaderType(host_vertex_shader_type)) {
    output_control_points = 3;
  } else if (IsQuadDomainHostVertexShaderType(host_vertex_shader_type)) {
    output_control_points = 4;
  }
  if (!input_control_points || !output_control_points) {
    tessellation_control_shaders_.emplace(key, VK_NULL_HANDLE);
    return VK_NULL_HANDLE;
  }

  std::vector<u32> shader_spirv;
  std::string compile_error;
  std::string source = GetTessellationControlShaderGLSL(
      host_vertex_shader_type, tessellation_mode, input_control_points, output_control_points);
  if (!command_processor_.CompileGLSLToSPIRV(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, source,
                                             shader_spirv, compile_error)) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to compile tessellation control shader "
        "0x{:08X}: {}",
        key.key, compile_error);
    tessellation_control_shaders_.emplace(key, VK_NULL_HANDLE);
    return VK_NULL_HANDLE;
  }

  VkShaderModule shader_module = gpu::vulkan::objects::CreateShaderModule(
      command_processor_.GetVulkanDevice(), shader_spirv.data(), sizeof(u32) * shader_spirv.size());
  if (shader_module == VK_NULL_HANDLE) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to create tessellation control shader "
        "module 0x{:08X}",
        key.key);
  }
  tessellation_control_shaders_.emplace(key, shader_module);
  return shader_module;
}

bool VulkanPipelineCache::GetGeometryShaderKey(
    PipelineGeometryShader geometry_shader_type,
    SPIRVShaderTranslator::Modification vertex_shader_modification,
    SPIRVShaderTranslator::Modification pixel_shader_modification, GeometryShaderKey& key_out) {
  if (geometry_shader_type == PipelineGeometryShader::kNone) {
    return false;
  }
  // AsTriangleStrip host vertex shaders are the fallback for hosts without geometry shaders.
  if (vertex_shader_modification.vertex.host_vertex_shader_type ==
          Shader::HostVertexShaderType::kPointListAsTriangleStrip ||
      vertex_shader_modification.vertex.host_vertex_shader_type ==
          Shader::HostVertexShaderType::kRectangleListAsTriangleStrip) {
    REX_ASSERT_ALWAYS();
    return false;
  }
  GeometryShaderKey key;
  key.type = geometry_shader_type;
  key.interpolator_count = rex::BitCount(vertex_shader_modification.vertex.interpolator_mask);
  key.user_clip_plane_count = vertex_shader_modification.vertex.user_clip_plane_count;
  key.user_clip_plane_cull = vertex_shader_modification.vertex.user_clip_plane_cull;
  key.has_vertex_kill_and = vertex_shader_modification.vertex.vertex_kill_and;
  key.has_point_size = vertex_shader_modification.vertex.output_point_parameters;
  key.has_point_coordinates = pixel_shader_modification.pixel.param_gen_point;
  key.point_ps_ucp_mode = vertex_shader_modification.vertex.point_ps_ucp_mode;
  key.cull_distances_as_clip = vertex_shader_modification.vertex.cull_distances_as_clip;
  key.z_clip_distances = vertex_shader_modification.vertex.z_clip_distances;
  key.guard_band_clip_distances = vertex_shader_modification.vertex.guard_band_clip_distances;
  key.discard_band_cull_distances = vertex_shader_modification.vertex.discard_band_cull_distances;
  key_out = key;
  return true;
}

VkShaderModule VulkanPipelineCache::GetGeometryShader(GeometryShaderKey key) {
  auto it = geometry_shaders_.find(key);
  if (it != geometry_shaders_.end()) {
    return it->second;
  }

  std::vector<spv::Id> id_vector_temp;
  std::vector<unsigned int> uint_vector_temp;

  spv::ExecutionMode input_primitive_execution_mode = static_cast<spv::ExecutionMode>(0);
  u32 input_primitive_vertex_count = 0;
  spv::ExecutionMode output_primitive_execution_mode = static_cast<spv::ExecutionMode>(0);
  u32 output_max_vertices = 0;
  switch (key.type) {
    case PipelineGeometryShader::kPointList:
      input_primitive_execution_mode = spv::ExecutionModeInputPoints;
      input_primitive_vertex_count = 1;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    case PipelineGeometryShader::kRectangleList:
      input_primitive_execution_mode = spv::ExecutionModeTriangles;
      input_primitive_vertex_count = 3;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    case PipelineGeometryShader::kQuadList:
      input_primitive_execution_mode = spv::ExecutionModeInputLinesAdjacency;
      input_primitive_vertex_count = 4;
      output_primitive_execution_mode = spv::ExecutionModeOutputTriangleStrip;
      output_max_vertices = 4;
      break;
    default:
      REX_UNHANDLED_CASE(key.type);
  }

  const GeometryShaderDistanceCounts distance_counts = GetGeometryShaderDistanceCounts(
      key.type == PipelineGeometryShader::kPointList, key.user_clip_plane_count,
      key.user_clip_plane_cull != 0, key.has_vertex_kill_and != 0, key.point_ps_ucp_mode,
      key.cull_distances_as_clip != 0,
      (key.z_clip_distances ? 2 : 0) + (key.guard_band_clip_distances ? 4 : 0),
      key.discard_band_cull_distances != 0);
  u32 clip_distance_count = distance_counts.clip_distance_count;
  u32 user_clip_distance_count = distance_counts.user_clip_distance_count;
  u32 user_cull_distance_count = distance_counts.user_cull_distance_count;
  u32 cull_distance_count = distance_counts.cull_distance_count;
  u32 input_clip_distance_count = distance_counts.input_clip_distance_count;
  u32 input_cull_distance_count = distance_counts.input_cull_distance_count;
  u32 input_cull_distance_first = distance_counts.input_cull_distance_first;
  bool point_recalculate_clip_distances = distance_counts.point_recalculate_clip_distances;
  bool point_recalculate_cull_distances = distance_counts.point_recalculate_cull_distances;

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Properties& device_properties = vulkan_device->GetProperties();
  const gpu::vulkan::VulkanDevice::Extensions& device_extensions = vulkan_device->GetExtensions();
  spv::SpvBuildLogger builder_logger;
  spv::SpvBuildLogger* builder_logger_ptr = nullptr;
  spv::SpvVersion spirv_version;
  if (device_properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 2, 0)) {
    spirv_version = spv::Spv_1_5;
  } else if (device_extensions.ext_1_2_KHR_spirv_1_4) {
    spirv_version = spv::Spv_1_4;
  } else if (device_properties.apiVersion >= VK_MAKE_API_VERSION(0, 1, 1, 0)) {
    spirv_version = spv::Spv_1_3;
  } else {
    spirv_version = spv::Spv_1_0;
    builder_logger_ptr = &builder_logger;
  }
  SPIRVBuilder builder(spirv_version, (SPIRVShaderTranslator::kSPIRVMagicToolID << 16) | 1,
                       builder_logger_ptr);
  builder.addCapability(spv::CapabilityGeometry);
  if (input_clip_distance_count) {
    builder.addCapability(spv::CapabilityClipDistance);
  }
  if (input_cull_distance_count) {
    builder.addCapability(spv::CapabilityCullDistance);
  }
  bool denorm_flush_to_zero_float32 = device_properties.shaderDenormFlushToZeroFloat32;
  bool signed_zero_inf_nan_preserve_float32 =
      device_properties.shaderSignedZeroInfNanPreserveFloat32;
  bool rounding_mode_rte_float32 = device_properties.shaderRoundingModeRTEFloat32;
  if (spirv_version < spv::Spv_1_4) {
    if (denorm_flush_to_zero_float32 || signed_zero_inf_nan_preserve_float32 ||
        rounding_mode_rte_float32) {
      builder.addExtension("SPV_KHR_float_controls");
    }
  }
  builder.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
  builder.setSource(spv::SourceLanguageUnknown, 0);

  std::vector<spv::Id> main_interface;

  spv::Id type_void = builder.makeVoidType();
  spv::Id type_bool = builder.makeBoolType();
  spv::Id type_bool4 = builder.makeVectorType(type_bool, 4);
  spv::Id type_int = builder.makeIntType(32);
  spv::Id type_float = builder.makeFloatType(32);
  spv::Id type_float2 = builder.makeVectorType(type_float, 2);
  spv::Id type_float3 = builder.makeVectorType(type_float, 3);
  spv::Id type_float4 = builder.makeVectorType(type_float, 4);
  spv::Id type_float4_array_6 =
      builder.makeArrayType(type_float4, builder.makeUintConstant(6), sizeof(f32) * 4);
  builder.addDecoration(type_float4_array_6, spv::DecorationArrayStride, sizeof(f32) * 4);
  spv::Id type_clip_distances =
      clip_distance_count
          ? builder.makeArrayType(type_float, builder.makeUintConstant(clip_distance_count), 0)
          : spv::NoType;
  spv::Id type_in_clip_distances =
      input_clip_distance_count == clip_distance_count
          ? type_clip_distances
          : builder.makeArrayType(type_float, builder.makeUintConstant(input_clip_distance_count),
                                  0);
  spv::Id type_cull_distances =
      input_cull_distance_count
          ? builder.makeArrayType(type_float, builder.makeUintConstant(input_cull_distance_count),
                                  0)
          : spv::NoType;

  enum PointConstant : u8 {
    kPointConstantConstantDiameter,
    kPointConstantScreenDiameterToNdcRadius,
    kPointConstantNdcScale,
    kPointConstantNdcOffset,
    kPointConstantUserClipPlanes,
    kPointConstantCount,
  };
  spv::Id type_system_constants = spv::NoType;
  if (key.type == PipelineGeometryShader::kPointList) {
    id_vector_temp.clear();
    id_vector_temp.resize(kPointConstantCount);
    id_vector_temp[kPointConstantConstantDiameter] = type_float2;
    id_vector_temp[kPointConstantScreenDiameterToNdcRadius] = type_float2;
    id_vector_temp[kPointConstantNdcScale] = type_float3;
    id_vector_temp[kPointConstantNdcOffset] = type_float3;
    id_vector_temp[kPointConstantUserClipPlanes] = type_float4_array_6;
    type_system_constants = builder.makeStructType(id_vector_temp, "XeSystemConstants");
    builder.addMemberName(type_system_constants, kPointConstantConstantDiameter,
                          "point_constant_diameter");
    builder.addMemberDecoration(type_system_constants, kPointConstantConstantDiameter,
                                spv::DecorationOffset,
                                static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants,
                                                          point_constant_diameter)));
    builder.addMemberName(type_system_constants, kPointConstantScreenDiameterToNdcRadius,
                          "point_screen_diameter_to_ndc_radius");
    builder.addMemberDecoration(type_system_constants, kPointConstantScreenDiameterToNdcRadius,
                                spv::DecorationOffset,
                                static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants,
                                                          point_screen_diameter_to_ndc_radius)));
    builder.addMemberName(type_system_constants, kPointConstantNdcScale, "ndc_scale");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantNdcScale, spv::DecorationOffset,
        static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants, ndc_scale)));
    builder.addMemberName(type_system_constants, kPointConstantNdcOffset, "ndc_offset");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantNdcOffset, spv::DecorationOffset,
        static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants, ndc_offset)));
    builder.addMemberName(type_system_constants, kPointConstantUserClipPlanes, "user_clip_planes");
    builder.addMemberDecoration(
        type_system_constants, kPointConstantUserClipPlanes, spv::DecorationOffset,
        static_cast<int>(offsetof(SPIRVShaderTranslator::SystemConstants, user_clip_planes)));
  }
  spv::Id uniform_system_constants = spv::NoResult;
  if (type_system_constants != spv::NoType) {
    builder.addDecoration(type_system_constants, spv::DecorationBlock);
    uniform_system_constants =
        builder.createVariable(spv::NoPrecision, spv::StorageClassUniform, type_system_constants,
                               "xe_uniform_system_constants");
    builder.addDecoration(uniform_system_constants, spv::DecorationDescriptorSet,
                          static_cast<int>(SPIRVShaderTranslator::kDescriptorSetConstants));
    builder.addDecoration(uniform_system_constants, spv::DecorationBinding,
                          static_cast<int>(SPIRVShaderTranslator::kConstantBufferSystem));
    main_interface.push_back(uniform_system_constants);
  }

  spv::Id const_input_primitive_vertex_count =
      builder.makeUintConstant(input_primitive_vertex_count);

  id_vector_temp.clear();
  i32 member_in_gl_per_vertex_position = static_cast<i32>(id_vector_temp.size());
  id_vector_temp.push_back(type_float4);
  spv::Id const_member_in_gl_per_vertex_position =
      builder.makeIntConstant(member_in_gl_per_vertex_position);
  i32 member_in_gl_per_vertex_clip_distance = -1;
  spv::Id const_member_in_gl_per_vertex_clip_distance = spv::NoResult;
  if (input_clip_distance_count) {
    member_in_gl_per_vertex_clip_distance = static_cast<i32>(id_vector_temp.size());
    id_vector_temp.push_back(type_in_clip_distances);
    const_member_in_gl_per_vertex_clip_distance =
        builder.makeIntConstant(member_in_gl_per_vertex_clip_distance);
  }
  i32 member_in_gl_per_vertex_cull_distance = -1;
  if (input_cull_distance_count) {
    member_in_gl_per_vertex_cull_distance = static_cast<i32>(id_vector_temp.size());
    id_vector_temp.push_back(type_cull_distances);
  }
  spv::Id type_struct_in_gl_per_vertex = builder.makeStructType(id_vector_temp, "gl_PerVertex");
  builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_position,
                        "gl_Position");
  builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_position,
                              spv::DecorationBuiltIn, spv::BuiltInPosition);
  if (input_clip_distance_count) {
    builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_clip_distance,
                          "gl_ClipDistance");
    builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_clip_distance,
                                spv::DecorationBuiltIn, spv::BuiltInClipDistance);
  }
  if (input_cull_distance_count) {
    builder.addMemberName(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_cull_distance,
                          "gl_CullDistance");
    builder.addMemberDecoration(type_struct_in_gl_per_vertex, member_in_gl_per_vertex_cull_distance,
                                spv::DecorationBuiltIn, spv::BuiltInCullDistance);
  }
  builder.addDecoration(type_struct_in_gl_per_vertex, spv::DecorationBlock);
  spv::Id type_array_in_gl_per_vertex =
      builder.makeArrayType(type_struct_in_gl_per_vertex, const_input_primitive_vertex_count, 0);
  spv::Id in_gl_per_vertex = builder.createVariable(spv::NoPrecision, spv::StorageClassInput,
                                                    type_array_in_gl_per_vertex, "gl_in");
  main_interface.push_back(in_gl_per_vertex);
  // The input clip distances that clip, as the output gl_ClipDistance type.
  auto load_input_clip_distances = [&](spv::Id vertex_index) {
    if (input_clip_distance_count == clip_distance_count) {
      id_vector_temp.clear();
      id_vector_temp.push_back(vertex_index);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
      return builder.createLoad(
          builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision);
    }
    std::vector<spv::Id> clip_distances;
    clip_distances.reserve(clip_distance_count);
    for (u32 i = 0; i < clip_distance_count; ++i) {
      id_vector_temp.clear();
      id_vector_temp.push_back(vertex_index);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
      id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(i)));
      clip_distances.push_back(builder.createLoad(
          builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision));
    }
    return builder.createCompositeConstruct(type_clip_distances, clip_distances);
  };

  u32 output_location = 0;

  std::array<spv::Id, xenos::kMaxInterpolators> out_interpolators;
  for (u32 i = 0; i < key.interpolator_count; ++i) {
    spv::Id out_interpolator =
        builder.createVariable(spv::NoPrecision, spv::StorageClassOutput, type_float4,
                               std::format("xe_out_interpolator_{}", i).c_str());
    out_interpolators[i] = out_interpolator;
    builder.addDecoration(out_interpolator, spv::DecorationLocation,
                          static_cast<int>(output_location));
    builder.addDecoration(out_interpolator, spv::DecorationInvariant);
    main_interface.push_back(out_interpolator);
    ++output_location;
  }

  spv::Id out_point_coordinates = spv::NoResult;
  if (key.has_point_coordinates) {
    out_point_coordinates = builder.createVariable(spv::NoPrecision, spv::StorageClassOutput,
                                                   type_float2, "xe_out_point_coordinates");
    builder.addDecoration(out_point_coordinates, spv::DecorationLocation,
                          static_cast<int>(output_location));
    builder.addDecoration(out_point_coordinates, spv::DecorationInvariant);
    main_interface.push_back(out_point_coordinates);
    ++output_location;
  }

  u32 input_location = 0;

  std::array<spv::Id, xenos::kMaxInterpolators> in_interpolators;
  for (u32 i = 0; i < key.interpolator_count; ++i) {
    spv::Id in_interpolator = builder.createVariable(
        spv::NoPrecision, spv::StorageClassInput,
        builder.makeArrayType(type_float4, const_input_primitive_vertex_count, 0),
        std::format("xe_in_interpolator_{}", i).c_str());
    in_interpolators[i] = in_interpolator;
    builder.addDecoration(in_interpolator, spv::DecorationLocation,
                          static_cast<int>(input_location));
    main_interface.push_back(in_interpolator);
    ++input_location;
  }

  spv::Id in_point_size = spv::NoResult;
  if (key.has_point_size) {
    in_point_size = builder.createVariable(
        spv::NoPrecision, spv::StorageClassInput,
        builder.makeArrayType(type_float, const_input_primitive_vertex_count, 0),
        "xe_in_point_size");
    builder.addDecoration(in_point_size, spv::DecorationLocation, static_cast<int>(input_location));
    main_interface.push_back(in_point_size);
    ++input_location;
  }

  id_vector_temp.clear();
  i32 member_out_gl_per_vertex_position = static_cast<i32>(id_vector_temp.size());
  id_vector_temp.push_back(type_float4);
  spv::Id const_member_out_gl_per_vertex_position =
      builder.makeIntConstant(member_out_gl_per_vertex_position);
  i32 member_out_gl_per_vertex_clip_distance = -1;
  spv::Id const_member_out_gl_per_vertex_clip_distance = spv::NoResult;
  if (clip_distance_count) {
    member_out_gl_per_vertex_clip_distance = static_cast<i32>(id_vector_temp.size());
    id_vector_temp.push_back(type_clip_distances);
    const_member_out_gl_per_vertex_clip_distance =
        builder.makeIntConstant(member_out_gl_per_vertex_clip_distance);
  }
  spv::Id type_struct_out_gl_per_vertex = builder.makeStructType(id_vector_temp, "gl_PerVertex");
  builder.addMemberName(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_position,
                        "gl_Position");
  builder.addMemberDecoration(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_position,
                              spv::DecorationBuiltIn, spv::BuiltInPosition);
  if (clip_distance_count) {
    builder.addMemberName(type_struct_out_gl_per_vertex, member_out_gl_per_vertex_clip_distance,
                          "gl_ClipDistance");
    builder.addMemberDecoration(type_struct_out_gl_per_vertex,
                                member_out_gl_per_vertex_clip_distance, spv::DecorationBuiltIn,
                                spv::BuiltInClipDistance);
  }
  builder.addDecoration(type_struct_out_gl_per_vertex, spv::DecorationBlock);
  spv::Id out_gl_per_vertex = builder.createVariable(spv::NoPrecision, spv::StorageClassOutput,
                                                     type_struct_out_gl_per_vertex, "");
  builder.addDecoration(out_gl_per_vertex, spv::DecorationInvariant);
  main_interface.push_back(out_gl_per_vertex);

  std::vector<spv::Id> main_param_types;
  std::vector<std::vector<spv::Decoration>> main_precisions;
  spv::Block* main_entry;
  spv::Function* main_function = builder.makeFunctionEntry(
      spv::NoPrecision, type_void, "main", main_param_types, main_precisions, &main_entry);
  spv::Instruction* entry_point =
      builder.addEntryPoint(spv::ExecutionModelGeometry, main_function, "main");
  for (spv::Id interface_id : main_interface) {
    entry_point->addIdOperand(interface_id);
  }
  builder.addExecutionMode(main_function, input_primitive_execution_mode);
  builder.addExecutionMode(main_function, spv::ExecutionModeInvocations, 1);
  builder.addExecutionMode(main_function, output_primitive_execution_mode);
  builder.addExecutionMode(main_function, spv::ExecutionModeOutputVertices,
                           static_cast<int>(output_max_vertices));
  if (denorm_flush_to_zero_float32) {
    builder.addCapability(spv::CapabilityDenormFlushToZero);
    builder.addExecutionMode(main_function, spv::ExecutionModeDenormFlushToZero, 32);
  }
  if (signed_zero_inf_nan_preserve_float32) {
    builder.addCapability(spv::CapabilitySignedZeroInfNanPreserve);
    builder.addExecutionMode(main_function, spv::ExecutionModeSignedZeroInfNanPreserve, 32);
  }
  if (rounding_mode_rte_float32) {
    builder.addCapability(spv::CapabilityRoundingModeRTE);
    builder.addExecutionMode(main_function, spv::ExecutionModeRoundingModeRTE, 32);
  }

  // After every OpEmitVertex all output variables are undefined.

  // Discard the primitive when any vertex position is NaN, which emulates vertex kill with OR.
  for (u32 i = 0; i < input_primitive_vertex_count; ++i) {
    id_vector_temp.clear();
    id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(i)));
    id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
    spv::Id position_is_nan = builder.createUnaryOp(
        spv::OpAny, type_bool,
        builder.createUnaryOp(
            spv::OpIsNan, type_bool4,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision)));
    spv::Block& discard_predecessor = *builder.getBuildPoint();
    spv::Block& discard_then_block = builder.makeNewBlock();
    spv::Block& discard_merge_block = builder.makeNewBlock();
    builder.createSelectionMerge(&discard_merge_block, spv::SelectionControlDontFlattenMask);
    {
      std::unique_ptr<spv::Instruction> branch_conditional_op(
          std::make_unique<spv::Instruction>(spv::OpBranchConditional));
      branch_conditional_op->addIdOperand(position_is_nan);
      branch_conditional_op->addIdOperand(discard_then_block.getId());
      branch_conditional_op->addIdOperand(discard_merge_block.getId());
      branch_conditional_op->addImmediateOperand(1);
      branch_conditional_op->addImmediateOperand(2);
      discard_predecessor.addInstruction(std::move(branch_conditional_op));
    }
    discard_then_block.addPredecessor(&discard_predecessor);
    discard_merge_block.addPredecessor(&discard_predecessor);
    builder.setBuildPoint(&discard_then_block);
    builder.createNoResultOp(spv::OpReturn);
    builder.setBuildPoint(&discard_merge_block);
  }

  // Cull if any one cull distance is < 0 at every vertex. Point lists with ps_ucp_mode 3 compute
  // user cull plane distances per expanded vertex later. Rectangle lists test only their 3 input
  // vertices, not the derived v3, so one inside a user plane only at v3 is culled (as on D3D12).
  if (cull_distance_count) {
    // With cull_distances_as_clip they follow the clip distances in gl_ClipDistance.
    spv::Id const_member_in_gl_per_vertex_cull_distance =
        builder.makeIntConstant(input_cull_distance_count ? member_in_gl_per_vertex_cull_distance
                                                          : member_in_gl_per_vertex_clip_distance);
    spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
    spv::Id cull_condition = spv::NoResult;
    u32 cull_distance_start = point_recalculate_cull_distances ? user_cull_distance_count : 0;
    if (cull_distance_start < cull_distance_count) {
      cull_condition = BuildPrimitiveCullCondition(
          builder, cull_distance_start, cull_distance_count, input_primitive_vertex_count,
          [&](u32 i, u32 j) {
            id_vector_temp.clear();
            id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(j)));
            id_vector_temp.push_back(const_member_in_gl_per_vertex_cull_distance);
            id_vector_temp.push_back(
                builder.makeIntConstant(static_cast<i32>(input_cull_distance_first + i)));
            return builder.createBinOp(
                spv::OpFOrdLessThan, type_bool,
                builder.createLoad(builder.createAccessChain(spv::StorageClassInput,
                                                             in_gl_per_vertex, id_vector_temp),
                                   spv::NoPrecision),
                const_float_0);
          });
      REX_ASSERT(cull_condition != spv::NoResult);
      spv::Block& discard_predecessor = *builder.getBuildPoint();
      spv::Block& discard_then_block = builder.makeNewBlock();
      spv::Block& discard_merge_block = builder.makeNewBlock();
      builder.createSelectionMerge(&discard_merge_block, spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> branch_conditional_op(
            std::make_unique<spv::Instruction>(spv::OpBranchConditional));
        branch_conditional_op->addIdOperand(cull_condition);
        branch_conditional_op->addIdOperand(discard_then_block.getId());
        branch_conditional_op->addIdOperand(discard_merge_block.getId());
        branch_conditional_op->addImmediateOperand(1);
        branch_conditional_op->addImmediateOperand(2);
        discard_predecessor.addInstruction(std::move(branch_conditional_op));
      }
      discard_then_block.addPredecessor(&discard_predecessor);
      discard_merge_block.addPredecessor(&discard_predecessor);
      builder.setBuildPoint(&discard_then_block);
      builder.createNoResultOp(spv::OpReturn);
      builder.setBuildPoint(&discard_merge_block);
    }
  }

  switch (key.type) {
    case PipelineGeometryShader::kPointList: {
      // Expand the point sprite with left to right, top to bottom UVs.

      spv::Id const_int_0 = builder.makeIntConstant(0);
      spv::Id const_int_1 = builder.makeIntConstant(1);
      spv::Id const_float_0 = builder.makeFloatConstant(0.0f);

      id_vector_temp.clear();
      id_vector_temp.push_back(
          builder.makeIntConstant(static_cast<i32>(kPointConstantConstantDiameter)));
      id_vector_temp.push_back(const_int_0);
      spv::Id point_guest_diameter_x =
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision);
      id_vector_temp.back() = const_int_1;
      spv::Id point_guest_diameter_y =
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision);
      if (key.has_point_size) {
        // Nonnegative means the translated vertex shader wrote it, the header default is -1.0.
        id_vector_temp.clear();
        id_vector_temp.push_back(const_int_0);
        spv::Id point_vertex_diameter = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_point_size, id_vector_temp),
            spv::NoPrecision);
        spv::Id point_vertex_diameter_written = builder.createBinOp(
            spv::OpFOrdGreaterThanEqual, type_bool, point_vertex_diameter, const_float_0);
        point_guest_diameter_x =
            builder.createTriOp(spv::OpSelect, type_float, point_vertex_diameter_written,
                                point_vertex_diameter, point_guest_diameter_x);
        point_guest_diameter_y =
            builder.createTriOp(spv::OpSelect, type_float, point_vertex_diameter_written,
                                point_vertex_diameter, point_guest_diameter_y);
      }

      // Zero size points are discarded early, point lists may run as compute with memexport.
      spv::Id point_size_not_zero =
          builder.createBinOp(spv::OpLogicalAnd, type_bool,
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  point_guest_diameter_x, const_float_0),
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  point_guest_diameter_y, const_float_0));
      spv::Block& point_size_zero_predecessor = *builder.getBuildPoint();
      spv::Block& point_size_zero_then_block = builder.makeNewBlock();
      spv::Block& point_size_zero_merge_block = builder.makeNewBlock();
      builder.createSelectionMerge(&point_size_zero_merge_block,
                                   spv::SelectionControlDontFlattenMask);
      {
        std::unique_ptr<spv::Instruction> branch_conditional_op(
            std::make_unique<spv::Instruction>(spv::OpBranchConditional));
        branch_conditional_op->addIdOperand(point_size_not_zero);
        branch_conditional_op->addIdOperand(point_size_zero_merge_block.getId());
        branch_conditional_op->addIdOperand(point_size_zero_then_block.getId());
        branch_conditional_op->addImmediateOperand(2);
        branch_conditional_op->addImmediateOperand(1);
        point_size_zero_predecessor.addInstruction(std::move(branch_conditional_op));
      }
      point_size_zero_then_block.addPredecessor(&point_size_zero_predecessor);
      point_size_zero_merge_block.addPredecessor(&point_size_zero_predecessor);
      builder.setBuildPoint(&point_size_zero_then_block);
      builder.createNoResultOp(spv::OpReturn);
      builder.setBuildPoint(&point_size_zero_merge_block);

      // Convert the diameter in guest screen coordinates to NDC radius, then to clip space by W.
      id_vector_temp.clear();
      id_vector_temp.push_back(
          builder.makeIntConstant(static_cast<i32>(kPointConstantScreenDiameterToNdcRadius)));
      id_vector_temp.push_back(const_int_0);
      spv::Id point_radius_x = builder.CreateNoContractionBinOp(
          spv::OpFMul, type_float, point_guest_diameter_x,
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision));
      id_vector_temp.back() = const_int_1;
      spv::Id point_radius_y = builder.CreateNoContractionBinOp(
          spv::OpFMul, type_float, point_guest_diameter_y,
          builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                       uniform_system_constants, id_vector_temp),
                             spv::NoPrecision));
      id_vector_temp.clear();
      id_vector_temp.push_back(const_int_0);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
      spv::Id point_position = builder.createLoad(
          builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision);
      spv::Id point_w = builder.createCompositeExtract(point_position, type_float, 3);
      point_radius_x =
          builder.CreateNoContractionBinOp(spv::OpFMul, type_float, point_radius_x, point_w);
      point_radius_y =
          builder.CreateNoContractionBinOp(spv::OpFMul, type_float, point_radius_y, point_w);

      std::array<spv::Id, xenos::kMaxInterpolators> point_interpolators;
      id_vector_temp.clear();
      id_vector_temp.push_back(const_int_0);
      for (u32 i = 0; i < key.interpolator_count; ++i) {
        point_interpolators[i] = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_interpolators[i], id_vector_temp),
            spv::NoPrecision);
      }
      spv::Id point_x = builder.createCompositeExtract(point_position, type_float, 0);
      spv::Id point_y = builder.createCompositeExtract(point_position, type_float, 1);
      std::array<spv::Id, 2> point_edge_x, point_edge_y;
      for (u32 i = 0; i < 2; ++i) {
        spv::Op point_radius_add_op = i ? spv::OpFAdd : spv::OpFSub;
        point_edge_x[i] = builder.CreateNoContractionBinOp(point_radius_add_op, type_float, point_x,
                                                           point_radius_x);
        point_edge_y[i] = builder.CreateNoContractionBinOp(point_radius_add_op, type_float, point_y,
                                                           point_radius_y);
      };
      spv::Id point_z = builder.createCompositeExtract(point_position, type_float, 2);
      spv::Id point_clip_distances = spv::NoResult;
      std::vector<spv::Id> point_user_clip_planes;
      point_user_clip_planes.reserve(6);
      spv::Id point_ndc_scale = spv::NoResult;
      spv::Id point_ndc_offset = spv::NoResult;
      if (point_recalculate_clip_distances || point_recalculate_cull_distances) {
        id_vector_temp.clear();
        id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(kPointConstantNdcScale)));
        point_ndc_scale =
            builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                         uniform_system_constants, id_vector_temp),
                               spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(
            builder.makeIntConstant(static_cast<i32>(kPointConstantNdcOffset)));
        point_ndc_offset =
            builder.createLoad(builder.createAccessChain(spv::StorageClassUniform,
                                                         uniform_system_constants, id_vector_temp),
                               spv::NoPrecision);
        u32 point_user_clip_plane_count =
            point_recalculate_cull_distances ? user_cull_distance_count : user_clip_distance_count;
        for (u32 i = 0; i < point_user_clip_plane_count; ++i) {
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.makeIntConstant(static_cast<i32>(kPointConstantUserClipPlanes)));
          id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(i)));
          point_user_clip_planes.push_back(builder.createLoad(
              builder.createAccessChain(spv::StorageClassUniform, uniform_system_constants,
                                        id_vector_temp),
              spv::NoPrecision));
        }
      }
      if (clip_distance_count && !point_recalculate_clip_distances) {
        point_clip_distances = load_input_clip_distances(const_int_0);
      }

      if (point_recalculate_cull_distances) {
        std::array<spv::Id, 4> point_guest_positions;
        for (u32 i = 0; i < 4; ++i) {
          u32 point_vertex_x = i >> 1;
          u32 point_vertex_y = i & 1;
          id_vector_temp.clear();
          id_vector_temp.push_back(point_edge_x[point_vertex_x]);
          id_vector_temp.push_back(point_edge_y[point_vertex_y]);
          id_vector_temp.push_back(point_z);
          id_vector_temp.push_back(point_w);
          spv::Id point_vertex_position =
              builder.createCompositeConstruct(type_float4, id_vector_temp);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 2));
          spv::Id point_vertex_position_xyz =
              builder.createCompositeConstruct(type_float3, id_vector_temp);
          spv::Id point_guest_position_xyz = builder.CreateNoContractionBinOp(
              spv::OpFSub, type_float3, point_vertex_position_xyz,
              builder.CreateNoContractionBinOp(spv::OpVectorTimesScalar, type_float3,
                                               point_ndc_offset, point_w));
          point_guest_position_xyz = builder.CreateNoContractionBinOp(
              spv::OpFDiv, type_float3, point_guest_position_xyz, point_ndc_scale);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 2));
          id_vector_temp.push_back(point_w);
          point_guest_positions[i] = builder.createCompositeConstruct(type_float4, id_vector_temp);
        }
        spv::Id point_cull_condition = spv::NoResult;
        for (u32 i = 0; i < user_cull_distance_count; ++i) {
          spv::Id point_plane_cull_condition = spv::NoResult;
          for (u32 j = 0; j < 4; ++j) {
            spv::Id point_distance_is_negative = builder.createBinOp(
                spv::OpFOrdLessThan, type_bool,
                builder.createBinOp(spv::OpDot, type_float, point_guest_positions[j],
                                    point_user_clip_planes[i]),
                const_float_0);
            if (point_plane_cull_condition != spv::NoResult) {
              point_plane_cull_condition =
                  builder.createBinOp(spv::OpLogicalAnd, type_bool, point_plane_cull_condition,
                                      point_distance_is_negative);
            } else {
              point_plane_cull_condition = point_distance_is_negative;
            }
          }
          if (point_cull_condition != spv::NoResult) {
            point_cull_condition = builder.createBinOp(
                spv::OpLogicalOr, type_bool, point_cull_condition, point_plane_cull_condition);
          } else {
            point_cull_condition = point_plane_cull_condition;
          }
        }
        REX_ASSERT(point_cull_condition != spv::NoResult);
        spv::Block& point_cull_predecessor = *builder.getBuildPoint();
        spv::Block& point_cull_then_block = builder.makeNewBlock();
        spv::Block& point_cull_merge_block = builder.makeNewBlock();
        builder.createSelectionMerge(&point_cull_merge_block, spv::SelectionControlDontFlattenMask);
        {
          std::unique_ptr<spv::Instruction> branch_conditional_op(
              std::make_unique<spv::Instruction>(spv::OpBranchConditional));
          branch_conditional_op->addIdOperand(point_cull_condition);
          branch_conditional_op->addIdOperand(point_cull_then_block.getId());
          branch_conditional_op->addIdOperand(point_cull_merge_block.getId());
          branch_conditional_op->addImmediateOperand(1);
          branch_conditional_op->addImmediateOperand(2);
          point_cull_predecessor.addInstruction(std::move(branch_conditional_op));
        }
        point_cull_then_block.addPredecessor(&point_cull_predecessor);
        point_cull_merge_block.addPredecessor(&point_cull_predecessor);
        builder.setBuildPoint(&point_cull_then_block);
        builder.createNoResultOp(spv::OpReturn);
        builder.setBuildPoint(&point_cull_merge_block);
      }

      for (u32 i = 0; i < 4; ++i) {
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(point_interpolators[j], out_interpolators[j]);
        }
        // Top left, bottom left, top right, bottom right order, face winding is ignored for points.
        u32 point_vertex_x = i >> 1;
        u32 point_vertex_y = i & 1;
        if (key.has_point_coordinates) {
          id_vector_temp.clear();
          id_vector_temp.push_back(builder.makeFloatConstant(static_cast<f32>(point_vertex_x)));
          id_vector_temp.push_back(builder.makeFloatConstant(static_cast<f32>(point_vertex_y)));
          builder.createStore(builder.makeCompositeConstant(type_float2, id_vector_temp),
                              out_point_coordinates);
        }
        id_vector_temp.clear();
        id_vector_temp.push_back(point_edge_x[point_vertex_x]);
        id_vector_temp.push_back(point_edge_y[point_vertex_y]);
        id_vector_temp.push_back(point_z);
        id_vector_temp.push_back(point_w);
        spv::Id point_vertex_position =
            builder.createCompositeConstruct(type_float4, id_vector_temp);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            point_vertex_position,
            builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
        if (point_recalculate_clip_distances) {
          // Convert host clip space back to guest clip space before applying user clip planes.
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_vertex_position, type_float, 2));
          spv::Id point_vertex_position_xyz =
              builder.createCompositeConstruct(type_float3, id_vector_temp);
          spv::Id point_guest_position_xyz = builder.CreateNoContractionBinOp(
              spv::OpFSub, type_float3, point_vertex_position_xyz,
              builder.CreateNoContractionBinOp(spv::OpVectorTimesScalar, type_float3,
                                               point_ndc_offset, point_w));
          point_guest_position_xyz = builder.CreateNoContractionBinOp(
              spv::OpFDiv, type_float3, point_guest_position_xyz, point_ndc_scale);
          id_vector_temp.clear();
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 0));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 1));
          id_vector_temp.push_back(
              builder.createCompositeExtract(point_guest_position_xyz, type_float, 2));
          id_vector_temp.push_back(point_w);
          spv::Id point_guest_position =
              builder.createCompositeConstruct(type_float4, id_vector_temp);
          for (u32 j = 0; j < user_clip_distance_count; ++j) {
            id_vector_temp.clear();
            id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
            id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(j)));
            builder.createStore(builder.createBinOp(spv::OpDot, type_float, point_guest_position,
                                                    point_user_clip_planes[j]),
                                builder.createAccessChain(spv::StorageClassOutput,
                                                          out_gl_per_vertex, id_vector_temp));
          }
          // The raw position distances of the point center.
          for (u32 j = user_clip_distance_count; j < clip_distance_count; ++j) {
            id_vector_temp.clear();
            id_vector_temp.push_back(const_int_0);
            id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
            id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(j)));
            spv::Id point_raw_distance = builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision);
            id_vector_temp.clear();
            id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
            id_vector_temp.push_back(builder.makeIntConstant(static_cast<i32>(j)));
            builder.createStore(point_raw_distance,
                                builder.createAccessChain(spv::StorageClassOutput,
                                                          out_gl_per_vertex, id_vector_temp));
          }
        } else if (clip_distance_count) {
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(point_clip_distances,
                              builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex,
                                                        id_vector_temp));
        }
        builder.createNoResultOp(spv::OpEmitVertex);
      }
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    case PipelineGeometryShader::kRectangleList: {
      // The longest edge picks the strip order 0123, 1203 or 2013 with v3 = -v0 + v1 + v2.

      spv::Id const_int_0 = builder.makeIntConstant(0);
      spv::Id const_int_1 = builder.makeIntConstant(1);
      spv::Id const_int_2 = builder.makeIntConstant(2);
      spv::Id const_int_3 = builder.makeIntConstant(3);

      // Squared edge lengths, [0] is 12, [1] is 20, [2] is 01.
      spv::Id edge_lengths[3];
      id_vector_temp.resize(3);
      id_vector_temp[1] = const_member_in_gl_per_vertex_position;
      for (u32 i = 0; i < 3; ++i) {
        id_vector_temp[0] = builder.makeIntConstant(static_cast<i32>((1 + i) % 3));
        id_vector_temp[2] = const_int_0;
        spv::Id edge_0_x = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[2] = const_int_1;
        spv::Id edge_0_y = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = builder.makeIntConstant(static_cast<i32>((2 + i) % 3));
        id_vector_temp[2] = const_int_0;
        spv::Id edge_1_x = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[2] = const_int_1;
        spv::Id edge_1_y = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        spv::Id edge_x = builder.createBinOp(spv::OpFSub, type_float, edge_1_x, edge_0_x);
        spv::Id edge_y = builder.createBinOp(spv::OpFSub, type_float, edge_1_y, edge_0_y);
        edge_lengths[i] = builder.createBinOp(
            spv::OpFAdd, type_float, builder.createBinOp(spv::OpFMul, type_float, edge_x, edge_x),
            builder.createBinOp(spv::OpFMul, type_float, edge_y, edge_y));
      }

      spv::Id vertex_indices[3];
      vertex_indices[0] = builder.createTriOp(
          spv::OpSelect, type_int,
          builder.createBinOp(spv::OpLogicalAnd, type_bool,
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[0], edge_lengths[1]),
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[0], edge_lengths[2])),
          const_int_0,
          builder.createTriOp(spv::OpSelect, type_int,
                              builder.createBinOp(spv::OpFOrdGreaterThan, type_bool,
                                                  edge_lengths[1], edge_lengths[2]),
                              const_int_1, const_int_2));
      for (u32 i = 1; i < 3; ++i) {
        spv::Id vertex_index_without_wrapping = builder.createBinOp(
            spv::OpIAdd, type_int, vertex_indices[0], builder.makeIntConstant(static_cast<i32>(i)));
        vertex_indices[i] = builder.createTriOp(
            spv::OpSelect, type_int,
            builder.createBinOp(spv::OpSLessThan, type_bool, vertex_index_without_wrapping,
                                const_int_3),
            vertex_index_without_wrapping,
            builder.createBinOp(spv::OpISub, type_int, vertex_index_without_wrapping, const_int_3));
      }

      spv::Id const_point_coordinates_zero = spv::NoResult;
      if (key.has_point_coordinates) {
        spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_float_0);
        id_vector_temp.push_back(const_float_0);
        const_point_coordinates_zero = builder.makeCompositeConstant(type_float2, id_vector_temp);
      }

      for (u32 i = 0; i < 3; ++i) {
        spv::Id vertex_index = vertex_indices[i];
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_index);
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(
              builder.createLoad(builder.createAccessChain(spv::StorageClassInput,
                                                           in_interpolators[j], id_vector_temp),
                                 spv::NoPrecision),
              out_interpolators[j]);
        }
        if (key.has_point_coordinates) {
          builder.createStore(const_point_coordinates_zero, out_point_coordinates);
        }
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_index);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
        spv::Id vertex_position = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            vertex_position,
            builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
        if (clip_distance_count) {
          spv::Id vertex_clip_distances = load_input_clip_distances(vertex_index);
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(vertex_clip_distances,
                              builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex,
                                                        id_vector_temp));
        }
        builder.createNoResultOp(spv::OpEmitVertex);
      }

      for (u32 i = 0; i < key.interpolator_count; ++i) {
        spv::Id in_interpolator = in_interpolators[i];
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_indices[0]);
        spv::Id vertex_interpolator_v0 = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_interpolator, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = vertex_indices[1];
        spv::Id vertex_interpolator_v01 = builder.CreateNoContractionBinOp(
            spv::OpFSub, type_float4,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_interpolator, id_vector_temp),
                spv::NoPrecision),
            vertex_interpolator_v0);
        id_vector_temp[0] = vertex_indices[2];
        spv::Id vertex_interpolator_v3 = builder.CreateNoContractionBinOp(
            spv::OpFAdd, type_float4, vertex_interpolator_v01,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_interpolator, id_vector_temp),
                spv::NoPrecision));
        builder.createStore(vertex_interpolator_v3, out_interpolators[i]);
      }
      if (key.has_point_coordinates) {
        builder.createStore(const_point_coordinates_zero, out_point_coordinates);
      }
      id_vector_temp.clear();
      id_vector_temp.push_back(vertex_indices[0]);
      id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
      spv::Id vertex_position_v0 = builder.createLoad(
          builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
          spv::NoPrecision);
      id_vector_temp[0] = vertex_indices[1];
      spv::Id vertex_position_v01 = builder.CreateNoContractionBinOp(
          spv::OpFSub, type_float4,
          builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision),
          vertex_position_v0);
      id_vector_temp[0] = vertex_indices[2];
      spv::Id vertex_position_v3 = builder.CreateNoContractionBinOp(
          spv::OpFAdd, type_float4, vertex_position_v01,
          builder.createLoad(
              builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
              spv::NoPrecision));
      id_vector_temp.clear();
      id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
      builder.createStore(
          vertex_position_v3,
          builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
      for (u32 i = 0; i < clip_distance_count; ++i) {
        spv::Id const_int_i = builder.makeIntConstant(static_cast<i32>(i));
        id_vector_temp.clear();
        id_vector_temp.push_back(vertex_indices[0]);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_clip_distance);
        id_vector_temp.push_back(const_int_i);
        spv::Id vertex_clip_distance_v0 = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp[0] = vertex_indices[1];
        spv::Id vertex_clip_distance_v01 = builder.CreateNoContractionBinOp(
            spv::OpFSub, type_float,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision),
            vertex_clip_distance_v0);
        id_vector_temp[0] = vertex_indices[2];
        spv::Id vertex_clip_distance_v3 = builder.CreateNoContractionBinOp(
            spv::OpFAdd, type_float, vertex_clip_distance_v01,
            builder.createLoad(
                builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
                spv::NoPrecision));
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
        id_vector_temp.push_back(const_int_i);
        builder.createStore(
            vertex_clip_distance_v3,
            builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
      }
      builder.createNoResultOp(spv::OpEmitVertex);
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    case PipelineGeometryShader::kQuadList: {
      spv::Id const_point_coordinates_zero = spv::NoResult;
      if (key.has_point_coordinates) {
        spv::Id const_float_0 = builder.makeFloatConstant(0.0f);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_float_0);
        id_vector_temp.push_back(const_float_0);
        const_point_coordinates_zero = builder.makeCompositeConstant(type_float2, id_vector_temp);
      }

      // Strip order 0, 1, 3, 2 as for GL_QUAD_STRIP.
      for (u32 i = 0; i < 4; ++i) {
        spv::Id const_vertex_index = builder.makeIntConstant(static_cast<i32>(i ^ (i >> 1)));
        id_vector_temp.clear();
        id_vector_temp.push_back(const_vertex_index);
        for (u32 j = 0; j < key.interpolator_count; ++j) {
          builder.createStore(
              builder.createLoad(builder.createAccessChain(spv::StorageClassInput,
                                                           in_interpolators[j], id_vector_temp),
                                 spv::NoPrecision),
              out_interpolators[j]);
        }
        if (key.has_point_coordinates) {
          builder.createStore(const_point_coordinates_zero, out_point_coordinates);
        }
        id_vector_temp.clear();
        id_vector_temp.push_back(const_vertex_index);
        id_vector_temp.push_back(const_member_in_gl_per_vertex_position);
        spv::Id vertex_position = builder.createLoad(
            builder.createAccessChain(spv::StorageClassInput, in_gl_per_vertex, id_vector_temp),
            spv::NoPrecision);
        id_vector_temp.clear();
        id_vector_temp.push_back(const_member_out_gl_per_vertex_position);
        builder.createStore(
            vertex_position,
            builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex, id_vector_temp));
        if (clip_distance_count) {
          spv::Id vertex_clip_distances = load_input_clip_distances(const_vertex_index);
          id_vector_temp.clear();
          id_vector_temp.push_back(const_member_out_gl_per_vertex_clip_distance);
          builder.createStore(vertex_clip_distances,
                              builder.createAccessChain(spv::StorageClassOutput, out_gl_per_vertex,
                                                        id_vector_temp));
        }
        builder.createNoResultOp(spv::OpEmitVertex);
      }
      builder.createNoResultOp(spv::OpEndPrimitive);
    } break;

    default:
      REX_UNHANDLED_CASE(key.type);
  }

  builder.leaveFunction();

  std::vector<unsigned int> shader_code;
  builder.dump(shader_code);
  if (const std::string dump_path = command_processor_.GetXenosSettings().dump_shaders.Get();
      !dump_path.empty()) {
    gpu::vulkan::objects::DumpShader(dump_path, std::format("gs_{:08X}", key.key), shader_code);
  }

  // The handle is stored even when creation fails so it is not retried.
  VkShaderModule shader_module = gpu::vulkan::objects::CreateShaderModule(
      command_processor_.GetVulkanDevice(), reinterpret_cast<const u32*>(shader_code.data()),
      sizeof(u32) * shader_code.size());
  if (shader_module == VK_NULL_HANDLE) {
    REXGPU_ERROR(
        "VulkanPipelineCache: Failed to create the primitive type geometry "
        "shader 0x{:08X}",
        key.key);
  }
  geometry_shaders_.emplace(key, shader_module);
  return shader_module;
}

bool VulkanPipelineCache::TryGetPipelineCreationArgumentsForDescription(
    const PipelineDescription& description,
    std::pair<const PipelineDescription, Pipeline>* pipeline,
    PipelineCreationArguments& creation_arguments, bool translation_deferred) {
  auto fail = [&](const char* reason) {
    REXGPU_FAIL(false,
                "VulkanPipelineCache: TryGetPipelineCreationArgumentsForDescription "
                "failed: {} (vs={:016X}, ps={:016X}, topo={}, geom={}, tess_mode={}, "
                "render_pass_key=0x{:08X})",
                reason, description.vertex_shader_hash, description.pixel_shader_hash,
                static_cast<u32>(description.primitive_topology),
                static_cast<u32>(description.geometry_shader),
                static_cast<u32>(description.tessellation_mode), description.render_pass_key.key);
  };

  if (!pipeline) {
    return fail("null_pipeline_storage");
  }
  if (!IsPipelineSupported(description)) {
    return fail("pipeline_requirements_not_met");
  }

  auto vertex_shader_it = shaders_.find(description.vertex_shader_hash);
  if (vertex_shader_it == shaders_.end()) {
    return fail("vertex_shader_not_found");
  }
  auto* vertex_shader = static_cast<VulkanShader::VulkanTranslation*>(
      vertex_shader_it->second->GetTranslation(description.vertex_shader_modification));
  // A deferred translation is checked by the creation thread once it is done.
  auto translation_usable = [translation_deferred](const VulkanShader::VulkanTranslation* t) {
    return t && (t->IsTranslated() ? t->IsValid() : translation_deferred);
  };
  if (!translation_usable(vertex_shader)) {
    return fail("vertex_shader_translation_missing_or_invalid");
  }
  SPIRVShaderTranslator::Modification vertex_shader_modification(
      description.vertex_shader_modification);
  Shader::HostVertexShaderType host_vertex_shader_type =
      vertex_shader_modification.vertex.host_vertex_shader_type;
  bool tessellated = Shader::IsHostVertexShaderTypeDomain(host_vertex_shader_type);

  VulkanShader::VulkanTranslation* pixel_shader = nullptr;
  if (description.pixel_shader_hash) {
    auto pixel_shader_it = shaders_.find(description.pixel_shader_hash);
    if (pixel_shader_it == shaders_.end()) {
      return fail("pixel_shader_not_found");
    }
    pixel_shader = static_cast<VulkanShader::VulkanTranslation*>(
        pixel_shader_it->second->GetTranslation(description.pixel_shader_modification));
    if (!translation_usable(pixel_shader)) {
      return fail("pixel_shader_translation_missing_or_invalid");
    }
  }
  SPIRVShaderTranslator::Modification pixel_shader_modification(
      description.pixel_shader_modification);

  VkShaderModule tessellation_vertex_shader = VK_NULL_HANDLE;
  VkShaderModule tessellation_control_shader = VK_NULL_HANDLE;
  u32 tessellation_patch_control_points = 0;
  if (tessellated) {
    xenos::TessellationMode tessellation_mode = description.tessellation_mode;
    tessellation_patch_control_points =
        GetTessellationPatchControlPointCount(host_vertex_shader_type, tessellation_mode);
    if (!tessellation_patch_control_points) {
      return fail("tessellation_patch_control_points_zero");
    }
    tessellation_vertex_shader =
        GetTessellationVertexShader(tessellation_mode == xenos::TessellationMode::kAdaptive);
    if (tessellation_vertex_shader == VK_NULL_HANDLE) {
      return fail("tessellation_vertex_shader_unavailable");
    }
    tessellation_control_shader =
        GetTessellationControlShader(host_vertex_shader_type, tessellation_mode);
    if (tessellation_control_shader == VK_NULL_HANDLE) {
      return fail("tessellation_control_shader_unavailable");
    }
  }

  VkShaderModule geometry_shader = VK_NULL_HANDLE;
  GeometryShaderKey geometry_shader_key;
  if (GetGeometryShaderKey(description.geometry_shader, vertex_shader_modification,
                           pixel_shader_modification, geometry_shader_key)) {
    geometry_shader = GetGeometryShader(geometry_shader_key);
    if (geometry_shader == VK_NULL_HANDLE) {
      return fail("geometry_shader_unavailable");
    }
  }

  bool use_dynamic_rendering = command_processor_.IsDynamicRenderingUsed();
  VkRenderPass render_pass = VK_NULL_HANDLE;
  if (!use_dynamic_rendering) {
    render_pass =
        render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock
            ? render_target_cache_.GetPixelShaderInterlockRenderPass(
                  description.render_pass_key.msaa_samples)
            : render_target_cache_.GetHostRenderTargetsRenderPass(description.render_pass_key);
    if (render_pass == VK_NULL_HANDLE) {
      return fail("render_pass_unavailable");
    }
  }

  // The bindings of a deferred translation are unknown until the creation thread translates it.
  const IPipelineLayoutProvider* pipeline_layout = nullptr;
  if (!translation_deferred) {
    pipeline_layout = GetPipelineLayoutForShaders(vertex_shader, pixel_shader);
    if (!pipeline_layout) {
      return fail("pipeline_layout_unavailable");
    }
  }

  creation_arguments.pipeline = pipeline;
  creation_arguments.pipeline_layout = pipeline_layout;
  creation_arguments.vertex_shader = vertex_shader;
  creation_arguments.pixel_shader = pixel_shader;
  creation_arguments.translate_shaders = translation_deferred;
  creation_arguments.tessellation_vertex_shader = tessellation_vertex_shader;
  creation_arguments.tessellation_control_shader = tessellation_control_shader;
  creation_arguments.tessellation_patch_control_points = tessellation_patch_control_points;
  creation_arguments.geometry_shader = geometry_shader;
  creation_arguments.render_pass = render_pass;
  return true;
}

const VulkanPipelineCache::IPipelineLayoutProvider*
VulkanPipelineCache::GetPipelineLayoutForShaders(
    const VulkanShader::VulkanTranslation* vertex_shader,
    const VulkanShader::VulkanTranslation* pixel_shader) {
  const auto& vertex = static_cast<const VulkanShader&>(vertex_shader->GetShader());
  const auto* pixel =
      pixel_shader ? &static_cast<const VulkanShader&>(pixel_shader->GetShader()) : nullptr;
  return command_processor_.GetPipelineLayout(
      pixel ? pixel->GetTextureBindingsAfterTranslation().size() : 0,
      pixel ? pixel->GetSamplerBindingsAfterTranslation().size() : 0,
      vertex.GetTextureBindingsAfterTranslation().size(),
      vertex.GetSamplerBindingsAfterTranslation().size());
}

bool VulkanPipelineCache::PrepareDeferredCreation(PipelineCreationArguments& creation_arguments,
                                                  SPIRVShaderTranslator& translator) {
  REX_ASSERT(creation_arguments.vertex_shader->GetShader().IsUcodeAnalyzed());
  if (!TranslateClaimed(translator, *creation_arguments.vertex_shader)) {
    REXGPU_FAIL(false, "Failed to translate the queued vertex shader {:016X}",
                creation_arguments.vertex_shader->GetShader().GetUcodeDataHash());
  }
  if (creation_arguments.pixel_shader) {
    REX_ASSERT(creation_arguments.pixel_shader->GetShader().IsUcodeAnalyzed());
    if (!TranslateClaimed(translator, *creation_arguments.pixel_shader)) {
      REXGPU_FAIL(false, "Failed to translate the queued pixel shader {:016X}",
                  creation_arguments.pixel_shader->GetShader().GetUcodeDataHash());
    }
  }
  // Picked only now that the bindings of both shaders are published.
  const IPipelineLayoutProvider* pipeline_layout = GetPipelineLayoutForShaders(
      creation_arguments.vertex_shader, creation_arguments.pixel_shader);
  if (!pipeline_layout) {
    return false;
  }
  creation_arguments.pipeline_layout = pipeline_layout;
  creation_arguments.translate_shaders = false;
  return true;
}

bool VulkanPipelineCache::CreatePipeline(const PipelineCreationArguments& creation_arguments) {
  if (creation_arguments.pipeline->second.pipeline.load(std::memory_order_acquire) !=
      VK_NULL_HANDLE) {
    return true;
  }

  if (creation_arguments.pixel_shader) {
    REXGPU_DEBUG("Creating graphics pipeline state with VS {:016X}, PS {:016X}",
                 creation_arguments.vertex_shader->GetShader().GetUcodeDataHash(),
                 creation_arguments.pixel_shader->GetShader().GetUcodeDataHash());
  } else {
    REXGPU_DEBUG("Creating graphics pipeline state with VS {:016X}",
                 creation_arguments.vertex_shader->GetShader().GetUcodeDataHash());
  }

  const PipelineDescription& description = creation_arguments.pipeline->first;
  if (!IsPipelineSupported(description)) {
    REX_ASSERT_ALWAYS(
        "When creating a new pipeline, the description must not require "
        "unsupported features, and when loading the pipeline storage, "
        "pipelines with unsupported features must be filtered out");
    return false;
  }

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();

  bool edram_fragment_shader_interlock =
      render_target_cache_.GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;

  bool tessellated = description.primitive_topology == PipelinePrimitiveTopology::kPatchList;

  std::array<VkPipelineShaderStageCreateInfo, 5> shader_stages;
  u32 shader_stage_count = 0;

  REX_ASSERT(creation_arguments.vertex_shader->IsTranslated());
  if (!creation_arguments.vertex_shader->IsValid()) {
    return false;
  }
  if (tessellated) {
    if (creation_arguments.tessellation_vertex_shader == VK_NULL_HANDLE ||
        creation_arguments.tessellation_control_shader == VK_NULL_HANDLE ||
        !creation_arguments.tessellation_patch_control_points) {
      return false;
    }

    VkPipelineShaderStageCreateInfo& shader_stage_vertex = shader_stages[shader_stage_count++];
    shader_stage_vertex.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_vertex.pNext = nullptr;
    shader_stage_vertex.flags = 0;
    shader_stage_vertex.stage = VK_SHADER_STAGE_VERTEX_BIT;
    shader_stage_vertex.module = creation_arguments.tessellation_vertex_shader;
    shader_stage_vertex.pName = "main";
    shader_stage_vertex.pSpecializationInfo = nullptr;

    VkPipelineShaderStageCreateInfo& shader_stage_tess_control =
        shader_stages[shader_stage_count++];
    shader_stage_tess_control.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_tess_control.pNext = nullptr;
    shader_stage_tess_control.flags = 0;
    shader_stage_tess_control.stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
    shader_stage_tess_control.module = creation_arguments.tessellation_control_shader;
    shader_stage_tess_control.pName = "main";
    shader_stage_tess_control.pSpecializationInfo = nullptr;

    VkPipelineShaderStageCreateInfo& shader_stage_tess_eval = shader_stages[shader_stage_count++];
    shader_stage_tess_eval.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_tess_eval.pNext = nullptr;
    shader_stage_tess_eval.flags = 0;
    shader_stage_tess_eval.stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
    shader_stage_tess_eval.module = creation_arguments.vertex_shader->GetShaderModule();
    REX_ASSERT(shader_stage_tess_eval.module != VK_NULL_HANDLE);
    shader_stage_tess_eval.pName = "main";
    shader_stage_tess_eval.pSpecializationInfo = nullptr;
  } else {
    VkPipelineShaderStageCreateInfo& shader_stage_vertex = shader_stages[shader_stage_count++];
    shader_stage_vertex.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_vertex.pNext = nullptr;
    shader_stage_vertex.flags = 0;
    shader_stage_vertex.stage = VK_SHADER_STAGE_VERTEX_BIT;
    shader_stage_vertex.module = creation_arguments.vertex_shader->GetShaderModule();
    REX_ASSERT(shader_stage_vertex.module != VK_NULL_HANDLE);
    shader_stage_vertex.pName = "main";
    shader_stage_vertex.pSpecializationInfo = nullptr;
  }
  if (creation_arguments.geometry_shader != VK_NULL_HANDLE) {
    if (tessellated) {
      return false;
    }
    VkPipelineShaderStageCreateInfo& shader_stage_geometry = shader_stages[shader_stage_count++];
    shader_stage_geometry.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    shader_stage_geometry.pNext = nullptr;
    shader_stage_geometry.flags = 0;
    shader_stage_geometry.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
    shader_stage_geometry.module = creation_arguments.geometry_shader;
    shader_stage_geometry.pName = "main";
    shader_stage_geometry.pSpecializationInfo = nullptr;
  }
  VkPipelineShaderStageCreateInfo& shader_stage_fragment = shader_stages[shader_stage_count++];
  shader_stage_fragment.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  shader_stage_fragment.pNext = nullptr;
  shader_stage_fragment.flags = 0;
  shader_stage_fragment.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
  shader_stage_fragment.module = VK_NULL_HANDLE;
  shader_stage_fragment.pName = "main";
  shader_stage_fragment.pSpecializationInfo = nullptr;
  if (creation_arguments.pixel_shader) {
    REX_ASSERT(creation_arguments.pixel_shader->IsTranslated());
    if (!creation_arguments.pixel_shader->IsValid()) {
      return false;
    }
    shader_stage_fragment.module = creation_arguments.pixel_shader->GetShaderModule();
    REX_ASSERT(shader_stage_fragment.module != VK_NULL_HANDLE);
  } else {
    if (edram_fragment_shader_interlock) {
      shader_stage_fragment.module = depth_only_fragment_shader_;
    } else if (description.depth_float24_convert &&
               (description.render_pass_key.depth_and_color_used & 1) &&
               (description.depth_compare_op != xenos::CompareFunction::kAlways ||
                description.depth_write_enable) &&
               description.render_pass_key.depth_format ==
                   xenos::DepthRenderTargetFormat::kD24FS8) {
      shader_stage_fragment.module = render_target_cache_.IsDepthFloat24Rounded()
                                         ? depth_float24_round_fragment_shader_
                                         : depth_float24_truncate_fragment_shader_;
      if (shader_stage_fragment.module == VK_NULL_HANDLE) {
        return false;
      }
    }
  }
  if (shader_stage_fragment.module == VK_NULL_HANDLE) {
    --shader_stage_count;
  }

  VkPipelineVertexInputStateCreateInfo vertex_input_state = {};
  vertex_input_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

  VkPipelineInputAssemblyStateCreateInfo input_assembly_state;
  input_assembly_state.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
  input_assembly_state.pNext = nullptr;
  input_assembly_state.flags = 0;
  switch (description.primitive_topology) {
    case PipelinePrimitiveTopology::kPointList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
      REX_ASSERT(!description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kLineList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
      REX_ASSERT(!description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kLineStrip:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
      break;
    case PipelinePrimitiveTopology::kTriangleList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      REX_ASSERT(!description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kTriangleStrip:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
      break;
    case PipelinePrimitiveTopology::kTriangleFan:
      REX_ASSERT_ALWAYS();
      return false;
    case PipelinePrimitiveTopology::kLineListWithAdjacency:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
      REX_ASSERT(!description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    case PipelinePrimitiveTopology::kPatchList:
      input_assembly_state.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
      REX_ASSERT(!description.primitive_restart);
      if (description.primitive_restart) {
        return false;
      }
      break;
    default:
      REX_UNHANDLED_CASE(description.primitive_topology);
      return false;
  }
  input_assembly_state.primitiveRestartEnable = description.primitive_restart ? VK_TRUE : VK_FALSE;

  VkPipelineViewportStateCreateInfo viewport_state;
  viewport_state.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
  viewport_state.pNext = nullptr;
  viewport_state.flags = 0;
  viewport_state.viewportCount = 1;
  viewport_state.pViewports = nullptr;
  viewport_state.scissorCount = 1;
  viewport_state.pScissors = nullptr;

  VkPipelineRasterizationStateCreateInfo rasterization_state = {};
  rasterization_state.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
  rasterization_state.rasterizerDiscardEnable = description.rasterizer_discard ? VK_TRUE : VK_FALSE;
  rasterization_state.depthClampEnable = description.depth_clamp_enable ? VK_TRUE : VK_FALSE;
  switch (description.polygon_mode) {
    case PipelinePolygonMode::kFill:
      rasterization_state.polygonMode = VK_POLYGON_MODE_FILL;
      break;
    case PipelinePolygonMode::kLine:
      rasterization_state.polygonMode = VK_POLYGON_MODE_LINE;
      break;
    case PipelinePolygonMode::kPoint:
      rasterization_state.polygonMode = VK_POLYGON_MODE_POINT;
      break;
    default:
      REX_UNHANDLED_CASE(description.polygon_mode);
      return false;
  }
  rasterization_state.cullMode = VK_CULL_MODE_NONE;
  if (description.cull_front) {
    rasterization_state.cullMode |= VK_CULL_MODE_FRONT_BIT;
  }
  if (description.cull_back) {
    rasterization_state.cullMode |= VK_CULL_MODE_BACK_BIT;
  }
  rasterization_state.frontFace =
      description.front_face_clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
  // Depth bias is enabled only with a depth attachment, r is undefined in the formula without one.
  rasterization_state.depthBiasEnable =
      (!edram_fragment_shader_interlock && (description.render_pass_key.depth_and_color_used & 0b1))
          ? VK_TRUE
          : VK_FALSE;
  rasterization_state.lineWidth = 1.0f;
  VkPipelineRasterizationProvokingVertexStateCreateInfoEXT rasterization_provoking_vertex_state =
      {};
  if (description.provoking_vertex_last) {
    rasterization_provoking_vertex_state.sType =
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT;
    rasterization_provoking_vertex_state.provokingVertexMode =
        VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    rasterization_state.pNext = &rasterization_provoking_vertex_state;
  }

  bool subpass_has_attachments =
      !edram_fragment_shader_interlock && description.render_pass_key.depth_and_color_used != 0;
  VkSampleMask sample_mask = UINT32_MAX;
  VkPipelineMultisampleStateCreateInfo multisample_state =
      objects::BuildMultisampleState(VK_SAMPLE_COUNT_1_BIT);
  if (description.rasterizer_discard ||
      (!edram_fragment_shader_interlock && !subpass_has_attachments)) {
    // Rasterizer discard and attachmentless draws run at 1 sample.
    multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
  } else if (description.render_pass_key.msaa_samples == xenos::MSAASamples::k2X &&
             !render_target_cache_.IsMSAA2xSupported(subpass_has_attachments)) {
    // 4 samples with samples 0 and 3 stand in for 2x, top left and bottom right.
    multisample_state.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
    // Sample masks are ignored without attachments.
    if (subpass_has_attachments) {
      sample_mask = 0b1001;
      multisample_state.pSampleMask = &sample_mask;
    }
  } else {
    multisample_state.rasterizationSamples = static_cast<VkSampleCountFlagBits>(
        static_cast<u32>(1) << static_cast<u32>(description.render_pass_key.msaa_samples));
  }
  if (description.sample_rate_shading &&
      multisample_state.rasterizationSamples != VK_SAMPLE_COUNT_1_BIT) {
    multisample_state.sampleShadingEnable = VK_TRUE;
    multisample_state.minSampleShading = 1.0f;
  }
  // Xenos sample locations for host render targets, matching the render pass and depth barriers,
  // or the pixel center for draws that clear msaa_enable.
  // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): set before use
  VkPipelineSampleLocationsStateCreateInfoEXT sample_locations_state = {};
  const VkSampleLocationsInfoEXT* sample_locations_info = nullptr;
  if (description.center_sample_locations) {
    sample_locations_info =
        render_target_cache_.GetCenterSampleLocationsInfo(multisample_state.rasterizationSamples);
  } else if (!description.rasterizer_discard) {
    sample_locations_info = render_target_cache_.GetSampleLocationsInfo(
        description.render_pass_key.msaa_samples, subpass_has_attachments);
  }
  if (sample_locations_info &&
      sample_locations_info->sampleLocationsPerPixel == multisample_state.rasterizationSamples) {
    sample_locations_state.sType =
        VK_STRUCTURE_TYPE_PIPELINE_SAMPLE_LOCATIONS_STATE_CREATE_INFO_EXT;
    sample_locations_state.pNext = nullptr;
    sample_locations_state.sampleLocationsEnable = VK_TRUE;
    sample_locations_state.sampleLocationsInfo = *sample_locations_info;
    multisample_state.pNext = &sample_locations_state;
  }

  VkPipelineDepthStencilStateCreateInfo depth_stencil_state = {};
  depth_stencil_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
  depth_stencil_state.pNext = nullptr;
  if (!edram_fragment_shader_interlock) {
    if (description.depth_write_enable ||
        description.depth_compare_op != xenos::CompareFunction::kAlways) {
      depth_stencil_state.depthTestEnable = VK_TRUE;
      depth_stencil_state.depthWriteEnable = description.depth_write_enable ? VK_TRUE : VK_FALSE;
      depth_stencil_state.depthCompareOp = static_cast<VkCompareOp>(
          static_cast<u32>(VK_COMPARE_OP_NEVER) + static_cast<u32>(description.depth_compare_op));
    }
    if (description.stencil_test_enable) {
      depth_stencil_state.stencilTestEnable = VK_TRUE;
      depth_stencil_state.front.failOp =
          static_cast<VkStencilOp>(static_cast<u32>(VK_STENCIL_OP_KEEP) +
                                   static_cast<u32>(description.stencil_front_fail_op));
      depth_stencil_state.front.passOp =
          static_cast<VkStencilOp>(static_cast<u32>(VK_STENCIL_OP_KEEP) +
                                   static_cast<u32>(description.stencil_front_pass_op));
      depth_stencil_state.front.depthFailOp =
          static_cast<VkStencilOp>(static_cast<u32>(VK_STENCIL_OP_KEEP) +
                                   static_cast<u32>(description.stencil_front_depth_fail_op));
      depth_stencil_state.front.compareOp =
          static_cast<VkCompareOp>(static_cast<u32>(VK_COMPARE_OP_NEVER) +
                                   static_cast<u32>(description.stencil_front_compare_op));
      depth_stencil_state.back.failOp =
          static_cast<VkStencilOp>(static_cast<u32>(VK_STENCIL_OP_KEEP) +
                                   static_cast<u32>(description.stencil_back_fail_op));
      depth_stencil_state.back.passOp =
          static_cast<VkStencilOp>(static_cast<u32>(VK_STENCIL_OP_KEEP) +
                                   static_cast<u32>(description.stencil_back_pass_op));
      depth_stencil_state.back.depthFailOp =
          static_cast<VkStencilOp>(static_cast<u32>(VK_STENCIL_OP_KEEP) +
                                   static_cast<u32>(description.stencil_back_depth_fail_op));
      depth_stencil_state.back.compareOp =
          static_cast<VkCompareOp>(static_cast<u32>(VK_COMPARE_OP_NEVER) +
                                   static_cast<u32>(description.stencil_back_compare_op));
    }
  }

  VkPipelineColorBlendStateCreateInfo color_blend_state = {};
  color_blend_state.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
  VkPipelineColorBlendAttachmentState color_blend_attachments[xenos::kMaxColorRenderTargets] = {};
  if (!edram_fragment_shader_interlock) {
    u32 color_rts_used = description.render_pass_key.depth_and_color_used >> 1;
    {
      static const VkBlendFactor kBlendFactorMap[] = {
          VK_BLEND_FACTOR_ZERO,
          VK_BLEND_FACTOR_ONE,
          VK_BLEND_FACTOR_SRC_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
          VK_BLEND_FACTOR_DST_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
          VK_BLEND_FACTOR_SRC_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
          VK_BLEND_FACTOR_DST_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
          VK_BLEND_FACTOR_CONSTANT_COLOR,
          VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
          VK_BLEND_FACTOR_CONSTANT_ALPHA,
          VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA,
          VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
      };
      // 8 entries because 3 bits from the guest index it directly.
      static const VkBlendOp kBlendOpMap[] = {VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_SUBTRACT,
                                              VK_BLEND_OP_MIN,
                                              VK_BLEND_OP_MAX,
                                              VK_BLEND_OP_REVERSE_SUBTRACT,
                                              VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_ADD,
                                              VK_BLEND_OP_ADD};
      REX_ASSERT(vulkan_device->GetProperties().independentBlend);
      // RT0's source factors read the pixel shader's second output when RT0 is the only bound
      // target. With others bound, the factors stay unchanged and that output goes unused.
      const bool rt0_dual_source_blend =
          description.pixel_shader_hash &&
          SPIRVShaderTranslator::Modification(description.pixel_shader_modification)
              .pixel.rt0_dual_source_blend &&
          draw_state::IsRT0DualSourceBlendBindable(color_rts_used);
      u32 color_rts_remaining = color_rts_used;
      u32 color_rt_index;
      while (rex::bit_scan_forward(color_rts_remaining, &color_rt_index)) {
        color_rts_remaining &= ~(static_cast<u32>(1) << color_rt_index);
        VkPipelineColorBlendAttachmentState& color_blend_attachment =
            color_blend_attachments[color_rt_index];
        const PipelineRenderTarget& color_rt = description.render_targets[color_rt_index];
        if (color_rt.src_color_blend_factor != PipelineBlendFactor::kOne ||
            color_rt.dst_color_blend_factor != PipelineBlendFactor::kZero ||
            color_rt.color_blend_op != xenos::BlendOp::kAdd ||
            color_rt.src_alpha_blend_factor != PipelineBlendFactor::kOne ||
            color_rt.dst_alpha_blend_factor != PipelineBlendFactor::kZero ||
            color_rt.alpha_blend_op != xenos::BlendOp::kAdd) {
          color_blend_attachment.blendEnable = VK_TRUE;
          color_blend_attachment.srcColorBlendFactor =
              kBlendFactorMap[static_cast<u32>(color_rt.src_color_blend_factor)];
          color_blend_attachment.dstColorBlendFactor =
              kBlendFactorMap[static_cast<u32>(color_rt.dst_color_blend_factor)];
          color_blend_attachment.colorBlendOp =
              kBlendOpMap[static_cast<u32>(color_rt.color_blend_op)];
          color_blend_attachment.srcAlphaBlendFactor =
              kBlendFactorMap[static_cast<u32>(color_rt.src_alpha_blend_factor)];
          color_blend_attachment.dstAlphaBlendFactor =
              kBlendFactorMap[static_cast<u32>(color_rt.dst_alpha_blend_factor)];
          color_blend_attachment.alphaBlendOp =
              kBlendOpMap[static_cast<u32>(color_rt.alpha_blend_op)];
          if (color_rt_index == 0 && rt0_dual_source_blend) {
            for (VkBlendFactor* factor : {&color_blend_attachment.srcColorBlendFactor,
                                          &color_blend_attachment.dstColorBlendFactor,
                                          &color_blend_attachment.srcAlphaBlendFactor,
                                          &color_blend_attachment.dstAlphaBlendFactor}) {
              *factor = GetDualSourceBlendFactor(*factor);
            }
          }
        }
        color_blend_attachment.colorWriteMask =
            static_cast<VkColorComponentFlags>(color_rt.color_write_mask);
      }
    }
    color_blend_state.attachmentCount =
        GetRenderingColorAttachmentCount(description.render_pass_key.depth_and_color_used);
    color_blend_state.pAttachments = color_blend_attachments;
  }

  std::array<VkDynamicState, 7> dynamic_states;
  VkPipelineDynamicStateCreateInfo dynamic_state;
  dynamic_state.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
  dynamic_state.pNext = nullptr;
  dynamic_state.flags = 0;
  dynamic_state.dynamicStateCount = 0;
  dynamic_state.pDynamicStates = dynamic_states.data();
  // Viewport, scissor and, without FSI, depth bias, blend constants and stencil state are dynamic.
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_VIEWPORT;
  dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_SCISSOR;
  if (!edram_fragment_shader_interlock) {
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_DEPTH_BIAS;
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_BLEND_CONSTANTS;
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK;
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_STENCIL_WRITE_MASK;
    dynamic_states[dynamic_state.dynamicStateCount++] = VK_DYNAMIC_STATE_STENCIL_REFERENCE;
  }

  VkPipelineTessellationStateCreateInfo tessellation_state = {};
  if (tessellated) {
    tessellation_state.sType = VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO;
    tessellation_state.patchControlPoints = creation_arguments.tessellation_patch_control_points;
  }

  VkPipelineRenderingCreateInfo pipeline_rendering_create_info = {};
  VkFormat color_attachment_formats[xenos::kMaxColorRenderTargets] = {};
  bool use_dynamic_rendering = command_processor_.IsDynamicRenderingUsed();
  if (use_dynamic_rendering) {
    pipeline_rendering_create_info.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    pipeline_rendering_create_info.pNext = nullptr;
    pipeline_rendering_create_info.viewMask = 0;

    const auto& key = description.render_pass_key;
    u32 color_attachment_count = GetRenderingColorAttachmentCount(key.depth_and_color_used);
    for (u32 i = 0; i < color_attachment_count; ++i) {
      if (key.depth_and_color_used & (1 << (1 + i))) {
        color_attachment_formats[i] = render_target_cache_.GetRenderPassColorVulkanFormat(key, i);
      }
    }
    pipeline_rendering_create_info.colorAttachmentCount = color_attachment_count;
    pipeline_rendering_create_info.pColorAttachmentFormats =
        color_attachment_count ? color_attachment_formats : nullptr;

    if (key.depth_and_color_used & 0b1) {
      VkFormat depth_format = render_target_cache_.GetDepthVulkanFormat(key.depth_format);
      pipeline_rendering_create_info.depthAttachmentFormat = depth_format;
      pipeline_rendering_create_info.stencilAttachmentFormat = depth_format;
    }
  }

  VkGraphicsPipelineCreateInfo pipeline_create_info;
  pipeline_create_info.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
  pipeline_create_info.pNext = use_dynamic_rendering ? &pipeline_rendering_create_info : nullptr;
  pipeline_create_info.flags = 0;
  pipeline_create_info.stageCount = shader_stage_count;
  pipeline_create_info.pStages = shader_stages.data();
  pipeline_create_info.pVertexInputState = &vertex_input_state;
  pipeline_create_info.pInputAssemblyState = &input_assembly_state;
  pipeline_create_info.pTessellationState = tessellated ? &tessellation_state : nullptr;
  pipeline_create_info.pViewportState = &viewport_state;
  pipeline_create_info.pRasterizationState = &rasterization_state;
  pipeline_create_info.pMultisampleState = &multisample_state;
  pipeline_create_info.pDepthStencilState = &depth_stencil_state;
  pipeline_create_info.pColorBlendState = &color_blend_state;
  pipeline_create_info.pDynamicState = &dynamic_state;
  if (creation_arguments.pipeline_layout == nullptr) {
    return false;
  }
  pipeline_create_info.layout = creation_arguments.pipeline_layout->GetPipelineLayout();
  pipeline_create_info.renderPass =
      use_dynamic_rendering ? VK_NULL_HANDLE : creation_arguments.render_pass;
  pipeline_create_info.subpass = 0;
  pipeline_create_info.basePipelineHandle = VK_NULL_HANDLE;
  pipeline_create_info.basePipelineIndex = -1;

  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();
  VkPipeline pipeline;
  VkResult create_result = dfn.vkCreateGraphicsPipelines(device, vk_pipeline_cache_, 1,
                                                         &pipeline_create_info, nullptr, &pipeline);
  if (create_result != VK_SUCCESS) {
    u64 ps_hash = creation_arguments.pixel_shader
                      ? creation_arguments.pixel_shader->GetShader().GetUcodeDataHash()
                      : 0;
    REXGPU_FAIL(
        false,
        "VulkanPipelineCache: vkCreateGraphicsPipelines failed (result={}, vs={:016X}, "
        "ps={:016X}, topo={}, geom={}, tess_mode={}, patch_cp={}, render_pass_key=0x{:08X}, "
        "dynamic_rendering={})",
        static_cast<i32>(create_result),
        creation_arguments.vertex_shader->GetShader().GetUcodeDataHash(), ps_hash,
        static_cast<u32>(description.primitive_topology),
        static_cast<u32>(description.geometry_shader),
        static_cast<u32>(description.tessellation_mode),
        creation_arguments.tessellation_patch_control_points, description.render_pass_key.key,
        static_cast<u32>(use_dynamic_rendering));
  }
  creation_arguments.pipeline->second.pipeline.store(pipeline, std::memory_order_release);
  creation_arguments.pipeline->second.pipeline_layout.store(creation_arguments.pipeline_layout,
                                                            std::memory_order_release);
  creation_arguments.pipeline->second.is_placeholder.store(false, std::memory_order_release);

  return true;
}

void VulkanPipelineCache::CreationThread(size_t thread_index) {
  // Created on the first queued pipeline whose shaders this thread translates.
  std::unique_ptr<SPIRVShaderTranslator> translator;
  while (true) {
    PipelineCreationArguments creation_arguments;
    {
      std::unique_lock<std::mutex> lock(creation_request_lock_);
      if (thread_index >= creation_threads_shutdown_from_ || creation_queue_.empty()) {
        if (creation_completion_set_event_ && creation_threads_busy_ == 0) {
          creation_completion_set_event_ = false;
          creation_completion_event_->Set();
        }
        if (thread_index >= creation_threads_shutdown_from_) {
          return;
        }
        creation_request_cond_.wait(lock);
        continue;
      }
      creation_arguments = creation_queue_.top();
      creation_queue_.pop();
      ++creation_threads_busy_;
    }

    CreateQueuedPipeline(creation_arguments, translator);
    if (creation_arguments.counted_by_storage_warmup) {
      storage_warmup_.FinishPending();
    }

    {
      std::lock_guard<std::mutex> lock(creation_request_lock_);
      --creation_threads_busy_;
    }
  }
}

bool VulkanPipelineCache::CreateQueuedPipeline(PipelineCreationArguments& creation_arguments,
                                               std::unique_ptr<SPIRVShaderTranslator>& translator) {
  // A pipeline a draw took stays in the queue, and is skipped here.
  Pipeline& pipeline = creation_arguments.pipeline->second;
  return pipeline_storage::CreateQueuedOnce(pipeline.is_placeholder, pipeline.creation_taken, [&] {
    bool prepared = true;
    if (creation_arguments.translate_shaders) {
      if (!translator) {
        translator = CreateShaderTranslator();
      }
      prepared = PrepareDeferredCreation(creation_arguments, *translator);
    }
    if (!prepared || !CreatePipeline(creation_arguments)) {
      // Before the pending flag is cleared, so the next draw sees the failure.
      pipeline.pipeline.store(VK_NULL_HANDLE, std::memory_order_release);
      pipeline.failure.MarkFailed();
    }
  });
}

bool VulkanPipelineCache::CreateNextQueuedPipeline(
    std::unique_ptr<SPIRVShaderTranslator>& translator) {
  PipelineCreationArguments creation_arguments;
  {
    std::lock_guard<std::mutex> lock(creation_request_lock_);
    if (creation_queue_.empty()) {
      return false;
    }
    creation_arguments = creation_queue_.top();
    creation_queue_.pop();
  }
  CreateQueuedPipeline(creation_arguments, translator);
  if (creation_arguments.counted_by_storage_warmup) {
    storage_warmup_.FinishPending();
  }
  return true;
}

void VulkanPipelineCache::StartStorageWarmUp(
    std::span<const PipelineStoredDescription> stored_descriptions,
    const std::set<std::pair<u64, u64>>& shader_translations_needed) {
  storage_warmup_start_ = rex::Clock::GetHostTickCount();
  // Creation threads translate analyzed shaders only.
  std::vector<VulkanShader*> shaders_to_analyze;
  for (auto it = shader_translations_needed.cbegin(); it != shader_translations_needed.cend();
       ++it) {
    if (it != shader_translations_needed.cbegin() && std::prev(it)->first == it->first) {
      continue;
    }
    if (auto shader_it = shaders_.find(it->first);
        shader_it != shaders_.end() && !shader_it->second->IsUcodeAnalyzed()) {
      shaders_to_analyze.push_back(shader_it->second.get());
    }
  }
  const std::string dump_shaders_path = command_processor_.GetXenosSettings().dump_shaders.Get();
  RunTranslationGroups(
      shaders_to_analyze.size(), std::max<size_t>(rex::platform::GetLogicalProcessorCount(), 2) - 1,
      [] { return std::make_unique<string::StringBuffer>(); },
      [&](string::StringBuffer& ucode_disasm_buffer, size_t shader_index) {
        shaders_to_analyze[shader_index]->AnalyzeUcode(ucode_disasm_buffer, dump_shaders_path);
      });
  for (const auto& [shader_hash, modification] : shader_translations_needed) {
    if (auto shader_it = shaders_.find(shader_hash); shader_it != shaders_.end()) {
      shader_it->second->GetOrCreateTranslation(modification);
    }
  }

  size_t queued_count = 0;
  for (const PipelineStoredDescription& stored_description : stored_descriptions) {
    const PipelineDescription& description = stored_description.description;
    if (pipelines_.find(description) != pipelines_.end()) {
      continue;
    }
    auto& pipeline = *pipelines_.emplace(description, Pipeline()).first;
    pipeline.second.failure.MarkFromStorage();
    PipelineCreationArguments creation_arguments;
    if (!TryGetPipelineCreationArgumentsForDescription(description, &pipeline, creation_arguments,
                                                       true)) {
      pipelines_.erase(description);
      continue;
    }
    creation_arguments.priority = GetStoredPipelinePriority(description, creation_arguments);
    // Counted before it is queued, as the persistent creation threads may pop it right away.
    creation_arguments.counted_by_storage_warmup = true;
    storage_warmup_.AddPending();
    QueuePipelineCreation(creation_arguments);
    ++queued_count;
  }
  if (!queued_count) {
    return;
  }

  // The persistent creation threads take part, so only the rest of the budget is added.
  size_t thread_count = GetStorageCreationThreadCount();
  thread_count =
      std::min(thread_count - std::min(thread_count - 1, creation_threads_.size()), queued_count);
  storage_warmup_.Start(thread_count, "Vulkan Pipelines", [this] {
    return [this, translator = std::unique_ptr<SPIRVShaderTranslator>()]() mutable {
      return CreateNextQueuedPipeline(translator);
    };
  });
  REXGPU_INFO(
      "Queued {} graphics pipelines from Vulkan storage for the background warm-up on {} threads "
      "in {} milliseconds",
      queued_count, storage_warmup_.GetThreadCount(),
      (rex::Clock::GetHostTickCount() - storage_warmup_start_) * 1000 /
          rex::Clock::GetHostTickFrequency());
}

void VulkanPipelineCache::StorageWriteThread() {
  ShaderStoredHeader shader_header;
  // Zeroed so padding bits never reach the file.
  std::memset(&shader_header, 0, sizeof(shader_header));

  std::vector<u32> ucode_guest_endian;
  ucode_guest_endian.reserve(0xFFFF);

  bool flush_shaders = false;
  bool flush_pipelines = false;

  while (true) {
    if (flush_shaders) {
      flush_shaders = false;
      REX_ASSERT(storage_.shader_file.is_open());
      storage_.shader_file.flush();
    }
    if (flush_pipelines) {
      flush_pipelines = false;
      REX_ASSERT(storage_.pipeline_file.is_open());
      storage_.pipeline_file.flush();
    }

    const Shader* shader = nullptr;
    PipelineStoredDescription pipeline_description;
    bool write_pipeline = false;
    {
      std::unique_lock<std::mutex> lock(storage_.write_request_lock);
      if (storage_.write_thread_shutdown) {
        return;
      }
      if (!storage_.write_shader_queue.empty()) {
        shader = storage_.write_shader_queue.front();
        storage_.write_shader_queue.pop_front();
      } else if (storage_.write_flush_shaders) {
        storage_.write_flush_shaders = false;
        flush_shaders = true;
      }
      if (!storage_.write_pipeline_queue.empty()) {
        pipeline_description = storage_.write_pipeline_queue.front();
        storage_.write_pipeline_queue.pop_front();
        write_pipeline = true;
      } else if (storage_.write_flush_pipelines) {
        storage_.write_flush_pipelines = false;
        flush_pipelines = true;
      }
      if (!shader && !write_pipeline && !flush_shaders && !flush_pipelines) {
        storage_.write_request_cond.wait(lock);
        continue;
      }
    }

    if (shader) {
      shader_header.ucode_data_hash = shader->GetUcodeDataHash();
      shader_header.ucode_dword_count = shader->GetUcodeDwordCount();
      shader_header.type = shader->GetType();
      REX_ASSERT(storage_.shader_file.is_open());
      platform::AppendStorageFile(storage_.shader_file, &shader_header, sizeof(shader_header));
      if (shader_header.ucode_dword_count) {
        ucode_guest_endian.resize(shader_header.ucode_dword_count);
        // The hash is calculated over guest endianness, so swap back.
        memory::copy_and_swap(ucode_guest_endian.data(), shader->GetUcodeDwords(),
                              shader_header.ucode_dword_count);
        platform::AppendStorageFile(storage_.shader_file, ucode_guest_endian.data(),
                                    shader_header.ucode_dword_count * sizeof(u32));
      }
    }

    if (write_pipeline) {
      REX_ASSERT(storage_.pipeline_file.is_open());
      platform::AppendStorageFile(storage_.pipeline_file, &pipeline_description,
                                  sizeof(pipeline_description));
    }
  }
}

}  // namespace rex::gpu::vulkan
