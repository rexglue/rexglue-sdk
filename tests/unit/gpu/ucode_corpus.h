/**
 * @file        tests/unit/gpu/ucode_corpus.h
 * @brief       Deterministic synthetic vertex and pixel shader ucode for translation tests.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <set>
#include <tuple>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

namespace rex::test {

namespace ucode_corpus_detail {

using rex::u32;
namespace ucode = rex::xenos::ucode;

/** One 3-dword fetch or ALU instruction. */
struct Instruction {
  std::array<u32, 3> words;
  bool is_fetch;
};

/** Writes a 48-bit control flow instruction, low 32 bits then high 16, into its pair slot. */
inline void WriteControlFlow(std::vector<u32>& ucode, u32 index, u32 low, u32 high) {
  u32* pair = ucode.data() + size_t{index >> 1} * 3;
  if (!(index & 1)) {
    pair[0] = low;
    pair[1] |= high & 0xFFFF;
  } else {
    pair[1] |= (low & 0xFFFF) << 16;
    pair[2] = (low >> 16) | ((high & 0xFFFF) << 16);
  }
}

inline void WriteExec(std::vector<u32>& ucode, u32 index, bool end, u32 address, u32 count,
                      u32 sequence) {
  const auto opcode = end ? ucode::ControlFlowOpcode::kExecEnd : ucode::ControlFlowOpcode::kExec;
  // Predicate clean, as the compiler sets it for an exec that does not change the predicate.
  WriteControlFlow(ucode, index, address | (count << 12) | (sequence << 16),
                   (u32{1} << 9) | (std::to_underlying(opcode) << 12));
}

/** Lays out the instructions after the control flow in execs of up to 6, the last an exec_end. */
inline std::vector<u32> AssembleExecs(const std::vector<Instruction>& instructions) {
  constexpr u32 kPerExec = 6;
  const u32 count = static_cast<u32>(instructions.size());
  const u32 exec_count = (count + kPerExec - 1) / kPerExec;
  const u32 pair_count = (exec_count + 1) / 2;
  std::vector<u32> ucode(size_t{pair_count + count} * 3);
  for (u32 exec = 0; exec < exec_count; ++exec) {
    const u32 first = exec * kPerExec;
    const u32 exec_size = std::min(kPerExec, count - first);
    u32 sequence = 0;
    for (u32 i = 0; i < exec_size; ++i) {
      sequence |= u32{instructions[first + i].is_fetch} << (i * 2);
    }
    WriteExec(ucode, exec, exec + 1 == exec_count, pair_count + first, exec_size, sequence);
  }
  for (u32 i = 0; i < count; ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              ucode.begin() + static_cast<std::ptrdiff_t>(pair_count + i) * 3);
  }
  return ucode;
}

/** An ALU source, a temporary register or a float constant. */
struct Source {
  u32 index;
  bool is_temp;
};

/**
 * Encodes an ALU instruction with standard swizzles. With no scalar operation the scalar opcode is
 * retain_prev with an empty mask, as the compiler emits it.
 */
inline Instruction Alu(ucode::AluVectorOpcode vector_opcode, u32 dest, bool is_export,
                       u32 vector_mask, Source src1, Source src2, Source src3,
                       ucode::AluScalarOpcode scalar_opcode = ucode::AluScalarOpcode::kRetainPrev,
                       u32 scalar_dest = 0, u32 scalar_mask = 0) {
  Instruction instruction{};
  instruction.words[0] = dest | (scalar_dest << 8) | (u32{is_export} << 15) | (vector_mask << 16) |
                         (scalar_mask << 20) | (std::to_underlying(scalar_opcode) << 26);
  instruction.words[2] = src3.index | (src2.index << 8) | (src1.index << 16) |
                         (std::to_underlying(vector_opcode) << 24) | (u32{src3.is_temp} << 29) |
                         (u32{src2.is_temp} << 30) | (u32{src1.is_temp} << 31);
  return instruction;
}

/** Exports a temporary register through max with itself. */
inline Instruction Export(u32 export_register, u32 temp) {
  return Alu(ucode::AluVectorOpcode::kMax, export_register, true, 0b1111, {temp, true},
             {temp, true}, {0, true});
}

