/**
 * @file        shadergen/hlsl_translator.h
 * @brief       HLSL back end of the shader translator
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 *
 * @remarks     The shape of the emitted code follows XenosRecomp
 *              (hedge-dev and contributors, 2025, MIT license).
 */

#pragma once

#include <cstddef>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/result.h>
#include <rex/types.h>

#include "xenos/shader/shader.h"
#include "shadergen/hlsl_texture_class.h"
#include "shadergen/shader_binding_layout.h"
#include "xenos/shader/shader_container.h"
#include "xenos/shader/translator.h"

namespace rex::gpu {

/**
 * The revision of the text that HLSLShaderTranslator and the reference header produce. It is part
 * of the stamp of a manifest build, which builds the shader cache again when the stamp holds
 * another number. A change to the emitted text or to the reference header raises it.
 */
inline constexpr u32 kHLSLTranslatorRevision = 39;

/**
 * Returns the HLSL function rexDecodeVertexInput, which converts the words of a vertex element by
 * the type word of its declaration. The word holds the format in bits 0 to 5, the signed flag in
 * bit 8, the integer flag in bit 9 and the four component selectors in bits 10 to 21. A selector of
 * 0 to 3 takes that component of the element, 4 gives 0.0 and 5 gives 1.0. The type word 0 gives an
 * absent input, which reads (0, 0, 0, 1). Bits 22 to 25 hold 0 or the decode path of the element, 1
 * past its index in fetch::kDecodedVertexTypes, and do not change the result. With
 * REX_VERTEX_FORMATS defined, the function converts only the formats n with REX_VERTEX_FORMAT_n
 * defined.
 */
[[nodiscard]] std::string BuildVertexInputDecoder();

/**
 * Translates a compiled shader to HLSL text for DXC. The translator knows what the shader does and
 * the ShaderBindingLayout names where every input is, so the same shader builds for Direct3D 12 and
 * for Vulkan from one file, with `__spirv__` selecting the host.
 *
 * Apple's compiler reads the same file as Metal Shading Language, with `__METAL_VERSION__`
 * selecting the dialect. The file defines `REX_VERTEX_SHADER` or `REX_PIXEL_SHADER` before the
 * header. The header then opens the struct `rexProgram`, so its functions, the functions of the
 * file and `main` are members, and it takes the Vulkan branches. The file ends the struct after
 * `main` and adds the vertex or fragment function named by `metal.entry` of the layout. The
 * function takes `PushConstants` as a constant buffer and each heap the shader reads as an
 * argument buffer, at the buffer indexes of the layout, fills the members and calls `main`, which
 * is always inlined into it. A vertex input is the attribute at its location. A vertex shader has a
 * second function, named by `metal.point_entry`, with the same parameters and the point size as one
 * more output. The first function has no point size output, which only a pipeline that draws points
 * accepts once it names its primitive topology class. For Metal the header provides the macros
 * `REX_OUT(type)`, `REX_LOOP`, `REX_NOINLINE` and `REX_TABLE`, which the file uses in place of the
 * HLSL spellings, the heap types `rexTexture2DHeapBuffer`, `rexTexture3DHeapBuffer`,
 * `rexTextureCubeHeapBuffer`, `rexTexture2DArrayHeapBuffer`, `rexSamplerHeapBuffer` and the ones
 * with `Exact`, and the heap members with the names of the HLSL heaps and a member `buffer`.
 *
 * The emitted file includes the header named by the layout. The header must provide the following
 * names, and the tool writes a reference header that defines all of them.
 * - `REX_FLT_MAX`.
 * - On Vulkan, `g_PushConstants` with one 64 bit address member for each push member of the layout.
 * - `g_Booleans(word)`.
 * - The file `shared_constants.hlsli`, which `rexglue shadergen` writes from the shared constant
 *   table of the layout. It follows the declaration of `g_PushConstants`. It defines each entry of
 *   the table on Vulkan and the macro `REX_SHARED_CONSTANT_MEMBERS` on Direct3D 12, which the
 *   shader places in its shared constant buffer. A vertex shader reads the entry
 *   `g_HalfPixelOffset`, a vertex shader that uses register 0 or has a vertex fetch the entries
 *   `g_VertexIndexOffset`, `g_VertexIndexMin` and `g_VertexIndexMax`, and a shader with a texture
 *   instruction that reads a fetch constant the entry `g_TextureFetchConstants`. The entry holds
 *   the six dwords of each fetch constant, which the instruction reads through
 *   `REX_TEXTURE_FETCH_WORD(slot, word)`. A layout without the entry refuses the shader, and so
 *   does such an instruction of a slot past its rows. A vertex shader reads the entry
 *   `g_PointSize`, and one that writes a point size the entries `g_PointSizeMin` and
 *   `g_PointSizeMax`. A shader with a vertex fetch that reads a vertex buffer reads the entry
 *   `g_VertexElements`, which holds a row for each location of such an input.
 * - The function `rexAlphaTest(alpha)`, which a pixel shader with the alpha test calls with the
 *   alpha of the first color output. It discards the pixel that fails the compare function in
 *   `g_AlphaTestFunction` against `g_AlphaTestReference`.
 * - The macro named by `bool_macro`, which tests a bool by its index in the unified file of 256
 *   bools (vertex 0 to 127, pixel 128 to 255).
 * - The function `cube`, which returns the console result of the cube operation. The result holds
 *   the T and the S coordinate, twice the major axis and the face. The emitted shaders call the
 *   form with three arguments, which picks the face from the flushed components.
 * - For exact texture slots, the functions `tfetch1DExact`, `tfetch2DExact`, `tfetch3DExact` and
 *   `tfetchCubeExact`, and `getCompTexLOD` with the same endings and `Exact`. A shader with such a
 *   slot reads the shared constant `g_ExactTextureIndexes` and is refused when the layout lacks
 *   it. A fetch takes the texture and the sampler descriptor index before the other arguments, and
 *   the reference header ignores the sampler index.
 * - For fetch constant slots, which read a float view with a host sampler and apply the fetch
 *   constant in shader code, the functions `tfetch1DFetchConstant`, `tfetch2DFetchConstant`,
 *   `tfetch3DFetchConstant` and `tfetchCubeFetchConstant` with the arguments of the exact ones. A
 * shader calls `rexGetHostGradients` or `rexGetHostCubeGradients` for the gradients of a fetch,
 *   `rexGetHostCubeRegisterGradients` for the gradient registers of a cube fetch, and
 *   `rexGetHostWeightsCoordinate1D`, `2D`, `3D` or `Cube` for the coordinate of getWeights.
 * - For fast texture slots, the functions `tfetch1D`, `tfetch2D`, `tfetch3D` and `tfetchCube`,
 *   each one host sample, and each with the endings `Bias`, `Level` and `Grad`. They take the
 *   texture and the sampler descriptor index, then the fetch constant for the 3D ones, then the
 *   normalized coordinate, then the LOD bias, the level or the `rexGradients`. A cube coordinate is
 *   the one the cube instruction gives. A shader calls `rexGetHostCoordinate1D`, `2D`, `3D` or
 *   `Cube` for a coordinate with an offset or an unnormalized one, `rexGetHostGradients` for the
 *   gradients of a predicated 1D, 2D or 3D fetch, `rexScaleHostGradients` for the LOD bias of
 *   gradients, and `rexGetHostTexelGradients1D`, `2D` or `3D` for gradient registers beside an
 *   unnormalized coordinate.
 * - For the slots that are not exact, `getCompTexLOD1D`, `getCompTexLOD2D`, `getCompTexLOD3D` and
 *   `getCompTexLODCube`, which take the texture and the sampler descriptor index, the fetch
 *   constant, the coordinate and whether it counts texels. The host view of such a slot starts at
 *   level 0, and its host sampler holds the lowest mip limit of the fetch constant as its MinLOD
 *   and the highest as its MaxLOD. The functions pass a level without these limits.
 * - The functions `getWeights1D`, `getWeights2D`, `getWeights3D`, `getWeightsCube` and
 *   `getGradients`. All these functions take the `rexTextureFetch` of the fetch constant that
 *   `REX_TEXTURE_FETCH(slot)` loads and the fields of the instruction as literals. The 3D
 *   functions read a stacked texture when the data dimension of the fetch constant is not 3D.
 * - The type `rexGradients` and the functions `rexGetQuadGradients`, which takes the coordinate and
 *   the position of a pixel, and `rexMakeGradients`, which takes the gradient registers.
 *   `rexMakeTexelGradients` marks gradients that count texels beside a coordinate that does not.
 * - For the texture classes of a layout, the macro `REX_TEXTURE_CLASSES` and the function
 *   `rexFetchAnyClass`, which gives the bits of `tfetch2DExact`. A header without the macro gets
 * the calls of a layout without classes.
 * - The functions `rexMul`, `rexMulNormal`, `rexMax`, `rexMin`, `rexRcp`, `rexRcpc`, `rexRcpf`,
 *   `rexRsq`, `rexRsqc`, `rexRsqf`, `rexLog`, `rexLogc`, `rexExp` and `rexAddress`, and
 *   `rexAddBits`,
 *   `rexMulBits`, `rexMadBits`, `rexFrcBits`, `rexDot2Bits`, `rexDot3Bits`, `rexDot4Bits`,
 *   `rexFloat16DecodeBits`, `rexFlushBits`, `rexSaturateBits`, `rexRcpBits`, `rexRsqBits`,
 *   `rexSqrtBits`, `rexLogBits`, `rexExpBits`, `rexLimitInfinityBits`,
 *   `rexLimitNegativeInfinityBits` and `rexZeroInfinityBits`, which take and return float bits,
 *   `rexFlush`, `rexSaturate`, and `rexPointSizeEighths`, which takes the float bits of a point
 *   size and its limits in 1/8 pixel. The stage, the vertex formats and the `accuracy` of the
 *   layout select which of them a shader calls.
 *
 * A vertex shader starts with the vertex index of the console in component x of register 0, as a
 * float. The index is `SV_VertexID` plus `g_VertexIndexOffset`, cut to 24 bits and limited to the
 * range from `g_VertexIndexMin` to `g_VertexIndexMax`. `SV_VertexID` plus `g_VertexIndexOffset` is
 * the same number on Vulkan and on Direct3D 12. A vertex shader with fast vertex math declares its
 * float registers, its float locals and its outputs precise.
 *
 * A vertex fetch whose index is component x of register 0 with the vertex index in it reads the
 * host input of its vertex element. A fetch with another index, a fetch after a write to that
 * component and a fetch in a loop that writes it read the vertex buffer in the shader, through the
 * row of `g_VertexElements` at the location of the input. Component x and y of the row are the
 * index of a raw buffer view and the byte offset of vertex 0 in it, a multiple of 4, on Direct3D
 * 12, and the low and the high 32 bits of the address of vertex 0 on Vulkan. Component z is dword
 * 1 of the vertex fetch constant. Component w holds the stride in dwords in bits 0 to 15 and the
 * offset of the element in dwords in bits 16 to 31. The buffer holds the bytes that a host input
 * reads. The index is the component of the operand rounded down, after adding 0.5 for a rounded
 * index, and a negative index or a NaN gives 0. A dword past the size of the fetch constant reads
 * the last dword, or 0 when bit 26 of component z is set or the size is 0. Bit 30 of component z
 * has no effect. A mini fetch reads at the index of its full fetch, in the same way as that fetch.
 * Such a shader declares the views as `g_VertexBufferDescriptorHeap` at `t0, space9`.
 *
 * Every vertex shader writes a point size in pixels, the builtin PointSize on Vulkan and the
 * output PSIZE on Direct3D 12. It is the member of the struct `rexPointSizeOutput`, the parameter
 * after the interpolators. It starts as `g_PointSize`. A size
 * the shader writes replaces it within `g_PointSizeMin` and `g_PointSizeMax`, by the steps of
 * point_size_code.h. On Metal it is the output `[[point_size]]` of the function named by
 * `metal.point_entry`.
 *
 * Control flow is emitted as `if`, `else` and `for` when the jumps and loops of the shader nest.
 * Any other shape runs in a loop over a switch on a program counter, with the same results. A
 * loop runs the count of its loop constant from the start address and by the step of the
 * constant, and a loop address read inside it gets that address.
 *
 * A constant operand with a relative index reads the float constant file of the stage, which has
 * 256 registers, at the address register or the loop address plus the register of the operand.
 * The index is unsigned and limited to 256. Entry 256 is register 0 of the vertex stage. A pixel
 * shader reads that entry through the vertex push member on Vulkan and through the vertex constant
 * buffer, declared with register 0 only, on Direct3D 12. On Direct3D 12 such a shader declares the
 * constant buffer of its stage as one array of 256 registers. A pixel shader with such a read is
 * refused when the vertex and pixel constant buffers have the same register.
 *
 * The slots of `exact_texture_rules` are exact, and every slot is exact with exact
 * `accuracy.textures`. Of the other slots, those of `fetch_constant_texture_rules` and those that
 * the shader reads with getWeights are fetch constant slots, and the rest are fast. A slot that is
 * not exact is read with a host sampler, and a shader is refused when an instruction of such a slot
 * sets a filter or the anisotropy.
 *
 * A texture fetch of an exact or a fetch constant slot passes every part of its LOD to the header.
 * A pixel shader fetch with the computed LOD passes the gradients of its coordinate between the
 * pixels of a quad, computed before the predicate test of the instruction, or the gradient
 * registers. A vertex shader fetch passes gradients of 0 or the gradient registers. The LOD and the
 * gradient registers are the locals `tfetchLOD`, `tfetchGradientH` and `tfetchGradientV`, which
 * hold float bits.
 *
 * A fetch of a fast slot takes the LOD bias of the instruction and the register LOD, and no bias of
 * the fetch constant. A pixel shader fetch with the computed LOD samples with the derivatives of
 * the host. With the predicate of the instruction a cube fetch samples before the predicate test
 * and stores the sample inside it, and a 1D, 2D or 3D fetch samples with gradients computed before
 * the test. With gradient registers a fetch samples with those. Any other fetch samples a level. A
 * fetch with a base map mip filter samples level 0.
 *
 * A layout with texture classes adds a function of RenderTextureClassFunction to the file for each
 * class, instruction form and set of read components of its 2D fetches, and the function
 * `rexFetchByClass` that selects one of them by its number. The shader compares the class of each
 * slot once, on locals that hold the fetch constant, and a fetch calls `rexFetchByClass` with the
 * number of the function of the class that matches, or with 0 for `rexFetchAnyClass`. The function
 * computes the gradients of the quad where every pixel of the quad runs the fetch. Where a
 * predicate can differ between the pixels, the shader computes the gradients before the predicate
 * of the instruction and passes them. A fetch that a compare rule takes has no class.
 *
 * The translation refuses a shader that uses memory export, call or return, dynamic
 * register indexing, a write to the edge flag or the kill vertex export, a vertex fetch that reads
 * a buffer for an input whose location has no row in `g_VertexElements`, a vertex
 * fetch whose format, sign or integer flag differs from its layout entry, a mini fetch that reads
 * outside the dwords its full fetch reads, getBCF, getGradients in a vertex shader, getCompTexLOD
 * without the computed LOD, a texture instruction of a slot that is not exact with a filter or an
 * anisotropy that the instruction sets, getCompTexLOD of such a slot in a vertex shader or with
 * register gradients, a texture fetch from a slot past the exact texture indexes, a texture fetch
 * from a slot past the descriptor tables of the layout, a texture instruction that reads a fetch
 * constant past the rows of the layout, a vertex element or
 * interpolator the layout lacks or whose usage is not known, or a loop constant with no literal and
 * no loop constant expression. The error names the feature.
 */
class HLSLShaderTranslator final : public ShaderTranslator {
 public:
  /** What a translation of the shader reads, which a second translation uses to leave out the rest.
   */
  struct Usage {
    /** For each register that is read, the bit mask of its components that are read. */
    std::map<u32, u32> register_reads;
    /** The previous scalar result is read. */
    bool reads_previous_scalar = false;
    /** A pixel shader writes color 0 after an earlier exec wrote all of it. */
    bool rewrites_color = false;

