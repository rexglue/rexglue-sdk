/**
 * @file        rex/gpu/xd3d.h
 * @brief       The device of the XD3D renderer and its managers
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <rex/assert.h>
#include <rex/kernel/xd3d.h>
#include <rex/math.h>
#include <rex/memory/mapped_ptr.h>
#include <rex/module.h>
#include <rex/platform.h>
#include <rex/result.h>
#include <rex/setting.h>
#include <rex/types.h>
#include <rex/utility.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>

namespace rex::gpu::xd3d {

using memory::MappedPtr;

class BufferManager;
class DrawCall;
class DrawManager;
class PresentManager;
class QueryManager;
class RenderDevice;
class XD3DGraphicsDriver;
class ShaderManager;
class StateManager;
class TextureManager;

/**
 * A texture or render target of the host. The TextureManager holds it. A texture or surface of the
 * title is valid until the next swap, or until the title changes or releases it, so call
 * GetHostTexture again for each use. A texture of the project is valid until DestroyHostTexture or
 * the end of the title.
 */
class HostTexture;

enum class HostFormat : u8 {
  kUnknown,
  kR8,
  kRG8,
  kRGBA8,
  kBGRA8,
  kRGB10A2,
  kR16F,
  kRG16F,
  kRGBA16F,
  kR32F,
  kRG32F,
  kRGBA32F,
  kR16,
  kRG16,
  kRGBA16,
  kBC1,
  kBC2,
  kBC3,
  kBC4,
  kBC5,
  kD24S8,
  kD32F,
  kD32FS8,
};

enum class TextureDimension : u8 { k2D, k2DArray, k3D, kCube };

struct HostTextureInfo {
  u32 width = 0;
  u32 height = 0;
  u32 depth = 1; /**< Slices of a volume or layers of an array. A cube ignores it. */
  u32 levels = 1;
  u32 sample_count = 1;
  HostFormat format = HostFormat::kUnknown;
  TextureDimension dimension = TextureDimension::k2D;
  bool render_target = false;
  /**
   * The size that the shaders of the title read. With 0, a texture of the project has the size of
   * the title texture that it replaces in a slot. Set the size for a texture of another dimension
   * and for a texture that replaces a surface.
   */
  u32 title_width = 0;
  u32 title_height = 0;
  u32 title_sample_count = 1; /**< The samples the title requested. CreateHostTexture ignores it. */
  bool has_content = false;   /**< True after the first write. CreateHostTexture ignores it. */
  f32 scale_x = 1.0f;         /**< Host pixels for each pixel of the title. CreateHostTexture */
  f32 scale_y = 1.0f;         /**< ignores both. */
};

/** A width and a height in pixels. */
struct PixelSize {
  u32 width = 0;
  u32 height = 0;
  bool operator==(const PixelSize&) const = default;
};

/** A surface, or a texture that is a render target, as the title created it. */
struct TitleSurfaceInfo {
  bool is_texture;
  u32 address; /**< The address of the header, 0 for a surface that is being created. */
  u32 width;   /**< The size the title requested. */
  u32 height;
  xenos::TextureFormat format; /**< The format the title requested. */
  u32 sample_count;            /**< The count the title requested, 1 for a texture. */
  HostFormat host_format;      /**< The host format that matches the title format. */
  /** The first EDRAM tile of a surface, empty when the title gave none. */
  std::optional<u32> edram_base;
  i32 exponent_bias; /**< The exponent bias of a color surface, 0 when the title gave none. */
  /**
   * The surface whose resolve covers a texture, or whose partial resolve is the first write to it,
   * else null. It is the texture after that surface was released.
   */
  const HostTexture* resolve_source;
};

struct BlendState {
  bool enable;
  xenos::BlendFactor source;
  xenos::BlendFactor destination;
  xenos::BlendOp op;
  xenos::BlendFactor source_alpha;
  xenos::BlendFactor destination_alpha;
  xenos::BlendOp op_alpha;
  u8 write_mask = 0xF; /**< Red is bit 0 and alpha is bit 3. The default is all channels. */
};

struct StencilFace {
  xenos::CompareFunction function;
  xenos::StencilOp fail;
  xenos::StencilOp depth_fail;
  xenos::StencilOp pass;
};

/** The state of one draw, read from the registers of the title. */
struct DrawCallState {
  /** The viewport and scissor in host pixels. */
  struct HostViewport {
    f32 x;
    f32 y;
    f32 width;
    f32 height;
    f32 min_depth;
    f32 max_depth;
    i32 scissor_left;
    i32 scissor_top;
    i32 scissor_right;
    i32 scissor_bottom;
  };

  u64 vertex_shader_hash; /**< The hash of the bound shader. */
  u64 pixel_shader_hash;  /**< The hash of the bound shader, 0 without a pixel shader. */
  BlendState blend[kernel::xd3d::kRenderTargetCount];
  f32 blend_factor[4];
  bool depth_test;
  bool depth_write;
  xenos::CompareFunction depth_function;
  bool stencil_test;
  StencilFace stencil_front;
  StencilFace stencil_back;
  u8 stencil_read_mask;
  u8 stencil_write_mask;
  u8 stencil_reference;
  bool cull_front;
  bool cull_back;
  bool front_clockwise;
  bool wireframe;
  bool depth_clamp;     /**< True clamps the depth to the viewport range and clips nothing by it. */
  f32 depth_bias;       /**< In units of the depth range, as the register holds it. */
  f32 depth_bias_slope; /**< Times the larger scale of the depth target. */
  bool alpha_test;
  xenos::CompareFunction alpha_function;
  f32 alpha_reference;
  bool alpha_to_coverage;
  u32 clip_plane_mask; /**< Bit n enables clip_planes[n]. Planes clip no rectangles. */
  /** True removes a primitive only when all of it is outside of one plane, and cuts none. */
  bool clip_plane_cull_only;
  std::array<std::array<f32, 4>, kernel::xd3d::kClipPlaneCount> clip_planes; /**< In clip space. */
  HostViewport viewport; /**< Zero with no bound target. */
};

/** The sampler of one texture slot of a draw. */
struct SamplerState {
  xenos::ClampMode clamp_x;
  xenos::ClampMode clamp_y;
  xenos::ClampMode clamp_z;
  xenos::TextureFilter mag_filter;
  xenos::TextureFilter min_filter;
  xenos::TextureFilter mip_filter;
  xenos::BorderColor border_color;
  u32 max_anisotropy; /**< 1 for none. */
  f32 lod_bias;
  f32 min_lod;
  f32 max_lod;
  bool force_border_alpha = false; /**< True sets the alpha of the border color to 1. */
};

/** One copy of a resolve, in host pixels. */
struct ResolveCopy {
  HostTexture* destination;
  u32 level;
  u32 layer;
  u32 destination_x;
  u32 destination_y;
  HostTexture* source; /**< It can have more samples and another scale than the destination. */
  u32 source_x;
  u32 source_y;
  u32 source_width;
  u32 source_height;
  f32 color_scale; /**< The factor of the exponent bias. */
  /**
   * The samples of the source that the copy averages, bit n for sample n. 0 selects all samples.
   */
  u32 sample_mask = 0;
};

