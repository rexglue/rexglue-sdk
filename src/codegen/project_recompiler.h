/**
 * @file        codegen/project_recompiler.h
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
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "codegen_context.h"
#include "manifest.h"
#include "progress_reporter.h"
#include <rex/result.h>

namespace rex::codegen {

class ToolApp;

/** Settings for one ProjectRecompiler run. */
struct ProjectRecompilerOptions {
  std::vector<std::string> targets; /**< Empty selects all. */
  bool force = false; /**< Skips the stamp check and continues past validation errors. */
  IProgressReporter* reporter = nullptr; /**< Receives progress events, null for none. */
  bool ignore_stamp = false; /**< Skips the stamp check and regenerates every targeted module. */
  Limits limits; /**< Analysis limits for every targeted module, folded into the fingerprint. */
  u32 threads =
      0; /**< Threads that generate the function bodies, 0 for the hardware thread count. */
  std::filesystem::path
      depfile; /**< Where to write the make style dependency file, empty for none. */

  /** Files outside the modules that the build step depends on, added to the depfile. */
  std::vector<std::filesystem::path> extra_inputs;

  /**
   * Folded into the input fingerprint. Keep it stable across commits, such as "0.10.0-dev", or
   * every SDK rebuild forces a full re-analysis.
   */
  std::string sdk_version;

  /**
   * True when the program lists rexgpu-xd3d. The run then requires a `[shaders]` section, an
   * address or 0 in [shim] for each function the renderer requires, and the offsets it reads.
   */
  bool has_xd3d_driver = false;

  ToolApp* tools = nullptr; /**< App that opens the tool runtime for the run. Required. */
};

/** Runs code generation for every targeted module of a manifest. */
class ProjectRecompiler {
 public:
  /**
   * Creates a recompiler for a manifest.
   *
   * @param manifest Moved into the recompiler.
   */
  explicit ProjectRecompiler(ManifestConfig manifest);

  /**
   * Generates code for the targeted modules.
   *
   * @param opts Targets, force flag and progress reporter for this run.
   */
  [[nodiscard]] Result<void> Run(const ProjectRecompilerOptions& opts);

  /** Returns the basenames of files removed across all modules by the last successful Run(). */
  const std::vector<std::string>& GetDeletedFiles() const { return deleted_files_; }

  /** Returns the basenames of files written across all modules by the last successful Run(). */
  const std::vector<std::string>& GetWrittenFiles() const { return written_files_; }

  /** Returns the basenames of files left unchanged across all modules by the last Run(). */
  const std::vector<std::string>& GetUnchangedFiles() const { return unchanged_files_; }

  /** Returns the targets skipped in the last Run() because their stamp matched. */
  const std::vector<std::string>& GetSkippedModules() const { return skipped_modules_; }

 private:
  /** What a variant tree run hands to the run of the shared files. */
  struct TreeRun {
    /** The name and section digest of each tree written before this one. */
    std::vector<std::pair<std::string, std::array<u8, 0x14>>> seen;
    std::array<u8, 0x14> digest{};
    std::vector<std::string> fingerprints;
    std::vector<std::filesystem::path> inputs;
  };

  /**
   * Generates one tree from the manifest as it stands. A project with variants runs it once for
   * each variant, on a manifest that holds only that variant.
   *
   * @param variant The variant of the tree, empty for a project with one binary.
   * @param tree_run Receives what the shared files need, or null for a project with one binary.
   */
  [[nodiscard]] Result<void> RunTree(const ProjectRecompilerOptions& opts, std::string_view variant,
                                     TreeRun* tree_run);

  /** Generates the trees of a project with variants, then the files they share. */
  [[nodiscard]] Result<void> RunVariants(const ProjectRecompilerOptions& opts);

  ManifestConfig manifest_;
  size_t variant_count_ = 1;
  std::set<std::string> address_names_;
  std::vector<std::string> deleted_files_;
  std::vector<std::string> written_files_;
  std::vector<std::string> unchanged_files_;
  std::vector<std::string> skipped_modules_;
};

}  // namespace rex::codegen
