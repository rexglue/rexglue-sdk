/**
 * @file        shadergen/shader_binding_layout.h
 * @brief       Where the generated HLSL finds every input
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     The reference layout and header follow the output shape of XenosRecomp
 *              (hedge-dev and contributors, 2025, MIT license).
 */

#pragma once

#include <array>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>
#include <rex/xenos/format.h>

#include "xenos/shader/shader_container.h"

namespace rex::xenos {

/** The file name of the reference header, which is the default header of a layout. */
inline constexpr std::string_view kReferenceShaderHeaderName = "rexglue_shader.hlsli";
/** The name of the file of the arithmetic, the fetch constants and the shared constants. */
inline constexpr std::string_view kReferenceShaderArithmeticName =
    "rexglue_shader_arithmetic.hlsli";
/** The name of the file of the texture functions that read no view. */
inline constexpr std::string_view kReferenceShaderTextureName = "rexglue_shader_texture.hlsli";
/** The name of the file of the descriptor heaps and the exact texture functions. */
inline constexpr std::string_view kReferenceShaderExactTextureName =
    "rexglue_shader_exact_texture.hlsli";

/** The file name of the header of the XD3D layout. */
inline constexpr std::string_view kReferenceShaderXD3DName = "rexglue_shader_xd3d.hlsli";
/** The function that converts the words of a vertex element in the XD3D header. */
inline constexpr std::string_view kVertexInputDecoderName = "rexDecodeVertexInput";

/**
 * The HLSL forms of the macros that the texture files and the translated shaders use, each for a
 * project header that does not define it.
 */
inline constexpr std::string_view kShaderMacroDefaults =
    "#ifndef REX_OUT\n#define REX_OUT(type) out type\n#endif\n"
    "#ifndef REX_INOUT\n#define REX_INOUT(type) inout type\n#endif\n"
    "#ifndef REX_BRANCH\n#define REX_BRANCH [branch]\n#endif\n"
    "#ifndef REX_LOOP\n#define REX_LOOP [loop]\n#endif\n"
    "#ifndef REX_NOINLINE\n#define REX_NOINLINE [noinline]\n#endif\n"
    "#ifndef REX_TABLE\n#define REX_TABLE static const\n#endif\n";

/**
 * The file name of the HLSL include that `rexglue shadergen` writes from the shared constant
 * table. The arithmetic file of the reference header includes it.
 */
inline constexpr std::string_view kSharedConstantsShaderName = "shared_constants.hlsli";

/**
 * The name of the shared constant that holds the fetch constants of the texture slots. It is an
 * array of `uint4` rows that holds the six dwords of each slot one after the other, in host byte
 * order, as one copy of the fetch constant registers of the console.
 */
inline constexpr std::string_view kTextureFetchConstantsName = "g_TextureFetchConstants";

/**
 * The name of the shared constant that holds the value rows of the texture slots. It is an array
 * of `float4` rows with kTextureValueRows rows for each slot, which are the scale, the offset and
 * the limit of the four components of a fetch result.
 */
inline constexpr std::string_view kTextureValuesName = "g_TextureValues";
/** The number of rows of one slot in the shared constant `g_TextureValues`. */
inline constexpr u32 kTextureValueRows = 3;

/**
 * The name of the shared constant that holds the view indexes of the exact texture slots. It is an
 * array of `uint4` rows with three tables of one index for each slot, for the 2D, the 3D and the
 * cube textures in this order. A table has `descriptor_table_bytes / 4` slots.
 */
inline constexpr std::string_view kExactTextureIndexesName = "g_ExactTextureIndexes";

/**
 * The name of the shared constant that describes the vertex buffers a shader reads itself. It is
 * an array of `uint4` rows with one row for each location of a vertex input. The Doxygen of
 * HLSLShaderTranslator lists what a row holds.
 */
inline constexpr std::string_view kVertexElementsName = "g_VertexElements";

/** The type of one value of the shared block. */
enum class SharedConstantType : u8 {
  kFloat,
  kFloat2,
  kFloat3,
  kFloat4,
  kUint,
  kUint2,
  kUint3,
  kUint4,
  kInt,
  kInt2,
  kInt3,
  kInt4,
};

/** One named value of the shared block, which every shader of a project reads. */
struct SharedConstant {
  /** The HLSL identifier of the value, which is the member name of the C++ struct. */
  std::string name;
  /** The type of the value, or of one row of an array. */
  SharedConstantType type = SharedConstantType::kFloat;
  /** The offset in bytes from the start of the shared block. */
  u32 offset = 0;
  /** The number of rows of an array, each 16 bytes, or 0 for a single value. */
  u32 count = 0;

