/**
 * @file        codegen/variant_writer.h
 * @brief       Writes the files the trees of a project with variants share
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include <rex/result.h>

#include "template_registry.h"
#include "variant_info.h"

namespace rex::codegen {

/** What the shared files of a project with variants are written from. */
struct SharedFiles {
  std::filesystem::path out_dir; /**< The folder that holds the shared files and the trees. */
  std::string project;           /**< The project name. */
  TemplateRegistry* registry = nullptr;
  std::vector<VariantInfo> variants; /**< One for each variant, in manifest order. */
};

/** The files that a run wrote, found unchanged and removed. */
struct WrittenFiles {
  std::vector<std::string> written;
  std::vector<std::string> unchanged;
  std::vector<std::string> deleted;
};

/**
 * Writes the shared precompiled header, rex_variants.h, the init header, the variants source and
 * sources.cmake. Logs each named function that a variant lacks and another has.
 *
 * @param files The trees and where the shared files go.
 * @param written Receives the files of the run.
 * @return Ok, or the failure.
 */
[[nodiscard]] Result<void> WriteSharedFiles(const SharedFiles& files, WrittenFiles& written);

}  // namespace rex::codegen
