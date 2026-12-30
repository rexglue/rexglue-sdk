/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <memory>
#include <sstream>

#include <format>

#include <rex/assert.h>
#include "xenos/physical_memory.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/dxbc_alu_code_emitter.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "xenos/shader/texture_coordinate_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/vertex_fetch_code.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include <rex/bit.h>

namespace rex::gpu {
using namespace xenos::ucode;

/**
 * The address `base + index * stride` is kept in system_temp_grad_v_vfetch_address_.w and shared
 * by a vfetch_full and its vfetch_mini.
 */

void DXBCShaderTranslator::ProcessVertexFetchInstruction(
    const ParsedVertexFetchInstruction& instr) {
  if (emit_source_map_) {
    instruction_disassembly_buffer_.Reset();
    instr.Disassemble(&instruction_disassembly_buffer_);
  }
  UpdateInstructionPredicationAndEmitDisassembly(instr.is_predicated, instr.predicate_condition);

  u32 used_result_components = instr.result.GetUsedResultComponents();
  u32 required_words =
      xenos::GetVertexFormatRequiredWords(instr.attributes.data_format, used_result_components);
  // A vfetch_full address may be needed by a vfetch_mini, so it is calculated before exiting.
  if (!required_words && instr.is_mini_fetch) {
    // Nothing to load, so the unpacking below can assume at least 1 needed word.
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  // vf0 is in [0].xy of the fetch constants array, vf1 in [0].zw and vf2 in [1].xy.
  if (cbuffer_index_fetch_constants_ == kBindingIndexUnallocated) {
    cbuffer_index_fetch_constants_ = cbuffer_count_++;
  }
  dxbc::Src fetch_constant_src(dxbc::Src::CB(
      cbuffer_index_fetch_constants_, std::to_underlying(CbufferRegister::kFetchConstants),
      instr.operands[1].storage_index >> 1,
      (instr.operands[1].storage_index & 1) ? 0b10101110 : 0b00000100));

  // A vfetch_mini reuses the address part of its vfetch_full, the index GPR may be overwritten.
  // The base in bytes is masked to physical memory, which the mirrors above 512 MB map to.
  constexpr u32 kFetchBaseMask = kPhysicalAddressMask & ~static_cast<u32>(3);

  dxbc::Src address_src(dxbc::Src::R(system_temp_grad_v_vfetch_address_, dxbc::Src::kWWWW));
  if (!instr.is_mini_fetch) {
    dxbc::Dest address_dest(dxbc::Dest::R(system_temp_grad_v_vfetch_address_, 0b1000));
    if (instr.attributes.stride) {
      // Rounding uses floor(index + 0.5) since round to nearest even makes no sense for addressing.
      {
        bool index_operand_temp_pushed = false;
        dxbc::Src index_operand(LoadOperand(instr.operands[0], 0b0001, index_operand_temp_pushed)
                                    .SelectFromSwizzled(0));
        if (instr.attributes.is_index_rounded) {
          a_.OpAdd(address_dest, index_operand, dxbc::Src::LF(0.5f));
          a_.OpRoundNI(address_dest, address_src);
        } else {
          a_.OpRoundNI(address_dest, index_operand);
        }
        if (index_operand_temp_pushed) {
          PopSystemTemp();
        }
      }
      a_.OpFToI(address_dest, address_src);
      // A negative index reads the first vertex.
      a_.OpIMax(address_dest, address_src, dxbc::Src::LI(0));
      a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b1000), fetch_constant_src.SelectFromSwizzled(0),
               dxbc::Src::LU(kFetchBaseMask));
      a_.OpIMAd(address_dest, address_src, dxbc::Src::LU(instr.attributes.stride * sizeof(u32)),
                dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
    } else {
      a_.OpAnd(address_dest, fetch_constant_src.SelectFromSwizzled(0),
               dxbc::Src::LU(kFetchBaseMask));
    }
  }

  if (!required_words) {
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  dxbc::Dest address_temp_dest(dxbc::Dest::R(system_temp_result_, 0b1000));
  dxbc::Src address_temp_src(dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));

  // Further offsets go to system_temp_result_.w so a vfetch_full and its minis share the address.

  u32 first_word_index;
  rex::bit_scan_forward(required_words, &first_word_index);
  i32 first_word_buffer_offset = instr.attributes.offset + static_cast<i32>(first_word_index);
  if (first_word_buffer_offset) {
    a_.OpIAdd(address_temp_dest, address_src,
              dxbc::Src::LI(first_word_buffer_offset * static_cast<i32>(sizeof(u32))));
    address_src = address_temp_src;
  }

  // Load like FXC, as Load2 plus Load for xyw, which suits both AMD and Nvidia buffers.

  // Shared memory is an SRV or, with memexport, a UAV, so the likelier SRV case goes first.
  a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b0001), LoadFlagsSystemConstant(),
           dxbc::Src::LU(kSysFlagSharedMemoryIsUAV));
  a_.OpIf(false, dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
  if (srv_index_shared_memory_ == kBindingIndexUnallocated) {
    srv_index_shared_memory_ = srv_count_++;
  }
  if (uav_index_shared_memory_ == kBindingIndexUnallocated) {
    uav_index_shared_memory_ = uav_count_++;
  }
  const dxbc::Src first_word_address_src = address_src;
  for (u32 i = 0; i < 2; ++i) {
    if (i) {
      a_.OpElse();
    }
    address_src = first_word_address_src;
    dxbc::Src shared_memory_src(
        i ? dxbc::Src::U(uav_index_shared_memory_, std::to_underlying(UAVRegister::kSharedMemory))
          : dxbc::Src::T(srv_index_shared_memory_,
                         std::to_underlying(SRVMainRegister::kSharedMemory)));
    u32 required_words_remaining = required_words;
    u32 word_index_previous = first_word_index;
    while (required_words_remaining) {
      u32 word_index;
      rex::bit_scan_forward(required_words_remaining, &word_index);
      u32 word_count;
      rex::bit_scan_forward(~(required_words_remaining >> word_index), &word_count);
      required_words_remaining &=
          ~((static_cast<u32>(1) << (word_index + word_count)) - static_cast<u32>(1));
      if (word_index != word_index_previous) {
        a_.OpIAdd(address_temp_dest, address_src,
                  dxbc::Src::LU((word_index - word_index_previous) * sizeof(u32)));
        address_src = address_temp_src;
        word_index_previous = word_index;
      }
      // ld_raw can write the first components of a multi component result or any 1 component.
      dxbc::Dest words_result_dest(
          dxbc::Dest::R(system_temp_result_, ((1 << word_count) - 1) << word_index));
      if (!word_index || word_count == 1) {
        a_.OpLdRaw(words_result_dest, address_src, shared_memory_src);
      } else {
        u32 load_temp = PushSystemTemp();
        a_.OpLdRaw(dxbc::Dest::R(load_temp, (1 << word_count) - 1), address_src, shared_memory_src);
        a_.OpMov(words_result_dest,
                 dxbc::Src::R(load_temp, (dxbc::Src::kXYZW & ((1 << (word_count * 2)) - 1))
                                             << (word_index * 2)));
        PopSystemTemp();
      }
    }
  }
  a_.OpEndIf();

  dxbc::Src result_src(dxbc::Src::R(system_temp_result_));

  {
    // Base address in X, and in Y the byte offset of the last dword. An empty buffer has one, and
    // bit 30 of word 1 turns the limit off.
    u32 buffer_temp = PushSystemTemp();
    dxbc::Src buffer_src(dxbc::Src::R(buffer_temp));
    a_.OpAnd(dxbc::Dest::R(buffer_temp, 0b0111), fetch_constant_src.SwizzleSwizzled(0b00010100),
             dxbc::Src::LU(kFetchBaseMask, ((UINT32_C(1) << 24) - 1) << 2, UINT32_C(1) << 30, 0));
    a_.OpUMax(dxbc::Dest::R(buffer_temp, 0b0010), buffer_src.SelectFromSwizzled(1),
              dxbc::Src::LU(sizeof(u32)));
    a_.OpIAdd(dxbc::Dest::R(buffer_temp, 0b0010), buffer_src.SelectFromSwizzled(1),
              dxbc::Src::LI(-static_cast<i32>(sizeof(u32))));
    a_.OpMovC(dxbc::Dest::R(buffer_temp, 0b0010), buffer_src.SelectFromSwizzled(2),
              dxbc::Src::LU(UINT32_MAX), buffer_src.SelectFromSwizzled(1));
    u32 bounds_temp = PushSystemTemp();
    dxbc::Dest bounds_dest(dxbc::Dest::R(bounds_temp, required_words));
    dxbc::Src bounds_src(dxbc::Src::R(bounds_temp));
    i32 word_offsets[4];
    for (u32 i = 0; i < 4; ++i) {
      word_offsets[i] =
          (instr.attributes.offset + static_cast<i32>(i)) * static_cast<i32>(sizeof(u32));
    }
    a_.OpIAdd(bounds_dest, dxbc::Src::R(system_temp_grad_v_vfetch_address_, dxbc::Src::kWWWW),
              dxbc::Src::LP(word_offsets));
    a_.OpIAdd(bounds_dest, bounds_src, -dxbc::Src::R(buffer_temp, dxbc::Src::kXXXX));
    a_.OpUGE(bounds_dest, dxbc::Src::R(buffer_temp, dxbc::Src::kYYYY), bounds_src);
    a_.OpAnd(dxbc::Dest::R(system_temp_result_, required_words), result_src, bounds_src);
    // Outside of the buffer, the last dword is read if bit 26 of word 1 is 0 and the size isn't.
    a_.OpAnd(dxbc::Dest::R(buffer_temp, 0b0100), fetch_constant_src.SelectFromSwizzled(1),
             dxbc::Src::LU(UINT32_C(0x07FFFFFC)));
    a_.OpIAdd(dxbc::Dest::R(buffer_temp, 0b0100), buffer_src.SelectFromSwizzled(2),
              dxbc::Src::LI(-1));
    a_.OpULT(dxbc::Dest::R(buffer_temp, 0b0100), buffer_src.SelectFromSwizzled(2),
             dxbc::Src::LU(UINT32_C(0x03FFFFFF)));
    u32 bounds_remaining = required_words;
    u32 bounds_component;
    bool is_first_bounds_component = true;
    while (rex::bit_scan_forward(bounds_remaining, &bounds_component)) {
      bounds_remaining &= bounds_remaining - 1;
      if (is_first_bounds_component) {
        a_.OpMov(dxbc::Dest::R(buffer_temp, 0b1000), bounds_src.Select(bounds_component));
        is_first_bounds_component = false;
      } else {
        a_.OpAnd(dxbc::Dest::R(buffer_temp, 0b1000), buffer_src.Select(3),
                 bounds_src.Select(bounds_component));
      }
    }
    a_.OpMovC(dxbc::Dest::R(buffer_temp, 0b0100), buffer_src.Select(3), dxbc::Src::LU(0),
              buffer_src.Select(2));
    a_.OpIf(true, buffer_src.Select(2));
    {
      a_.OpIAdd(dxbc::Dest::R(buffer_temp, 0b0001), buffer_src.Select(0), buffer_src.Select(1));
      a_.OpAnd(dxbc::Dest::R(buffer_temp, 0b0010), LoadFlagsSystemConstant(),
               dxbc::Src::LU(kSysFlagSharedMemoryIsUAV));
      a_.OpIf(false, buffer_src.Select(1));
      a_.OpLdRaw(dxbc::Dest::R(buffer_temp, 0b0001), buffer_src.Select(0),
                 dxbc::Src::T(srv_index_shared_memory_,
                              std::to_underlying(SRVMainRegister::kSharedMemory)));
      a_.OpElse();
      a_.OpLdRaw(
          dxbc::Dest::R(buffer_temp, 0b0001), buffer_src.Select(0),
          dxbc::Src::U(uav_index_shared_memory_, std::to_underlying(UAVRegister::kSharedMemory)));
      a_.OpEndIf();
      a_.OpMovC(dxbc::Dest::R(system_temp_result_, required_words), bounds_src, result_src,
                buffer_src.Select(0));
    }
    a_.OpEndIf();
    PopSystemTemp(2);
  }

  {
    u32 swap_temp = PushSystemTemp();

    u32 endian_temp, endian_temp_component;
    if (required_words == 0b1111) {
      endian_temp = PushSystemTemp();
      endian_temp_component = 0;
    } else {
      endian_temp = swap_temp;
      rex::bit_scan_forward(~required_words, &endian_temp_component);
    }
    a_.OpAnd(dxbc::Dest::R(endian_temp, 1 << endian_temp_component),
             fetch_constant_src.SelectFromSwizzled(1), dxbc::Src::LU(0b11));
    dxbc::Src endian_src(dxbc::Src::R(endian_temp).Select(endian_temp_component));

    dxbc::Dest swap_temp_dest(dxbc::Dest::R(swap_temp, required_words));
    dxbc::Src swap_temp_src(dxbc::Src::R(swap_temp));
    dxbc::Dest swap_result_dest(dxbc::Dest::R(system_temp_result_, required_words));

    a_.OpSwitch(endian_src);
    a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::Endian128::k8in16)));
    a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::Endian128::k8in32)));
    a_.OpAnd(swap_temp_dest, result_src, dxbc::Src::LU(0x00FF00FF));
    a_.OpUShR(swap_result_dest, result_src, dxbc::Src::LU(8));
    a_.OpAnd(swap_result_dest, result_src, dxbc::Src::LU(0x00FF00FF));
    a_.OpUMAd(swap_result_dest, swap_temp_src, dxbc::Src::LU(256), result_src);
    a_.OpBreak();
    a_.OpEndSwitch();

    a_.OpSwitch(endian_src);
    a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::Endian128::k8in32)));
    a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::Endian128::k16in32)));
    a_.OpUShR(swap_temp_dest, result_src, dxbc::Src::LU(16));
    a_.OpBFI(swap_result_dest, dxbc::Src::LU(16), dxbc::Src::LU(16), result_src, swap_temp_src);
    a_.OpBreak();
    a_.OpEndSwitch();

    PopSystemTemp((endian_temp != swap_temp) ? 2 : 1);
  }

  // Components that the format lacks are not in the write mask.
  u32 used_format_components = used_result_components;
  REX_ASSERT(!(used_format_components >>
               xenos::GetVertexFormatComponentCount(instr.attributes.data_format)));
  dxbc::Dest result_unpacked_dest(dxbc::Dest::R(system_temp_result_, used_format_components));
  REX_ASSERT(used_format_components != 0);
  u32 packed_widths[4] = {}, packed_offsets[4] = {};
  u32 packed_swizzle = dxbc::Src::kXXXX;
  switch (instr.attributes.data_format) {
    case xenos::VertexFormat::k_8_8_8_8:
      packed_widths[0] = packed_widths[1] = packed_widths[2] = packed_widths[3] = 8;
      packed_offsets[1] = 8;
      packed_offsets[2] = 16;
      packed_offsets[3] = 24;
      break;
    case xenos::VertexFormat::k_2_10_10_10:
      packed_widths[0] = packed_widths[1] = packed_widths[2] = 10;
      packed_widths[3] = 2;
      packed_offsets[1] = 10;
      packed_offsets[2] = 20;
      packed_offsets[3] = 30;
      break;
    case xenos::VertexFormat::k_10_11_11:
      packed_widths[0] = packed_widths[1] = 11;
      packed_widths[2] = 10;
      packed_offsets[1] = 11;
      packed_offsets[2] = 22;
      break;
    case xenos::VertexFormat::k_11_11_10:
      packed_widths[0] = 10;
      packed_widths[1] = packed_widths[2] = 11;
      packed_offsets[1] = 10;
      packed_offsets[2] = 21;
      break;
    case xenos::VertexFormat::k_16_16:
      packed_widths[0] = packed_widths[1] = 16;
      packed_offsets[1] = 16;
      break;
    case xenos::VertexFormat::k_16_16_16_16:
      packed_widths[0] = packed_widths[1] = packed_widths[2] = packed_widths[3] = 16;
      packed_offsets[1] = packed_offsets[3] = 16;
      packed_swizzle = 0b01010000;
      break;
    default:
      break;
  }
  if (packed_widths[0]) {
    if (instr.attributes.is_signed) {
      a_.OpIBFE(result_unpacked_dest, dxbc::Src::LP(packed_widths), dxbc::Src::LP(packed_offsets),
                dxbc::Src::R(system_temp_result_, packed_swizzle));
      a_.OpIToF(result_unpacked_dest, result_src);
    } else {
      a_.OpUBFE(result_unpacked_dest, dxbc::Src::LP(packed_widths), dxbc::Src::LP(packed_offsets),
                dxbc::Src::R(system_temp_result_, packed_swizzle));
      a_.OpUToF(result_unpacked_dest, result_src);
    }
    if (!instr.attributes.is_integer) {
      // Rounded toward zero, see fetch::NormConstants.
      f32 maxes[4] = {}, scales[4] = {}, rest_scales[4] = {};
      u32 rest_masks[4] = {};
      bool is_rest_used = false;
      for (u32 i = 0; i < 4; ++i) {
        if (!(used_format_components & (1 << i))) {
          continue;
        }
        const fetch::NormConstants constants =
            fetch::GetNormConstants(packed_widths[i] - (instr.attributes.is_signed ? 1 : 0));
        maxes[i] = constants.max;
        scales[i] = constants.scale;
        rest_scales[i] = constants.rest_scale;
        rest_masks[i] = constants.rest_mask;
        is_rest_used |= constants.rest_mask != 0;
      }
      u32 quotient_temp = PushSystemTemp();
      dxbc::Dest quotient_dest(dxbc::Dest::R(quotient_temp, used_format_components));
      dxbc::Src quotient_src(dxbc::Src::R(quotient_temp));
      if (is_rest_used) {
        a_.OpAnd(quotient_dest, result_src, dxbc::Src::LP(rest_masks));
        a_.OpMul(quotient_dest, quotient_src, dxbc::Src::LP(rest_scales));
        a_.OpMAd(quotient_dest, result_src, dxbc::Src::LP(scales), quotient_src);
      } else {
        a_.OpMul(quotient_dest, result_src, dxbc::Src::LP(scales));
      }
      u32 limit_temp = PushSystemTemp();
      dxbc::Dest limit_dest(dxbc::Dest::R(limit_temp, used_format_components));
      dxbc::Src limit_src(dxbc::Src::R(limit_temp));
      if (instr.attributes.is_signed) {
        a_.OpGE(limit_dest, result_src.Abs(), dxbc::Src::LP(maxes));
        a_.OpMax(result_unpacked_dest, result_src, dxbc::Src::LF(-1.0f));
        a_.OpMin(result_unpacked_dest, result_src, dxbc::Src::LF(1.0f));
        a_.OpMovC(result_unpacked_dest, limit_src, result_src, quotient_src);
      } else {
        a_.OpGE(limit_dest, result_src, dxbc::Src::LP(maxes));
        a_.OpMovC(result_unpacked_dest, limit_src, dxbc::Src::LF(1.0f), quotient_src);
      }
      PopSystemTemp(2);
    }
  } else {
    switch (instr.attributes.data_format) {
      case xenos::VertexFormat::k_16_16_FLOAT:
      case xenos::VertexFormat::k_16_16_16_16_FLOAT:
        a_.OpUBFE(result_unpacked_dest, dxbc::Src::LU(16), dxbc::Src::LU(0, 16, 0, 16),
                  dxbc::Src::R(system_temp_result_, 0b01010000));
        F16ExtendedRangeToFloat32(system_temp_result_, system_temp_result_, used_format_components);
        break;
      case xenos::VertexFormat::k_32:
      case xenos::VertexFormat::k_32_32:
      case xenos::VertexFormat::k_32_32_32_32: {
        // Rounded toward zero, see fetch::FixedToFloat.
        u32 magnitude_temp = PushSystemTemp();
        dxbc::Dest magnitude_dest(dxbc::Dest::R(magnitude_temp, used_format_components));
        dxbc::Src magnitude_src(dxbc::Src::R(magnitude_temp));
        if (instr.attributes.is_signed) {
          a_.OpIMax(magnitude_dest, result_src, -result_src);
        } else {
          a_.OpMov(magnitude_dest, result_src);
        }
        u32 value_temp = PushSystemTemp();
        dxbc::Dest value_dest(dxbc::Dest::R(value_temp, used_format_components));
        dxbc::Src value_src(dxbc::Src::R(value_temp));
        a_.OpUShR(value_dest, magnitude_src, dxbc::Src::LU(24));
        a_.OpNot(value_dest, value_src);
        a_.OpAnd(value_dest, magnitude_src, value_src);
        a_.OpUToF(value_dest, value_src);
        if (!instr.attributes.is_integer) {
          a_.OpMul(value_dest, value_src,
                   dxbc::Src::LF(instr.attributes.is_signed ? 0x1.0p-31f : 0x1.0p-32f));
          a_.OpUGE(magnitude_dest, magnitude_src,
                   dxbc::Src::LU(instr.attributes.is_signed ? INT32_MAX : UINT32_MAX));
          a_.OpMovC(value_dest, magnitude_src, dxbc::Src::LF(1.0f), value_src);
        }
        if (instr.attributes.is_signed) {
          a_.OpAnd(result_unpacked_dest, result_src, dxbc::Src::LU(UINT32_C(1) << 31));
          a_.OpMovC(result_unpacked_dest, result_src, -value_src, value_src);
        } else {
          a_.OpMov(result_unpacked_dest, value_src);
        }
        PopSystemTemp(2);
      } break;
      case xenos::VertexFormat::k_32_FLOAT:
      case xenos::VertexFormat::k_32_32_FLOAT:
      case xenos::VertexFormat::k_32_32_32_32_FLOAT:
      case xenos::VertexFormat::k_32_32_32_FLOAT:
        break;
      default:
        REX_ASSERT(packed_widths[0] != 0);
        break;
    }
  }

  if (instr.attributes.exp_adjust) {
    if (fetch::IsExponentBiasExact(instr.attributes.data_format)) {
      a_.OpMul(result_unpacked_dest, result_src,
               dxbc::Src::LF(std::ldexp(1.0f, instr.attributes.exp_adjust)));
    } else {
      ALUCodeEmitter emitter(*this, used_format_components);
      a_.OpMov(result_unpacked_dest,
               fetch::EmitVertexExponentBias(emitter, result_src, instr.attributes.exp_adjust));
    }
  }

  StoreResult(instr.result, dxbc::Src::R(system_temp_result_));
}

