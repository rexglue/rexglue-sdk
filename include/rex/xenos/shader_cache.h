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
#include <memory>
#include <span>
#include <string_view>
#include <utility>

#include <rex/result.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

namespace rex::xenos {

/**
 * The format number of the shader cache files. It is part of the stamp of a manifest build, which
 * builds the cache again when the stamp holds another number. The generated cache source asserts
 * that it was written for this number.
 */
inline constexpr u32 kShaderCacheFormat = 15;

/**
 * One shader of a ShaderCache. A pixel shader can have two objects for a target, one with the alpha
 * test and one without it. An object that the cache does not hold has size 0.
 */
struct ShaderCacheEntry {
  /** The hash of the compiled shader file, as `shadergen info` prints it. */
  u64 hash = 0;
  /** The stage of the shader. */
  ShaderType type = ShaderType::kVertex;
  /**
   * The offset of the DXIL object in the decoded DXIL objects. It is the object with the alpha test
   * when the shader has two.
   */
  u32 dxil_offset = 0;
  /** The size of the decoded DXIL object. */
  u32 dxil_size = 0;
  /**
   * The offset of the SPIR-V object in the decoded SPIR-V objects. It is the object with the alpha
   * test when the shader has two.
   */
  u32 spirv_offset = 0;
  /** The size of the decoded SPIR-V object. */
  u32 spirv_size = 0;
  /**
   * The locations of the vertex inputs the shader reads from their buffers, bit n for location n.
   * The host sets a row of `g_VertexElements` for each.
   */
  u32 vertex_buffer_inputs = 0;
  /** The offset of the DXIL object without the alpha test in the decoded DXIL objects. */
  u32 dxil_no_alpha_test_offset = 0;
  /** The size of the DXIL object without the alpha test, 0 when the shader has no second one. */
  u32 dxil_no_alpha_test_size = 0;
  /** The offset of the SPIR-V object without the alpha test in the decoded SPIR-V objects. */
  u32 spirv_no_alpha_test_offset = 0;
  /** The size of the SPIR-V object without the alpha test, 0 when the shader has no second one. */
  u32 spirv_no_alpha_test_size = 0;
  /** True for a geometry shader. The type has no meaning then. */
  bool is_geometry_shader = false;
  /**
   * The texture slots that the shader reads by the fetch constant method, bit n for slot n. The
   * sampler of such a slot has no LOD bias, and a clamp mode from 4 to 7 selects the border color.
   */
  u32 fetch_constant_textures = 0;
  /** The texture slots that the shader reads as a cube through a sampler, bit n for slot n. */
  u32 cube_textures = 0;
  /**
   * The offset of the Metal library in the decoded Metal libraries. It is the library with the
   * alpha test when the shader has two.
   */
  u32 metal_offset = 0;
  /** The size of the Metal library. */
  u32 metal_size = 0;
  /** The offset of the Metal library without the alpha test in the decoded Metal libraries. */
  u32 metal_no_alpha_test_offset = 0;
  /** The size of the Metal library without the alpha test, 0 when the shader has no second one. */
  u32 metal_no_alpha_test_size = 0;
};

/** One constant of the shared constant block. */
struct ShaderLayoutConstant {
  std::string_view name;
  u32 offset = 0;
  u32 size = 0; /**< The size of all elements in bytes. */
};

/** One vertex input of the shader layout. */
struct ShaderVertexInput {
  u8 usage = 0;
  u8 usage_index = 0;
  u8 location = 0;
  bool decode_in_shader = false; /**< True when the shader decodes the vertex data. */
};

/** The values of the shader layout that a renderer reads at run time. */
struct ShaderLayout {
  std::span<const ShaderLayoutConstant> constants;
  std::span<const ShaderVertexInput> inputs;
  u32 shared_constants_size = 0;   /**< The size of the shared constant block in bytes. */
  u32 texture_slot_count = 0;      /**< Entries of each index table. */
  u32 constant_register_space = 0; /**< The register space of the constant blocks. */
  bool half_pixel_offset = true;   /**< True when the vertex shaders add g_HalfPixelOffset. */
  /**
   * Bit n is set when the shaders convert the vertex format with the number n. 0 means that they
   * convert every format.
   */
  u64 converted_vertex_format_mask = 0;
};

/** The hash of the cache entry of the geometry shader that expands points. */
inline constexpr u64 kPointGeometryShaderHash = 0x5245585F504F494E;
/** The hash of the cache entry of the geometry shader that expands rectangles. */
inline constexpr u64 kRectangleGeometryShaderHash = 0x5245585F52454354;
/** The hash of the cache entry of the geometry shader that clips triangles by the user clip planes.
 */
inline constexpr u64 kClipPlaneGeometryShaderHash = 0x5245585F434C4950;
/** The hash of the cache entry of the geometry shader that clips lines by the user clip planes. */
inline constexpr u64 kClipPlaneLineGeometryShaderHash = 0x5245585F434C4C4E;
/**
 * The hash of the cache entry of the geometry shader that expands the points inside the user clip
 * planes.
 */
inline constexpr u64 kClipPlanePointGeometryShaderHash = 0x5245585F434C5054;

/**
 * Returns the hash of a compiled shader file as `shadergen info` prints it. The hash covers the
 * size the file header declares, so data after the shader does not change it. It is the `hash` of
 * the ShaderCacheEntry of the shader.
 *
 * @param file The bytes of the compiled shader file, which may be followed by other data.
 * @return The hash, or a kFormat error when the file is not a compiled shader or its header
 *         declares a size the bytes do not hold.
 */
[[nodiscard]] Result<u64> GetShaderHash(std::span<const u8> file);

/** The compressed objects of one target of a ShaderCache. */
struct CompressedShaderObjects {
  /** One zstd frame that holds the objects of all entries, empty for a target not built. */
  std::span<const u8> bytes;
  /** The size of the decoded objects of all entries. */
  u32 size = 0;
};

/**
 * The decoded objects of one target of a ShaderCache, as ShaderCache::LoadDXIL,
 * ShaderCache::LoadSPIRV and ShaderCache::LoadMetal return them. It holds the memory of the
 * objects. The memory is aligned to 4 bytes and has each object at the offset its entry gives.
 */
class ShaderObjects {
 public:
  /** Constructs a value with no objects. */
  ShaderObjects() noexcept = default;

