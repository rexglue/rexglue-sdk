/**
 * @file        tests/variant_project.h
 * @brief       A title with two variants, written as executables and run through code generation
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <string_view>

#include <rex/result.h>
#include <rex/types.h>

namespace rex::test {

/** The image base of the global variant. */
inline constexpr u32 kGlobalImageBase = 0x82000000;

/**
 * The image base of the asia variant, the same as the global variant. Asia has one more function
 * before the others.
 */
inline constexpr u32 kAsiaImageBase = kGlobalImageBase;

/** The value of each byte of the section digest of the global variant. */
inline constexpr u8 kGlobalDigestByte = 0x11;

/** The value of each byte of the section digest of the asia variant. */
inline constexpr u8 kAsiaDigestByte = 0x22;

/** The address of a counter in the global variant, data that holds no code. */
inline constexpr u32 kGlobalCounterAddress = kGlobalImageBase + 0x800;

/** The address of the counter in the asia variant. */
inline constexpr u32 kAsiaCounterAddress = kAsiaImageBase + 0x810;

/**
 * Returns the guest address of a function of the global variant.
 *
 * @param index The word index of the function in the code section.
 */
constexpr u32 GlobalAddress(u32 index) {
  return kGlobalImageBase + 0x1000 + index * 4;
}

/**
 * Returns the guest address of a function of the asia variant.
 *
 * @param index The word index of the function in the code section.
 */
constexpr u32 AsiaAddress(u32 index) {
  return kAsiaImageBase + 0x1000 + index * 4;
}

/**
 * Writes the executables global.xex and asia.xex, their manifests and the generated trees.
 *
 * Both variants hold xstart, alpha and beta. Alpha returns 1. Beta adds r4 to r3 in global and 6 to
 * r3 in asia. The call usage of the two differs. Asia also holds extra, which returns 9, before
 * alpha. The addresses differ. The names are given to every variant. Both variants have the
 * address names kCounterAddress, the data at kGlobalCounterAddress or kAsiaCounterAddress, and
 * kStepAddress, the return instruction of alpha.
 *
 * @param folder The folder that receives the files, with the trees in folder/generated.
 * @param global_toml Lines appended to the [addresses] table that the global variant includes.
 * @param asia_toml Lines appended to the [addresses] table that the asia variant includes.
 * @param project_toml Text appended to the [project] table of the manifest.
 * @param with_asia False to give the manifest the global variant only.
 * @return The result of the run.
 */
Result<void> GenerateVariantProject(const std::filesystem::path& folder,
                                    std::string_view global_toml = {},
                                    std::string_view asia_toml = {},
                                    std::string_view project_toml = {}, bool with_asia = true);

}  // namespace rex::test
