/**
 * @file        kernel/shim.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <string_view>

#include <rex/bit.h>
#include <rex/types.h>

namespace rex::kernel::shim {

enum class Group : u8 {
  kFile, /**< File I/O backed by the filesystem module. */
  kHeap, /**< The shim heap, all four entries are required together. */
  kMemory,
  kString,      /**< C, Win32 and UTF-16 string routines. */
  kMath,        /**< Floating point math and text conversion routines. */
  kThreading,   /**< Fiber routines. */
  kXD3D,        /**< XD3D device routines. */
  kPrivateHeap, /**< Heap creation and destruction, for heaps with private memory. */
};

enum class Flag : u8 {
  kNone = 0,
  kStub = 1 << 0,         /**< Returns success without doing the work. */
  kRequiresHeap = 1 << 1, /**< Needs the shim heap initialized. */
};

}  // namespace rex::kernel::shim

/**
 * Lists the render states of an XD3D device in the order of their enumerators.
 *
 * @param X A macro that takes the name of a state.
 *
 * @code
 * #define DECLARE_STATE(NAME) k##NAME,
 * enum class State { REX_DETAIL_XD3D_RENDER_STATES(DECLARE_STATE) };
 * @endcode
 */
// clang-format off
#define REX_DETAIL_XD3D_RENDER_STATES(X)                                                           \
  X(AlphaBlendEnable) X(AlphaFunc) X(AlphaRef) X(AlphaTestEnable) X(AlphaToMaskEnable)             \
  X(AlphaToMaskOffsets) X(BlendFactor) X(BlendOp) X(BlendOpAlpha) X(Buffer2Frames)                 \
  X(CCWStencilFail) X(CCWStencilFunc) X(CCWStencilMask) X(CCWStencilPass) X(CCWStencilRef)         \
  X(CCWStencilWriteMask) X(CCWStencilZFail) X(ClipPlaneEnable) X(ColorWriteEnable)                 \
  X(ColorWriteEnable1) X(ColorWriteEnable2) X(ColorWriteEnable3) X(CullMode) X(DepthBias)          \
  X(DestBlend) X(DestBlendAlpha) X(DiscardBand_X) X(DiscardBand_Y) X(FillMode) X(GuardBand_X)      \
  X(GuardBand_Y) X(HalfPixelOffset) X(HiStencilEnable) X(HiStencilFunc) X(HiStencilRef)            \
  X(HiStencilWriteEnable) X(HiZEnable) X(HiZWriteEnable) X(HighPrecisionBlendEnable)               \
  X(HighPrecisionBlendEnable1) X(HighPrecisionBlendEnable2) X(HighPrecisionBlendEnable3)           \
  X(LastPixel) X(LineWidth) X(MaxTessellationLevel) X(MinTessellationLevel)                        \
  X(MultiSampleAntiAlias) X(MultiSampleMask) X(PointSize) X(PointSizeMax) X(PointSizeMin)          \
  X(PointSpriteEnable) X(PresentImmediateThreshold) X(PresentInterval) X(PrimitiveResetEnable)     \
  X(PrimitiveResetIndex) X(ScissorTestEnable) X(SeparateAlphaBlendEnable) X(SlopeScaleDepthBias)   \
  X(SrcBlend) X(SrcBlendAlpha) X(StencilEnable) X(StencilFail) X(StencilFunc) X(StencilMask)       \
  X(StencilPass) X(StencilRef) X(StencilWriteMask) X(StencilZFail) X(TessellationMode)             \
  X(TwoSidedStencilMode) X(ViewportEnable) X(Wrap0) X(Wrap1) X(Wrap2) X(Wrap3) X(Wrap4) X(Wrap5)   \
  X(Wrap6) X(Wrap7) X(Wrap8) X(Wrap9) X(Wrap10) X(Wrap11) X(Wrap12) X(Wrap13) X(Wrap14)            \
  X(Wrap15) X(ZEnable) X(ZFunc) X(ZWriteEnable)
// clang-format on

/**
 * Lists the sampler states of an XD3D device in the order of their enumerators.
 *
 * @param X A macro that takes the name of a state.
 *
 * @code
 * #define DECLARE_STATE(NAME) k##NAME,
 * enum class State { REX_DETAIL_XD3D_SAMPLER_STATES(DECLARE_STATE) };
 * @endcode
 */