/**
 * Appends a chain of ALU operations over 8 working registers from first_temp. Each reads the
 * previous result, an input register and a float constant, and every third co-issues a scalar
 * operation into W.
 */
inline void AppendAluChain(std::vector<Instruction>& instructions, u32 count, u32 first_input,
                           u32 input_count, u32 first_temp) {
  using Vector = ucode::AluVectorOpcode;
  using Scalar = ucode::AluScalarOpcode;
  static constexpr Vector kVectorOps[] = {Vector::kMad, Vector::kMul, Vector::kAdd, Vector::kDp4,
                                          Vector::kMax, Vector::kMad, Vector::kMul, Vector::kDp3};
  static constexpr Scalar kScalarOps[] = {Scalar::kRcp, Scalar::kRsq, Scalar::kExp, Scalar::kSqrt};
  constexpr u32 kTempCount = 8;
  for (u32 i = 0; i < count; ++i) {
    const u32 dest = first_temp + i % kTempCount;
    const Source previous{i ? first_temp + (i - 1) % kTempCount : first_input, true};
    const Source input{first_input + i % input_count, true};
    const Source constant{(i * 7) % 32, false};
    const Vector vector_opcode = kVectorOps[i % std::size(kVectorOps)];
    const bool second_is_temp = vector_opcode == Vector::kAdd || vector_opcode == Vector::kMax;
    const Source second = second_is_temp ? input : constant;
    if (i % 3 == 2) {
      instructions.push_back(Alu(vector_opcode, dest, false, 0b0111, previous, second, input,
                                 kScalarOps[(i / 3) % std::size(kScalarOps)], dest, 0b1000));
    } else {
      instructions.push_back(Alu(vector_opcode, dest, false, 0b1111, previous, second, input));
    }
  }
}

/** tfetch2D dest.xyzw, src.xy, tf<fetch_constant> with the fetch constant's filters. */
inline Instruction TextureFetch2D(u32 dest, u32 src, u32 fetch_constant) {
  constexpr u32 kUseFetchConst = std::to_underlying(rex::xenos::TextureFilter::kUseFetchConst);
  constexpr u32 kAnisoUseFetchConst = std::to_underlying(rex::xenos::AnisoFilter::kUseFetchConst);
  constexpr u32 kArbitraryUseFetchConst =
      std::to_underlying(rex::xenos::ArbitraryFilter::kUseFetchConst);
  Instruction instruction{};
  instruction.is_fetch = true;
  // Opcode, source, destination, fetch valid only, fetch constant and an XYZ source swizzle.
  instruction.words[0] = std::to_underlying(ucode::FetchOpcode::kTextureFetch) | (src << 5) |
                         (dest << 12) | (u32{1} << 19) | (fetch_constant << 20) |
                         (u32{0b10'01'00} << 26);
  // XYZW destination, filters from the fetch constant and the computed LOD.
  instruction.words[1] = 0b011'010'001'000 | (kUseFetchConst << 12) | (kUseFetchConst << 14) |
                         (kUseFetchConst << 16) | (kAnisoUseFetchConst << 18) |
                         (kArbitraryUseFetchConst << 21) | (kUseFetchConst << 24) |
                         (kUseFetchConst << 26) | (u32{1} << 28);
  // Pixel center sampling and the 2D dimension.
  instruction.words[2] = (std::to_underlying(rex::xenos::SampleLocation::kCenter) << 1) |
                         (std::to_underlying(rex::xenos::FetchOpDimension::k2D) << 14);
  return instruction;
}

/**
 * vfetch_full dest.xyzw, src.x, vf0 of 4 floats with a stride of 4 dwords. vf0 is fetch constant
 * 95, group 31 and constant 2, as the compiler numbers them.
 */
inline Instruction VertexFetchPosition(u32 dest, u32 src) {
  constexpr u32 k32x4Float = std::to_underlying(rex::xenos::VertexFormat::k_32_32_32_32_FLOAT);
  Instruction instruction{};
  instruction.is_fetch = true;
  instruction.words[0] = std::to_underlying(ucode::FetchOpcode::kVertexFetch) | (src << 5) |
                         (dest << 12) | (u32{1} << 19) | (u32{31} << 20) | (u32{2} << 25);
  instruction.words[1] = 0b011'010'001'000 | (k32x4Float << 16);
  instruction.words[2] = 4;
  return instruction;
}

}  // namespace ucode_corpus_detail