  /** Takes the objects of another value. The other value is left with no objects. */
  ShaderObjects(ShaderObjects&& other) noexcept
      : target_(other.target_),
        words_(std::move(other.words_)),
        size_(std::exchange(other.size_, 0)) {}

  /**
   * Takes the objects of another value. The other value is left with no objects.
   *
   * @return This value.
   */
  ShaderObjects& operator=(ShaderObjects&& other) noexcept {
    target_ = other.target_;
    words_ = std::move(other.words_);
    size_ = std::exchange(other.size_, 0);
    return *this;
  }

  /**
   * Returns the object of a shader. It is the object with the alpha test when the shader has two.
   * The bytes stay valid until this value is destroyed.
   *
   * @param entry An entry of the cache that this value was loaded from.
   * @return The object, empty when it was not built for the target or when the offset and size of
   *         the entry reach past the decoded objects.
   */
  [[nodiscard]] std::span<const u8> Get(const ShaderCacheEntry& entry) const noexcept;

  /**
   * Returns the object of a shader with or without the alpha test. The bytes stay valid until this
   * value is destroyed.
   *
   * @param entry An entry of the cache that this value was loaded from.
   * @param alpha_test True for the object that Get(entry) returns, false for the object without the
   *     alpha test.
   * @return The object. A shader with no second object for the target gives what Get(entry)
   *     returns. Empty when the object was not built for the target or when its offset and size
   *     reach past the decoded objects.
   */
  [[nodiscard]] std::span<const u8> Get(const ShaderCacheEntry& entry,
                                        bool alpha_test) const noexcept;

 private:
  friend class ShaderCache;

  /** The target whose fields of an entry place the objects. */
  enum class Target : u8 { kDXIL, kSPIRV, kMetal };

