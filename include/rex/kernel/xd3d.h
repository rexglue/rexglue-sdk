/**
 * @file        kernel/xd3d.h
 * @brief       The XD3D device of a title and its managers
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
#include <memory>
#include <cstddef>
#include <type_traits>

#include <rex/assert.h>
#include <rex/guest.h>
#include <rex/kernel/shim.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/ppc/call.h>
#include <rex/ppc/hook.h>
#include <rex/result.h>
#include <rex/title.h>
#include <rex/types.h>
#include <rex/utility.h>

namespace rex::gpu {
class IGraphicsSystemImpl;
}  // namespace rex::gpu

namespace rex::ppc {
struct PPCImage;
}  // namespace rex::ppc

namespace rex::xenos {
class ShaderCache;
}  // namespace rex::xenos

namespace rex::kernel {
class GuestMemory;
}  // namespace rex::kernel

namespace rex::kernel::xd3d {

using memory::MappedPtr;

class DeviceBase;

/** An entry of the shim registry, written as the name of the function. */
struct FunctionID {
  u16 index;

  constexpr explicit FunctionID(size_t entry) : index(static_cast<u16>(entry)) {}
  /** An unknown name is a compile error. */
  consteval FunctionID(const char* name) : index(static_cast<u16>(shim::detail::IndexOf(name))) {}
  constexpr bool operator==(const FunctionID&) const = default;
};

#define REX_DETAIL_XD3D_ENUMERATOR(NAME) k##NAME,
enum class RenderStateType : u8 {
  REX_DETAIL_XD3D_RENDER_STATES(REX_DETAIL_XD3D_ENUMERATOR) kCount
};
enum class SamplerStateType : u8 {
  REX_DETAIL_XD3D_SAMPLER_STATES(REX_DETAIL_XD3D_ENUMERATOR) kCount
};
#undef REX_DETAIL_XD3D_ENUMERATOR

inline constexpr u32 kTextureCount = 26;
inline constexpr u32 kStreamCount = 16;
inline constexpr u32 kRenderTargetCount = 4;
inline constexpr u32 kClipPlaneCount = 6;

/** Header of every resource. */
struct ResourceHeader {
  be_u32 common;
  be_u32 reference_count;
  be_u32 fence;
  be_u32 read_fence;
  be_u32 identifier;
  be_u32 base_flush;
};
REX_STATIC_ASSERT_SIZE(ResourceHeader, 0x18);

struct TextureHeader {
  ResourceHeader resource;
  be_u32 mip_flush;
  be_u32 fetch[6]; /**< A texture fetch constant. */
};
REX_STATIC_ASSERT_SIZE(TextureHeader, 0x34);

struct SurfaceHeader {
  ResourceHeader resource;
  be_u32 surface_info; /**< The texture for a surface of a texture level. */
  be_u32 depth_info;   /**< The level in bits 28 to 31 and the array index in bits 22 to 27. */
  be_u32 hi_control;
  be_u32 size_bits; /**< Width minus 1 in bits 18 to 31, height minus 1 in bits 3 to 17. */
  be_u32 format;
  be_u32 size;
};
REX_STATIC_ASSERT_SIZE(SurfaceHeader, 0x30);

/** A batch of occlusion queries. Slots of sample counts follow each other in its memory. */
struct OcclusionQueryBatchHeader {
  ResourceHeader resource;
  be_u32 slot_count;
  be_u32 tile_count;
  be_u32 slot_size; /**< An OcclusionQueryCounts for each tile. */
  be_u32 issued_count;
  be_u32 counts;
  be_u32 uncached_counts; /**< The address that the title reads. */
  be_u32 device;
  be_u32 next_slot;
};
REX_STATIC_ASSERT_SIZE(OcclusionQueryBatchHeader, 0x38);

/** The running totals that the GPU writes for a slot, in little endian order. */
struct OcclusionQueryCounts {
  u32 total[2];
  u32 depth_failed[2];
  u32 passed[2];
  u32 stencil_failed[2];
};
REX_STATIC_ASSERT_SIZE(OcclusionQueryCounts, 0x20);

/** A vertex or index buffer. */
struct BufferHeader {
  ResourceHeader resource;
  be_u32 address;
  be_u32 size;
};
REX_STATIC_ASSERT_SIZE(BufferHeader, 0x20);

struct Viewport {
  be_u32 x;
  be_u32 y;
  be_u32 width;
  be_u32 height;
  be_f32 min_z;
  be_f32 max_z;
};
REX_STATIC_ASSERT_SIZE(Viewport, 0x18);

struct Rect {
  be_i32 left;
  be_i32 top;
  be_i32 right;
  be_i32 bottom;
};
REX_STATIC_ASSERT_SIZE(Rect, 0x10);

struct Point {
  be_i32 x;
  be_i32 y;
};
REX_STATIC_ASSERT_SIZE(Point, 0x08);

