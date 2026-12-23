/**
 * @file        gpu/xenos/pipeline_storage.h
 * @brief       Pipeline description storage file helpers that need no device.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#pragma once

#include <filesystem>
#include <fstream>
#include <span>

#include <rex/platform/file.h>
#include <rex/types.h>

#include "xenos/shader/translator.h"

namespace rex::gpu::pipeline_storage {

/**
 * Storage file version from the pipeline description and shader modification versions and the
 * gpu.xenos.vertex_math and gpu.xenos.texture_fetch values. Both versions only increase, so a bump
 * of either changes the sum. Two 0xYYYYMMDD dates cannot wrap, and leave the top bit and bit 28
 * clear, which a kFast value of vertex_math and of texture_fetch sets.
 */
constexpr u32 CombineVersions(u32 description_version, u32 modification_version,
                              MathAccuracy vertex_math, MathAccuracy texture_fetch) {
  return (description_version + modification_version) |
         (vertex_math == MathAccuracy::kFast ? UINT32_C(0x80000000) : 0) |
         (texture_fetch == MathAccuracy::kFast ? UINT32_C(0x10000000) : 0);
}

/**
 * Replaces the descriptions after the header of a storage file with the given ones, in order, and
 * leaves the file positioned at its end.
 */
template <typename StoredDescription>
void RewriteDescriptions(std::fstream& file, const std::filesystem::path& path, u64 header_size,
                         std::span<const StoredDescription> descriptions) {
  platform::ResetStorageFile(file, path, header_size);
  if (!descriptions.empty()) {
    platform::AppendStorageFile(file, descriptions.data(), descriptions.size_bytes());
  }
}

}  // namespace rex::gpu::pipeline_storage