    bool operator==(const Usage& other) const = default;
  };

  /** The emitted shader of one translation. */
  struct HLSLSource {
    std::string text;
    /** Bit n is set when the shader reads the vertex input at location n from its buffer. */
    u32 vertex_buffer_inputs = 0;
    /**
     * True when the shader builds into two objects, with the alpha test and, with
     * kNoAlphaTestDefine defined, without it.
     */
    bool alpha_test_variants = false;
    /** Bit n is set when the shader reads the texture slot n by the fetch constant method. */
    u32 fetch_constant_textures = 0;
    /** Bit n is set when the shader reads the texture slot n as a cube through a sampler. */
    u32 cube_textures = 0;
  };

  /** What a translation reports besides the text. */
  struct RuleReport {
    /** For each `compare_fetch` rule, the compares it rewrote, one for each component. */
    std::vector<u32> compare_fetch;
    /** For each `compare_fetch` rule, the fetches left as they were beyond `kMaxCompareTaps`. */
    std::vector<u32> compare_fetch_skipped;
    /** For each `literal_rule`, the components it rewrote, as register times four plus index. */
    std::vector<std::set<u32>> literal_rule;
    /** For each `exact_texture` rule, the texture instructions of its slots. */
    std::vector<u32> exact_texture;
    /** For each `fetch_constant_texture` rule, the texture instructions of its slots. */
    std::vector<u32> fetch_constant_texture;
    /** For each texture class, the fetches that call its function. */
    std::vector<u32> texture_class;
    /** For each texture class, the fetches left to other classes because it has no function. */
    std::vector<u32> texture_class_without_function;
    /** For each texture class, the fetches left to other classes by `texture_class_limit`. */
    std::vector<u32> texture_class_over_limit;
  };