struct Box {
  be_u32 left;
  be_u32 top;
  be_u32 right;
  be_u32 bottom;
  be_u32 front;
  be_u32 back;
};
REX_STATIC_ASSERT_SIZE(Box, 0x18);

struct LockedRect {
  be_i32 pitch;
  be_u32 bits;
};
REX_STATIC_ASSERT_SIZE(LockedRect, 0x08);

struct LockedBox {
  be_i32 row_pitch;
  be_i32 slice_pitch;
  be_u32 bits;
};
REX_STATIC_ASSERT_SIZE(LockedBox, 0x0C);

struct SurfaceDesc {
  be_u32 format;
  be_u32 type;
  be_u32 usage;
  be_u32 pool;
  be_u32 multisample_type;
  be_u32 multisample_quality;
  be_u32 width;
  be_u32 height;
};
REX_STATIC_ASSERT_SIZE(SurfaceDesc, 0x20);

struct VolumeDesc {
  be_u32 format;
  be_u32 type;
  be_u32 usage;
  be_u32 pool;
  be_u32 width;
  be_u32 height;
  be_u32 depth;
};
REX_STATIC_ASSERT_SIZE(VolumeDesc, 0x1C);

struct VertexElement {
  be_u16 stream; /**< 0xFF ends the array. */
  be_u16 offset;
  be_u32 type;
  u8 method;
  u8 usage;
  u8 usage_index;
  u8 padding;
};
REX_STATIC_ASSERT_SIZE(VertexElement, 0x0C);

struct PresentParameters {
  be_u32 back_buffer_width;
  be_u32 back_buffer_height;
  be_u32 back_buffer_format;
  be_u32 back_buffer_count;
  be_u32 multisample_type;
  be_u32 multisample_quality;
  be_u32 swap_effect;
  be_u32 device_window;
  be_u32 windowed;
  be_u32 auto_depth_stencil;
  be_u32 auto_depth_stencil_format;
  be_u32 flags;
  be_u32 refresh_rate; /**< In Hz, 0 for the rate of the video mode. */
  be_u32 presentation_interval;
  be_u32 no_auto_back_buffer;
  be_u32 no_auto_front_buffer;
  be_u32 front_buffer_format;
  be_u32 front_buffer_color_space;
  be_u32 ring_buffer[6];
  be_u32 scaler[7];
};
REX_STATIC_ASSERT_SIZE(PresentParameters, 0x7C);
static_assert(offsetof(PresentParameters, refresh_rate) == 0x30);
static_assert(offsetof(PresentParameters, presentation_interval) == 0x34);

/** The shader and fetch constants inside the device structure of the title. */
struct DeviceConstants {
  be_u32 texture_fetch[kTextureCount][6];
  be_u32 vertex_fetch[18][2]; /**< Stream s is at index 17 - s. */
  be_f32 vertex_floats[256][4];
  be_f32 pixel_floats[256][4];
  be_u32 vertex_bools[4];
  be_u32 pixel_bools[4];
  be_u32 vertex_loops[16];
  be_u32 pixel_loops[16];
};
REX_STATIC_ASSERT_SIZE(DeviceConstants, 0x23A0);
static_assert(offsetof(DeviceConstants, vertex_fetch) == 0x270);
static_assert(offsetof(DeviceConstants, vertex_floats) == 0x300);
static_assert(offsetof(DeviceConstants, pixel_floats) == 0x1300);
static_assert(offsetof(DeviceConstants, vertex_bools) == 0x2300);
static_assert(offsetof(DeviceConstants, pixel_bools) == 0x2310);
static_assert(offsetof(DeviceConstants, vertex_loops) == 0x2320);
static_assert(offsetof(DeviceConstants, pixel_loops) == 0x2360);

