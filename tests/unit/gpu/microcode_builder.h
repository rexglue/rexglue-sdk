/**
 * @file        tests/unit/gpu/microcode_builder.h
 * @brief       Assembles shader microcode from field values for the tests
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
#include <vector>

#include <rex/types.h>
#include <rex/xenos/ucode.h>

namespace shader_test {

using rex::u32;
using rex::xenos::ucode::AluScalarOpcode;
using rex::xenos::ucode::AluVectorOpcode;
using rex::xenos::ucode::ControlFlowOpcode;

/** The component selectors of a swizzle, x to w. */
constexpr u32 kX = 0;
constexpr u32 kY = 1;
constexpr u32 kZ = 2;
constexpr u32 kW = 3;

/** One control flow instruction, 48 bits split into the two words the pair packing uses. */
struct Cf {
  u32 d0 = 0;
  u32 d1 = 0;
  /** An exec takes its address from the position of the instruction in the body. */
  bool is_exec = false;
  u32 body_index = 0;
};

/** The sequence bits of an exec: one bit per instruction, set for a fetch. */
inline u32 Sequence(std::initializer_list<bool> is_fetch) {
  u32 sequence = 0;
  u32 shift = 0;
  for (bool fetch : is_fetch) {
    sequence |= (fetch ? 1u : 0u) << shift;
    shift += 2;
  }
  return sequence;
}

inline Cf Exec(u32 body_index, u32 count, u32 sequence, bool end = false, bool is_yield = false) {
  Cf cf;
  cf.is_exec = true;
  cf.body_index = body_index;
  cf.d0 = (count << 12) | ((is_yield ? 1u : 0u) << 15) | (sequence << 16);
  cf.d1 = (1u << 9) | ((end ? 2u : 1u) << 12);
  return cf;
}

inline Cf CondExec(u32 bool_address, bool condition, u32 body_index, u32 count, u32 sequence,
                   bool end = false) {
  Cf cf;
  cf.is_exec = true;
  cf.body_index = body_index;
  cf.d0 = (count << 12) | (sequence << 16);
  cf.d1 = (bool_address << 2) | ((condition ? 1u : 0u) << 10) | ((end ? 4u : 3u) << 12);
  return cf;
}

inline Cf PredExec(bool condition, u32 body_index, u32 count, u32 sequence, bool end = false) {
  Cf cf;
  cf.is_exec = true;
  cf.body_index = body_index;
  cf.d0 = (count << 12) | (sequence << 16);
  cf.d1 = (1u << 9) | ((condition ? 1u : 0u) << 10) | ((end ? 6u : 5u) << 12);
  return cf;
}

inline Cf LoopStart(u32 loop_id, u32 skip_address, bool repeat = false) {
  Cf cf;
  cf.d0 = skip_address | ((repeat ? 1u : 0u) << 13) | (loop_id << 16);
  cf.d1 = 7u << 12;
  return cf;
}

inline Cf LoopEnd(u32 loop_id, u32 body_address, bool predicated_break = false,
                  bool condition = false) {
  Cf cf;
  cf.d0 = body_address | (loop_id << 16) | ((predicated_break ? 1u : 0u) << 21);
  cf.d1 = ((condition ? 1u : 0u) << 10) | (8u << 12);
  return cf;
}

inline Cf Jump(u32 target, bool unconditional, bool predicated, u32 bool_address, bool condition) {
  Cf cf;
  cf.d0 = target | ((unconditional ? 1u : 0u) << 13) | ((predicated ? 1u : 0u) << 14);
  cf.d1 = (bool_address << 2) | ((condition ? 1u : 0u) << 10) | (11u << 12);
  return cf;
}

inline Cf Call(u32 target) {
  Cf cf;
  cf.d0 = target | (1u << 13);
  cf.d1 = 9u << 12;
  return cf;
}

inline Cf Return() {
  Cf cf;
  cf.d1 = 10u << 12;
  return cf;
}

/** Component relative swizzle field for ALU operands from four selectors. */
inline u32 AluSwizzle(u32 x, u32 y, u32 z, u32 w) {
  return ((x - 0) & 3) | (((y - 1) & 3) << 2) | (((z - 2) & 3) << 4) | (((w - 3) & 3) << 6);
}

constexpr u32 kIdentitySwizzle = 0;

