/**
 * @file        xenos/shader/shader_binding_layout.h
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

#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "xenos/shader/shader_container.h"

namespace rex::xenos {

/** The file name of the reference header, which is the default header of a layout. */
inline constexpr std::string_view kReferenceShaderHeaderName = "rexglue_shader.hlsli";

/** One vertex shader input and the host attribute that feeds it. */
struct VertexInputBinding {
  /** The usage of the vertex element the entry matches. */
  ShaderUsage usage = ShaderUsage::kPosition;
  /** The usage index of the vertex element the entry matches. */
  u8 usage_index = 0;
  /**
   * The HLSL type of the host attribute, for example "float4" or "uint4". A type that starts with
   * "uint" or "int" is read with asfloat when `wrapper` is empty.
   */
  std::string type = "float4";
  /** The Vulkan location of the host attribute. */
  u32 location = 0;
  /**
   * Text that wraps every read of the input, or empty for a plain read. The text "{value}" is
   * replaced by the input and "{index}" by the usage index. The wrapper returns a float4.
   */
  std::string wrapper;
  /** The specialization mask bits a shader reads when it reads this input. */
  u32 spec_mask = 0;

  bool operator==(const VertexInputBinding&) const = default;
};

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
 * A rule that rewrites the texture fetches of one sampler that feed a compare. The fetch stores
 * the coordinate it was made at, and a greater-than or greater-or-equal compare of the fetched
 * values calls the function once for each component, with the coordinate and the other operand.
 */
struct CompareFetchRule {
  /** The name of the sampler in the shader container. */
  std::string sampler;
  /**
   * The HLSL expression of one compare. The text "{texture}" is replaced by the texture
   * descriptor index of the sampler, "{uv}" by the coordinate of the fetch as a float2 and
   * "{ref}" by the component of the other operand. The value is the float result of the compare.
   */
  std::string function;
  /** Accepts a run in which the rule rewrites nothing. */
  bool allow_unused = false;

  bool operator==(const CompareFetchRule&) const = default;
};

/** The stages a literal rule applies to. */
enum class LiteralRuleStage : u8 { kAny, kVertex, kPixel };

/**
 * A rule that rewrites the float literals of a shader. A literal is matched by its 32 bit pattern
 * or by being near an anchor, and the expression takes its place in the emitted code.
 */
struct LiteralRule {
  /** Applies the rule only to shaders that have a sampler with this name, or to all when empty. */
  std::string when_sampler;
  /** The stage the rule applies to. */
  LiteralRuleStage stage = LiteralRuleStage::kAny;
  /** The rule matches the literal with the 32 bit pattern in `equals`. */
  bool has_equals = false;
  /** The 32 bit pattern of the literal to match. */
  u32 equals = 0;
  /**
   * The rule matches a literal that differs from an anchor by at most `within` and is not equal to
   * it. The first anchor that matches is used.
   */
  std::vector<f32> anchors;
  /** The largest distance from an anchor. */
  f32 within = 0.0f;
  /**
   * The HLSL expression that replaces the literal. The text "{value}" is replaced by the literal as
   * an exact float, and "{anchor}" by the anchor that matched.
   */
  std::string expression;
  /** Accepts a run in which the rule rewrites nothing. */
  bool allow_unused = false;

  bool operator==(const LiteralRule&) const = default;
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
 * Where the generated HLSL finds every input. The translator knows what a shader does and this
 * value names where each input is, so one shader can be built for several hosts. The text of the
 * emitted file includes the header named by `header`, and the names the emitted code expects from
 * it are listed in the Doxygen of HlslShaderTranslator.
 */
struct ShaderBindingLayout {
  /** The header the emitted file includes. */
  std::string header = std::string(kReferenceShaderHeaderName);

  /**
   * Turns on the console arithmetic rules: a product with a zero operand is zero, the minimum and
   * maximum follow the comparison order of the hardware, a multiply and an add are not fused, the
   * reciprocal and the logarithm clamp as the hardware does, and the address register rounds as the
   * hardware does. Off, the output uses plain HLSL operators.
   */
  bool exact_arithmetic = false;
  /**
   * Leaves out what the shader does not need: registers and components nothing reads, constants
   * nothing uses, and the temporaries of an instruction that writes one value. The results are the
   * same. False emits every instruction the way the hardware executes it, for comparing.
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
   * The macro that declares the rest of the shared constant buffer, after the descriptor index
   * tables. The header defines it.
   */
  std::string shared_constants_macro = "DEFINE_SHARED_CONSTANTS";
  /**
   * The size in bytes of one table of descriptor indexes in the shared block. The tables for the
   * 2D, 3D and cube textures and the table for the samplers follow each other from offset 0, each
   * with one 4 byte slot per fetch constant.
   */
  u32 descriptor_table_bytes = 64;