/**
 * Builds a vertex shader with a vfetch of the position, alu_count ALU operations, a position export
 * and interpolator_count interpolator exports (1 to 16).
 */
inline std::vector<rex::u32> BuildVertexUcode(rex::u32 alu_count, rex::u32 interpolator_count) {
  namespace detail = ucode_corpus_detail;
  constexpr rex::u32 kPosition = 1;
  constexpr rex::u32 kFirstTemp = 2;
  std::vector<detail::Instruction> instructions;
  instructions.push_back(detail::VertexFetchPosition(kPosition, 0));
  detail::AppendAluChain(instructions, alu_count, kPosition, 1, kFirstTemp);
  const rex::u32 last = alu_count ? kFirstTemp + (alu_count - 1) % 8 : kPosition;
  instructions.push_back(
      detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kVSPosition), last));
  for (rex::u32 i = 0; i < interpolator_count; ++i) {
    instructions.push_back(
        detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kVSInterpolator0) + i,
                       kFirstTemp + i % 8));
  }
  return detail::AssembleExecs(instructions);
}

/**
 * Builds a pixel shader with tfetch_count 2D texture fetches (1 to 4) from fetch constants 0 up, at
 * the coordinates in r0, then alu_count ALU operations and an oC0 export.
 */
inline std::vector<rex::u32> BuildPixelUcode(rex::u32 tfetch_count, rex::u32 alu_count) {
  namespace detail = ucode_corpus_detail;
  constexpr rex::u32 kFirstTemp = 5;
  std::vector<detail::Instruction> instructions;
  instructions.reserve(tfetch_count + alu_count + 1);
  for (rex::u32 i = 0; i < tfetch_count; ++i) {
    instructions.push_back(detail::TextureFetch2D(1 + i, 0, i));
  }
  detail::AppendAluChain(instructions, alu_count, 0, 1 + tfetch_count, kFirstTemp);
  const rex::u32 last = alu_count ? kFirstTemp + (alu_count - 1) % 8 : 0;
  instructions.push_back(
      detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), last));
  return detail::AssembleExecs(instructions);
}

/** The fetch constants of BuildForcedFilteringPixelUcode whose fetch filters a point constant. */
constexpr rex::u32 kForcedFilteringFetchMask = 0b1000'1110;

/**
 * A pixel shader that fetches tf0 to tf7 and exports r1 to oC0. The fetches of tf1 (mag filter),
 * tf2 (mip filter), tf3 (volume mag filter of a 3D or stacked fetch) and tf7 (anisotropy) filter
 * where the fetch constant has point filters. The fetches of the other constants do not: tf0 has
 * the filters of the fetch constant, tf4 a point volume filter, tf5 the volume filters of the
 * fetch constant, tf6 a linear volume filter of a 2D fetch.
 */
