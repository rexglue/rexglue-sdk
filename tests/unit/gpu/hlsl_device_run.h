/**
 * @file        tests/unit/gpu/hlsl_device_run.h
 * @brief       The shaders, the resources and the draws of one run on a software device
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>

#include "gpu/xenos/texture_border_color.h"
#include "hlsl_run.h"
#include "xenos/shader/shader_container.h"

namespace rex::test {

/** The value of every component of a render target pixel that no draw wrote. */
inline constexpr rex::f32 kHLSLClearValue = -12345.0f;

/** The point size of one pixel in the unit of `g_PointSize`. Vulkan draws points in their size. */
inline constexpr rex::u32 kOnePixelPointSize = 8;

/** The DXGI_FORMAT and the VkFormat value of one format. */
struct HLSLHostFormat {
  rex::u32 dxgi = 0;
  rex::u32 vulkan = 0;

  bool operator==(const HLSLHostFormat&) const = default;
};

inline constexpr HLSLHostFormat kHLSLR8Uint = {62, 13};
inline constexpr HLSLHostFormat kHLSLR16Uint = {57, 74};
inline constexpr HLSLHostFormat kHLSLR32Uint = {42, 98};
inline constexpr HLSLHostFormat kHLSLR32G32Uint = {17, 101};
inline constexpr HLSLHostFormat kHLSLR32G32B32A32Uint = {3, 107};
inline constexpr HLSLHostFormat kHLSLR8G8B8A8Uint = {30, 41};
/** The format without a type, which Vulkan does not have. */
inline constexpr HLSLHostFormat kHLSLR8G8B8A8Typeless = {27, 41};
inline constexpr HLSLHostFormat kHLSLR8G8B8A8Unorm = {28, 37};
inline constexpr HLSLHostFormat kHLSLR8G8B8A8Snorm = {31, 38};
inline constexpr HLSLHostFormat kHLSLB5G6R5Unorm = {85, 4};
inline constexpr HLSLHostFormat kHLSLR16G16B16A16Float = {10, 97};
inline constexpr HLSLHostFormat kHLSLR32Float = {41, 100};

/**
 * The dimension of a texture view. A cube of the integer heaps is an array of its faces, and a cube
 * of the float heaps is kCube.
 */
enum class HLSLViewDimension : rex::u8 {
  k2D,
  k2DArray,
  k3D,
  kCube,
};

enum class HLSLTopology : rex::u8 {
  kPointList,
  kTriangleList,
};

/** The elements of one vertex input of the layout, for every vertex of a run. */
struct HLSLVertexInput {
  rex::xenos::ShaderUsage usage = rex::xenos::ShaderUsage::kPosition;
  rex::u8 usage_index = 0;
  /** The size of one element in bytes. */
  rex::u32 stride = 16;
  /** The elements in the host format of the layout entry, one after the other. */
  std::vector<rex::u8> bytes;
};

/** One texture and the view a descriptor index selects. */
struct HLSLTexture {
  /** The index in every texture table of the header with the dimension of the view. */
  rex::u32 descriptor_index = 0;
  HLSLHostFormat format = kHLSLR8G8B8A8Uint;
  /** The format of the view, or the default value for the format of the texture. */
  HLSLHostFormat view_format;
  HLSLViewDimension view_dimension = HLSLViewDimension::k2D;
  /**
   * The view goes to the float heaps, which a sampler reads, and its descriptor index counts in
   * those heaps. Otherwise the view goes to the integer heaps of the exact texture file.
   */
  bool is_float = false;
  /** The component mapping of the view, 3 bits for each of x, y, z and w as in a fetch constant. */
  rex::u32 swizzle = rex::xenos::REXGPU_SWIZZLE_RGBA;
  /** The mips of the view from mip 0, or 0 for every mip. */
  rex::u32 view_mip_count = 0;
  rex::u32 width = 1;
  rex::u32 height = 1;
  rex::u32 depth_or_array_size = 1;
  rex::u32 mip_count = 1;
  /**
   * The bytes of every subresource, which is every mip of layer 0, then every mip of layer 1. Each
   * holds its rows without padding, slice after slice for a 3D texture.
   */
  std::vector<std::vector<rex::u8>> subresources;

  rex::u32 GetViewMipCount() const { return view_mip_count ? view_mip_count : mip_count; }
};

/**
 * One sampler and the index that selects it. The fields are those of the sampler parameters of the
 * run-time texture caches, after their clamp and filter rules. The least LOD is 0, the first mip of
 * the view.
 */
struct HLSLSampler {
  rex::u32 descriptor_index = 0;
  /** A repeat, mirror, clamp to edge, mirror clamp to edge or clamp to border mode. */
  rex::xenos::ClampMode clamp_x = rex::xenos::ClampMode::kClampToEdge;
  rex::xenos::ClampMode clamp_y = rex::xenos::ClampMode::kClampToEdge;
  rex::xenos::ClampMode clamp_z = rex::xenos::ClampMode::kClampToEdge;
  bool mag_linear = false;
  bool min_linear = false;
  bool mip_linear = false;
  /** kDisabled or kMax11 to kMax161. */
  rex::xenos::AnisoFilter aniso_filter = rex::xenos::AnisoFilter::kDisabled;
  /** The mip filter reads the base map only. */
  bool is_base_map = false;
  /** The lowest mip level that a sample reads. */
  rex::u32 mip_min_level = 0;
  rex::xenos::BorderColor border_color = rex::xenos::BorderColor::k_ABGR_Black;
  bool force_w_to_max = false;
};