  /** The macro that tests a bool constant by its index in the file of 256 bools. */
  std::string bool_macro = "BOOL_BIT";
  /** The function that returns the specialization constant mask. */
  std::string spec_constants_function = "g_SpecConstants";
  /**
   * The expression for the loop constant with an index that the shader does not define as a
   * literal, as an int4 expression. The text "{index}" is replaced by the register index. Empty
   * means a shader that reads such a loop constant is refused.
   */
  std::string loop_constant_expression;

  /** Adds the alpha test at the end of a pixel shader. */
  bool alpha_test = true;
  /** The specialization constant mask that turns the alpha test on. */
  u32 alpha_test_spec_mask = 1u << 1;
  /** The float the alpha test compares the alpha of the first colour output against. */
  std::string alpha_threshold = "g_AlphaThreshold";

  /** Adds the half pixel offset at the end of a vertex shader. */
  bool half_pixel_offset = true;
  /** The float2 that the offset is read from. */
  std::string half_pixel_offset_value = "g_HalfPixelOffset";

  /**
   * The float4 expression for the register that the shader header names for the pixel position.
   * The names iPos and iFace are the position and the front face inputs of the pixel shader.
   */
  std::string pixel_position_expression =
      "float4((iPos.xy - 0.5) * float2(iFace ? 1.0 : -1.0, 1.0), 0.0, 0.0)";

  /**
   * An HLSL expression of type float or float2 that scales the offset of a 2D texture fetch, or
   * empty for no scaling. A fetch with a non-zero offset multiplies its offset by the expression.
   * The text "{slot}" is replaced by the index of the fetch constant.
   */
  std::string fetch_offset_scale;
  /** Accepts a run in which no fetch has an offset to scale. */
  bool fetch_offset_scale_allow_unused = false;

  /**
   * An HLSL float4 expression that takes the place of the result of every texture fetch, or empty
   * to keep the result. The text "{value}" is replaced by the fetch and "{slot}" by the index of
   * the fetch constant. A weights fetch is left alone. The fetch samples once for each "{value}",
   * so an expression names it once, usually as the argument of a function of the header. A fetch
   * from the sampler of a `compare_fetch` rule gets the expression on its stored value, but the
   * compare rewrite calls the function of the rule, which samples the texture itself, so that
   * function applies any conversion the expression would.
   */
  std::string fetch_result_expression;

  /**
   * An HLSL float4 expression that each color output of a pixel shader takes at the end, after the
   * alpha test, or empty to keep the outputs. The text "{value}" is replaced by the output and
   * "{index}" by its render target index.
   */
  std::string color_output_expression;

  /**
   * An HLSL float4 expression that the position of a vertex shader takes at the end, after the half
   * pixel offset, or empty to keep it. The text "{value}" is replaced by the position.
   */
  std::string position_output_expression;

  /** The rules that rewrite a fetch that feeds a compare, in the order they are tried. */
  std::vector<CompareFetchRule> compare_fetch;

  /** The rules that rewrite float literals, in the order they are tried. */
  std::vector<LiteralRule> literal_rules;

  /** The vertex declaration all shaders share, from usage and usage index to host attribute. */
  std::vector<VertexInputBinding> vertex_inputs;
  /** Per shader replacements of entries of `vertex_inputs`. */
  std::vector<VertexInputOverride> vertex_input_overrides;

  /** The interpolators every vertex shader writes and every pixel shader can read. */
  std::vector<InterpolatorSignature> interpolators;

  /** The DXC profile of a vertex shader. */
  std::string vertex_profile = "vs_6_0";
  /** The DXC profile of a pixel shader. */
  std::string pixel_profile = "ps_6_0";
  /**
   * The DXIL profile of a shader whose specialization mask is not zero, or empty for the profile of
   * its stage. SPIR-V is not affected.
   */
  std::string variant_profile;
  /** The arguments of the DXIL compile. */
  CompileArguments dxil;
  /** The arguments of the SPIR-V compile, which the tool starts with -spirv. */
  CompileArguments spirv;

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

  bool operator==(const ShaderBindingLayout&) const = default;
};

/** Returns the layout that reproduces the shape of the XenosRecomp output. */
[[nodiscard]] ShaderBindingLayout MakeReferenceLayout();

/** Returns the text of the header that the reference layout includes. */
[[nodiscard]] std::string_view GetReferenceShaderHeader();

/**
 * Returns the name of the HLSL semantic and variable stem of a usage, for example "TEXCOORD" and
 * "TexCoord".
 *
 * @param usage The usage to name.
 * @param semantic Receives the upper case semantic name.
 * @param stem Receives the camel case stem used in variable names.
 */
void GetUsageNames(ShaderUsage usage, std::string_view& semantic, std::string_view& stem);

}  // namespace rex::xenos