/** The fields of one ALU instruction. */
struct Alu {
  u32 vector_dest = 0;
  bool vector_dest_relative = false;
  bool abs_constants = false;
  u32 scalar_dest = 0;
  bool scalar_dest_relative = false;
  bool export_data = false;
  u32 vector_mask = 0;
  u32 scalar_mask = 0;
  bool vector_clamp = false;
  bool scalar_clamp = false;
  AluScalarOpcode scalar_opcode = AluScalarOpcode::kRetainPrev;
  AluVectorOpcode vector_opcode = AluVectorOpcode::kMax;
  u32 src1_register = 0;
  u32 src2_register = 0;
  u32 src3_register = 0;
  bool src1_temp = true;
  bool src2_temp = true;
  bool src3_temp = true;
  u32 src1_swizzle = kIdentitySwizzle;
  u32 src2_swizzle = kIdentitySwizzle;
  u32 src3_swizzle = kIdentitySwizzle;
  bool src1_negate = false;
  bool src2_negate = false;
  bool src3_negate = false;
  bool predicated = false;
  bool predicate_condition = false;
  bool const_address_register_relative = false;
  bool const_1_relative = false;
  bool const_0_relative = false;
};

inline std::array<u32, 3> Encode(const Alu& a) {
  std::array<u32, 3> w{};
  w[0] = a.vector_dest | ((a.vector_dest_relative ? 1u : 0u) << 6) |
         ((a.abs_constants ? 1u : 0u) << 7) | (a.scalar_dest << 8) |
         ((a.scalar_dest_relative ? 1u : 0u) << 14) | ((a.export_data ? 1u : 0u) << 15) |
         (a.vector_mask << 16) | (a.scalar_mask << 20) | ((a.vector_clamp ? 1u : 0u) << 24) |
         ((a.scalar_clamp ? 1u : 0u) << 25) | (static_cast<u32>(a.scalar_opcode) << 26);
  w[1] = a.src3_swizzle | (a.src2_swizzle << 8) | (a.src1_swizzle << 16) |
         ((a.src3_negate ? 1u : 0u) << 24) | ((a.src2_negate ? 1u : 0u) << 25) |
         ((a.src1_negate ? 1u : 0u) << 26) | ((a.predicate_condition ? 1u : 0u) << 27) |
         ((a.predicated ? 1u : 0u) << 28) | ((a.const_address_register_relative ? 1u : 0u) << 29) |
         ((a.const_1_relative ? 1u : 0u) << 30) | ((a.const_0_relative ? 1u : 0u) << 31);
  w[2] = a.src3_register | (a.src2_register << 8) | (a.src1_register << 16) |
         (static_cast<u32>(a.vector_opcode) << 24) | ((a.src3_temp ? 1u : 0u) << 29) |
         ((a.src2_temp ? 1u : 0u) << 30) | ((a.src1_temp ? 1u : 0u) << 31);
  return w;
}

/** The destination swizzle of a fetch: 0 to 3 pick x to w, 4 is 0.0, 5 is 1.0, 7 keeps. */
inline u32 FetchSwizzle(u32 x, u32 y, u32 z, u32 w) {
  return x | (y << 3) | (z << 6) | (w << 9);
}

constexpr u32 kFetchZero = 4;
constexpr u32 kFetchOne = 5;
constexpr u32 kFetchKeep = 7;

/** The fields of one texture fetch. */
struct TexFetchFields {
  u32 opcode = 1;
  u32 source = 0;
  u32 destination = 0;
  u32 destination_swizzle = FetchSwizzle(0, 1, 2, 3);
  u32 constant = 0;
  /** Two bits per coordinate component, x to z, absolute. */
  u32 source_swizzle = 0b100100;
  u32 dimension = 1;
  bool unnormalized = false;
  /** The filter overrides, each with the value that uses the fetch constant. */
  u32 mag_filter = 3;
  u32 min_filter = 3;
  u32 mip_filter = 3;
  u32 aniso_filter = 7;
  u32 vol_mag_filter = 3;
  u32 vol_min_filter = 3;
  bool computed_lod = true;
  bool register_lod = false;
  bool register_gradients = false;
  /** In 1/16 steps, -64 to 63. */
  int lod_bias = 0;
  int offset_x = 0;
  int offset_y = 0;
  int offset_z = 0;
  bool predicated = false;
  bool predicate_condition = false;
  bool source_relative = false;
};