/** The register copies inside the device structure of the title. */
struct DeviceRegisters {
  be_u32 surface_info;
  be_u32 color0_info;
  be_u32 depth_info;
  be_u32 color1_info;
  be_u32 color2_info;
  be_u32 color3_info;
  be_u32 reserved0[8];
  be_u32 screen_scissor_top_left;
  be_u32 screen_scissor_bottom_right;
  be_u32 window_offset;
  be_u32 window_scissor_top_left;
  be_u32 window_scissor_bottom_right;
  be_u32 max_vertex_index;
  be_u32 min_vertex_index;
  be_u32 index_offset;
  be_u32 primitive_reset_index;
  be_u32 color_mask; /**< 4 bits for each target. */
  be_f32 blend_factor[4];
  be_u32 reserved1[3];
  be_u32 stencil_ref_mask_back;
  be_u32 stencil_ref_mask;
  be_f32 alpha_ref;
  be_f32 viewport_transform[6];
  be_u32 program_control;
  be_u32 context_misc;
  be_u32 interpolator_control;
  be_u32 reserved2[2];
  be_u32 depth_control;
  be_u32 blend_control0;
  be_u32 color_control;
  be_u32 hi_z_control;
  be_u32 clip_control;
  be_u32 mode_control;
  be_u32 vertex_transform_control;
  be_u32 reserved3;
  be_u32 edram_mode_control;
  be_u32 blend_control1;
  be_u32 blend_control2;
  be_u32 blend_control3;
  be_u32 point_size;
  be_u32 point_size_range;
  be_u32 line_control;
  be_u32 reserved4[18];
  be_u32 scan_line_control;
  be_u32 multisample_config;
  be_u32 vertex_control;
  be_u32 reserved5[15];
  be_u32 multisample_mask;
  be_u32 reserved6[5];
  be_u32 copy_control;
  be_u32 reserved7[4];
  be_u32 depth_clear;
  be_u32 color_clear;
  be_u32 reserved8[7];
  be_f32 polygon_offset_front_scale;
  be_f32 polygon_offset_front_offset;
  be_f32 polygon_offset_back_scale;
  be_f32 polygon_offset_back_offset;
  be_f32 point_radius_x;
  be_f32 point_radius_y;
  be_f32 point_constant_size;
  be_f32 point_cull_radius;
};
REX_STATIC_ASSERT_SIZE(DeviceRegisters, 0x1F0);
static_assert(offsetof(DeviceRegisters, surface_info) == 0x0);
static_assert(offsetof(DeviceRegisters, screen_scissor_top_left) == 0x38);
static_assert(offsetof(DeviceRegisters, max_vertex_index) == 0x4C);
static_assert(offsetof(DeviceRegisters, color_mask) == 0x5C);
static_assert(offsetof(DeviceRegisters, stencil_ref_mask_back) == 0x7C);
static_assert(offsetof(DeviceRegisters, program_control) == 0xA0);
static_assert(offsetof(DeviceRegisters, depth_control) == 0xB4);
static_assert(offsetof(DeviceRegisters, vertex_transform_control) == 0xCC);
static_assert(offsetof(DeviceRegisters, edram_mode_control) == 0xD4);
static_assert(offsetof(DeviceRegisters, point_size) == 0xE4);
static_assert(offsetof(DeviceRegisters, scan_line_control) == 0x138);
static_assert(offsetof(DeviceRegisters, vertex_control) == 0x140);
static_assert(offsetof(DeviceRegisters, multisample_mask) == 0x180);
static_assert(offsetof(DeviceRegisters, copy_control) == 0x198);
static_assert(offsetof(DeviceRegisters, depth_clear) == 0x1AC);
static_assert(offsetof(DeviceRegisters, polygon_offset_front_scale) == 0x1D0);
static_assert(offsetof(DeviceRegisters, point_cull_radius) == 0x1EC);

inline constexpr u32 kNoOffset = 0xFFFFFFFF;

/** Offsets of the public areas in the device structure of the title. */
struct DeviceLayout {
  u32 constants_offset = kNoOffset;
  u32 registers_offset = kNoOffset;
  u32 dirty_masks_offset = kNoOffset; /**< Five u64 values. */
  u32 ring_buffer_offset = kNoOffset; /**< Write position, limit and guarantee. */
};

/** What the runtime gives a device when a title launches. */
struct TitleLaunchInfo {
  GuestMemory& memory;
  const ppc::PPCImage* image; /**< Null for a runtime without recompiled code. */
  gpu::IGraphicsSystemImpl* graphics;
  VideoMode video_mode;
};

/** Base class of the managers of a device. */
class REX_KERNEL_API ManagerBase : public NonCopyable {
 public:
  explicit ManagerBase(DeviceBase& device) : device_(device) {}
  virtual ~ManagerBase();

  DeviceBase& GetDevice() const { return device_; }

  /** Called before the title runs. */
  [[nodiscard]] virtual Result<void> OnAttachTitle();
  /** Called after the title threads ended. It can be called without OnAttachTitle. */
  virtual void OnDetachTitle();

 private:
  DeviceBase& device_;
};

/** Render states, sampler states, render targets and the bound shaders, textures and buffers. */
class REX_KERNEL_API StateManagerBase : public ManagerBase {
 public:
  using ManagerBase::ManagerBase;

  virtual u32 GetRenderState(RenderStateType state);
  virtual void SetRenderState(RenderStateType state, u32 value);
  virtual u32 GetSamplerState(u32 sampler, SamplerStateType state);
  virtual void SetSamplerState(u32 sampler, SamplerStateType state, u32 value);
  virtual void ResetAllState(u32 argument);
  virtual void SetSurfaceInfo(u32 argument);

  virtual void SetViewport(MappedPtr<const Viewport> viewport);
  virtual void GetViewport(MappedPtr<Viewport> viewport);
  virtual void SetScissorRect(MappedPtr<const Rect> rect);
  virtual void GetScissorRect(MappedPtr<Rect> rect);
  /** Sets a user clip plane from its four coefficients in clip space. */
  virtual void SetClipPlane(u32 index, MappedPtr<const be_f32> plane);
  virtual void GetClipPlane(u32 index, MappedPtr<be_f32> plane);