  /** The macro that leaves out the alpha test of a shader that builds into two objects. */
  static constexpr std::string_view kNoAlphaTestDefine = "REX_NO_ALPHA_TEST";

  /** The name of the shared constant a vertex shader reads for the half pixel offset. */
  static constexpr std::string_view kHalfPixelOffset = "g_HalfPixelOffset";

  /**
   * The names of the shared constants that place a position of a draw without a viewport transform.
   * A vertex shader applies them when the layout has the scale.
   */
  static constexpr std::string_view kPositionScale = "g_PositionScale";
  static constexpr std::string_view kPositionOffset = "g_PositionOffset";

  /** The name of the shared constant a vertex shader adds to `SV_VertexID`, an `int`. */
  static constexpr std::string_view kVertexIndexOffset = "g_VertexIndexOffset";

  /** The name of the shared constant that holds the lowest vertex index, a `uint`. */
  static constexpr std::string_view kVertexIndexMin = "g_VertexIndexMin";

  /** The name of the shared constant that holds the highest vertex index, a `uint`. */
  static constexpr std::string_view kVertexIndexMax = "g_VertexIndexMax";

  /** The name of the shared constant that holds the size of a point the shader does not size. */
  static constexpr std::string_view kPointSize = "g_PointSize";

  /** The name of the shared constant that holds the smallest written point size. */
  static constexpr std::string_view kPointSizeMin = "g_PointSizeMin";

