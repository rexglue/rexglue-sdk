/**
 * @file        ppc/image.h
 * @brief       PPC image layout, embedded metadata assets and pdata decoding
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <atomic>
#include <span>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <string_view>

#include <rex/types.h>
#include <rex/platform.h>
#include <rex/ppc/recompiled_code.h>

struct PPCFuncMapping;

namespace rex::kernel {
class IModuleRegistry;
}  // namespace rex::kernel

namespace rex::xenos {
class ShaderCache;
}  // namespace rex::xenos

namespace rex::ppc {

/**
 * Registers the recompiled libraries of a project with several binaries.
 *
 * @param modules The module registry of the runtime being launched.
 */
using RegisterModulesFunc = void (*)(kernel::IModuleRegistry& modules);

/** Returns the recompiled code that codegen generated for an image. */
using RecompiledCodeFunc = std::span<const u8> (*)();

/** Codegen options that change how the generated code treats registers and state. */
struct PPCCodegenFlags {
  /** Omits the `ctx.lr` store and `mflr` read between guest functions. Imports store it. */
  bool skip_lr = false;
  /** Keeps CTR in a local variable instead of `ctx.ctr`. Config key `ctr_as_local`. */
  bool ctr_as_local = false;
  /** Keeps XER in a local variable instead of `ctx.xer`. Config key `xer_as_local`. */
  bool xer_as_local = false;
  /** Keeps the reservation register in a local variable instead of `ctx.reserved`. */
  bool reserved_as_local = false;
  /**
   * Omits the MSR read at mfmsr, and the MSR update and the interrupt enable bit change at
   * mtmsrd. Config key `skip_msr`.
   */
  bool skip_msr = false;
  /** Keeps the CR fields in local variables instead of `ctx.cr0` to `ctx.cr7`. */
  bool cr_as_local = false;
  /** Keeps r0, r11, r12, f0 and v32 to v63 in local variables. */
  bool non_argument_as_local = false;
  /** Keeps r14 and above, f14 and above and the high vector registers in locals. */
  bool non_volatile_as_local = false;
};

/**
 * Formats a section digest as upper case hex text.
 *
 * @param digest The digest bytes.
 * @return 40 hex digits.
 */
inline std::string FormatSectionDigest(const std::array<u8, 0x14>& digest) {
  std::string text;
  for (const u8 byte : digest) {
    text += std::format("{:02X}", byte);
  }
  return text;
}

/** The argument registers a recompiled function reads at its entry. */
struct PPCCallUsage {
  u32 address;
  u8 gpr_mask;  /**< Bit n is set when the function reads r(3 + n), r3 to r10. */
  u16 fpr_mask; /**< Bit n is set when the function reads f(1 + n), f1 to f13. */
};

/** A guest address with a name, set from the selected variant when Load installs the image. */
struct NamedAddress {
  std::atomic<u32> value; /**< The address, 0 before Load. */
  const char* name;       /**< The name in the [addresses] table. */
};

/**
 * Stops the process for a named address that host code read before Load.
 *
 * @param name The name of the address.
 */
[[noreturn]] REX_PPC_API void ReportUnsetAddress(const char* name);

/**
 * Returns the guest address of a name from the [addresses] table, for host code. A project without
 * variant tables has a constant for each name, and the first overload takes it.
 *
 * @param address The constant of a name.
 * @return The address.
 *
 * @code
 * const u32 address = rex::ppc::AddressOf(kCounterAddress);
 * @endcode
 */
constexpr u32 AddressOf(u32 address) {
  return address;
}

/**
 * Returns the guest address of a name in a project with variant tables. Stops the process when
 * Load has not installed a variant.
 *
 * @param address The named address of a name.
 * @return The address of the selected variant.
 */
inline u32 AddressOf(const NamedAddress& address) {
  const u32 value = address.value.load(std::memory_order_relaxed);
  if (value == 0) {
    ReportUnsetAddress(address.name);
  }
  return value;
}

/** The recompiled body of a function that a shim replaces. */
struct PPCOriginalFunction {
  const char* name; /**< The name in the shim registry. */
  PPCFunc* function;
};

/** A number codegen gives a shim group, such as an offset. */
struct PPCShimConfigValue {
  const char* name; /**< The TOML section and key, such as "xd3d.registers_offset". */
  u32 value;
};

/**
 * PPC image layout that codegen writes for each binary. The recompiled module of the entrypoint
 * holds the one of the entrypoint.
 */
