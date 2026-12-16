/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>

#include <rex/hash.h>
#include <rex/assert.h>
#include "gpu/xenos/pipeline/shader/shader.h"
#include <rex/types.h>
#include <rex/utility.h>
#include <rex/xenos/register.h>
#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/xenos_settings.h"
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/platform.h>

#include "gpu/xenos/index_conversion.h"
#include "gpu/xenos/xenos_export.h"

namespace rex::gpu {

/**
 * Normalizes primitive data for Direct3D 12 and Vulkan, down to its minimum requirements plus the
 * portability subset.
 *
 * - Triangle fans are unsupported on Direct3D 10+ and the Vulkan portability subset, so they
 *   convert to triangle lists, with and without primitive reset.
 * - Line loops are unsupported on Direct3D 12 and Vulkan, so they convert to line strips.
 * - Quads are not reproducible with line lists with adjacency without geometry shaders on some
 *   Vulkan implementations and are hard to debug in PIX due to "catastrophic failures", so they
 *   convert to triangle lists.
 * - 2D line and triangle strips, drawn only with convert_2d_strips, are drawn as 3D strips.
 * - Quad strips and polygons, drawn only with convert_quad_strips_and_polygons, convert to
 *   triangle lists, polygons as triangle fans. Tessellated quad strips convert to quad lists.
 * - Tessellated line strips, drawn only when the host tessellates lines, convert to line lists.
 * - Vulkan requires a 0xFFFF primitive restart index for 16 bit indices and 0xFFFFFFFF for 32 bit.
 *   Direct3D 12 allows 0xFFFF for 32 bit, which is of no use as guest indices are usually big
 *   endian. The guest uses only the low 24 bits of the vertex index, so the upper 8 bits are masked
 *   out of the reset index comparison, while Vulkan and Direct3D 12 require exactly 0xFFFFFFFF.
 *   - 16 bit indices with a guest reset index other than 0xFFFF pass 0xFFFF to the host unchanged,
 *     as it is the same in either endianness. When the buffer does not use 0xFFFF as a real vertex
 *     index, the reset index is replaced with 0xFFFF in the 16 bit buffer. Otherwise the buffer
 *     converts to 32 bit and the reset index is replaced with 0xFFFFFFFF.
 *   - 32 bit indices are used unchanged when the guest reset index is 0xFFFFFF and the buffer
 *     uses only 0xFFFFFFFF for reset. Otherwise elements with (index & 0xFFFFFF) == reset_index are
 *     replaced with 0xFFFFFFFF.
 * - Some Vulkan implementations only support 24 bit indices. Titles usually pass big endian
 *   indices, so all 32 bits are needed for byte swapping, as the least significant bits are in
 *   24...31. 32 bit indices therefore load indirectly with non indexed draws that fetch the
 *   indices from the shared memory, which is not compatible with primitive restart. In that case
 *   the indices are pre swapped, masked to 24 bits and the reset index converted to 0xFFFFFFFF,
 *   giving an index buffer that can be used directly.
 *
 * SIMD paths need no alignment, as AVX and Neon do not require it. Loops process leading indices
 * without SIMD until the source is vector aligned, then whole vectors, then the remainder. Indices
 * are at least naturally aligned to two or four bytes, as INDEX_BASE_LO in DRAW_INDEX is word
 * aligned, which host graphics APIs also require.
 */
class REX_GPU_XENOS_API PrimitiveProcessor : public rex::NonCopyable,
                                             public IPhysicalWriteListener {
 public:
  enum ProcessedIndexBufferType : u8 {
    kNone, /**< Auto indexed on the host. */
    /**
     * GPU DMA from the shared memory. For 32 bit, indirection is needed if the host supports only
     * 24 bit indices, even without endian swapping, as the GPU ignores the upper 8 bits.
     */
    kGuestDMA,
    /**
     * Converted and stored in the primitive processor for the current draw command. For 32 bit
     * indices, if the host lacks full 32 bits, the buffer is always pre masked and pre swapped.
     */
    kHostConverted,
    kHostBuiltinForAuto, /**< Auto indexed on the guest, with a host adapter index buffer. */
    kHostBuiltinForDMA,  /**< Host adapter index buffer for DMA index loads from shared memory. */
  };

  struct ProcessingResult {
    xenos::PrimitiveType guest_primitive_type;
    xenos::PrimitiveType host_primitive_type;
    /** Includes whether tessellation is enabled (not kVertex) and the type of tessellation. */
    Shader::HostVertexShaderType host_vertex_shader_type;
    /**
     * Only used for non kVertex host_vertex_shader_type. For kAdaptive, the index buffer is always
     * from the guest, 32 bit, and holds the floating point tessellation factors.
     */
    xenos::TessellationMode tessellation_mode;
    u32 guest_draw_vertex_count;
    u32 host_draw_vertex_count;
    u32 line_loop_closing_index;
    ProcessedIndexBufferType index_buffer_type;
    u32 guest_index_base;
    /** See AreIndexHalvesSwapped. */
    bool are_guest_index_halves_swapped;
    xenos::IndexFormat host_index_format;
    xenos::Endian host_shader_index_endian;
    /**
     * The reset index, if enabled, is always 0xFFFF for host_index_format kInt16 and 0xFFFFFFFF for
     * kInt32. Never enabled for list primitive types, so safe for direct use on Vulkan.
     */
    bool host_primitive_reset_enabled;
    /**
     * Driver handle of the index buffer for the current draw. Valid for index_buffer_type
     * kHostConverted, kHostBuiltinForAuto and kHostBuiltinForDMA.
     */
    size_t host_index_buffer_handle;
    /**
     * kAdaptive without full 32 bit indices only: the host indices hold the edge factors encoded
     * by TessellationFactorTo24Bit, already endian swapped.
     */
    bool host_tessellation_factors_24bit;
    bool IsTessellated() const {
      return Shader::IsHostVertexShaderTypeDomain(host_vertex_shader_type);
    }
    /**
     * Whether the guest draw has the vertices of one quad, as full-screen passes do: 4 of a
     * triangle strip, a triangle fan or a quad list, or 6 of a triangle list.
     */
    bool IsQuadSized() const {
      if (IsTessellated()) {
        return false;
      }
      switch (guest_primitive_type) {
        case xenos::PrimitiveType::kTriangleStrip:
        case xenos::PrimitiveType::kTriangleFan:
        case xenos::PrimitiveType::kQuadList:
          return guest_draw_vertex_count == 4;
        case xenos::PrimitiveType::kTriangleList:
          return guest_draw_vertex_count == 6;
        default:
          return false;
      }
    }
  };

  /**
   * Shift that fits a float edge factor into a 24 bit index, keeping the sign, the exponent and
   * the top 15 mantissa bits.
   */
  static constexpr u32 kTessellationFactor24BitShift = 8;

  /**
   * Encodes the endian swapped bits of a float edge factor for hosts with 24 bit indices. The
   * shader shifts the value back left. NaN stays NaN.
   */
  static constexpr u32 TessellationFactorTo24Bit(u32 factor_bits) {
    u32 encoded = factor_bits >> kTessellationFactor24BitShift;
    if ((factor_bits & 0x7F800000u) == 0x7F800000u && (factor_bits & 0x007FFFFFu)) {
      encoded |= 0x00400000u >> kTessellationFactor24BitShift;
    }
    return encoded;
  }

  virtual ~PrimitiveProcessor();

  /**
   * Processes the primitives of the current draw. Submission must be open, as the index buffer in
   * the shared memory may be requested.
   */
  bool Process(ProcessingResult& result_out);

  /**
   * Invalidates the cache within the range.
   *
   * @param exact_range True to invalidate only the range, false to invalidate whole buckets.
   * @return The invalidated range, which for an inexact range is its whole buckets.
   */
  PhysicalRange OnPhysicalWrite(PhysicalRange range, bool exact_range) override;

 protected:
  /**
   * Largest contiguous allocation the host index buffer may need, in bytes.
   *
   * - No conversion needs up to 0xFFFF vertices, as the vertex count in VGT_DRAW_INITIATOR is 16
   * bit.
   * - Triangle fans and strips to lists need 3 * (UINT16_MAX - 2), or 0x2FFF7, since every guest
   * vertex from the third creates a triangle. Primitive reset only slows the amplification, as the
   * three vertices after a reset add one host vertex each, not three each.
   * - Line loops to strips add one vertex if the original primitive has at least two vertices,
   *   either replacing the primitive reset index with the new closing vertex or, for the final
   *   primitive, adding a vertex, so the absolute limit is UINT16_MAX + 1, or 0x10000.
   * - Quad lists to triangle lists process vertices in groups of four, each converted to six
   *   vertices, so the limit is 1.5 * 0xFFFC, or 0x17FFA.
   * - Quad strips to triangle lists convert every two vertices from the third to six, so the limit
   *   is 6 * ((UINT16_MAX - 2) / 2), or 0x2FFF4.
   * - Line strips to line lists convert every vertex from the second to two, so the limit is
   *   2 * (UINT16_MAX - 1), or 0x1FFFC.
   *
   * The maximum vertex count is therefore set by triangle fan to list conversion. It also includes
   * padding for coalignment of the source and the destination for SIMD.
   */
  static constexpr u32 kMinRequiredConvertedIndexBufferSize =
      sizeof(u32) * (UINT16_MAX - 2) * 3 + REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE;

  PrimitiveProcessor(const xenos::RegisterFile& register_file, const XenosSettings& settings,
                     IPhysicalMemory& memory, IPhysicalWriteWatch& watch,
                     SharedMemory& shared_memory)
      : register_file_(register_file),
        settings_(settings),
        physical_memory_(memory),
        write_watch_(watch),
        shared_memory_(shared_memory) {}

  /**
   * Initializes the common state from the driver initialization function. Debug overrides of the
   * support flags resolve in the common code.
   *
   * @param full_32bit_vertex_indices_supported True when 32 bit indices need no indirection.
   * @param triangle_fans_supported True when the host draws triangle fans without list conversion.
   * @param line_loops_supported True when the host draws line loops without strip conversion.
   * @param quad_lists_supported True when the host draws quad lists without list conversion.
   * @param point_sprites_supported_without_vs_expansion True when point sprites need no expansion.
   * @param rectangle_lists_supported_without_vs_expansion True when rectangle lists need none.
   * @param line_tessellation_supported True when the host tessellates line lists, line strips and
   *     line patches as isolines.
   * @return True when initialization succeeded.
   */
  bool InitializeCommon(bool full_32bit_vertex_indices_supported, bool triangle_fans_supported,
                        bool line_loops_supported, bool quad_lists_supported,
                        bool point_sprites_supported_without_vs_expansion,
                        bool rectangle_lists_supported_without_vs_expansion,
                        bool line_tessellation_supported = false);
  /**
   * Sets up the driver index buffer for primitive type remapping, when any conversion is needed
   * for auto indexed draws. Called from InitializeCommon, so once per lifetime. The driver
   * allocates a 4 byte aligned buffer of size_bytes and calls fill_callback for its mapping.
   *
   * @param fill_callback The callback that fills the mapped buffer.
   */
  virtual bool InitializeBuiltinIndexBuffer(size_t size_bytes,
                                            std::function<void(void*)> fill_callback) = 0;
  /** Shuts down the common state. Runs last in implementation shutdown and in the destructor. */
  void ShutdownCommon();

  /**
   * Runs at boundaries of converted data lifespans, preferably at the end of a frame between the
   * swap and the next draw, so access violation handlers do less work.
   */
  void ClearPerFrameCache();

  static constexpr size_t GetBuiltinIndexBufferOffsetBytes(size_t handle) { return handle; }

  /**
   * Returns the offset that moves the host pointer forward into the allocation padding so the
   * source and destination are coaligned for SIMD. The destination allocation must have
   * REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE excess bytes. Relies on wrapping overflow. The offset is
   * in bytes.
   */
  static ptrdiff_t GetSIMDCoalignmentOffset(const void* host_index_ptr, u32 guest_index_base) {
    return static_cast<ptrdiff_t>((guest_index_base - reinterpret_cast<uintptr_t>(host_index_ptr)) &
                                  (REXGPU_PRIMITIVE_PROCESSOR_SIMD_SIZE - 1));
  }

  /**
   * Requests a buffer to write the new transformed indices to. The lifetime of the returned buffer
   * must be that of the current frame.
   *
   * @param format The index format.
   * @param index_count The number of indices.
   * @param coalignment_original_address The source address to coalign with.
   * @param driver_handle_out A handle for the driver command processor to bind the buffer.
   * @return The mapping of the buffer to write to, or null on failure.
   */
  virtual void* RequestHostConvertedIndexBufferForCurrentFrame(xenos::IndexFormat format,
                                                               u32 index_count,
                                                               bool coalign_for_simd,
                                                               u32 coalignment_original_address,
                                                               size_t& driver_handle_out) = 0;

 private:
  struct PassthroughIndexTransform {
    u16 operator()(u16 index) const { return index; }
    u32 operator()(u32 index) const { return index; }
  };
  struct To24NonSwappingIndexTransform {
    u32 operator()(u32 index) const { return index & xenos::kVertexIndexMask; }
  };
  struct To24Swapping8In16IndexTransform {
    u32 operator()(u32 index) const {
      return xenos::GPUSwap(index, xenos::Endian::k8in16) & xenos::kVertexIndexMask;
    }
  };
  struct To24Swapping8In32IndexTransform {
    u32 operator()(u32 index) const {
      return xenos::GPUSwap(index, xenos::Endian::k8in32) & xenos::kVertexIndexMask;
    }
  };
  struct To24Swapping16In32IndexTransform {
    u32 operator()(u32 index) const {
      return xenos::GPUSwap(index, xenos::Endian::k16in32) & xenos::kVertexIndexMask;
    }
  };

  static constexpr u32 GetTwoTriangleStripIndexCount(u32 strip_count) {
    return 4 * strip_count + (std::max(strip_count, UINT32_C(1)) - 1);
  }

  /**
   * Returns the vertex count of an auto indexed draw with its last primitive completed, which the
   * GPU draws with the vertices after the end. Strips, fans and polygons have at least one
   * primitive.
   */
  static constexpr u32 GetCompletedVertexCount(xenos::PrimitiveType type, u32 count) {
    u32 completed = count;
    if (count) {
      switch (type) {
        case xenos::PrimitiveType::kLineList:
          completed = rex::RoundUpPow2(count, u32{2});
          break;
        case xenos::PrimitiveType::kLineStrip:
          completed = std::max(count, u32{2});
          break;
        case xenos::PrimitiveType::kTriangleList:
        case xenos::PrimitiveType::kRectangleList:
          completed = rex::RoundUp(count, u32{3});
          break;
        case xenos::PrimitiveType::kTriangleFan:
        case xenos::PrimitiveType::kTriangleStrip:
        case xenos::PrimitiveType::kPolygon:
          completed = std::max(count, u32{3});
          break;
        case xenos::PrimitiveType::kQuadList:
          completed = rex::RoundUpPow2(count, u32{4});
          break;
        case xenos::PrimitiveType::kQuadStrip:
          completed = std::max(rex::RoundUpPow2(count, u32{2}), u32{4});
          break;
        default:
          break;
      }
    }
    // Vertex counts are 16 bit.
    return completed <= UINT16_MAX ? completed : count;
  }

  /** The vertex of each triangle of a fan that comes first, which gives the flat color. */
  enum class FanFirstVertex : u8 {
    /** (v1, v2, v0), (v2, v3, v0), the first vertex of the triangle as in Direct3D. */
    kPrevious,
    /** (v2, v0, v1), (v3, v0, v2), the last vertex of the triangle. */
    kCurrent,
    /** (v0, v1, v2), (v0, v2, v3), the first vertex of a polygon. */
    kCenter,
  };
  static constexpr FanFirstVertex GetFanFirstVertex(xenos::PrimitiveType type,
                                                    bool provoking_vertex_last) {
    if (type == xenos::PrimitiveType::kPolygon) {
      return FanFirstVertex::kCenter;
    }
    return provoking_vertex_last ? FanFirstVertex::kCurrent : FanFirstVertex::kPrevious;
  }
  template <typename Index>
  static Index* WriteFanTriangle(Index* dest, Index center, Index previous, Index current,
                                 FanFirstVertex first_vertex) {
    switch (first_vertex) {
      case FanFirstVertex::kPrevious:
        *(dest++) = previous;
        *(dest++) = current;
        *(dest++) = center;
        break;
      case FanFirstVertex::kCurrent:
        *(dest++) = current;
        *(dest++) = center;
        *(dest++) = previous;
        break;
      case FanFirstVertex::kCenter:
        *(dest++) = center;
        *(dest++) = previous;
        *(dest++) = current;
        break;
    }
    return dest;
  }

  /** Returns the index count of a triangle fan as a triangle list. */
  static constexpr u32 GetTriangleFanListIndexCount(u32 fan_index_count) {
    return fan_index_count > 2 ? (fan_index_count - 2) * 3 : 0;
  }
  template <typename Index, typename IndexTransform>
  static void TriangleFanToList(Index* dest, const Index* source, u32 source_index_count,
                                const IndexTransform& index_transform,
                                FanFirstVertex first_vertex) {
    if (source_index_count <= 2) {
      // To match GetTriangleFanListIndexCount.
      return;
    }
    Index index_first = index_transform(source[0]);
    Index index_previous = index_transform(source[1]);
    for (u32 i = 2; i < source_index_count; ++i) {
      Index index_current = index_transform(source[i]);
      dest = WriteFanTriangle(dest, index_first, index_previous, index_current, first_vertex);
      index_previous = index_current;
    }
  }

  /**
   * Returns the index count of a triangle strip as a triangle list, ordered as (v0, v1, v2),
   * (v2, v1, v3), (v2, v3, v4) in Direct3D, so every other triangle swaps its first two vertices.
   */
  static constexpr u32 GetTriangleStripListIndexCount(u32 strip_index_count) {
    return strip_index_count > 2 ? (strip_index_count - 2) * 3 : 0;
  }
  template <typename Index, typename IndexTransform>
  static void TriangleStripToList(Index* dest, const Index* source, u32 source_index_count,
                                  const IndexTransform& index_transform) {
    for (u32 i = 2; i < source_index_count; ++i) {
      Index index_first = index_transform(source[i - 2]);
      Index index_second = index_transform(source[i - 1]);
      if (i & 1) {
        std::swap(index_first, index_second);
      }
      *(dest++) = index_first;
      *(dest++) = index_second;
      *(dest++) = index_transform(source[i]);
    }
  }

  /**
   * Loops draw n lines for n input vertices, so two vertices draw two lines, and a loop of one
   * vertex is ignored.
   */
  static constexpr u32 GetLineLoopStripIndexCount(u32 loop_index_count) {
    return loop_index_count > 1 ? loop_index_count + 1 : 0;
  }
  template <typename Index, typename IndexTransform>
  static void LineLoopToStrip(Index* dest, const Index* source, u32 source_index_count,
                              const IndexTransform& index_transform) {
    if (source_index_count <= 1) {
      // To match GetLineLoopStripIndexCount.
      return;
    }
    Index index_first = index_transform(source[0]);
    dest[0] = index_first;
    for (u32 i = 1; i < source_index_count; ++i) {
      dest[i] = index_transform(source[i]);
    }
    dest[source_index_count] = index_first;
  }
  static void LineLoopToStrip(u16* dest, const u16* source, u32 source_index_count,
                              const PassthroughIndexTransform& index_transform);
  static void LineLoopToStrip(u32* dest, const u32* source, u32 source_index_count,
                              const PassthroughIndexTransform& index_transform);

  /** Returns the index count of a line strip as a line list of (vi, vi+1). */
  static constexpr u32 GetLineStripListIndexCount(u32 strip_index_count) {
    return strip_index_count > 1 ? (strip_index_count - 1) * 2 : 0;
  }
  template <typename Index, typename IndexTransform>
  static void LineStripToList(Index* dest, const Index* source, u32 source_index_count,
                              const IndexTransform& index_transform) {
    if (source_index_count <= 1) {
      // To match GetLineStripListIndexCount.
      return;
    }
    Index index_previous = index_transform(source[0]);
    for (u32 i = 1; i < source_index_count; ++i) {
      Index index_current = index_transform(source[i]);
      *(dest++) = index_previous;
      *(dest++) = index_current;
      index_previous = index_current;
    }
  }

  /**
   * Writes the triangles of a quad list's quad, split as GetQuadStripOrder, with the vertex that
   * gives the flat color first.
   */
  template <typename Index>
  static Index* WriteQuadListTriangles(Index* dest, Index index_0, Index index_1, Index index_2,
                                       Index index_3, bool provoking_vertex_last) {
    *(dest++) = provoking_vertex_last ? index_3 : index_0;
    *(dest++) = provoking_vertex_last ? index_0 : index_1;
    *(dest++) = provoking_vertex_last ? index_1 : index_2;
    *(dest++) = provoking_vertex_last ? index_3 : index_0;
    *(dest++) = provoking_vertex_last ? index_1 : index_2;
    *(dest++) = provoking_vertex_last ? index_2 : index_3;
    return dest;
  }
  static constexpr u32 GetQuadListTriangleListIndexCount(u32 quad_list_index_count) {
    return (quad_list_index_count / 4) * 6;
  }
  template <typename Index, typename IndexTransform>
  static void QuadListToTriangleList(Index* dest, const Index* source, u32 source_index_count,
                                     const IndexTransform& index_transform,
                                     bool provoking_vertex_last) {
    u32 quad_count = source_index_count / 4;
    for (u32 i = 0; i < quad_count; ++i) {
      dest = WriteQuadListTriangles(dest, index_transform(source[size_t{4} * i]),
                                    index_transform(source[4 * i + 1]),
                                    index_transform(source[4 * i + 2]),
                                    index_transform(source[4 * i + 3]), provoking_vertex_last);
    }
  }

  /** Writes the triangles of a quad strip's quad, the vertex that gives the flat color first. */
  template <typename Index>
  static Index* WriteQuadStripTriangles(Index* dest, Index index_0, Index index_1, Index index_2,
                                        Index index_3, bool provoking_vertex_last) {
    if (provoking_vertex_last) {
      *(dest++) = index_3;
      *(dest++) = index_0;
      *(dest++) = index_1;
      *(dest++) = index_3;
      *(dest++) = index_2;
      *(dest++) = index_0;
      return dest;
    }
    *(dest++) = index_0;
    *(dest++) = index_1;
    *(dest++) = index_3;
    *(dest++) = index_0;
    *(dest++) = index_3;
    *(dest++) = index_2;
    return dest;
  }

  /**
   * Returns the index count of a quad strip as a triangle list. Quad i is (v2i, v2i+1, v2i+3,
   * v2i+2), split between v2i and v2i+3, and a trailing odd vertex is ignored.
   */
  static constexpr u32 GetQuadStripTriangleListIndexCount(u32 quad_strip_index_count) {
    return quad_strip_index_count >= 4 ? (quad_strip_index_count - 2) / 2 * 6 : 0;
  }
  template <typename Index, typename IndexTransform>
  static void QuadStripToTriangleList(Index* dest, const Index* source, u32 source_index_count,
                                      const IndexTransform& index_transform,
                                      bool provoking_vertex_last) {
    if (source_index_count < 4) {
      // To match GetQuadStripTriangleListIndexCount.
      return;
    }
    u32 quad_count = (source_index_count - 2) / 2;
    Index index_0 = index_transform(source[0]);
    Index index_1 = index_transform(source[1]);
    for (u32 i = 0; i < quad_count; ++i) {
      Index index_2 = index_transform(source[2 * i + 2]);
      Index index_3 = index_transform(source[2 * i + 3]);
      dest =
          WriteQuadStripTriangles(dest, index_0, index_1, index_2, index_3, provoking_vertex_last);
      index_0 = index_2;
      index_1 = index_3;
    }
  }

  /** Returns the index count of a quad strip as a quad list of (v2i, v2i+1, v2i+3, v2i+2). */
  static constexpr u32 GetQuadStripQuadListIndexCount(u32 quad_strip_index_count) {
    return quad_strip_index_count >= 4 ? (quad_strip_index_count - 2) / 2 * 4 : 0;
  }
  template <typename Index, typename IndexTransform>
  static void QuadStripToQuadList(Index* dest, const Index* source, u32 source_index_count,
                                  const IndexTransform& index_transform) {
    if (source_index_count < 4) {
      // To match GetQuadStripQuadListIndexCount.
      return;
    }
    u32 quad_count = (source_index_count - 2) / 2;
    Index index_0 = index_transform(source[0]);
    Index index_1 = index_transform(source[1]);
    for (u32 i = 0; i < quad_count; ++i) {
      Index index_2 = index_transform(source[2 * i + 2]);
      Index index_3 = index_transform(source[2 * i + 3]);
      *(dest++) = index_0;
      *(dest++) = index_1;
      *(dest++) = index_3;
      *(dest++) = index_2;
      index_0 = index_2;
      index_1 = index_3;
    }
  }

  /**
   * Gathering the ranges first lets the same functions convert with and without reset, and keeps
   * the post conversion index count in sync if the guest changes reset indices meanwhile.
   */
  struct SinglePrimitiveRange {
    SinglePrimitiveRange(u32 guest_offset, u32 guest_index_count, u32 host_index_count)
        : guest_offset(guest_offset),
          guest_index_count(guest_index_count),
          host_index_count(host_index_count) {}
    u32 guest_offset;
    u32 guest_index_count;
    u32 host_index_count;
  };
  template <std::invocable<u32> F>
  static u32 GetMultiPrimitiveHostIndexCountAndRanges(
      const F& single_primitive_guest_to_host_count, const u16* source, u32 source_index_count,
      u16 reset_index_guest_endian, std::deque<SinglePrimitiveRange>& ranges_append_out);
  template <std::invocable<u32> F>
  static u32 GetMultiPrimitiveHostIndexCountAndRanges(
      const F& single_primitive_guest_to_host_count, const u32* source, u32 source_index_count,
      u32 reset_index_guest_endian, u32 low_bits_mask_guest_endian,
      std::deque<SinglePrimitiveRange>& ranges_append_out);

  template <typename Index, typename IndexTransform, typename PrimitiveRangeIterator>
  static void ConvertSinglePrimitiveRanges(Index* dest, const Index* source,
                                           xenos::PrimitiveType source_primitive_type,
                                           xenos::PrimitiveType host_primitive_type,
                                           bool provoking_vertex_last,
                                           const IndexTransform& index_transform,
                                           const PrimitiveRangeIterator& ranges_beginning,
                                           const PrimitiveRangeIterator& ranges_end) {
    Index* dest_write_ptr = dest;
    switch (source_primitive_type) {
      case xenos::PrimitiveType::kTriangleFan:
      case xenos::PrimitiveType::kPolygon:
        for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end;
             ++range_it) {
          TriangleFanToList(dest_write_ptr, source + range_it->guest_offset,
                            range_it->guest_index_count, index_transform,
                            GetFanFirstVertex(source_primitive_type, provoking_vertex_last));
          dest_write_ptr += range_it->host_index_count;
        }
        break;
      case xenos::PrimitiveType::kTriangleStrip:
        for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end;
             ++range_it) {
          TriangleStripToList(dest_write_ptr, source + range_it->guest_offset,
                              range_it->guest_index_count, index_transform);
          dest_write_ptr += range_it->host_index_count;
        }
        break;
      case xenos::PrimitiveType::kLineLoop:
        for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end;
             ++range_it) {
          LineLoopToStrip(dest_write_ptr, source + range_it->guest_offset,
                          range_it->guest_index_count, index_transform);
          dest_write_ptr += range_it->host_index_count;
        }
        break;
      case xenos::PrimitiveType::kLineStrip:
        for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end;
             ++range_it) {
          LineStripToList(dest_write_ptr, source + range_it->guest_offset,
                          range_it->guest_index_count, index_transform);
          dest_write_ptr += range_it->host_index_count;
        }
        break;
      case xenos::PrimitiveType::kQuadList:
        for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end;
             ++range_it) {
          QuadListToTriangleList(dest_write_ptr, source + range_it->guest_offset,
                                 range_it->guest_index_count, index_transform,
                                 provoking_vertex_last);
          dest_write_ptr += range_it->host_index_count;
        }
        break;
      case xenos::PrimitiveType::kQuadStrip:
        for (PrimitiveRangeIterator range_it = ranges_beginning; range_it != ranges_end;
             ++range_it) {
          if (host_primitive_type == xenos::PrimitiveType::kQuadList) {
            QuadStripToQuadList(dest_write_ptr, source + range_it->guest_offset,
                                range_it->guest_index_count, index_transform);
          } else {
            QuadStripToTriangleList(dest_write_ptr, source + range_it->guest_offset,
                                    range_it->guest_index_count, index_transform,
                                    provoking_vertex_last);
          }
          dest_write_ptr += range_it->host_index_count;
        }
        break;
      default:
        REX_UNHANDLED_CASE(source_primitive_type);
    }
  }

  const xenos::RegisterFile& register_file_;
  const XenosSettings& settings_;
  IPhysicalMemory& physical_memory_;
  IPhysicalWriteWatch& write_watch_;
  SharedMemory& shared_memory_;

  bool full_32bit_vertex_indices_used_ = false;
  bool convert_triangle_fans_to_lists_ = false;
  bool convert_line_loops_to_strips_ = false;
  bool convert_quad_lists_to_triangle_lists_ = false;
  bool expand_point_sprites_in_vs_ = false;
  bool expand_rectangle_lists_in_vs_ = false;
  bool line_tessellation_used_ = false;

  /** Byte offsets, used as handles. */
  size_t builtin_ib_offset_two_triangle_strips_ = SIZE_MAX;
  /** 0, then FanFirstVertex::kPrevious triangles, so it has kCenter ones from the 0. */
  size_t builtin_ib_offset_triangle_fans_to_lists_ = SIZE_MAX;
  size_t builtin_ib_offset_quad_lists_to_triangle_lists_ = SIZE_MAX;

  std::deque<SinglePrimitiveRange> single_primitive_ranges_;
  /** The 16 bit indices of a draw with AreIndexHalvesSwapped in their order. */
  std::vector<u16> ordered_index_halves_;

  /**
   * Converted indices are cached for reuse within a frame. Buckets are 256 KB, as the largest
   * possible guest index buffer, 0xFFFF 32 bit indices, is slightly smaller, so cache entries
   * store links within at most 2 buckets.
   */
  static constexpr u32 kCacheBucketSizeBytesLog2 = 18;
  static constexpr u32 kCacheBucketSizeBytes = static_cast<u32>(1) << kCacheBucketSizeBytesLog2;
  static constexpr u32 kCacheBucketCount =
      rex::RoundUpPow2(SharedMemory::kBufferSize, kCacheBucketSizeBytes) / kCacheBucketSizeBytes;

  union CacheKey {
    u64 key;
    struct {
      u32 base;
      u32 count : 16;
      xenos::IndexFormat format : 1;
      xenos::Endian endian : 2;
      u32 is_reset_enabled : 1;
      /** kNone when the type does not change, like when only processing the reset index. */
      xenos::PrimitiveType conversion_guest_primitive_type : 6;
      /**
       * Set for forced 32 bit guest DMA to host endian 24 bit index conversion by non kVertex host
       * vertex shader types on drivers without full 32 bit index fetch in this path.
       */
      u32 non_vertex_32bit_dma_to_24bit : 1;
      /** With non_vertex_32bit_dma_to_24bit, the indices are adaptive tessellation factors. */
      u32 tessellation_factors_24bit : 1;
      /** With conversion_guest_primitive_type, the conversion is to a quad list. */
      u32 conversion_to_quad_list : 1;
      /** With conversion_guest_primitive_type, for PA_SU_SC_MODE_CNTL::provoking_vtx_last. */
      u32 is_provoking_vertex_last : 1;
    };

    CacheKey() : key(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(key)); }
    CacheKey(u32 base, u32 count, xenos::IndexFormat format, xenos::Endian endian,
             bool is_reset_enabled,
             xenos::PrimitiveType conversion_guest_primitive_type = xenos::PrimitiveType::kNone,
             bool non_vertex_32bit_dma_to_24bit = false, bool tessellation_factors_24bit = false,
             bool conversion_to_quad_list = false, bool is_provoking_vertex_last = false) {
      // An initializer list would skip key = 0 and cannot init aliasing union members.
      key = 0;
      this->base = base;
      this->count = count;
      this->format = format;
      this->endian = endian;
      this->is_reset_enabled = is_reset_enabled;
      this->conversion_guest_primitive_type = conversion_guest_primitive_type;
      this->non_vertex_32bit_dma_to_24bit = non_vertex_32bit_dma_to_24bit;
      this->tessellation_factors_24bit = tessellation_factors_24bit;
      this->conversion_to_quad_list = conversion_to_quad_list;
      this->is_provoking_vertex_last = is_provoking_vertex_last;
    }

    using Hasher = rex::KeyHasher<CacheKey>;
    bool operator==(const CacheKey& other_key) const { return key == other_key.key; }

    u32 GetSizeBytes() const {
      return count * (format == xenos::IndexFormat::kInt16 ? sizeof(u16) : sizeof(u32));
    }
  };

  /**
   * Subset of ProcessingResult that can be reused for different primitive types if the same result
   * applies irrespective of one, like when only processing the reset index.
   */
  struct CachedResult {
    u32 host_draw_vertex_count;
    ProcessedIndexBufferType index_buffer_type;
    xenos::IndexFormat host_index_format;
    xenos::Endian host_shader_index_endian;
    bool host_primitive_reset_enabled;
    size_t host_index_buffer_handle;
  };

  struct CacheEntry {
    static_assert(UINT16_MAX * sizeof(u32) <= (static_cast<size_t>(1) << kCacheBucketSizeBytesLog2),
                  "Assuming that primitive processor cache entries need to store to the "
                  "previous and to the next entries only within up to 2 buckets, so the "
                  "size of the cache buckets must be not smaller than the maximum guest "
                  "index buffer size");
    union {
      size_t free_next;
      size_t buckets_prev[2];
    };
    size_t buckets_next[2];
    CacheKey key;
    CachedResult result;
    static u32 GetBucketCount(CacheKey key) {
      u32 count = ((key.base + (key.GetSizeBytes() - 1)) >> kCacheBucketSizeBytesLog2) -
                  (key.base >> kCacheBucketSizeBytesLog2) + 1;
      REX_ASSERT(count <= 2, "Cache entries only store list links within 2 buckets");
      return count;
    }
    u32 GetBucketCount() const { return GetBucketCount(key); }
  };

  /**
   * Releases cache_pending_base_ and size_bytes_ when destroyed, so processing may return an error
   * at any point.
   *
   * Initialization looks up previously processed indices in the cache. If not found, it marks the
   * range as being processed and enables an access callback for it. If invalidation happens during
   * the transaction, outside a global critical region lock since processing may take long, the new
   * entry is not stored as it is invalid at completion. The new result is set after
   * processing when not found previously. Completion stores the new entry in the cache if the range
   * was not invalidated during the transaction.
   *
   * An entry found in the cache (GetFoundResult is non null) MUST be used instead of processing, as
   * this class cannot replace existing entries.
   */
  class CacheTransaction final {
   public:
    CacheTransaction(PrimitiveProcessor& processor, CacheKey key);
    const CachedResult* GetFoundResult() const {
      return result_type_ == ResultType::kExisting ? &result_ : nullptr;
    }
    void SetNewResult(const CachedResult& new_result) {
      REX_ASSERT(result_type_ != ResultType::kExisting);
      result_ = new_result;
      result_type_ = ResultType::kNewSet;
    }
    /** Closes the inhibit window and stores the new result. Called once processing is done. */
    void Commit();
    ~CacheTransaction();

   private:
    PrimitiveProcessor& processor_;
    /**
     * If key_.count == 0 the transaction does nothing, as it is pointless for empty ranges and
     * unsafe to get the end pointer without special logic. count == 0 also indicates a vertex count
     * below the cache usage threshold.
     */
    CacheKey key_;
    CachedResult result_;
    enum class ResultType : u8 {
      kNewUnset,
      kNewSet,
      kExisting,
    };
    ResultType result_type_ = ResultType::kNewUnset;
    bool committed_ = false;
  };

  std::deque<CacheEntry> cache_entry_pool_;

  ScopeGuard write_listener_;
  bool write_listener_registered_ = false;

  std::mutex cache_mutex_;
  // Modified by both the processor and the invalidation callback.
  std::unordered_map<CacheKey, size_t, CacheKey::Hasher> cache_map_;
  /**
   * The conversion runs with the lock released since it may take long. If the region is
   * invalidated during the conversion, the entry is not added to the cache. Modified by the
   * processor, read by the invalidation callback.
   */
  u32 cache_pending_base_ = 0;
  /**
   * 0 outside a cache transaction, while the transaction has an existing entry, or after a write
   * overlapped it.
   */
  u32 cache_pending_size_bytes_ = 0;
  // Modified by both the processor and the invalidation callback.
  size_t cache_bucket_free_first_entry_ = SIZE_MAX;
  // Modified by both the processor and the invalidation callback.
  u64 cache_buckets_non_empty_l1_[(kCacheBucketCount + 63) / 64] = {};
  /**
   * For faster memory invalidation, whether any bit is set in each cache_buckets_non_empty_l1_.
   * Modified by both the processor and the invalidation callback.
   */
  u64 cache_buckets_non_empty_l2_[(kCacheBucketCount + (64 * 64 - 1)) / (64 * 64)] = {};
  /**
   * Updates the L2 bit of a bucket group. Requires cache_mutex_ to be held.
   *
   * @param bucket_index_div_64 The bucket index divided by 64.
   */
  void UpdateCacheBucketsNonEmptyL2(
      u32 bucket_index_div_64, [[maybe_unused]] const std::lock_guard<std::mutex>& cache_lock) {
    u64& cache_buckets_non_empty_l2_ref = cache_buckets_non_empty_l2_[bucket_index_div_64 >> 6];
    u64 cache_buckets_non_empty_l2_bit = static_cast<u64>(1) << (bucket_index_div_64 & 63);
    if (cache_buckets_non_empty_l1_[bucket_index_div_64]) {
      cache_buckets_non_empty_l2_ref |= cache_buckets_non_empty_l2_bit;
    } else {
      cache_buckets_non_empty_l2_ref &= ~cache_buckets_non_empty_l2_bit;
    }
  }
  /**
   * cache_buckets_non_empty_l1_, kept in sync with cache_buckets_non_empty_l2_, indicates whether
   * each entry is non empty, for faster clearing, as there is no special index here for an empty
   * entry. Huge, so it is the last in the class. Modified by both the processor and the
   * invalidation callback.
   */
  size_t cache_bucket_first_entries_[kCacheBucketCount];
};

}  // namespace rex::gpu
