/**
 * @file        codegen/codegen_writer.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "codegen_context.h"

namespace rex::codegen {

/**
 * True when a file name in a generated folder is one that codegen writes. The sweep removes it
 * when a run no longer emits it.
 *
 * @param filename The base name of the file.
 * @param project_name The project name that prefixes the generated files.
 */
bool IsGeneratedOutputName(std::string_view filename, std::string_view project_name);

/**
 * Writes the files that changed, then removes the generated files of the folder that the run did
 * not emit.
 *
 * @param output_path The folder.
 * @param project_name The project name that prefixes the generated files.
 * @param writes The base name and the content of each file the run emits.
 * @param written Receives the base names of the files written.
 * @param unchanged Receives the base names of the files whose content matched.
 * @param deleted Receives the base names of the files removed.
 * @param kept The base names of files that another step writes and the sweep leaves alone.
 * @return True when every file was written.
 */
bool FlushOutputs(const std::filesystem::path& output_path, std::string_view project_name,
                  const std::vector<std::pair<std::string, std::string>>& writes,
                  std::vector<std::string>& written, std::vector<std::string>& unchanged,
                  std::vector<std::string>& deleted, std::span<const std::string> kept = {});

/**
 * Returns the keys of [xd3d] that the XD3D renderer requires and that neither `configured` nor the
 * layout of the Direct3D library build gives. The build is 0 when it is unknown.
 */
[[nodiscard]] std::vector<std::string_view> FindMissingXD3DOffsets(const XD3DConfig& configured,
                                                                   u32 build);

/**
 * Generates the source files of a recompiled title from a CodegenContext and writes them to disk.
 */
class CodegenWriter {
 public:
  /**
   * @param ctx Context to generate from, must outlive the writer
   */
  CodegenWriter(CodegenContext& ctx);

  /**
   * Runs the output pipeline of validate, generate, flush and sweep.
   *
   * @param force Rewrite outputs whose content is unchanged
   * @param threads Threads that generate the function bodies, 0 for the hardware thread count
   * @return True when every output was written
   */
  bool Write(bool force, u32 threads = 0);

  /**
   * Returns the basenames of stale outputs removed by the sweep that follows the flush.
   * Populated only after Write() completes, empty otherwise.
   */
  const std::vector<std::string>& GetDeletedFiles() const { return deleted_files_; }

  /**
   * Returns the basenames of files written to disk by FlushPendingWrites() during Write().
   * Populated only after Write() completes, empty otherwise.
   */
  const std::vector<std::string>& GetWrittenFiles() const { return written_files_; }

  /** Returns the basenames whose on disk content matched, so nothing was written. */
  const std::vector<std::string>& GetUnchangedFiles() const { return unchanged_files_; }

 private:
  CodegenContext& ctx_;

  std::string out_;
  std::vector<std::pair<std::string, std::string>> pending_writes_;
  std::vector<std::string> deleted_files_;
  std::vector<std::string> written_files_;
  std::vector<std::string> unchanged_files_;

  template <class... Args>
  void Print(std::format_string<Args...> fmt, Args&&... args) {
    std::vformat_to(std::back_inserter(out_), fmt.get(), std::make_format_args(args...));
  }

  template <class... Args>
  void Println(std::format_string<Args...> fmt, Args&&... args) {
    std::vformat_to(std::back_inserter(out_), fmt.get(), std::make_format_args(args...));
    out_ += '\n';
  }

  void QueueOutput(std::string_view name);
  bool FlushPendingWrites();

  FunctionGraph& GetGraph();
  const FunctionGraph& GetGraph() const;
  const BinaryView& GetBinary() const;
  RecompilerConfig& GetConfig();
  const RecompilerConfig& GetConfig() const;
  AnalysisState& GetAnalysisState();
  const AnalysisState& GetAnalysisState() const;
};

}  // namespace rex::codegen