  /** The name of the shared constant that holds the largest written point size. */
  static constexpr std::string_view kPointSizeMax = "g_PointSizeMax";

  /** The heap of the raw vertex buffer views on Direct3D 12. */
  static constexpr std::string_view kVertexBufferHeap = "g_VertexBufferDescriptorHeap";

  /** The most fetches one `compare_fetch` rule stores in one shader. */
  static constexpr u32 kMaxCompareTaps = 8;

  /** The most translations after the first that look for more to leave out. */
  static constexpr u32 kMaxTrimRounds = 8;

  /** Writes the shared ALU code steps as HLSL statements, see hlsl_alu_code_emitter.h. */
  class ALUCodeEmitter;

  /**
   * Returns the statements of a function that converts its argument `input`, a vertex element of
   * the binding, to floats and returns them.
   */
  static std::string BuildVertexElementBody(const xenos::VertexInputBinding& binding,
                                            i32 exp_adjust, std::string_view precise);

  /**
   * Creates a translator.
   *
   * @param container The container the shader was parsed from, which supplies the names, the
   * literals, the vertex elements, the interpolators and the pixel outputs.
   * @param layout Where the emitted code finds its inputs. It must outlive the translator.
   * @param hints What an earlier translation of the same shader read. With none, every result is
   * kept.
   * @param omits_late_kills Leaves out the kills after the color of a pixel is complete.
   * @param looped_fetches The addresses of the full vertex fetches that read a vertex buffer
   * because a loop writes their index.
   */
  HLSLShaderTranslator(const xenos::ShaderContainer& container,
                       const xenos::ShaderBindingLayout& layout, const Usage* hints = nullptr,
                       bool omits_late_kills = false, std::set<u32> looped_fetches = {});

  /**
   * Analyzes and translates one container.
   *
   * @param container The container to translate.
   * @param layout Where the emitted code finds its inputs.
   * @param report Receives how often each rule of the layout rewrote the shader, or null.
   * @return The HLSL text and the inputs it reads from vertex buffers, or an error that names the
   * feature the shader needs that the back end refuses.
   */
  [[nodiscard]] static Result<HLSLSource> Translate(const xenos::ShaderContainer& container,
                                                    const xenos::ShaderBindingLayout& layout,
                                                    RuleReport* report = nullptr);

 protected:
  void StartTranslation() override;
  std::vector<u8> CompleteTranslation() override;
  void EmitTranslationError(const char* message, bool is_fatal = true) override;

  void ProcessLabel(u32 cf_index) override;
  void ProcessControlFlowInstructionBegin(u32 cf_index) override;
  void ProcessControlFlowInstructionEnd(u32 cf_index) override;
  void ProcessExecInstructionBegin(const ParsedExecInstruction& instr) override;
  void ProcessExecInstructionEnd(const ParsedExecInstruction& instr) override;
  void ProcessLoopStartInstruction(const ParsedLoopStartInstruction& instr) override;
  void ProcessLoopEndInstruction(const ParsedLoopEndInstruction& instr) override;
  void ProcessCallInstruction(const ParsedCallInstruction& instr) override;
  void ProcessReturnInstruction(const ParsedReturnInstruction& instr) override;
  void ProcessJumpInstruction(const ParsedJumpInstruction& instr) override;
  void ProcessVertexFetchInstruction(const ParsedVertexFetchInstruction& instr) override;
  void ProcessTextureFetchInstruction(const ParsedTextureFetchInstruction& instr) override;
  void ProcessALUInstruction(const ParsedALUInstruction& instr,
                             u8 memexport_em_potentially_written_before) override;

 private:
  /** The last full vertex fetch, which the mini fetches after it follow. */
  struct FullFetch {
    /** The fetch is bound to a declaration and carries these fields. */
    bool is_bound = false;
    /** The offset in dwords. */
    i32 offset = 0;
    /** The dwords the fetch reads, the larger of its format and its prefetch count. */
    u32 dword_count = 0;
    /** The address of the instruction, which names the local of its vertex index. */
    u32 address = 0;
    /** The control flow instruction that holds it. */
    u32 node = 0;
    /** The fetch and its mini fetches read the vertex buffer. */
    bool reads_buffer = false;
    /** The place in the lines of its node and the indent of the store of the vertex index. */
    size_t line = 0;
    u32 indent = 0;
    bool is_predicated = false;
    bool predicate_condition = false;
    /** The store of the vertex index is emitted. */
    bool stores_index = false;
  };

  /** A float constant table entry that the shader reads. */
  struct ConstantUse {
    const xenos::ShaderConstant* constant = nullptr;
    std::string name;
    bool is_indexed = false;
  };

