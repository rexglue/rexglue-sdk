/**
 * @file        gpu/xenos/vulkan/texture_descriptor_reuse.h
 * @brief       The image infos of the last texture descriptor set written for a shader stage.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <cstddef>
#include <vector>

#include <rex/types.h>

namespace rex::gpu::vulkan {

/**
 * Keeps the image infos of a written texture descriptor set, textures first, then samplers, so a
 * later draw with the same views, samplers and layouts can keep the set. ImageInfo is
 * VkDescriptorImageInfo in the driver.
 */
template <typename ImageInfo>
class KeptTextureDescriptors {
 public:
  /** Whether the kept set holds exactly these infos. */
  bool Matches(u32 texture_count, u32 sampler_count, const ImageInfo* infos) const {
    if (!valid_ || texture_count != texture_count_ || sampler_count != sampler_count_) {
      return false;
    }
    // Field by field: VkDescriptorImageInfo has padding.
    for (size_t i = 0; i < infos_.size(); ++i) {
      const ImageInfo& kept = infos_[i];
      const ImageInfo& info = infos[i];
      if (kept.sampler != info.sampler || kept.imageView != info.imageView ||
          kept.imageLayout != info.imageLayout) {
        return false;
      }
    }
    return true;
  }

  void Keep(u32 texture_count, u32 sampler_count, const ImageInfo* infos) {
    infos_.assign(infos, infos + texture_count + sampler_count);
    texture_count_ = texture_count;
    sampler_count_ = sampler_count;
    valid_ = true;
  }

  void Invalidate() { valid_ = false; }

 private:
  std::vector<ImageInfo> infos_;
  u32 texture_count_ = 0;
  u32 sampler_count_ = 0;
  bool valid_ = false;
};

}  // namespace rex::gpu::vulkan
