/**
 * @file        codegen/hook_scan.h
 * @brief       Reads mid asm hooks declared in C++ sources
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <filesystem>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "config.h"
#include <rex/ppc/midasm.h>
#include <rex/result.h>
#include <rex/types.h>

namespace rex::codegen {

/** What a mid asm body does with the generated code around the call. */
using MidAsmType = rex::ppc::detail::MidAsmType;

/** One REX_MIDASM_AT line with the body it attaches. */
struct SourceMidAsmHook {
  std::string name; /**< The body name, which is its linked name. */
  u32 address;      /**< The literal address, or the resolved one after ResolveHookSites. */
  bool after;       /**< True to run after the instruction. */
  u32 target;       /**< The branch target, 0 for a body that cannot branch. */
  MidAsmType type;  /**< What the body does with the code around it. */
  std::vector<std::string> registers;  /**< The register tokens in parameter order. */
  std::vector<std::string> parameters; /**< The parameter types of the body in order. */
  std::filesystem::path file;
  u32 line; /**< The 1 based line of the macro. */
  /** The name of the address in the [addresses] table, empty when the site is a literal. */
  std::string address_name;
  /** The name of the branch target, empty when the target is a literal or there is none. */
  std::string target_name;
};

/**
 * Reads every REX_MIDASM_AT line under the given folders. A body macro and its attachments may sit
 * in different files. Register tokens are checked with the same parser the macros use. A macro
 * inside a preprocessor conditional is refused, because the scan cannot know which branch builds.
 *
 * @param roots The folders to scan, searched recursively for .cpp, .cc, .h and .hpp files.
 * @param scanned_files Receives every folder searched and every file read, in the order read.
 * @return The attachments sorted by address, or an error naming the file and line of the first
 *     macro that cannot be read.
 */
[[nodiscard]] Result<std::vector<SourceMidAsmHook>> ScanHookSources(
    std::span<const std::filesystem::path> roots,
    std::vector<std::filesystem::path>& scanned_files);

/**
 * Gives every hook of a scan its address and branch target in one variant. A literal stays as
 * written, and is refused when the project has several variants.
 *
 * @param hooks The hooks that ScanHookSources returned.
 * @param addresses The [addresses] table of the variant.
 * @param variant The variant name, empty for a project without variants.
 * @param variant_count The number of variants of the project.
 * @param all_names Every name of the [addresses] table in any variant.
 * @return The hooks sorted by address, or an error naming the file and line of the first hook that
 *     cannot be resolved.
 */
[[nodiscard]] Result<std::vector<SourceMidAsmHook>> ResolveHookSites(
    std::span<const SourceMidAsmHook> hooks, const std::map<std::string, u32>& addresses,
    std::string_view variant, size_t variant_count, const std::set<std::string>& all_names);

/** Converts an attachment to the hook entry the generated code is built from. */
MidAsmHook ToMidAsmHook(const SourceMidAsmHook& hook);

}  // namespace rex::codegen