u32 DXBCShaderTranslator::FindOrAddTextureBinding(u32 fetch_constant,
                                                  xenos::FetchOpDimension dimension,
                                                  bool is_signed) {
  // 1D and 2D textures, stacked ones included, are treated as 2D arrays.
  if (dimension == xenos::FetchOpDimension::k1D) {
    dimension = xenos::FetchOpDimension::k2D;
  }
  for (u32 i = 0; i < static_cast<u32>(texture_bindings_.size()); ++i) {
    const TextureBinding& texture_binding = texture_bindings_[i];
    if (texture_binding.fetch_constant == fetch_constant &&
        texture_binding.dimension == dimension && texture_binding.is_signed == is_signed) {
      return i;
    }
  }
  if (texture_bindings_.size() >= kMaxTextureBindings) {
    REX_ASSERT_ALWAYS();
    return kMaxTextureBindings - 1;
  }
  u32 texture_binding_index = static_cast<u32>(texture_bindings_.size());
  TextureBinding& new_texture_binding = texture_bindings_.emplace_back();
  if (!bindless_resources_used_) {
    new_texture_binding.bindful_srv_index = srv_count_++;
    texture_bindings_for_bindful_srv_indices_.insert(
        {new_texture_binding.bindful_srv_index, texture_binding_index});
    const char* dimension_name;
    switch (dimension) {
      case xenos::FetchOpDimension::k3DOrStacked:
        dimension_name = "3d";
        break;
      case xenos::FetchOpDimension::kCube:
        dimension_name = "cube";
        break;
      default:
        dimension_name = "2d";
    }
    new_texture_binding.bindful_name =
        std::format("xe_texture{}_{}_{}", fetch_constant, dimension_name, is_signed ? 's' : 'u');
  } else {
    new_texture_binding.bindful_srv_index = kBindingIndexUnallocated;
  }
  new_texture_binding.bindful_srv_rdef_name_ptr = 0;
  // 0 if not bindless so it is consistent for hashing.
  new_texture_binding.bindless_descriptor_index =
      bindless_resources_used_ ? GetBindlessResourceCount() : 0;
  new_texture_binding.fetch_constant = fetch_constant;
  new_texture_binding.dimension = dimension;
  new_texture_binding.is_signed = is_signed;
  return texture_binding_index;
}

u32 DXBCShaderTranslator::FindOrAddSamplerBinding(u32 fetch_constant,
                                                  xenos::TextureFilter mag_filter,
                                                  xenos::TextureFilter min_filter,
                                                  xenos::TextureFilter mip_filter,
                                                  xenos::AnisoFilter aniso_filter) {
  // Anisotropic filtering implies linear filtering in Direct3D 12.
  if (aniso_filter != xenos::AnisoFilter::kDisabled &&
      aniso_filter != xenos::AnisoFilter::kUseFetchConst) {
    mag_filter = xenos::TextureFilter::kLinear;
    min_filter = xenos::TextureFilter::kLinear;
    mip_filter = xenos::TextureFilter::kLinear;
    aniso_filter = std::min(aniso_filter, xenos::AnisoFilter::kMax161);
  }
  for (u32 i = 0; i < static_cast<u32>(sampler_bindings_.size()); ++i) {
    const SamplerBinding& sampler_binding = sampler_bindings_[i];
    if (sampler_binding.fetch_constant == fetch_constant &&
        sampler_binding.mag_filter == mag_filter && sampler_binding.min_filter == min_filter &&
        sampler_binding.mip_filter == mip_filter && sampler_binding.aniso_filter == aniso_filter) {
      return i;
    }
  }
  if (sampler_bindings_.size() >= kMaxSamplerBindings) {
    REX_ASSERT_ALWAYS();
    return kMaxSamplerBindings - 1;
  }
  SamplerBinding& new_sampler_binding = sampler_bindings_.emplace_back();
  // 0 if not bindless so it is consistent for hashing.
  new_sampler_binding.bindless_descriptor_index =
      bindless_resources_used_ ? GetBindlessResourceCount() : 0;
  new_sampler_binding.fetch_constant = fetch_constant;
  new_sampler_binding.mag_filter = mag_filter;
  new_sampler_binding.min_filter = min_filter;
  new_sampler_binding.mip_filter = mip_filter;
  new_sampler_binding.aniso_filter = aniso_filter;
  if (!bindless_resources_used_) {
    std::ostringstream name;
    name << "xe_sampler" << fetch_constant;
    if (aniso_filter == xenos::AnisoFilter::kDisabled ||
        aniso_filter == xenos::AnisoFilter::kUseFetchConst) {
      static const char kFilterSuffixes[] = {'p', 'l', 'b', 'f'};
      name << '_' << kFilterSuffixes[static_cast<u32>(mag_filter)]
           << kFilterSuffixes[static_cast<u32>(min_filter)]
           << kFilterSuffixes[static_cast<u32>(mip_filter)];
    }
    if (aniso_filter != xenos::AnisoFilter::kUseFetchConst) {
      if (aniso_filter == xenos::AnisoFilter::kDisabled) {
        name << "_a0";
      } else {
        name << "_a" << (UINT32_C(1) << (static_cast<u32>(aniso_filter) - 1));
      }
    }
    new_sampler_binding.bindful_name = name.str();
  }
  return static_cast<u32>(sampler_bindings_.size() - 1);
}

/**
 * The texture size is X width for 1D, X and Y height for 2D and cube, and X, Y, Z depth and W for
 * 3D, where W is 0 for a stacked 2D texture and 1 for 3D.
 *
 * When allocated, srv_selection_temp holds the following.
 * - X is whether all components are signed, with a fallback for a single component. When false the
 *   unsigned SRV is sampled.
 * - Y is whether any component is signed, with a fallback for a single component. When true the
 *   signed SRV is sampled.
 * - Z is the lerp factor between two layers of a stacked texture not forced to point sampling, with
 *   an l(0.0) fallback.
 * - W is scratch for calculations, then the unsigned or signed SRV description index.
 */

void DXBCShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& instr) {
  if (emit_source_map_) {
    instruction_disassembly_buffer_.Reset();
    instr.Disassemble(&instruction_disassembly_buffer_);
  }
  UpdateInstructionPredicationAndEmitDisassembly(instr.is_predicated, instr.predicate_condition);

  switch (instr.opcode) {
    case FetchOpcode::kSetTextureLOD: {
      bool lod_operand_temp_pushed = false;
      a_.OpMov(
          dxbc::Dest::R(system_temp_grad_h_lod_, 0b1000),
          LoadOperand(instr.operands[0], 0b0001, lod_operand_temp_pushed).SelectFromSwizzled(0));
      if (lod_operand_temp_pushed) {
        PopSystemTemp();
      }
      return;
    }
    case FetchOpcode::kSetTextureGradientsHorz: {
      bool grad_operand_temp_pushed = false;
      a_.OpMov(dxbc::Dest::R(system_temp_grad_h_lod_, 0b0111),
               LoadOperand(instr.operands[0], 0b0111, grad_operand_temp_pushed));
      if (grad_operand_temp_pushed) {
        PopSystemTemp();
      }
      return;
    }
    case FetchOpcode::kSetTextureGradientsVert: {
      bool grad_operand_temp_pushed = false;
      a_.OpMov(dxbc::Dest::R(system_temp_grad_v_vfetch_address_, 0b0111),
               LoadOperand(instr.operands[0], 0b0111, grad_operand_temp_pushed));
      if (grad_operand_temp_pushed) {
        PopSystemTemp();
      }
      return;
    }
    default:
      break;
  }

  u32 used_result_components = instr.result.GetUsedResultComponents();
  u32 used_result_nonzero_components = instr.GetNonZeroResultComponents();
  // The LOD is not applied in getWeights, which is mostly used for PCF of shadow maps without mips.
  if (instr.opcode == FetchOpcode::kGetTextureWeights) {
    used_result_nonzero_components &= ~static_cast<u32>(0b1000);
    for (u32 axis = 0; axis < 3; ++axis) {
      if (instr.IsWeightAlwaysZero(axis)) {
        used_result_nonzero_components &= ~(UINT32_C(1) << axis);
      }
    }
  }
  if (!used_result_nonzero_components) {
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  if (instr.opcode == FetchOpcode::kGetTextureGradients) {
    bool grad_operand_temp_pushed = false;
    dxbc::Src grad_operand =
        LoadOperand(instr.operands[0],
                    ((used_result_nonzero_components & 0b0011) ? 0b0001 : 0) |
                        ((used_result_nonzero_components & 0b1100) ? 0b0010 : 0),
                    grad_operand_temp_pushed);
    if (used_result_nonzero_components & 0b0101) {
      a_.OpDerivRTXCoarse(
          dxbc::Dest::R(system_temp_result_, used_result_nonzero_components & 0b0101),
          grad_operand.SwizzleSwizzled(0b010000));
    }
    if (used_result_nonzero_components & 0b1010) {
      a_.OpDerivRTYCoarse(
          dxbc::Dest::R(system_temp_result_, used_result_nonzero_components & 0b1010),
          grad_operand.SwizzleSwizzled(0b01000000));
    }
    if (grad_operand_temp_pushed) {
      PopSystemTemp();
    }
    StoreResult(instr.result, dxbc::Src::R(system_temp_result_));
    return;
  }

  if (instr.opcode == FetchOpcode::kGetTextureBorderColorFrac) {
    REX_ASSERT_ALWAYS();
    EmitTranslationError("getBCF is unimplemented", false);
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  if (instr.opcode != FetchOpcode::kTextureFetch &&
      instr.opcode != FetchOpcode::kGetTextureBorderColorFrac &&
      instr.opcode != FetchOpcode::kGetTextureComputedLOD &&
      instr.opcode != FetchOpcode::kGetTextureWeights) {
    REX_UNHANDLED_CASE(instr.opcode);
    EmitTranslationError("Unknown texture fetch operation");
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  u32 tfetch_index = instr.operands[1].storage_index;

  bool use_computed_lod = TextureFetchUsesComputedLOD(instr);
  if (instr.opcode == FetchOpcode::kTextureFetch && instr.IsFilteringForced(use_computed_lod)) {
    forced_filtering_texture_mask_ |= UINT32_C(1) << tfetch_index;
  }
  if (instr.opcode == FetchOpcode::kTextureFetch &&
      instr.attributes.mip_filter == xenos::TextureFilter::kBaseMap) {
    base_map_fetch_texture_mask_ |= UINT32_C(1) << tfetch_index;
  }
  if (instr.opcode == FetchOpcode::kGetTextureComputedLOD &&
      (!use_computed_lod || instr.attributes.use_register_gradients)) {
    REX_ASSERT_ALWAYS();
    EmitTranslationError(
        "getCompTexLOD used with explicit LOD or gradients, which contradicts MSDN", false);
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  // The coordinates are truncated after their gradients are taken.
  const bool coordinate_snap = instr.opcode == FetchOpcode::kTextureFetch &&
                               (options_.texture_fetch == MathAccuracy::kExact ||
                                IsReadByGetWeights(instr.operands[1].storage_index));

  // Offsets apply at LOD 0 as their 0.5 granularity prevents passing them as AOffImmI to `sample`.
  f32 offsets[3] = {};
  // getCompTexLOD takes no offsets, and LoadTextureWeights adds those of getWeights.
  if (instr.opcode == FetchOpcode::kTextureFetch) {
    // Without the truncation, a coordinate that is offset, counts texels or selects a layer takes
    // the rounding offset. The face of a cube map takes none.
    const auto round_offset = [&](f32 offset, bool selects_layer) {
      const bool is_rounded =
          !coordinate_snap &&
          (offset != 0.0f || instr.attributes.unnormalized_coordinates || selects_layer);
      return is_rounded ? offset + kTextureCoordinateRoundingOffset : offset;
    };
    offsets[0] = round_offset(instr.attributes.offset_x, false);
    if (instr.dimension != xenos::FetchOpDimension::k1D) {
      offsets[1] = round_offset(instr.attributes.offset_y, false);
    }
    if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
      offsets[2] = round_offset(instr.attributes.offset_z, true);
    }
  }
  u32 offsets_not_zero = 0b000;
  for (u32 i = 0; i < 3; ++i) {
    if (offsets[i] != 0.0f) {
      offsets_not_zero |= 1 << i;
    }
  }
  dxbc::Src offsets_src(dxbc::Src::LF(offsets[0], offsets[1], offsets[2], 0.0f));

  u32 size_required_components = 0b0000;
  if (instr.opcode == FetchOpcode::kGetTextureWeights) {
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        // Size is always needed for 1D textures to support wide 1D textures.
        size_required_components |= 0b0001;
        break;
      case xenos::FetchOpDimension::k2D:
      case xenos::FetchOpDimension::kCube:
        size_required_components |= used_result_nonzero_components & 0b0011;
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        size_required_components |= used_result_nonzero_components & 0b0111;
        break;
    }
  } else {
    size_required_components |= offsets_not_zero;
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        if (instr.attributes.unnormalized_coordinates || coordinate_snap) {
          size_required_components |= 0b0001;
        }
        break;
      case xenos::FetchOpDimension::k2D:
        if (instr.attributes.unnormalized_coordinates || coordinate_snap) {
          size_required_components |= 0b0011;
        }
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        // Stacked and 3D textures use different SRVs, so the check is always needed.
        size_required_components |= 0b1000;
        if (instr.attributes.unnormalized_coordinates || coordinate_snap ||
            !instr.IsVolumeFilterAlwaysLinear()) {
          size_required_components |= 0b0111;
        } else {
          size_required_components |= 0b0100;
        }
        break;
      case xenos::FetchOpDimension::kCube:
        if (instr.attributes.unnormalized_coordinates || coordinate_snap ||
            instr.opcode == FetchOpcode::kGetTextureComputedLOD) {
          size_required_components |= 0b0011;
        }
        size_required_components &= 0b0011;
        break;
    }
  }
  if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked && size_required_components) {
    // Stacked and 3D textures pack the size differently, so whether it is 3D is always needed.
    size_required_components |= 0b1000;
  }
  u32 size_and_is_3d_temp = size_required_components ? PushSystemTemp() : UINT32_MAX;
  if (size_required_components) {
    if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
      a_.OpUBFE(dxbc::Dest::R(size_and_is_3d_temp, 0b1000),
                dxbc::Src::LU(fetch::kTextureDimensionField.width),
                dxbc::Src::LU(fetch::kTextureDimensionField.offset),
                RequestTextureFetchConstantWord(tfetch_index, 5));
      a_.OpIEq(dxbc::Dest::R(size_and_is_3d_temp, 0b1000),
               dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
               dxbc::Src::LU(std::to_underlying(xenos::DataDimension::k3D)));
    }
    if (size_required_components & 0b0111) {
      LoadTextureSize(instr.dimension, tfetch_index, size_required_components & 0b0111,
                      size_and_is_3d_temp, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
      // Unnormalized coordinates address the texels of the mip a fetch constant locks the sampler
      // to with an equal minimum and maximum level, so its size is the denominator.
      if (instr.opcode == FetchOpcode::kTextureFetch &&
          instr.dimension == xenos::FetchOpDimension::k2D &&
          instr.attributes.unnormalized_coordinates) {
        u32 size_mask = size_required_components & 0b0011;
        u32 locked_mip_temp = PushSystemTemp();
        a_.OpUBFE(dxbc::Dest::R(locked_mip_temp, 0b1100),
                  dxbc::Src::LU(0, 0, fetch::kTextureMipLimitFields[0].width,
                                fetch::kTextureMipLimitFields[1].width),
                  dxbc::Src::LU(0, 0, fetch::kTextureMipLimitFields[0].offset,
                                fetch::kTextureMipLimitFields[1].offset),
                  RequestTextureFetchConstantWord(tfetch_index, 4));
        a_.OpIEq(dxbc::Dest::R(locked_mip_temp, 0b1000),
                 dxbc::Src::R(locked_mip_temp, dxbc::Src::kZZZZ),
                 dxbc::Src::R(locked_mip_temp, dxbc::Src::kWWWW));
        SelectBaseMapLevel(instr, dxbc::Dest::R(locked_mip_temp, 0b0100),
                           dxbc::Src::R(locked_mip_temp, dxbc::Src::kZZZZ));
        a_.OpUShR(dxbc::Dest::R(locked_mip_temp, size_mask), dxbc::Src::R(size_and_is_3d_temp),
                  dxbc::Src::R(locked_mip_temp, dxbc::Src::kZZZZ));
        a_.OpUMax(dxbc::Dest::R(locked_mip_temp, size_mask), dxbc::Src::R(locked_mip_temp),
                  dxbc::Src::LU(1));
        a_.OpMovC(dxbc::Dest::R(size_and_is_3d_temp, size_mask),
                  dxbc::Src::R(locked_mip_temp, dxbc::Src::kWWWW), dxbc::Src::R(locked_mip_temp),
                  dxbc::Src::R(size_and_is_3d_temp));
        PopSystemTemp();
      }
      if (instr.opcode != FetchOpcode::kGetTextureWeights) {
        a_.OpUToF(dxbc::Dest::R(size_and_is_3d_temp, size_required_components & 0b0111),
                  dxbc::Src::R(size_and_is_3d_temp));
      }
    }
  }
  u32 revert_resolution_scale_axes = options_.scaled_texture_offsets
                                         ? static_cast<u32>(draw_resolution_scale_x_ > 1) |
                                               (static_cast<u32>(draw_resolution_scale_y_ > 1) << 1)
                                         : 0;

  if (instr.opcode == FetchOpcode::kGetTextureWeights) {
    LoadTextureWeights(instr, used_result_nonzero_components, size_and_is_3d_temp,
                       used_result_nonzero_components & revert_resolution_scale_axes);
  } else {
    dxbc::Src signs_uint_src(GetSystemConstantSrc(
        offsetof(SystemConstants, texture_swizzled_signs) + sizeof(u32) * (tfetch_index >> 2),
        dxbc::Src::kXXXX));
    u32 signs_shift = (tfetch_index & 3) * 8;
    u32 signs_temp = UINT32_MAX;
    if (instr.opcode == FetchOpcode::kTextureFetch) {
      signs_temp = PushSystemTemp();
      MarkSystemConstantUsed(SystemConstants::Index::kTextureSwizzledSigns);
      a_.OpUBFE(dxbc::Dest::R(signs_temp, used_result_nonzero_components), dxbc::Src::LU(2),
                dxbc::Src::LU(signs_shift, signs_shift + 2, signs_shift + 4, signs_shift + 6),
                signs_uint_src);
    }

    // What coordinates are multiplied by to be in texels.
    const u32 unnormalized_scale_temp =
        instr.attributes.unnormalized_coordinates ? PushSystemTemp() : UINT32_MAX;

    // The bindless sampler index is loaded to W after the coordinates, so W is a coordinate temp.
    u32 coord_and_sampler_temp = PushSystemTemp();

    // The face coordinates limited before the offset, which the gradients aren't taken from.
    const bool has_face_offset = instr.HasFaceOffset();
    const u32 face_coord_temp = has_face_offset ? PushSystemTemp() : UINT32_MAX;

    bool coord_operand_temp_pushed = false;
    dxbc::Src coord_operand = LoadOperand(
        instr.operands[0], (1 << xenos::GetFetchOpDimensionComponentCount(instr.dimension)) - 1,
        coord_operand_temp_pushed);
    u32 normalized_components = 0b0000;
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        normalized_components = 0b0001;
        break;
      case xenos::FetchOpDimension::k2D:
      case xenos::FetchOpDimension::kCube:
        normalized_components = 0b0011;
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        normalized_components = 0b0111;
        break;
    }
    if (instr.attributes.unnormalized_coordinates) {
      LoadUnnormalizedCoordinateScale(tfetch_index, normalized_components, size_and_is_3d_temp,
                                      unnormalized_scale_temp);
      const u32 texel_coord_temp = PushSystemTemp();
      a_.OpMul(dxbc::Dest::R(texel_coord_temp, normalized_components), coord_operand,
               dxbc::Src::R(unnormalized_scale_temp));
      if (instr.dimension == xenos::FetchOpDimension::kCube) {
        a_.OpMov(dxbc::Dest::R(texel_coord_temp, 0b0100), coord_operand);
      }
      coord_operand = dxbc::Src::R(texel_coord_temp);
    }
    u32 normalized_components_with_offsets = normalized_components & offsets_not_zero;
    u32 normalized_components_with_scaled_offsets =
        normalized_components_with_offsets & revert_resolution_scale_axes;
    u32 normalized_components_with_unscaled_offsets =
        normalized_components_with_offsets & ~normalized_components_with_scaled_offsets;
    u32 normalized_components_without_offsets =
        normalized_components & ~normalized_components_with_offsets;
    if (instr.attributes.unnormalized_coordinates) {
      REX_ASSERT(normalized_components != 0);
      REX_ASSERT((size_required_components & normalized_components) == normalized_components);
      if (normalized_components_with_offsets) {
        if (normalized_components_with_scaled_offsets) {
          a_.OpAnd(dxbc::Dest::R(coord_and_sampler_temp, 0b1000),
                   LoadSystemConstant(SystemConstants::Index::kTexturesResolutionScaled,
                                      offsetof(SystemConstants, textures_resolution_scaled),
                                      dxbc::Src::kXXXX),
                   dxbc::Src::LU(static_cast<u32>(1) << tfetch_index));
          a_.OpIf(true, dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kWWWW));
          a_.OpAdd(
              dxbc::Dest::R(coord_and_sampler_temp, normalized_components_with_scaled_offsets),
              coord_operand,
              dxbc::Src::LF(offsets[0] / static_cast<f32>(draw_resolution_scale_x_),
                            offsets[1] / static_cast<f32>(draw_resolution_scale_y_), 0.0f, 0.0f));
          a_.OpElse();
          a_.OpAdd(dxbc::Dest::R(coord_and_sampler_temp, normalized_components_with_scaled_offsets),
                   coord_operand, offsets_src);
          a_.OpEndIf();
        }
        if (normalized_components_with_unscaled_offsets) {
          a_.OpAdd(
              dxbc::Dest::R(coord_and_sampler_temp, normalized_components_with_unscaled_offsets),
              coord_operand, offsets_src);
        }
        if (normalized_components_without_offsets) {
          a_.OpMov(dxbc::Dest::R(coord_and_sampler_temp, normalized_components_without_offsets),
                   coord_operand);
        }
        REX_ASSERT((normalized_components & 0b011) != 0);
        a_.OpDiv(dxbc::Dest::R(coord_and_sampler_temp, normalized_components & 0b011),
                 dxbc::Src::R(coord_and_sampler_temp), dxbc::Src::R(size_and_is_3d_temp));
        if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          REX_ASSERT((size_required_components & 0b1100) == 0b1100);
          a_.OpIf(true, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
          a_.OpDiv(dxbc::Dest::R(coord_and_sampler_temp, 0b0100),
                   dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ),
                   dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ));
          a_.OpEndIf();
        }
      } else {
        a_.OpDiv(dxbc::Dest::R(coord_and_sampler_temp, normalized_components), coord_operand,
                 dxbc::Src::R(size_and_is_3d_temp));
        if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          REX_ASSERT((size_required_components & 0b1000) == 0b1000);
          a_.OpMovC(dxbc::Dest::R(coord_and_sampler_temp, 0b0100),
                    dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
                    dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ),
                    coord_operand.SelectFromSwizzled(2));
        }
      }
    } else {
      if (normalized_components_with_offsets) {
        REX_ASSERT((size_required_components & normalized_components_with_offsets) ==
                   normalized_components_with_offsets);
        a_.OpDiv(dxbc::Dest::R(coord_and_sampler_temp, normalized_components_with_offsets),
                 offsets_src, dxbc::Src::R(size_and_is_3d_temp));
        if (normalized_components_with_scaled_offsets) {
          a_.OpAnd(dxbc::Dest::R(coord_and_sampler_temp, 0b1000),
                   LoadSystemConstant(SystemConstants::Index::kTexturesResolutionScaled,
                                      offsetof(SystemConstants, textures_resolution_scaled),
                                      dxbc::Src::kXXXX),
                   dxbc::Src::LU(static_cast<u32>(1) << tfetch_index));
          a_.OpIf(true, dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kWWWW));
          a_.OpMAd(dxbc::Dest::R(coord_and_sampler_temp, normalized_components_with_scaled_offsets),
                   dxbc::Src::R(coord_and_sampler_temp),
                   dxbc::Src::LF(1.0f / static_cast<f32>(draw_resolution_scale_x_),
                                 1.0f / static_cast<f32>(draw_resolution_scale_y_), 1.0f, 1.0f),
                   coord_operand);
          a_.OpElse();
          a_.OpAdd(dxbc::Dest::R(coord_and_sampler_temp, normalized_components_with_scaled_offsets),
                   coord_operand, dxbc::Src::R(coord_and_sampler_temp));
          a_.OpEndIf();
        }
        if (normalized_components_with_unscaled_offsets) {
          a_.OpAdd(
              dxbc::Dest::R(coord_and_sampler_temp, normalized_components_with_unscaled_offsets),
              coord_operand, dxbc::Src::R(coord_and_sampler_temp));
        }
      }
      if (normalized_components_without_offsets & 0b011) {
        a_.OpMov(
            dxbc::Dest::R(coord_and_sampler_temp, normalized_components_without_offsets & 0b011),
            coord_operand);
      }
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        REX_ASSERT((size_required_components & 0b1100) == 0b1100);
        if (normalized_components_with_offsets & 0b100) {
          a_.OpIf(false, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
          a_.OpMAd(dxbc::Dest::R(coord_and_sampler_temp, 0b0100),
                   coord_operand.SelectFromSwizzled(2),
                   dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ), dxbc::Src::LF(offsets[2]));
          a_.OpEndIf();
        } else {
          a_.OpMul(dxbc::Dest::R(coord_and_sampler_temp, 0b0100),
                   coord_operand.SelectFromSwizzled(2),
                   dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ));
          a_.OpMovC(dxbc::Dest::R(coord_and_sampler_temp, 0b0100),
                    dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
                    coord_operand.SelectFromSwizzled(2),
                    dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ));
        }
      }
    }
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        a_.OpMov(dxbc::Dest::R(coord_and_sampler_temp, 0b0110), dxbc::Src::LF(0.0f));
        break;
      case xenos::FetchOpDimension::k2D:
        a_.OpMov(dxbc::Dest::R(coord_and_sampler_temp, 0b0100), dxbc::Src::LF(0.0f));
        break;
      case xenos::FetchOpDimension::kCube: {
        // SC/TC plus 1 is in 1...2. The face is the integer part of the magnitude, and the first
        // one for what isn't one.
        a_.OpAdd(dxbc::Dest::R(coord_and_sampler_temp, 0b0011),
                 dxbc::Src::R(coord_and_sampler_temp), dxbc::Src::LF(-1.0f));
        dxbc::Dest face_dest(dxbc::Dest::R(coord_and_sampler_temp, 0b0100));
        dxbc::Src face_src(dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ));
        a_.OpMov(face_dest, coord_operand.SelectFromSwizzled(2));
        a_.OpRoundNI(face_dest, face_src.Abs());
        a_.OpLT(dxbc::Dest::R(coord_and_sampler_temp, 0b1000), face_src, dxbc::Src::LF(6.0f));
        a_.OpAnd(face_dest, face_src, dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kWWWW));
      } break;
      default:
        break;
    }
    if (has_face_offset) {
      LoadOffsetFaceCoordinate(instr, coord_operand, offsets[0], offsets[1],
                               revert_resolution_scale_axes, size_and_is_3d_temp,
                               size_required_components & 0b0011, coordinate_snap, face_coord_temp);
    }
    if (instr.attributes.unnormalized_coordinates) {
      PopSystemTemp();
    }
    if (coord_operand_temp_pushed) {
      PopSystemTemp();
    }

    if (instr.opcode == FetchOpcode::kGetTextureComputedLOD &&
        instr.dimension == xenos::FetchOpDimension::kCube) {
      // The host would take the derivatives of the layers rather than across the faces.
      REX_ASSERT(used_result_nonzero_components == 0b0001);
      const u32 grad_h_temp = PushSystemTemp();
      const u32 grad_v_temp = PushSystemTemp();
      const u32 face_temp = PushSystemTemp();
      const u32 face_axes_temp = PushSystemTemp();
      const u32 direction_temp = PushSystemTemp();
      LoadCubeFace(coord_and_sampler_temp, face_temp, face_axes_temp, direction_temp);
      a_.OpDerivRTXCoarse(dxbc::Dest::R(grad_h_temp, 0b0111), dxbc::Src::R(direction_temp));
      a_.OpDerivRTYCoarse(dxbc::Dest::R(grad_v_temp, 0b0111), dxbc::Src::R(direction_temp));
      ProjectCubeGradients(face_temp, face_axes_temp, grad_h_temp, grad_v_temp);
      for (u32 i = 0; i < 2; ++i) {
        dxbc::Src grad_src(dxbc::Src::R(i ? grad_v_temp : grad_h_temp));
        a_.OpMul(dxbc::Dest::R(direction_temp, 0b0011), grad_src,
                 dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kXXXX));
        a_.OpDP2(dxbc::Dest::R(face_temp, 1 << i), dxbc::Src::R(direction_temp),
                 dxbc::Src::R(direction_temp));
      }
      dxbc::Dest lod_dest(dxbc::Dest::R(system_temp_result_, 0b0001));
      dxbc::Src lod_src(dxbc::Src::R(system_temp_result_, dxbc::Src::kXXXX));
      a_.OpMax(lod_dest, dxbc::Src::R(face_temp, dxbc::Src::kXXXX),
               dxbc::Src::R(face_temp, dxbc::Src::kYYYY));
      a_.OpLog(lod_dest, lod_src);
      a_.OpMul(lod_dest, lod_src, dxbc::Src::LF(0.5f));
      PopSystemTemp(5);
    } else if (instr.opcode == FetchOpcode::kGetTextureComputedLOD) {
      u32 sampler_binding_index = FindOrAddSamplerBinding(
          tfetch_index, instr.attributes.mag_filter, instr.attributes.min_filter,
          xenos::TextureFilter::kLinear, instr.attributes.aniso_filter);
      dxbc::Src sampler(dxbc::Src::S(sampler_binding_index, sampler_binding_index));
      if (bindless_resources_used_) {
        if (cbuffer_index_descriptor_indices_ == kBindingIndexUnallocated) {
          cbuffer_index_descriptor_indices_ = cbuffer_count_++;
        }
        u32 sampler_bindless_descriptor_index =
            sampler_bindings_[sampler_binding_index].bindless_descriptor_index;
        a_.OpMov(dxbc::Dest::R(coord_and_sampler_temp, 0b1000),
                 dxbc::Src::CB(cbuffer_index_descriptor_indices_,
                               std::to_underlying(CbufferRegister::kDescriptorIndices),
                               sampler_bindless_descriptor_index >> 2)
                     .Select(sampler_bindless_descriptor_index & 3));
        sampler = dxbc::Src::S(0, dxbc::Index(coord_and_sampler_temp, 3));
      }
      u32 is_unsigned_temp = PushSystemTemp();
      MarkSystemConstantUsed(SystemConstants::Index::kTextureSwizzledSigns);
      a_.OpUBFE(dxbc::Dest::R(is_unsigned_temp, 0b0001), dxbc::Src::LU(8),
                dxbc::Src::LU(signs_shift), signs_uint_src);
      a_.OpINE(dxbc::Dest::R(is_unsigned_temp, 0b0001),
               dxbc::Src::R(is_unsigned_temp, dxbc::Src::kXXXX),
               dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kSigned) * 0b01010101));
      if (bindless_resources_used_) {
        if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          REX_ASSERT((size_required_components & 0b1000) == 0b1000);
          a_.OpIf(true, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
        }
        for (u32 is_stacked = 0;
             is_stacked < (instr.dimension == xenos::FetchOpDimension::k3DOrStacked ? 2u : 1u);
             ++is_stacked) {
          xenos::FetchOpDimension srv_dimension = instr.dimension;
          if (is_stacked) {
            srv_dimension = xenos::FetchOpDimension::k2D;
            a_.OpElse();
          }
          u32 texture_binding_index_unsigned =
              FindOrAddTextureBinding(tfetch_index, srv_dimension, false);
          u32 texture_binding_index_signed =
              FindOrAddTextureBinding(tfetch_index, srv_dimension, true);
          u32 texture_bindless_descriptor_index_unsigned =
              texture_bindings_[texture_binding_index_unsigned].bindless_descriptor_index;
          u32 texture_bindless_descriptor_index_signed =
              texture_bindings_[texture_binding_index_signed].bindless_descriptor_index;
          if (cbuffer_index_descriptor_indices_ == kBindingIndexUnallocated) {
            cbuffer_index_descriptor_indices_ = cbuffer_count_++;
          }
          a_.OpMovC(dxbc::Dest::R(is_unsigned_temp, 0b0001),
                    dxbc::Src::R(is_unsigned_temp, dxbc::Src::kXXXX),
                    dxbc::Src::CB(cbuffer_index_descriptor_indices_,
                                  std::to_underlying(CbufferRegister::kDescriptorIndices),
                                  texture_bindless_descriptor_index_unsigned >> 2)
                        .Select(texture_bindless_descriptor_index_unsigned & 3),
                    dxbc::Src::CB(cbuffer_index_descriptor_indices_,
                                  std::to_underlying(CbufferRegister::kDescriptorIndices),
                                  texture_bindless_descriptor_index_signed >> 2)
                        .Select(texture_bindless_descriptor_index_signed & 3));
          // Direct3D 12 ignores the array layer for LOD, and `lod` returns the unclamped LOD in Y.
          REX_ASSERT(used_result_nonzero_components == 0b0001);
          a_.OpLOD(dxbc::Dest::R(system_temp_result_, 0b0001), dxbc::Src::R(coord_and_sampler_temp),
                   3,
                   dxbc::Src::T(GetBindlessTextureSRVIndex(srv_dimension),
                                dxbc::Index(is_unsigned_temp, 0), dxbc::Src::kYYYY),
                   sampler);
        }
        if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
          a_.OpEndIf();
        }
      } else {
        a_.OpIf(true, dxbc::Src::R(is_unsigned_temp, dxbc::Src::kXXXX));
        for (u32 is_signed = 0; is_signed < 2; ++is_signed) {
          if (is_signed) {
            a_.OpElse();
          }
          if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
            REX_ASSERT((size_required_components & 0b1000) == 0b1000);
            a_.OpIf(true, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
          }
          for (u32 is_stacked = 0;
               is_stacked < (instr.dimension == xenos::FetchOpDimension::k3DOrStacked ? 2u : 1u);
               ++is_stacked) {
            if (is_stacked) {
              a_.OpElse();
            }
            REX_ASSERT(used_result_nonzero_components == 0b0001);
            u32 texture_binding_index = FindOrAddTextureBinding(
                tfetch_index, is_stacked ? xenos::FetchOpDimension::k2D : instr.dimension,
                is_signed != 0);
            a_.OpLOD(dxbc::Dest::R(system_temp_result_, 0b0001),
                     dxbc::Src::R(coord_and_sampler_temp), 3,
                     dxbc::Src::T(texture_bindings_[texture_binding_index].bindful_srv_index,
                                  std::to_underlying(SRVMainRegister::kBindfulTexturesStart) +
                                      texture_binding_index,
                                  dxbc::Src::kYYYY),
                     sampler);
          }
          if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
            a_.OpEndIf();
          }
        }
        a_.OpEndIf();
      }
      PopSystemTemp();
    } else {
      dxbc::Src lod_src(dxbc::Src::LF(0.0f));
      u32 grad_component_count = 0;
      u32 grad_h_lod_temp = UINT32_MAX;
      u32 grad_v_temp = UINT32_MAX;
      // A base map reads level 0, and its LOD still selects the filter and takes anisotropic taps.
      const bool requires_lod =
          instr.attributes.mip_filter != xenos::TextureFilter::kBaseMap ||
          instr.attributes.aniso_filter != xenos::AnisoFilter::kDisabled ||
          instr.attributes.mag_filter == xenos::TextureFilter::kUseFetchConst ||
          instr.attributes.mag_filter != instr.attributes.min_filter ||
          (instr.dimension == xenos::FetchOpDimension::k3DOrStacked &&
           !instr.IsVolumeFilterAlwaysLinear() && !instr.IsVolumeFilterAlwaysPoint());
      if (requires_lod) {
        grad_h_lod_temp = PushSystemTemp();
        lod_src = dxbc::Src::R(grad_h_lod_temp, dxbc::Src::kWWWW);
        // Explicit LOD adds specified LOD, sampler bias and instruction bias, in 11.3 fixed point.
        dxbc::Dest lod_dest(dxbc::Dest::R(grad_h_lod_temp, 0b1000));
        TextureFetchLOD(instr, lod_dest, lod_src);
        if (use_computed_lod) {
          grad_v_temp = PushSystemTemp();
          switch (instr.dimension) {
            case xenos::FetchOpDimension::k1D:
              grad_component_count = 1;
              break;
            case xenos::FetchOpDimension::k2D:
              grad_component_count = 2;
              break;
            case xenos::FetchOpDimension::k3DOrStacked:
              grad_component_count = 3;
              break;
            case xenos::FetchOpDimension::kCube:
              // Register gradients are those of the two face coordinates.
              grad_component_count = instr.attributes.use_register_gradients ? 2 : 3;
              break;
          }
          REX_ASSERT(grad_component_count != 0);
          u32 grad_mask = (1 << grad_component_count) - 1;
          // The LOD scales the gradients of both axes by a power of 2.
          a_.OpExp(lod_dest, lod_src);
          const bool projects_direction = instr.dimension == xenos::FetchOpDimension::kCube &&
                                          !instr.attributes.use_register_gradients;
          const u32 cube_face_temp = projects_direction ? PushSystemTemp() : UINT32_MAX;
          const u32 cube_face_axes_temp = projects_direction ? PushSystemTemp() : UINT32_MAX;
          const u32 cube_direction_temp = projects_direction ? PushSystemTemp() : UINT32_MAX;
          if (projects_direction) {
            LoadCubeFace(coord_and_sampler_temp, cube_face_temp, cube_face_axes_temp,
                         cube_direction_temp);
          }
          if (instr.attributes.use_register_gradients) {
            a_.OpMul(dxbc::Dest::R(grad_h_lod_temp, grad_mask),
                     dxbc::Src::R(system_temp_grad_h_lod_), lod_src);
            a_.OpMul(dxbc::Dest::R(grad_v_temp, grad_mask),
                     dxbc::Src::R(system_temp_grad_v_vfetch_address_), lod_src);
            if (instr.attributes.unnormalized_coordinates) {
              REX_ASSERT((size_required_components & grad_mask) == grad_mask);
              for (u32 grad_temp : {grad_h_lod_temp, grad_v_temp}) {
                a_.OpMul(dxbc::Dest::R(grad_temp, grad_mask), dxbc::Src::R(grad_temp),
                         dxbc::Src::R(unnormalized_scale_temp));
                a_.OpDiv(dxbc::Dest::R(grad_temp, grad_mask), dxbc::Src::R(grad_temp),
                         dxbc::Src::R(size_and_is_3d_temp));
              }
            }
          } else {
            // Implicit gradients use coarse derivatives, as Direct3D 11.3 sampling does.
            dxbc::Src grad_coord(
                dxbc::Src::R(projects_direction ? cube_direction_temp : coord_and_sampler_temp));
            a_.OpDerivRTXCoarse(dxbc::Dest::R(grad_h_lod_temp, grad_mask), grad_coord);
            a_.OpMul(dxbc::Dest::R(grad_h_lod_temp, grad_mask), dxbc::Src::R(grad_h_lod_temp),
                     lod_src);
            a_.OpDerivRTYCoarse(dxbc::Dest::R(grad_v_temp, grad_mask), grad_coord);
            a_.OpMul(dxbc::Dest::R(grad_v_temp, grad_mask), dxbc::Src::R(grad_v_temp), lod_src);
          }
          if (projects_direction) {
            ProjectCubeGradients(cube_face_temp, cube_face_axes_temp, grad_h_lod_temp, grad_v_temp);
            PopSystemTemp(3);
            grad_component_count = 2;
          }
          if (instr.dimension == xenos::FetchOpDimension::k1D) {
            a_.OpMov(dxbc::Dest::R(grad_h_lod_temp, 0b0010), dxbc::Src::LF(0.0f));
            a_.OpMov(dxbc::Dest::R(grad_v_temp, 0b0010), dxbc::Src::LF(0.0f));
            grad_component_count = 2;
          }
        }
      }

      // D3D12 disallows anisotropic with point filtering, so explicit LOD disables anisotropy.
      u32 sampler_binding_index = FindOrAddSamplerBinding(
          tfetch_index, instr.attributes.mag_filter, instr.attributes.min_filter,
          instr.attributes.mip_filter,
          use_computed_lod ? instr.attributes.aniso_filter : xenos::AnisoFilter::kDisabled);
      dxbc::Src sampler(dxbc::Src::S(sampler_binding_index, sampler_binding_index));
      if (bindless_resources_used_) {
        if (cbuffer_index_descriptor_indices_ == kBindingIndexUnallocated) {
          cbuffer_index_descriptor_indices_ = cbuffer_count_++;
        }
        u32 sampler_bindless_descriptor_index =
            sampler_bindings_[sampler_binding_index].bindless_descriptor_index;
        a_.OpMov(dxbc::Dest::R(coord_and_sampler_temp, 0b1000),
                 dxbc::Src::CB(cbuffer_index_descriptor_indices_,
                               std::to_underlying(CbufferRegister::kDescriptorIndices),
                               sampler_bindless_descriptor_index >> 2)
                     .Select(sampler_bindless_descriptor_index & 3));
        sampler = dxbc::Src::S(0, dxbc::Index(coord_and_sampler_temp, 3));
      }

      a_.OpMov(dxbc::Dest::R(system_temp_result_, used_result_nonzero_components),
               dxbc::Src::LF(0.0f));

      u32 is_signed_temp = PushSystemTemp();
      a_.OpIEq(dxbc::Dest::R(is_signed_temp, used_result_nonzero_components),
               dxbc::Src::R(signs_temp),
               dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kSigned)));

      u32 srv_selection_temp = bindless_resources_used_ ? PushSystemTemp() : UINT32_MAX;
      u32 result_first_component;
      rex::bit_scan_forward(used_result_nonzero_components, &result_first_component);
      dxbc::Src is_all_signed_src(dxbc::Src::R(is_signed_temp).Select(result_first_component));
      dxbc::Src is_any_signed_src(dxbc::Src::R(is_signed_temp).Select(result_first_component));
      if (used_result_nonzero_components != (1 << result_first_component)) {
        if (srv_selection_temp == UINT32_MAX) {
          srv_selection_temp = PushSystemTemp();
        }
        dxbc::Dest is_all_signed_dest(dxbc::Dest::R(srv_selection_temp, 0b0001));
        dxbc::Dest is_any_signed_dest(dxbc::Dest::R(srv_selection_temp, 0b0010));
        u32 result_remaining_components =
            used_result_nonzero_components & ~(static_cast<u32>(1) << result_first_component);
        u32 result_component;
        while (rex::bit_scan_forward(result_remaining_components, &result_component)) {
          result_remaining_components &= ~(static_cast<u32>(1) << result_component);
          a_.OpAnd(is_all_signed_dest, is_all_signed_src,
                   dxbc::Src::R(is_signed_temp).Select(result_component));
          a_.OpOr(is_any_signed_dest, is_any_signed_src,
                  dxbc::Src::R(is_signed_temp).Select(result_component));
          is_all_signed_src = dxbc::Src::R(srv_selection_temp, dxbc::Src::kXXXX);
          is_any_signed_src = dxbc::Src::R(srv_selection_temp, dxbc::Src::kYYYY);
        }
      }

      if (has_face_offset) {
        ApplyOffsetFaceCoordinate(instr, face_coord_temp, coord_and_sampler_temp);
      }
      if (coordinate_snap) {
        SnapTextureCoordinates(instr, coord_and_sampler_temp, size_and_is_3d_temp);
      }
      ClampTextureCoordinatesToBorder(instr, coord_and_sampler_temp, size_and_is_3d_temp,
                                      size_required_components & 0b0111);

      // Whether the depth filter of a 3D or stacked fetch is linear in X, the LOD choosing it in Y,
      // and for a stacked texture, the weight of the second layer in Z and the layer in W.
      const bool volume_filter_always_linear = instr.IsVolumeFilterAlwaysLinear();
      const bool volume_filter_always_point = instr.IsVolumeFilterAlwaysPoint();
      u32 volume_temp = UINT32_MAX;
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        volume_temp = PushSystemTemp();
        if (!volume_filter_always_linear) {
          LoadVolumeFilter(instr, size_and_is_3d_temp, grad_h_lod_temp, grad_v_temp, lod_src,
                           volume_temp);
        }
      }

      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        REX_ASSERT((size_required_components & 0b1000) == 0b1000);
        a_.OpIf(true, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
        if (!volume_filter_always_linear) {
          SnapVolumeSlice(instr, coord_and_sampler_temp, size_and_is_3d_temp, volume_temp);
        }
      }
      dxbc::Src layer_lerp_factor_src(dxbc::Src::R(volume_temp, dxbc::Src::kZZZZ));
      for (u32 is_stacked = 0;
           is_stacked < (instr.dimension == xenos::FetchOpDimension::k3DOrStacked ? 2u : 1u);
           ++is_stacked) {
        xenos::FetchOpDimension srv_dimension = instr.dimension;
        u32 srv_grad_component_count = grad_component_count;
        bool layer_lerp_required = false;
        if (is_stacked) {
          srv_dimension = xenos::FetchOpDimension::k2D;
          srv_grad_component_count = 2;
          layer_lerp_required = !volume_filter_always_point;
          a_.OpElse();
          dxbc::Dest layer_dest(dxbc::Dest::R(volume_temp, 0b1000));
          dxbc::Src layer_src(dxbc::Src::R(volume_temp, dxbc::Src::kWWWW));
          dxbc::Src layer_coord_src(dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ));
          {
            // Repeat and mirrored repeat wrap the coordinate before the half layer of linear
            // filtering and the clamp below, which would lose the layer of a large one. NaN and
            // infinities wrap to 0. For linear filtering, mirrored repeat folds the coordinate into
            // the first half of the period, and repeat adds a period to make it positive before the
            // weight cut. The halfway modes clamp a linear coordinate between 0 and the layer
            // count, kMirrorClampToHalfway its magnitude. A point filter chosen by the fetch
            // constant takes the coordinate plus a period in both repeat modes and reads the same
            // layer.
            const u32 wrap_temp = PushSystemTemp();
            dxbc::Src mode_src(dxbc::Src::R(wrap_temp, dxbc::Src::kXXXX));
            dxbc::Dest period_dest(dxbc::Dest::R(wrap_temp, 0b0010));
            dxbc::Src period_src(dxbc::Src::R(wrap_temp, dxbc::Src::kYYYY));
            dxbc::Dest quotient_dest(dxbc::Dest::R(wrap_temp, 0b0100));
            dxbc::Src quotient_src(dxbc::Src::R(wrap_temp, dxbc::Src::kZZZZ));
            dxbc::Dest flag_dest(dxbc::Dest::R(wrap_temp, 0b1000));
            dxbc::Src flag_src(dxbc::Src::R(wrap_temp, dxbc::Src::kWWWW));
            dxbc::Dest layer_coord_dest(dxbc::Dest::R(coord_and_sampler_temp, 0b0100));
            dxbc::Src layer_filter_is_linear_src(dxbc::Src::R(volume_temp, dxbc::Src::kXXXX));
            dxbc::Src layer_count_src(dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ));
            // The clamp mode of Z in bits 16:18 of word 0.
            a_.OpUBFE(dxbc::Dest::R(wrap_temp, 0b0001),
                      dxbc::Src::LU(fetch::kTextureClampModeFields[2].width),
                      dxbc::Src::LU(fetch::kTextureClampModeFields[2].offset),
                      RequestTextureFetchConstantWord(tfetch_index, 0));
            a_.OpUGE(flag_dest, mode_src,
                     dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kClampToEdge)));
            a_.OpIf(false, flag_src);
            a_.OpIEq(dxbc::Dest::R(wrap_temp, 0b0001), mode_src,
                     dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kMirroredRepeat)));
            a_.OpMovC(period_dest, mode_src, dxbc::Src::LF(2.0f), dxbc::Src::LF(1.0f));
            a_.OpMul(period_dest, period_src, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ));
            a_.OpDiv(quotient_dest, layer_coord_src, period_src);
            a_.OpRoundNI(quotient_dest, quotient_src);
            a_.OpMul(quotient_dest, quotient_src, period_src);
            a_.OpLT(flag_dest, layer_coord_src.Abs(), dxbc::Src::LF(kTextureCoordinateMax));
            a_.OpAdd(layer_coord_dest, layer_coord_src, -quotient_src);
            a_.OpAnd(layer_coord_dest, layer_coord_src, flag_src);
            if (layer_lerp_required) {
              a_.OpAdd(quotient_dest, period_src, -layer_coord_src);
              a_.OpMin(quotient_dest, quotient_src, layer_coord_src);
              a_.OpAdd(flag_dest, layer_coord_src, period_src);
              if (!volume_filter_always_linear) {
                a_.OpAnd(dxbc::Dest::R(wrap_temp, 0b0001), mode_src, layer_filter_is_linear_src);
              }
              a_.OpMovC(layer_coord_dest, mode_src, quotient_src, flag_src);
              a_.OpElse();
              a_.OpAnd(flag_dest, mode_src, dxbc::Src::LU(0b110));
              a_.OpIEq(flag_dest, flag_src,
                       dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kClampToHalfway)));
              if (!volume_filter_always_linear) {
                a_.OpAnd(flag_dest, flag_src, layer_filter_is_linear_src);
              }
              a_.OpIf(true, flag_src);
              a_.OpIEq(quotient_dest, mode_src,
                       dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kMirrorClampToHalfway)));
              a_.OpMovC(quotient_dest, quotient_src, layer_coord_src.Abs(), layer_coord_src);
              a_.OpMax(quotient_dest, quotient_src, dxbc::Src::LF(0.0f));
              a_.OpMin(layer_coord_dest, quotient_src, layer_count_src);
              a_.OpEndIf();
            }
            a_.OpEndIf();
            PopSystemTemp();
          }
          a_.OpMov(layer_dest, layer_coord_src);
          if (layer_lerp_required) {
            // Linear filtering blends the layers with their centers around the coordinate, without
            // its rounding offset, with the weight cut toward zero to 1/32 of a layer.
            a_.OpAdd(
                layer_dest, layer_src,
                dxbc::Src::LF(coordinate_snap ? -0.5f : -0.5f - kTextureCoordinateRoundingOffset));
            a_.OpMul(layer_dest, layer_src, dxbc::Src::LF(32.0f));
            a_.OpRoundZ(layer_dest, layer_src);
            a_.OpMul(layer_dest, layer_src, dxbc::Src::LF(1.0f / 32.0f));
            if (!volume_filter_always_linear) {
              a_.OpMovC(layer_dest, dxbc::Src::R(volume_temp, dxbc::Src::kXXXX), layer_src,
                        layer_coord_src);
            }
          }
          // With the fraction exact, and without infinities and NaN.
          a_.OpMax(layer_dest, layer_src, dxbc::Src::LF(-static_cast<f32>(1 << 16)));
          a_.OpMin(layer_dest, layer_src, dxbc::Src::LF(static_cast<f32>(1 << 16)));
          if (layer_lerp_required) {
            a_.OpFrc(dxbc::Dest::R(volume_temp, 0b0100), layer_src);
            if (!volume_filter_always_linear) {
              a_.OpMovC(dxbc::Dest::R(volume_temp, 0b0100),
                        dxbc::Src::R(volume_temp, dxbc::Src::kXXXX), layer_lerp_factor_src,
                        dxbc::Src::LF(0.0f));
            }
          }
          a_.OpRoundNI(layer_dest, layer_src);
        }
        u32 texture_binding_index_unsigned =
            FindOrAddTextureBinding(tfetch_index, srv_dimension, false);
        u32 texture_binding_index_signed =
            FindOrAddTextureBinding(tfetch_index, srv_dimension, true);
        const TextureBinding& texture_binding_unsigned =
            texture_bindings_[texture_binding_index_unsigned];
        const TextureBinding& texture_binding_signed =
            texture_bindings_[texture_binding_index_signed];
        dxbc::Src srv_unsigned(dxbc::Src::LF(0.0f)), srv_signed(dxbc::Src::LF(0.0f));
        if (bindless_resources_used_) {
          REX_ASSERT(srv_selection_temp != UINT32_MAX);
          srv_unsigned = dxbc::Src::T(GetBindlessTextureSRVIndex(srv_dimension),
                                      dxbc::Index(srv_selection_temp, 3));
          srv_signed = srv_unsigned;
        } else {
          srv_unsigned = dxbc::Src::T(texture_binding_unsigned.bindful_srv_index,
                                      std::to_underlying(SRVMainRegister::kBindfulTexturesStart) +
                                          texture_binding_index_unsigned);
          srv_signed = dxbc::Src::T(texture_binding_signed.bindful_srv_index,
                                    std::to_underlying(SRVMainRegister::kBindfulTexturesStart) +
                                        texture_binding_index_signed);
        }
        u32 layer_border_flags_temp = UINT32_MAX;
        if (is_stacked) {
          layer_border_flags_temp = PushSystemTemp();
          // Modes 6 and 7 take the border, and modes 4 and 5 too with linear filtering.
          a_.OpUBFE(dxbc::Dest::R(layer_border_flags_temp, 0b0001),
                    dxbc::Src::LU(fetch::kTextureClampModeFields[2].width - 1),
                    dxbc::Src::LU(fetch::kTextureClampModeFields[2].offset + 1),
                    RequestTextureFetchConstantWord(tfetch_index, 0));
          if (!layer_lerp_required) {
            a_.OpIEq(dxbc::Dest::R(layer_border_flags_temp, 0b0001),
                     dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kXXXX), dxbc::Src::LU(3));
          } else if (volume_filter_always_linear) {
            a_.OpUGE(dxbc::Dest::R(layer_border_flags_temp, 0b0001),
                     dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kXXXX), dxbc::Src::LU(2));
          } else {
            a_.OpMovC(dxbc::Dest::R(layer_border_flags_temp, 0b0010),
                      dxbc::Src::R(volume_temp, dxbc::Src::kXXXX), dxbc::Src::LU(2),
                      dxbc::Src::LU(3));
            a_.OpUGE(dxbc::Dest::R(layer_border_flags_temp, 0b0001),
                     dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kXXXX),
                     dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kYYYY));
          }
        }
        for (u32 layer = 0; layer < (layer_lerp_required ? 2u : 1u); ++layer) {
          u32 layer_value_temp = system_temp_result_;
          if (layer) {
            layer_value_temp = PushSystemTemp();
            a_.OpNE(dxbc::Dest::R(layer_value_temp, 0b0001), layer_lerp_factor_src,
                    dxbc::Src::LF(0.0f));
            a_.OpIf(true, dxbc::Src::R(layer_value_temp, dxbc::Src::kXXXX));
            a_.OpAdd(dxbc::Dest::R(volume_temp, 0b1000),
                     dxbc::Src::R(volume_temp, dxbc::Src::kWWWW), dxbc::Src::LF(1.0f));
          }
          if (is_stacked) {
            AddressTextureLayer(tfetch_index, volume_temp, size_and_is_3d_temp,
                                coord_and_sampler_temp);
          }
          a_.OpIf(false, is_all_signed_src);
          {
            if (bindless_resources_used_) {
              REX_ASSERT(srv_selection_temp != UINT32_MAX);
              if (cbuffer_index_descriptor_indices_ == kBindingIndexUnallocated) {
                cbuffer_index_descriptor_indices_ = cbuffer_count_++;
              }
              u32 texture_bindless_descriptor_index =
                  texture_binding_unsigned.bindless_descriptor_index;
              a_.OpMov(dxbc::Dest::R(srv_selection_temp, 0b1000),
                       dxbc::Src::CB(cbuffer_index_descriptor_indices_,
                                     std::to_underlying(CbufferRegister::kDescriptorIndices),
                                     texture_bindless_descriptor_index >> 2)
                           .Select(texture_bindless_descriptor_index & 3));
            }
            if (grad_v_temp != UINT32_MAX) {
              REX_ASSERT(grad_component_count != 0);
              a_.OpSampleD(dxbc::Dest::R(layer_value_temp, used_result_nonzero_components),
                           dxbc::Src::R(coord_and_sampler_temp), 3, srv_unsigned, sampler,
                           dxbc::Src::R(grad_h_lod_temp), dxbc::Src::R(grad_v_temp),
                           srv_grad_component_count);
            } else {
              a_.OpSampleL(dxbc::Dest::R(layer_value_temp, used_result_nonzero_components),
                           dxbc::Src::R(coord_and_sampler_temp), 3, srv_unsigned, sampler, lod_src);
            }
          }
          a_.OpEndIf();
          a_.OpIf(true, is_any_signed_src);
          {
            u32 signed_temp = PushSystemTemp();
            if (bindless_resources_used_) {
              REX_ASSERT(srv_selection_temp != UINT32_MAX);
              if (cbuffer_index_descriptor_indices_ == kBindingIndexUnallocated) {
                cbuffer_index_descriptor_indices_ = cbuffer_count_++;
              }
              u32 texture_bindless_descriptor_index =
                  texture_binding_signed.bindless_descriptor_index;
              a_.OpMov(dxbc::Dest::R(srv_selection_temp, 0b1000),
                       dxbc::Src::CB(cbuffer_index_descriptor_indices_,
                                     std::to_underlying(CbufferRegister::kDescriptorIndices),
                                     texture_bindless_descriptor_index >> 2)
                           .Select(texture_bindless_descriptor_index & 3));
            }
            if (grad_v_temp != UINT32_MAX) {
              REX_ASSERT(grad_component_count != 0);
              a_.OpSampleD(dxbc::Dest::R(signed_temp, used_result_nonzero_components),
                           dxbc::Src::R(coord_and_sampler_temp), 3, srv_signed, sampler,
                           dxbc::Src::R(grad_h_lod_temp), dxbc::Src::R(grad_v_temp),
                           srv_grad_component_count);
            } else {
              a_.OpSampleL(dxbc::Dest::R(signed_temp, used_result_nonzero_components),
                           dxbc::Src::R(coord_and_sampler_temp), 3, srv_signed, sampler, lod_src);
            }
            a_.OpMovC(dxbc::Dest::R(layer_value_temp, used_result_nonzero_components),
                      dxbc::Src::R(is_signed_temp), dxbc::Src::R(signed_temp),
                      dxbc::Src::R(layer_value_temp));
            PopSystemTemp();
          }
          a_.OpEndIf();
          if (is_stacked) {
            a_.OpIf(true, dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kXXXX));
            {
              a_.OpLT(dxbc::Dest::R(layer_border_flags_temp, 0b0010),
                      dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f));
              a_.OpGE(dxbc::Dest::R(layer_border_flags_temp, 0b0100),
                      dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ),
                      dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ));
              a_.OpOr(dxbc::Dest::R(layer_border_flags_temp, 0b0010),
                      dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kYYYY),
                      dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kZZZZ));
              a_.OpIf(true, dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kYYYY));
              a_.OpMov(dxbc::Dest::R(layer_value_temp, used_result_nonzero_components),
                       LoadTextureLayerBorderColor(tfetch_index));
              a_.OpEndIf();
            }
            a_.OpEndIf();
          }
          if (layer) {
            REX_ASSERT(layer_value_temp != system_temp_result_);
            a_.OpAdd(dxbc::Dest::R(layer_value_temp, used_result_nonzero_components),
                     dxbc::Src::R(layer_value_temp), -dxbc::Src::R(system_temp_result_));
            a_.OpMAd(dxbc::Dest::R(system_temp_result_, used_result_nonzero_components),
                     dxbc::Src::R(layer_value_temp), layer_lerp_factor_src,
                     dxbc::Src::R(system_temp_result_));
            a_.OpEndIf();
            PopSystemTemp();
          }
        }
        if (is_stacked) {
          PopSystemTemp();
        }
      }
      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        a_.OpEndIf();
      }

      if (volume_temp != UINT32_MAX) {
        PopSystemTemp();
      }
      if (srv_selection_temp != UINT32_MAX) {
        PopSystemTemp();
      }
      PopSystemTemp();

      if (grad_v_temp != UINT32_MAX) {
        PopSystemTemp();
      }
      if (grad_h_lod_temp != UINT32_MAX) {
        PopSystemTemp();
      }
    }

    PopSystemTemp(has_face_offset ? 2 : 1);
    if (unnormalized_scale_temp != UINT32_MAX) {
      PopSystemTemp();
    }

    // Gamma is applied after filtering as host sampler filtering is outside translator control.
    if (instr.opcode == FetchOpcode::kTextureFetch) {
      REX_ASSERT(signs_temp != UINT32_MAX);
      for (u32 i = 0; i < 4; ++i) {
        if (!(used_result_nonzero_components & (1 << i))) {
          continue;
        }
        a_.OpSwitch(dxbc::Src::R(signs_temp).Select(i));
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kUnsignedBiased)));
        DecodeTextureUnsignedBiasedComponent(
            tfetch_index, i,
            instr.attributes.mag_filter == xenos::TextureFilter::kPoint &&
                instr.attributes.min_filter == xenos::TextureFilter::kPoint);
        a_.OpBreak();
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kGamma)));
        ConvertTextureGammaComponent(tfetch_index, i,
                                     instr.IsPointSamplingPossible(use_computed_lod));
        a_.OpBreak();
        a_.OpEndSwitch();
      }
      ConvertTextureFixedPoint(tfetch_index, instr.IsPointSamplingPossible(use_computed_lod),
                               used_result_nonzero_components);
    }
    if (signs_temp != UINT32_MAX) {
      PopSystemTemp();
    }
  }

  if (size_and_is_3d_temp != UINT32_MAX) {
    PopSystemTemp();
  }

  if (instr.opcode == FetchOpcode::kTextureFetch) {
    const u32 exp_adjust_temp = PushSystemTemp();
    dxbc::Dest exp_adjust_dest(dxbc::Dest::R(exp_adjust_temp, 0b0001));
    dxbc::Src exp_adjust_src(dxbc::Src::R(exp_adjust_temp, dxbc::Src::kXXXX));
    dxbc::Dest add_exponent_dest(dxbc::Dest::R(exp_adjust_temp, 0b0010));
    dxbc::Src add_exponent_src(dxbc::Src::R(exp_adjust_temp, dxbc::Src::kYYYY));
    a_.OpIBFE(exp_adjust_dest, dxbc::Src::LU(fetch::kTextureExponentBiasField.width),
              dxbc::Src::LU(fetch::kTextureExponentBiasField.offset),
              RequestTextureFetchConstantWord(tfetch_index, 3));
    // A multiplication by 1 would flush denormals and quiet signaling NaNs.
    a_.OpIf(true, exp_adjust_src);
    // The swizzle's constant 1 isn't biased.
    const u32 is_constant_temp = PushSystemTemp();
    dxbc::Src is_constant_src(dxbc::Src::R(is_constant_temp));
    a_.OpAnd(dxbc::Dest::R(is_constant_temp, used_result_nonzero_components),
             RequestTextureFetchConstantWord(tfetch_index, 3),
             dxbc::Src::LU(UINT32_C(1) << (fetch::kTextureSwizzleFields[0].offset + 2),
                           UINT32_C(1) << (fetch::kTextureSwizzleFields[1].offset + 2),
                           UINT32_C(1) << (fetch::kTextureSwizzleFields[2].offset + 2),
                           UINT32_C(1) << (fetch::kTextureSwizzleFields[3].offset + 2)));
    dxbc::Dest result_dest(dxbc::Dest::R(system_temp_result_, used_result_nonzero_components));
    dxbc::Src result_src(dxbc::Src::R(system_temp_result_));
    a_.OpAnd(add_exponent_dest, LoadTextureConversionBits(tfetch_index),
             dxbc::Src::LU(kTextureConversionAddExponentMask));
    a_.OpIEq(add_exponent_dest, add_exponent_src, dxbc::Src::LU(kTextureConversionAddExponentBit));
    a_.OpIf(true, add_exponent_src);
    {
      ALUCodeEmitter emitter(*this, used_result_nonzero_components);
      a_.OpMovC(result_dest, is_constant_src, result_src,
                fetch::EmitTextureExponentBias(emitter, result_src, exp_adjust_src));
    }
    a_.OpElse();
    {
      a_.OpIMAd(exp_adjust_dest, exp_adjust_src, dxbc::Src::LI(static_cast<i32>(1) << 23),
                dxbc::Src::LF(1.0f));
      const u32 component_scale_temp = PushSystemTemp();
      a_.OpMovC(dxbc::Dest::R(component_scale_temp, used_result_nonzero_components),
                is_constant_src, dxbc::Src::LF(1.0f), exp_adjust_src);
      a_.OpMul(result_dest, result_src, dxbc::Src::R(component_scale_temp));
      PopSystemTemp();
    }
    a_.OpEndIf();
    a_.OpEndIf();
    PopSystemTemp(2);
  }

  u32 used_result_zero_components = used_result_components & ~used_result_nonzero_components;
  if (used_result_zero_components) {
    a_.OpMov(dxbc::Dest::R(system_temp_result_, used_result_zero_components), dxbc::Src::LF(0.0f));
  }
  StoreResult(instr.result, dxbc::Src::R(system_temp_result_));
}

