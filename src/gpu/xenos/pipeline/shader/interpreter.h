/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

#include <rex/assert.h>
#include <rex/xenos/ucode.h>
#include "gpu/xenos/pipeline/shader/shader.h"
#include <rex/xenos/register.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/state.h>
#include <rex/guest.h>

namespace rex::gpu {

class ShaderInterpreter {
 public:
  ShaderInterpreter(const xenos::RegisterFile& register_file, IPhysicalMemory& memory)
      : register_file_(register_file), physical_memory_(memory) {}

  class ExportSink {
   public:
    virtual ~ExportSink() = default;
    virtual void AllocExport(xenos::ucode::AllocType /*type*/, u32 /*size*/) {}
    virtual void Export(xenos::ucode::ExportRegister /*export_register*/, const f32* /*value*/,
                        u32 /*value_mask*/) {}
  };

  void SetExportSink(ExportSink* new_export_sink) { export_sink_ = new_export_sink; }

  /**
   * Rounds a finite result of a host approximation to fewer mantissa bits, to nearest with halfway
   * values away from zero. A result that would round to infinity keeps its truncated value.
   *
   * @param value The float result.
   * @param mantissa_bits The mantissa bits to keep, 1 to 22.
   * @return The rounded result. Infinity, NaN and signed zero are unchanged.
   */
  static f32 ReduceFloatPrecision(f32 value, u32 mantissa_bits);
  /**
   * The cube instruction's 2 * major axis, like mul: a zero gives +0, an overflow the largest
   * finite value of its sign, and a NaN keeps its bits.
   */
  static f32 CubeMajorAxisTimes2(f32 major_axis);
  /**
   * Whether muls_prev2 multiplies rather than giving -FLT_MAX: ps > -FLT_MAX and src0.b > 0, so a
   * NaN or -Inf fails and a +Inf passes.
   */
  static bool MulsPrev2Multiplies(f32 previous_scalar, f32 b);
  /**
   * The max4 result: W, then Z, Y and X in turn replacing it when greater than or equal. A NaN in W
   * is the result, NaNs in the other lanes are skipped, and the lowest of equal lanes wins.
   */
  static f32 Max4(const f32* lanes);

  const f32* GetTempRegisters() const { return &temp_registers_[0][0]; }
  f32* GetTempRegisters() { return &temp_registers_[0][0]; }

  /**
   * Reports whether the shader can be interpreted.
   *
   * Texture fetch instructions are not supported.
   */
  static bool CanInterpretShader(const Shader& shader) {
    REX_ASSERT(shader.IsUcodeAnalyzed());
    if (shader.HasTextureFetchInstructionResults()) {
      return false;
    }
    return true;
  }
  void SetShader(xenos::ShaderType shader_type, const u32* ucode) {
    shader_type_ = shader_type;
    ucode_ = ucode;
  }
  void SetShader(const Shader& shader) {
    REX_ASSERT(CanInterpretShader(shader));
    SetShader(shader.GetType(), shader.GetUcodeDwords());
  }

  void Execute();

 private:
  struct State {
    xenos::ucode::VertexFetchInstruction vfetch_full_last;
    u32 vfetch_address_dwords;
    f32 previous_scalar;
    u32 call_stack_depth;
    u32 call_return_addresses[4];
    u32 loop_stack_depth;
    xenos::LoopConstant loop_constants[4];
    u32 loop_iterators[4];
    i32 address_register;
    bool predicate;

    void Reset() { *this = {}; }

    /**
     * Returns the loop address clamped to the sequencer range of [-256, 256] from the IPR2015-00325
     * specification.
     */
    i32 GetLoopAddress() const {
      REX_ASSERT(loop_stack_depth != 0);
      if (!loop_stack_depth) {
        return 0;
      }
      const u32 level = loop_stack_depth - 1;
      xenos::LoopConstant loop_constant = loop_constants[level];
      return std::min(
          INT32_C(256),
          std::max(INT32_C(-256),
                   static_cast<i32>(static_cast<i32>(loop_iterators[level]) * loop_constant.step +
                                    loop_constant.start)));
    }
  };

  static f32 FlushDenormal(f32 value) {
    return std::bit_cast<f32>(alu::FlushDenormalBits(std::bit_cast<u32>(value)));
  }
  /** Comparisons see denormals as zeros. All are false with a NaN. */
  static bool IsEqual(f32 a, f32 b) { return FlushDenormal(a) == FlushDenormal(b); }
  static bool IsGreater(f32 a, f32 b) { return std::isgreater(FlushDenormal(a), FlushDenormal(b)); }
  static bool IsGreaterEqual(f32 a, f32 b) {
    return std::isgreaterequal(FlushDenormal(a), FlushDenormal(b));
  }

  u32 GetTempRegisterIndex(u32 address, bool is_relative) const {
    return (static_cast<i32>(address) + (is_relative ? state_.GetLoopAddress() : 0)) &
           ((UINT32_C(1) << xenos::kMaxShaderTempRegistersLog2) - 1);
  }
  const f32* GetTempRegister(u32 address, bool is_relative) const {
    return temp_registers_[GetTempRegisterIndex(address, is_relative)];
  }
  f32* GetTempRegister(u32 address, bool is_relative) {
    return temp_registers_[GetTempRegisterIndex(address, is_relative)];
  }
  const std::array<f32, 4> GetFloatConstant(u32 address, bool is_relative,
                                            bool relative_address_is_a0) const;

  bool RoundsTowardZero() const {
    return shader_type_ == xenos::ShaderType::kVertex && alu_precision_.round_toward_zero;
  }
  /**
   * Guest ALU sums and products, the console's with alu_round_toward_zero. 0 or a denormal times
   * anything is +0, and the terms of a dot product are added from the last one to the first.
   */
  f32 LoadAluOperand(f32 value) const;
  f32 AluFloor(f32 value) const;
  f32 AluTruncate(f32 value) const;
  f32 AluSaturate(f32 value) const;
  f32 AluAdd(f32 a, f32 b) const;
  f32 AluSubtract(f32 a, f32 b) const;
  f32 AluMultiply(f32 a, f32 b) const;
  f32 AluMultiplyAdd(f32 a, f32 b, f32 c) const;
  f32 AluDot(std::span<const f32> a, std::span<const f32> b, f32 addend) const;
  /**
   * RCP, RSQ, SQRT, EXP or LOG: the console's estimate with alu_exact_scalar_estimates in vertex
   * shaders, otherwise the host result rounded to 21 mantissa bits.
   */
  f32 AluScalarEstimate(alu::ScalarEstimateOp op, f32 value) const;

  void ExecuteALUInstruction(xenos::ucode::AluInstruction instr);
  void StoreFetchResult(u32 dest, bool is_dest_relative, u32 swizzle, const f32* value);
  void ExecuteVertexFetchInstruction(xenos::ucode::VertexFetchInstruction instr);

  const xenos::RegisterFile& register_file_;
  IPhysicalMemory& physical_memory_;

  ExportSink* export_sink_ = nullptr;

  xenos::ShaderType shader_type_ = xenos::ShaderType::kVertex;
  const u32* ucode_ = nullptr;
  /** Taken from GetAluPrecision when execution starts. */
  alu::Precision alu_precision_;

  f32 temp_registers_[xenos::kMaxShaderTempRegisters][4];

  State state_;
};

}  // namespace rex::gpu
