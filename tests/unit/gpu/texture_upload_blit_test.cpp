/**
 * @file        tests/unit/gpu/texture_upload_blit_test.cpp
 * @brief       Planning of the compute blit that moves loaded texture levels through a staging
 * image.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>

#include "gpu/xenos/host/vulkan/vulkan_settings.h"
#include "gpu/xenos/pipeline/texture/host_extent.h"
#include "gpu/xenos/pipeline/texture/upload_blit.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::ChooseUploadBlitStaging;
using rex::gpu::ClampScaledMipCopyExtent;
using rex::gpu::GetUploadBlitShaderIndex;
using rex::gpu::GetUploadBlitTexelBytes;
using rex::gpu::kUploadBlitShaderNone;
using rex::gpu::kUploadBlitStagingMaxBytes;
using rex::gpu::UploadBlitPlan;
using rex::gpu::UploadBlitStagingAction;
using rex::gpu::UploadBlitStagingSize;

struct VulkanOwner : rex::gpu::vulkan::VulkanSettings {
  VulkanOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~VulkanOwner() { REX_SETTINGS().Unregister(*this); }
};

/** Scratch layout of one level as the Vulkan load lays it out, 2D, one block per texel. */
struct Level {
  u64 offset_bytes;
  u32 pitch_blocks;
  u32 height_blocks;
  u32 texels_x;
  u32 texels_y;
};

/**
 * Lays out a mip chain like the load: each level's footprint is the guest mip scaled, with the
 * pitch rounded up to 8 blocks, and the layers of a level follow each other.
 */
std::vector<Level> LayOutChain(u32 width, u32 height, u32 scale, u32 levels, u32 layers,
                               u32 bytes_per_block) {
  std::vector<Level> chain;
  u64 offset = 0;
  for (u32 level = 0; level < levels; ++level) {
    Level l;
    l.offset_bytes = offset;
    l.pitch_blocks = rex::RoundUp(std::max(width >> level, UINT32_C(1)) * scale, UINT32_C(8));
    l.height_blocks = std::max(height >> level, UINT32_C(1)) * scale;
    l.texels_x = ClampScaledMipCopyExtent(width, scale, level, l.pitch_blocks);
    l.texels_y = ClampScaledMipCopyExtent(height, scale, level, l.height_blocks);
    chain.push_back(l);
    offset += u64{l.pitch_blocks} * l.height_blocks * bytes_per_block * layers;
  }
  return chain;
}

}  // namespace

REX_TEST_CASE("An upload blit shader moves 4, 8 and 16 byte host blocks only",
              "[gpu][texture_cache][upload_blit]") {
  CHECK(GetUploadBlitShaderIndex(4) == 0);
  CHECK(GetUploadBlitShaderIndex(8) == 1);
  CHECK(GetUploadBlitShaderIndex(16) == 2);
  for (u32 bytes : {0u, 1u, 2u, 3u, 6u, 12u, 32u}) {
    INFO(bytes);
    CHECK(GetUploadBlitShaderIndex(bytes) == kUploadBlitShaderNone);
  }
  for (u32 bytes : {4u, 8u, 16u}) {
    CHECK(GetUploadBlitTexelBytes(GetUploadBlitShaderIndex(bytes)) == bytes);
  }
}