  bool operator==(const SharedConstant&) const = default;
};

/**
 * Returns the HLSL name of a shared constant type.
 *
 * @param type The type.
 * @return The name, for example "float3".
 */
[[nodiscard]] std::string_view GetSharedConstantTypeName(SharedConstantType type);

/**
 * Finds a shared constant type by its HLSL name.
 *
 * @param name The name, for example "uint4".
 * @param type Receives the type when the name is known.
 * @return True when the name is known.
 */
[[nodiscard]] bool FindSharedConstantType(std::string_view name, SharedConstantType& type);

/**
 * Returns the number of 32 bit components of a shared constant type.
 *
 * @param type The type.
 * @return The component count, 1 to 4.
 */
[[nodiscard]] u32 GetSharedConstantWidth(SharedConstantType type);

/**
 * Returns the size in bytes a shared constant takes in the block.
 *
 * @param constant The constant.
 * @return The size of the value, or count times 16 for an array.
 */
[[nodiscard]] u32 GetSharedConstantSize(const SharedConstant& constant);

/** One vertex shader input and the host attribute that feeds it. */
struct VertexInputBinding {
  /** The usage of the vertex element the entry matches. */
  ShaderUsage usage = ShaderUsage::kPosition;
  /** The usage index of the vertex element the entry matches. */
  u8 usage_index = 0;
  /** The format of the vertex element the title declares for the usage. */
  VertexFormat format = VertexFormat::k_32_32_32_32_FLOAT;
  /** The element is signed. A float format is never signed. */
  bool is_signed = false;
  /** The element is an integer. Clear means a normalized fraction. A float format is never one. */
  bool is_integer = false;
  /**
   * The four selectors of the element, each one of x, y, z, w, 0 or 1. They pick what the shader
   * reads for each component of a vertex fetch with format 0.
   */
  std::string swizzle = "xyzw";
  /** The byte order of the element, k8in32 or k8in16. */
  Endian128 endian = Endian128::k8in32;
  /** The Vulkan location of the host attribute. */
  u32 location = 0;
  /**
   * Text that wraps every read of the input, or empty for a plain read. The text "{value}" is
   * replaced by the converted element as a float4, "{input}" by the element in the type of the host
   * input and "{index}" by the usage index. The wrapper returns a float4.
   */
  std::string wrapper;