inline std::vector<rex::u32> BuildForcedFilteringPixelUcode() {
  namespace detail = ucode_corpus_detail;
  using rex::xenos::AnisoFilter;
  using rex::xenos::FetchOpDimension;
  using rex::xenos::TextureFilter;
  const auto fetch = [](rex::u32 index, FetchOpDimension dimension, TextureFilter mag,
                        TextureFilter mip, TextureFilter volume_mag, AnisoFilter aniso) {
    detail::Instruction instruction = detail::TextureFetch2D(1, 0, index);
    constexpr rex::u32 kFilters = (rex::u32{0b11} << 12) | (rex::u32{0b11} << 16) |
                                  (rex::u32{0b111} << 18) | (rex::u32{0b11} << 24);
    instruction.words[1] = (instruction.words[1] & ~kFilters) | (std::to_underlying(mag) << 12) |
                           (std::to_underlying(mip) << 16) | (std::to_underlying(aniso) << 18) |
                           (std::to_underlying(volume_mag) << 24);
    instruction.words[2] =
        (instruction.words[2] & ~(rex::u32{0b11} << 14)) | (std::to_underlying(dimension) << 14);
    return instruction;
  };
  constexpr auto kUseConstant = TextureFilter::kUseFetchConst;
  constexpr auto kAnisoConstant = AnisoFilter::kUseFetchConst;
  return detail::AssembleExecs(
      {fetch(0, FetchOpDimension::k2D, kUseConstant, kUseConstant, kUseConstant, kAnisoConstant),
       fetch(1, FetchOpDimension::k2D, TextureFilter::kLinear, kUseConstant, kUseConstant,
             kAnisoConstant),
       fetch(2, FetchOpDimension::k2D, kUseConstant, TextureFilter::kLinear, kUseConstant,
             kAnisoConstant),
       fetch(3, FetchOpDimension::k3DOrStacked, kUseConstant, kUseConstant, TextureFilter::kLinear,
             kAnisoConstant),
       fetch(4, FetchOpDimension::k3DOrStacked, kUseConstant, kUseConstant, TextureFilter::kPoint,
             kAnisoConstant),
       fetch(5, FetchOpDimension::k3DOrStacked, TextureFilter::kPoint, kUseConstant, kUseConstant,
             kAnisoConstant),
       fetch(6, FetchOpDimension::k2D, kUseConstant, kUseConstant, TextureFilter::kLinear,
             kAnisoConstant),
       fetch(7, FetchOpDimension::k2D, kUseConstant, kUseConstant, kUseConstant,
             AnisoFilter::kMax21),
       detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)});
}

/** A pixel shader of one exec_end that exports r0 to oC0. */
inline std::vector<rex::u32> BuildTrivialPixelUcode() {
  namespace detail = ucode_corpus_detail;
  return detail::AssembleExecs(
      {detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 0)});
}

/**
 * Builds a pixel shader of one loop that fetches tf0 and adds it to r2: loop_start, exec,
 * loop_end, then an exec_end exporting r2 to oC0.
 */
inline std::vector<rex::u32> BuildLoopPixelUcode() {
  namespace detail = ucode_corpus_detail;
  using rex::u32;
  constexpr u32 kLoopStart = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kLoopStart);
  constexpr u32 kLoopEnd = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kLoopEnd);
  // 4 control flow instructions in 2 pairs, then the instructions from address 2.
  std::vector<u32> ucode(size_t{2 + 3} * 3);
  // loop_start i0, L3 and loop_end i0, L1.
  detail::WriteControlFlow(ucode, 0, 3, kLoopStart << 12);
  detail::WriteExec(ucode, 1, false, 2, 2, 0b01);
  detail::WriteControlFlow(ucode, 2, 1, kLoopEnd << 12);
  detail::WriteExec(ucode, 3, true, 4, 1, 0b00);
  const detail::Instruction instructions[] = {
      detail::TextureFetch2D(1, 0, 0),
      detail::Alu(rex::xenos::ucode::AluVectorOpcode::kAdd, 2, false, 0b1111, {2, true}, {1, true},
                  {0, true}),
      detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 2),
  };
  for (size_t i = 0; i < std::size(instructions); ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              ucode.begin() + static_cast<std::ptrdiff_t>(2 + i) * 3);
  }
  return ucode;
}

/**
 * Builds a pixel shader that calls a subroutine: add r1, r0, r0, then call L3, then an exec_end
 * exporting r1 to oC0, and at L3 add r1, r1, r1 followed by ret.
 */
inline std::vector<rex::u32> BuildCallPixelUcode() {
  namespace detail = ucode_corpus_detail;
  using rex::u32;
  constexpr u32 kCondCall = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kCondCall);
  constexpr u32 kReturn = std::to_underlying(rex::xenos::ucode::ControlFlowOpcode::kReturn);
  // 6 control flow instructions in 3 pairs, then the instructions from address 3.
  std::vector<u32> ucode(size_t{3 + 3} * 3);
  detail::WriteExec(ucode, 0, false, 3, 1, 0b00);
  // Unconditional call to control flow instruction 3.
  detail::WriteControlFlow(ucode, 1, 3 | (u32{1} << 13), kCondCall << 12);
  detail::WriteExec(ucode, 2, true, 4, 1, 0b00);
  detail::WriteExec(ucode, 3, false, 5, 1, 0b00);
  detail::WriteControlFlow(ucode, 4, 0, kReturn << 12);
  const detail::Instruction instructions[] = {
      detail::Alu(rex::xenos::ucode::AluVectorOpcode::kAdd, 1, false, 0b1111, {0, true}, {0, true},
                  {0, true}),
      detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1),
      detail::Alu(rex::xenos::ucode::AluVectorOpcode::kAdd, 1, false, 0b1111, {1, true}, {1, true},
                  {0, true}),
  };
  for (size_t i = 0; i < std::size(instructions); ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              ucode.begin() + static_cast<std::ptrdiff_t>(3 + i) * 3);
  }
  return ucode;
}