dxbc::Src DXBCShaderTranslator::LoadTextureConversionBits(u32 tfetch_index) {
  MarkSystemConstantUsed(SystemConstants::Index::kTextureConversionBits);
  return GetSystemConstantSrc(
      offsetof(SystemConstants, texture_conversion_bits) + sizeof(u32) * tfetch_index,
      dxbc::Src::kXXXX);
}

dxbc::Src DXBCShaderTranslator::LoadTextureLayerBorderColor(u32 tfetch_index) {
  MarkSystemConstantUsed(SystemConstants::Index::kTextureLayerBorderColors);
  return GetSystemConstantSrc(
      offsetof(SystemConstants, texture_layer_border_colors) + sizeof(f32) * 4 * tfetch_index,
      dxbc::Src::kXYZW);
}

void DXBCShaderTranslator::DecodeTextureUnsignedBiasedComponent(u32 tfetch_index, u32 component,
                                                                bool point_sampled) {
  dxbc::Dest value_dest(dxbc::Dest::R(system_temp_result_, 1 << component));
  dxbc::Src value_src(dxbc::Src::R(system_temp_result_).Select(component));
  const u32 biased_temp = PushSystemTemp();
  dxbc::Src width_minus_1_src(dxbc::Src::R(biased_temp, dxbc::Src::kXXXX));
  dxbc::Src half_src(dxbc::Src::R(biased_temp, dxbc::Src::kYYYY));
  dxbc::Src scale_src(dxbc::Src::R(biased_temp, dxbc::Src::kZZZZ));
  dxbc::Src condition_src(dxbc::Src::R(biased_temp, dxbc::Src::kWWWW));
  a_.OpUBFE(dxbc::Dest::R(biased_temp, 0b0001), dxbc::Src::LU(kTextureConversionFieldBits),
            dxbc::Src::LU(kTextureConversionFieldBits * component),
            LoadTextureConversionBits(tfetch_index));
  a_.OpIf(true, width_minus_1_src);
  {
    a_.OpIShL(dxbc::Dest::R(biased_temp, 0b0010), dxbc::Src::LU(1), width_minus_1_src);
    a_.OpUToF(dxbc::Dest::R(biased_temp, 0b0010), half_src);
    a_.OpMAd(dxbc::Dest::R(biased_temp, 0b0100), half_src, dxbc::Src::LF(2.0f),
             dxbc::Src::LF(-1.0f));
    a_.OpMul(value_dest, value_src, scale_src);
    // A point sampled fetch reads one texel, rounded to the stored value. A filtered sample keeps
    // the value between texels.
    if (point_sampled) {
      a_.OpRoundNE(value_dest, value_src);
    }
    a_.OpAdd(value_dest, value_src, -half_src);
    a_.OpAdd(dxbc::Dest::R(biased_temp, 0b0100), half_src, dxbc::Src::LF(-1.0f));
    a_.OpDiv(value_dest, value_src, scale_src);
    // A normalized num_format clamps to -1 and rounds 8 bit components half up to a multiple of
    // 2^-14.
    a_.OpAnd(dxbc::Dest::R(biased_temp, 0b1000), LoadTextureConversionBits(tfetch_index),
             dxbc::Src::LU(kTextureConversionFractionBit));
    a_.OpIf(true, condition_src);
    {
      a_.OpMax(value_dest, value_src, dxbc::Src::LF(-1.0f));
      a_.OpIEq(dxbc::Dest::R(biased_temp, 0b1000), width_minus_1_src, dxbc::Src::LU(7));
      a_.OpIf(true, condition_src);
      {
        a_.OpMul(value_dest, value_src, dxbc::Src::LF(16384.0f));
        a_.OpAdd(value_dest, value_src, dxbc::Src::LF(0.5f));
        a_.OpRoundNI(value_dest, value_src);
        a_.OpMul(value_dest, value_src, dxbc::Src::LF(1.0f / 16384.0f));
      }
      a_.OpEndIf();
    }
    a_.OpEndIf();
  }
  a_.OpElse();
  // 1 bit.
  a_.OpMAd(value_dest, value_src, dxbc::Src::LF(2.0f), dxbc::Src::LF(-1.0f));
  a_.OpEndIf();
  PopSystemTemp();
}

