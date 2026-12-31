/**
 * @file        gpu/vulkan_moltenvk.h
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <vector>

#include <rex/platform.h>
#include <rex/platform/dynlib.h>
#include <rex/result.h>

namespace rex::gpu::vulkan {

#if REX_PLATFORM_MAC

struct MacOSVulkanRuntimePaths {
  std::filesystem::path sdk_root;
  std::filesystem::path spirv_tools_library;
  std::filesystem::path moltenvk_icd;
  std::vector<std::filesystem::path> loader_candidates;
};

MacOSVulkanRuntimePaths DetectMacOSVulkanRuntimePaths();
void ConfigureMacOSVulkanEnvironment(const MacOSVulkanRuntimePaths& paths);

/**
 * Sets the MoltenVK variables for synchronous queue submits, the semaphore style and presents with
 * a command buffer, each only when it is unset. Call before the loader loads.
 */
void ConfigureMoltenVKSubmission();

/**
 * Loads the first Vulkan loader that opens, from the candidates of the paths and then by file name.
 *
 * @param paths The result of DetectMacOSVulkanRuntimePaths.
 * @param loader Holds the loaded library.
 * @return The path or file name that loaded, or an error that lists every one that was tried.
 */
Result<std::filesystem::path> LoadMacOSVulkanLoader(const MacOSVulkanRuntimePaths& paths,
                                                    rex::platform::DynamicLibrary& loader);

#endif  // REX_PLATFORM_MAC

}  // namespace rex::gpu::vulkan
