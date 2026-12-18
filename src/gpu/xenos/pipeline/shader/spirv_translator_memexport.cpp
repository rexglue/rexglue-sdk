/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2024 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <utility>

#include <SPIRV/GLSL.std.450.h>

#include <rex/assert.h>
#include <rex/xenos/ucode.h>
#include "gpu/xenos/memexport_format.h"
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include <rex/bit.h>

namespace rex::gpu {

void SPIRVShaderTranslator::ExportToMemory(u8 export_em) {
  if (!export_em) {
    return;
  }

  REX_ASSERT((export_em & ~GetCurrentShader().GetMemExportEMWritten()) == 0);

  if (!IsMemExportSupported()) {
    return;
  }

  std::optional<SPIRVBuilder::IfBuilder> if_memexport_allowed;
  if (main_memexport_allowed_ != spv::NoResult) {
    if_memexport_allowed.emplace(main_memexport_allowed_, spv::SelectionControlDontFlattenMask,
                                 *builder_);
  }

  std::optional<SPIRVBuilder::IfBuilder> if_pixel_not_killed;
  if (var_main_kill_pixel_ != spv::NoResult) {
    if_pixel_not_killed.emplace(
        builder_->createUnaryOp(spv::OpLogicalNot, type_bool,
                                builder_->createLoad(var_main_kill_pixel_, spv::NoPrecision)),
        spv::SelectionControlDontFlattenMask, *builder_);
  }

  spv::Id ea_vector =
      builder_->createUnaryOp(spv::OpBitcast, type_uint4,
                              builder_->createLoad(var_main_memexport_address_, spv::NoPrecision));
  // Z takes all 12 bits of 0x4B0, as draw_state::AddMemExportRanges does.
  id_vector_temp_.clear();
  for (u32 shift : xenos::kMemExportAddressCheckShifts) {
    id_vector_temp_.push_back(builder_->makeUintConstant(shift));
  }
  spv::Id address_validation_shift = builder_->makeCompositeConstant(type_uint4, id_vector_temp_);
  id_vector_temp_.clear();
  for (u32 value : xenos::kMemExportAddressCheckValues) {
    id_vector_temp_.push_back(builder_->makeUintConstant(value));
  }
  spv::Id address_validation_value = builder_->makeCompositeConstant(type_uint4, id_vector_temp_);
  SPIRVBuilder::IfBuilder if_address_valid(
      builder_->createUnaryOp(
          spv::OpAll, type_bool,
          builder_->createBinOp(spv::OpIEqual, type_bool4,
                                builder_->createBinOp(spv::OpShiftRightLogical, type_uint4,
                                                      ea_vector, address_validation_shift),
                                address_validation_value)),
      spv::SelectionControlDontFlattenMask, *builder_, 2, 1);

  using EMIdArray = std::array<spv::Id, xenos::ucode::kMaxMemExportElementCount>;

  auto for_each_em = [&]<std::invocable<u32> F>(F&& fn) {
    u8 em_remaining = export_em;
    u32 em_index;
    while (rex::bit_scan_forward(em_remaining, &em_index)) {
      em_remaining &= ~(static_cast<u8>(1) << em_index);
      fn(em_index);
    }
  };

  EMIdArray em_original;
  for_each_em([&](u32 em_index) {
    em_original[em_index] =
        builder_->createLoad(var_main_memexport_data_[em_index], spv::NoPrecision);
  });

  spv::Id format_word = builder_->createCompositeExtract(ea_vector, type_uint, 2);
  spv::Id swap_red_blue = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, format_word,
                            builder_->makeUintConstant(static_cast<u32>(1) << 19)),
      const_uint_0_);
  EMIdArray em_swapped;
  uint_vector_temp_.clear();
  uint_vector_temp_.push_back(2);
  uint_vector_temp_.push_back(1);
  uint_vector_temp_.push_back(0);
  uint_vector_temp_.push_back(3);
  for_each_em([&](u32 em_index) {
    em_swapped[em_index] = builder_->createTriOp(
        spv::OpSelect, type_float4,
        builder_->smearScalar(spv::NoPrecision, swap_red_blue, type_bool4),
        builder_->createRvalueSwizzle(spv::NoPrecision, type_float4, em_original[em_index],
                                      uint_vector_temp_),
        em_original[em_index]);
  });

  spv::Id is_signed = builder_->createBinOp(
      spv::OpINotEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, format_word,
                            builder_->makeUintConstant(static_cast<u32>(1) << 16)),
      const_uint_0_);
  spv::Id is_norm = builder_->createBinOp(
      spv::OpIEqual, type_bool,
      builder_->createBinOp(spv::OpBitwiseAnd, type_uint, format_word,
                            builder_->makeUintConstant(static_cast<u32>(1) << 17)),
      const_uint_0_);

  const bool console_conversion = IsMemExportConsoleConversion();

  auto make_uint_constant = [&](u32 value, unsigned int count) -> spv::Id {
    spv::Id scalar = builder_->makeUintConstant(value);
    if (count == 1) {
      return scalar;
    }
    id_vector_temp_.clear();
    id_vector_temp_.resize(count, scalar);
    return builder_->makeCompositeConstant(type_uint_vectors[count - 1], id_vector_temp_);
  };

  // NaN becomes 0, or in the console model an infinity of its sign.
  auto flush_nan = [&](const EMIdArray& em) -> EMIdArray {
    EMIdArray em_flushed;
    for_each_em([&](u32 em_index) {
      spv::Id element_unflushed = em[em_index];
      unsigned int component_count = builder_->getNumComponents(element_unflushed);
      spv::Id replacement = const_float_vectors_0[component_count - 1];
      if (console_conversion) {
        spv::Id uint_type = type_uint_vectors[component_count - 1];
        replacement = builder_->createUnaryOp(
            spv::OpBitcast, type_float_vectors[component_count - 1],
            builder_->createBinOp(
                spv::OpBitwiseOr, uint_type,
                builder_->createBinOp(
                    spv::OpBitwiseAnd, uint_type,
                    builder_->createUnaryOp(spv::OpBitcast, uint_type, element_unflushed),
                    make_uint_constant(0x80000000u, component_count)),
                make_uint_constant(memexport::kNaNSaturateBits, component_count)));
      }
      em_flushed[em_index] = builder_->createTriOp(
          spv::OpSelect, type_float_vectors[component_count - 1],
          builder_->createUnaryOp(spv::OpIsNan, type_bool_vectors[component_count - 1],
                                  element_unflushed),
          replacement, element_unflushed);
    });
    return em_flushed;
  };

  auto make_float_constant_vectors = [&](f32 value) -> std::array<spv::Id, 4> {
    std::array<spv::Id, 4> const_vectors;
    const_vectors[0] = builder_->makeFloatConstant(value);
    id_vector_temp_.clear();
    id_vector_temp_.push_back(const_vectors[0]);
    for (unsigned int component_count_minus_1 = 1; component_count_minus_1 < 4;
         ++component_count_minus_1) {
      id_vector_temp_.push_back(const_vectors[0]);
      const_vectors[component_count_minus_1] = builder_->makeCompositeConstant(
          type_float_vectors[component_count_minus_1], id_vector_temp_);
    }
    return const_vectors;
  };
  std::array<spv::Id, 4> const_float_vectors_minus_1 = make_float_constant_vectors(-1.0f);
  std::array<spv::Id, 4> const_float_vectors_minus_0_5 = make_float_constant_vectors(-0.5f);
  std::array<spv::Id, 4> const_float_vectors_0_5 = make_float_constant_vectors(0.5f);

  // A float constant of count components, one per channel width.
  auto make_width_constant = [&](const std::array<u32, 4>& widths, unsigned int count,
                                 auto value_of_width) -> spv::Id {
    id_vector_temp_.clear();
    for (unsigned int i = 0; i < count; ++i) {
      id_vector_temp_.push_back(builder_->makeFloatConstant(value_of_width(widths[i])));
    }
    return count > 1
               ? builder_->makeCompositeConstant(type_float_vectors[count - 1], id_vector_temp_)
               : id_vector_temp_.front();
  };

  auto make_width_int_constant = [&](const std::array<u32, 4>& widths, unsigned int count,
                                     auto value_of_width) -> spv::Id {
    id_vector_temp_.clear();
    for (unsigned int i = 0; i < count; ++i) {
      id_vector_temp_.push_back(
          builder_->makeIntConstant(static_cast<int>(value_of_width(widths[i]))));
    }
    return count > 1 ? builder_->makeCompositeConstant(type_int_vectors[count - 1], id_vector_temp_)
                     : id_vector_temp_.front();
  };

  // Console model: round(trunc(v * 2^23) * (2^m - 1) / 2^23), ties up, in 32 bit integers.
  auto normalize_fixed = [&](spv::Id clamped, const std::array<u32, 4>& widths, unsigned int count,
                             bool is_signed) -> spv::Id {
    spv::Id float_type = type_float_vectors[count - 1];
    spv::Id int_type = type_int_vectors[count - 1];
    auto int_constant = [&](auto value_of_width) {
      return make_width_int_constant(widths, count, value_of_width);
    };
    spv::Id q = builder_->createUnaryOp(
        spv::OpConvertFToS, int_type,
        builder_->CreateNoContractionBinOp(
            spv::OpFMul, float_type, clamped,
            make_width_constant(widths, count, [](u32) { return 0x1p23f; })));
    spv::Id quotient = builder_->createBinOp(
        spv::OpShiftRightArithmetic, int_type, q, int_constant([is_signed](u32 width) {
          return memexport::NormQuotientShift(width, is_signed);
        }));
    spv::Id remainder =
        builder_->createBinOp(spv::OpBitwiseAnd, int_type, q, int_constant([is_signed](u32 width) {
                                return memexport::NormRemainderMask(width, is_signed);
                              }));
    spv::Id correction = builder_->createBinOp(
        spv::OpISub, int_type,
        builder_->createBinOp(spv::OpShiftLeftLogical, int_type, remainder,
                              int_constant([is_signed](u32 width) {
                                return memexport::NormMagnitudeBits(width, is_signed);
                              })),
        q);
    correction = builder_->createBinOp(spv::OpIAdd, int_type, correction, int_constant([](u32) {
                                         return u32{1} << (memexport::kNormFractionBits - 1);
                                       }));
    correction =
        builder_->createBinOp(spv::OpShiftRightArithmetic, int_type, correction,
                              int_constant([](u32) { return memexport::kNormFractionBits; }));
    return builder_->createUnaryOp(
        spv::OpConvertSToF, float_type,
        builder_->createBinOp(spv::OpIAdd, int_type, quotient, correction));
  };

  // Console model: half up, a negative value stepping away from zero from a wider fraction.
  auto round_integer = [&](spv::Id value, const std::array<u32, 4>& widths, unsigned int count,
                           bool is_signed) -> spv::Id {
    spv::Id float_type = type_float_vectors[count - 1];
    spv::Id bool_type = type_bool_vectors[count - 1];
    spv::Id integral = builder_->CreateUnaryBuiltinCall(float_type, ext_inst_glsl_std_450_,
                                                        GLSLstd450Trunc, value);
    spv::Id fraction = builder_->CreateUnaryBuiltinCall(
        float_type, ext_inst_glsl_std_450_, GLSLstd450FAbs,
        builder_->CreateNoContractionBinOp(spv::OpFSub, float_type, value, integral));
    spv::Id threshold = const_float_vectors_0_5[count - 1];
    spv::Id direction = const_float_vectors_1[count - 1];
    if (is_signed) {
      spv::Id negative = builder_->createBinOp(spv::OpFOrdLessThan, bool_type, value,
                                               const_float_vectors_0[count - 1]);
      threshold = builder_->createTriOp(
          spv::OpSelect, float_type, negative,
          make_width_constant(widths, count, memexport::NegativeRoundThreshold), threshold);
      direction = builder_->createTriOp(spv::OpSelect, float_type, negative,
                                        const_float_vectors_minus_1[count - 1], direction);
    }
    spv::Id increment = builder_->createTriOp(
        spv::OpSelect, float_type,
        builder_->createBinOp(spv::OpFOrdGreaterThanEqual, bool_type, fraction, threshold),
        direction, const_float_vectors_0[count - 1]);
    return builder_->CreateNoContractionBinOp(spv::OpFAdd, float_type, integral, increment);
  };

  // A normalized channel scaled to its integer range.
  auto scale_norm = [&](spv::Id clamped, const std::array<u32, 4>& widths, unsigned int count,
                        bool is_signed) -> spv::Id {
    if (console_conversion) {
      return normalize_fixed(clamped, widths, count, is_signed);
    }
    return builder_->CreateNoContractionBinOp(
        spv::OpFMul, type_float_vectors[count - 1], clamped,
        make_width_constant(widths, count, [is_signed](u32 width) {
          return memexport::IntegerMax(width, is_signed);
        }));
  };

  // Integer channels saturate to the destination range rather than wrap, as in DXBC. The console
  // model also rounds them half up, which keeps the integral normalized values.
  auto saturate_integer = [&](spv::Id value, const std::array<u32, 4>& widths, unsigned int count,
                              bool is_signed) -> spv::Id {
    spv::Id saturated = builder_->CreateTriBuiltinCall(
        type_float_vectors[count - 1], ext_inst_glsl_std_450_, GLSLstd450FClamp, value,
        make_width_constant(
            widths, count,
            [is_signed](u32 width) { return memexport::IntegerMin(width, is_signed); }),
        make_width_constant(widths, count, [is_signed](u32 width) {
          return memexport::IntegerMax(width, is_signed);
        }));
    return console_conversion ? round_integer(saturated, widths, count, is_signed) : saturated;
  };

  auto pack_8_16_32 = [&](std::array<u32, 4> widths) -> EMIdArray {
    unsigned int component_count;
    std::array<u32, 4> offsets{};
    for (component_count = 0; component_count < widths.size(); ++component_count) {
      if (!widths[component_count]) {
        break;
      }
      assert(widths[component_count] <= 23);
      if (component_count) {
        offsets[component_count] = offsets[component_count - 1] + widths[component_count - 1];
      }
    }
    REX_ASSERT(component_count != 0);

    EMIdArray em_unflushed = em_swapped;
    if (component_count < 4) {
      if (component_count == 1) {
        for_each_em([&](u32 em_index) {
          em_unflushed[em_index] =
              builder_->createCompositeExtract(em_unflushed[em_index], type_float, 0);
        });
      } else {
        uint_vector_temp_.clear();
        for (unsigned int component_index = 0; component_index < component_count;
             ++component_index) {
          uint_vector_temp_.push_back(component_index);
        }
        for_each_em([&](u32 em_index) {
          em_unflushed[em_index] = builder_->createRvalueSwizzle(
              spv::NoPrecision, type_float_vectors[component_count - 1], em_unflushed[em_index],
              uint_vector_temp_);
        });
      }
    }

    EMIdArray em_flushed = flush_nan(em_unflushed);

    SPIRVBuilder::IfBuilder if_signed(is_signed, spv::SelectionControlDontFlattenMask, *builder_);
    EMIdArray em_signed;
    {
      SPIRVBuilder::IfBuilder if_norm(is_norm, spv::SelectionControlDontFlattenMask, *builder_);
      EMIdArray em_norm;
      {
        for_each_em([&](u32 em_index) {
          em_norm[em_index] = scale_norm(
              builder_->CreateTriBuiltinCall(
                  type_float_vectors[component_count - 1], ext_inst_glsl_std_450_, GLSLstd450FClamp,
                  em_flushed[em_index], const_float_vectors_minus_1[component_count - 1],
                  const_float_vectors_1[component_count - 1]),
              widths, component_count, true);
        });
      }
      if_norm.MakeEndIf();
      // All phis come first in the merge block.
      for_each_em([&](u32 em_index) {
        em_signed[em_index] = if_norm.CreateMergePhi(em_norm[em_index], em_flushed[em_index]);
      });
      for_each_em([&](u32 em_index) {
        em_signed[em_index] = saturate_integer(em_signed[em_index], widths, component_count, true);
      });
      for_each_em([&](u32 em_index) {
        em_signed[em_index] = builder_->createUnaryOp(
            spv::OpBitcast, type_uint_vectors[component_count - 1],
            builder_->createUnaryOp(
                spv::OpConvertFToS, type_int_vectors[component_count - 1],
                builder_->CreateNoContractionBinOp(
                    spv::OpFAdd, type_float_vectors[component_count - 1], em_signed[em_index],
                    builder_->createTriOp(
                        spv::OpSelect, type_float_vectors[component_count - 1],
                        builder_->createBinOp(
                            spv::OpFOrdLessThan, type_bool_vectors[component_count - 1],
                            em_signed[em_index], const_float_vectors_0[component_count - 1]),
                        const_float_vectors_minus_0_5[component_count - 1],
                        const_float_vectors_0_5[component_count - 1]))));
      });
    }
    if_signed.MakeBeginElse();
    EMIdArray em_unsigned;
    {
      SPIRVBuilder::IfBuilder if_norm(is_norm, spv::SelectionControlDontFlattenMask, *builder_);
      EMIdArray em_norm;
      {
        for_each_em([&](u32 em_index) {
          em_norm[em_index] = scale_norm(
              builder_->CreateTriBuiltinCall(
                  type_float_vectors[component_count - 1], ext_inst_glsl_std_450_, GLSLstd450FClamp,
                  em_flushed[em_index], const_float_vectors_0[component_count - 1],
                  const_float_vectors_1[component_count - 1]),
              widths, component_count, false);
        });
      }
      if_norm.MakeEndIf();
      for_each_em([&](u32 em_index) {
        em_unsigned[em_index] = if_norm.CreateMergePhi(em_norm[em_index], em_flushed[em_index]);
      });
      for_each_em([&](u32 em_index) {
        em_unsigned[em_index] =
            saturate_integer(em_unsigned[em_index], widths, component_count, false);
      });
      for_each_em([&](u32 em_index) {
        em_unsigned[em_index] = builder_->createUnaryOp(
            spv::OpConvertFToU, type_uint_vectors[component_count - 1],
            builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float_vectors[component_count - 1],
                                               em_unsigned[em_index],
                                               const_float_vectors_0_5[component_count - 1]));
      });
    }
    if_signed.MakeEndIf();
    EMIdArray em_unpacked;
    for_each_em([&](u32 em_index) {
      em_unpacked[em_index] = if_signed.CreateMergePhi(em_signed[em_index], em_unsigned[em_index]);
    });

    EMIdArray em_packed;
    for_each_em([&](u32 em_index) {
      spv::Id element_unpacked = em_unpacked[em_index];
      em_packed[em_index] = component_count > 1
                                ? builder_->createCompositeExtract(element_unpacked, type_uint, 0)
                                : element_unpacked;
      for (unsigned int component_index = 1; component_index < component_count; ++component_index) {
        em_packed[em_index] = builder_->CreateQuadOp(
            spv::OpBitFieldInsert, type_uint, em_packed[em_index],
            builder_->createCompositeExtract(element_unpacked, type_uint, component_index),
            builder_->makeUintConstant(offsets[component_index]),
            builder_->makeUintConstant(widths[component_index]));
      }
      id_vector_temp_.clear();
      id_vector_temp_.resize(4, const_uint_0_);
      id_vector_temp_.front() = em_packed[em_index];
      em_packed[em_index] = builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
    });

    return em_packed;
  };

  SPIRVBuilder::SwitchBuilder format_switch(
      builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, format_word,
                            builder_->makeUintConstant(8), builder_->makeUintConstant(6)),
      spv::SelectionControlDontFlattenMask, *builder_);

  struct FormatCase {
    EMIdArray em_packed;
    u32 element_bytes_log2;
    spv::Id phi_parent;
  };
  std::vector<FormatCase> format_cases;
  auto add_format_case = [&](const EMIdArray& em_packed, u32 element_bytes_log2) {
    FormatCase& format_case = format_cases.emplace_back();
    format_case.em_packed = em_packed;
    format_case.element_bytes_log2 = element_bytes_log2;
    format_case.phi_parent = builder_->getBuildPoint()->getId();
  };

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_8));
  format_switch.AddCurrentCaseLiteral(static_cast<unsigned int>(xenos::ColorFormat::k_8_A));
  format_switch.AddCurrentCaseLiteral(static_cast<unsigned int>(xenos::ColorFormat::k_8_B));
  add_format_case(pack_8_16_32({8}), 0);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_1_5_5_5));
  add_format_case(pack_8_16_32({5, 5, 5, 1}), 1);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_5_6_5));
  add_format_case(pack_8_16_32({5, 6, 5}), 1);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_6_5_5));
  add_format_case(pack_8_16_32({5, 5, 6}), 1);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_8_8_8_8));
  format_switch.AddCurrentCaseLiteral(static_cast<unsigned int>(xenos::ColorFormat::k_8_8_8_8_A));
  format_switch.AddCurrentCaseLiteral(
      static_cast<unsigned int>(xenos::ColorFormat::k_8_8_8_8_AS_16_16_16_16));
  add_format_case(pack_8_16_32({8, 8, 8, 8}), 2);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_2_10_10_10));
  format_switch.AddCurrentCaseLiteral(
      static_cast<unsigned int>(xenos::ColorFormat::k_2_10_10_10_AS_16_16_16_16));
  add_format_case(pack_8_16_32({10, 10, 10, 2}), 2);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_8_8));
  add_format_case(pack_8_16_32({8, 8}), 1);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_4_4_4_4));
  add_format_case(pack_8_16_32({4, 4, 4, 4}), 1);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_10_11_11));
  format_switch.AddCurrentCaseLiteral(
      static_cast<unsigned int>(xenos::ColorFormat::k_10_11_11_AS_16_16_16_16));
  add_format_case(pack_8_16_32({11, 11, 10}), 2);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_11_11_10));
  format_switch.AddCurrentCaseLiteral(
      static_cast<unsigned int>(xenos::ColorFormat::k_11_11_10_AS_16_16_16_16));
  add_format_case(pack_8_16_32({10, 11, 11}), 2);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_16));
  add_format_case(pack_8_16_32({16}), 1);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_16_16));
  add_format_case(pack_8_16_32({16, 16}), 2);

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_16_16_16_16));
  {
    EMIdArray fixed16_flushed = flush_nan(em_swapped);
    constexpr std::array<u32, 4> kFixed16Widths = {16, 16, 16, 16};

    SPIRVBuilder::IfBuilder if_signed(is_signed, spv::SelectionControlDontFlattenMask, *builder_);
    EMIdArray fixed16_signed;
    {
      SPIRVBuilder::IfBuilder if_norm(is_norm, spv::SelectionControlDontFlattenMask, *builder_);
      EMIdArray fixed16_norm;
      {
        for_each_em([&](u32 em_index) {
          fixed16_norm[em_index] = scale_norm(
              builder_->CreateTriBuiltinCall(type_float4, ext_inst_glsl_std_450_, GLSLstd450FClamp,
                                             fixed16_flushed[em_index],
                                             const_float_vectors_minus_1[3], const_float4_1),
              kFixed16Widths, 4, true);
        });
      }
      if_norm.MakeEndIf();
      for_each_em([&](u32 em_index) {
        fixed16_signed[em_index] =
            if_norm.CreateMergePhi(fixed16_norm[em_index], fixed16_flushed[em_index]);
      });
      for_each_em([&](u32 em_index) {
        fixed16_signed[em_index] =
            saturate_integer(fixed16_signed[em_index], kFixed16Widths, 4, true);
      });
      for_each_em([&](u32 em_index) {
        fixed16_signed[em_index] = builder_->createUnaryOp(
            spv::OpBitcast, type_uint4,
            builder_->createUnaryOp(
                spv::OpConvertFToS, type_int4,
                builder_->CreateNoContractionBinOp(
                    spv::OpFAdd, type_float4, fixed16_signed[em_index],
                    builder_->createTriOp(
                        spv::OpSelect, type_float4,
                        builder_->createBinOp(spv::OpFOrdLessThan, type_bool4,
                                              fixed16_signed[em_index], const_float4_0),
                        const_float_vectors_minus_0_5[3], const_float_vectors_0_5[3]))));
      });
    }
    if_signed.MakeBeginElse();
    EMIdArray fixed16_unsigned;
    {
      SPIRVBuilder::IfBuilder if_norm(is_norm, spv::SelectionControlDontFlattenMask, *builder_);
      EMIdArray fixed16_norm;
      {
        for_each_em([&](u32 em_index) {
          fixed16_norm[em_index] =
              scale_norm(builder_->CreateTriBuiltinCall(type_float4, ext_inst_glsl_std_450_,
                                                        GLSLstd450FClamp, fixed16_flushed[em_index],
                                                        const_float4_0, const_float4_1),
                         kFixed16Widths, 4, false);
        });
      }
      if_norm.MakeEndIf();
      for_each_em([&](u32 em_index) {
        fixed16_unsigned[em_index] =
            if_norm.CreateMergePhi(fixed16_norm[em_index], fixed16_flushed[em_index]);
      });
      for_each_em([&](u32 em_index) {
        fixed16_unsigned[em_index] =
            saturate_integer(fixed16_unsigned[em_index], kFixed16Widths, 4, false);
      });
      for_each_em([&](u32 em_index) {
        fixed16_unsigned[em_index] = builder_->createUnaryOp(
            spv::OpConvertFToU, type_uint4,
            builder_->CreateNoContractionBinOp(spv::OpFAdd, type_float4, fixed16_unsigned[em_index],
                                               const_float_vectors_0_5[3]));
      });
    }
    if_signed.MakeEndIf();
    EMIdArray fixed16_unpacked;
    for_each_em([&](u32 em_index) {
      fixed16_unpacked[em_index] =
          if_signed.CreateMergePhi(fixed16_signed[em_index], fixed16_unsigned[em_index]);
    });

    EMIdArray fixed16_packed;
    spv::Id const_uint_16 = builder_->makeUintConstant(16);
    for_each_em([&](u32 em_index) {
      spv::Id fixed16_element_unpacked = fixed16_unpacked[em_index];
      id_vector_temp_.clear();
      for (u32 component_index = 0; component_index < 2; ++component_index) {
        id_vector_temp_.push_back(builder_->CreateQuadOp(
            spv::OpBitFieldInsert, type_uint,
            builder_->createCompositeExtract(fixed16_element_unpacked, type_uint,
                                             2 * component_index),
            builder_->createCompositeExtract(fixed16_element_unpacked, type_uint,
                                             2 * component_index + 1),
            const_uint_16, const_uint_16));
      }
      for (u32 component_index = 2; component_index < 4; ++component_index) {
        id_vector_temp_.push_back(const_uint_0_);
      }
      fixed16_packed[em_index] = builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
    });

    add_format_case(fixed16_packed, 3);
  }

  // Xenos float16 has the extended range only with float16_extended_range.
  auto pack_half_2x16 = [&](spv::Id float2) {
    return float16_extended_range_
               ? Float32x2ToFloat16x2ExtendedRange(*builder_, float2, ext_inst_glsl_std_450_)
               : builder_->CreateUnaryBuiltinCall(type_uint, ext_inst_glsl_std_450_,
                                                  GLSLstd450PackHalf2x16,
                                                  RoundFloat32x2ToFloat16(*builder_, float2));
  };

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_16_FLOAT));
  {
    EMIdArray format_packed_16_float;
    for_each_em([&](u32 em_index) {
      id_vector_temp_.clear();
      id_vector_temp_.push_back(
          builder_->createCompositeExtract(em_swapped[em_index], type_float, 0));
      id_vector_temp_.push_back(const_float_0);
      spv::Id format_packed_16_float_x =
          pack_half_2x16(builder_->createCompositeConstruct(type_float2, id_vector_temp_));
      id_vector_temp_.clear();
      id_vector_temp_.resize(4, const_uint_0_);
      id_vector_temp_.front() = format_packed_16_float_x;
      format_packed_16_float[em_index] =
          builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
    });
    add_format_case(format_packed_16_float, 1);
  }

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_16_16_FLOAT));
  {
    EMIdArray format_packed_16_16_float;
    for_each_em([&](u32 em_index) {
      uint_vector_temp_.clear();
      uint_vector_temp_.push_back(0);
      uint_vector_temp_.push_back(1);
      spv::Id format_packed_16_16_float_xy = pack_half_2x16(builder_->createRvalueSwizzle(
          spv::NoPrecision, type_float2, em_swapped[em_index], uint_vector_temp_));
      id_vector_temp_.clear();
      id_vector_temp_.resize(4, const_uint_0_);
      id_vector_temp_.front() = format_packed_16_16_float_xy;
      format_packed_16_16_float[em_index] =
          builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
    });
    add_format_case(format_packed_16_16_float, 2);
  }

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_16_16_16_16_FLOAT));
  {
    EMIdArray format_packed_16_16_16_16_float;
    for_each_em([&](u32 em_index) {
      spv::Id format_packed_16_16_16_16_float_xy_zw[2];
      for (u32 component_index = 0; component_index < 2; ++component_index) {
        uint_vector_temp_.clear();
        uint_vector_temp_.push_back(2 * component_index);
        uint_vector_temp_.push_back(2 * component_index + 1);
        format_packed_16_16_16_16_float_xy_zw[component_index] =
            pack_half_2x16(builder_->createRvalueSwizzle(spv::NoPrecision, type_float2,
                                                         em_swapped[em_index], uint_vector_temp_));
      }
      id_vector_temp_.clear();
      id_vector_temp_.push_back(format_packed_16_16_16_16_float_xy_zw[0]);
      id_vector_temp_.push_back(format_packed_16_16_16_16_float_xy_zw[1]);
      id_vector_temp_.push_back(const_uint_0_);
      id_vector_temp_.push_back(const_uint_0_);
      format_packed_16_16_16_16_float[em_index] =
          builder_->createCompositeConstruct(type_uint4, id_vector_temp_);
    });
    add_format_case(format_packed_16_16_16_16_float, 3);
  }

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_32_FLOAT));
  {
    EMIdArray format_packed_32_float;
    for_each_em([&](u32 em_index) {
      spv::Id value = em_swapped[em_index];
      if (console_conversion) {
        // swap_rb exports alpha.
        value = builder_->createCompositeInsert(
            builder_->createTriOp(
                spv::OpSelect, type_float, swap_red_blue,
                builder_->createCompositeExtract(em_original[em_index], type_float, 3),
                builder_->createCompositeExtract(em_original[em_index], type_float, 0)),
            em_original[em_index], type_float4, 0);
      }
      format_packed_32_float[em_index] = builder_->createUnaryOp(spv::OpBitcast, type_uint4, value);
    });
    add_format_case(format_packed_32_float, 2);
  }

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_32_32_FLOAT));
  {
    EMIdArray format_packed_32_32_float;
    for_each_em([&](u32 em_index) {
      spv::Id value = em_swapped[em_index];
      if (console_conversion) {
        // swap_rb exports red and alpha.
        value = builder_->createCompositeInsert(
            builder_->createTriOp(
                spv::OpSelect, type_float, swap_red_blue,
                builder_->createCompositeExtract(em_original[em_index], type_float, 3),
                builder_->createCompositeExtract(em_original[em_index], type_float, 1)),
            em_original[em_index], type_float4, 1);
      }
      format_packed_32_32_float[em_index] =
          builder_->createUnaryOp(spv::OpBitcast, type_uint4, value);
    });
    add_format_case(format_packed_32_32_float, 3);
  }

  format_switch.MakeBeginCase(static_cast<unsigned int>(xenos::ColorFormat::k_32_32_32_32_FLOAT));
  {
    EMIdArray format_packed_32_32_32_32_float;
    for_each_em([&](u32 em_index) {
      format_packed_32_32_32_32_float[em_index] =
          builder_->createUnaryOp(spv::OpBitcast, type_uint4, em_swapped[em_index]);
    });
    add_format_case(format_packed_32_32_32_32_float, 4);
  }

  format_switch.MakeEndSwitch();

  EMIdArray em_packed;
  for_each_em([&](u32 em_index) {
    auto em_packed_phi =
        std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_uint4, spv::OpPhi);
    em_packed_phi->addIdOperand(const_uint4_0_);
    em_packed_phi->addIdOperand(format_switch.GetDefaultPhiParent());
    for (const FormatCase& format_case : format_cases) {
      em_packed_phi->addIdOperand(format_case.em_packed[em_index]);
      em_packed_phi->addIdOperand(format_case.phi_parent);
    }
    em_packed[em_index] = em_packed_phi->getResultId();
    builder_->getBuildPoint()->addInstruction(std::move(em_packed_phi));
  });
  spv::Id element_bytes_log2;
  {
    auto element_bytes_log2_phi =
        std::make_unique<spv::Instruction>(builder_->getUniqueId(), type_uint, spv::OpPhi);
    element_bytes_log2_phi->addIdOperand(builder_->makeUintConstant(5));
    element_bytes_log2_phi->addIdOperand(format_switch.GetDefaultPhiParent());
    for (const FormatCase& format_case : format_cases) {
      element_bytes_log2_phi->addIdOperand(
          builder_->makeUintConstant(format_case.element_bytes_log2));
      element_bytes_log2_phi->addIdOperand(format_case.phi_parent);
    }
    element_bytes_log2 = element_bytes_log2_phi->getResultId();
    builder_->getBuildPoint()->addInstruction(std::move(element_bytes_log2_phi));
  }

  spv::Id endian = builder_->createTriOp(spv::OpBitFieldUExtract, type_uint, format_word,
                                         const_uint_0_, builder_->makeUintConstant(3));
  for_each_em(
      [&](u32 em_index) { em_packed[em_index] = EndianSwap128Uint4(em_packed[em_index], endian); });

  spv::Id em0_index = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint, builder_->createCompositeExtract(ea_vector, type_uint, 1),
      const_uint_0_, builder_->makeUintConstant(23));

  spv::Id em_indices_to_store = builder_->createTriOp(
      spv::OpBitFieldUExtract, type_uint,
      builder_->createLoad(var_main_memexport_data_written_, spv::NoPrecision), const_uint_0_,
      builder_->createUnaryOp(
          spv::OpBitcast, type_uint,
          builder_->CreateTriBuiltinCall(
              type_int, ext_inst_glsl_std_450_, GLSLstd450SClamp,
              builder_->createBinOp(
                  spv::OpISub, type_int,
                  builder_->createUnaryOp(
                      spv::OpBitcast, type_int,
                      builder_->createTriOp(
                          spv::OpBitFieldUExtract, type_uint,
                          builder_->createCompositeExtract(ea_vector, type_uint, 3), const_uint_0_,
                          builder_->makeUintConstant(23))),
                  builder_->createUnaryOp(spv::OpBitcast, type_int, em0_index)),
              const_int_0_, builder_->makeIntConstant(xenos::ucode::kMaxMemExportElementCount))));

  spv::Id const_uint_2 = builder_->makeUintConstant(2);
  // The base is masked to physical memory, which the mirrors above 512 MB map to.
  spv::Id em0_address_bytes = builder_->createBinOp(
      spv::OpIAdd, type_uint,
      builder_->createBinOp(
          spv::OpBitwiseAnd, type_uint,
          builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                builder_->createCompositeExtract(ea_vector, type_uint, 0),
                                const_uint_2),
          builder_->makeUintConstant(kPhysicalAddressMask)),
      builder_->createBinOp(spv::OpShiftLeftLogical, type_uint, em0_index, element_bytes_log2));

  auto store_needed_em = [&]<std::invocable<u32> F>(F&& fn) {
    for_each_em([&](u32 em_index) {
      SPIRVBuilder::IfBuilder if_em_needed(
          builder_->createBinOp(
              spv::OpINotEqual, type_bool,
              builder_->createBinOp(spv::OpBitwiseAnd, type_uint, em_indices_to_store,
                                    builder_->makeUintConstant(1u << em_index)),
              const_uint_0_),
          spv::SelectionControlDontFlattenMask, *builder_, 2, 1);
      fn(em_index);
      if_em_needed.MakeEndIf();
    });
  };
  SPIRVBuilder::SwitchBuilder element_size_switch(element_bytes_log2,
                                                  spv::SelectionControlDontFlattenMask, *builder_);
  element_size_switch.MakeBeginCase(0);
  {
    store_needed_em([&](u32 em_index) {
      spv::Id element_address_bytes =
          em_index != 0 ? builder_->createBinOp(spv::OpIAdd, type_uint, em0_address_bytes,
                                                builder_->makeUintConstant(em_index))
                        : em0_address_bytes;
      spv::Id replace_shift = builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint,
                                                     const_uint_0_, element_address_bytes,
                                                     builder_->makeUintConstant(3), const_uint_2);
      StoreUint32ToSharedMemory(
          builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                builder_->createCompositeExtract(em_packed[em_index], type_uint, 0),
                                replace_shift),
          builder_->createUnaryOp(spv::OpBitcast, type_int,
                                  builder_->createBinOp(spv::OpShiftRightLogical, type_uint,
                                                        element_address_bytes, const_uint_2)),
          builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                builder_->makeUintConstant(0xFFu), replace_shift));
    });
  }
  element_size_switch.MakeBeginCase(1);
  {
    spv::Id const_uint_1 = builder_->makeUintConstant(1);
    spv::Id em0_address_words =
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint, em0_address_bytes, const_uint_1);
    store_needed_em([&](u32 em_index) {
      spv::Id element_address_words =
          em_index != 0 ? builder_->createBinOp(spv::OpIAdd, type_uint, em0_address_words,
                                                builder_->makeUintConstant(em_index))
                        : em0_address_words;
      spv::Id replace_shift = builder_->CreateQuadOp(spv::OpBitFieldInsert, type_uint,
                                                     const_uint_0_, element_address_words,
                                                     builder_->makeUintConstant(4), const_uint_1);
      StoreUint32ToSharedMemory(
          builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                builder_->createCompositeExtract(em_packed[em_index], type_uint, 0),
                                replace_shift),
          builder_->createUnaryOp(spv::OpBitcast, type_int,
                                  builder_->createBinOp(spv::OpShiftRightLogical, type_uint,
                                                        element_address_words, const_uint_1)),
          builder_->createBinOp(spv::OpShiftLeftLogical, type_uint,
                                builder_->makeUintConstant(0xFFFFu), replace_shift));
    });
  }
  element_size_switch.MakeBeginCase(2);
  {
    spv::Id em0_address_dwords =
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint, em0_address_bytes, const_uint_2);
    store_needed_em([&](u32 em_index) {
      StoreUint32ToSharedMemory(
          builder_->createCompositeExtract(em_packed[em_index], type_uint, 0),
          builder_->createUnaryOp(
              spv::OpBitcast, type_int,
              em_index != 0 ? builder_->createBinOp(spv::OpIAdd, type_uint, em0_address_dwords,
                                                    builder_->makeUintConstant(em_index))
                            : em0_address_dwords));
    });
  }
  element_size_switch.MakeBeginCase(3);
  {
    spv::Id em0_address_dwords =
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint, em0_address_bytes, const_uint_2);
    store_needed_em([&](u32 em_index) {
      spv::Id element_value = em_packed[em_index];
      spv::Id element_address_dwords_int = builder_->createUnaryOp(
          spv::OpBitcast, type_int,
          em_index != 0 ? builder_->createBinOp(spv::OpIAdd, type_uint, em0_address_dwords,
                                                builder_->makeUintConstant(2 * em_index))
                        : em0_address_dwords);
      StoreUint32ToSharedMemory(builder_->createCompositeExtract(element_value, type_uint, 0),
                                element_address_dwords_int);
      StoreUint32ToSharedMemory(
          builder_->createCompositeExtract(element_value, type_uint, 1),
          builder_->createBinOp(spv::OpIAdd, type_int, element_address_dwords_int,
                                builder_->makeIntConstant(1)));
    });
  }
  element_size_switch.MakeBeginCase(4);
  {
    spv::Id em0_address_dwords =
        builder_->createBinOp(spv::OpShiftRightLogical, type_uint, em0_address_bytes, const_uint_2);
    store_needed_em([&](u32 em_index) {
      spv::Id element_value = em_packed[em_index];
      spv::Id element_address_dwords_int = builder_->createUnaryOp(
          spv::OpBitcast, type_int,
          em_index != 0 ? builder_->createBinOp(spv::OpIAdd, type_uint, em0_address_dwords,
                                                builder_->makeUintConstant(4 * em_index))
                        : em0_address_dwords);
      StoreUint32ToSharedMemory(builder_->createCompositeExtract(element_value, type_uint, 0),
                                element_address_dwords_int);
      for (u32 element_dword_index = 1; element_dword_index < 4; ++element_dword_index) {
        StoreUint32ToSharedMemory(
            builder_->createCompositeExtract(element_value, type_uint, element_dword_index),
            builder_->createBinOp(
                spv::OpIAdd, type_int, element_address_dwords_int,
                builder_->makeIntConstant(static_cast<int>(element_dword_index))));
      }
    });
  }
  element_size_switch.MakeEndSwitch();

  if_address_valid.MakeEndIf();
  if (if_pixel_not_killed.has_value()) {
    if_pixel_not_killed->MakeEndIf();
  }
  if (if_memexport_allowed.has_value()) {
    if_memexport_allowed->MakeEndIf();
  }
}

}  // namespace rex::gpu
