/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 *
 * @modified    Rien Gupta, 2026 - Upload blit planning moved out of the Vulkan texture cache
 */
#pragma once

#include <algorithm>
#include <array>

#include <rex/types.h>
#include <rex/xenos/texture.h>

namespace rex::gpu {

/** Upload blit shaders by host block size: 4, 8 and 16 bytes. */
constexpr u32 kUploadBlitShaderCount = 3;
constexpr u32 kUploadBlitShaderNone = UINT32_MAX;

/** The shader for a host block size, or kUploadBlitShaderNone if none moves it. */
constexpr u32 GetUploadBlitShaderIndex(u32 bytes_per_host_block) {
  switch (bytes_per_host_block) {
    case 4:
      return 0;
    case 8:
      return 1;
    case 16:
      return 2;
    default:
      return kUploadBlitShaderNone;
  }
}

/** Bytes of one staging texel, which holds one host block. */
constexpr u32 GetUploadBlitTexelBytes(u32 shader_index) {
  return UINT32_C(4) << shader_index;
}

/** Push constants of texture_upload_blit_*.cs.glsl. */
struct UploadBlitConstants {
  u32 offset_blocks;  /**< Level offset in the scratch buffer, in host blocks. */
  u32 pitch_blocks;   /**< Host blocks per scratch row. */
  u32 slice_blocks;   /**< Host blocks per scratch array layer. */
  u32 dest_offset_y;  /**< First staging row of the level. */
  u32 size_blocks[2]; /**< Level extent in host blocks. */
};
static_assert(sizeof(UploadBlitConstants) == 24);

struct UploadBlitLevel {
  u32 level;
  UploadBlitConstants constants;
};

/**
 * Levels stacked down one staging image, so a whole chain dispatches without barriers between
 * levels. Levels are added in order; the first that cannot be blit ends the plan and it and the
 * levels after it keep the buffer copy.
 */
struct UploadBlitPlan {
  std::array<UploadBlitLevel, xenos::kTextureMaxMips> levels{};
  u32 level_count = 0;
  u32 columns = 0; /**< Staging width in texels. */
  u32 rows = 0;    /**< Staging height in texels. */

  /**
   * @param offset_bytes Level offset in the scratch buffer.
   * @param pitch_blocks Host blocks per scratch row.
   * @param layer_bytes Bytes per scratch array layer.
   * @param texels_x Copy extent in host texels, already clamped to the footprint.
   * @param layers Array layers.
   * @return False if the extent is not whole host blocks or the offsets do not fit the shader.
   */
  bool AddLevel(u32 level, u64 offset_bytes, u32 pitch_blocks, u64 layer_bytes, u32 texels_x,
                u32 texels_y, u32 host_block_width, u32 host_block_height, u32 bytes_per_host_block,
                u32 layers) {
    if (level_count >= levels.size() || !bytes_per_host_block || !texels_x || !texels_y ||
        texels_x % host_block_width || texels_y % host_block_height ||
        offset_bytes % bytes_per_host_block || layer_bytes % bytes_per_host_block) {
      return false;
    }
    u64 offset_blocks = offset_bytes / bytes_per_host_block;
    u64 layer_blocks = layer_bytes / bytes_per_host_block;
    // The shader indexes the buffer with 32 bits.
    if (offset_blocks + layer_blocks * std::max(layers, UINT32_C(1)) > UINT32_MAX) {
      return false;
    }
    UploadBlitLevel& blit_level = levels[level_count++];
    blit_level.level = level;
    blit_level.constants.offset_blocks = static_cast<u32>(offset_blocks);
    blit_level.constants.pitch_blocks = pitch_blocks;
    blit_level.constants.slice_blocks = static_cast<u32>(layer_blocks);
    blit_level.constants.dest_offset_y = rows;
    blit_level.constants.size_blocks[0] = texels_x / host_block_width;
    blit_level.constants.size_blocks[1] = texels_y / host_block_height;
    columns = std::max(columns, blit_level.constants.size_blocks[0]);
    rows += blit_level.constants.size_blocks[1];
    return true;
  }
};

/** Above this the staging image is not grown and the upload keeps the buffer copy. */
constexpr u64 kUploadBlitStagingMaxBytes = u64{256} << 20;

struct UploadBlitStagingSize {
  u32 width = 0;
  u32 height = 0;
  u32 layers = 0;
};

enum class UploadBlitStagingAction : u8 {
  kReuse,   /**< The current image holds the request. */
  kGrow,    /**< Create an image of the returned size. */
  kDecline, /**< Use the buffer copy and keep the current image. */
};

struct UploadBlitStagingDecision {
  UploadBlitStagingAction action;
  UploadBlitStagingSize size; /**< For kGrow. */
  u64 bytes;                  /**< For kGrow. */
};

/**
 * The staging image only grows, so a title alternating between sizes stops recreating it. Each
 * axis grows on its own, so the grown size is capped; a size that already failed to allocate is
 * not tried again until a smaller one succeeds.
 *
 * @param failed_bytes Size of the last failed allocation, 0 if none.
 */
constexpr UploadBlitStagingDecision ChooseUploadBlitStaging(
    UploadBlitStagingSize current, UploadBlitStagingSize request, u32 texel_bytes, u64 failed_bytes,
    u32 max_dimension_2d, u32 max_layers, u64 max_bytes = kUploadBlitStagingMaxBytes) {
  if (current.width >= request.width && current.height >= request.height &&
      current.layers >= request.layers && current.width && current.height && current.layers) {
    return {UploadBlitStagingAction::kReuse, current, 0};
  }
  UploadBlitStagingSize size{std::max(current.width, request.width),
                             std::max(current.height, request.height),
                             std::max(current.layers, request.layers)};
  u64 bytes = u64{size.width} * size.height * size.layers * texel_bytes;
  if (!size.width || !size.height || !size.layers || bytes > max_bytes ||
      size.width > max_dimension_2d || size.height > max_dimension_2d || size.layers > max_layers ||
      (failed_bytes && bytes >= failed_bytes)) {
    return {UploadBlitStagingAction::kDecline, current, 0};
  }
  return {UploadBlitStagingAction::kGrow, size, bytes};
}

}  // namespace rex::gpu