  bool operator==(const VertexInputBinding&) const = default;
};

/** How a vertex element reaches the shader. */
enum class VertexInputClass : u8 {
  kFloat,
  kUnsignedInteger,
  kSignedInteger,
  kUnsignedNormalized,
  kSignedNormalized,
};

/**
 * Finds a vertex format by its name, which is the enumerator name without the k_ prefix.
 *
 * @param name The name, for example "16_16" or "32_32_FLOAT".
 * @param format Receives the format.
 * @return False when the name is not a vertex format.
 */
[[nodiscard]] bool FindVertexFormat(std::string_view name, VertexFormat& format);

/**
 * @param format A vertex format.
 * @return The name FindVertexFormat takes, or empty for a format the layout does not know.
 */
[[nodiscard]] std::string_view GetVertexFormatName(VertexFormat format);

/**
 * @return The names of every vertex format the layout takes, separated by commas.
 */
[[nodiscard]] std::string GetVertexFormatNames();

/**
 * @param input A vertex input that passed CheckVertexInput.
 * @return How the element reaches the shader.
 */
[[nodiscard]] VertexInputClass GetVertexInputClass(const VertexInputBinding& input);

/**
 * @param input A vertex input with a format the layout knows.
 * @return The number of components of the format, 1 to 4.
 */
[[nodiscard]] u32 GetVertexInputComponentCount(const VertexInputBinding& input);

/**
 * @param input A vertex input with a format the layout knows.
 * @return The bits of one component, or 0 for a format whose components differ in bits.
 */
[[nodiscard]] u32 GetVertexInputComponentBits(const VertexInputBinding& input);

/**
 * @param input A vertex input with a format the layout knows.
 * @return True when the host binds the whole element as one 32 bit unsigned integer, which the
 *     shader takes apart. These are the formats 10_11_11 and 11_11_10 and the signed 2_10_10_10.
 */
[[nodiscard]] bool IsVertexInputPacked(const VertexInputBinding& input);

/**
 * @param input A vertex input with a format the layout knows.
 * @return True when the host binds the whole element as one 32 bit unsigned integer on Metal only,
 *     and the Metal entry point takes it apart into the type GetVertexInputType returns. This is
 *     the unsigned 2_10_10_10, which no Metal vertex format reads as integers.
 */
[[nodiscard]] bool IsVertexInputMetalWord(const VertexInputBinding& input);

/**
 * Returns the HLSL type of the host attribute. A 32 bit float format is `float`. A 16 bit float
 * format is `uint` with the bits of each component, an unsigned format `uint` and a signed format
 * `int`, each with one component for each component of the format. A packed element is one `uint`.
 *
 * @param input A vertex input that passed CheckVertexInput.
 * @return The type, for example "float2", "uint4" or "int".
 */
[[nodiscard]] std::string GetVertexInputType(const VertexInputBinding& input);

/**
 * Returns the format of the host attribute a vertex input reads on Direct3D 12. The format has the
 * bit layout of the element after the host has put its bytes in host order, and the type
 * GetVertexInputType returns.
 *
 * @param input A vertex input that passed CheckVertexInput.
 * @return The DXGI_FORMAT value, or 0 for a format that is not a vertex format.
 */
[[nodiscard]] u32 GetVertexInputDXGIFormat(const VertexInputBinding& input);

/**
 * Returns the format of the host attribute a vertex input reads on Vulkan, which is the same
 * format GetVertexInputDXGIFormat returns.
 *
 * @param input A vertex input that passed CheckVertexInput.
 * @return The VkFormat value, or 0 for a format that is not a vertex format.
 */
[[nodiscard]] u32 GetVertexInputVulkanFormat(const VertexInputBinding& input);

/**
 * Returns the format of the host attribute a vertex input reads on Metal. It is the format with
 * the components GetVertexInputVulkanFormat returns, or one 32 bit unsigned integer for an input
 * of IsVertexInputMetalWord.
 *
 * @param input A vertex input that passed CheckVertexInput.
 * @return The MTLVertexFormat value, or 0 for a format that is not a vertex format.
 */
[[nodiscard]] u32 GetVertexInputMetalFormat(const VertexInputBinding& input);

/**
 * The host view that the reference header reads for a texture format. The view holds the stored
 * bits after the endian swap. A unit is a texel, a row of texels that share a 32 bit word, or a
 * block of 4 by 4 texels, and each view element holds one unit.
 */
struct TextureViewFormat {
  /** The DXGI_FORMAT value. */
  u32 dxgi_format = 0;
  /** The VkFormat value. */
  u32 vulkan_format = 0;
  /** The texels of a unit along x. */
  u8 unit_width = 1;
  /** The texels of a unit along y. */
  u8 unit_height = 1;
  /** The bytes of a unit in console memory, or 0 for a format whose view holds zero bits. */
  u8 stored_bytes = 0;
  /** The bytes of a view element. */
  u8 view_bytes = 0;
};

/**
 * Returns the host view of a texture format.
 *
 * @param format The format of the fetch constant.
 * @return The view format and the units of the format.
 */
[[nodiscard]] TextureViewFormat GetTextureViewFormat(TextureFormat format);

/**
 * Checks a vertex input. A float format is neither signed nor integer. The endian 8in16 takes a
 * format with 16 bit components. A swizzle is checked after the flip of an element with the endian
 * 8in16, and selects only components the format has.
 *
 * @param input The vertex input.
 * @return An error that names what is wrong, or success.
 */
[[nodiscard]] Result<void> CheckVertexInput(const VertexInputBinding& input);

/**
 * @param input A vertex input that passed CheckVertexInput.
 * @return The four selectors of the element after the flip of an 8in16 element.
 */
[[nodiscard]] std::string GetVertexInputSelectors(const VertexInputBinding& input);

/** Vertex inputs for the one shader with a hash, replacing the table entries they name. */
struct VertexInputOverride {
  /** The container hash, ShaderContainer::GetHash. */
  u64 shader_hash = 0;
  /** The entries that replace the table entries with the same usage and usage index. */
  std::vector<VertexInputBinding> inputs;