void DXBCShaderTranslator::ConvertTextureGammaComponent(u32 tfetch_index, u32 component,
                                                        bool point_sampling_possible) {
  dxbc::Dest value_dest(dxbc::Dest::R(system_temp_result_, 1 << component));
  dxbc::Src value_src(dxbc::Src::R(system_temp_result_).Select(component));
  const u32 piece_temp = PushSystemTemp();
  dxbc::Src piece_src(dxbc::Src::R(piece_temp, dxbc::Src::kXXXX));
  dxbc::Src scale_src(dxbc::Src::R(piece_temp, dxbc::Src::kYYYY));
  dxbc::Src offset_src(dxbc::Src::R(piece_temp, dxbc::Src::kZZZZ));
  dxbc::Src condition_src(dxbc::Src::R(piece_temp, dxbc::Src::kWWWW));
  dxbc::Dest scale_offset_dest(dxbc::Dest::R(piece_temp, 0b0110));
  dxbc::Dest condition_dest(dxbc::Dest::R(piece_temp, 0b1000));
  a_.OpMul(value_dest, value_src, dxbc::Src::LF(255.0f));
  a_.OpAdd(dxbc::Dest::R(piece_temp, 0b0001), value_src, dxbc::Src::LF(1.0f / 256.0f));
  a_.OpGE(condition_dest, piece_src, dxbc::Src::LF(64.0f));
  a_.OpMovC(scale_offset_dest, condition_src, dxbc::Src::LF(0.0f, 0.5f, -16.0f, 0.0f),
            dxbc::Src::LF(0.0f, 0.25f, 0.0f, 0.0f));
  a_.OpGE(condition_dest, piece_src, dxbc::Src::LF(96.0f));
  a_.OpMovC(scale_offset_dest, condition_src, dxbc::Src::LF(0.0f, 1.0f, -64.0f, 0.0f),
            dxbc::Src::R(piece_temp));
  a_.OpGE(condition_dest, piece_src, dxbc::Src::LF(192.0f));
  a_.OpMovC(scale_offset_dest, condition_src, dxbc::Src::LF(0.0f, 2.0f, -255.0f, 0.0f),
            dxbc::Src::R(piece_temp));
  a_.OpMAd(value_dest, value_src, scale_src, offset_src);
  if (point_sampling_possible) {
    a_.OpAnd(condition_dest, LoadTextureConversionBits(tfetch_index),
             dxbc::Src::LU(kTextureConversionPointSampledBit));
    a_.OpIf(true, condition_src);
    a_.OpAdd(value_dest, value_src, dxbc::Src::LF(0.5f + 1.0f / 256.0f));
    a_.OpRoundNI(value_dest, value_src);
    a_.OpEndIf();
  }
  a_.OpDiv(value_dest, value_src, dxbc::Src::LF(255.0f));
  PopSystemTemp();
}