  /** The bool constant test an exec block runs under, or none. */
  struct ExecCondition {
    bool is_bool = false;
    u32 bool_index = 0;
    bool polarity = false;

    bool operator==(const ExecCondition&) const = default;
  };

  /** A texture fetch a compare can take its value from. */
  struct CompareTap {
    /** The index of the `compare_fetch` rule. */
    u32 rule = 0;
    /** The index of the coordinate in the array of the rule. */
    u32 index = 0;
    /** The descriptor index of the texture the fetch read. */
    std::string texture;
    /** The condition the fetch ran under. A compare under the same condition can use the tap. */
    ExecCondition condition;
  };

  /** What a fetch passes to the functions of the texture classes, as HLSL expressions. */
  struct ClassFetch {
    u32 slot = 0;
    /** The descriptor index of the texture. */
    std::string resource;
    std::string coordinate;
    /** The `rexGradients` of the fetch. */
    std::string gradients;
    /** The declaration of the gradients of the quad, or empty for a fetch without them. */
    std::string quad_gradients;
  };

  /** A vertex input the shader reads. */
  struct InputUse {
    const xenos::VertexInputBinding* binding = nullptr;
    std::string name;
  };

  /** A parameter of main, which the Metal entry point takes or returns. */
  struct MetalStageValue {
    std::string type;
    std::string name;
    /** The attribute of the value in the entry point, without its brackets. */
    std::string attribute;
    bool is_output = false;
    /** A member of the input or the output struct, not a parameter of the entry point. */
    bool is_member = false;
    /** The member is one word, and main takes its 10, 10, 10 and 2 bits as four components. */
    bool is_word = false;
  };

  /** The names of a sampler and the dimensions it is fetched with. */
  struct SamplerUse {
    std::string name;
    bool dimensions[4] = {};
  };

  /** One line of emitted code, with its indent relative to the control flow instruction. */
  struct OutputLine {
    u32 indent = 0;
    std::string text;
  };

  /** What one control flow instruction emitted, kept until the structure of the shader is known. */
  struct CfNode {
    enum class Kind : u8 { kNone, kExec, kJump, kLoopStart, kLoopEnd };
    Kind kind = Kind::kNone;
    /** Another instruction jumps here, so the switch form needs a case. */
    bool is_label = false;
    /** The code of an exec, including its condition block. */
    std::vector<OutputLine> lines;
    /** An exec that ends the shader, and the position in the lines where the end happens. */
    bool is_end = false;
    size_t end_at = 0;
    u32 end_indent = 0;
    /** The jump target, the address a loop start skips to, or the address a loop end repeats. */
    u32 target = 0;
    /** A conditional jump: the test that takes the jump and the test that does not. */
    std::string taken;
    std::string not_taken;
    /** A loop: the int4 expression of the loop constant. */
    std::string loop_constant;
    bool is_repeat = false;
    /** A loop end with a predicated break: the test that leaves the loop. */
    std::string break_condition;
  };

  /** Where the structured form closes and splits its blocks. */
  struct StructurePlan {
    /** For each instruction index, how many blocks close before it. */
    std::map<u32, u32> close_before;
    /** The instruction indexes where a then block turns into its else block. */
    std::set<u32> else_at;
  };

  // Output text.
  void Line(const std::string& text);
  void OpenBlock(const std::string& header);
  void CloseBlock();

  // Naming and lookups, in hlsl_translator.cpp.
  void Refuse(const std::string& feature);
  [[nodiscard]] static std::string ConstantName(std::string_view name, u32 register_index);
  /** The name of a float constant, c and its register for a name that another declaration has. */
  [[nodiscard]] std::string FloatConstantName(const xenos::ShaderConstant& constant) const;
  [[nodiscard]] const xenos::ShaderConstant* FindFloatConstant(u32 register_index) const;
  [[nodiscard]] const xenos::ShaderFloatLiteral* FindFloatLiteral(u32 register_index) const;
  [[nodiscard]] std::string GetSamplerName(u32 fetch_constant);
  [[nodiscard]] std::string GetPredicateTest(bool condition);
  /** Marks the use of a constant table entry, or refuses when it overlaps another used entry. */
  [[nodiscard]] ConstantUse* UseFloatConstant(const xenos::ShaderConstant* constant);
  [[nodiscard]] std::string GetBoolTest(u32 bool_index, bool condition) const;
  [[nodiscard]] std::string GetLoopConstant(u32 loop_index);
  [[nodiscard]] static std::string FormatFloat(f32 value);
  /** Replaces every occurrence of a token in a text. */
  [[nodiscard]] static std::string ReplaceAll(std::string text, std::string_view from,
                                              const std::string& to);

  // Operands and results, in hlsl_translator.cpp.
  [[nodiscard]] bool GetOperandBase(const InstructionOperand& operand, std::string& base);
  [[nodiscard]] std::string GetOperand(const InstructionOperand& operand, u32 component_count);
  [[nodiscard]] std::string GetOperandComponent(const InstructionOperand& operand, u32 index);
  /** True for a component of a float literal that is finite and at least FLT_MIN in magnitude. */
  [[nodiscard]] bool IsNormalLiteral(const InstructionOperand& operand, u32 component);
  /**
   * Writes the products of the first `count` components of two operands in the fast mode, each in
   * the shortest form that gives the bits of rexMul.
   *
   * @param target The variable that receives the products.
   * @param type The type that declares `target`, or empty for a declared one.
   * @param used The components of `target` that something reads.
   */
  void EmitFastProduct(std::string_view target, std::string_view type, const InstructionOperand& a,
                       const InstructionOperand& b, u32 count, u32 used);
  void NotePreviousScalarRead();
  void StoreResult(const InstructionResult& result, const std::string& value,
                   bool value_is_scalar = false);
  [[nodiscard]] bool GetResultTarget(const InstructionResult& result, std::string& target,
                                     bool& is_scalar);