/** How the second eA write of BuildMemExportVertexUcode gets its stream. */
enum class SecondMemExportStream : rex::u8 {
  kConstant,        /**< mad eA, r0, c0, c6. */
  kAddressRelative, /**< mad eA, r0, c0, c[6+a0]. */
  kTemp,            /**< mad eA, r0, c0, r2. */
  kTempMultiplier,  /**< mad eA, r0, r3, c6. */
  kVectorXYZ,       /**< mad eA.xyz, r0, c0, c6, leaving W. */
  kScalarW,         /**< mad eA.xyz, r0, c0, c6 with retain_prev eA.w. */
};

/**
 * Builds a vertex shader of two memory exports of r1 to eM0, the first through
 * mad eA, r0, c0, c5 and the second as second says, then a position export of r0, or with pixel
 * a pixel shader ending with an oC0 export of r0.
 */
inline std::vector<rex::u32> BuildMemExportVertexUcode(SecondMemExportStream second,
                                                       bool pixel = false) {
  namespace detail = ucode_corpus_detail;
  using rex::u32;
  using Opcode = rex::xenos::ucode::ControlFlowOpcode;
  using Vector = rex::xenos::ucode::AluVectorOpcode;
  using Export = rex::xenos::ucode::ExportRegister;
  using Scalar = rex::xenos::ucode::AluScalarOpcode;
  constexpr u32 kAlloc = std::to_underlying(Opcode::kAlloc) << 12;
  constexpr u32 kAllocPosition = 1 << 9;
  constexpr u32 kAllocMemory = 3 << 9;
  constexpr u32 kFirst = 3;
  constexpr u32 kEA = std::to_underlying(Export::kExportAddress);
  constexpr u32 kEM0 = std::to_underlying(Export::kExportData0);
  // 6 control flow instructions in 3 pairs, then the instructions from address 3.
  std::vector<u32> ucode(size_t{kFirst + 5} * 3);
  detail::WriteControlFlow(ucode, 0, 0, kAllocMemory | kAlloc);
  detail::WriteExec(ucode, 1, false, kFirst, 2, 0);
  detail::WriteControlFlow(ucode, 2, 0, kAllocMemory | kAlloc);
  detail::WriteExec(ucode, 3, false, kFirst + 2, 2, 0);
  detail::WriteControlFlow(ucode, 4, 0, kAllocPosition | kAlloc);
  detail::WriteExec(ucode, 5, true, kFirst + 4, 1, 0);
  detail::Instruction second_ea =
      detail::Alu(Vector::kMad, kEA, true, 0b1111, {0, true}, {0, false}, {6, false});
  switch (second) {
    case SecondMemExportStream::kTemp:
      second_ea = detail::Alu(Vector::kMad, kEA, true, 0b1111, {0, true}, {0, false}, {2, true});
      break;
    case SecondMemExportStream::kTempMultiplier:
      second_ea = detail::Alu(Vector::kMad, kEA, true, 0b1111, {0, true}, {3, true}, {6, false});
      break;
    case SecondMemExportStream::kVectorXYZ:
      second_ea = detail::Alu(Vector::kMad, kEA, true, 0b0111, {0, true}, {0, false}, {6, false});
      break;
    case SecondMemExportStream::kScalarW:
      second_ea = detail::Alu(Vector::kMad, kEA, true, 0b0111, {0, true}, {0, false}, {6, false},
                              Scalar::kRetainPrev, 0, 0b1000);
      break;
    default:
      break;
  }
  if (second == SecondMemExportStream::kAddressRelative) {
    // const_1_rel_abs and const_address_register_relative: the second constant is c[6+a0].
    second_ea.words[1] |= (u32{1} << 30) | (u32{1} << 29);
  }
  const detail::Instruction instructions[] = {
      detail::Alu(Vector::kMad, kEA, true, 0b1111, {0, true}, {0, false}, {5, false}),
      detail::Export(kEM0, 1),
      second_ea,
      detail::Export(kEM0, 1),
      detail::Export(std::to_underlying(pixel ? Export::kPSColor0 : Export::kVSPosition), 0),
  };
  for (size_t i = 0; i < std::size(instructions); ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              ucode.begin() + static_cast<std::ptrdiff_t>(kFirst + i) * 3);
  }
  return ucode;
}