  ShaderObjects(Target target, std::unique_ptr<u32[]> words, u32 size) noexcept
      : target_(target), words_(std::move(words)), size_(size) {}

  [[nodiscard]] std::span<const u8> GetRange(u32 offset, u32 size) const noexcept;

  Target target_ = Target::kDXIL;
  std::unique_ptr<u32[]> words_;
  u32 size_ = 0;
};

/**
 * A view of the compiled shaders of a project. `rexglue shadergen build` and the `[shaders]`
 * section of the manifest generate one instance. The entries are sorted by hash. The objects of
 * each target are compressed, and LoadDXIL, LoadSPIRV and LoadMetal decode them. A Metal object is
 * a Metal library, the bytes of a .metallib file. The decoded objects of all entries are stored one
 * after another, each starting at a multiple of 4 bytes. The object of an entry without the alpha
 * test follows its other object.
 */
class ShaderCache {
 public:
  /**
   * @param entries The entries sorted by hash.
   * @param dxil The compressed DXIL objects of all entries.
   * @param spirv The compressed SPIR-V objects of all entries.
   * @param metal The compressed Metal libraries of all entries.
   * @param layout The layout the shaders were built for. Its spans outlive the cache.
   */
  constexpr ShaderCache(std::span<const ShaderCacheEntry> entries, CompressedShaderObjects dxil,
                        CompressedShaderObjects spirv, CompressedShaderObjects metal = {},
                        const ShaderLayout& layout = {}) noexcept
      : entries_(entries), dxil_(dxil), spirv_(spirv), metal_(metal), layout_(layout) {}

  /** @return The layout, with no constants for a cache built without one. */
  [[nodiscard]] constexpr const ShaderLayout& GetLayout() const noexcept { return layout_; }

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
   * Decodes the DXIL objects of all entries. Each call decodes them again into new memory. A frame
   * whose header gives a decoded size other than the size the cache holds for DXIL fails before
   * memory is allocated.
   *
   * @return The decoded objects, with no objects when DXIL was not built, or a kFormat error when
   *         the entries do not end at the size the cache holds for DXIL, or the compressed bytes
   *         are damaged or do not decode to that size.
   */
  [[nodiscard]] Result<ShaderObjects> LoadDXIL() const;

  /**
   * Decodes the SPIR-V objects of all entries. Each call decodes them again into new memory. A
   * frame whose header gives a decoded size above the limit for the number of entries and the size
   * the cache holds for SPIR-V fails before memory is allocated. The limit covers two modules for
   * each entry.
   *
   * @return The decoded objects, with no objects when SPIR-V was not built, or a kFormat error when
   *         the compressed bytes are damaged or do not decode to the offsets and sizes of the
   *         entries.
   */
  [[nodiscard]] Result<ShaderObjects> LoadSPIRV() const;

  /**
   * Decodes the Metal libraries of all entries. Each call decodes them again into new memory. A
   * frame whose header gives a decoded size other than the size the cache holds for Metal fails
   * before memory is allocated.
   *
   * @return The decoded libraries, with no objects when Metal was not built, or a kFormat error
   *         when the entries do not end at the size the cache holds for Metal, or the compressed
   *         bytes are damaged or do not decode to that size.
   */
  [[nodiscard]] Result<ShaderObjects> LoadMetal() const;

 private:
  std::span<const ShaderCacheEntry> entries_;
  CompressedShaderObjects dxil_;
  CompressedShaderObjects spirv_;
  CompressedShaderObjects metal_;
  ShaderLayout layout_;

  /** Decodes a block that holds the objects at their offsets. */
  [[nodiscard]] Result<ShaderObjects> LoadObjects(ShaderObjects::Target target,
                                                  const CompressedShaderObjects& block) const;
};

/** Defined by the file `rexglue shadergen build` generates. */
const ShaderCache& GetShaderCache();

/** The shader cache of the project. The project links the generated file that defines it. */
#define REX_SHADER_CACHE() ::rex::xenos::GetShaderCache()

}  // namespace rex::xenos