void DXBCShaderTranslator::ConvertTextureFixedPoint(u32 tfetch_index, bool point_sampling_possible,
                                                    u32 result_components) {
  const dxbc::Src packed(LoadTextureConversionBits(tfetch_index));
  dxbc::Dest result_dest(dxbc::Dest::R(system_temp_result_, result_components));
  dxbc::Src result_src(dxbc::Src::R(system_temp_result_));
  const u32 field_temp = PushSystemTemp();
  dxbc::Dest field_dest(dxbc::Dest::R(field_temp, result_components));
  dxbc::Src field_src(dxbc::Src::R(field_temp));
  const u32 scale_temp = PushSystemTemp();
  dxbc::Dest scale_dest(dxbc::Dest::R(scale_temp, result_components));
  dxbc::Src scale_src(dxbc::Src::R(scale_temp));
  // The bits of 1, for powers of 2 by adding to the exponent.
  const dxbc::Src bits_1(dxbc::Src::LU(0x3F800000));
  const auto if_any_bits = [&](u32 mask) {
    a_.OpAnd(dxbc::Dest::R(scale_temp, 0b0001), packed, dxbc::Src::LU(mask));
    a_.OpIf(true, dxbc::Src::R(scale_temp, dxbc::Src::kXXXX));
  };

  const auto load_fields = [&]() {
    a_.OpUBFE(field_dest, dxbc::Src::LU(kTextureConversionFieldBits),
              dxbc::Src::LU(0, kTextureConversionFieldBits, 2 * kTextureConversionFieldBits,
                            3 * kTextureConversionFieldBits),
              packed);
  };
  const auto clamp_fraction = [&]() { a_.OpMax(result_dest, result_src, dxbc::Src::LF(-1.0f)); };
  const auto convert_integer = [&]() {
    // As ConvertTextureInteger.
    const u32 wide_temp = PushSystemTemp();
    dxbc::Dest wide_dest(dxbc::Dest::R(wide_temp, result_components));
    dxbc::Src wide_src(dxbc::Src::R(wide_temp));
    const u32 offset_temp = PushSystemTemp();
    dxbc::Dest offset_dest(dxbc::Dest::R(offset_temp, result_components));
    dxbc::Src offset_src(dxbc::Src::R(offset_temp));
    a_.OpUGE(wide_dest, field_src, dxbc::Src::LU(kTextureConversionWideField));
    a_.OpIShL(scale_dest, field_src, dxbc::Src::LU(23));
    a_.OpIAdd(scale_dest, scale_src, bits_1);
    a_.OpAdd(offset_dest, scale_src, dxbc::Src::LF(-1.0f));
    a_.OpMovC(scale_dest, wide_src, scale_src, offset_src);
    a_.OpMin(offset_dest, scale_src, dxbc::Src::LF(0.5f));
    a_.OpAdd(offset_dest, offset_src, dxbc::Src::LF(-0.5f));
    a_.OpMax(scale_dest, scale_src, dxbc::Src::LF(0.5f));
    a_.OpMul(result_dest, result_src, scale_src);
    a_.OpAdd(result_dest, result_src, offset_src);
    if (point_sampling_possible) {
      // A single texel is an integer, which hosts may not decode exactly.
      a_.OpAnd(dxbc::Dest::R(offset_temp, 0b0001), packed,
               dxbc::Src::LU(kTextureConversionPointSampledBit));
      a_.OpIf(true, dxbc::Src::R(offset_temp, dxbc::Src::kXXXX));
      a_.OpRoundZ(offset_dest, result_src);
      a_.OpRoundNE(result_dest, result_src);
      a_.OpMovC(result_dest, wide_src, offset_src, result_src);
      a_.OpEndIf();
    }
    // The float below, for the highest integer.
    a_.OpIAdd(offset_dest, scale_src, dxbc::Src::LI(-1));
    a_.OpRoundZ(offset_dest, offset_src);
    a_.OpMovC(scale_dest, wide_src, offset_src, scale_src);
    a_.OpMin(result_dest, result_src, scale_src);
    // Components that the cache read as unsigned. Uniform, so branching.
    if_any_bits(kTextureConversionComponentFlagMask);
    if_any_bits(kTextureConversionLoadedGammaBit);
    {
      const dxbc::Src flags_src(dxbc::Src::LU(
          kTextureConversionLoadedGammaBit | (UINT32_C(1) << kTextureConversionComponentFlagShift),
          kTextureConversionLoadedGammaBit |
              (UINT32_C(1) << (kTextureConversionComponentFlagShift + 1)),
          kTextureConversionLoadedGammaBit |
              (UINT32_C(1) << (kTextureConversionComponentFlagShift + 2)),
          kTextureConversionLoadedGammaBit |
              (UINT32_C(1) << (kTextureConversionComponentFlagShift + 3))));
      a_.OpAnd(scale_dest, packed, flags_src);
      a_.OpIEq(offset_dest, scale_src, flags_src);
      // 2^(8 - field).
      a_.OpIAdd(scale_dest, dxbc::Src::LU(8), -field_src);
      a_.OpIShL(scale_dest, scale_src, dxbc::Src::LU(23));
      a_.OpIAdd(scale_dest, scale_src, bits_1);
      a_.OpMovC(scale_dest, offset_src, scale_src, dxbc::Src::LF(1.0f));
      a_.OpMul(result_dest, result_src, scale_src);
    }
    a_.OpElse();
    {
      // 2^field is subtracted from the flagged components of at least 2^(field - 1).
      a_.OpAnd(offset_dest, packed,
               dxbc::Src::LU(UINT32_C(1) << kTextureConversionComponentFlagShift,
                             UINT32_C(1) << (kTextureConversionComponentFlagShift + 1),
                             UINT32_C(1) << (kTextureConversionComponentFlagShift + 2),
                             UINT32_C(1) << (kTextureConversionComponentFlagShift + 3)));
      a_.OpIShL(scale_dest, field_src, dxbc::Src::LU(23));
      a_.OpIAdd(scale_dest, scale_src, bits_1);
      a_.OpMul(wide_dest, scale_src, dxbc::Src::LF(0.5f));
      a_.OpGE(wide_dest, result_src, wide_src);
      a_.OpAnd(wide_dest, wide_src, offset_src);
      a_.OpMovC(scale_dest, wide_src, scale_src, dxbc::Src::LF(0.0f));
      a_.OpAdd(result_dest, result_src, -scale_src);
    }
    a_.OpEndIf();
    a_.OpEndIf();
    PopSystemTemp(2);
  };

  // Uniform, so branching.
  if (options_.texture_fetch == MathAccuracy::kExact) {
    if_any_bits(kTextureConversionPointSampledBit - 1);
    load_fields();
    if_any_bits(kTextureConversionFractionBit);
    // As ConvertTextureFraction.
    const auto load_min_field = [&]() {
      a_.OpUShR(dxbc::Dest::R(scale_temp, 0b0001), packed,
                dxbc::Src::LU(kTextureConversionMinFieldShift));
    };
    const dxbc::Src min_field_src(dxbc::Src::R(scale_temp, dxbc::Src::kXXXX));
    if (point_sampling_possible) {
      // A snap with a least field of up to kTextureConversionFilteredMinField rounds the stored
      // value s of the field k as s / (2^k - 1) on the grid of 2^-2k, with no divide.
      a_.OpAnd(dxbc::Dest::R(scale_temp, 0b0001), packed,
               dxbc::Src::LU(kTextureConversionSnapBit | kTextureConversionHighMinFieldMask));
      a_.OpIEq(dxbc::Dest::R(scale_temp, 0b0001), min_field_src,
               dxbc::Src::LU(kTextureConversionSnapBit));
      a_.OpIf(true, min_field_src);
      load_min_field();
      a_.OpUMax(dxbc::Dest::R(scale_temp, 0b0001), min_field_src, dxbc::Src::LU(1));
      // k.
      a_.OpUMax(field_dest, field_src, min_field_src);
      a_.OpIShL(field_dest, field_src, dxbc::Src::LU(23));
      // 2^k - 1, then the stored value s.
      a_.OpIAdd(scale_dest, field_src, bits_1);
      a_.OpAdd(scale_dest, scale_src, dxbc::Src::LF(-1.0f));
      a_.OpMul(result_dest, result_src, scale_src);
      a_.OpRoundNE(result_dest, result_src);
      // s + c, with c = trunc(s * 2^(1-k)).
      a_.OpIAdd(scale_dest, dxbc::Src::LU(0x40000000), -field_src);
      a_.OpMul(scale_dest, result_src, scale_src);
      a_.OpRoundZ(scale_dest, scale_src);
      a_.OpAdd(scale_dest, scale_src, result_src);
      // ((s + c) * 2^-k + s) * 2^-k.
      a_.OpIAdd(field_dest, bits_1, -field_src);
      a_.OpMAd(scale_dest, scale_src, field_src, result_src);
      a_.OpMul(result_dest, scale_src, field_src);
      a_.OpElse();
      if_any_bits(kTextureConversionSnapBit);
      load_min_field();
      a_.OpUMin(dxbc::Dest::R(scale_temp, 0b0001), min_field_src,
                dxbc::Src::LU(kTextureConversionFilteredMinField));
      a_.OpUMax(scale_dest, field_src, min_field_src);
      a_.OpIShL(scale_dest, scale_src, dxbc::Src::LU(23));
      a_.OpIAdd(scale_dest, scale_src, bits_1);
      a_.OpAdd(scale_dest, scale_src, dxbc::Src::LF(-1.0f));
      a_.OpMax(scale_dest, scale_src, dxbc::Src::LF(1.0f));
      a_.OpMul(result_dest, result_src, scale_src);
      a_.OpRoundNE(result_dest, result_src);
      a_.OpDiv(result_dest, result_src, scale_src);
      a_.OpEndIf();
    }
    load_min_field();
    if (!point_sampling_possible) {
      a_.OpUMax(dxbc::Dest::R(scale_temp, 0b0001), min_field_src,
                dxbc::Src::LU(kTextureConversionFilteredMinField));
    }
    a_.OpUMax(field_dest, field_src, min_field_src);
    a_.OpIShL(field_dest, field_src, dxbc::Src::LU(24));
    a_.OpIAdd(scale_dest, field_src, bits_1);
    a_.OpMul(result_dest, result_src, scale_src);
    a_.OpRoundNE(result_dest, result_src);
    a_.OpIAdd(scale_dest, bits_1, -field_src);
    a_.OpMul(result_dest, result_src, scale_src);
    if (point_sampling_possible) {
      a_.OpEndIf();
    }
    clamp_fraction();
    a_.OpElse();
    convert_integer();
    a_.OpEndIf();
    a_.OpEndIf();
  } else {
    if_any_bits(kTextureConversionFractionBit);
    clamp_fraction();
    a_.OpElse();
    if_any_bits(kTextureConversionPointSampledBit - 1);
    load_fields();
    convert_integer();
    a_.OpEndIf();
    a_.OpEndIf();
  }
  PopSystemTemp(2);
}

void DXBCShaderTranslator::TextureFetchLOD(const ParsedTextureFetchInstruction& instr,
                                           const dxbc::Dest& lod_dest, const dxbc::Src& lod_src) {
  // The LOD bias of the fetch constant, in bits 12:21 of word 4, is stored multiplied by 32.
  a_.OpIBFE(lod_dest, dxbc::Src::LU(fetch::kTextureLODBiasField.width),
            dxbc::Src::LU(fetch::kTextureLODBiasField.offset),
            RequestTextureFetchConstantWord(instr.operands[1].storage_index, 4));
  a_.OpIToF(lod_dest, lod_src);
  // A vertex shader's computed LOD without register gradients is that of zero gradients, which the
  // register LOD doesn't bias.
  if (instr.attributes.use_register_lod &&
      !(instr.attributes.use_computed_lod && !TextureFetchUsesComputedLOD(instr))) {
    a_.OpMAd(lod_dest, lod_src, dxbc::Src::LF(1.0f / 32.0f),
             dxbc::Src::R(system_temp_grad_h_lod_, dxbc::Src::kWWWW));
    if (instr.attributes.lod_bias != 0.0f) {
      a_.OpAdd(lod_dest, lod_src, dxbc::Src::LF(instr.attributes.lod_bias));
    }
  } else if (instr.attributes.lod_bias != 0.0f) {
    a_.OpMAd(lod_dest, lod_src, dxbc::Src::LF(1.0f / 32.0f),
             dxbc::Src::LF(instr.attributes.lod_bias));
  } else {
    a_.OpMul(lod_dest, lod_src, dxbc::Src::LF(1.0f / 32.0f));
  }
}

u32 DXBCShaderTranslator::GetBindlessTextureSRVIndex(xenos::FetchOpDimension dimension) {
  u32& srv_index = dimension == xenos::FetchOpDimension::k3DOrStacked
                       ? srv_index_bindless_textures_3d_
                       : srv_index_bindless_textures_2d_;
  if (srv_index == kBindingIndexUnallocated) {
    srv_index = srv_count_++;
  }
  return srv_index;
}

void DXBCShaderTranslator::LoadOffsetFaceCoordinate(const ParsedTextureFetchInstruction& instr,
                                                    const dxbc::Src& coord, f32 offset_x,
                                                    f32 offset_y, u32 scaled_axes, u32 size_temp,
                                                    u32 size_axes, bool coordinate_snap,
                                                    u32 face_temp) {
  dxbc::Dest face_dest(dxbc::Dest::R(face_temp, 0b0011));
  dxbc::Src face_src(dxbc::Src::R(face_temp));
  if (instr.attributes.unnormalized_coordinates) {
    a_.OpDiv(face_dest, coord, dxbc::Src::R(size_temp));
  } else {
    a_.OpMov(face_dest, coord);
  }
  a_.OpAdd(face_dest, face_src, dxbc::Src::LF(-1.0f));
  if (coordinate_snap) {
    // NaN takes the limit of its sign, as in SnapTextureCoordinates.
    a_.OpAnd(dxbc::Dest::R(face_temp, 0b1100), dxbc::Src::R(face_temp, 0b01000000),
             dxbc::Src::LU(UINT32_C(0x80000000)));
    a_.OpMin(face_dest, face_src.Abs(), dxbc::Src::LF(kTextureCoordinateMax));
    a_.OpOr(face_dest, face_src, dxbc::Src::R(face_temp, 0b11101110));
  }
  a_.OpMov(face_dest, face_src, true);
  // The offset over the size, in ZW. An axis without a size has no offset.
  dxbc::Dest offset_dest(dxbc::Dest::R(face_temp, size_axes << 2));
  dxbc::Src size_src(dxbc::Src::R(size_temp, 0b01000000));
  const dxbc::Src offset_src(dxbc::Src::LF(0.0f, 0.0f, offset_x, offset_y));
  if (scaled_axes & 0b011) {
    a_.OpAnd(
        dxbc::Dest::R(face_temp, 0b0100),
        LoadSystemConstant(SystemConstants::Index::kTexturesResolutionScaled,
                           offsetof(SystemConstants, textures_resolution_scaled), dxbc::Src::kXXXX),
        dxbc::Src::LU(UINT32_C(1) << instr.operands[1].storage_index));
    a_.OpIf(true, dxbc::Src::R(face_temp, dxbc::Src::kZZZZ));
    const f32 scale_x = (scaled_axes & 0b001) ? static_cast<f32>(draw_resolution_scale_x_) : 1.0f;
    const f32 scale_y = (scaled_axes & 0b010) ? static_cast<f32>(draw_resolution_scale_y_) : 1.0f;
    a_.OpDiv(offset_dest, dxbc::Src::LF(0.0f, 0.0f, offset_x / scale_x, offset_y / scale_y),
             size_src);
    a_.OpElse();
    a_.OpDiv(offset_dest, offset_src, size_src);
    a_.OpEndIf();
  } else {
    a_.OpDiv(offset_dest, offset_src, size_src);
  }
  if (size_axes != 0b0011) {
    a_.OpMov(dxbc::Dest::R(face_temp, (size_axes ^ 0b0011) << 2), dxbc::Src::LF(0.0f));
  }
  a_.OpAdd(face_dest, face_src, dxbc::Src::R(face_temp, 0b11101110));
}