  bool operator==(const VertexInputOverride&) const = default;
};

/** One interpolator of the fixed interface between the vertex and the pixel shader. */
struct InterpolatorSignature {
  /** The usage of the interpolator. */
  ShaderUsage usage = ShaderUsage::kTexCoord;
  /** The usage index of the interpolator. */
  u8 usage_index = 0;
  /** Declares the pixel shader input with centroid interpolation. */
  bool centroid = false;

  bool operator==(const InterpolatorSignature&) const = default;
};

/**
 * A rule that rewrites the texture fetches that store into one register of the listed shaders and
 * feed a compare. The fetch stores the coordinate it was made at, and a greater-than or
 * greater-or-equal compare of the fetched values calls the function once for each component, with
 * the coordinate and the other operand.
 */
struct CompareFetchRule {
  /** The container hashes of the shaders the rule applies to, ShaderContainer::GetHash. */
  std::vector<u64> shaders;
  /** The index of the register that the fetch stores its result in. */
  u32 register_index = 0;
  /**
   * The HLSL expression of one compare. The text "{texture}" is replaced by the texture
   * descriptor index of the fetch, "{uv}" by the normalized coordinate of the fetch as a float2,
   * "{ref}" by the component of the other operand and "{center}" by the mean coordinate of the
   * fetches of the same texture that the rules of the shader stored before the compare. The value
   * is the float result of the compare.
   */
  std::string function;
  /** Accepts a run in which the rule rewrites nothing. */
  bool allow_unused = false;

  bool operator==(const CompareFetchRule&) const = default;
};

/** One component of a float literal. */
struct LiteralComponent {
  /** The index of the float constant register that holds the literal. */
  u32 register_index = 0;
  /** The component of the register, 0 for x to 3 for w. */
  u32 component = 0;

  bool operator==(const LiteralComponent&) const = default;
};

/**
 * A rule that rewrites float literal components of the listed shaders. The expression takes the
 * place of each literal in the emitted code.
 */
struct LiteralRule {
  /** The container hashes of the shaders the rule applies to, ShaderContainer::GetHash. */
  std::vector<u64> shaders;
  /** The components the rule rewrites. */
  std::vector<LiteralComponent> literals;
  /**
   * The HLSL expression that replaces the literal. The text "{value}" is replaced by the literal as
   * an exact float.
   */
  std::string expression;
  /** Accepts a run in which the rule rewrites nothing. */
  bool allow_unused = false;

  bool operator==(const LiteralRule&) const = default;
};

/**
 * A class of textures that a shader fetches with a function of its own. The class is the part of a
 * fetch constant in gpu::fetch::kTextureClassMasks.
 */
struct TextureClassRule {
  /** The class bits of the six dwords of the fetch constant. Every other bit is 0. */
  std::array<u32, 6> words = {};
  /** The container hashes of the shaders the class applies to, or empty for every shader. */
  std::vector<u64> shaders;
  /** The fetch constants the class applies to, or empty for every fetch constant. */
  std::vector<u32> slots;
  /** Accepts a run in which no shader fetches from a slot of the class. */
  bool allow_unused = false;

  bool operator==(const TextureClassRule&) const = default;
};

/**
 * A rule that selects exact texture reads for fetch constants of shaders. Every texture
 * instruction of such a slot in such a shader is exact.
 */
struct ExactTextureRule {
  /** The container hashes of the shaders the rule applies to, or empty for every shader. */
  std::vector<u64> shaders;
  /** The fetch constants the rule applies to, or empty for every fetch constant. */
  std::vector<u32> slots;
  /** Accepts a run in which no shader reads a texture of a slot of the rule. */
  bool allow_unused = false;