// clang-format off
#define REX_DETAIL_XD3D_SAMPLER_STATES(X)                                                          \
  X(AddressU) X(AddressV) X(AddressW) X(AnisotropyBias) X(BorderColor) X(HGradientExpBias)         \
  X(MagFilter) X(MagFilterZ) X(MaxAnisotropy) X(MaxMipLevel) X(MinFilter) X(MinFilterZ)            \
  X(MinMipLevel) X(MipFilter) X(MipMapLodBias) X(PointBorderEnable) X(SeparateZFilterEnable)       \
  X(TrilinearThreshold) X(VGradientExpBias) X(WhiteBorderColorW)
// clang-format on

/**
 * Defines the registry rows of one render state, the getter and then the setter.
 *
 * @param NAME The name of the state.
 *
 * @code
 * REX_DETAIL_XD3D_RENDER_STATE_ENTRIES(ZEnable)
 * @endcode
 */
// clang-format off
#define REX_DETAIL_XD3D_RENDER_STATE_ENTRIES(NAME)                                                 \
  {"D3DDevice_GetRenderState_" #NAME, Group::kXD3D, Flag::kNone, "Returns a render state",         \
   "RenderState_" #NAME, 0x01},                                                                    \
  {"D3DDevice_SetRenderState_" #NAME, Group::kXD3D, Flag::kNone, "Sets a render state",            \
   "RenderState_" #NAME, 0x03},
// clang-format on

/**
 * Defines the registry rows of one sampler state, the getter and then the setter.
 *
 * @param NAME The name of the state.
 *
 * @code
 * REX_DETAIL_XD3D_SAMPLER_STATE_ENTRIES(MinFilter)
 * @endcode
 */
// clang-format off
#define REX_DETAIL_XD3D_SAMPLER_STATE_ENTRIES(NAME)                                                \
  {"D3DDevice_GetSamplerState_" #NAME, Group::kXD3D, Flag::kNone, "Returns a sampler state",       \
   "SamplerState_" #NAME, 0x03},                                                                   \
  {"D3DDevice_SetSamplerState_" #NAME, Group::kXD3D, Flag::kNone, "Sets a sampler state",          \
   "SamplerState_" #NAME, 0x07},
// clang-format on

template <>
inline constexpr bool rex::is_flags_enum<rex::kernel::shim::Flag> = true;

namespace rex::kernel::shim {

struct GroupTraits {
  Group id;
  std::string_view name; /**< Name used in the TOML file and on the command line. */
  bool atomic;           /**< True when a partial selection is a configuration error. */
  std::string_view summary;
  bool keeps_original = false; /**< True when codegen keeps the recompiled body for the shim. */
};

struct Entry {
  constexpr Entry(std::string_view name, Group group, Flag flags, std::string_view description,
                  std::string_view function_set = {}, u8 gpr_mask = 0, u16 fpr_mask = 0)
      : name(name),
        group(group),
        flags(flags),
        description(description),
        function_set(function_set),
        gpr_mask(gpr_mask),
        fpr_mask(fpr_mask) {}

  std::string_view name; /**< Name without the hook prefix. */
  Group group;
  Flag flags;
  std::string_view description;
  std::string_view function_set; /**< Functions of one set are configured together. */
  u8 gpr_mask;  /**< Bit n is set when the shim takes r(3 + n). 0 means not checked. */
  u16 fpr_mask; /**< Bit n is set when the shim takes f(1 + n). */
};

inline constexpr std::array<GroupTraits, 8> kGroups = {{
    {Group::kFile, "file", false, "File I/O backed by the filesystem module"},
    {Group::kHeap, "heap", true, "The shim heap, all 4 routines are required together"},
    {Group::kMemory, "memory", false, "Memory copy and fill routines"},
    {Group::kString, "string", false, "C, Win32 and UTF-16 string routines"},
    {Group::kMath, "math", false, "Floating point math and text conversion routines"},
    {Group::kThreading, "threading", false, "Fiber routines"},
    {Group::kXD3D, "xd3d", false, "XD3D device routines, run by the device of the title", true},
    {Group::kPrivateHeap, "private_heap", false,
     "Heap creation and destruction with private memory", true},
}};

inline constexpr auto kRegistry = std::to_array<Entry>(
    {{"CreateFileA", Group::kFile, Flag::kNone, "Opens or creates a file"},
     {"ReadFile", Group::kFile, Flag::kNone, "Reads from an open file handle"},
     {"WriteFile", Group::kFile, Flag::kNone, "Writes to an open file handle"},
     {"SetFilePointer", Group::kFile, Flag::kNone,
      "Moves the file position with a 32 bit distance"},
     {"GetFileSize", Group::kFile, Flag::kNone, "Returns the low 32 bits of a file size"},
     {"GetFileSizeEx", Group::kFile, Flag::kNone, "Returns the 64 bit file size"},
     {"SetEndOfFile", Group::kFile, Flag::kNone, "Truncates a file at the current position"},
     {"FlushFileBuffers", Group::kFile, Flag::kNone, "Writes the buffered data of a file to disk"},
     {"DeleteFileA", Group::kFile, Flag::kNone, "Deletes a file"},
     {"CloseHandle", Group::kFile, Flag::kNone, "Closes a file or search handle"},
     {"FindFirstFileA", Group::kFile, Flag::kNone, "Begins a directory search"},
     {"FindNextFileA", Group::kFile, Flag::kNone, "Returns the next directory search result"},
     {"FindClose", Group::kFile, Flag::kNone, "Ends a directory search"},
     {"CreateDirectoryA", Group::kFile, Flag::kNone, "Creates a directory"},
     {"MoveFileA", Group::kFile, Flag::kNone, "Renames a file or directory"},
     {"SetFileAttributesA", Group::kFile, Flag::kStub,
      "Returns success without setting attributes"},
     {"GetFileAttributesA", Group::kFile, Flag::kNone, "Returns file attributes"},
     {"GetFileAttributesExA", Group::kFile, Flag::kNone, "Returns extended file attribute data"},
     {"SetFilePointerEx", Group::kFile, Flag::kNone,
      "Moves the file position with a 64 bit distance"},
     {"SetFileTime", Group::kFile, Flag::kNone,
      "Sets the creation, access and write times of a file"},
     {"CompareFileTime", Group::kFile, Flag::kNone, "Compares 2 file times"},
     {"CopyFileA", Group::kFile, Flag::kNone, "Copies a file"},
     {"RemoveDirectoryA", Group::kFile, Flag::kNone, "Removes an empty directory"},
     {"GetFileType", Group::kFile, Flag::kNone, "Returns the type of a file handle"},
     {"RtlAllocateHeap", Group::kHeap, Flag::kRequiresHeap,
      "Allocates memory, honors the zero flag"},
     {"RtlFreeHeap", Group::kHeap, Flag::kRequiresHeap, "Frees an allocation"},
     {"RtlSizeHeap", Group::kHeap, Flag::kRequiresHeap,
      "Returns the requested size of an allocation"},
     {"RtlReAllocateHeap", Group::kHeap, Flag::kRequiresHeap,
      "Resizes an allocation in place or by copy"},
     {"RtlCreateHeap", Group::kPrivateHeap, Flag::kNone, "Creates a heap with private memory",
      "PrivateHeap", 0x3F},
     {"RtlDestroyHeap", Group::kPrivateHeap, Flag::kNone, "Destroys a heap and frees its memory",
      "PrivateHeap", 0x01},
     {"memcpy", Group::kMemory, Flag::kNone, "Copies memory"},
     {"memmove", Group::kMemory, Flag::kNone, "Copies overlapping memory"},
     {"memset", Group::kMemory, Flag::kNone, "Fills memory"},
     {"memchr", Group::kMemory, Flag::kNone, "Finds a byte in memory"},
     {"XMemCpy", Group::kMemory, Flag::kNone, "Copies memory"},
     {"XMemSet", Group::kMemory, Flag::kNone, "Fills memory"},
     {"XMemSet128", Group::kMemory, Flag::kNone, "Fills memory with a byte value"},
     {"memset_vmx", Group::kMemory, Flag::kNone, "Fills memory with a byte value"},
     {"memcpy_s", Group::kMemory, Flag::kNone, "Copies memory with a size check"},
     {"memmove_s", Group::kMemory, Flag::kNone, "Copies overlapping memory with a size check"},
     {"strncmp", Group::kString, Flag::kNone, "Compares 2 strings up to a length"},
     {"strncpy", Group::kString, Flag::kNone, "Copies a string up to a length"},
     {"strchr", Group::kString, Flag::kNone, "Finds a character in a string"},
     {"strstr", Group::kString, Flag::kNone, "Finds a substring"},
     {"strrchr", Group::kString, Flag::kNone, "Finds the last occurrence of a character"},
     {"strtok", Group::kString, Flag::kNone, "Splits a string into tokens"},
     {"_stricmp", Group::kString, Flag::kNone, "Compares 2 strings ignoring case"},
     {"strcpy_s", Group::kString, Flag::kNone, "Copies a string with a size check"},
     {"lstrlenA", Group::kString, Flag::kNone, "Returns the length of a string"},
     {"lstrcpyA", Group::kString, Flag::kNone, "Copies a string"},
     {"lstrcpynA", Group::kString, Flag::kNone, "Copies a string up to a length"},
     {"lstrcatA", Group::kString, Flag::kNone, "Appends a string"},
     {"lstrcmpiA", Group::kString, Flag::kNone, "Compares 2 strings ignoring case"},
     {"wcslen", Group::kString, Flag::kNone, "Returns the length of a UTF-16 string"},
     {"wcscmp", Group::kString, Flag::kNone, "Compares 2 UTF-16 strings"},
     {"wcsncmp", Group::kString, Flag::kNone, "Compares 2 UTF-16 strings up to a length"},
     {"wcscoll", Group::kString, Flag::kNone, "Compares 2 UTF-16 strings by collation"},
     {"wcschr", Group::kString, Flag::kNone, "Finds a character in a UTF-16 string"},
     {"wcsrchr", Group::kString, Flag::kNone, "Finds the last occurrence in a UTF-16 string"},
     {"wcscpy", Group::kString, Flag::kNone, "Copies a UTF-16 string"},
     {"wcsncpy", Group::kString, Flag::kNone, "Copies a UTF-16 string up to a length"},
     {"wcsncpy_s", Group::kString, Flag::kNone, "Copies a UTF-16 string with a size check"},
     {"wcsstr", Group::kString, Flag::kNone, "Finds a UTF-16 substring"},
     {"atan2", Group::kMath, Flag::kNone, "Returns the arc tangent of y over x"},
     {"atof", Group::kMath, Flag::kNone,
      "Parses a floating point number, independent of the locale"},
     {"ConvertThreadToFiber", Group::kThreading, Flag::kNone,
      "Turns the calling thread into a fiber"},
     {"ConvertFiberToThread", Group::kThreading, Flag::kNone,
      "Turns the calling fiber back into a thread"},
     {"CreateFiber", Group::kThreading, Flag::kNone, "Creates a fiber"},
     {"DeleteFiber", Group::kThreading, Flag::kNone, "Deletes a fiber"},
     {"SwitchToFiber", Group::kThreading, Flag::kNone, "Switches to another fiber"},
     {"Direct3D_CreateDevice", Group::kXD3D, Flag::kNone, "Creates the device", "", 0x3F},
     {"D3D__InitializeHardwareDevice", Group::kXD3D, Flag::kNone, "Starts the GPU of a new device",
      "", 0x03},
     {"D3D__UninitializeDevice", Group::kXD3D, Flag::kNone, "Stops the GPU of the device", "",
      0x01},
     {"D3D__XenonGpu_Initialize", Group::kXD3D, Flag::kNone,
      "Sets the default registers of the device", "", 0x01},
     {"D3D__InitializePresentationParameters", Group::kXD3D, Flag::kNone,
      "Creates the buffers of the device", "", 0x03},
     {"D3D__InitializeApiState", Group::kXD3D, Flag::kNone, "Sets every state to its default", "",
      0x01},
     {"D3DDevice_Reset", Group::kXD3D, Flag::kNone, "Applies new present parameters", "", 0x03},
     {"D3DDevice_AcquireThreadOwnership", Group::kXD3D, Flag::kNone,
      "Gives the device to the calling thread", "ThreadOwnership", 0x01},
     {"D3DDevice_ReleaseThreadOwnership", Group::kXD3D, Flag::kNone,
      "Releases the device from the calling thread", "ThreadOwnership", 0x01},
     {"D3DDevice_BlockUntilIdle", Group::kXD3D, Flag::kNone, "Waits for the GPU", "", 0x01},
     {"D3DDevice_InsertFence", Group::kXD3D, Flag::kNone, "Inserts a fence", "Fence", 0x01},
     {"D3DDevice_BlockOnFence", Group::kXD3D, Flag::kNone, "Waits for the GPU to pass a fence",
      "Fence", 0x01},
     {"D3DDevice_IsFencePending", Group::kXD3D, Flag::kNone, "Returns whether a fence is pending",
      "Fence", 0x01},
     {"D3DDevice_SetRingBufferParameters", Group::kXD3D, Flag::kNone,
      "Sets the size of the command ring", "", 0x03},
     {"D3D__RingBufferDeviceAllocate", Group::kXD3D, Flag::kNone, "Allocates the command ring", "",
      0x0F},
     {"D3D__CDevice__KickOff", Group::kXD3D, Flag::kNone, "Submits the written commands to the GPU",
      "", 0x01},
     {"D3D__CDevice__AddCallsToPrimaryBuffer", Group::kXD3D, Flag::kNone,
      "Adds command buffers to the ring", "", 0x07},
     {"D3D__CDevice__BlockOnFence", Group::kXD3D, Flag::kNone, "Waits for a fence", "", 0x1F},
     {"D3D__CDevice__BlockOnSecondaryPosition", Group::kXD3D, Flag::kNone,
      "Waits for a position in a command buffer", "", 0x07},
     {"D3D__CBlocker__Check", Group::kXD3D, Flag::kNone, "Checks a blocked wait", "", 0x01},
     {"D3DDevice_AddRef", Group::kXD3D, Flag::kNone, "Adds a reference to the device",
      "DeviceReference", 0x01},
     {"D3DDevice_Release", Group::kXD3D, Flag::kNone, "Removes a reference from the device",
      "DeviceReference", 0x01},
     {"D3DResource_AddRef", Group::kXD3D, Flag::kNone, "Adds a reference to a resource",
      "ResourceReference", 0x01},
     {"D3DResource_Release", Group::kXD3D, Flag::kNone, "Removes a reference from a resource",
      "ResourceReference", 0x01},
     {"D3DResource_Destroy", Group::kXD3D, Flag::kNone, "Destroys a resource", "", 0x01},
     {"D3D__DestroyResource", Group::kXD3D, Flag::kNone, "Destroys a resource", "", 0x01},
     {"D3DResource_Unlock", Group::kXD3D, Flag::kNone, "Ends the writes to a resource", "", 0x07},
     {"D3DResource_GetType", Group::kXD3D, Flag::kNone, "Returns the type of a resource", "", 0x01},
     {"D3D__ResetAllState", Group::kXD3D, Flag::kNone, "Sets every state to its default", "", 0x03},
     {"D3D__SetSurfaceInfo", Group::kXD3D, Flag::kNone,
      "Writes the surface registers of the targets", "", 0x03},
     {"D3DDevice_SetViewport", Group::kXD3D, Flag::kNone, "Sets the viewport", "Viewport", 0x03},
     {"D3DDevice_GetViewport", Group::kXD3D, Flag::kNone, "Returns the viewport", "Viewport", 0x03},
     {"D3DDevice_SetScissorRect", Group::kXD3D, Flag::kNone, "Sets the scissor rectangle",
      "ScissorRect", 0x03},
     {"D3DDevice_GetScissorRect", Group::kXD3D, Flag::kNone, "Returns the scissor rectangle",
      "ScissorRect", 0x03},
     {"D3DDevice_SetClipPlane", Group::kXD3D, Flag::kNone, "Sets a user clip plane", "ClipPlane",
      0x07},
     {"D3DDevice_GetClipPlane", Group::kXD3D, Flag::kNone, "Returns a user clip plane", "ClipPlane",
      0x07},
     {"D3DDevice_SetRenderTarget", Group::kXD3D, Flag::kNone, "Sets a render target",
      "RenderTarget", 0x07},
     {"D3DDevice_GetRenderTarget", Group::kXD3D, Flag::kNone, "Returns a render target",
      "RenderTarget", 0x03},
     {"D3DDevice_SetDepthStencilSurface", Group::kXD3D, Flag::kNone,
      "Sets the depth stencil surface", "DepthStencilSurface", 0x03},
     {"D3DDevice_GetDepthStencilSurface", Group::kXD3D, Flag::kNone,
      "Returns the depth stencil surface", "DepthStencilSurface", 0x01},
     {"D3DDevice_SetVertexShader", Group::kXD3D, Flag::kNone, "Sets the vertex shader",
      "VertexShader", 0x03},
     {"D3DDevice_GetVertexShader", Group::kXD3D, Flag::kNone, "Returns the vertex shader",
      "VertexShader", 0x03},
     {"D3DDevice_SetPixelShader", Group::kXD3D, Flag::kNone, "Sets the pixel shader", "PixelShader",
      0x03},
     {"D3DDevice_GetPixelShader", Group::kXD3D, Flag::kNone, "Returns the pixel shader",
      "PixelShader", 0x03},
     {"D3DDevice_SetVertexDeclaration", Group::kXD3D, Flag::kNone, "Sets the vertex declaration",
      "VertexDeclaration", 0x03},
     {"D3DDevice_GetVertexDeclaration", Group::kXD3D, Flag::kNone, "Returns the vertex declaration",
      "VertexDeclaration", 0x01},
     {"D3DDevice_SetIndices", Group::kXD3D, Flag::kNone, "Sets the index buffer", "Indices", 0x03},
     {"D3DDevice_GetIndices", Group::kXD3D, Flag::kNone, "Returns the index buffer", "Indices",
      0x01},
     {"D3DDevice_SetTexture", Group::kXD3D, Flag::kNone, "Sets the texture of a sampler", "Texture",
      0x0F},
     {"D3DDevice_GetTexture", Group::kXD3D, Flag::kNone, "Returns the texture of a sampler",
      "Texture", 0x03},
     {"D3DDevice_SetStreamSource", Group::kXD3D, Flag::kNone, "Sets the buffer of a vertex stream",
      "StreamSource", 0x3F},
     {"D3DDevice_GetStreamSource", Group::kXD3D, Flag::kNone,
      "Returns the buffer of a vertex stream", "StreamSource", 0x0F},
     {"D3DDevice_UnsetAll", Group::kXD3D, Flag::kNone, "Unbinds every resource", "", 0x01},
     {"D3DDevice_Clear", Group::kXD3D, Flag::kNone, "Clears the targets", "", 0xDF, 0x1},
     {"D3DDevice_ClearF", Group::kXD3D, Flag::kNone, "Clears the targets to a float color", "",
      0x2F, 0x1},
     {"D3DDevice_DrawVertices", Group::kXD3D, Flag::kNone, "Draws vertices", "", 0x0F},
     {"D3DDevice_DrawIndexedVertices", Group::kXD3D, Flag::kNone, "Draws indexed vertices", "",
      0x1F},
     {"D3DDevice_DrawVerticesUP", Group::kXD3D, Flag::kNone, "Draws vertices from guest memory", "",
      0x1F},
     {"D3DDevice_DrawIndexedVerticesUP", Group::kXD3D, Flag::kNone,
      "Draws indexed vertices from guest memory", "", 0xFF},
     {"D3DDevice_BeginVertices", Group::kXD3D, Flag::kNone, "Returns memory for streamed vertices",
      "StreamedVertices", 0x0F},
     {"D3DDevice_EndVertices", Group::kXD3D, Flag::kNone, "Draws the streamed vertices",
      "StreamedVertices", 0x01},
     {"D3DDevice_BeginIndexedVertices", Group::kXD3D, Flag::kNone,
      "Returns memory for streamed indices and vertices", "StreamedIndexedVertices", 0xFF},
     {"D3DDevice_EndIndexedVertices", Group::kXD3D, Flag::kNone,
      "Draws the streamed indices and vertices", "StreamedIndexedVertices", 0x01},
     {"D3DDevice_BeginTiling", Group::kXD3D, Flag::kNone, "Begins predicated tiling", "Tiling",
      0x5F, 0x1},
     {"D3DDevice_EndTiling", Group::kXD3D, Flag::kNone, "Ends predicated tiling", "Tiling", 0xDF,
      0x1},
     {"D3DDevice_BeginZPass", Group::kXD3D, Flag::kNone, "Begins a Z pass", "ZPass", 0x03},
     {"D3DDevice_EndZPass", Group::kXD3D, Flag::kNone, "Ends a Z pass", "ZPass", 0x01},
     {"D3DDevice_CreateTexture", Group::kXD3D, Flag::kNone, "Creates a texture", "", 0xFF},
     {"D3D__SetTextureHeader", Group::kXD3D, Flag::kNone, "Fills the header of a texture", "",
      0xFF},
     {"D3DDevice_CreateSurface", Group::kXD3D, Flag::kNone, "Creates a surface", "", 0x1F},
     {"XGSurfaceSize", Group::kXD3D, Flag::kNone, "Returns the EDRAM size of a surface", "", 0x0F},
     {"D3DSurface_LockRect", Group::kXD3D, Flag::kNone, "Locks a surface", "", 0x0F},
     {"D3DTexture_LockRect", Group::kXD3D, Flag::kNone, "Locks a level of a texture", "", 0x1F},
     {"D3DLineTexture_LockRect", Group::kXD3D, Flag::kNone, "Locks a level of a linear texture", "",
      0x1F},
     {"D3D__Lock3DSurface", Group::kXD3D, Flag::kNone, "Locks a level of a volume texture", "",
      0x1F},
     {"D3DTexture_GetSurfaceLevel", Group::kXD3D, Flag::kNone,
      "Returns the surface of a texture level", "", 0x03},
     {"D3DSurface_GetDesc", Group::kXD3D, Flag::kNone, "Returns the format and size of a surface",
      "", 0x03},
     {"D3DTexture_GetLevelDesc", Group::kXD3D, Flag::kNone,
      "Returns the format and size of a texture level", "", 0x07},
     {"D3DVolumeTexture_GetLevelDesc", Group::kXD3D, Flag::kNone,
      "Returns the format and size of a volume texture level", "", 0x07},
     {"D3DDevice_Resolve", Group::kXD3D, Flag::kNone, "Copies a target to a texture", "", 0xFF,
      0x1},
     {"D3DXCreateTextureFromFileInMemoryEx", Group::kXD3D, Flag::kNone,
      "Creates a texture from a file in memory", "", 0xFF},
     {"D3DXCreateCubeTextureFromFileInMemoryEx", Group::kXD3D, Flag::kNone,
      "Creates a cube texture from a file in memory", "", 0xFF},
     {"D3DXFillTexture", Group::kXD3D, Flag::kNone, "Fills a texture from a function", "", 0x07},
     {"D3DDevice_CreateVertexBuffer", Group::kXD3D, Flag::kNone, "Creates a vertex buffer", "",
      0x07},
     {"D3DDevice_CreateIndexBuffer", Group::kXD3D, Flag::kNone, "Creates an index buffer", "",
      0x0F},
     {"D3DVertexBuffer_Lock", Group::kXD3D, Flag::kNone, "Locks a vertex buffer", "", 0x0F},
     {"D3DIndexBuffer_Lock", Group::kXD3D, Flag::kNone, "Locks an index buffer", "", 0x0F},
     {"D3DVertexBuffer_Unlock", Group::kXD3D, Flag::kNone, "Unlocks a vertex buffer", "", 0x01},
     {"D3DIndexBuffer_Unlock", Group::kXD3D, Flag::kNone, "Unlocks an index buffer", "", 0x01},
     {"XGOffsetResourceAddress", Group::kXD3D, Flag::kNone, "Adds a base address to a resource", "",
      0x03},
     {"D3DDevice_CreateVertexShader", Group::kXD3D, Flag::kNone, "Creates a vertex shader", "",
      0x01},
     {"D3DDevice_CreatePixelShader", Group::kXD3D, Flag::kNone, "Creates a pixel shader", "", 0x01},
     {"XGRegisterVertexShader", Group::kXD3D, Flag::kNone,
      "Fills the header of a loaded vertex shader", "", 0x03},
     {"XGRegisterPixelShader", Group::kXD3D, Flag::kNone,
      "Fills the header of a loaded pixel shader", "", 0x03},
     {"D3DDevice_CreateVertexDeclaration", Group::kXD3D, Flag::kNone,
      "Creates a vertex declaration", "", 0x01},
     {"D3DDevice_SetShaderGPRAllocation", Group::kXD3D, Flag::kNone,
      "Splits the registers between the shader stages", "", 0x0F},
     {"D3DQuery_Issue", Group::kXD3D, Flag::kNone, "Begins or ends a query", "Query", 0x03},
     {"D3DQuery_GetData", Group::kXD3D, Flag::kNone, "Returns the result of a query", "Query",
      0x0F},
     {"D3DQuery_Release", Group::kXD3D, Flag::kNone, "Removes a reference from a query", "", 0x01},
     {"D3DOcclusionQueryBatch_Issue", Group::kXD3D, Flag::kNone,
      "Ends a slot of a query batch and begins the next one", "OcclusionQueryBatch", 0x01},
     {"D3DOcclusionQueryBatch_Lock", Group::kXD3D, Flag::kNone,
      "Waits for the sample counts of a query batch", "OcclusionQueryBatch", 0x01},
     {"D3DDevice_SetScreenExtentQueryMode", Group::kXD3D, Flag::kNone,
      "Sets the mode of screen extent queries", "", 0x03},
     {"D3DDevice_Swap", Group::kXD3D, Flag::kNone, "Shows a finished frame", "", 0x07},
     {"D3DDevice_Present", Group::kXD3D, Flag::kNone, "Presents the back buffer", "", 0x01},
     {"D3DDevice_SynchronizeToPresentationInterval", Group::kXD3D, Flag::kNone,
      "Waits for the next presentation interval", "", 0x01},
     {"D3DDevice_SetVerticalBlankCallback", Group::kXD3D, Flag::kNone,
      "Sets the vertical blank callback", "", 0x03},
     {"D3DDevice_SetSwapMode", Group::kXD3D, Flag::kNone, "Sets the swap mode", "SwapMode", 0x03},
     {"D3DDevice_QuerySwapStatus", Group::kXD3D, Flag::kNone, "Returns the swap status", "SwapMode",
      0x03},
     {"D3DDevice_SetSwapCallback", Group::kXD3D, Flag::kNone, "Sets the swap callback", "SwapMode",
      0x03},
     {"D3DDevice_InsertCallback", Group::kXD3D, Flag::kNone,
      "Inserts a callback into the command buffer", "", 0x0F},
     {"D3DDevice_SetGammaRamp", Group::kXD3D, Flag::kNone, "Sets the gamma ramp", "", 0x07},
     {"D3DDevice_SetPWLGamma", Group::kXD3D, Flag::kNone, "Sets the gamma ramp of linear segments",
      "", 0x07},
     REX_DETAIL_XD3D_RENDER_STATES(REX_DETAIL_XD3D_RENDER_STATE_ENTRIES)
         REX_DETAIL_XD3D_SAMPLER_STATES(REX_DETAIL_XD3D_SAMPLER_STATE_ENTRIES)});

/**
 * @param name The name without the hook prefix.
 * @return The entry, or null when the name is not registered.
 */
constexpr const Entry* Find(std::string_view name) {
  for (const Entry& entry : kRegistry) {
    if (entry.name == name) {
      return &entry;
    }
  }
  return nullptr;
}

constexpr bool IsRegistered(std::string_view name) {
  return Find(name) != nullptr;
}

constexpr const GroupTraits& TraitsOf(Group group) {
  for (const GroupTraits& traits : kGroups) {
    if (traits.id == group) {
      return traits;
    }
  }
  return kGroups[0];
}

namespace detail {

/** Returns the registry index of a name. An unknown name fails the build. */
consteval size_t IndexOf(std::string_view name) {
  for (size_t i = 0; i < kRegistry.size(); ++i) {
    if (kRegistry[i].name == name) {
      return i;
    }
  }
  throw "the name is not in the shim registry";
}

/** True when two entries have the same FNV-1a hash. */
constexpr bool HasDuplicateNames() {
  std::array<u32, kRegistry.size()> hashes{};
  for (size_t i = 0; i < kRegistry.size(); ++i) {
    u32 hash = 0x811C9DC5u;
    for (const char c : kRegistry[i].name) {
      hash = (hash ^ static_cast<u8>(c)) * 0x01000193u;
    }
    hashes[i] = hash;
  }
  std::ranges::sort(hashes);
  return std::ranges::adjacent_find(hashes) != hashes.end();
}

constexpr bool AtomicEntriesRequireHeap() {
  for (const Entry& entry : kRegistry) {
    if (TraitsOf(entry.group).atomic && !HasFlags(entry.flags, Flag::kRequiresHeap)) {
      return false;
    }
  }
  return true;
}

constexpr bool IsEveryGroupListed() {
  for (const Entry& entry : kRegistry) {
    if (TraitsOf(entry.group).id != entry.group) {
      return false;
    }
  }
  return true;
}

}  // namespace detail

static_assert(!detail::HasDuplicateNames(), "shim registry holds a duplicate name");
static_assert(detail::AtomicEntriesRequireHeap(), "an atomic group entry lacks RequiresHeap");
static_assert(detail::IsEveryGroupListed(), "a shim entry names a group missing from kGroups");

/** The registry index of the getter of the first render state. The setter follows each getter. */
inline constexpr size_t kFirstRenderStateEntry =
    detail::IndexOf("D3DDevice_GetRenderState_AlphaBlendEnable");
/** The registry index of the getter of the first sampler state. The setter follows each getter. */
inline constexpr size_t kFirstSamplerStateEntry =
    detail::IndexOf("D3DDevice_GetSamplerState_AddressU");

}  // namespace rex::kernel::shim