REX_TEST_CASE("Upload blit levels stack down the staging image",
              "[gpu][texture_cache][upload_blit]") {
  // 100x60, scale 3, 7 levels, 2 layers, 4 bytes a block.
  constexpr u32 kLayers = 2;
  std::vector<Level> chain = LayOutChain(100, 60, 3, 7, kLayers, 4);
  UploadBlitPlan plan;
  u32 rows = 0;
  u32 columns = 0;
  for (u32 level = 0; level < chain.size(); ++level) {
    const Level& l = chain[level];
    REQUIRE(plan.AddLevel(level, l.offset_bytes, l.pitch_blocks,
                          u64{l.pitch_blocks} * l.height_blocks * 4, l.texels_x, l.texels_y, 1, 1,
                          4, kLayers));
    const rex::gpu::UploadBlitLevel& added = plan.levels[level];
    CHECK(added.level == level);
    CHECK(u64{added.constants.offset_blocks} * 4 == l.offset_bytes);
    CHECK(added.constants.pitch_blocks == l.pitch_blocks);
    CHECK(added.constants.slice_blocks == l.pitch_blocks * l.height_blocks);
    CHECK(added.constants.dest_offset_y == rows);
    CHECK(added.constants.size_blocks[0] == l.texels_x);
    CHECK(added.constants.size_blocks[1] == l.texels_y);
    rows += l.texels_y;
    columns = std::max(columns, l.texels_x);
  }
  CHECK(plan.level_count == chain.size());
  CHECK(plan.rows == rows);
  CHECK(plan.columns == columns);
  CHECK(plan.columns == 300);
  // 180 + 90 + 45 + 21 + 9 + 3 + 2: the footprint clamps levels 3 to 5.
  CHECK(plan.rows == 350);
}

REX_TEST_CASE("The upload blit moves the same texels as the buffer copy",
              "[gpu][texture_cache][upload_blit]") {
  // Run the plan the way the shader and the image copy do on the GPU, and compare with what
  // vkCmdCopyBufferToImage reads for each level: same texels, no staging texel written twice.
  for (u32 scale : {1u, 2u, 3u}) {
    for (u32 layers : {1u, 6u}) {
      INFO("scale " << scale << " layers " << layers);
      std::vector<Level> chain = LayOutChain(37, 21, scale, 6, layers, 4);
      u64 buffer_blocks = 0;
      for (const Level& l : chain) {
        buffer_blocks = l.offset_bytes / 4 + u64{l.pitch_blocks} * l.height_blocks * layers;
      }
      std::vector<u32> buffer(buffer_blocks);
      for (size_t i = 0; i < buffer.size(); ++i) {
        buffer[i] = static_cast<u32>(i * 2654435761u + 1);
      }
      UploadBlitPlan plan;
      for (u32 level = 0; level < chain.size(); ++level) {
        const Level& l = chain[level];
        REQUIRE(plan.AddLevel(level, l.offset_bytes, l.pitch_blocks,
                              u64{l.pitch_blocks} * l.height_blocks * 4, l.texels_x, l.texels_y, 1,
                              1, 4, layers));
      }
      std::vector<u32> staging(size_t{plan.columns} * plan.rows * layers, 0);
      std::vector<u32> staging_writes(staging.size(), 0);
      for (u32 i = 0; i < plan.level_count; ++i) {
        const rex::gpu::UploadBlitConstants& c = plan.levels[i].constants;
        for (u32 z = 0; z < layers; ++z) {
          for (u32 y = 0; y < c.size_blocks[1]; ++y) {
            for (u32 x = 0; x < c.size_blocks[0]; ++x) {
              size_t texel = (size_t{z} * plan.rows + c.dest_offset_y + y) * plan.columns + x;
              staging[texel] =
                  buffer[c.offset_blocks + c.slice_blocks * z + c.pitch_blocks * y + x];
              ++staging_writes[texel];
            }
          }
        }
      }
      CHECK(std::ranges::all_of(staging_writes, [](u32 writes) { return writes <= 1; }));
      for (u32 i = 0; i < plan.level_count; ++i) {
        const rex::gpu::UploadBlitLevel& blit_level = plan.levels[i];
        const Level& l = chain[blit_level.level];
        bool same = true;
        for (u32 z = 0; z < layers; ++z) {
          for (u32 y = 0; y < l.texels_y; ++y) {
            for (u32 x = 0; x < l.texels_x; ++x) {
              // bufferRowLength = pitch, bufferImageHeight = footprint height.
              u32 copied =
                  buffer[l.offset_bytes / 4 + (u64{z} * l.height_blocks + y) * l.pitch_blocks + x];
              u32 blit = staging[(size_t{z} * plan.rows + blit_level.constants.dest_offset_y + y) *
                                     plan.columns +
                                 x];
              same &= copied == blit;
            }
          }
        }
        INFO("level " << blit_level.level);
        CHECK(same);
      }
    }
  }
}