  // Control flow, in hlsl_translator_flow.cpp.
  void BeginExecPredicate(const ParsedExecInstruction& instr);
  /** Finds the structure of the program. Returns false when a shape has none. */
  [[nodiscard]] bool Structure(StructurePlan& plan) const;
  [[nodiscard]] std::string RenderStructured(const StructurePlan& plan) const;
  [[nodiscard]] std::string RenderSwitch() const;
  /** The statements that finish the shader, each with `indent` tabs. */
  [[nodiscard]] std::vector<std::string> GetEpilogue(u32 indent) const;

  /** Whether the pixel shader ends with the alpha test. */
  [[nodiscard]] bool HasAlphaTest() const;
  /** Whether the vertex shader declares register 0, which starts with the vertex index. */
  [[nodiscard]] bool DeclaresVertexIndex() const;
  /** Marks a result that writes component x of register 0, which holds the vertex index. */
  void TrackVertexIndexWrite(const InstructionResult& result);
  /**
   * Collects in found_looped_fetches_ the fetches of host inputs that share a loop or a backward
   * jump with a write to component x of register 0, which lets the write run before the fetch. A
   * loop end and a backward jump each repeat the instructions from their target to themselves, and
   * ranges that overlap count as one. A mini fetch counts at the place of its full fetch, whose
   * index it reads.
   */
  void FindLoopedVertexFetches();
  /** The first shared constant the shader needs that the layout lacks, or empty. */
  [[nodiscard]] std::string_view GetMissingSharedConstant() const;

  // ALU, in hlsl_translator_alu.cpp.
  void EmitVectorOperation(const ParsedALUInstruction& instr, std::vector<std::string>& commit);
  void EmitScalarOperation(const ParsedALUInstruction& instr, std::vector<std::string>& commit);
  /** Emits the reciprocal, square root, exponent or logarithm of an operand into s. */
  void EmitEstimate(xenos::ucode::ALUScalarOpcode opcode, const std::string& operand);
  /** Emits an instruction with the operands that the console reads. */
  void EmitALUInstruction(const ParsedALUInstruction& instr);
  /**
   * Emits an instruction whose scalar operation is predicated or saturated, for a shader that reads
   * the previous scalar.
   */
  void EmitWithPreviousScalar(const ParsedALUInstruction& instr, bool vector_active);
  /**
   * Adds the components of color 0 that an instruction writes on every path of a pixel shader to
   * exec_color_mask_, and finds a write after the color is complete.
   */
  void TrackColorExport(const ParsedALUInstruction& instr);
  /**
   * True when an earlier exec of the pixel shader wrote every component of color 0, the only output
   * of the shader, and no later instruction writes it. The console writes that pixel, and a later
   * kill has no effect on it.
   */
  bool IsColorExported() const;
  /** Emits the changes of the predicate, the address register and the pixel. */
  void EmitCommit(const std::vector<std::string>& commit);
  /** The float bits of an operand as `uint`, with its modifiers applied to the bits. */
  [[nodiscard]] std::string GetOperandBits(const InstructionOperand& operand, u32 component_count);
  [[nodiscard]] std::string GetOperandComponentBits(const InstructionOperand& operand, u32 index);
  [[nodiscard]] std::string AddressFrom(const std::string& value, bool add_half,
                                        std::string_view sum_local);
  /** The operand a compare reads, with the denormal flush where the shader flushes compares. */
  [[nodiscard]] std::string CompareOperand(const std::string& value) const;
  /**
   * Adds the lines that kill the pixel when a condition holds. Direct3D 12 discards in place. On
   * Vulkan the lines set `pixelKilled`, and the end of the shader discards, to keep the pixel
   * running for the derivatives of its quad. A vertex shader gets no lines.
   */
  void AddKill(const char* condition, std::vector<std::string>& lines);

  // Texture fetches, in hlsl_translator_texture.cpp.
  /**
   * The arguments that tfetch and getWeights share.
   *
   * @param instr The instruction.
   * @param fetch The expression of the fetch constant.
   * @param coordinate The expression of the coordinate.
   * @param is_unnormalized Whether the coordinate counts texels.
   * @param offset The literal of the offsets, in halves of a texel.
   * @param has_computed_lod Whether the call takes the computed LOD.
   * @param gradients The expression of the `rexGradients`.
   * @param has_register_lod Whether the call takes the register LOD.
   * @return The arguments from the fetch constant to the LOD bias of the instruction.
   */
  [[nodiscard]] std::string GetFetchArguments(const ParsedTextureFetchInstruction& instr,
                                              const std::string& fetch,
                                              const std::string& coordinate, bool is_unnormalized,
                                              const std::string& offset, bool has_computed_lod,
                                              const std::string& gradients, bool has_register_lod);
  /** True for a fetch of a 2D texture, which the texture classes apply to. */
  [[nodiscard]] static bool IsClassFetch(const ParsedTextureFetchInstruction& instr);
  /** The parts of a fetch that the function of a texture class holds as literals. */
  [[nodiscard]] static TextureFetchForm GetClassFetchForm(
      const ParsedTextureFetchInstruction& instr);
  /** True when a rule with these shaders and slots applies to a slot of this shader. */
  [[nodiscard]] bool AppliesToSlot(std::span<const u64> shaders, std::span<const u32> slots,
                                   u32 slot) const;
  /** True when this shader reads the texture of a slot with the exact functions. */
  [[nodiscard]] bool IsExactSlot(u32 slot) const;
  /** Counts a texture instruction of an exact slot for the `exact_texture` rules of the slot. */
  void CountExactInstruction(u32 slot);
  /** True for a slot that is a fetch constant slot when it is not exact. */
  [[nodiscard]] bool IsFetchConstantSlot(u32 slot) const;
  /** Counts a texture instruction for the `fetch_constant_texture` rules of its slot. */
  void CountFetchConstantInstruction(u32 slot);
  /** Selects the slots that the shader reads with getWeights, which are fetch constant slots. */
  void SelectWeightsSlots();