  virtual void SetRenderTarget(u32 index, u32 surface);
  /** Returns the surface with one more reference. */
  virtual u32 GetRenderTarget(u32 index);
  virtual void SetDepthStencilSurface(u32 surface);
  /** Returns the surface with one more reference. */
  virtual u32 GetDepthStencilSurface();

  virtual void SetVertexShader(u32 shader);
  /** Writes the address of the vertex shader, with one more reference, to shader. */
  virtual void GetVertexShader(MappedPtr<be_u32> shader);
  virtual void SetPixelShader(u32 shader);
  /** Writes the address of the pixel shader, with one more reference, to shader. */
  virtual void GetPixelShader(MappedPtr<be_u32> shader);
  virtual void SetVertexDeclaration(u32 declaration);
  virtual u32 GetVertexDeclaration();

  virtual void SetTexture(u32 sampler, u32 texture, u64 pending);
  virtual u32 GetTexture(u32 sampler);
  virtual void SetStreamSource(u32 stream, u32 buffer, u32 offset, u32 stride, u64 pending);
  virtual u32 GetStreamSource(u32 stream, MappedPtr<be_u32> offset, MappedPtr<be_u32> stride);
  virtual void SetIndices(u32 buffer);
  virtual u32 GetIndices();
  /** Unbinds the textures, buffers, shaders, vertex declaration and targets. */
  virtual void UnsetAll();
};

/** Clears and draws. */
class REX_KERNEL_API DrawManagerBase : public ManagerBase {
 public:
  using ManagerBase::ManagerBase;

  virtual i32 Clear(u32 rect_count, MappedPtr<const Rect> rects, u32 flags, u32 color, f64 z,
                    u32 stencil, u32 edram_clear);
  /**
   * Clears the targets to a color of 4 floats.
   *
   * @param flags The targets, as for Clear.
   * @param rect The area to clear, null for the whole target.
   * @param color Red, green, blue and alpha.
   */
  virtual void ClearF(u32 flags, MappedPtr<const Rect> rect, MappedPtr<const be_f32> color, f64 z,
                      u32 stencil);
  virtual i32 DrawVertices(u32 primitive_type, u32 start_vertex, u32 vertex_count);
  virtual i32 DrawIndexedVertices(u32 primitive_type, i32 base_vertex, u32 start_index,
                                  u32 index_count);
  virtual i32 DrawVerticesUP(u32 primitive_type, u32 vertex_count, u32 data, u32 stride);
  /**
   * Draws indexed vertices from guest memory.
   *
   * @param first_vertex The first vertex that the indices use.
   * @param vertex_count The number of vertices from there.
   * @param index_data The address of the indices, which count from the start of `vertex_data`.
   * @param index_format The format of the indices, as for CreateIndexBuffer.
   * @return An HRESULT.
   */
  virtual i32 DrawIndexedVerticesUP(u32 primitive_type, u32 first_vertex, u32 vertex_count,
                                    u32 index_count, u32 index_data, u32 index_format,
                                    u32 vertex_data, u32 stride);
  /** Returns guest memory for the vertices, 0 on failure. */
  virtual u32 BeginVertices(u32 primitive_type, u32 vertex_count, u32 stride);
  virtual i32 EndVertices();
  /**
   * Returns guest memory for the indices and the vertices of one indexed draw.
   *
   * @param base_vertex Added to each index.
   * @param index_format The format of the indices, as for CreateIndexBuffer.
   * @param index_data Receives the address of the indices, 0 on failure.
   * @param vertex_data Receives the address of the vertices, 0 on failure.
   * @return An HRESULT.
   */
  virtual i32 BeginIndexedVertices(u32 primitive_type, i32 base_vertex, u32 vertex_count,
                                   u32 index_count, u32 index_format, u32 stride,
                                   MappedPtr<be_u32> index_data, MappedPtr<be_u32> vertex_data);
  /** Draws what was written to the memory of BeginIndexedVertices. */
  virtual void EndIndexedVertices();
  virtual i32 BeginTiling(u32 flags, u32 count, MappedPtr<const Rect> rects,
                          MappedPtr<const be_f32> clear_color, f64 clear_z, u32 clear_stencil);
  virtual i32 EndTiling(u32 resolve_flags, MappedPtr<const Rect> rects, u32 texture,
                        MappedPtr<const be_f32> clear_color, f64 clear_z, u32 clear_stencil,
                        u32 parameters);
  virtual void BeginZPass(u32 flags);
  /** @return An HRESULT. */
  virtual i32 EndZPass();
};

/** Textures and surfaces. */
class REX_KERNEL_API TextureManagerBase : public ManagerBase {
 public:
  using ManagerBase::ManagerBase;