/** A pipeline that the project expects. */
struct PipelineRequest {
  DrawCallState state{};
  /** The address that CreateVertexDeclaration returned, not used with elements. */
  u32 vertex_declaration = 0;
  /** The elements of a vertex declaration that the title builds itself or has not created yet. */
  std::span<const kernel::xd3d::VertexElement> elements;
  std::array<u32, kernel::xd3d::kStreamCount> strides{};
  std::array<HostFormat, kernel::xd3d::kRenderTargetCount> render_target_formats{};
  HostFormat depth_format = HostFormat::kUnknown;
  u32 sample_count = 1;
  xenos::PrimitiveType primitive = xenos::PrimitiveType::kTriangleList;
  /** True when the draw uses primitive reset, which changes only the pipeline of a strip. */
  bool primitive_restart = false;
};

/** Bytecode of one shader stage for each host API. */
struct ShaderBytecode {
  std::span<const u8> d3d12; /**< DXBC or DXIL. One pipeline holds only one of the two. */
  std::span<const u8> vulkan;
};

/**
 * One full screen pass.
 *
 * The header rexglue_shader_xd3d.hlsli declares the bindings of the shaders. The built-in vertex
 * shader writes TEXCOORD0 and then SV_Position, and a pixel shader declares its inputs in this
 * order.
 */
struct FullscreenPass {
  ShaderBytecode pixel;
  ShaderBytecode vertex; /**< Empty for the built-in vertex shader, which is DXBC and SPIR-V. */
  HostTexture* target = nullptr;
  u32 target_level = 0;
  u32 target_layer = 0;
  /**
   * At most 4. The shader reads the values that the texture stores, without the gamma curve of the
   * title. It reads the channels of a color surface without the swizzle of the title format.
   * Negative values of a signed texture require a target with a float format. A texture with more
   * than one sample requires Texture2DMS in the shader.
   */
  std::span<HostTexture* const> textures;
  std::span<const std::byte> constants; /**< At most 80 bytes. */
  std::optional<BlendState> blend;
};

/** An occlusion query of the project. */
class OcclusionQuery : public NonCopyable {
 public:
  REX_GPU_XD3D_API ~OcclusionQuery();

  REX_GPU_XD3D_API void Begin();
  REX_GPU_XD3D_API void End();
  /**
   * Returns the samples of the title that passed, empty until the host finished the query. A pixel
   * of a surface with multiple samples counts once for each of its samples. The result is above 0
   * when at least one host sample passed.
   */
  REX_GPU_XD3D_API std::optional<u64> GetResult() const;

