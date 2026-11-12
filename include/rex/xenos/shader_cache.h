/**
 * @file        rex/xenos/shader_cache.h
 * @brief       The compiled shaders a project builds into its executable
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <span>

#include <rex/types.h>
#include <rex/xenos/state.h>

namespace rex::xenos {

/** One shader of a ShaderCache. An object that was not built for a target has size 0. */
struct ShaderCacheEntry {
  /** The hash of the compiled shader file, as `shadergen info` prints it. */
  u64 hash = 0;
  /** The stage of the shader. */
  ShaderType type = ShaderType::kVertex;
  /** The specialization mask bits the shader reads. */
  u32 spec_mask = 0;
  /** The offset of the DXIL object in the DXIL bytes. */
  u32 dxil_offset = 0;
  /** The size of the DXIL object. */
  u32 dxil_size = 0;
  /** The offset of the SPIR-V object in the SPIR-V bytes. */
  u32 spirv_offset = 0;
  /** The size of the SPIR-V object. */
  u32 spirv_size = 0;
};

/**
 * A view of the compiled shaders of a project. `rexglue shadergen build` and the `[shaders]`
 * section of the manifest generate one instance. The entries are sorted by hash, and the objects of
 * all entries are stored one after another, each starting at a multiple of 4 bytes.
 */
class ShaderCache {
 public:
  /**
   * @param entries The entries sorted by hash.
   * @param dxil The DXIL objects of all entries.
   * @param spirv The SPIR-V objects of all entries.
   */
  constexpr ShaderCache(std::span<const ShaderCacheEntry> entries, std::span<const u8> dxil,
                        std::span<const u8> spirv) noexcept
      : entries_(entries), dxil_(dxil), spirv_(spirv) {}

  /** @return The entries sorted by hash. */
  [[nodiscard]] constexpr std::span<const ShaderCacheEntry> GetEntries() const noexcept {
    return entries_;
  }

  /**
   * Finds a shader.
   *
   * @param hash The hash of the compiled shader file.
   * @return The entry, or null when the cache has no shader with this hash.
   */
  [[nodiscard]] const ShaderCacheEntry* FindEntry(u64 hash) const noexcept {
    const auto at = std::lower_bound(
        entries_.begin(), entries_.end(), hash,
        [](const ShaderCacheEntry& entry, u64 value) { return entry.hash < value; });
    return (at != entries_.end() && at->hash == hash) ? &*at : nullptr;
  }

  /**
   * @param entry An entry of this cache.
   * @return The DXIL object of the entry, empty when it was not built.
   */
  [[nodiscard]] constexpr std::span<const u8> GetDXIL(
      const ShaderCacheEntry& entry) const noexcept {
    return dxil_.subspan(entry.dxil_offset, entry.dxil_size);
  }

  /**
   * @param entry An entry of this cache.
   * @return The SPIR-V object of the entry, empty when it was not built.
   */
  [[nodiscard]] constexpr std::span<const u8> GetSPIRV(
      const ShaderCacheEntry& entry) const noexcept {
    return spirv_.subspan(entry.spirv_offset, entry.spirv_size);
  }

 private:
  std::span<const ShaderCacheEntry> entries_;
  std::span<const u8> dxil_;
  std::span<const u8> spirv_;
};

namespace detail {

/** Defined by the file `rexglue shadergen build` generates. */
const ShaderCache& GetShaderCache();

}  // namespace detail

/** The shader cache of the project. The project links the generated file that defines it. */
#define REX_SHADER_CACHE() ::rex::xenos::detail::GetShaderCache()

}  // namespace rex::xenos