inline std::array<u32, 3> Encode(const TexFetchFields& f) {
  std::array<u32, 3> w{};
  w[0] = f.opcode | (f.source << 5) | ((f.source_relative ? 1u : 0u) << 11) |
         (f.destination << 12) | (1u << 19) | (f.constant << 20) |
         ((f.unnormalized ? 1u : 0u) << 25) | (f.source_swizzle << 26);
  w[1] = f.destination_swizzle | (f.mag_filter << 12) | (f.min_filter << 14) |
         (f.mip_filter << 16) | (f.aniso_filter << 18) | (f.vol_mag_filter << 24) |
         (f.vol_min_filter << 26) | ((f.computed_lod ? 1u : 0u) << 28) |
         ((f.register_lod ? 1u : 0u) << 29) | ((f.predicated ? 1u : 0u) << 31);
  w[2] = (f.register_gradients ? 1u : 0u) | ((static_cast<u32>(f.lod_bias) & 0x7F) << 2) |
         (f.dimension << 14) | ((static_cast<u32>(f.offset_x) & 0x1F) << 16) |
         ((static_cast<u32>(f.offset_y) & 0x1F) << 21) |
         ((static_cast<u32>(f.offset_z) & 0x1F) << 26) | ((f.predicate_condition ? 1u : 0u) << 31);
  return w;
}

/** The fields of one vertex fetch. */
struct VtxFetchFields {
  u32 source = 0;
  /** The component of the source register that holds the index. */
  u32 source_swizzle = kX;
  /** The vertex format number of a fetch bound to a declaration, with its sign and integer flag. */
  u32 format = 0;
  bool is_signed = false;
  bool is_integer = false;
  u32 destination = 0;
  u32 destination_swizzle = FetchSwizzle(0, 1, 2, 3);
  u32 constant_group = 0;
  bool mini = false;
  bool predicated = false;
  bool predicate_condition = false;
  u32 stride = 0;
  /** The offset in dwords. */
  i32 offset = 0;
  /** The prefetch count field, 1 less than the count. */
  u32 prefetch_count = 0;
  i32 exp_adjust = 0;
  /** The signed_rf_mode bit, 1 for the mode without a zero. */
  u32 signed_rf_mode = 0;
};

inline std::array<u32, 3> Encode(const VtxFetchFields& f) {
  std::array<u32, 3> w{};
  w[0] = 0 | (f.source << 5) | (f.destination << 12) | (1u << 19) | (f.constant_group << 20) |
         (f.prefetch_count << 27) | (f.source_swizzle << 30);
  w[1] = f.destination_swizzle | ((f.is_signed ? 1u : 0u) << 12) |
         ((f.is_integer ? 1u : 0u) << 13) | (f.signed_rf_mode << 14) | (f.format << 16) |
         ((static_cast<u32>(f.exp_adjust) & 0x3F) << 24) | ((f.mini ? 1u : 0u) << 30) |
         ((f.predicated ? 1u : 0u) << 31);
  w[2] = f.stride | ((static_cast<u32>(f.offset) & 0x7FFFFF) << 8) |
         ((f.predicate_condition ? 1u : 0u) << 31);
  return w;
}

/** A program: control flow instructions followed by the body they execute. */
class Program {
 public:
  Program& Add(const Cf& cf) {
    control_flow_.push_back(cf);
    return *this;
  }
  /** Adds an instruction to the body and returns its index in the body. */
  u32 AddBody(const std::array<u32, 3>& words) {
    body_.push_back(words);
    return static_cast<u32>(body_.size() - 1);
  }
  u32 AddBody(const Alu& a) { return AddBody(Encode(a)); }
  u32 AddBody(const TexFetchFields& f) { return AddBody(Encode(f)); }
  u32 AddBody(const VtxFetchFields& f) { return AddBody(Encode(f)); }

  /** Returns the microcode words as the shader reads them. */
  [[nodiscard]] std::vector<u32> Words() const {
    const u32 slots = static_cast<u32>((control_flow_.size() + 1) / 2);
    std::vector<u32> words;
    for (u32 pair = 0; pair < slots; ++pair) {
      Cf a = control_flow_[size_t{pair} * 2];
      Cf b =
          size_t{pair} * 2 + 1 < control_flow_.size() ? control_flow_[size_t{pair} * 2 + 1] : Cf{};
      if (a.is_exec) {
        a.d0 |= slots + a.body_index;
      }
      if (b.is_exec) {
        b.d0 |= slots + b.body_index;
      }
      words.push_back(a.d0);
      words.push_back((a.d1 & 0xFFFF) | ((b.d0 & 0xFFFF) << 16));
      words.push_back((b.d0 >> 16) | ((b.d1 & 0xFFFF) << 16));
    }
    for (const auto& instruction : body_) {
      words.insert(words.end(), instruction.begin(), instruction.end());
    }
    return words;
  }

 private:
  std::vector<Cf> control_flow_;
  std::vector<std::array<u32, 3>> body_;
};

}  // namespace shader_test