  bool operator==(const ExactTextureRule&) const = default;
};

/**
 * A rule that selects fetch constant slots of shaders. A fetch of such a slot reads with a host
 * sampler and applies the fetch constant and the coordinate rules of the console in shader code. A
 * slot of an exact texture rule is exact.
 */
struct FetchConstantTextureRule {
  /** The container hashes of the shaders the rule applies to, or empty for every shader. */
  std::vector<u64> shaders;
  /** The fetch constants the rule applies to, or empty for every fetch constant. */
  std::vector<u32> slots;
  /** Accepts a run in which no shader reads a texture of a slot of the rule. */
  bool allow_unused = false;

  bool operator==(const FetchConstantTextureRule&) const = default;
};

/**
 * A rule that selects value slots of shaders. A sampling fetch of such a slot multiplies the host
 * sample by the scale row of the slot, adds the offset row and returns no less than the limit row.
 * An exact slot is not a value slot.
 */
struct ValueTextureRule {
  /** The container hashes of the shaders the rule applies to, or empty for every shader. */
  std::vector<u64> shaders;
  /** The fetch constants the rule applies to, or empty for every fetch constant. */
  std::vector<u32> slots;
  /** Accepts a run in which no shader fetches from a slot of the rule. */
  bool allow_unused = false;

  bool operator==(const ValueTextureRule&) const = default;
};

/** Where one stage finds its float constants. */
struct StageConstantBlock {
  /** The member of the push constant struct that holds the address of the block (Vulkan). */
  std::string push_member;
  /** The name of the constant buffer (Direct3D 12). */
  std::string block_name;
  /** The constant buffer register and space (Direct3D 12), for example "b0, space4". */
  std::string cbuffer_register;

  bool operator==(const StageConstantBlock&) const = default;
};

/** The arguments DXC gets for one target, after the ones the tool fixes. */
struct CompileArguments {
  /** Arguments for every shader. */
  std::vector<std::string> arguments;
  /** Arguments for vertex shaders only, after `arguments`. */
  std::vector<std::string> vertex_arguments;
  /** Arguments for pixel shaders only, after `arguments`. */
  std::vector<std::string> pixel_arguments;

  bool operator==(const CompileArguments&) const = default;
};

/**
 * The arguments Apple's Metal compiler gets for a shader, the TOML table `[compile.metal]`. The
 * three lists follow the arguments the tool fixes.
 */
struct MetalCompileArguments {
  /** Arguments for every shader. */
  std::vector<std::string> arguments;
  /** Arguments for vertex shaders only, after `arguments`. */
  std::vector<std::string> vertex_arguments;
  /** Arguments for pixel shaders only, after `arguments`. */
  std::vector<std::string> pixel_arguments;
  /** The language standard, the value of -std. */
  std::string standard = "metal3.0";
  /** The lowest OS version the libraries run on, the value of the version-min argument. */
  std::string minimum_os = "13.0";
  /** The SDK xcrun selects: macosx, iphoneos or iphonesimulator. */
  std::string sdk = "macosx";

  bool operator==(const MetalCompileArguments&) const = default;
};

/**
 * Where the Metal entry point of an emitted shader finds its inputs, the TOML table `[metal]`. The
 * address buffer holds the three 64 bit addresses of the constant blocks, in the order of the push
 * constant struct. Each heap is an argument buffer that holds one array of textures or samplers.
 */
struct MetalBindings {
  /** The name of the vertex or fragment function. The vertex function writes no point size. */
  std::string entry = "shaderMain";
  /** The buffer index of the addresses of the constant blocks. */
  u32 address_buffer = 0;
  /** The buffer indexes of the heaps of float views. */
  u32 texture_2d_heap = 1;
  u32 texture_3d_heap = 2;
  u32 texture_cube_heap = 3;
  u32 texture_2d_array_heap = 4;
  /** The buffer index of the sampler heap. */
  u32 sampler_heap = 5;
  /** The buffer indexes of the heaps of integer views, which exact slots read. */
  u32 exact_texture_2d_heap = 6;
  u32 exact_texture_3d_heap = 7;
  u32 exact_texture_cube_heap = 8;
  u32 exact_texture_2d_array_heap = 9;
  /**
   * The name of the second function of a vertex shader, which also writes the point size. Empty
   * leaves the function out.
   */
  std::string point_entry = "shaderMainPoints";