  virtual u32 CreateTexture(u32 width, u32 height, u32 depth, u32 levels, u32 usage, u32 format,
                            u32 pool, u32 type);
  virtual u32 CreateSurface(u32 width, u32 height, u32 format, u32 multisample, u32 parameters);
  virtual void SetTextureHeader(u32 type, u32 width, u32 height, u32 depth, u32 levels, u32 usage,
                                u32 format, u32 mip_packing, u32 argument8, u32 argument9,
                                u32 argument10, u32 header, u32 base_size, u32 mip_size);
  /** Returns the size of a surface in EDRAM tiles of 5120 bytes. */
  virtual u32 GetSurfaceSize(u32 width, u32 height, u32 format, u32 multisample);
  virtual void LockSurface(u32 surface, MappedPtr<LockedRect> locked, MappedPtr<const Rect> rect,
                           u32 flags);
  virtual void LockRect(u32 texture, u32 level, MappedPtr<LockedRect> locked,
                        MappedPtr<const Rect> rect, u32 flags);
  virtual void LockBox(u32 texture, u32 level, MappedPtr<LockedBox> locked,
                       MappedPtr<const Box> box, u32 flags);
  virtual u32 GetSurfaceLevel(u32 texture, u32 level);
  virtual void GetSurfaceDesc(u32 surface, MappedPtr<SurfaceDesc> info);
  virtual void GetLevelDesc(u32 texture, u32 level, MappedPtr<SurfaceDesc> info);
  virtual void GetVolumeLevelDesc(u32 texture, u32 level, MappedPtr<VolumeDesc> info);
  virtual i32 Resolve(u32 flags, MappedPtr<const Rect> source, u32 texture,
                      MappedPtr<const Point> destination, u32 level, u32 slice,
                      MappedPtr<const be_f32> clear_color, f64 clear_z, u32 clear_stencil,
                      u32 parameters);
  virtual i32 CreateTextureFromFile(u32 data, u32 size, u32 width, u32 height, u32 levels,
                                    u32 usage, u32 format, u32 pool, u32 filter, u32 mip_filter,
                                    u32 color_key, u32 source_info, u32 palette,
                                    MappedPtr<be_u32> texture);
  virtual i32 CreateCubeTextureFromFile(u32 data, u32 size, u32 edge, u32 levels, u32 usage,
                                        u32 format, u32 pool, u32 filter, u32 mip_filter,
                                        u32 color_key, u32 source_info, u32 palette,
                                        MappedPtr<be_u32> texture);
  virtual i32 FillTexture(u32 texture, u32 callback, u32 data);
};

/** Vertex and index buffers. */
class REX_KERNEL_API BufferManagerBase : public ManagerBase {
 public:
  using ManagerBase::ManagerBase;

  virtual u32 CreateVertexBuffer(u32 size, u32 usage, u32 pool);
  virtual u32 CreateIndexBuffer(u32 size, u32 usage, u32 format, u32 pool);
  /** Returns the guest address of the data. */
  virtual u32 LockVertexBuffer(u32 buffer, u32 offset, u32 size, u32 flags);
  virtual u32 LockIndexBuffer(u32 buffer, u32 offset, u32 size, u32 flags);
  virtual void UnlockVertexBuffer(u32 buffer);
  virtual void UnlockIndexBuffer(u32 buffer);
  virtual void OffsetResourceAddress(u32 resource, u32 base_address);
};

/** Shaders and vertex declarations. */
class REX_KERNEL_API ShaderManagerBase : public ManagerBase {
 public:
  using ManagerBase::ManagerBase;

  virtual u32 CreateVertexShader(u32 function);
  virtual u32 CreatePixelShader(u32 function);
  /**
   * Fills the header of a vertex shader that the title loaded in 2 parts.
   *
   * @param shader The address of the header and the data that follows it.
   * @param physical_address The address of the microcode.
   */
  virtual void RegisterVertexShader(u32 shader, u32 physical_address);
  /** Like RegisterVertexShader, for a pixel shader. */
  virtual void RegisterPixelShader(u32 shader, u32 physical_address);
  virtual u32 CreateVertexDeclaration(MappedPtr<const VertexElement> elements);
  virtual void SetShaderGPRAllocation(u32 flags, u32 vertex_count, u32 pixel_count);
};

/** Queries. */
class REX_KERNEL_API QueryManagerBase : public ManagerBase {
 public:
  using ManagerBase::ManagerBase;

  /** @param flags 1 ends the query, 2 begins it. */
  virtual i32 Issue(u32 query, u32 flags);
  virtual i32 GetData(u32 query, u32 data, u32 size, u32 flags);
  /** Ends the draws of one slot of a batch and begins those of the next. */
  virtual void IssueBatch(u32 batch);
  /**
   * Waits for the sample counts of the issued slots, which the title then reads. With the XD3D
   * renderer, the total count of a slot includes failed samples only of draws that write to no
   * target.
   */
  virtual void LockBatch(u32 batch);
  virtual void SetScreenExtentMode(u32 mode);
};