 private:
  friend class QueryManager;
  struct Impl;
  explicit OcclusionQuery(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

/** Textures, surfaces, uploads and resolves. */
class REX_EXPORT_TYPE_INFO TextureManager : public kernel::xd3d::TextureManagerBase {
 public:
  REX_GPU_XD3D_API explicit TextureManager(RenderDevice& device);
  REX_GPU_XD3D_API ~TextureManager() override;

  RenderDevice& GetRenderDevice() const;

  /**
   * Returns the host texture of a texture or surface address of the title. SetTexture and the
   * target setters call it. The base creates one for a texture that the title made without a create
   * function. A project overrides it to return another texture.
   *
   * The headers of the title for the same texels share one host texture. It has the signs, the
   * number format and the swizzle of the header of the last call. Call the function again before a
   * use outside a texture slot.
   *
   * The memory of a texture without a create function is read again when the title unlocks one of
   * these headers and after ReloadTexture. A new header shows the last resolve, draw or host write
   * of the others, or the memory when the title wrote to it since. For a texture of format kBGRA8
   * with more than one level, slice or face, a new header with signed components shows the memory.
   * The renderer can miss a write that the title makes without any call.
   *
   * Any thread. To load a texture before the title draws with it, call the function on another
   * thread. Other calls of the renderer continue while it reads the texels, and a call that
   * requires the same texels waits for them.
   *
   * @param address The address of the header.
   * @return The texture, null for no texture, for a format that the renderer does not support and
   * when the texture is evicted or destroyed or the title ends during the call.
   */
  REX_GPU_XD3D_API virtual HostTexture* GetHostTexture(u32 address);

  /** Creates a texture of the project. Returns null for a size of 0 or an unknown format. */
  REX_GPU_XD3D_API HostTexture* CreateHostTexture(std::string_view name,
                                                  const HostTextureInfo& info);
  /** Destroys a texture after the last frame that uses it. */
  REX_GPU_XD3D_API void DestroyHostTexture(HostTexture* texture);
  /**
   * Writes one level of a layer. The rows are in the format of the texture, in host byte order. For
   * a volume, layer is 0 and the data holds all slices of the level. A write with a wrong level,
   * layer or size and a write to a depth or multisample texture log an error and change nothing.
   */
  REX_GPU_XD3D_API void WriteHostTexture(HostTexture& texture, u32 level, u32 layer,
                                         std::span<const std::byte> data, u32 row_pitch);
  REX_GPU_XD3D_API HostTextureInfo GetTextureInfo(const HostTexture& texture) const;
  /**
   * Copies the first level of the first layer. The copy has the smaller width and the smaller
   * height of the two textures, in pixels of the title. When one of the textures has no title size,
   * the whole picture is scaled to the destination. The destination has one sample. Create a
   * destination of the project with render_target.
   */
  REX_GPU_XD3D_API void CopyTexture(HostTexture& destination, HostTexture& source);
  /**
   * Clears all levels and layers of a texture that can be a render target.
   *
   * @param color The color. The first value is the depth for a depth texture.
   */
  REX_GPU_XD3D_API void ClearTexture(HostTexture& texture, const f32 (&color)[4]);

  /**
   * Gives a texture a second texture that shaders read when they fetch another dimension from it,
   * such as the cube of an atlas.
   *
   * @param other The texture for the dimension, null to remove it.
   */
  REX_GPU_XD3D_API void SetTextureForDimension(HostTexture& texture, TextureDimension dimension,
                                               HostTexture* other) const;

  /**
   * Returns the index of a texture in the texture table of the shaders, for a constant of the
   * project. After a resolve, it can be the index of the resolved surface. An index from
   * FillSharedConstants is valid until the next call of that function. An index for
   * DrawFullscreenPass is valid for that pass, until the resolved surface is written. The shader
   * reads the same values as from FullscreenPass::textures.
   */
  REX_GPU_XD3D_API u32 GetTextureIndex(HostTexture& texture, TextureDimension dimension);

  /**
   * Cancels a pending resolve to a texture of the title. A partial resolve, a resolve to a volume
   * and a resolve with a clear copy immediately and cannot be canceled.
   */
  REX_GPU_XD3D_API void DiscardResolve(u32 address) const;

  /**
   * Reads the memory of a texture again after the title wrote to it without a call. For a texture
   * from a create function, this is the memory that the last lock returned.
   */
  REX_GPU_XD3D_API void ReloadTexture(u32 address);
  /**
   * Destroys the host texture of a texture that the title made without a create function. The host
   * texture stays while another header with the same texels uses it. A load of the texture on
   * another thread stops before the function returns.
   */
  REX_GPU_XD3D_API void EvictTexture(u32 address);

  /**
   * Returns the host pixels of a surface that has the size of the title frame, 0 before the
   * renderer computed it. Any thread.
   */
  REX_GPU_XD3D_API PixelSize GetRenderSize() const;
  /**
   * Creates every surface and every texture that is drawn to again at the end of the next swap,
   * with new results of GetSurfaceScale, GetSurfaceSampleCount and GetSurfaceFormat. Call it after
   * a value changed that an override of these functions reads. Any thread.
   *
   * A texture that a resolve of a whole surface wrote keeps the scale of that surface. A texture
   * that got its scale from a partial resolve takes the new scale of the source, and keeps its
   * scale after the source was released. The contents are copied to the new size. Depth contents
   * are kept with one sample, stencil contents are not kept.
   */
  REX_GPU_XD3D_API void RecreateRenderTargets() const;

  REX_GPU_XD3D_API u32 CreateTexture(u32 width, u32 height, u32 depth, u32 levels, u32 usage,
                                     u32 format, u32 pool, u32 type) override;
  REX_GPU_XD3D_API u32 CreateSurface(u32 width, u32 height, u32 format, u32 multisample,
                                     u32 parameters) override;
  REX_GPU_XD3D_API u32 GetSurfaceSize(u32 width, u32 height, u32 format, u32 multisample) override;
  REX_GPU_XD3D_API void LockSurface(u32 surface, MappedPtr<kernel::xd3d::LockedRect> locked,
                                    MappedPtr<const kernel::xd3d::Rect> rect, u32 flags) override;
  REX_GPU_XD3D_API void LockRect(u32 texture, u32 level, MappedPtr<kernel::xd3d::LockedRect> locked,
                                 MappedPtr<const kernel::xd3d::Rect> rect, u32 flags) override;
  REX_GPU_XD3D_API void LockBox(u32 texture, u32 level, MappedPtr<kernel::xd3d::LockedBox> locked,
                                MappedPtr<const kernel::xd3d::Box> box, u32 flags) override;
  REX_GPU_XD3D_API u32 GetSurfaceLevel(u32 texture, u32 level) override;
  REX_GPU_XD3D_API void GetSurfaceDesc(u32 surface,
                                       MappedPtr<kernel::xd3d::SurfaceDesc> info) override;
  REX_GPU_XD3D_API void GetLevelDesc(u32 texture, u32 level,
                                     MappedPtr<kernel::xd3d::SurfaceDesc> info) override;
  REX_GPU_XD3D_API void GetVolumeLevelDesc(u32 texture, u32 level,
                                           MappedPtr<kernel::xd3d::VolumeDesc> info) override;
  REX_GPU_XD3D_API i32 Resolve(u32 flags, MappedPtr<const kernel::xd3d::Rect> source, u32 texture,
                               MappedPtr<const kernel::xd3d::Point> destination, u32 level,
                               u32 slice, MappedPtr<const be_f32> clear_color, f64 clear_z,
                               u32 clear_stencil, u32 parameters) override;
  REX_GPU_XD3D_API i32 CreateTextureFromFile(u32 data, u32 size, u32 width, u32 height, u32 levels,
                                             u32 usage, u32 format, u32 pool, u32 filter,
                                             u32 mip_filter, u32 color_key, u32 source_info,
                                             u32 palette, MappedPtr<be_u32> texture) override;
  REX_GPU_XD3D_API i32 CreateCubeTextureFromFile(u32 data, u32 size, u32 edge, u32 levels,
                                                 u32 usage, u32 format, u32 pool, u32 filter,
                                                 u32 mip_filter, u32 color_key, u32 source_info,
                                                 u32 palette, MappedPtr<be_u32> texture) override;
  REX_GPU_XD3D_API i32 FillTexture(u32 texture, u32 callback, u32 data) override;

  REX_GPU_XD3D_API void OnDetachTitle() override;

 protected:
  /**
   * Returns the host pixels of a surface that has the size of the title frame. The base reads
   * gpu.xd3d.render_size, gpu.resolution_scale_x and gpu.resolution_scale_y. Called on a title
   * thread when InitializeHardwareDevice or Reset runs and at the end of each swap. Surfaces are
   * created again when the result changes.
   *
   * @param title The back buffer of the title.
   * @param window The window after its size stopped changing, 0 with no window.
   */
  REX_GPU_XD3D_API virtual PixelSize ComputeRenderSize(PixelSize title, PixelSize window);
  /**
   * Returns the host pixels for each pixel of the title. The base returns the scale of
   * resolve_source when there is one, else the render size divided by the size of the title frame.
   * Called before a surface is created, before the first partial resolve or draw to a texture, and
   * for both after the render size changed or RecreateRenderTargets. A resolve of a whole surface
   * that covers a texture with one level gives the texture the scale of the surface, without a
   * call. The renderer reduces a scale whose size the host cannot create. Return the same scale for
   * a color surface and the depth surface of the same draws.
   */
  REX_GPU_XD3D_API virtual Vec2 GetSurfaceScale(const TitleSurfaceInfo& surface);
  /**
   * Returns the samples of a surface, which the renderer reduces to what the host supports. The
   * base returns surface.sample_count. Not called for a texture.
   */
  REX_GPU_XD3D_API virtual u32 GetSurfaceSampleCount(const TitleSurfaceInfo& surface);
  /**
   * Returns the host format. The base returns surface.host_format. Another uncompressed color
   * format can replace a color format. A texture with signed or gamma components keeps its format
   * when the other format cannot give these values. A depth format is fixed. A resolve that covers
   * a texture with one level calls it each time.
   */
  REX_GPU_XD3D_API virtual HostFormat GetSurfaceFormat(const TitleSurfaceInfo& surface);
  /**
   * Copies a resolved surface to its texture. An override changes the copy and calls the base. To
   * change the picture, it draws the source to a texture of the project and calls the base with
   * this texture as the source. It passes a depth surface to the base unchanged. The base writes
   * red and blue in the order that the texture stores.
   *
   * For a surface of format k_2_10_10_10_FLOAT_EDRAM, the base clamps the color to the range of the
   * format and rounds alpha to two bits. A texture of the project and a texture whose format
   * GetSurfaceFormat replaced get the exact values.
   *
   * The copy can run later than the resolve. There is no call when all draws read the surface in
   * place of the texture. Override Resolve for an effect that each resolve requires.
   */
  REX_GPU_XD3D_API virtual void CopyResolve(const ResolveCopy& copy);

 private:
  friend class BufferManager;
  friend class DrawManager;
  friend class PresentManager;
  friend class QueryManager;
  friend class RenderDevice;
  friend class XD3DGraphicsDriver;
  friend class ShaderManager;
  friend class StateManager;

  struct Impl;
  Impl& GetImpl() const { return *impl_; }

  std::unique_ptr<Impl> impl_;
};

/** Vertex and index buffers. */
class REX_EXPORT_TYPE_INFO BufferManager : public kernel::xd3d::BufferManagerBase {
 public:
  REX_GPU_XD3D_API explicit BufferManager(RenderDevice& device);
  REX_GPU_XD3D_API ~BufferManager() override;

  RenderDevice& GetRenderDevice() const;

  /**
   * Creates a host copy of physical memory that the title allocated for vertex or index data and
   * writes without a buffer lock. Buffers whose data is inside the memory use this copy.
   *
   * @return False when the range is not memory of the title.
   */
  REX_GPU_XD3D_API bool TrackPhysicalMemory(u32 address, u32 size);
  /** Destroys the host copy. The memory of the title is not changed. */
  REX_GPU_XD3D_API void UntrackPhysicalMemory(u32 address);
  /** Uploads a range of the memory again after the title changed it. */
  REX_GPU_XD3D_API void SyncPhysicalMemory(u32 address, u32 size);

  REX_GPU_XD3D_API u32 CreateVertexBuffer(u32 size, u32 usage, u32 pool) override;
  REX_GPU_XD3D_API u32 CreateIndexBuffer(u32 size, u32 usage, u32 format, u32 pool) override;
  REX_GPU_XD3D_API u32 LockVertexBuffer(u32 buffer, u32 offset, u32 size, u32 flags) override;
  REX_GPU_XD3D_API u32 LockIndexBuffer(u32 buffer, u32 offset, u32 size, u32 flags) override;
  REX_GPU_XD3D_API void UnlockVertexBuffer(u32 buffer) override;
  REX_GPU_XD3D_API void UnlockIndexBuffer(u32 buffer) override;
  REX_GPU_XD3D_API void OffsetResourceAddress(u32 resource, u32 base_address) override;

  REX_GPU_XD3D_API void OnDetachTitle() override;

 private:
  friend class DrawManager;
  friend class PresentManager;
  friend class QueryManager;
  friend class RenderDevice;
  friend class XD3DGraphicsDriver;
  friend class ShaderManager;
  friend class StateManager;
  friend class TextureManager;

  struct Impl;
  Impl& GetImpl() const { return *impl_; }

  std::unique_ptr<Impl> impl_;
};

/** Counts of the pipelines that were queued since the title was loaded. */
struct PipelineProgress {
  u32 built = 0; /**< The pipelines that are built or failed to build. */
  u32 total = 0; /**< All queued pipelines, from the saved list and from the project. */
};

/** Shaders, vertex declarations and pipelines. */
class REX_EXPORT_TYPE_INFO ShaderManager : public kernel::xd3d::ShaderManagerBase {
 public:
  REX_GPU_XD3D_API explicit ShaderManager(RenderDevice& device);
  REX_GPU_XD3D_API ~ShaderManager() override;

  RenderDevice& GetRenderDevice() const;

  /**
   * Uses other bytecode for a vertex or pixel shader of the title until the title ends. The bytes
   * stay valid for that time. Call it while a title is loaded, before the title creates the shader.
   * The bytecode reads each texture slot with the same method as the shader of the title.
   */
  REX_GPU_XD3D_API void ReplaceShader(u64 hash, const ShaderBytecode& shader);

  /**
   * Creates a shader of the project that the title can set.
   *
   * @param shader The bytecode, which stays valid until the title ends.
   * @return The address of the shader for SetVertexShader or SetPixelShader, 0 on failure.
   */
  REX_GPU_XD3D_API u32 CreateHostShader(xenos::ShaderType type, const ShaderBytecode& shader);

  /**
   * Returns the hash of a shader of the title or the project, which selects the shader in a
   * DrawCallState.
   *
   * @param shader The address of the shader.
   * @return The hash, 0 for an unknown address.
   */
  REX_GPU_XD3D_API u64 GetShaderHash(u32 shader) const;

  /**
   * Builds a pipeline in the background. Unknown shader hashes are ignored. A strip that a draw
   * converts to a list is not covered. The saved pipeline list holds it only after a draw used it.
   * The state of the request includes the changes of DrawManager::OverrideDrawState, which this
   * function does not call.
   */
  REX_GPU_XD3D_API void PreparePipeline(const PipelineRequest& request);

  /**
   * Builds pipelines in the background from a list that an earlier run of the renderer saved.
   *
   * @param list The bytes of a pipeline list file.
   */
  REX_GPU_XD3D_API Result<void> PreparePipelines(std::span<const std::byte> list);

  /**
   * Returns how many of the queued pipelines are built. The total rises when more pipelines are
   * queued. Both counts are 0 without a title. Any thread.
   */
  REX_GPU_XD3D_API PipelineProgress GetPipelineProgress() const;

  REX_GPU_XD3D_API u32 CreateVertexShader(u32 function) override;
  REX_GPU_XD3D_API u32 CreatePixelShader(u32 function) override;
  REX_GPU_XD3D_API void RegisterVertexShader(u32 shader, u32 physical_address) override;
  REX_GPU_XD3D_API void RegisterPixelShader(u32 shader, u32 physical_address) override;
  REX_GPU_XD3D_API u32
  CreateVertexDeclaration(MappedPtr<const kernel::xd3d::VertexElement> elements) override;
  REX_GPU_XD3D_API void SetShaderGPRAllocation(u32 flags, u32 vertex_count,
                                               u32 pixel_count) override;

  REX_GPU_XD3D_API Result<void> OnAttachTitle() override;
  REX_GPU_XD3D_API void OnDetachTitle() override;

 private:
  friend class BufferManager;
  friend class DrawManager;
  friend class PresentManager;
  friend class QueryManager;
  friend class RenderDevice;
  friend class XD3DGraphicsDriver;
  friend class StateManager;
  friend class TextureManager;

  struct Impl;
  Impl& GetImpl() const { return *impl_; }

  std::unique_ptr<Impl> impl_;
};

/** Render states, sampler states, render targets and the bound shaders, textures and buffers. */
class REX_EXPORT_TYPE_INFO StateManager : public kernel::xd3d::StateManagerBase {
 public:
  REX_GPU_XD3D_API explicit StateManager(RenderDevice& device);
  REX_GPU_XD3D_API ~StateManager() override;

  RenderDevice& GetRenderDevice() const;

  /**
   * Uses a host texture in place of the texture the title set in a slot. It applies until the
   * title sets the slot again or a call with null. The slot keeps the signs, the number format and
   * the swizzle that the texture has at the call. The gamma curve of the title texture applies to a
   * texture of the project. In a fast slot, it applies only to the formats kRGBA8, kBGRA8, kBC1,
   * kBC2 and kBC3.
   */
  REX_GPU_XD3D_API void SetHostTexture(u32 sampler, HostTexture* texture);
  /** Returns the texture that a draw reads in a slot, null for none. */
  REX_GPU_XD3D_API HostTexture* GetHostTexture(u32 sampler) const;
  /** Returns the bound render target, null for none. */
  REX_GPU_XD3D_API HostTexture* GetHostRenderTarget(u32 index) const;
  /** Returns the bound depth target, null for none. */
  REX_GPU_XD3D_API HostTexture* GetHostDepthTarget() const;
  /**
   * Returns the state of the next draw of triangles, read from the registers of the title and the
   * bound targets. It does not contain the changes that an override of DrawManager::Draw makes.
   */
  REX_GPU_XD3D_API DrawCallState GetDrawState() const;

  REX_GPU_XD3D_API u32 GetRenderState(kernel::xd3d::RenderStateType state) override;
  REX_GPU_XD3D_API void SetRenderState(kernel::xd3d::RenderStateType state, u32 value) override;
  REX_GPU_XD3D_API void SetSamplerState(u32 sampler, kernel::xd3d::SamplerStateType state,
                                        u32 value) override;
  REX_GPU_XD3D_API void ResetAllState(u32 argument) override;
  REX_GPU_XD3D_API void SetSurfaceInfo(u32 argument) override;
  REX_GPU_XD3D_API void SetViewport(MappedPtr<const kernel::xd3d::Viewport> viewport) override;
  REX_GPU_XD3D_API void GetViewport(MappedPtr<kernel::xd3d::Viewport> viewport) override;
  REX_GPU_XD3D_API void SetScissorRect(MappedPtr<const kernel::xd3d::Rect> rect) override;
  REX_GPU_XD3D_API void GetScissorRect(MappedPtr<kernel::xd3d::Rect> rect) override;
  REX_GPU_XD3D_API void SetClipPlane(u32 index, MappedPtr<const be_f32> plane) override;
  REX_GPU_XD3D_API void GetClipPlane(u32 index, MappedPtr<be_f32> plane) override;
  REX_GPU_XD3D_API void SetRenderTarget(u32 index, u32 surface) override;
  REX_GPU_XD3D_API u32 GetRenderTarget(u32 index) override;
  REX_GPU_XD3D_API void SetDepthStencilSurface(u32 surface) override;
  REX_GPU_XD3D_API u32 GetDepthStencilSurface() override;
  REX_GPU_XD3D_API void SetVertexShader(u32 shader) override;
  REX_GPU_XD3D_API void GetVertexShader(MappedPtr<be_u32> shader) override;
  REX_GPU_XD3D_API void SetPixelShader(u32 shader) override;
  REX_GPU_XD3D_API void GetPixelShader(MappedPtr<be_u32> shader) override;
  REX_GPU_XD3D_API void SetVertexDeclaration(u32 declaration) override;
  REX_GPU_XD3D_API u32 GetVertexDeclaration() override;
  REX_GPU_XD3D_API void SetTexture(u32 sampler, u32 texture, u64 pending) override;
  REX_GPU_XD3D_API u32 GetTexture(u32 sampler) override;
  REX_GPU_XD3D_API void SetStreamSource(u32 stream, u32 buffer, u32 offset, u32 stride,
                                        u64 pending) override;
  REX_GPU_XD3D_API u32 GetStreamSource(u32 stream, MappedPtr<be_u32> offset,
                                       MappedPtr<be_u32> stride) override;
  REX_GPU_XD3D_API void SetIndices(u32 buffer) override;
  REX_GPU_XD3D_API u32 GetIndices() override;
  REX_GPU_XD3D_API void UnsetAll() override;

  REX_GPU_XD3D_API Result<void> OnAttachTitle() override;
  REX_GPU_XD3D_API void OnDetachTitle() override;

 private:
  friend class BufferManager;
  friend class DrawCall;
  friend class DrawManager;
  friend class PresentManager;
  friend class QueryManager;
  friend class RenderDevice;
  friend class XD3DGraphicsDriver;
  friend class ShaderManager;
  friend class TextureManager;

  struct Impl;
  Impl& GetImpl() const { return *impl_; }

  std::unique_ptr<Impl> impl_;
};

/** One draw. Valid until DrawManager::Draw returns. */
class DrawCall : public NonCopyable {
 public:
  /** The state after DrawManager::OverrideDrawState. */
  const DrawCallState& state;

  REX_GPU_XD3D_API xenos::PrimitiveType GetPrimitiveType() const;
  /**
   * Returns the size in bytes of a vertex that the title passes with DrawVerticesUP, EndVertices or
   * EndIndexedVertices, 0 for a draw that reads vertex buffers and for DrawHostVertices.
   */
  REX_GPU_XD3D_API u32 GetVertexStride() const;
  /** Returns the title address of the vertices of DrawVerticesUP, 0 for every other draw. */
  REX_GPU_XD3D_API u32 GetVertexAddress() const;
  /**
   * Returns a copy of the vertices that the title passes. The first call copies them. The draw uses
   * changes that are made before the call of the base, and the memory of the title keeps its
   * values. The span is valid until DrawManager::Draw returns, also after a draw that an override
   * starts.
   *
   * The vertices are in the byte order of the title, as DrawHostVertices takes them.
   *
   * @return The vertices, empty when GetVertexStride returns 0.
   */
  REX_GPU_XD3D_API std::span<std::byte> GetVertices();

 private:
  friend class DrawManager;

  struct Impl;
  DrawCall(Impl& impl, const StateManager& states);

  Impl& impl_;
};

/** Clears, draws, constants and full screen passes. */
class REX_EXPORT_TYPE_INFO DrawManager : public kernel::xd3d::DrawManagerBase {
 public:
  REX_GPU_XD3D_API explicit DrawManager(RenderDevice& device);
  REX_GPU_XD3D_API ~DrawManager() override;

  RenderDevice& GetRenderDevice() const;

  /** Runs one full screen pass and restores the state of the title before its next draw. */
  REX_GPU_XD3D_API bool DrawFullscreenPass(const FullscreenPass& pass);

  /**
   * Draws vertices from host memory with the state of the title.
   *
   * @param vertices The vertices in the declaration of the title and its byte order.
   */
  REX_GPU_XD3D_API bool DrawHostVertices(xenos::PrimitiveType type,
                                         std::span<const std::byte> vertices, u32 stride);

  /**
   * Writes pixel shader float constants to the device of the title and marks them dirty.
   *
   * @param first The first constant.
   * @param values Four values for each constant.
   */
  REX_GPU_XD3D_API void SetPixelConstants(u32 first, std::span<const f32> values);
  /** Writes vertex shader float constants in the same way as SetPixelConstants. */
  REX_GPU_XD3D_API void SetVertexConstants(u32 first, std::span<const f32> values);
  /**
   * Requests a call of FillSharedConstants for the next draw. Use it after a change of a value that
   * the function reads, such as a setting of the project. The renderer finds a change of the
   * registers, the targets, the shaders and the bound textures. It does not find a change of the
   * float constants, the stream sources, the index buffer or the header of a texture that is not
   * bound.
   */
  REX_GPU_XD3D_API void MarkSharedConstantsDirty();

  REX_GPU_XD3D_API i32 Clear(u32 rect_count, MappedPtr<const kernel::xd3d::Rect> rects, u32 flags,
                             u32 color, f64 z, u32 stencil, u32 edram_clear) override;
  REX_GPU_XD3D_API void ClearF(u32 flags, MappedPtr<const kernel::xd3d::Rect> rect,
                               MappedPtr<const be_f32> color, f64 z, u32 stencil) override;
  REX_GPU_XD3D_API i32 DrawVertices(u32 primitive_type, u32 start_vertex,
                                    u32 vertex_count) override;
  REX_GPU_XD3D_API i32 DrawIndexedVertices(u32 primitive_type, i32 base_vertex, u32 start_index,
                                           u32 index_count) override;
  REX_GPU_XD3D_API i32 DrawVerticesUP(u32 primitive_type, u32 vertex_count, u32 data,
                                      u32 stride) override;
  REX_GPU_XD3D_API i32 DrawIndexedVerticesUP(u32 primitive_type, u32 first_vertex, u32 vertex_count,
                                             u32 index_count, u32 index_data, u32 index_format,
                                             u32 vertex_data, u32 stride) override;
  REX_GPU_XD3D_API u32 BeginVertices(u32 primitive_type, u32 vertex_count, u32 stride) override;
  REX_GPU_XD3D_API i32 EndVertices() override;
  REX_GPU_XD3D_API i32 BeginIndexedVertices(u32 primitive_type, i32 base_vertex, u32 vertex_count,
                                            u32 index_count, u32 index_format, u32 stride,
                                            MappedPtr<be_u32> index_data,
                                            MappedPtr<be_u32> vertex_data) override;
  REX_GPU_XD3D_API void EndIndexedVertices() override;
  REX_GPU_XD3D_API i32 BeginTiling(u32 flags, u32 count, MappedPtr<const kernel::xd3d::Rect> rects,
                                   MappedPtr<const be_f32> clear_color, f64 clear_z,
                                   u32 clear_stencil) override;
  REX_GPU_XD3D_API i32 EndTiling(u32 resolve_flags, MappedPtr<const kernel::xd3d::Rect> rects,
                                 u32 texture, MappedPtr<const be_f32> clear_color, f64 clear_z,
                                 u32 clear_stencil, u32 parameters) override;
  REX_GPU_XD3D_API void BeginZPass(u32 flags) override;
  REX_GPU_XD3D_API i32 EndZPass() override;

  REX_GPU_XD3D_API Result<void> OnAttachTitle() override;
  REX_GPU_XD3D_API void OnDetachTitle() override;

 protected:
  /**
   * Draws one draw call. Called for each draw on the thread that draws. The base draws. An override
   * calls the base, or returns without the call to skip the draw. It can change the vertices of the
   * draw before the call. A second call of the base with the same draw does nothing. A draw that
   * starts inside an override calls this function again with a DrawCall of its own.
   */
  REX_GPU_XD3D_API virtual void Draw(DrawCall& draw);
  /**
   * Changes the state of draws. Called for the first draw of a frame and for a draw after a change
   * of the state, a shader or a target. The renderer can call it more often. The state is the one
   * of the title in each call, without the changes of an earlier call. Later draws use the result
   * until the next call. The result can depend on the state, the targets and the settings of the
   * project. A changed setting applies from the next frame at the latest. The function cannot call
   * a draw function.
   */
  REX_GPU_XD3D_API virtual void OverrideDrawState(DrawCallState& state);
  /**
   * Changes the sampler of a slot. Called after the texture of the slot, its sampler state or the
   * pixel shader changed. The result is used until the next such change. A slot that reads the
   * fetch constant rounds the LOD bias to 1/32 and limits it to the range from -16 to 15.97. The
   * function cannot call a draw function.
   *
   * min_lod is 0 for a texture with a base address and the mip filter kBaseMap. When the function
   * selects another mip filter and leaves min_lod at 0, the renderer uses the lowest level of the
   * title. A 2D fetch with a filter of its own requires the mip filter and the levels of the title.
   */
  REX_GPU_XD3D_API virtual void OverrideSamplerState(u32 slot, SamplerState& sampler);
  /**
   * Fills the constants that the project added to its shader layout. Called for the first draw of a
   * frame, for the draw after MarkSharedConstantsDirty and for a draw after a change that the
   * renderer finds. Other draws use the constants of the last call. A draw of title shaders that
   * writes to no target skips the call while no occlusion query runs. The renderer filled its own
   * constants before the call. The function can read them but must not change them. The constants
   * of the project are 0 at the start of each call. The targets are not bound yet, so the function
   * can call GetTextureIndex and DrawFullscreenPass. It cannot call another draw function.
   *
   * @param constants The shared constant block in the layout of the build.
   */
  REX_GPU_XD3D_API virtual void FillSharedConstants(std::span<std::byte> constants);

 private:
  friend class BufferManager;
  friend class PresentManager;
  friend class QueryManager;
  friend class RenderDevice;
  friend class XD3DGraphicsDriver;
  friend class ShaderManager;
  friend class StateManager;
  friend class TextureManager;

  struct Impl;
  Impl& GetImpl() const { return *impl_; }

  std::unique_ptr<Impl> impl_;
};

/** Occlusion queries of the title and of the project. */
class REX_EXPORT_TYPE_INFO QueryManager : public kernel::xd3d::QueryManagerBase {
 public:
  REX_GPU_XD3D_API explicit QueryManager(RenderDevice& device);
  REX_GPU_XD3D_API ~QueryManager() override;

  RenderDevice& GetRenderDevice() const;

  REX_GPU_XD3D_API std::unique_ptr<OcclusionQuery> CreateOcclusionQuery();

  REX_GPU_XD3D_API i32 Issue(u32 query, u32 flags) override;
  REX_GPU_XD3D_API i32 GetData(u32 query, u32 data, u32 size, u32 flags) override;
  REX_GPU_XD3D_API u32 Release(u32 query) override;
  REX_GPU_XD3D_API u32 IssueBatch(u32 batch) override;
  REX_GPU_XD3D_API u32 LockBatch(u32 batch) override;
  REX_GPU_XD3D_API void SetScreenExtentMode(u32 mode) override;

  REX_GPU_XD3D_API Result<void> OnAttachTitle() override;
  REX_GPU_XD3D_API void OnDetachTitle() override;

 private:
  friend class BufferManager;
  friend class DrawManager;
  friend class PresentManager;
  friend class RenderDevice;
  friend class XD3DGraphicsDriver;
  friend class ShaderManager;
  friend class StateManager;
  friend class TextureManager;

  struct Impl;
  Impl& GetImpl() const { return *impl_; }

  std::unique_ptr<Impl> impl_;
};

/** Frames, the window and gamma. */
class REX_EXPORT_TYPE_INFO PresentManager : public kernel::xd3d::PresentManagerBase {
 public:
  REX_GPU_XD3D_API explicit PresentManager(RenderDevice& device);
  REX_GPU_XD3D_API ~PresentManager() override;

  RenderDevice& GetRenderDevice() const;

  /** Returns the size of the window in pixels, 0 while there is no window. Any thread. */
  REX_GPU_XD3D_API PixelSize GetWindowSize() const;

  /**
   * Returns width divided by height of the picture of the last swap, as ComputePresentAspectRatio
   * returned it. Any thread.
   *
   * @return The ratio, or empty for a picture that fills the window and before the first swap.
   */
  REX_GPU_XD3D_API std::optional<f32> GetPresentAspectRatio() const;

  REX_GPU_XD3D_API i32 Swap(u32 texture, u32 scaler) override;
  REX_GPU_XD3D_API void Present() override;
  REX_GPU_XD3D_API void SynchronizeToPresentationInterval() override;
  REX_GPU_XD3D_API void SetSwapMode(u32 asynchronous) override;
  REX_GPU_XD3D_API void QuerySwapStatus(MappedPtr<kernel::xd3d::SwapStatus> status) override;
  REX_GPU_XD3D_API void InsertCallback(u32 type, u32 callback, u32 context) override;
  REX_GPU_XD3D_API void SetGammaRamp(u32 flags, u32 ramp) override;
  REX_GPU_XD3D_API void SetPWLGamma(u32 flags, u32 ramp) override;

  REX_GPU_XD3D_API Result<void> OnAttachTitle() override;
  REX_GPU_XD3D_API void OnDetachTitle() override;

 protected:
  /**
   * Returns width divided by height of the picture in the window, empty for a picture that fills
   * the window. The base reads gpu.xd3d.present_aspect_ratio, and with auto it returns the ratio of
   * the window, or of the video mode with no window. Called for each swap on the thread that swaps.
   * With gpu.xd3d.render_size at auto, the base ComputeRenderSize calls it too, on the thread that
   * ComputeRenderSize runs on.
   *
   * @param window The window after its size stopped changing, 0 with no window.
   */
  REX_GPU_XD3D_API virtual std::optional<f32> ComputePresentAspectRatio(PixelSize window);
  /**
   * Shows a frame in the window. The base copies the whole texture. An override calls the base
   * with another texture, or returns without the call to keep the last picture. The base can be
   * called once in each swap. Called for each swap of a color texture.
   */
  REX_GPU_XD3D_API virtual void ShowFrame(HostTexture& frame);
  /**
   * Waits until the title may continue after a swap. The base waits for the vertical blanks of the
   * presentation interval and for the time of the next frame at gpu.frame_limit, whichever is
   * later. With the interval 0x80000000, the base waits until the present thread takes the frame
   * in place of the vertical blanks. While the window shows no frames, as when it is minimized,
   * that interval counts as one vertical blank. Without a window it has no wait. After an override
   * that does not call the base, gpu.frame_limit applies only to the presents. Called on the thread
   * that swaps, for each swap of a running or lost device. SynchronizeToPresentationInterval waits
   * on the vertical blank of the base method, and the next swap then has no wait for its interval.
   */
  REX_GPU_XD3D_API virtual void WaitAfterSwap();

 private:
  friend class BufferManager;
  friend class DrawManager;
  friend class QueryManager;
  friend class RenderDevice;
  friend class XD3DGraphicsDriver;
  friend class ShaderManager;
  friend class StateManager;
  friend class TextureManager;

  struct Impl;
  Impl& GetImpl() const { return *impl_; }

  std::unique_ptr<Impl> impl_;
};

/** The work of one title frame, from one swap to the next. */
struct FrameStatistics {
  u64 frame = 0; /**< The number of the frame since the title was loaded, from 1. */
  /**
   * The milliseconds the command thread worked on the commands, 0 while the thread that draws calls
   * the graphics API itself.
   */
  f64 command_thread_ms = 0.0;
  f64 gpu_wait_ms = 0.0;      /**< The milliseconds the swap waited for the GPU. */
  f64 pipeline_wait_ms = 0.0; /**< The milliseconds draws waited for a pipeline. */
  u32 pipeline_waits = 0;     /**< The draws that waited for a pipeline. */
  u32 draws = 0;              /**< The draws on the host, with those of full screen passes. */
  u32 copies = 0;             /**< The copies of textures and buffers on the host. */
  u64 uploaded_bytes = 0;     /**< The bytes of textures, buffers and constants for the GPU. */
};

namespace detail {

/**
 * Destroys a device. A device whose renderer was abandoned or whose graphics device was lost is
 * released without a destructor call.
 */
REX_GPU_XD3D_API void DestroyRenderDevice(std::unique_ptr<RenderDevice> device);

}  // namespace detail

/**
 * The device that draws the Direct3D calls of a title. The driver rexgpu-xd3d uses the device that
 * a module of the project provides, or creates one.
 *
 * The renderer holds its lock while it calls TextureManager::GetHostTexture and the protected
 * virtual functions of the managers, except PresentManager::WaitAfterSwap. An override must not
 * wait for a thread that calls the renderer.
 */
class REX_EXPORT_TYPE_INFO RenderDevice : public kernel::xd3d::DeviceBase {
 public:
  static constexpr InterfaceType kInterface{::rex::detail::kTypeName<RenderDevice>, 4};

  REX_GPU_XD3D_API RenderDevice();
  REX_GPU_XD3D_API ~RenderDevice() override;

  REX_GPU_XD3D_API StateManager& GetStateManager() const override;
  REX_GPU_XD3D_API DrawManager& GetDrawManager() const override;
  REX_GPU_XD3D_API TextureManager& GetTextureManager() const override;
  REX_GPU_XD3D_API BufferManager& GetBufferManager() const override;
  REX_GPU_XD3D_API ShaderManager& GetShaderManager() const override;
  REX_GPU_XD3D_API QueryManager& GetQueryManager() const override;
  REX_GPU_XD3D_API PresentManager& GetPresentManager() const override;

  /**
   * Starts a named group of commands in a GPU capture and a GPU zone of that name in a Tracy
   * capture. EndGPUEvent ends both.
   */
  REX_GPU_XD3D_API void BeginGPUEvent(std::string_view name);
  REX_GPU_XD3D_API void EndGPUEvent();

  /**
   * Returns the milliseconds the GPU worked on the commands of the last completed title frame,
   * without the present to the window. The first call starts the measurement. Any thread.
   *
   * @return The time, empty until a frame was measured or when the device has no timestamps.
   */
  REX_GPU_XD3D_API std::optional<f64> GetGPUFrameTime() const;
  /** Returns the work of the last swapped frame, empty before the first swap. Any thread. */
  REX_GPU_XD3D_API std::optional<FrameStatistics> GetFrameStatistics() const;

  /** True when the host API is Vulkan. Valid after the driver started. */
  REX_GPU_XD3D_API bool IsVulkan() const;
  /** True when shaders can use the comparison sampler of the pipeline layout. */
  REX_GPU_XD3D_API bool HasComparisonSampler() const;

  REX_GPU_XD3D_API i32
  InitializeHardwareDevice(MappedPtr<const kernel::xd3d::PresentParameters> parameters) override;
  REX_GPU_XD3D_API void UninitializeDevice() override;
  REX_GPU_XD3D_API i32 Reset(MappedPtr<const kernel::xd3d::PresentParameters> parameters) override;
  REX_GPU_XD3D_API void AcquireThreadOwnership() override;
  REX_GPU_XD3D_API void ReleaseThreadOwnership() override;
  REX_GPU_XD3D_API u32 AddReference() override;
  REX_GPU_XD3D_API u32 ReleaseReference() override;
  REX_GPU_XD3D_API void BlockUntilIdle() override;
  REX_GPU_XD3D_API u32 InsertFence() override;
  REX_GPU_XD3D_API void WaitForFence(u32 fence) override;
  REX_GPU_XD3D_API u32 IsFencePending(u32 fence) override;
  REX_GPU_XD3D_API i32 SetRingBufferParameters(u32 parameters) override;
  REX_GPU_XD3D_API u32 AllocateRingBuffer(u32 argument1, u32 argument2, u32 argument3) override;
  REX_GPU_XD3D_API u32 KickOff() override;
  REX_GPU_XD3D_API u32 AddCallsToPrimaryBuffer(u32 argument1, u32 argument2) override;
  REX_GPU_XD3D_API u32 BlockOnFence(u32 fence, u32 argument2, u32 argument3,
                                    u32 argument4) override;
  REX_GPU_XD3D_API void BlockOnSecondaryPosition(u32 argument1, u32 argument2) override;
  REX_GPU_XD3D_API u32 CheckBlocker(u32 blocker) override;
  REX_GPU_XD3D_API u32 AddResourceReference(u32 resource) override;
  REX_GPU_XD3D_API u32 ReleaseResource(u32 resource) override;
  REX_GPU_XD3D_API void DestroyResource(u32 resource) override;
  REX_GPU_XD3D_API void UnlockDeviceResource(u32 resource, u32 base_address, u32 mips) override;
  REX_GPU_XD3D_API u32 GetResourceType(u32 resource) override;

 protected:
  REX_GPU_XD3D_API void SetStateManager(std::unique_ptr<StateManager> manager);
  REX_GPU_XD3D_API void SetDrawManager(std::unique_ptr<DrawManager> manager);
  REX_GPU_XD3D_API void SetTextureManager(std::unique_ptr<TextureManager> manager);
  REX_GPU_XD3D_API void SetBufferManager(std::unique_ptr<BufferManager> manager);
  REX_GPU_XD3D_API void SetShaderManager(std::unique_ptr<ShaderManager> manager);
  REX_GPU_XD3D_API void SetQueryManager(std::unique_ptr<QueryManager> manager);
  REX_GPU_XD3D_API void SetPresentManager(std::unique_ptr<PresentManager> manager);

  REX_GPU_XD3D_API Result<void> OnAttachTitle() override;
  REX_GPU_XD3D_API void OnDetachTitle() override;

 private:
  friend class BufferManager;
  friend class DrawManager;
  friend class PresentManager;
  friend class QueryManager;
  friend class XD3DGraphicsDriver;
  friend class ShaderManager;
  friend class StateManager;
  friend class TextureManager;
  friend void detail::DestroyRenderDevice(std::unique_ptr<RenderDevice> device);

  struct Impl;
  Impl& GetImpl() const { return *impl_; }

  std::unique_ptr<Impl> impl_;
};

inline RenderDevice& TextureManager::GetRenderDevice() const {
  return static_cast<RenderDevice&>(GetDevice());
}

inline RenderDevice& BufferManager::GetRenderDevice() const {
  return static_cast<RenderDevice&>(GetDevice());
}

inline RenderDevice& ShaderManager::GetRenderDevice() const {
  return static_cast<RenderDevice&>(GetDevice());
}

inline RenderDevice& StateManager::GetRenderDevice() const {
  return static_cast<RenderDevice&>(GetDevice());
}

inline RenderDevice& DrawManager::GetRenderDevice() const {
  return static_cast<RenderDevice&>(GetDevice());
}

inline RenderDevice& QueryManager::GetRenderDevice() const {
  return static_cast<RenderDevice&>(GetDevice());
}

inline RenderDevice& PresentManager::GetRenderDevice() const {
  return static_cast<RenderDevice&>(GetDevice());
}

/**
 * A module that provides a device to the driver rexgpu-xd3d, so a project writes no module class.
 * It creates the device when it connects and destroys it when it disconnects. rexglue_add_module
 * gives the module its name. In other targets, a class that derives gives the name.
 *
 * @tparam DeviceType RenderDevice or a class that derives from it, built with its default
 * constructor.
 */
template <typename DeviceType>
class DeviceModule : public Module {
  static_assert(std::is_base_of_v<RenderDevice, DeviceType>,
                "A device module holds a RenderDevice");

 public:
#if defined(REX_MODULE_TARGET_NAME)
  REX_MODULE_NAME(::rex::ModuleName{REX_MODULE_TARGET_NAME})
#endif

  std::span<const InterfaceType> GetServedInterfaces() const override {
    return ::rex::detail::kInterfaceTypes<RenderDevice>;
  }

  IInterface* QueryInterface(std::string_view name, u32 version) override {
    return device_ ? ::rex::FindModuleInterface<RenderDevice>(*device_, name, version) : nullptr;
  }

  [[nodiscard]] Result<void> Connect(IInterfaceFactory&) override {
    device_ = std::make_unique<DeviceType>();
    return Ok();
  }

  void Disconnect() override { detail::DestroyRenderDevice(std::move(device_)); }

  /** Returns the device of the module. Call it only while the module is connected. */
  DeviceType& GetDevice() { return *device_; }

 private:
  std::unique_ptr<DeviceType> device_;
};

/** The settings of the XD3D driver, in the scope gpu.xd3d. */
class XD3DSettings : public SettingOwner {
 public:
  XD3DSettings() : SettingOwner("gpu.xd3d") {}

  REX_SETTING(std::string, host_api, "any",
              "Host graphics API of the XD3D renderer. The default is Direct3D 12 on "
              "Windows and Vulkan on other systems",
              Allowed("any", "d3d12", "vulkan"), kInitOnly);
  REX_SETTING(std::string, command_thread, "auto",
              "Use of a second thread for the graphics API calls of the XD3D renderer, which is "
              "auto, on or off. With auto, the renderer uses the thread when the system has more "
              "than six logical processors",
              Allowed("auto", "on", "off"), kInitOnly);
  REX_SETTING(std::string, render_size, "title",
              "Size at which the XD3D renderer draws a frame, which is title, auto or a size such "
              "as 1920x1080. title is the frame size of the title, and auto is the size of the "
              "image in the window. gpu.resolution_scale_x and gpu.resolution_scale_y multiply the "
              "size");
  REX_SETTING(
      std::string, present_aspect_ratio, "",
      "Aspect ratio of the image, such as 16:9. When empty, it is the aspect ratio of the "
      "video mode. With auto, it is the aspect ratio of the window. With stretch, the image "
      "fills the window");
};

/**
 * Returns the settings of the XD3D driver, null while the driver is not loaded. The driver loads
 * after OnConfigure, and the settings are valid until it unloads. A title is not required.
 */
REX_GPU_XD3D_API XD3DSettings* GetSettings();

/** Returns the render device of the loaded title, null without a title or with another driver. */
REX_GPU_XD3D_API RenderDevice* GetTitleRenderDevice();

}  // namespace rex::gpu::xd3d

/** The render device of the loaded title. */
#define REX_XD3D_RENDER_DEVICE() ::rex::gpu::xd3d::GetTitleRenderDevice()