  bool operator==(const MetalBindings&) const = default;
};

/** The accuracy of one group of operations of the emitted shaders. */
enum class Accuracy : u8 {
  kFast,  /**< Host operations and host samplers, results can differ from the console. */
  kExact, /**< The results of the console. */
};

/** TOML table `[accuracy]`, each key "fast" or "exact", default fast. */
struct AccuracyConfig {
  /** Fast computes with host float operations and gives a precise position output. */
  Accuracy vertex_math = Accuracy::kFast;
  Accuracy pixel_math = Accuracy::kFast;
  /**
   * Fast reads with one host sample instruction, except for the slots of `exact_texture_rules`, the
   * slots of `fetch_constant_texture_rules` and the slots that the shader reads with getWeights.
   * Exact reads integer views of the stored bits with no host sampler.
   */
  Accuracy textures = Accuracy::kFast;

  bool operator==(const AccuracyConfig&) const = default;
};

/**
 * Where the generated HLSL finds every input. The translator knows what a shader does and this
 * value names where each input is, so one shader can be built for several hosts. The Doxygen of
 * HLSLShaderTranslator lists the names the emitted code expects from the header.
 */
struct ShaderBindingLayout {
  /**
   * The header the emitted file includes. With the name of the reference header, a file without
   * texture instructions includes kReferenceShaderArithmeticName in its place, and a file without
   * an exact texture slot includes kReferenceShaderTextureName.
   */
  std::string header = std::string(kReferenceShaderHeaderName);

  /** The accuracy of the emitted shaders, the TOML table `[accuracy]`. */
  AccuracyConfig accuracy;
  /**
   * Leaves out what the shader does not require, which is registers and components nothing reads,
   * constants nothing uses, and the temporaries of an instruction that writes one value. The
   * results are the same. False emits every instruction the way the hardware executes it, for
   * comparing.
   */
  bool trim_output = true;

  /** The float constants of the vertex stage. */
  StageConstantBlock vertex_constants;
  /** The float constants of the pixel stage. */
  StageConstantBlock pixel_constants;

  /** The member of the push constant struct that holds the address of the shared block. */
  std::string shared_push_member = "SharedConstants";
  /** The name of the shared constant buffer (Direct3D 12). */
  std::string shared_block_name = "SharedConstants";
  /** The constant buffer register and space of the shared block (Direct3D 12). */
  std::string shared_cbuffer_register = "b2, space4";
  /**
   * The size in bytes of one table of descriptor indexes in the shared block. The tables for the
   * 2D, 3D and cube textures and the table for the samplers follow each other from offset 0, each
   * with one 4 byte slot per fetch constant. An exact slot reads its texture indexes from
   * `g_ExactTextureIndexes` in place of the first three tables, and the reference header reads no
   * sampler index for it.
   */
  u32 descriptor_table_bytes = 64;

  /** The macro that tests a bool constant by its index in the file of 256 bools. */
  std::string bool_macro = "BOOL_BIT";
  /**
   * The expression for the loop constant with an index that the shader does not define as a
   * literal, as an int4 expression. The text "{index}" is replaced by the register index. Empty
   * means a shader that reads such a loop constant is refused.
   */
  std::string loop_constant_expression;

  /**
   * Adds the alpha test at the end of a pixel shader, as a call of `rexAlphaTest` with the alpha
   * of the first color output.
   */
  bool alpha_test = true;

  /**
   * Builds each pixel shader with the alpha test a second time without it. The shader cache then
   * holds both objects. It requires alpha_test.
   */
  bool alpha_test_variants = false;

  /**
   * Adds the half pixel offset at the end of a vertex shader. The offset reads the shared constant
   * `g_HalfPixelOffset`.
   */
  bool half_pixel_offset = true;

  /**
   * The float4 expression for the register that the shader header names for the pixel position.
   * The names iPos and iFace are the position and the front face inputs of the pixel shader.
   */
  std::string pixel_position_expression =
      "float4((iPos.xy - 0.5) * float2(iFace ? 1.0 : -1.0, 1.0), 0.0, 0.0)";

  /**
   * The values of the shared block that follow the descriptor index tables. `rexglue shadergen`
   * writes an HLSL include and a C++ header from this table.
   */
  std::vector<SharedConstant> shared_constants;

  /** The names the layout file gives shaders, by container hash. */
  std::map<u64, std::string> shader_names;

  /** The rules that rewrite a fetch that feeds a compare, in the order they are tried. */
  std::vector<CompareFetchRule> compare_fetch;

