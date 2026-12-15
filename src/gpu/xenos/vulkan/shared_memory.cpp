/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include "gpu/xenos/vulkan/command_processor.h"
#include "gpu/xenos/vulkan/deferred_command_buffer.h"
#include "gpu/xenos/vulkan/shared_memory.h"
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/zero_copy_policy.h"
#include <rex/logging/log_category.h>
#include <rex/platform/perf.h>
#include <rex/math.h>
#include <rex/bit.h>
#include "gpu/xenos/host/vulkan/vulkan_objects.h"

namespace rex::gpu::vulkan {

VulkanSharedMemory::VulkanSharedMemory(VulkanCommandProcessor& command_processor,
                                       IPhysicalMemory& memory, IPhysicalWriteWatch& watch,
                                       VkPipelineStageFlags guest_shader_pipeline_stages)
    : SharedMemory(memory, watch),
      command_processor_(command_processor),
      guest_shader_pipeline_stages_(guest_shader_pipeline_stages) {}

VulkanSharedMemory::~VulkanSharedMemory() {
  Shutdown(true);
}

bool VulkanSharedMemory::Initialize() {
  SetExactWriteInvalidation(command_processor_.GetXenosSettings().exact_write_invalidation.Get());
  InitializeCommon();

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  const VkBufferCreateFlags sparse_flags =
      VK_BUFFER_CREATE_SPARSE_BINDING_BIT | VK_BUFFER_CREATE_SPARSE_RESIDENCY_BIT;

  VkBufferCreateInfo buffer_create_info;
  buffer_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_create_info.pNext = nullptr;
  buffer_create_info.flags = sparse_flags;
  buffer_create_info.size = kBufferSize;
  buffer_create_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                             VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
  buffer_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  buffer_create_info.queueFamilyIndexCount = 0;
  buffer_create_info.pQueueFamilyIndices = nullptr;
  // An imported buffer is whole, so neither the sparse nor the device-local buffer is created.
  if (command_processor_.GetXenosSettings().zero_copy_shared_memory.Get()) {
    TryInitializeZeroCopy();
  }
  if (!zero_copy_ && command_processor_.GetVulkanSettings().early_shared_memory_uploads.Get()) {
    TrackSubmissionPages();
  }
  if (!zero_copy_ && command_processor_.GetVulkanSettings().sparse_shared_memory.Get() &&
      vulkan_device->GetProperties().sparseResidencyBuffer) {
    if (dfn.vkCreateBuffer(device, &buffer_create_info, nullptr, &buffer_) == VK_SUCCESS) {
      VkMemoryRequirements buffer_memory_requirements;
      dfn.vkGetBufferMemoryRequirements(device, buffer_, &buffer_memory_requirements);
      if (rex::bit_scan_forward(buffer_memory_requirements.memoryTypeBits &
                                    vulkan_device->GetMemoryTypes().device_local,
                                &buffer_memory_type_)) {
        u32 allocation_size_log2;
        rex::bit_scan_forward(
            std::max(static_cast<u64>(buffer_memory_requirements.alignment), static_cast<u64>(1)),
            &allocation_size_log2);
        if (allocation_size_log2 < kBufferSizeLog2) {
          // Windows drivers cap allocations at 4096 in total, so use at most 1024 here.
          InitializeSparseHostGPUMemory(
              std::max(allocation_size_log2, std::max(kHostGPUMemoryOptimalSparseAllocationLog2,
                                                      kBufferSizeLog2 - static_cast<u32>(10))));
        } else {
          dfn.vkDestroyBuffer(device, buffer_, nullptr);
          buffer_ = VK_NULL_HANDLE;
        }
      } else {
        REXGPU_ERROR(
            "Shared memory: Failed to get a device-local Vulkan memory type "
            "for the sparse buffer");
        dfn.vkDestroyBuffer(device, buffer_, nullptr);
        buffer_ = VK_NULL_HANDLE;
      }
    } else {
      REXGPU_ERROR("Shared memory: Failed to create the {} MB Vulkan sparse buffer",
                   kBufferSize >> 20);
    }
  }

  if (buffer_ == VK_NULL_HANDLE) {
    REXGPU_INFO(
        "Vulkan sparse binding is not used for shared memory emulation. Video "
        "memory usage may increase significantly because a full {} MB buffer "
        "will be created",
        kBufferSize >> 20);
    buffer_create_info.flags &= ~sparse_flags;
    if (dfn.vkCreateBuffer(device, &buffer_create_info, nullptr, &buffer_) != VK_SUCCESS) {
      REXGPU_ERROR("Shared memory: Failed to create the {} MB Vulkan buffer", kBufferSize >> 20);
      Shutdown();
      return false;
    }
    VkMemoryRequirements buffer_memory_requirements;
    dfn.vkGetBufferMemoryRequirements(device, buffer_, &buffer_memory_requirements);
    if (!rex::bit_scan_forward(buffer_memory_requirements.memoryTypeBits &
                                   vulkan_device->GetMemoryTypes().device_local,
                               &buffer_memory_type_)) {
      REXGPU_ERROR(
          "Shared memory: Failed to get a device-local Vulkan memory type for "
          "the buffer");
      Shutdown();
      return false;
    }
    VkMemoryAllocateInfo buffer_memory_allocate_info;
    VkMemoryAllocateInfo* buffer_memory_allocate_info_last = &buffer_memory_allocate_info;
    buffer_memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    buffer_memory_allocate_info.pNext = nullptr;
    buffer_memory_allocate_info.allocationSize = buffer_memory_requirements.size;
    buffer_memory_allocate_info.memoryTypeIndex = buffer_memory_type_;
    VkMemoryDedicatedAllocateInfo buffer_memory_dedicated_allocate_info;
    if (vulkan_device->GetExtensions().ext_1_1_KHR_dedicated_allocation) {
      buffer_memory_allocate_info_last->pNext = &buffer_memory_dedicated_allocate_info;
      buffer_memory_allocate_info_last =
          reinterpret_cast<VkMemoryAllocateInfo*>(&buffer_memory_dedicated_allocate_info);
      buffer_memory_dedicated_allocate_info.sType =
          VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
      buffer_memory_dedicated_allocate_info.pNext = nullptr;
      buffer_memory_dedicated_allocate_info.image = VK_NULL_HANDLE;
      buffer_memory_dedicated_allocate_info.buffer = buffer_;
    }
    VkDeviceMemory buffer_memory;
    if (dfn.vkAllocateMemory(device, &buffer_memory_allocate_info, nullptr, &buffer_memory) !=
        VK_SUCCESS) {
      REXGPU_ERROR(
          "Shared memory: Failed to allocate {} MB of memory for the Vulkan "
          "buffer",
          kBufferSize >> 20);
      Shutdown();
      return false;
    }
    buffer_memory_.push_back(buffer_memory);
    if (dfn.vkBindBufferMemory(device, buffer_, buffer_memory, 0) != VK_SUCCESS) {
      REXGPU_ERROR("Shared memory: Failed to bind memory to the Vulkan buffer");
      Shutdown();
      return false;
    }
  }

  last_usage_ = Usage::kTransferDestination;
  last_written_range_ = std::make_pair<u32, u32>(0, 0);

  upload_buffer_pool_ = std::make_unique<gpu::vulkan::VulkanUploadBufferPool>(
      vulkan_device, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
      rex::RoundUpPow2(gpu::vulkan::VulkanUploadBufferPool::kDefaultPageSize,
                       static_cast<size_t>(1) << GetPageSizeLog2()));

  return true;
}

bool VulkanSharedMemory::TryInitializeZeroCopy() {
  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  if (!vulkan_device->GetExtensions().ext_EXT_external_memory_host) {
    REXGPU_INFO(
        "Shared memory: VK_EXT_external_memory_host is unavailable, guest memory is copied");
    return false;
  }
  auto mapping = GetMemory().MapPhysicalHostView();
  if (!mapping) {
    REXGPU_INFO("Shared memory: no host view of guest memory to import: {}",
                mapping.error().message);
    return false;
  }
  void* const host_pointer = mapping->data.data();
  const VkDeviceSize alignment = vulkan_device->GetProperties().minImportedHostPointerAlignment;
  if (!zero_copy::CanImportHostRange(reinterpret_cast<uintptr_t>(host_pointer),
                                     mapping->data.size(), alignment, kBufferSize)) {
    REXGPU_INFO("Shared memory: guest memory at {} is not aligned to the {} byte import alignment",
                host_pointer, alignment);
    return false;
  }

  VkMemoryHostPointerPropertiesEXT host_pointer_properties = {};
  host_pointer_properties.sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT;
  if (dfn.vkGetMemoryHostPointerPropertiesEXT(
          device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, host_pointer,
          &host_pointer_properties) != VK_SUCCESS) {
    REXGPU_INFO("Shared memory: the device cannot import the guest memory pointer");
    return false;
  }

  const VkBufferUsageFlags buffer_usage =
      VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
  // The handle type must be importable for this usage (VUID-VkBufferCreateInfo-pNext-00920).
  const gpu::vulkan::VulkanInstance::Functions& ifn =
      vulkan_device->GetVulkanInstance()->GetFunctions();
  if (!ifn.vkGetPhysicalDeviceExternalBufferProperties) {
    REXGPU_INFO(
        "Shared memory: external buffer properties are unavailable, guest memory is copied");
    return false;
  }
  // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): set before use
  VkPhysicalDeviceExternalBufferInfo external_buffer_info = {};
  external_buffer_info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
  external_buffer_info.usage = buffer_usage;
  external_buffer_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
  VkExternalBufferProperties external_buffer_properties = {};
  external_buffer_properties.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
  ifn.vkGetPhysicalDeviceExternalBufferProperties(
      vulkan_device->GetPhysicalDevice(), &external_buffer_info, &external_buffer_properties);
  const VkExternalMemoryProperties& external_memory_properties =
      external_buffer_properties.externalMemoryProperties;
  const bool importable = (external_memory_properties.externalMemoryFeatures &
                           VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
  const bool handle_type_compatible = (external_memory_properties.compatibleHandleTypes &
                                       VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT) != 0;
  const bool dedicated_only = (external_memory_properties.externalMemoryFeatures &
                               VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT) != 0;
  const gpu::vulkan::VulkanDevice::Extensions& device_extensions = vulkan_device->GetExtensions();
  const bool dedicated_available = device_extensions.ext_1_1_KHR_dedicated_allocation;
  if (zero_copy::GetHostImportBinding(importable, handle_type_compatible, dedicated_only,
                                      dedicated_available) ==
      zero_copy::HostImportBinding::kUnavailable) {
    REXGPU_INFO("Shared memory: the buffer cannot import host memory (features {:#x})",
                u32(external_memory_properties.externalMemoryFeatures));
    return false;
  }

  // Binding imported memory needs the handle type on the buffer
  // (VUID-vkBindBufferMemory-memory-02985).
  VkExternalMemoryBufferCreateInfo external_memory_buffer_create_info = {};
  external_memory_buffer_create_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
  external_memory_buffer_create_info.handleTypes =
      VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
  VkBufferCreateInfo buffer_create_info = {};
  buffer_create_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_create_info.pNext = &external_memory_buffer_create_info;
  buffer_create_info.size = kBufferSize;
  buffer_create_info.usage = buffer_usage;
  buffer_create_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VkBuffer buffer;
  if (dfn.vkCreateBuffer(device, &buffer_create_info, nullptr, &buffer) != VK_SUCCESS) {
    REXGPU_ERROR("Shared memory: Failed to create the {} MB Vulkan buffer for guest memory",
                 kBufferSize >> 20);
    return false;
  }
  VkMemoryRequirements buffer_memory_requirements;
  bool dedicated_required = dedicated_only;
  if (device_extensions.ext_1_1_KHR_get_memory_requirements2 && dedicated_available) {
    // The buffer may require dedicated memory too (VUID-vkBindBufferMemory-buffer-01444).
    VkMemoryDedicatedRequirements dedicated_requirements = {};
    dedicated_requirements.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_REQUIREMENTS;
    VkMemoryRequirements2 buffer_memory_requirements2 = {};
    buffer_memory_requirements2.sType = VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2;
    buffer_memory_requirements2.pNext = &dedicated_requirements;
    VkBufferMemoryRequirementsInfo2 buffer_memory_requirements_info = {};
    buffer_memory_requirements_info.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_REQUIREMENTS_INFO_2;
    buffer_memory_requirements_info.buffer = buffer;
    dfn.vkGetBufferMemoryRequirements2(device, &buffer_memory_requirements_info,
                                       &buffer_memory_requirements2);
    buffer_memory_requirements = buffer_memory_requirements2.memoryRequirements;
    dedicated_required |= dedicated_requirements.requiresDedicatedAllocation != VK_FALSE;
  } else {
    dfn.vkGetBufferMemoryRequirements(device, buffer, &buffer_memory_requirements);
  }
  const zero_copy::HostImportBinding binding = zero_copy::GetHostImportBinding(
      importable, handle_type_compatible, dedicated_required, dedicated_available);
  if (binding == zero_copy::HostImportBinding::kUnavailable) {
    REXGPU_INFO("Shared memory: the buffer requires dedicated memory, guest memory is copied");
    dfn.vkDestroyBuffer(device, buffer, nullptr);
    return false;
  }
  const gpu::vulkan::VulkanDevice::MemoryTypes& memory_types = vulkan_device->GetMemoryTypes();
  const u32 memory_type = zero_copy::SelectImportMemoryType(
      buffer_memory_requirements.memoryTypeBits, host_pointer_properties.memoryTypeBits,
      memory_types.host_visible, memory_types.host_coherent, memory_types.device_local);
  if (memory_type == zero_copy::kNoMemoryType ||
      buffer_memory_requirements.size > VkDeviceSize(kBufferSize)) {
    REXGPU_INFO("Shared memory: no host coherent memory type can import guest memory");
    dfn.vkDestroyBuffer(device, buffer, nullptr);
    return false;
  }

  // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization): set before use
  VkImportMemoryHostPointerInfoEXT import_info = {};
  import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
  import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
  import_info.pHostPointer = host_pointer;
  VkMemoryDedicatedAllocateInfo dedicated_allocate_info = {};
  if (binding == zero_copy::HostImportBinding::kDedicated) {
    dedicated_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated_allocate_info.buffer = buffer;
    import_info.pNext = &dedicated_allocate_info;
  }
  VkMemoryAllocateInfo memory_allocate_info = {};
  memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  memory_allocate_info.pNext = &import_info;
  memory_allocate_info.allocationSize = kBufferSize;
  memory_allocate_info.memoryTypeIndex = memory_type;
  VkDeviceMemory memory;
  if (dfn.vkAllocateMemory(device, &memory_allocate_info, nullptr, &memory) != VK_SUCCESS) {
    REXGPU_INFO("Shared memory: the device failed to import {} MB of guest memory",
                kBufferSize >> 20);
    dfn.vkDestroyBuffer(device, buffer, nullptr);
    return false;
  }
  if (dfn.vkBindBufferMemory(device, buffer, memory, 0) != VK_SUCCESS) {
    REXGPU_ERROR("Shared memory: Failed to bind imported guest memory to the Vulkan buffer");
    dfn.vkFreeMemory(device, memory, nullptr);
    dfn.vkDestroyBuffer(device, buffer, nullptr);
    return false;
  }

  buffer_ = buffer;
  buffer_memory_type_ = memory_type;
  buffer_memory_.push_back(memory);
  host_view_ = std::move(*mapping);
  zero_copy_ = true;
  REXGPU_INFO("Shared memory: the buffer is imported guest memory (memory type {})", memory_type);
  return true;
}

void VulkanSharedMemory::Shutdown(bool from_destructor) {
  upload_buffer_pool_.reset();

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  gpu::vulkan::objects::DestroyAndNullHandle(dfn.vkDestroyBuffer, device, buffer_);
  for (VkDeviceMemory memory : buffer_memory_) {
    dfn.vkFreeMemory(device, memory, nullptr);
  }
  buffer_memory_.clear();
  // The view outlives the memory imported from it.
  host_view_.unmap.Reset();
  host_view_.data = {};
  zero_copy_ = false;
  written_since_submission_end_ = false;
  early_uploads_.clear();

  if (!from_destructor) {
    ShutdownCommon();
  }
}

void VulkanSharedMemory::CompletedSubmissionUpdated() {
  upload_buffer_pool_->Reclaim(command_processor_.GetCompletedSubmission());
}

void VulkanSharedMemory::BeginSubmission() {
  ClearSubmissionPages();
  early_uploads_.clear();
}

void VulkanSharedMemory::RecordEarlyUploads(VkCommandBuffer command_buffer) {
  if (early_uploads_.empty()) {
    return;
  }
  const gpu::vulkan::VulkanDevice::Functions& dfn =
      command_processor_.GetVulkanDevice()->GetFunctions();
  // Earlier submissions may still use the pages in any way, and so may the commands after this.
  const SharedMemoryUsageMasks all = GetAllSharedMemoryUsageMasks(guest_shader_pipeline_stages_);
  const SharedMemoryUsageMasks upload =
      GetSharedMemoryUsageMasks(Usage::kTransferDestination, guest_shader_pipeline_stages_);
  VkDeviceSize start = VK_WHOLE_SIZE, end = 0;
  for (const EarlyUpload& early_upload : early_uploads_) {
    start = std::min(start, early_upload.region.dstOffset);
    end = std::max(end, early_upload.region.dstOffset + early_upload.region.size);
  }
  VkBufferMemoryBarrier barrier = {};
  barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  barrier.srcAccessMask = all.access_mask;
  barrier.dstAccessMask = upload.access_mask;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.buffer = buffer_;
  barrier.offset = start;
  barrier.size = end - start;
  dfn.vkCmdPipelineBarrier(command_buffer, all.stage_mask, upload.stage_mask, 0, 0, nullptr, 1,
                           &barrier, 0, nullptr);
  for (size_t i = 0; i < early_uploads_.size();) {
    const VkBuffer source = early_uploads_[i].source;
    upload_regions_.clear();
    for (; i < early_uploads_.size() && early_uploads_[i].source == source; ++i) {
      upload_regions_.push_back(early_uploads_[i].region);
    }
    dfn.vkCmdCopyBuffer(command_buffer, source, buffer_, static_cast<u32>(upload_regions_.size()),
                        upload_regions_.data());
  }
  upload_regions_.clear();
  early_uploads_.clear();
  barrier.srcAccessMask = upload.access_mask;
  barrier.dstAccessMask = all.access_mask;
  dfn.vkCmdPipelineBarrier(command_buffer, upload.stage_mask, all.stage_mask, 0, 0, nullptr, 1,
                           &barrier, 0, nullptr);
}

void VulkanSharedMemory::EndSubmission() {
  upload_buffer_pool_->FlushWrites();
  if (zero_copy_ && written_since_submission_end_) {
    // A fence wait alone does not make device writes visible to the host, which reads guest
    // memory next.
    command_processor_.PushBufferMemoryBarrier(
        buffer_, 0, VK_WHOLE_SIZE, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT,
        VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_QUEUE_FAMILY_IGNORED,
        VK_QUEUE_FAMILY_IGNORED, false);
    written_since_submission_end_ = false;
  }
}

void VulkanSharedMemory::Use(Usage usage, std::pair<u32, u32> written_range) {
  written_range.first = std::min(written_range.first, kBufferSize);
  written_range.second = std::min(written_range.second, kBufferSize - written_range.first);
  REX_ASSERT(usage != Usage::kRead || !written_range.second);
  if (usage != Usage::kRead) {
    written_since_submission_end_ = true;
  }
  SharedMemoryUsageBarrier barrier = GetSharedMemoryUsageBarrier(
      last_usage_, last_written_range_.second, usage, written_range.second);
  if (barrier != SharedMemoryUsageBarrier::kNone) {
    SharedMemoryUsageMasks src =
        GetSharedMemoryUsageMasks(last_usage_, guest_shader_pipeline_stages_);
    SharedMemoryUsageMasks dst = GetSharedMemoryUsageMasks(usage, guest_shader_pipeline_stages_);
    VkDeviceSize offset, size;
    switch (barrier) {
      case SharedMemoryUsageBarrier::kLastWrittenRange:
        offset = static_cast<VkDeviceSize>(last_written_range_.first);
        size = static_cast<VkDeviceSize>(last_written_range_.second);
        break;
      case SharedMemoryUsageBarrier::kWrittenRange:
        offset = static_cast<VkDeviceSize>(written_range.first);
        size = static_cast<VkDeviceSize>(written_range.second);
        break;
      default:
        offset = 0;
        size = VK_WHOLE_SIZE;
        last_usage_ = usage;
        break;
    }
    command_processor_.PushBufferMemoryBarrier(
        buffer_, offset, size, src.stage_mask, dst.stage_mask, src.access_mask, dst.access_mask,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, false);
  }
  last_written_range_ = written_range;
}

bool VulkanSharedMemory::AllocateSparseHostGPUMemoryRange(u32 offset_allocations,
                                                          u32 length_allocations) {
  if (!length_allocations) {
    return true;
  }

  const gpu::vulkan::VulkanDevice* const vulkan_device = command_processor_.GetVulkanDevice();
  const gpu::vulkan::VulkanDevice::Functions& dfn = vulkan_device->GetFunctions();
  const VkDevice device = vulkan_device->GetDevice();

  VkMemoryAllocateInfo memory_allocate_info;
  memory_allocate_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  memory_allocate_info.pNext = nullptr;
  memory_allocate_info.allocationSize = length_allocations
                                        << GetHostGPUMemorySparseGranularityLog2();
  memory_allocate_info.memoryTypeIndex = buffer_memory_type_;
  VkDeviceMemory memory;
  if (dfn.vkAllocateMemory(device, &memory_allocate_info, nullptr, &memory) != VK_SUCCESS) {
    REXGPU_FAIL(false, "Shared memory failed to allocate sparse buffer memory");
  }
  buffer_memory_.push_back(memory);

  VkSparseMemoryBind bind;
  bind.resourceOffset = offset_allocations << GetHostGPUMemorySparseGranularityLog2();
  bind.size = memory_allocate_info.allocationSize;
  bind.memory = memory;
  bind.memoryOffset = 0;
  bind.flags = 0;
  VkPipelineStageFlags bind_wait_stage_mask =
      VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
      VK_PIPELINE_STAGE_TRANSFER_BIT;
  if (vulkan_device->GetProperties().tessellationShader) {
    bind_wait_stage_mask |= VK_PIPELINE_STAGE_TESSELLATION_EVALUATION_SHADER_BIT;
  }
  command_processor_.SparseBindBuffer(buffer_, 1, &bind, bind_wait_stage_mask);

  return true;
}

bool VulkanSharedMemory::UploadRanges(const std::vector<std::pair<u32, u32>>& upload_page_ranges) {
  REX_PROFILE_SCOPE("gpu");
  if (upload_page_ranges.empty()) {
    return true;
  }
  if (zero_copy_) {
    // The buffer is guest memory, so the pages only become valid.
    for (const std::pair<u32, u32>& upload_range : upload_page_ranges) {
      MarkRangeValid(upload_range.first << GetPageSizeLog2(),
                     upload_range.second << GetPageSizeLog2(), false);
    }
    return true;
  }
  const bool early = IsUploadBeforeUse();
  if (!early) {
    // The ranges are sorted, so front and back bound the barrier.
    Use(Usage::kTransferDestination,
        std::make_pair(upload_page_ranges.front().first << GetPageSizeLog2(),
                       (upload_page_ranges.back().first + upload_page_ranges.back().second -
                        upload_page_ranges.front().first)
                           << GetPageSizeLog2()));
    command_processor_.SubmitBarriers(true);
  }
  DeferredCommandBuffer& command_buffer = command_processor_.GetDeferredCommandBuffer();
  u64 submission_current = command_processor_.GetCurrentSubmission();
  bool successful = true;
  upload_regions_.clear();
  VkBuffer upload_buffer_previous = VK_NULL_HANDLE;
  const auto record_regions = [&] {
    if (upload_regions_.empty()) {
      return;
    }
    REX_ASSERT(upload_buffer_previous != VK_NULL_HANDLE);
    if (early) {
      for (const VkBufferCopy& region : upload_regions_) {
        early_uploads_.push_back({upload_buffer_previous, region});
      }
    } else {
      command_buffer.CmdVkCopyBuffer(upload_buffer_previous, buffer_,
                                     static_cast<u32>(upload_regions_.size()),
                                     upload_regions_.data());
    }
    upload_regions_.clear();
  };
  for (auto upload_range : upload_page_ranges) {
    u32 upload_range_start = upload_range.first;
    u32 upload_range_length = upload_range.second;
    while (upload_range_length) {
      VkBuffer upload_buffer;
      VkDeviceSize upload_buffer_offset, upload_buffer_size;
      u8* upload_buffer_mapping = upload_buffer_pool_->RequestPartial(
          submission_current, upload_range_length << GetPageSizeLog2(),
          static_cast<size_t>(1) << GetPageSizeLog2(), upload_buffer, upload_buffer_offset,
          upload_buffer_size);
      if (upload_buffer_mapping == nullptr) {
        REXGPU_ERROR("Shared memory: Failed to get a Vulkan upload buffer");
        successful = false;
        break;
      }
      MarkRangeValid(upload_range_start << GetPageSizeLog2(), static_cast<u32>(upload_buffer_size),
                     false);
      const u8* upload_source =
          GetPhysicalForRead(GetMemory(), upload_range_start << GetPageSizeLog2(),
                             static_cast<u32>(upload_buffer_size));
      if (!upload_source) {
        successful = false;
        break;
      }
      std::memcpy(upload_buffer_mapping, upload_source, upload_buffer_size);
      if (upload_buffer_previous != upload_buffer) {
        record_regions();
      }
      upload_buffer_previous = upload_buffer;
      VkBufferCopy& upload_region = upload_regions_.emplace_back();
      upload_region.srcOffset = upload_buffer_offset;
      upload_region.dstOffset = static_cast<VkDeviceSize>(upload_range_start) << GetPageSizeLog2();
      upload_region.size = upload_buffer_size;
      u32 upload_buffer_pages = static_cast<u32>(upload_buffer_size >> GetPageSizeLog2());
      upload_range_start += upload_buffer_pages;
      upload_range_length -= upload_buffer_pages;
    }
    if (!successful) {
      break;
    }
  }
  record_regions();
  return successful;
}

}  // namespace rex::gpu::vulkan