/** Swaps and vertical blanks. */
class REX_KERNEL_API PresentManagerBase : public ManagerBase {
 public:
  using ManagerBase::ManagerBase;

  virtual i32 Swap(u32 texture, u32 scaler);
  virtual void Present();
  virtual void SynchronizeToPresentationInterval();
  virtual void SetVerticalBlankCallback(u32 callback);
  virtual void InsertCallback(u32 type, u32 callback, u32 context);
  virtual void SetGammaRamp(u32 flags, u32 ramp);
  /**
   * Sets the gamma ramp of 128 linear segments for each color.
   *
   * @param ramp The address of the base and delta of each segment of red, green and then blue.
   */
  virtual void SetPWLGamma(u32 flags, u32 ramp);

  /**
   * Counts one vertical blank and runs the callback of the title. A driver that has the device
   * calls it from OnVBlank.
   *
   * @param interrupts Runs title code on the calling thread.
   */
  void RaiseVBlank(IGuestInterrupts& interrupts);

  /**
   * Keeps the back buffer size, the refresh rate and the interval, and gives the rate to the
   * graphics system.
   */
  void SetPresentParameters(const PresentParameters& parameters);
  /**
   * Changes the interval between two swaps.
   *
   * @param interval The value of the render state PresentInterval. With 0x80000000, the renderer of
   *                 the SDK runs the title as fast as the window shows its frames, and at one swap
   *                 for each vertical blank while the window shows none.
   */
  [[gnu::always_inline]] void SetPresentationInterval(u32 interval) {
    interval_.store(interval, std::memory_order_relaxed);
  }

  /** Returns the blanks that RaiseVBlank counted. Stays 0 while the title counts its own. */
  u32 GetVBlankCount() const { return vblank_count_.load(std::memory_order_acquire); }
  u32 GetSwapCount() const { return swap_count_.load(std::memory_order_acquire); }
  u32 GetRefreshRate() const { return refresh_rate_.load(std::memory_order_relaxed); }
  u32 GetPresentationInterval() const { return interval_.load(std::memory_order_relaxed); }
  /**
   * Returns the size of the back buffer the title requested, 0 when it requested none. Any thread.
   */
  u32 GetBackBufferWidth() const { return back_buffer_width_.load(std::memory_order_relaxed); }
  u32 GetBackBufferHeight() const { return back_buffer_height_.load(std::memory_order_relaxed); }

  Result<void> OnAttachTitle() override;
  void OnDetachTitle() override;

 protected:
  /** Counts one swap of the title. */
  void CountSwap() { swap_count_.fetch_add(1, std::memory_order_acq_rel); }
  /** Blocks a title thread until the count reaches the value. The count wraps. */
  void WaitForVBlank(u32 count) const;
  /** Returns the vertical blanks between two swaps that the title requested, 0 for no wait. */
  u32 GetVBlanksPerSwap() const;

 private:
  std::atomic<u32> vblank_count_{0};
  std::atomic<u32> swap_count_{0};
  std::atomic<u32> refresh_rate_{0};
  std::atomic<u32> interval_{0};
  std::atomic<u32> back_buffer_width_{0};
  std::atomic<u32> back_buffer_height_{0};
  std::atomic<u32> callback_{0};
  std::atomic<bool> callback_failed_{false};
  u32 callback_data_ = 0;
};

/**
 * The XD3D device of a title. The shims of the group xd3d call the managers of the running
 * device. The base implementation calls the functions of the title. A project derives this
 * class or a manager, sets the manager in its constructor and provides the device from its
 * module. Functions of the title can only be called from a thread with title state.
 *
 * An override of a function that returns a manager must return the same manager while a title is
 * loaded.
 */
class REX_KERNEL_API DeviceBase : public IInterface {
 public:
  static constexpr InterfaceType kInterface{::rex::detail::kTypeName<DeviceBase>, 1};

  DeviceBase();
  virtual ~DeviceBase();

  [[gnu::always_inline]] virtual StateManagerBase& GetStateManager() const { return *state_; }
  [[gnu::always_inline]] virtual DrawManagerBase& GetDrawManager() const { return *draw_; }
  [[gnu::always_inline]] virtual TextureManagerBase& GetTextureManager() const { return *texture_; }
  [[gnu::always_inline]] virtual BufferManagerBase& GetBufferManager() const { return *buffer_; }
  [[gnu::always_inline]] virtual ShaderManagerBase& GetShaderManager() const { return *shader_; }
  [[gnu::always_inline]] virtual QueryManagerBase& GetQueryManager() const { return *query_; }
  [[gnu::always_inline]] virtual PresentManagerBase& GetPresentManager() const { return *present_; }