  /** The rules that rewrite float literals, in the order they are tried. */
  std::vector<LiteralRule> literal_rules;

  /** The slots with exact texture reads when `accuracy.textures` is kFast. */
  std::vector<ExactTextureRule> exact_texture_rules;

  /** The fetch constant slots when `accuracy.textures` is kFast. */
  std::vector<FetchConstantTextureRule> fetch_constant_texture_rules;

  /** The slots whose fetches apply the rows of `g_TextureValues`. */
  std::vector<ValueTextureRule> value_texture_rules;

  /**
   * The texture classes with a function of their own, in the order the shader compares them. They
   * apply to exact slots.
   */
  std::vector<TextureClassRule> texture_classes;
  /** The highest number of classes that one fetch constant of one shader gets functions for. */
  u32 texture_class_limit = 4;

  /** The vertex declaration all shaders share, from usage and usage index to host attribute. */
  std::vector<VertexInputBinding> vertex_inputs;
  /**
   * True when the layout file declares the `[[vertex_input]]` table. A run over a folder checks
   * that a shader fetches each entry of a declared table.
   */
  bool declares_vertex_inputs = false;
  /** The formats that rexDecodeVertexInput converts. Empty converts every vertex format. */
  std::vector<VertexFormat> vertex_formats;
  /** Per shader replacements of entries of `vertex_inputs`. */
  std::vector<VertexInputOverride> vertex_input_overrides;

  /** The interpolators every vertex shader writes and every pixel shader can read. */
  std::vector<InterpolatorSignature> interpolators;

  /** Builds each GeometryShaderType into the shader cache. */
  bool geometry_shaders = false;

  /** The DXC profile of a vertex shader. */
  std::string vertex_profile = "vs_6_0";
  /** The DXC profile of a pixel shader. */
  std::string pixel_profile = "ps_6_0";
  /** The arguments of the DXIL compile. */
  CompileArguments dxil;
  /** The arguments of the SPIR-V compile, which the tool starts with -spirv. */
  CompileArguments spirv;
  /** The arguments of the Metal compile. */
  MetalCompileArguments metal_compile;

  /** The inputs of the Metal entry point. */
  MetalBindings metal;

  /**
   * Finds the host attribute for a vertex shader input.
   *
   * @param shader_hash The hash of the shader, which selects overrides.
   * @param usage The usage of the vertex element.
   * @param usage_index The usage index of the vertex element.
   * @return The override entry if one names the usage, otherwise the table entry, otherwise null.
   */
  [[nodiscard]] const VertexInputBinding* FindVertexInput(u64 shader_hash, ShaderUsage usage,
                                                          u8 usage_index) const;

  /**
   * Finds a shared constant by name.
   *
   * @param name The HLSL identifier.
   * @return The entry, or null when the table has none with this name.
   */
  [[nodiscard]] const SharedConstant* FindSharedConstant(std::string_view name) const;

