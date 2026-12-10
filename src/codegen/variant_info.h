/**
 * @file        codegen/variant_info.h
 * @brief       What the shared files of a project with variants need from each tree
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include <rex/types.h>

namespace rex::codegen {

/** File of a tree that holds its VariantInfo. */
inline constexpr std::string_view kVariantInfoFileName = "variant_info.json";

/** File in the generated include folder that lists the variants of the project. */
inline constexpr std::string_view kVariantsHeaderName = "rex_variants.h";

/**
 * What one generated tree gives the shared files. A tree that was up to date is not analyzed
 * again. The shared files read this file in place of the tree.
 */
struct VariantInfo {
  std::string name;                         /**< Variant name, the folder of the tree. */
  std::array<u8, 0x14> section_digest{};    /**< Section digest of the binary of the tree. */
  std::vector<std::string> named_functions; /**< Names the tree defines, sorted, with no variant. */
  std::vector<std::string> sources; /**< Source files of the tree, relative to its folder. */
  /** The [addresses] table of the variant, sorted by name. */
  std::map<std::string, u32> addresses;

  /** Returns the info as JSON. */
  nlohmann::json ToJSON() const;

  /** Reads the info of a tree, or returns nullopt when the file is missing or malformed. */
  static std::optional<VariantInfo> Load(const std::filesystem::path& path);
};

}  // namespace rex::codegen