  virtual i32 CreateDevice(u32 adapter, u32 type, u32 window, u32 flags,
                           MappedPtr<const PresentParameters> parameters, MappedPtr<be_u32> device);
  virtual i32 InitializeHardwareDevice(MappedPtr<const PresentParameters> parameters);
  virtual void UninitializeDevice();
  virtual i32 Reset(MappedPtr<const PresentParameters> parameters);
  virtual void AcquireThreadOwnership();
  virtual void ReleaseThreadOwnership();
  /** Returns the new reference count of the device. */
  virtual u32 AddReference();
  /**
   * Returns the new reference count of the device. The release of the last reference uninitializes
   * the device.
   */
  virtual u32 ReleaseReference();
  virtual void BlockUntilIdle();
  /** Returns a new fence behind the commands of the calls before it. */
  virtual u32 InsertFence();
  /** Blocks until the GPU passed the fence. */
  virtual void WaitForFence(u32 fence);
  /** Returns 1 while the GPU has not passed the fence, else 0. */
  virtual u32 IsFencePending(u32 fence);

  /** @return An HRESULT. */
  virtual i32 SetRingBufferParameters(u32 parameters);
  virtual u32 AllocateRingBuffer(u32 argument1, u32 argument2, u32 argument3);
  virtual u32 KickOff();
  virtual u32 AddCallsToPrimaryBuffer(u32 argument1, u32 argument2);
  virtual u32 BlockOnFence(u32 fence, u32 argument2, u32 argument3, u32 argument4);
  virtual void BlockOnSecondaryPosition(u32 argument1, u32 argument2);
  /** @param blocker The address of the blocker object, not of the device. */
  virtual u32 CheckBlocker(u32 blocker);

  /** Returns the new reference count. */
  virtual u32 AddResourceReference(u32 resource);
  virtual u32 ReleaseResource(u32 resource);
  virtual void DestroyResource(u32 resource);
  virtual void UnlockDeviceResource(u32 resource, u32 base_address, u32 mips);
  virtual u32 GetResourceType(u32 resource);

  /** Returns the address of the device structure of the title, 0 before the first call. */
  [[gnu::always_inline]] u32 GetDeviceAddress() const {
    return device_address_.load(std::memory_order_relaxed);
  }
  /** Called by the shims with the device argument. */
  void SetDeviceAddress(u32 address) { device_address_.store(address, std::memory_order_relaxed); }

  const DeviceLayout& GetLayout() const { return layout_; }
  /** Returns null when the offset is unknown or the title has no device. */
  [[gnu::always_inline]] DeviceConstants* GetConstants() const {
    return TranslateDeviceMember<DeviceConstants>(layout_.constants_offset);
  }
  [[gnu::always_inline]] DeviceRegisters* GetRegisters() const {
    return TranslateDeviceMember<DeviceRegisters>(layout_.registers_offset);
  }
  /**
   * Returns the masks of the changed float constants, the vertex shader first and the pixel shader
   * second. Bit 63 - n covers the constants from 4n to 4n + 3. Set the bit of each float constant
   * that you write through GetConstants.
   */
  [[gnu::always_inline]] be_u64* GetDirtyMasks() const {
    return TranslateDeviceMember<be_u64>(layout_.dirty_masks_offset);
  }

  /** Returns the generated shaders of the project, null without a [shaders] section. */
  const xenos::ShaderCache* GetShaderCache() const { return shader_cache_; }
  [[gnu::always_inline]] GuestMemory& GetMemory() const {
    REX_ASSERT(memory_ != nullptr,
               "GetMemory of the XD3D device was called while no title is loaded");
    return *memory_;
  }
  gpu::IGraphicsSystemImpl* GetGraphicsControl() const { return graphics_; }
  const VideoMode& GetVideoMode() const { return video_mode_; }

  /** True when the project lists the address of the function. */
  [[gnu::always_inline]] bool HasOriginal(FunctionID function) const {
    return originals_[function.index] != nullptr;
  }

  /** True when the project states that the title does not contain the function. */
  [[gnu::always_inline]] bool IsMissingFromTitle(FunctionID function) const {
    return missing_from_title_[function.index];
  }

  /**
   * Runs the function of the title. The first argument is the device address for a function that
   * takes the device. A function that the project does not list, and a call on a thread without
   * title state, log an error once and return a zero value.
   */
  template <typename R, typename... Args>
  R CallOriginal(FunctionID function, Args... arguments);

  /** Called by the runtime before the title runs. */
  [[nodiscard]] Result<void> AttachTitle(const TitleLaunchInfo& title);
  /** Called by the runtime after the title threads ended. */
  void DetachTitle();