REX_TEST_CASE("A compressed level that is not whole blocks ends the upload blit",
              "[gpu][texture_cache][upload_blit]") {
  // A 16x16 BC texture with 4x4 blocks of 8 bytes: levels of 16, 8, 4, 2 and 1 texels.
  UploadBlitPlan plan;
  u64 offset = 0;
  u32 level = 0;
  for (; level < 5; ++level) {
    u32 texels = std::max(UINT32_C(16) >> level, UINT32_C(1));
    u32 blocks = (texels + 3) / 4;
    u32 pitch = rex::RoundUp(blocks, UINT32_C(8));
    u32 footprint_texels = pitch * 4;
    u32 copy_texels = std::min(texels, footprint_texels);
    if (!plan.AddLevel(level, offset, pitch, u64{pitch} * blocks * 8, copy_texels, copy_texels, 4,
                       4, 8, 1)) {
      break;
    }
    offset += u64{pitch} * blocks * 8;
  }
  // Level 3 is 2x2 texels, half a block: it and level 4 keep the buffer copy.
  CHECK(level == 3);
  REQUIRE(plan.level_count == 3);
  CHECK(plan.levels[0].constants.size_blocks[0] == 4);
  CHECK(plan.levels[1].constants.size_blocks[0] == 2);
  CHECK(plan.levels[2].constants.size_blocks[0] == 1);
  CHECK(plan.levels[2].constants.dest_offset_y == 6);
  CHECK(plan.rows == 7);
  CHECK(plan.columns == 4);
}

REX_TEST_CASE("An upload blit level the shader cannot address keeps the buffer copy",
              "[gpu][texture_cache][upload_blit]") {
  UploadBlitPlan plan;
  // Offsets past 32 bits of blocks.
  CHECK_FALSE(plan.AddLevel(0, (u64{1} << 32) * 4, 8, 256, 8, 8, 1, 1, 4, 1));
  CHECK_FALSE(plan.AddLevel(0, u64{UINT32_MAX - 100} * 4, 8, 256, 8, 8, 1, 1, 4, 2));
  // Offsets that are not whole blocks, empty extents and no block size.
  CHECK_FALSE(plan.AddLevel(0, 6, 8, 256, 8, 8, 1, 1, 4, 1));
  CHECK_FALSE(plan.AddLevel(0, 0, 8, 66, 8, 8, 1, 1, 4, 1));
  CHECK_FALSE(plan.AddLevel(0, 0, 8, 256, 0, 8, 1, 1, 4, 1));
  CHECK_FALSE(plan.AddLevel(0, 0, 8, 256, 8, 8, 1, 1, 0, 1));
  CHECK(plan.level_count == 0);
  CHECK(plan.rows == 0);
  CHECK(plan.AddLevel(0, 0, 8, 256, 8, 8, 1, 1, 4, 1));
  // Never more levels than a texture has.
  for (u32 level = 1; level < rex::xenos::kTextureMaxMips; ++level) {
    CHECK(plan.AddLevel(level, 0, 8, 256, 8, 8, 1, 1, 4, 1));
  }
  CHECK_FALSE(plan.AddLevel(rex::xenos::kTextureMaxMips, 0, 8, 256, 8, 8, 1, 1, 4, 1));
}