void DXBCShaderTranslator::LoadTextureSize(xenos::FetchOpDimension dimension, u32 tfetch_index,
                                           u32 axes, u32 size_temp, const dxbc::Src& is_3d) {
  dxbc::Dest size_dest(dxbc::Dest::R(size_temp, axes));
  switch (dimension) {
    case xenos::FetchOpDimension::k1D:
      a_.OpUBFE(size_dest, dxbc::Src::LU(fetch::kTextureSize1DField.width),
                dxbc::Src::LU(fetch::kTextureSize1DField.offset),
                RequestTextureFetchConstantWord(tfetch_index, 2));
      break;
    case xenos::FetchOpDimension::k2D:
    case xenos::FetchOpDimension::kCube:
      a_.OpUBFE(size_dest,
                dxbc::Src::LU(fetch::kTextureSize2DFields[0].width,
                              fetch::kTextureSize2DFields[1].width, 0, 0),
                dxbc::Src::LU(fetch::kTextureSize2DFields[0].offset,
                              fetch::kTextureSize2DFields[1].offset, 0, 0),
                RequestTextureFetchConstantWord(tfetch_index, 2));
      break;
    case xenos::FetchOpDimension::k3DOrStacked:
      a_.OpIf(true, is_3d);
      a_.OpUBFE(
          size_dest,
          dxbc::Src::LU(fetch::kTextureSize3DFields[0].width, fetch::kTextureSize3DFields[1].width,
                        fetch::kTextureSize3DFields[2].width, 0),
          dxbc::Src::LU(fetch::kTextureSize3DFields[0].offset,
                        fetch::kTextureSize3DFields[1].offset,
                        fetch::kTextureSize3DFields[2].offset, 0),
          RequestTextureFetchConstantWord(tfetch_index, 2));
      a_.OpElse();
      a_.OpUBFE(
          size_dest,
          dxbc::Src::LU(fetch::kTextureSize2DFields[0].width, fetch::kTextureSize2DFields[1].width,
                        fetch::kTextureSize2DFields[2].width, 0),
          dxbc::Src::LU(fetch::kTextureSize2DFields[0].offset,
                        fetch::kTextureSize2DFields[1].offset,
                        fetch::kTextureSize2DFields[2].offset, 0),
          RequestTextureFetchConstantWord(tfetch_index, 2));
      a_.OpEndIf();
      break;
  }
  // Fetch constants store the size minus 1.
  a_.OpIAdd(size_dest, dxbc::Src::R(size_temp), dxbc::Src::LU(1));
}

void DXBCShaderTranslator::ApplyOffsetFaceCoordinate(const ParsedTextureFetchInstruction& instr,
                                                     u32 face_temp, u32 coord_temp) {
  dxbc::Dest coord_dest(dxbc::Dest::R(coord_temp, 0b0011));
  dxbc::Src coord_src(dxbc::Src::R(coord_temp));
  if (!instr.attributes.unnormalized_coordinates) {
    a_.OpMov(coord_dest, dxbc::Src::R(face_temp));
    return;
  }
  // An axis that counts texels is limited to the face after the offset.
  dxbc::Dest counts_dest(dxbc::Dest::R(face_temp, 0b1100));
  dxbc::Src counts_src(dxbc::Src::R(face_temp));
  a_.OpUBFE(counts_dest,
            dxbc::Src::LU(0, 0, fetch::kTextureClampModeFields[0].width,
                          fetch::kTextureClampModeFields[1].width),
            dxbc::Src::LU(0, 0, fetch::kTextureClampModeFields[0].offset,
                          fetch::kTextureClampModeFields[1].offset),
            RequestTextureFetchConstantWord(instr.operands[1].storage_index, 0));
  a_.OpUShR(counts_dest, dxbc::Src::LU(xenos::kUnnormalizedCoordinateClampModes), counts_src);
  a_.OpAnd(counts_dest, counts_src, dxbc::Src::LU(1));
  a_.OpMov(coord_dest, coord_src, true);
  a_.OpMovC(coord_dest, dxbc::Src::R(face_temp, 0b11101110), coord_src, dxbc::Src::R(face_temp));
}

void DXBCShaderTranslator::LoadUnnormalizedCoordinateScale(u32 tfetch_index, u32 axes,
                                                           u32 size_temp, u32 scale_temp) {
  dxbc::Dest scale_dest(dxbc::Dest::R(scale_temp, axes));
  dxbc::Src scale_src(dxbc::Src::R(scale_temp));
  // The clamp modes of the axes in bits 10:12, 13:15 and 16:18 of word 0.
  a_.OpUBFE(scale_dest, dxbc::Src::LU(fetch::kTextureClampModeFields[0].width),
            dxbc::Src::LU(fetch::kTextureClampModeFields[0].offset,
                          fetch::kTextureClampModeFields[1].offset,
                          fetch::kTextureClampModeFields[2].offset, 0),
            RequestTextureFetchConstantWord(tfetch_index, 0));
  a_.OpUShR(scale_dest, dxbc::Src::LU(xenos::kUnnormalizedCoordinateClampModes), scale_src);
  a_.OpAnd(scale_dest, scale_src, dxbc::Src::LU(1));
  a_.OpMovC(scale_dest, scale_src, dxbc::Src::LF(1.0f), dxbc::Src::R(size_temp));
}

void DXBCShaderTranslator::LoadTextureWeights(const ParsedTextureFetchInstruction& instr, u32 axes,
                                              u32 size_temp, u32 scaled_axes) {
  const u32 tfetch_index = instr.operands[1].storage_index;
  const bool is_unnormalized = instr.attributes.unnormalized_coordinates;
  bool coord_operand_temp_pushed = false;
  dxbc::Src coord_src = LoadOperand(instr.operands[0], axes, coord_operand_temp_pushed);
  dxbc::Src size_src(dxbc::Src::R(size_temp));
  const u32 field_temp = PushSystemTemp();
  dxbc::Src field_src(dxbc::Src::R(field_temp));
  a_.OpUBFE(dxbc::Dest::R(field_temp, axes), dxbc::Src::LU(fetch::kTextureClampModeFields[0].width),
            dxbc::Src::LU(fetch::kTextureClampModeFields[0].offset,
                          fetch::kTextureClampModeFields[1].offset,
                          fetch::kTextureClampModeFields[2].offset, 0),
            RequestTextureFetchConstantWord(tfetch_index, 0));

  u32 coord_temp = UINT32_MAX;
  if (scaled_axes) {
    if (is_unnormalized) {
      coord_temp = PushSystemTemp();
      a_.OpMov(dxbc::Dest::R(coord_temp, axes), coord_src);
      coord_src = dxbc::Src::R(coord_temp);
    }
    dxbc::Src is_scaled_src(dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
    a_.OpAnd(
        dxbc::Dest::R(system_temp_result_, 0b1000),
        LoadSystemConstant(SystemConstants::Index::kTexturesResolutionScaled,
                           offsetof(SystemConstants, textures_resolution_scaled), dxbc::Src::kXXXX),
        dxbc::Src::LU(UINT32_C(1) << tfetch_index));
    a_.OpIf(true, is_scaled_src);
    if (is_unnormalized) {
      // Coordinates in texels take the scale. The others take it from the size.
      const u32 scale_temp = PushSystemTemp();
      dxbc::Dest scale_dest(dxbc::Dest::R(scale_temp, scaled_axes));
      dxbc::Src scale_src(dxbc::Src::R(scale_temp));
      a_.OpUShR(scale_dest, dxbc::Src::LU(xenos::kUnnormalizedCoordinateClampModes), field_src);
      a_.OpAnd(scale_dest, scale_src, dxbc::Src::LU(1));
      a_.OpMovC(scale_dest, scale_src,
                dxbc::Src::LF(static_cast<f32>(draw_resolution_scale_x_),
                              static_cast<f32>(draw_resolution_scale_y_), 1.0f, 1.0f),
                dxbc::Src::LF(1.0f));
      a_.OpMul(dxbc::Dest::R(coord_temp, scaled_axes), coord_src, scale_src);
      PopSystemTemp();
    }
    a_.OpUMul(dxbc::Dest::Null(), dxbc::Dest::R(size_temp, scaled_axes), size_src,
              dxbc::Src::LU(draw_resolution_scale_x_, draw_resolution_scale_y_, 1, 1));
    a_.OpEndIf();
  }

  dxbc::Dest result_dest(dxbc::Dest::R(system_temp_result_, axes));
  dxbc::Src result_src(dxbc::Src::R(system_temp_result_));
  {
    ALUCodeEmitter emitter(*this, axes);
    fetch::TexelCoordinateCodeEmitter coordinates(emitter);
    const dxbc::Src bits = emitter.Bits(coord_src);
    const bool is_cube = instr.dimension == xenos::FetchOpDimension::kCube;
    auto coordinate = is_cube
                          ? coordinates.FaceCoordinate(bits, size_src, field_src, is_unnormalized)
                          : coordinates.Coordinate(bits, size_src, field_src, is_unnormalized);
    const std::array<u32, 3> offsets = instr.GetWeightOffsets(axes);
    if (offsets != std::array<u32, 3>{}) {
      coordinate =
          coordinates.AddOffset(coordinate, dxbc::Src::LU(offsets[0], offsets[1], offsets[2], 0));
    }
    // The coordinates of every cube map clamp to the face.
    const dxbc::Src weight_clamp_mode =
        is_cube ? dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kClampToHalfway)) : field_src;
    const dxbc::Src weight = coordinates.LinearWeight(coordinate, size_src, weight_clamp_mode);
    a_.OpUToF(result_dest, weight);
  }
  a_.OpMul(result_dest, result_src, dxbc::Src::LF(1.0f / 64.0f));

  // An axis with a point filter returns 0.
  u32 fetch_constant_filter_axes = 0;
  for (u32 axis = 0; axis < 3; ++axis) {
    if (instr.GetWeightFilter(axis) == xenos::TextureFilter::kUseFetchConst) {
      fetch_constant_filter_axes |= axes & (UINT32_C(1) << axis);
    }
  }
  if (fetch_constant_filter_axes) {
    if (fetch_constant_filter_axes & 0b011) {
      a_.OpUBFE(dxbc::Dest::R(field_temp, fetch_constant_filter_axes & 0b011),
                dxbc::Src::LU(fetch::kTextureFilterFields[0].width),
                dxbc::Src::LU(fetch::kTextureFilterFields[0].offset),
                RequestTextureFetchConstantWord(tfetch_index, 3));
    }
    if (fetch_constant_filter_axes & 0b100) {
      a_.OpUBFE(dxbc::Dest::R(field_temp, 0b100),
                dxbc::Src::LU(fetch::kTextureVolumeFilterFields[0].width),
                dxbc::Src::LU(fetch::kTextureVolumeFilterFields[0].offset),
                RequestTextureFetchConstantWord(tfetch_index, 4));
    }
    a_.OpIEq(dxbc::Dest::R(field_temp, fetch_constant_filter_axes), field_src,
             dxbc::Src::LU(std::to_underlying(xenos::TextureFilter::kLinear)));
    a_.OpAnd(dxbc::Dest::R(system_temp_result_, fetch_constant_filter_axes), result_src, field_src);
  }

  if (coord_temp != UINT32_MAX) {
    PopSystemTemp();
  }
  PopSystemTemp();
  if (coord_operand_temp_pushed) {
    PopSystemTemp();
  }
}

void DXBCShaderTranslator::LoadCubeFace(u32 coord_temp, u32 face_temp, u32 face_axes_temp,
                                        u32 direction_temp) {
  dxbc::Dest axis_dest(dxbc::Dest::R(face_temp, 0b1000));
  dxbc::Src axis_src(dxbc::Src::R(face_temp, dxbc::Src::kWWWW));
  dxbc::Dest sign_dest(dxbc::Dest::R(face_axes_temp, 0b1000));
  dxbc::Src sign_src(dxbc::Src::R(face_axes_temp, dxbc::Src::kWWWW));
  a_.OpMAd(dxbc::Dest::R(face_temp, 0b0011), dxbc::Src::R(coord_temp), dxbc::Src::LF(2.0f),
           dxbc::Src::LF(-1.0f));
  a_.OpMov(dxbc::Dest::R(face_temp, 0b0100), dxbc::Src::LF(1.0f));
  // +X, -X, +Y, -Y, +Z, -Z.
  a_.OpFToU(axis_dest, dxbc::Src::R(coord_temp, dxbc::Src::kZZZZ));
  a_.OpAnd(sign_dest, axis_src, dxbc::Src::LU(1));
  a_.OpMovC(sign_dest, sign_src, dxbc::Src::LF(-1.0f), dxbc::Src::LF(1.0f));
  a_.OpUShR(axis_dest, axis_src, dxbc::Src::LU(1));
  a_.OpSwitch(axis_src);
  for (u32 axis = 0; axis < 3; ++axis) {
    if (axis == 2) {
      a_.OpDefault();
    } else {
      a_.OpCase(dxbc::Src::LU(axis));
    }
    switch (axis) {
      case 0:
        a_.OpMov(dxbc::Dest::R(face_axes_temp, 0b0001), -sign_src);
        a_.OpMov(dxbc::Dest::R(face_axes_temp, 0b0010), dxbc::Src::LF(-1.0f));
        a_.OpMov(dxbc::Dest::R(face_axes_temp, 0b0100), sign_src);
        break;
      case 1:
        a_.OpMov(dxbc::Dest::R(face_axes_temp, 0b0001), dxbc::Src::LF(1.0f));
        a_.OpMov(dxbc::Dest::R(face_axes_temp, 0b0110), sign_src);
        break;
      default:
        a_.OpMov(dxbc::Dest::R(face_axes_temp, 0b0101), sign_src);
        a_.OpMov(dxbc::Dest::R(face_axes_temp, 0b0010), dxbc::Src::LF(-1.0f));
        break;
    }
    a_.OpMul(dxbc::Dest::R(direction_temp, 0b0111),
             dxbc::Src::R(face_temp, kCubeFaceAxisSwizzles[axis]),
             dxbc::Src::R(face_axes_temp, kCubeFaceAxisSwizzles[axis]));
    a_.OpBreak();
  }
  a_.OpEndSwitch();
}

void DXBCShaderTranslator::ProjectCubeGradients(u32 face_temp, u32 face_axes_temp, u32 grad_h_temp,
                                                u32 grad_v_temp) {
  const u32 grad_temps[] = {grad_h_temp, grad_v_temp};
  // S, T and the major axis.
  const u32 face_grad_temps[] = {PushSystemTemp(), PushSystemTemp()};
  a_.OpSwitch(dxbc::Src::R(face_temp, dxbc::Src::kWWWW));
  for (u32 axis = 0; axis < 3; ++axis) {
    if (axis == 2) {
      a_.OpDefault();
    } else {
      a_.OpCase(dxbc::Src::LU(axis));
    }
    for (u32 i = 0; i < 2; ++i) {
      a_.OpMul(dxbc::Dest::R(face_grad_temps[i], 0b0111),
               dxbc::Src::R(grad_temps[i], kCubeFaceAxisSwizzles[axis]),
               dxbc::Src::R(face_axes_temp));
    }
    a_.OpBreak();
  }
  a_.OpEndSwitch();
  // The derivative of the direction over its major axis, of coordinates spanning 2.
  for (u32 i = 0; i < 2; ++i) {
    dxbc::Dest grad_dest(dxbc::Dest::R(grad_temps[i], 0b0011));
    a_.OpMAd(grad_dest, -dxbc::Src::R(face_temp),
             dxbc::Src::R(face_grad_temps[i], dxbc::Src::kZZZZ), dxbc::Src::R(face_grad_temps[i]));
    a_.OpMul(grad_dest, dxbc::Src::R(grad_temps[i]), dxbc::Src::LF(0.5f));
  }
  PopSystemTemp(2);
}

void DXBCShaderTranslator::LoadVolumeFilter(const ParsedTextureFetchInstruction& instr,
                                            u32 size_and_is_3d_temp, u32 grad_h_temp,
                                            u32 grad_v_temp, const dxbc::Src& lod,
                                            u32 volume_temp) {
  dxbc::Dest lod_dest(dxbc::Dest::R(volume_temp, 0b0010));
  dxbc::Src lod_src(dxbc::Src::R(volume_temp, dxbc::Src::kYYYY));
  if (grad_v_temp != UINT32_MAX) {
    const u32 scale_temp = PushSystemTemp();
    const u32 texels_temp = PushSystemTemp();
    // Stacked texture layers have no mips.
    a_.OpMov(dxbc::Dest::R(scale_temp, 0b0011), dxbc::Src::R(size_and_is_3d_temp));
    a_.OpMovC(dxbc::Dest::R(scale_temp, 0b0100),
              dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
              dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f));
    for (u32 i = 0; i < 2; ++i) {
      a_.OpMul(dxbc::Dest::R(texels_temp, 0b0111), dxbc::Src::R(i ? grad_v_temp : grad_h_temp),
               dxbc::Src::R(scale_temp));
      a_.OpDP3(dxbc::Dest::R(volume_temp, 0b0001 << i), dxbc::Src::R(texels_temp),
               dxbc::Src::R(texels_temp));
    }
    a_.OpMax(lod_dest, dxbc::Src::R(volume_temp, dxbc::Src::kXXXX), lod_src);
    a_.OpLog(lod_dest, lod_src);
    a_.OpMul(lod_dest, lod_src, dxbc::Src::LF(0.5f));
    PopSystemTemp(2);
  } else {
    a_.OpMov(lod_dest, lod);
  }
  if (instr.IsVolumeFilterAlwaysPoint()) {
    return;
  }
  // VolMagFilter and VolMinFilter in bits 0 and 1 of word 4.
  dxbc::Dest is_linear_dest(dxbc::Dest::R(volume_temp, 0b0001));
  dxbc::Src is_minified_src(dxbc::Src::R(volume_temp, dxbc::Src::kXXXX));
  const auto filter_is_linear = [&](xenos::TextureFilter filter,
                                    const fetch::TextureFetchField& field, u32 component) {
    if (filter != xenos::TextureFilter::kUseFetchConst) {
      return dxbc::Src::LU(static_cast<u32>(filter == xenos::TextureFilter::kLinear));
    }
    a_.OpUBFE(dxbc::Dest::R(volume_temp, 1 << component), dxbc::Src::LU(field.width),
              dxbc::Src::LU(field.offset),
              RequestTextureFetchConstantWord(instr.operands[1].storage_index, 4));
    return dxbc::Src::R(volume_temp).Select(component);
  };
  const dxbc::Src min_filter_is_linear =
      filter_is_linear(instr.attributes.vol_min_filter, fetch::kTextureVolumeFilterFields[1], 2);
  const dxbc::Src mag_filter_is_linear =
      filter_is_linear(instr.attributes.vol_mag_filter, fetch::kTextureVolumeFilterFields[0], 3);
  a_.OpLT(is_linear_dest, dxbc::Src::LF(0.0f), lod_src);
  a_.OpMovC(is_linear_dest, is_minified_src, min_filter_is_linear, mag_filter_is_linear);
}