 protected:
  void SetStateManager(std::unique_ptr<StateManagerBase> manager);
  void SetDrawManager(std::unique_ptr<DrawManagerBase> manager);
  void SetTextureManager(std::unique_ptr<TextureManagerBase> manager);
  void SetBufferManager(std::unique_ptr<BufferManagerBase> manager);
  void SetShaderManager(std::unique_ptr<ShaderManagerBase> manager);
  void SetQueryManager(std::unique_ptr<QueryManagerBase> manager);
  void SetPresentManager(std::unique_ptr<PresentManagerBase> manager);

  /** Called by AttachTitle before the managers. */
  [[nodiscard]] virtual Result<void> OnAttachTitle();
  /** Called by DetachTitle after the managers. */
  virtual void OnDetachTitle();

  /**
   * Runs the setup functions of the title on ring memory that nothing reads, for a device that
   * writes no ring. RewindRing gives the same memory to the title afterwards.
   */
  [[nodiscard]] Result<void> InitializeWithoutRing(MappedPtr<const PresentParameters> parameters);
  /**
   * Sets the command ring of the title to the start of memory that nothing reads, for functions of
   * the title that write commands and have no shim.
   *
   * @return The start of the memory, 0 before InitializeWithoutRing.
   */
  u32 RewindRing();

  /**
   * Stores the device address in the kernel variable that the title reads.
   *
   * @param address The address of the device structure, 0 after the title freed it.
   * @return Success, or an error on a thread that is not a title thread.
   */
  [[nodiscard]] Result<void> SetGlobalDevice(u32 address) const;

 private:
  friend struct ShimAccess;

  DeviceBase& GetDevice() { return *this; }
  template <typename T>
  T* TranslateDeviceMember(u32 offset) const {
    const u32 device = GetDeviceAddress();
    if (membase_.GetBase() == nullptr || device == 0 || offset == kNoOffset) {
      return nullptr;
    }
    return membase_.TranslateVirtual<T*>(device + offset);
  }
  [[nodiscard]] Result<void> ReadTitleImage(const ppc::PPCImage& image);
  [[nodiscard]] std::array<ManagerBase*, 7> GetAttachOrder() const;
  static ppc::detail::DetourFrame* FindShimFrame(FunctionID function);
  void ReportMissingOriginal(FunctionID function);
  void ReportNoTitleThread(FunctionID function);

  std::unique_ptr<StateManagerBase> state_;
  std::unique_ptr<DrawManagerBase> draw_;
  std::unique_ptr<TextureManagerBase> texture_;
  std::unique_ptr<BufferManagerBase> buffer_;
  std::unique_ptr<ShaderManagerBase> shader_;
  std::unique_ptr<QueryManagerBase> query_;
  std::unique_ptr<PresentManagerBase> present_;
  // What the getters return, for the shims. Null while no title is loaded.
  std::atomic<StateManagerBase*> attached_state_{nullptr};
  std::atomic<DrawManagerBase*> attached_draw_{nullptr};
  std::atomic<TextureManagerBase*> attached_texture_{nullptr};
  std::atomic<BufferManagerBase*> attached_buffer_{nullptr};
  std::atomic<ShaderManagerBase*> attached_shader_{nullptr};
  std::atomic<QueryManagerBase*> attached_query_{nullptr};
  std::atomic<PresentManagerBase*> attached_present_{nullptr};
  std::array<PPCFunc*, shim::kRegistry.size()> originals_{};
  std::array<std::atomic<bool>, shim::kRegistry.size()> reported_{};
  std::array<bool, shim::kRegistry.size()> missing_from_title_{};
  std::atomic<u32> device_address_{0};
  DeviceLayout layout_;
  std::atomic<u32> unread_ring_{0};
  GuestMemory* memory_ = nullptr;
  rex::memory::GuestMembase membase_;
  gpu::IGraphicsSystemImpl* graphics_ = nullptr;
  const xenos::ShaderCache* shader_cache_ = nullptr;
  VideoMode video_mode_{};
};

template <typename R, typename... Args>
R DeviceBase::CallOriginal(FunctionID function, Args... arguments) {
  PPCFunc* original = originals_[function.index];
  if (original == nullptr) {
    ReportMissingOriginal(function);
    if constexpr (std::is_void_v<R>) {
      return;
    } else {
      return R{};
    }
  }
  if (ppc::detail::DetourFrame* frame = FindShimFrame(function)) {
    return ppc::detail::CallOriginal<R>(*frame, *original, arguments...);
  }
  if (ppc::GetBoundContext().ctx == nullptr) {
    ReportNoTitleThread(function);
    if constexpr (std::is_void_v<R>) {
      return;
    } else {
      return R{};
    }
  }
  return ppc::HostToGuestCall<R>(original, arguments...);
}

/** Returns the device of the loaded title, null without a title. */
REX_KERNEL_API DeviceBase* GetTitleDevice();

}  // namespace rex::kernel::xd3d

/** The XD3D device of the loaded title. */
#define REX_XD3D_DEVICE() ::rex::kernel::xd3d::GetTitleDevice()