REX_TEST_CASE("The upload blit staging image only grows, within the cap",
              "[gpu][texture_cache][upload_blit]") {
  constexpr u32 kMaxDimension = 16384;
  constexpr u32 kMaxLayers = 2048;
  // No image yet: grow to the request.
  auto first = ChooseUploadBlitStaging({}, {256, 128, 1}, 4, 0, kMaxDimension, kMaxLayers);
  CHECK(first.action == UploadBlitStagingAction::kGrow);
  CHECK(first.size.width == 256);
  CHECK(first.size.height == 128);
  CHECK(first.size.layers == 1);
  CHECK(first.bytes == u64{256} * 128 * 4);
  // A request it holds reuses it.
  UploadBlitStagingSize current{256, 128, 1};
  CHECK(ChooseUploadBlitStaging(current, {256, 128, 1}, 4, 0, kMaxDimension, kMaxLayers).action ==
        UploadBlitStagingAction::kReuse);
  CHECK(ChooseUploadBlitStaging(current, {16, 16, 1}, 4, 0, kMaxDimension, kMaxLayers).action ==
        UploadBlitStagingAction::kReuse);
  // Each axis grows on its own and never shrinks.
  auto wider = ChooseUploadBlitStaging(current, {512, 64, 6}, 4, 0, kMaxDimension, kMaxLayers);
  CHECK(wider.action == UploadBlitStagingAction::kGrow);
  CHECK(wider.size.width == 512);
  CHECK(wider.size.height == 128);
  CHECK(wider.size.layers == 6);
  // Past the byte cap, the device limits or a size that failed, keep the image and copy instead.
  auto capped = ChooseUploadBlitStaging(current, {8192, 8192, 1}, 16, 0, kMaxDimension, kMaxLayers);
  CHECK(capped.action == UploadBlitStagingAction::kDecline);
  CHECK(capped.size.width == 256);
  CHECK(u64{8192} * 8192 * 16 > kUploadBlitStagingMaxBytes);
  // A 4096x4096 chain of 4 byte blocks stacks to about 128 MiB, which fits.
  CHECK(ChooseUploadBlitStaging(
            {}, {4096, 4096 + 2048 + 1024 + 512 + 256 + 128 + 64 + 32 + 16 + 8 + 4 + 2 + 1, 1}, 4,
            0, kMaxDimension, kMaxLayers)
            .action == UploadBlitStagingAction::kGrow);
  CHECK(ChooseUploadBlitStaging(current, {kMaxDimension + 1, 1, 1}, 4, 0, kMaxDimension, kMaxLayers)
            .action == UploadBlitStagingAction::kDecline);
  CHECK(ChooseUploadBlitStaging(current, {1, 1, kMaxLayers + 1}, 4, 0, kMaxDimension, kMaxLayers)
            .action == UploadBlitStagingAction::kDecline);
  u64 failed = u64{1024} * 1024 * 4;
  CHECK(ChooseUploadBlitStaging(current, {1024, 1024, 1}, 4, failed, kMaxDimension, kMaxLayers)
            .action == UploadBlitStagingAction::kDecline);
  CHECK(ChooseUploadBlitStaging(current, {512, 512, 1}, 4, failed, kMaxDimension, kMaxLayers)
            .action == UploadBlitStagingAction::kGrow);
  // A failed size does not stop reuse.
  CHECK(ChooseUploadBlitStaging(current, {8, 8, 1}, 4, 1, kMaxDimension, kMaxLayers).action ==
        UploadBlitStagingAction::kReuse);
  // Empty requests never create an image.
  CHECK(ChooseUploadBlitStaging({}, {0, 8, 1}, 4, 0, kMaxDimension, kMaxLayers).action ==
        UploadBlitStagingAction::kDecline);
}

REX_TEST_CASE("The compute blit upload is off unless set",
              "[gpu][texture_cache][upload_blit][settings]") {
  VulkanOwner settings;
  CHECK_FALSE(settings.compute_blit_upload.Get());
  CHECK(settings.compute_blit_upload.GetDefaultText() == "false");
  REQUIRE(REX_SETTINGS().SetText("gpu.vulkan.compute_blit_upload", "true"));
  CHECK(settings.compute_blit_upload.Get());
  REQUIRE(REX_SETTINGS().Reset("gpu.vulkan.compute_blit_upload"));
  CHECK_FALSE(settings.compute_blit_upload.Get());
}