  bool operator==(const ShaderBindingLayout&) const = default;
};

/**
 * Checks the shared constant table of a layout. The names are distinct HLSL identifiers, every
 * offset is a multiple of 4, a single value does not cross a 16 byte row, an array starts at a
 * multiple of 16, no two entries overlap, and no entry reaches into the descriptor index tables.
 *
 * @param layout The layout.
 * @return An error that names the entry that is wrong, or success.
 */
[[nodiscard]] Result<void> CheckSharedConstants(const ShaderBindingLayout& layout);

/**
 * Returns the number of texture slots whose six fetch constant dwords fit in the rows of the
 * shared constant `g_TextureFetchConstants`.
 *
 * @param layout The layout.
 * @return The slot count, or 0 when the table has no such entry or the entry is not an array.
 */
[[nodiscard]] u32 GetTextureFetchSlotCount(const ShaderBindingLayout& layout);

/**
 * Adds the shared constant `g_TextureValues` for the value texture rules of a layout, after every
 * other shared constant. It holds the slots up to the highest one a rule lists, or every slot of a
 * descriptor index table when a rule lists none. A layout without a rule or with the constant
 * stays as it is.
 *
 * @param layout The layout.
 */
void AddTextureValueConstant(ShaderBindingLayout& layout);

/**
 * Returns the number of texture slots whose rows fit in the shared constant `g_TextureValues`.
 *
 * @param layout The layout.
 * @return The slot count, or 0 when the table has no such entry.
 */
[[nodiscard]] u32 GetTextureValueSlotCount(const ShaderBindingLayout& layout);

/**
 * Returns the layout that reproduces the shape of the XenosRecomp output.
 *
 * The shared constant table holds the entries the emitted code reads by name. The entry
 * `g_TextureFetchConstants` holds the fetch constants of 16 slots, which texture fetches read, and
 * `g_ExactTextureIndexes` the view indexes of 16 exact slots. The entry `g_VertexElements` has
 * the rows of locations 0 to 15. A vertex shader computes the vertex
 * index of the console as `SV_VertexID` plus `g_VertexIndexOffset`, cut to 24 bits and limited to
 * the range from `g_VertexIndexMin` to `g_VertexIndexMax`. The host sets the three entries from the
 * index offset and the index limits of the draw. On Vulkan `SV_VertexID` includes the base vertex
 * and the first vertex of the host draw, and the host subtracts them from `g_VertexIndexOffset`. On
 * Direct3D 12 `SV_VertexID` includes neither.
 *
 * The entries `g_PointSize`, `g_PointSizeMin` and `g_PointSizeMax` are point sizes in 1/8 pixel,
 * which the host copies from the point size registers of the draw. `g_PointSize` is the width field
 * of PA_SU_POINT_SIZE, the size of a point whose vertex shader writes none. The other two are the
 * fields of PA_SU_POINT_MINMAX, the limits of a size the shader writes.
 */
[[nodiscard]] ShaderBindingLayout MakeReferenceLayout();

/**
 * Returns the layout of the shaders that an XD3D renderer draws with. Every vertex input
 * arrives as four words, which rexDecodeVertexInput converts by the type word of the vertex
 * declaration, and the header is rexglue_shader_xd3d.hlsli.
 */
[[nodiscard]] ShaderBindingLayout MakeXD3DLayout();

/**
 * Returns a vertex input of the XD3D layout.
 *
 * @param usage The usage of the vertex element.
 * @param index The usage index of the vertex element.
 * @param location The location, from 0 to 15.
 */
[[nodiscard]] VertexInputBinding MakeXD3DVertexInput(ShaderUsage usage, u8 index, u32 location);

/** The geometry shaders of the XD3D layout. The header selects the shader by the value. */
enum class GeometryShaderType : u8 {
  kPoint = 1,         /**< Expands a point of the vertex shader output into a square. */
  kRectangle = 2,     /**< Expands a rectangle list triangle into its rectangle. */
  kClipPlane = 3,     /**< Clips a triangle by the user clip planes. */
  kClipPlaneLine = 4, /**< Clips a line by the user clip planes. */
  /** Expands a point whose center is inside every user clip plane into a square. */
  kClipPlanePoint = 5,
};

/** Returns the source of a geometry shader for a layout. */
[[nodiscard]] std::string RenderGeometryShader(const ShaderBindingLayout& layout,
                                               GeometryShaderType type);

/** One file of the reference shader header. */
struct ReferenceShaderFile {
  /** The name that an include directive takes. */
  std::string_view name;
  std::string_view text;
};

/**
 * Returns the files of the reference shader header. The file named kReferenceShaderHeaderName
 * includes three of the others. The arithmetic file requires no other file than the shared
 * constants, the texture file includes the arithmetic file and the exact texture file includes the
 * texture file. The XD3D file includes the file named kReferenceShaderHeaderName, except in a
 * geometry shader and in a full screen shader.
 */
[[nodiscard]] std::span<const ReferenceShaderFile> GetReferenceShaderFiles();

/**
 * Returns the name of the HLSL semantic and variable stem of a usage, for example "TEXCOORD" and
 * "TexCoord".
 *
 * @param usage The usage to name.
 * @param semantic Receives the upper case semantic name, or an empty name for a usage that is
 *     not known.
 * @param stem Receives the camel case stem used in variable names, or an empty stem for a usage
 *     that is not known.
 * @return False when the usage is not one of the usages of a shader container.
 */
bool GetUsageNames(ShaderUsage usage, std::string_view& semantic, std::string_view& stem);

}  // namespace rex::xenos