/**
 * Builds a vertex shader of one memory export of r1 to eM0 and r2 to eM1 through
 * mad eA, r0, c0, c5, then a position export of r0.
 */
inline std::vector<rex::u32> BuildMemExportTwoElementVertexUcode() {
  namespace detail = ucode_corpus_detail;
  using rex::u32;
  using Opcode = rex::xenos::ucode::ControlFlowOpcode;
  using Vector = rex::xenos::ucode::AluVectorOpcode;
  using Export = rex::xenos::ucode::ExportRegister;
  constexpr u32 kAlloc = std::to_underlying(Opcode::kAlloc) << 12;
  constexpr u32 kAllocPosition = 1 << 9;
  constexpr u32 kAllocMemory = 3 << 9;
  constexpr u32 kFirst = 2;
  // 4 control flow instructions in 2 pairs, then the instructions from address 2.
  std::vector<u32> ucode(size_t{kFirst + 4} * 3);
  detail::WriteControlFlow(ucode, 0, 0, kAllocMemory | kAlloc);
  detail::WriteExec(ucode, 1, false, kFirst, 3, 0);
  detail::WriteControlFlow(ucode, 2, 0, kAllocPosition | kAlloc);
  detail::WriteExec(ucode, 3, true, kFirst + 3, 1, 0);
  const detail::Instruction instructions[] = {
      detail::Alu(Vector::kMad, std::to_underlying(Export::kExportAddress), true, 0b1111, {0, true},
                  {0, false}, {5, false}),
      detail::Export(std::to_underlying(Export::kExportData0), 1),
      detail::Export(std::to_underlying(Export::kExportData1), 2),
      detail::Export(std::to_underlying(Export::kVSPosition), 0),
  };
  for (size_t i = 0; i < std::size(instructions); ++i) {
    std::copy(instructions[i].words.begin(), instructions[i].words.end(),
              ucode.begin() + static_cast<std::ptrdiff_t>(kFirst + i) * 3);
  }
  return ucode;
}

struct CorpusShader {
  rex::xenos::ShaderType type;
  std::vector<rex::u32> ucode;
};

/**
 * Makes count shaders from a fixed LCG, alternating vertex and pixel shaders, with 8 to 48 ALU
 * operations, 1 to 8 interpolators and 1 to 4 texture fetches. A repeated shape is drawn again, so
 * the shaders are distinct while the shapes last.
 */
inline std::vector<CorpusShader> MakeCorpus(rex::u32 count, rex::u32 seed) {
  rex::u32 state = seed;
  const auto next = [&state](rex::u32 range) {
    state = state * 1664525u + 1013904223u;
    return (state >> 16) % range;
  };
  std::set<std::tuple<bool, rex::u32, rex::u32>> shapes;
  std::vector<CorpusShader> corpus;
  corpus.reserve(count);
  for (rex::u32 i = 0; i < count; ++i) {
    const bool vertex = !(i & 1);
    rex::u32 alu_count = 0;
    rex::u32 other = 0;
    for (rex::u32 attempt = 0; attempt < 64; ++attempt) {
      alu_count = 8 + next(41);
      other = vertex ? 1 + next(8) : 1 + next(4);
      if (shapes.emplace(vertex, alu_count, other).second) {
        break;
      }
    }
    if (vertex) {
      corpus.push_back({rex::xenos::ShaderType::kVertex, BuildVertexUcode(alu_count, other)});
    } else {
      corpus.push_back({rex::xenos::ShaderType::kPixel, BuildPixelUcode(other, alu_count)});
    }
  }
  return corpus;
}

}  // namespace rex::test
