/**
 * @file        codegen/manifest.h
 * @brief       Manifest TOML parser for multi binary projects
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "config.h"

namespace rex::codegen {

/** Manifest key that holds the guest path of a [[modules]] entry. */
inline constexpr std::string_view kModuleGuestPathKey = "guest_path";

/** Codegen settings for one binary in a manifest. */
struct BinaryConfig {
  BinaryConfig() = default;
  BinaryConfig(const BinaryConfig&) = default;
  BinaryConfig& operator=(const BinaryConfig&) = default;
  BinaryConfig(BinaryConfig&&) noexcept(false) = default;
  BinaryConfig& operator=(BinaryConfig&&) noexcept(false) = default;
  ~BinaryConfig() = default;

  RecompilerConfig recompiler;
  std::string guest_path; /**< Canonical guest path of the module, empty for the entrypoint. */
};

/**
 * Canonicalizes a module guest path and strips a leading `<project>/assets/`.
 *
 * @param project_name The project name of the prefix to strip, or empty.
 * @return The canonical path.
 */
std::string CanonicalizeModuleGuestPath(std::string_view path, std::string_view project_name = {});

/** One variant of the title, such as a regional release, with its own binary and tree. */
struct VariantConfig {
  VariantConfig() = default;
  VariantConfig(const VariantConfig&) = default;
  VariantConfig& operator=(const VariantConfig&) = default;
  VariantConfig(VariantConfig&&) noexcept(false) = default;
  VariantConfig& operator=(VariantConfig&&) noexcept(false) = default;
  ~VariantConfig() = default;

  std::string name;    /**< Identifier from the `[variant.<name>]` table. */
  BinaryConfig binary; /**< Settings of the `entrypoint` table of the variant. */
  std::optional<std::string>
      game_root; /**< Game asset root of the variant, relative to the manifest. */
};

/** The `[shaders]` section for compiled shaders that codegen builds into a shader cache. */
struct ShadersConfig {
  std::string input;  /**< A file that holds shaders, or a folder searched recursively. */
  std::string layout; /**< Shader binding layout file, empty for the reference. */
  std::vector<std::string> include_directories; /**< Folders DXC searches for `#include`. */
  std::string out_directory_path;               /**< Folder that receives the generated files. */
  std::vector<std::string> targets;             /**< `dxil` and `spirv`, empty for both. */
  std::string dxc_directory;                    /**< Folder searched first for DXC, or empty. */
};

struct ManifestConfig {
  ManifestConfig() = default;
  ManifestConfig(const ManifestConfig&) = default;
  ManifestConfig& operator=(const ManifestConfig&) = default;
  ManifestConfig(ManifestConfig&&) noexcept(false) = default;
  ManifestConfig& operator=(ManifestConfig&&) noexcept(false) = default;
  ~ManifestConfig() = default;

  std::string project_name;               /**< Value of `[project].name`, a valid identifier. */
  std::optional<std::string> sdk_version; /**< Last SDK that ran codegen on this project. */
  std::filesystem::path manifest_path;
  std::optional<std::string> game_root;  /**< Game asset root relative to manifest_dir. */
  std::vector<std::string> hook_sources; /**< Folders relative to manifest_dir scanned for hooks. */
  std::filesystem::path manifest_dir;    /**< Base for relative paths in the manifest. */
  std::vector<std::string> warnings;     /**< Unread or mistyped `[project]` keys. */
  std::optional<ShadersConfig> shaders;  /**< The `[shaders]` section, if the manifest has one. */
  /**
   * Top level keys other than `project`, `entrypoint`, `modules`, `variant` and `shaders`. Address
   * keyed entries stay here until the images load, then go to the binary containing the address.
   */
  RecompilerConfig shared;
  BinaryConfig entrypoint;             /**< Unused when the manifest has variants. */
  std::vector<BinaryConfig> modules;   /**< In file order, empty when the manifest has variants. */
  std::vector<VariantConfig> variants; /**< In file order, empty for a project with one binary. */

  /**
   * Returns the folder of the generated files, relative to the manifest folder. A project with
   * variants writes one tree in a subfolder of it for each variant.
   */
  const std::string& GetOutDirectory() const {
    return variants.empty() ? entrypoint.recompiler.out_directory_path : shared.out_directory_path;
  }

  /**
   * Loads a manifest TOML file.
   *
   * @return The parsed manifest, or nullopt on parse failure.
   */
  static std::optional<ManifestConfig> Load(const std::filesystem::path& path);

  /** Reports whether `path` parses as a manifest with a `[project]` section. */
  static bool IsManifest(const std::filesystem::path& path);

  /**
   * Inserts or overwrites [project].sdk_version in the manifest file. A file whose line holds the
   * version is not written, so its time stays what it was.
   *
   * @return True when the file holds the stamp afterwards, false on parse or write failure.
   */
  static bool WriteSDKVersionStamp(const std::filesystem::path& path, std::string_view version);
};

}  // namespace rex::codegen