/**
 * @return True when a sampler reads a border color other than transparent black, opaque black and
 *     opaque white, which are the border colors of a Metal sampler.
 */
inline bool ReadsCustomBorderColor(const HLSLSampler& sampler) {
  const auto is_border = [](rex::xenos::ClampMode mode) {
    return mode == rex::xenos::ClampMode::kClampToBorder ||
           mode == rex::xenos::ClampMode::kMirrorClampToBorder;
  };
  return (is_border(sampler.clamp_x) || is_border(sampler.clamp_y) || is_border(sampler.clamp_z)) &&
         rex::gpu::GetBuiltinTextureBorderColor(sampler.border_color, sampler.force_w_to_max) ==
             rex::gpu::BuiltinTextureBorderColor::kNone;
}

/**
 * One vertex buffer that a shader reads itself and the row of `g_VertexElements` that describes it.
 * The device writes the first two words of the row, which differ between the hosts.
 */
struct HLSLVertexBuffer {
  /** The location of the vertex input, which is the row. */
  rex::u32 location = 0;
  /** The words of the buffer from the start of its view. */
  std::vector<rex::u32> words;
  /** The byte offset of vertex 0 from the start of the view, a multiple of 4. */
  rex::u32 offset = 0;
  /** Dword 1 of the vertex fetch constant. */
  rex::u32 fetch_word = 0;
  /** The stride and the offset of the element in dwords, as component w of the row holds them. */
  rex::u32 element = 0;
};

/**
 * Writes the row of one vertex buffer into the bytes of a shared block.
 *
 * @param layout The layout with `g_VertexElements`.
 * @param buffer The buffer.
 * @param first The components x and y of the row on the host.
 * @param block The shared block.
 */
inline void WriteVertexElementRow(const rex::xenos::ShaderBindingLayout& layout,
                                  const HLSLVertexBuffer& buffer,
                                  const std::array<rex::u32, 2>& first, rex::u8* block) {
  const rex::xenos::SharedConstant* rows =
      layout.FindSharedConstant(rex::xenos::kVertexElementsName);
  REQUIRE(rows != nullptr);
  REQUIRE(buffer.location < rows->count);
  const Bits4 row = {first[0], first[1], buffer.fetch_word, buffer.element};
  std::memcpy(block + rows->offset + size_t{16} * buffer.location, row.data(), sizeof(row));
}

/** The constants and the vertices of one draw. */
struct HLSLDraw {
  /** The float constants of the vertex stage from register 0. */
  std::vector<Float4> vertex_constants;
  /** The float constants of the pixel stage from register 0. */
  std::vector<Float4> pixel_constants;
  /** The shared block, as HLSLSharedConstants builds it. */
  std::vector<rex::u8> shared_constants;
  /** The first vertex of the draw in the vertex inputs. `SV_VertexID` starts at 0 for it. */
  rex::u32 first_vertex = 0;
  rex::u32 vertex_count = 1;
};

/** The shaders, the resources and the draws of one run. */
struct HLSLRun {
  std::span<const rex::u8> vertex_shader;
  /** Empty for a run that captures the vertex stage. */
  std::span<const rex::u8> pixel_shader;
  HLSLTopology topology = HLSLTopology::kPointList;
  std::vector<HLSLVertexInput> vertex_inputs;
  /** The vertex buffers of every draw. */
  std::vector<HLSLVertexBuffer> vertex_buffers;
  std::vector<HLSLTexture> textures;
  std::vector<HLSLSampler> samplers;
  std::vector<HLSLDraw> draws;
  /** RunVertices captures the output PSIZE of the vertex shader too. */
  bool capture_point_size = false;
};

/**
 * Counts the records of a draw with one vertex for each record. Every vertex of a draw reads one
 * descriptor, as in a translated shader. In a draw with several descriptors GetDimensions of the
 * software Direct3D 12 device returns the level count of the first of four vertices for all four,
 * with NonUniformResourceIndex as well.
 *
 * @param first The first record of the draw.
 * @param record_count The records of the run.
 * @param highest_count The records that fit the constants of a draw.
 * @param get_texture Returns the descriptor index of a record.
 * @return The records from the first one that read its texture, at most highest_count.
 */
template <typename GetTexture>
size_t CountDrawRecords(size_t first, size_t record_count, size_t highest_count,
                        GetTexture get_texture) {
  const size_t end = std::min(record_count, first + highest_count);
  size_t last = first + 1;
  while (last < end && get_texture(last) == get_texture(first)) {
    ++last;
  }
  return last - first;
}

}  // namespace rex::test