  /** The expressions that a fetch of a fast slot reads. */
  struct FastFetchOperands {
    const std::string& fetch;
    const std::string& resource;
    const std::string& sampler;
    const std::string& coordinate;
  };
  /**
   * Returns the call of a fetch of a fast slot, one host sample instruction.
   *
   * @param quad_statement Receives what every pixel of the quad runs before the predicate.
   * @param reads_fetch Set when the call or the statement reads the fetch constant.
   */
  [[nodiscard]] std::string GetFastFetch(const ParsedTextureFetchInstruction& instr,
                                         const FastFetchOperands& operands, bool has_computed_lod,
                                         bool has_register_lod, std::string& quad_statement,
                                         bool& reads_fetch);
  /** Selects the texture classes of each slot, in the order of the layout up to its limit. */
  void SelectTextureClasses();
  /** True when a predicate can end or skip a part of the shader for some pixels of a quad. */
  [[nodiscard]] bool HasPredicatedFlow() const;
  /** The components of a fetched value that its live results take. */
  [[nodiscard]] u32 GetReadMask(const InstructionResult& result) const;
  /** Counts a fetch for the classes of its slot and returns the places of those it calls. */
  [[nodiscard]] std::vector<u32> CountClassFetch(const ParsedTextureFetchInstruction& instr,
                                                 u32 slot);
  /** Returns the number of the function of a class and a form, which it adds when it is new. */
  [[nodiscard]] u32 AddClassFunction(const TextureClassFunction& function);
  /**
   * Emits a fetch as a call of `rexFetchByClass`.
   *
   * @param classes The result of CountClassFetch.
   */
  void EmitClassFetch(const ParsedTextureFetchInstruction& instr, const ClassFetch& fetch,
                      std::span<const u32> classes);
  /** The name of the bool that is true for a texture of a class. */
  [[nodiscard]] static std::string GetClassTestName(u32 slot, u32 place);
  /** The name of the local that holds a dword of the fetch constant of a slot. */
  [[nodiscard]] static std::string GetClassWordName(u32 slot, size_t word);
  /** The name of the local that holds the descriptor index of the texture of a slot. */
  [[nodiscard]] static std::string GetClassTextureName(u32 slot);
  /** The statement that compares the class of a slot. */
  [[nodiscard]] std::string GetClassTest(u32 slot, u32 place) const;
  /** Emits a getGradients. */
  void EmitTextureGradients(const ParsedTextureFetchInstruction& instr);

  // Compare fetch rules, in hlsl_translator_texture.cpp.
  /**
   * Converts a vertex element to a float4 by its layout entry. The selectors of the entry apply to
   * a fetch that holds format 0. A fetch that names its format gets the components of the format in
   * place, with the 8in16 exchange. Declares a temporary when the selectors need one.
   *
   * @param binding The layout entry of the element.
   * @param input The name of the host input.
   * @param address The address of the vertex fetch, which names the temporary.
   * @param attributes The attributes of the fetch, which hold the exponent adjust.
   * @return The expression of the float4.
   */
  std::string GetVertexElementValue(const xenos::VertexInputBinding& binding,
                                    const std::string& input, u32 address,
                                    const ParsedVertexFetchInstruction::Attributes& attributes);
  /**
   * Adds a function to the emitted file that converts a vertex element to floats as the console
   * does. A fixed point component follows fetch::FixedToFloat, a 16 bit float component the
   * steps of float16::DecodeCodeEmitter, and the exponent adjust of a float component is an add to
   * its exponent field. A packed element is taken apart first.
   *
   * @param binding The layout entry of the element.
   * @param address The address of the vertex fetch, which names the function.
   * @param exp_adjust The exponent adjust of the fetch.
   * @return The name of the function, which takes the host input.
   */
  std::string AddVertexElementFunction(const xenos::VertexInputBinding& binding, u32 address,
                                       i32 exp_adjust);
  /**
   * Adds a function to the emitted file that reads the dwords of a vertex element from the vertex
   * buffer of its row and returns them as the value of the host input, with the functions that all
   * of them call when it is the first.
   *
   * @param binding The layout entry of the element.
   * @param address The address of the vertex fetch, which names the function.
   * @return The name of the function, which takes the vertex index.
   */
  std::string AddVertexBufferFunction(const xenos::VertexInputBinding& binding, u32 address);
  /**
   * Emits the store of the vertex index of the last full fetch at the place of that fetch, under
   * its predicate, unless it is emitted.
   *
   * @param instr The full fetch or a mini fetch of it, which carries its index operand.
   */
  void StoreVertexIndex(const ParsedVertexFetchInstruction& instr);
  void ForgetCompareTaps(u32 register_index, u32 component_mask);
  void ForgetAllCompareTaps();
  /** Forgets the taps of the registers that an ALU instruction writes. */
  void ForgetWrittenCompareTaps(const ParsedALUInstruction& instr);
  /** Emits the compare as calls of the rule function, or returns false to emit it as it is. */
  [[nodiscard]] bool TryEmitCompareFetch(const ParsedALUInstruction& instr);
  /** Returns the mean coordinate of the stored fetches of the texture of a tap. */
  [[nodiscard]] std::string GetCompareCenter(const CompareTap& tap) const;

  // Instruction predicate, shared by ALU and fetch.
  void BeginInstructionPredicate(bool is_predicated, bool condition);
  void EndInstructionPredicate(bool is_predicated);

  /** The components of a result that something reads, or that leave the shader. */
  [[nodiscard]] u32 GetLiveMask(const InstructionResult& result) const;
  /** The value of a component of a float literal, when it is a finite number. */
  [[nodiscard]] bool GetLiteralComponent(u32 register_index, u32 component, f32& value) const;
  [[nodiscard]] std::string FormatLiteralComponent(const InstructionOperand& operand, u32 component,
                                                   bool& folded);
  /**
   * The expression with the absolute value and the negation of an operand. Exact code applies
   * them to the float bits to keep a denormal and the payload of a NaN on every host.
   */
  [[nodiscard]] std::string WithModifiers(std::string expression,
                                          const InstructionOperand& operand) const;
  /** The text of the first literal rule that matches a literal component, or empty. */
  [[nodiscard]] std::string RewriteLiteral(u32 register_index, u32 component, u32 bits);