void DXBCShaderTranslator::SelectBaseMapLevel(const ParsedTextureFetchInstruction& instr,
                                              const dxbc::Dest& level_dest,
                                              const dxbc::Src& level_src) {
  const xenos::TextureFilter mip_filter = instr.attributes.mip_filter;
  if (mip_filter != xenos::TextureFilter::kBaseMap &&
      mip_filter != xenos::TextureFilter::kUseFetchConst) {
    return;
  }
  const u32 tfetch_index = instr.operands[1].storage_index;
  const u32 temp = PushSystemTemp();
  // The level that the sampler of the texture caches reads, in Y.
  a_.OpUBFE(dxbc::Dest::R(temp, 0b0001), dxbc::Src::LU(fetch::kTextureBasePageField.width),
            dxbc::Src::LU(fetch::kTextureBasePageField.offset),
            RequestTextureFetchConstantWord(tfetch_index, fetch::kTextureBasePageField.word));
  a_.OpUBFE(dxbc::Dest::R(temp, 0b0010), dxbc::Src::LU(fetch::kTextureMipLimitFields[0].width),
            dxbc::Src::LU(fetch::kTextureMipLimitFields[0].offset),
            RequestTextureFetchConstantWord(tfetch_index, fetch::kTextureMipLimitFields[0].word));
  a_.OpUMax(dxbc::Dest::R(temp, 0b0010), dxbc::Src::R(temp, dxbc::Src::kYYYY), dxbc::Src::LU(1));
  a_.OpMovC(dxbc::Dest::R(temp, 0b0010), dxbc::Src::R(temp, dxbc::Src::kXXXX), dxbc::Src::LU(0),
            dxbc::Src::R(temp, dxbc::Src::kYYYY));
  if (mip_filter == xenos::TextureFilter::kBaseMap) {
    a_.OpMov(level_dest, dxbc::Src::R(temp, dxbc::Src::kYYYY));
  } else {
    a_.OpUBFE(dxbc::Dest::R(temp, 0b0001), dxbc::Src::LU(fetch::kTextureFilterFields[2].width),
              dxbc::Src::LU(fetch::kTextureFilterFields[2].offset),
              RequestTextureFetchConstantWord(tfetch_index, fetch::kTextureFilterFields[2].word));
    a_.OpIEq(dxbc::Dest::R(temp, 0b0001), dxbc::Src::R(temp, dxbc::Src::kXXXX),
             dxbc::Src::LU(std::to_underlying(xenos::TextureFilter::kBaseMap)));
    a_.OpMovC(level_dest, dxbc::Src::R(temp, dxbc::Src::kXXXX),
              dxbc::Src::R(temp, dxbc::Src::kYYYY), level_src);
  }
  PopSystemTemp();
}

void DXBCShaderTranslator::SnapVolumeSlice(const ParsedTextureFetchInstruction& instr,
                                           u32 coord_temp, u32 size_and_is_3d_temp,
                                           u32 volume_temp) {
  const u32 tfetch_index = instr.operands[1].storage_index;
  const u32 level_temp = PushSystemTemp();
  dxbc::Src min_level_src(dxbc::Src::R(level_temp, dxbc::Src::kXXXX));
  dxbc::Dest max_level_dest(dxbc::Dest::R(level_temp, 0b0010));
  dxbc::Src max_level_src(dxbc::Src::R(level_temp, dxbc::Src::kYYYY));
  dxbc::Dest level_dest(dxbc::Dest::R(level_temp, 0b0100));
  dxbc::Src level_src(dxbc::Src::R(level_temp, dxbc::Src::kZZZZ));
  dxbc::Dest depth_dest(dxbc::Dest::R(level_temp, 0b1000));
  dxbc::Src depth_src(dxbc::Src::R(level_temp, dxbc::Src::kWWWW));
  if (instr.attributes.mip_filter != xenos::TextureFilter::kBaseMap) {
    // The nearest of the levels in bits 2:5 to 6:9 of word 4.
    a_.OpUBFE(dxbc::Dest::R(level_temp, 0b0011),
              dxbc::Src::LU(fetch::kTextureMipLimitFields[0].width),
              dxbc::Src::LU(fetch::kTextureMipLimitFields[0].offset,
                            fetch::kTextureMipLimitFields[1].offset, 0, 0),
              RequestTextureFetchConstantWord(tfetch_index, 4));
    a_.OpUToF(dxbc::Dest::R(level_temp, 0b0011), dxbc::Src::R(level_temp));
    a_.OpMax(max_level_dest, max_level_src, min_level_src);
    a_.OpMax(level_dest, dxbc::Src::R(volume_temp, dxbc::Src::kYYYY), min_level_src);
    a_.OpMin(level_dest, level_src, max_level_src);
    a_.OpAdd(level_dest, level_src, dxbc::Src::LF(0.5f));
    a_.OpRoundNI(level_dest, level_src);
  }
  if (instr.attributes.mip_filter == xenos::TextureFilter::kBaseMap ||
      instr.attributes.mip_filter == xenos::TextureFilter::kUseFetchConst) {
    a_.OpFToU(level_dest, level_src);
    SelectBaseMapLevel(instr, level_dest, level_src);
    a_.OpUToF(level_dest, level_src);
  }
  a_.OpExp(depth_dest, -level_src);
  a_.OpMul(depth_dest, depth_src, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ));
  a_.OpRoundNI(depth_dest, depth_src);
  a_.OpMax(depth_dest, depth_src, dxbc::Src::LF(1.0f));
  // The host filters the depth like the other axes, so the center of the slice.
  dxbc::Dest coord_dest(dxbc::Dest::R(coord_temp, 0b0100));
  dxbc::Src coord_src(dxbc::Src::R(coord_temp, dxbc::Src::kZZZZ));
  a_.OpMul(level_dest, coord_src, depth_src);
  a_.OpRoundNI(level_dest, level_src);
  a_.OpAdd(level_dest, level_src, dxbc::Src::LF(0.5f));
  a_.OpDiv(level_dest, level_src, depth_src);
  if (instr.IsVolumeFilterAlwaysPoint()) {
    a_.OpMov(coord_dest, level_src);
  } else {
    a_.OpMovC(coord_dest, dxbc::Src::R(volume_temp, dxbc::Src::kXXXX), coord_src, level_src);
  }
  PopSystemTemp();
}

void DXBCShaderTranslator::AddressTextureLayer(u32 tfetch_index, u32 volume_temp,
                                               u32 size_and_is_3d_temp, u32 coord_temp) {
  const u32 scratch_temp = PushSystemTemp();
  dxbc::Dest scratch_dest(dxbc::Dest::R(scratch_temp, 0b0001));
  dxbc::Src scratch_src(dxbc::Src::R(scratch_temp, dxbc::Src::kXXXX));
  dxbc::Dest period_dest(dxbc::Dest::R(scratch_temp, 0b0010));
  dxbc::Src period_src(dxbc::Src::R(scratch_temp, dxbc::Src::kYYYY));
  dxbc::Dest coord_dest(dxbc::Dest::R(coord_temp, 0b0100));
  dxbc::Src coord_src(dxbc::Src::R(coord_temp, dxbc::Src::kZZZZ));
  dxbc::Src layer_src(dxbc::Src::R(volume_temp, dxbc::Src::kWWWW));
  dxbc::Src layer_count_src(dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ));
  const auto modulo = [&](const dxbc::Src& divisor) {
    a_.OpDiv(scratch_dest, layer_src, divisor);
    a_.OpRoundNI(scratch_dest, scratch_src);
    a_.OpMAd(coord_dest, -scratch_src, divisor, layer_src);
  };
  // The clamp mode of Z in bits 16:18 of word 0. The host clamps to the edge.
  a_.OpUBFE(scratch_dest, dxbc::Src::LU(fetch::kTextureClampModeFields[2].width),
            dxbc::Src::LU(fetch::kTextureClampModeFields[2].offset),
            RequestTextureFetchConstantWord(tfetch_index, 0));
  a_.OpSwitch(scratch_src);
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kRepeat)));
  modulo(layer_count_src);
  a_.OpBreak();
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kMirroredRepeat)));
  a_.OpMul(period_dest, layer_count_src, dxbc::Src::LF(2.0f));
  modulo(period_src);
  a_.OpAdd(scratch_dest, period_src, dxbc::Src::LF(-1.0f));
  a_.OpAdd(scratch_dest, scratch_src, -coord_src);
  a_.OpMin(coord_dest, coord_src, scratch_src);
  a_.OpBreak();
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kMirrorClampToEdge)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kMirrorClampToHalfway)));
  a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::ClampMode::kMirrorClampToBorder)));
  a_.OpAdd(scratch_dest, -layer_src, dxbc::Src::LF(-1.0f));
  a_.OpMax(coord_dest, layer_src, scratch_src);
  a_.OpBreak();
  a_.OpDefault();
  a_.OpMov(coord_dest, layer_src);
  a_.OpBreak();
  a_.OpEndSwitch();
  PopSystemTemp();
}

void DXBCShaderTranslator::SnapTextureCoordinates(const ParsedTextureFetchInstruction& instr,
                                                  u32 coord_temp, u32 size_and_is_3d_temp) {
  const u32 tfetch_index = instr.operands[1].storage_index;
  const bool may_be_stacked = instr.dimension == xenos::FetchOpDimension::k3DOrStacked;
  // The third coordinate of a cube map is the face.
  const u32 axes = instr.dimension == xenos::FetchOpDimension::k1D ? 0b0001
                   : may_be_stacked                                ? 0b0111
                                                                   : 0b0011;
  dxbc::Src is_3d_src(dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
  const u32 size_host_temp = PushSystemTemp();
  const u32 texels_temp = PushSystemTemp();
  const u32 scratch_temp = PushSystemTemp();
  dxbc::Dest size_host_dest(dxbc::Dest::R(size_host_temp, axes));
  dxbc::Src size_host_src(dxbc::Src::R(size_host_temp));
  dxbc::Dest texels_dest(dxbc::Dest::R(texels_temp, axes));
  dxbc::Src texels_src(dxbc::Src::R(texels_temp));
  dxbc::Dest scratch_dest(dxbc::Dest::R(scratch_temp, axes));
  dxbc::Src scratch_src(dxbc::Src::R(scratch_temp));
  // The host texels of the axes.
  a_.OpMov(size_host_dest, dxbc::Src::R(size_and_is_3d_temp));
  if (instr.dimension != xenos::FetchOpDimension::k1D &&
      (draw_resolution_scale_x_ > 1 || draw_resolution_scale_y_ > 1)) {
    a_.OpAnd(
        dxbc::Dest::R(scratch_temp, 0b0001),
        LoadSystemConstant(SystemConstants::Index::kTexturesResolutionScaled,
                           offsetof(SystemConstants, textures_resolution_scaled), dxbc::Src::kXXXX),
        dxbc::Src::LU(UINT32_C(1) << tfetch_index));
    a_.OpIf(true, dxbc::Src::R(scratch_temp, dxbc::Src::kXXXX));
    a_.OpMul(dxbc::Dest::R(size_host_temp, 0b0011), size_host_src,
             dxbc::Src::LF(static_cast<f32>(draw_resolution_scale_x_),
                           static_cast<f32>(draw_resolution_scale_y_), 1.0f, 1.0f));
    a_.OpEndIf();
  }
  a_.OpMul(texels_dest, dxbc::Src::R(coord_temp), size_host_src);
  if (may_be_stacked) {
    // The layers of a stacked texture aren't normalized.
    a_.OpMovC(dxbc::Dest::R(texels_temp, 0b0100), is_3d_src, texels_src, dxbc::Src::R(coord_temp));
  }
  // NaN takes the limit of its sign.
  a_.OpAnd(scratch_dest, texels_src, dxbc::Src::LU(UINT32_C(0x80000000)));
  a_.OpMin(texels_dest, texels_src.Abs(), dxbc::Src::LF(kTextureCoordinateMax));
  a_.OpOr(texels_dest, texels_src, scratch_src);
  const u32 error_temp = PushSystemTemp();
  dxbc::Dest error_dest(dxbc::Dest::R(error_temp, axes));
  dxbc::Src error_src(dxbc::Src::R(error_temp));
  a_.OpMul(error_dest, size_host_src, dxbc::Src::LF(kTextureCoordinateInterpolationError));
  a_.OpLT(scratch_dest, texels_src, dxbc::Src::LF(0.0f));
  a_.OpMovC(error_dest, scratch_src, -error_src, error_src);
  a_.OpAdd(texels_dest, texels_src, error_src);
  PopSystemTemp();
  a_.OpMul(texels_dest, texels_src, dxbc::Src::LF(kTextureCoordinateFractions));
  a_.OpRoundZ(texels_dest, texels_src);
  a_.OpMul(texels_dest, texels_src, dxbc::Src::LF(1.0f / kTextureCoordinateFractions));
  a_.OpAdd(scratch_dest, texels_src, dxbc::Src::LF(kTextureCoordinateRoundingOffset));
  a_.OpDiv(dxbc::Dest::R(coord_temp, axes), scratch_src, size_host_src);
  if (may_be_stacked) {
    a_.OpMovC(dxbc::Dest::R(coord_temp, 0b0100), is_3d_src, dxbc::Src::R(coord_temp), texels_src);
  }
  PopSystemTemp(3);
}

void DXBCShaderTranslator::ClampTextureCoordinatesToBorder(
    const ParsedTextureFetchInstruction& instr, u32 coord_temp, u32 size_and_is_3d_temp,
    u32 size_axes) {
  const bool is_cube = instr.dimension == xenos::FetchOpDimension::kCube;
  const u32 axes =
      is_cube ? 0b0011 : (1 << xenos::GetFetchOpDimensionComponentCount(instr.dimension)) - 1;
  dxbc::Dest coord_dest(dxbc::Dest::R(coord_temp, axes));
  dxbc::Src coord_src(dxbc::Src::R(coord_temp));
  if (is_cube && !instr.HasFaceOffset()) {
    // The clamp modes apply to what the filter takes past an edge of the face.
    a_.OpMov(coord_dest, coord_src, true);
  }
  const u32 mode_temp = PushSystemTemp();
  const u32 condition_temp = PushSystemTemp();
  const u32 clamped_temp = PushSystemTemp();
  const u32 texel_temp = PushSystemTemp();
  dxbc::Dest mode_dest(dxbc::Dest::R(mode_temp, axes));
  dxbc::Src mode_src(dxbc::Src::R(mode_temp));
  dxbc::Dest condition_dest(dxbc::Dest::R(condition_temp, axes));
  dxbc::Src condition_src(dxbc::Src::R(condition_temp));
  dxbc::Dest clamped_dest(dxbc::Dest::R(clamped_temp, axes));
  dxbc::Src clamped_src(dxbc::Src::R(clamped_temp));
  dxbc::Dest texel_dest(dxbc::Dest::R(texel_temp, axes));
  dxbc::Src texel_src(dxbc::Src::R(texel_temp));
  // Uniform, so branching.
  a_.OpAnd(dxbc::Dest::R(mode_temp, 0b0001),
           RequestTextureFetchConstantWord(instr.operands[1].storage_index, 0),
           dxbc::Src::LU(fetch::GetTextureCoordinateClampBits(std::popcount(axes))));
  a_.OpIf(true, dxbc::Src::R(mode_temp, dxbc::Src::kXXXX));
  dxbc::Src size_src(dxbc::Src::R(size_and_is_3d_temp));
  const u32 unloaded_axes = axes & ~size_axes;
  const u32 size_temp = unloaded_axes ? PushSystemTemp() : UINT32_MAX;
  if (unloaded_axes) {
    LoadTextureSize(instr.dimension, instr.operands[1].storage_index, unloaded_axes, size_temp,
                    dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
    a_.OpUToF(dxbc::Dest::R(size_temp, unloaded_axes), dxbc::Src::R(size_temp));
    if (axes & size_axes) {
      a_.OpMov(dxbc::Dest::R(size_temp, axes & size_axes), size_src);
    }
    size_src = dxbc::Src::R(size_temp);
  }
  // The clamp modes of the axes in bits 10:12, 13:15 and 16:18 of word 0.
  a_.OpUBFE(mode_dest, dxbc::Src::LU(fetch::kTextureClampModeFields[0].width),
            dxbc::Src::LU(fetch::kTextureClampModeFields[0].offset,
                          fetch::kTextureClampModeFields[1].offset,
                          fetch::kTextureClampModeFields[2].offset, 0),
            RequestTextureFetchConstantWord(instr.operands[1].storage_index, 0));
  if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
    // The clamp mode of the layers of a stacked texture is applied to their indices.
    a_.OpAnd(dxbc::Dest::R(mode_temp, 0b0100), mode_src,
             dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
  }
  // kMirrorClampToHalfway and kMirrorClampToBorder. Nothing before the center of the first texel,
  // where the filter would take the border.
  a_.OpAnd(condition_dest, mode_src, dxbc::Src::LU(0b101));
  a_.OpIEq(condition_dest, condition_src, dxbc::Src::LU(0b101));
  a_.OpDiv(texel_dest, dxbc::Src::LF(0.5f), size_src);
  a_.OpMax(clamped_dest, coord_src.Abs(), texel_src);
  a_.OpMovC(coord_dest, condition_src, clamped_src, coord_src);
  // kClampToHalfway and kMirrorClampToHalfway. Point sampling takes the last texel.
  a_.OpAnd(condition_dest, mode_src, dxbc::Src::LU(0b110));
  a_.OpIEq(condition_dest, condition_src, dxbc::Src::LU(0b100));
  a_.OpDiv(texel_dest, dxbc::Src::LF(kTextureCoordinateRoundingOffset), size_src);
  a_.OpAdd(texel_dest, dxbc::Src::LF(1.0f), -texel_src);
  a_.OpMin(clamped_dest, coord_src, texel_src);
  a_.OpMax(clamped_dest, clamped_src, dxbc::Src::LF(0.0f));
  a_.OpMovC(coord_dest, condition_src, clamped_src, coord_src);
  a_.OpEndIf();
  PopSystemTemp(unloaded_axes ? 5 : 4);
}

}  // namespace rex::gpu