struct PPCImage {
  u32 code_base; /**< First guest address of the generated code, given to the function table. */
  u32 code_size;
  u32 image_base;
  u32 image_size;
  /** Guest address of the indirect call table, 0 for image_base + image_size. */
  u32 function_table_base = 0;
  /** Guest address and host function pairs registered at startup, ended by guest address 0. */
  const PPCFuncMapping* func_mappings;
  bool shim_heap = false; /**< Set by codegen when [shim] holds the heap functions. */
  RegisterModulesFunc register_modules = nullptr; /**< Set by codegen for multi binary projects. */
  PPCCodegenFlags codegen_flags{};                /**< Set by codegen from the config flags. */
  RecompiledCodeFunc recompiled_code =
      nullptr; /**< Set by codegen to the generated recompiled code. */
  /** Set by codegen to the argument registers each function reads, ended by address 0. */
  const PPCCallUsage* call_usage = nullptr;
  /** Set by codegen to the section digest of the executable it was built from. All 0 when it has
   * none. */
  std::array<u8, 0x14> section_digest{};
  /** Set by codegen to the variant name of this tree, null for a project without variant tables. */
  const char* variant = nullptr;
  /** Set by codegen with variant tables to the functions of this tree in slot order. */
  PPCFunc* const* slot_functions = nullptr;
  /** Set by codegen with variant tables to the slots that host calls by name go through. */
  std::atomic<PPCFunc*>* slots = nullptr;
  /** Set by codegen with variant tables to the functions that call through each slot. */
  PPCFunc* const* slot_callers = nullptr;
  /** Set by codegen with variant tables to the count of slots, and of entries in slot_functions. */
  u32 slot_count = 0;
  /** Set by codegen with variant tables to the function that every slot holds before Load. */
  PPCFunc* unbound_call = nullptr;
  /** Set by codegen with variant tables to this tree's address of each name. */
  const u32* address_values = nullptr;
  /** Set by codegen with variant tables to the named addresses that host code reads. */
  NamedAddress* const* addresses = nullptr;
  /** Set by codegen with variant tables to the count of names in address_values and addresses. */
  u32 address_count = 0;
  /** Set by codegen to the bodies that shims call, ended by a null name. */
  const PPCOriginalFunction* shim_originals = nullptr;
  /** Set by codegen to the values of the shim groups, ended by a null name. */
  const PPCShimConfigValue* shim_values = nullptr;
  /** Set by codegen to the shader cache function of a project with a [shaders] section. */
  const xenos::ShaderCache& (*shader_cache)() = nullptr;
};

/** An embedded metadata asset found by path. */
struct EmbeddedMetadataAsset {
  std::span<const u8> bytes;
};

/**
 * Registers a metadata asset embedded into the host executable.
 *
 * An empty path, null data, 0 size or a path that normalizes to nothing is rejected.
 *
 * @param relative_path Path relative to the metadata root, such as "icons/custom/67.png".
 * @param data Asset bytes, which must stay valid for the whole process.
 * @param size Byte count of data.
 * @return True when the asset is registered.
 */
REX_PPC_API bool RegisterEmbeddedMetadataAsset(std::string_view relative_path, const u8* data,
                                               std::size_t size);

/**
 * Looks up an embedded metadata asset by normalized path.
 *
 * @return The asset, or an empty optional when none is registered at the path.
 */
REX_PPC_API std::optional<EmbeddedMetadataAsset> FindEmbeddedMetadataAsset(
    const std::filesystem::path& relative_path);

/** Function type held in the 2 high bits of a pdata word. */
enum class RuntimeFunctionType : u8 {
  kSaveMillicode,    /**< Stores registers and returns. */
  kNoHandler,        /**< A normal function. */
  kRestoreMillicode, /**< Loads registers and returns. */
  kHandler           /**< A function with handler data before it. */
};

struct RuntimeFunction {
  u32 begin; /**< Address of the first instruction. */
  RuntimeFunctionType type;
  u32 length;   /**< Instruction count including the prologue. */
  u32 prologue; /**< Instruction count of the prologue. */
};

/**
 * Decodes a pdata entry.
 *
 * @param begin The begin address word.
 * @param word The type, length and prologue word.
 */
constexpr RuntimeFunction DecodeRuntimeFunction(u32 begin, u32 word) {
  return RuntimeFunction{begin, static_cast<RuntimeFunctionType>(word >> 30),
                         (word >> 8) & 0x3FFFFFu, word & 0xFFu};
}

}  // namespace rex::ppc