  // Final text, in hlsl_translator.cpp.
  [[nodiscard]] std::string BuildFile();
  /**
   * The text that ends the struct of the Metal dialect and the vertex or fragment function, which
   * fills the struct from its parameters and calls main. A vertex shader gets the function with
   * the point size output after it.
   */
  [[nodiscard]] std::string RenderMetalEntry(const std::vector<MetalStageValue>& values) const;

  const xenos::ShaderContainer& container_;
  const xenos::ShaderBindingLayout& layout_;
  bool is_pixel_ = false;
  /**
   * The arithmetic is the one of the console, as `accuracy.pixel_math` or `accuracy.vertex_math`
   * selects for the stage. Any other shader computes with the float operations of the host, with
   * the zero rule.
   */
  bool is_exact_ = false;
  /** A vertex shader with fast math, which declares its floats precise. */
  bool declares_precise_floats_ = false;
  u64 hash_ = 0;

  std::string body_;
  std::vector<CfNode> nodes_;
  u32 indent_ = 0;
  bool label_pending_ = false;
  bool declare_loop_state_ = false;
  bool refused_ = false;
  std::string refusal_;

  u32 instruction_address_ = 0;

  // What the shader uses, which decides what the file declares.
  std::map<u32, ConstantUse> constants_used_;
  std::set<u32> raw_constants_used_;
  std::set<u32> literal_registers_used_;
  std::map<u32, SamplerUse> samplers_used_;
  std::map<u32, InputUse> inputs_used_;
  /** The functions of the emitted file that convert vertex elements. */
  std::string vertex_functions_;
  /** The functions of the emitted file that read vertex buffers. */
  std::string vertex_buffer_functions_;
  /** Bit n is set when the shader reads the input at location n from its buffer. */
  u32 vertex_buffer_inputs_ = 0;
  /** Bit n is set when the shader reads the texture slot n by the fetch constant method. */
  u32 fetch_constant_textures_ = 0;
  /** Bit n is set when the shader reads the texture slot n as a cube through a sampler. */
  u32 cube_textures_ = 0;
  /** A vertex fetch reads a vertex buffer, which needs `g_VertexElements`. */
  bool reads_vertex_buffers_ = false;
  /** The addresses of the full fetches whose vertex index main holds in a local. */
  std::set<u32> vertex_index_locals_;
  /** The full fetches that an earlier translation found in a loop that writes their index. */
  std::set<u32> looped_fetches_;
  /** The full fetches this translation found in such a loop. */
  std::set<u32> found_looped_fetches_;
  std::set<u32> loop_constants_used_;
  /** The fetches whose values a compare can take from a coordinate, by register component. */
  std::map<u32, CompareTap> compare_taps_;
  /** Every fetch that stored a coordinate since the last label, jump or loop boundary. */
  std::vector<CompareTap> compare_kernel_;
  /** For each `compare_fetch` rule, how many coordinates it has stored. */
  std::vector<u32> compare_tap_counts_;
  /** The bool constant test of the exec block being translated. */
  ExecCondition exec_condition_;
  /** The exec block being translated runs under the predicate. */
  bool exec_is_predicated_ = false;
  /** For each literal rule, whether it applies to this shader. */
  std::vector<bool> literal_rule_active_;
  /** For each compare rule, whether it applies to this shader. */
  std::vector<bool> compare_rule_active_;
  /** For each slot, the indexes of the texture classes that its fetches compare. */
  std::map<u32, std::vector<u32>> slot_classes_;
  /** The slots and the places in slot_classes_ of the classes that a fetch calls. */
  std::set<std::pair<u32, u32>> class_tests_;
  /** The descriptor index of the texture of each slot in class_tests_. */
  std::map<u32, std::string> class_resources_;
  std::vector<TextureClassFunction> class_functions_;
  /** The result of HasPredicatedFlow for a shader with texture classes. */
  bool has_predicated_flow_ = false;
  bool uses_register_lod_ = false;
  bool uses_register_gradients_ = false;
  /** The shader calls a function of the texture file of the reference header. */
  bool uses_texture_functions_ = false;
  bool reads_loop_address_ = false;
  /** A constant operand with a relative index reads the whole constant file of the stage. */
  bool reads_constant_file_ = false;
  /** A texture instruction reads an exact slot. */
  bool uses_exact_textures_ = false;
  /** A texture fetch reads the fetch constants of the shared block. */
  bool reads_texture_fetch_constants_ = false;
  /** The fetch constants that the shader reads with getWeights. */
  std::set<u32> weights_slots_;
  /** The shader has a vertex fetch. */
  bool has_vertex_fetch_ = false;
  /** An instruction before the one being translated writes component x of register 0. */
  bool vertex_index_written_ = false;
  /** The last full vertex fetch. */
  FullFetch full_fetch_;
  /** For each full fetch of host inputs that is emitted, its control flow instruction. */
  std::map<u32, u32> input_fetch_nodes_;
  /** The control flow instructions with a write to component x of register 0. */
  std::set<u32> vertex_index_write_nodes_;
  /** A pixel shader has a kill operation and declares `pixelKilled` on Vulkan. */
  bool kills_pixel_ = false;
  const Usage* hints_ = nullptr;
  /** An earlier translation found no write to color 0 after the color is complete. */
  bool omits_late_kills_ = false;
  /** What this translation read and declared. */
  Usage usage_;
  /** What the layout rules rewrote in this translation. */
  RuleReport report_;
  std::set<u32> registers_used_;
  bool uses_predicate_ = false;
  bool uses_address_ = false;
  bool uses_previous_scalar_ = false;
  bool writes_point_size_ = false;
  bool writes_depth_ = false;
  u32 color_outputs_ = 0;
  /** The components of color 0 that the earlier execs wrote on every path. */
  u32 exported_color_mask_ = 0;
  /** The components of color 0 that the current exec writes on every path. */
  u32 exec_color_mask_ = 0;
};

}  // namespace rex::gpu
