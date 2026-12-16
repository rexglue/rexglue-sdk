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
#include <cmath>
#include <memory>
#include <sstream>

#include <format>

#include <rex/assert.h>
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/shader/dxbc_alu_code_emitter.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/pipeline/shader/vertex_fetch_code.h"
#include "gpu/xenos/texture_fetch_2d_as_3d.h"
#include "gpu/xenos/texture_fixed_conversion.h"
#include "gpu/xenos/texture_register_gradient_aniso.h"
#include "gpu/xenos/texture_tri_clamp.h"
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
  u32 needed_words =
      xenos::GetVertexFormatNeededWords(instr.attributes.data_format, used_result_components);
  // A vfetch_full address may be needed by a vfetch_mini, so it is calculated before exiting.
  if (!needed_words && instr.is_mini_fetch) {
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

  if (!needed_words) {
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  dxbc::Dest address_temp_dest(dxbc::Dest::R(system_temp_result_, 0b1000));
  dxbc::Src address_temp_src(dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));

  // Further offsets go to system_temp_result_.w so a vfetch_full and its minis share the address.

  u32 first_word_index;
  rex::bit_scan_forward(needed_words, &first_word_index);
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
    u32 needed_words_remaining = needed_words;
    u32 word_index_previous = first_word_index;
    while (needed_words_remaining) {
      u32 word_index;
      rex::bit_scan_forward(needed_words_remaining, &word_index);
      u32 word_count;
      rex::bit_scan_forward(~(needed_words_remaining >> word_index), &word_count);
      needed_words_remaining &=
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
    dxbc::Dest bounds_dest(dxbc::Dest::R(bounds_temp, needed_words));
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
    a_.OpAnd(dxbc::Dest::R(system_temp_result_, needed_words), result_src, bounds_src);
    // Outside of the buffer, the last dword is read if bit 26 of word 1 is 0 and the size isn't.
    a_.OpAnd(dxbc::Dest::R(buffer_temp, 0b0100), fetch_constant_src.SelectFromSwizzled(1),
             dxbc::Src::LU(UINT32_C(0x07FFFFFC)));
    a_.OpIAdd(dxbc::Dest::R(buffer_temp, 0b0100), buffer_src.SelectFromSwizzled(2),
              dxbc::Src::LI(-1));
    a_.OpULT(dxbc::Dest::R(buffer_temp, 0b0100), buffer_src.SelectFromSwizzled(2),
             dxbc::Src::LU(UINT32_C(0x03FFFFFF)));
    u32 bounds_remaining = needed_words;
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
      a_.OpMovC(dxbc::Dest::R(system_temp_result_, needed_words), bounds_src, result_src,
                buffer_src.Select(0));
    }
    a_.OpEndIf();
    PopSystemTemp(2);
  }

  {
    u32 swap_temp = PushSystemTemp();

    u32 endian_temp, endian_temp_component;
    if (needed_words == 0b1111) {
      endian_temp = PushSystemTemp();
      endian_temp_component = 0;
    } else {
      endian_temp = swap_temp;
      rex::bit_scan_forward(~needed_words, &endian_temp_component);
    }
    a_.OpAnd(dxbc::Dest::R(endian_temp, 1 << endian_temp_component),
             fetch_constant_src.SelectFromSwizzled(1), dxbc::Src::LU(0b11));
    dxbc::Src endian_src(dxbc::Src::R(endian_temp).Select(endian_temp_component));

    dxbc::Dest swap_temp_dest(dxbc::Dest::R(swap_temp, needed_words));
    dxbc::Src swap_temp_src(dxbc::Src::R(swap_temp));
    dxbc::Dest swap_result_dest(dxbc::Dest::R(system_temp_result_, needed_words));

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

u32 DXBCShaderTranslator::GetParamGenTextureFetchAxes(
    const ParsedTextureFetchInstruction& instr) const {
  if (instr.opcode != FetchOpcode::kTextureFetch ||
      instr.dimension != xenos::FetchOpDimension::k2D || !IsPixelShader() ||
      GetPSParamGenInterpolator() == UINT32_MAX) {
    return 0;
  }
  u32 axes = GetCurrentShader().GetTextureFetchAxesFromEntryXY(GetCurrentInstructionAddress(),
                                                               GetPSParamGenInterpolator());
  if (draw_resolution_scale_x_ <= 1) {
    axes &= ~UINT32_C(0b01);
  }
  if (draw_resolution_scale_y_ <= 1) {
    axes &= ~UINT32_C(0b10);
  }
  return axes;
}

void DXBCShaderTranslator::RestoreHostPixelInGuestTexel(const ParsedTextureFetchInstruction& instr,
                                                        u32 axes, u32 coord_temp, u32 size_temp,
                                                        const f32* offsets) {
  const u32 tfetch_index = instr.operands[1].storage_index;
  const f32 scale[] = {static_cast<f32>(draw_resolution_scale_x_),
                       static_cast<f32>(draw_resolution_scale_y_)};
  dxbc::Src scale_src(dxbc::Src::LF(scale[0], scale[1], 1.0f, 1.0f));
  dxbc::Dest coord_dest(dxbc::Dest::R(coord_temp, axes));
  dxbc::Src coord_src(dxbc::Src::R(coord_temp));
  dxbc::Src size_src(dxbc::Src::R(size_temp));
  in_position_used_ |= axes;

  const u32 condition_temp = PushSystemTemp();
  a_.OpAnd(dxbc::Dest::R(condition_temp, 0b0001),
           LoadSystemConstant(SystemConstants::Index::kTexturesScissorSized,
                              offsetof(SystemConstants, textures_scissor_sized), dxbc::Src::kXXXX),
           dxbc::Src::LU(UINT32_C(1) << tfetch_index));
  a_.OpIf(true, dxbc::Src::R(condition_temp, dxbc::Src::kXXXX));
  {
    const u32 host_pixel_temp = PushSystemTemp();
    const u32 subpixel_temp = PushSystemTemp();
    const u32 size_host_temp = PushSystemTemp();
    const u32 point_temp = PushSystemTemp();
    dxbc::Dest subpixel_dest(dxbc::Dest::R(subpixel_temp, axes));
    dxbc::Src subpixel_src(dxbc::Src::R(subpixel_temp));
    dxbc::Dest point_dest(dxbc::Dest::R(point_temp, axes));
    dxbc::Src point_src(dxbc::Src::R(point_temp));
    // The host pixel's place within the guest pixel.
    a_.OpRoundNI(dxbc::Dest::R(host_pixel_temp, axes), dxbc::Src::V1D(in_reg_ps_position_));
    a_.OpDiv(subpixel_dest, dxbc::Src::R(host_pixel_temp), scale_src);
    a_.OpRoundNI(subpixel_dest, subpixel_src);
    a_.OpMul(subpixel_dest, subpixel_src, scale_src);
    a_.OpAdd(subpixel_dest, dxbc::Src::R(host_pixel_temp), -subpixel_src);
    a_.OpMul(dxbc::Dest::R(size_host_temp, axes), size_src, scale_src);
    // The offset in guest texels rather than host texels.
    if (options_.scaled_texture_offsets && (offsets[0] != 0.0f || offsets[1] != 0.0f)) {
      a_.OpDiv(
          point_dest,
          dxbc::Src::LF(offsets[0] * (scale[0] - 1.0f), offsets[1] * (scale[1] - 1.0f), 0.0f, 0.0f),
          dxbc::Src::R(size_host_temp));
      a_.OpAdd(coord_dest, coord_src, point_src);
    }
    // The host texel there when point sampled.
    a_.OpMul(point_dest, coord_src, size_src);
    a_.OpRoundNI(point_dest, point_src);
    a_.OpMul(point_dest, point_src, scale_src);
    a_.OpAdd(point_dest, point_src, subpixel_src);
    a_.OpAdd(point_dest, point_src, dxbc::Src::LF(0.5f));
    a_.OpDiv(point_dest, point_src, dxbc::Src::R(size_host_temp));
    // The host pixel's offset from the guest pixel center when filtered.
    a_.OpAdd(subpixel_dest, subpixel_src,
             dxbc::Src::LF(0.5f - 0.5f * scale[0], 0.5f - 0.5f * scale[1], 0.0f, 0.0f));
    a_.OpDiv(subpixel_dest, subpixel_src, dxbc::Src::R(size_host_temp));
    a_.OpAdd(coord_dest, coord_src, subpixel_src);
    // The magnification filter, as host texels are as large as host pixels.
    if (instr.attributes.mag_filter == xenos::TextureFilter::kUseFetchConst) {
      a_.OpUBFE(dxbc::Dest::R(condition_temp, 0b0001), dxbc::Src::LU(2), dxbc::Src::LU(19),
                RequestTextureFetchConstantWord(tfetch_index, 3));
      a_.OpIEq(dxbc::Dest::R(condition_temp, 0b0001),
               dxbc::Src::R(condition_temp, dxbc::Src::kXXXX),
               dxbc::Src::LU(std::to_underlying(xenos::TextureFilter::kPoint)));
      a_.OpMovC(coord_dest, dxbc::Src::R(condition_temp, dxbc::Src::kXXXX), point_src, coord_src);
    } else if (instr.attributes.mag_filter == xenos::TextureFilter::kPoint) {
      a_.OpMov(coord_dest, point_src);
    }
    PopSystemTemp(4);
  }
  a_.OpEndIf();
  PopSystemTemp();
}

void DXBCShaderTranslator::KeepTexelFractionInHostTexel(const ParsedTextureFetchInstruction& instr,
                                                        u32 axes, u32 coord_temp, u32 size_temp,
                                                        const f32* offsets) {
  // Above the float error of the coordinates in host texels.
  constexpr f32 kTolerance = 1.0f / 64.0f;
  const u32 tfetch_index = instr.operands[1].storage_index;
  const f32 scale[] = {static_cast<f32>(draw_resolution_scale_x_),
                       static_cast<f32>(draw_resolution_scale_y_)};
  in_position_used_ |= axes;

  const u32 size_offset_temp = PushSystemTemp();
  const u32 texels_temp = PushSystemTemp();
  const u32 scratch_temp = PushSystemTemp();
  const u32 condition_temp = PushSystemTemp();
  dxbc::Dest texels_dest(dxbc::Dest::R(texels_temp, axes));
  dxbc::Src texels_src(dxbc::Src::R(texels_temp));
  dxbc::Dest scratch_dest(dxbc::Dest::R(scratch_temp, axes));
  dxbc::Src scratch_src(dxbc::Src::R(scratch_temp));
  dxbc::Dest condition_dest(dxbc::Dest::R(condition_temp, axes));
  dxbc::Src condition_src(dxbc::Src::R(condition_temp));
  // The texels the offset is in.
  a_.OpAnd(
      dxbc::Dest::R(condition_temp, 0b0001),
      LoadSystemConstant(SystemConstants::Index::kTexturesResolutionScaled,
                         offsetof(SystemConstants, textures_resolution_scaled), dxbc::Src::kXXXX),
      dxbc::Src::LU(UINT32_C(1) << tfetch_index));
  a_.OpMul(dxbc::Dest::R(size_offset_temp, axes), dxbc::Src::R(size_temp),
           dxbc::Src::LF(scale[0], scale[1], 1.0f, 1.0f));
  a_.OpMovC(dxbc::Dest::R(size_offset_temp, axes), dxbc::Src::R(condition_temp, dxbc::Src::kXXXX),
            dxbc::Src::R(size_offset_temp), dxbc::Src::R(size_temp));
  // From the host pixel to the coordinate without the offset in host texels, the same in the whole
  // quad if the mapping is one to one.
  a_.OpMul(texels_dest, dxbc::Src::R(coord_temp), dxbc::Src::R(size_offset_temp));
  a_.OpAdd(texels_dest, texels_src, dxbc::Src::LF(-offsets[0], -offsets[1], 0.0f, 0.0f));
  a_.OpRoundNI(scratch_dest, dxbc::Src::V1D(in_reg_ps_position_));
  a_.OpAdd(texels_dest, texels_src, -scratch_src);
  a_.OpDerivRTXCoarse(scratch_dest, texels_src);
  a_.OpDerivRTYCoarse(condition_dest, texels_src);
  a_.OpAdd(scratch_dest, scratch_src.Abs(), condition_src.Abs());
  a_.OpLT(condition_dest, scratch_src, dxbc::Src::LF(kTolerance));
  // The fraction of the guest texel, near 0 rather than near 1 for whole guest texels.
  a_.OpMul(texels_dest, texels_src, dxbc::Src::LF(1.0f / scale[0], 1.0f / scale[1], 1.0f, 1.0f));
  a_.OpAdd(scratch_dest, texels_src, dxbc::Src::LF(kTolerance));
  a_.OpRoundNI(scratch_dest, scratch_src);
  a_.OpAdd(texels_dest, texels_src, -scratch_src);
  a_.OpLT(scratch_dest, dxbc::Src::LF(kTolerance), texels_src);
  a_.OpAnd(condition_dest, condition_src, scratch_src);
  // Draws at 1x keep the coordinates.
  if (IsResolutionScaleNativeDrawPossible()) {
    a_.OpMovC(condition_dest, LoadDrawResolutionScaleNative(), dxbc::Src::LU(0), condition_src);
  }
  a_.OpMul(texels_dest, texels_src, dxbc::Src::LF(scale[0] - 1.0f, scale[1] - 1.0f, 0.0f, 0.0f));
  a_.OpDiv(texels_dest, texels_src, dxbc::Src::R(size_offset_temp));
  a_.OpAdd(texels_dest, dxbc::Src::R(coord_temp), -texels_src);
  a_.OpMovC(dxbc::Dest::R(coord_temp, axes), condition_src, texels_src, dxbc::Src::R(coord_temp));
  PopSystemTemp(4);
}

void DXBCShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& guest_instr) {
  // With fetch_2d_as_3d, 2D fetches bind 3D textures too, and the modifications for 3D and stacked
  // textures fetch them as 3D with Z from the third source component.
  const bool fetch_2d_binds_3d =
      options_.fetch_2d_as_3d && IsTextureFetch2DAs3DCandidate(guest_instr);
  ParsedTextureFetchInstruction instr = guest_instr;
  if (fetch_2d_binds_3d && AreFetches2DAs3D()) {
    instr.dimension = xenos::FetchOpDimension::k3DOrStacked;
    instr.operands[0].component_count = 3;
  }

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
    // Cube maps have no border.
    if (instr.dimension == xenos::FetchOpDimension::kCube) {
      StoreResult(instr.result, dxbc::Src::LF(0.0f));
      return;
    }
    TextureBorderColorFrac(instr);
    StoreResult(instr.result, dxbc::Src::R(system_temp_result_));
    return;
  }

  if (instr.opcode != FetchOpcode::kTextureFetch &&
      instr.opcode != FetchOpcode::kGetTextureComputedLOD &&
      instr.opcode != FetchOpcode::kGetTextureWeights) {
    REX_UNHANDLED_CASE(instr.opcode);
    EmitTranslationError("Unknown texture fetch operation");
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  u32 tfetch_index = instr.operands[1].storage_index;

  bool use_computed_lod = TextureFetchUsesComputedLOD(instr);
  if (instr.opcode == FetchOpcode::kGetTextureComputedLOD &&
      (!use_computed_lod || instr.attributes.use_register_gradients)) {
    REX_ASSERT_ALWAYS();
    EmitTranslationError(
        "getCompTexLOD used with explicit LOD or gradients, which contradicts MSDN", false);
    StoreResult(instr.result, dxbc::Src::LF(0.0f));
    return;
  }

  if (fetch_2d_binds_3d) {
    // The bindings are the same, in the same order, in all modifications.
    for (xenos::FetchOpDimension dimension :
         {xenos::FetchOpDimension::k2D, xenos::FetchOpDimension::k3DOrStacked}) {
      FindOrAddTextureBinding(tfetch_index, dimension, false);
      FindOrAddTextureBinding(tfetch_index, dimension, true);
    }
  }

  // A 2D fetch with register gradients takes the console's anisotropic taps.
  const bool register_gradient_aniso = options_.register_gradient_aniso &&
                                       instr.opcode == FetchOpcode::kTextureFetch &&
                                       instr.dimension == xenos::FetchOpDimension::k2D &&
                                       use_computed_lod && instr.attributes.use_register_gradients;
  // The coordinates are truncated after their gradients are taken.
  const bool coordinate_snap =
      options_.texture_coordinate_snap && instr.opcode == FetchOpcode::kTextureFetch;
  const bool tri_clamp = IsTextureTriClampPossible(instr);
  // Gradients the trilinear threshold may scale, which take the size in texels.
  const bool tri_clamp_gradients = tri_clamp && use_computed_lod && !register_gradient_aniso;

  // Offsets apply at LOD 0 as their 0.5 granularity prevents passing them as AOffImmI to `sample`.
  f32 offsets[3] = {};
  // getCompTexLOD takes no offsets.
  if (instr.opcode != FetchOpcode::kGetTextureComputedLOD) {
    const f32 rounding_offset = coordinate_snap ? 0.0f : kTextureCoordinateRoundingOffset;
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        offsets[0] = instr.attributes.offset_x + rounding_offset;
        if (instr.opcode == FetchOpcode::kGetTextureWeights) {
          offsets[0] -= 0.5f;
        }
        break;
      case xenos::FetchOpDimension::k2D:
        offsets[0] = instr.attributes.offset_x + rounding_offset;
        offsets[1] = instr.attributes.offset_y + rounding_offset;
        if (instr.opcode == FetchOpcode::kGetTextureWeights) {
          offsets[0] -= 0.5f;
          offsets[1] -= 0.5f;
        }
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        offsets[0] = instr.attributes.offset_x + rounding_offset;
        offsets[1] = instr.attributes.offset_y + rounding_offset;
        offsets[2] = instr.attributes.offset_z + rounding_offset;
        if (instr.opcode == FetchOpcode::kGetTextureWeights) {
          offsets[0] -= 0.5f;
          offsets[1] -= 0.5f;
          offsets[2] -= 0.5f;
        }
        break;
      case xenos::FetchOpDimension::kCube:
        offsets[0] = instr.attributes.offset_x + rounding_offset;
        offsets[1] = instr.attributes.offset_y + rounding_offset;
        if (instr.opcode == FetchOpcode::kGetTextureWeights) {
          offsets[0] -= 0.5f;
          offsets[1] -= 0.5f;
        } else {
          offsets[2] = instr.attributes.offset_z;
        }
        break;
    }
  }
  u32 offsets_not_zero = 0b000;
  for (u32 i = 0; i < 3; ++i) {
    if (offsets[i] != 0.0f) {
      offsets_not_zero |= 1 << i;
    }
  }
  dxbc::Src offsets_src(dxbc::Src::LF(offsets[0], offsets[1], offsets[2], 0.0f));
  u32 revert_resolution_scale_axes = options_.scaled_texture_offsets
                                         ? static_cast<u32>(draw_resolution_scale_x_ > 1) |
                                               (static_cast<u32>(draw_resolution_scale_y_ > 1) << 1)
                                         : 0;

  // 2D fetch coordinate axes from only the PsParamGen position. At the guest pixel, they restore
  // the host pixel's place within the guest texel in a texture the size of the scissor. At the host
  // pixel, they keep a fraction of a guest texel added to the position within the host texel, on
  // the axes with offsets in host texels.
  const u32 param_gen_axes = GetParamGenTextureFetchAxes(instr);
  const bool param_gen_guest_pixel = param_gen_axes && IsPSParamGenPositionGuestPixel();
  const u32 guest_pixel_axes =
      param_gen_guest_pixel && options_.param_gen_guest_pixel ? param_gen_axes : 0;
  const u32 host_pixel_axes = !param_gen_guest_pixel && options_.param_gen_texel_fraction
                                  ? param_gen_axes & revert_resolution_scale_axes
                                  : 0;

  u32 size_needed_components = 0b0000;
  if (instr.opcode == FetchOpcode::kGetTextureWeights) {
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        // Size is always needed for 1D textures to support wide 1D textures.
        size_needed_components |= 0b0001;
        break;
      case xenos::FetchOpDimension::k2D:
      case xenos::FetchOpDimension::kCube:
        size_needed_components |= used_result_nonzero_components & 0b0011;
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        size_needed_components |= used_result_nonzero_components & 0b0111;
        break;
    }
  } else {
    size_needed_components |= offsets_not_zero;
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        // The width also says whether the texture is a wide 1D one.
        size_needed_components |= 0b0001;
        break;
      case xenos::FetchOpDimension::k2D:
        if (instr.attributes.unnormalized_coordinates || guest_pixel_axes || host_pixel_axes ||
            register_gradient_aniso || coordinate_snap || tri_clamp_gradients) {
          size_needed_components |= 0b0011;
        }
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        // Stacked and 3D textures use different SRVs, so the check is always needed.
        size_needed_components |= 0b1000;
        if (instr.attributes.unnormalized_coordinates || coordinate_snap || tri_clamp_gradients ||
            !instr.IsVolumeFilterAlwaysLinear()) {
          size_needed_components |= 0b0111;
        } else {
          size_needed_components |= 0b0100;
        }
        break;
      case xenos::FetchOpDimension::kCube:
        if (instr.attributes.unnormalized_coordinates || coordinate_snap || tri_clamp_gradients ||
            instr.opcode == FetchOpcode::kGetTextureComputedLOD) {
          size_needed_components |= 0b0011;
        }
        size_needed_components &= 0b0011;
        break;
    }
  }
  if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked && size_needed_components) {
    // Stacked and 3D textures pack the size differently, so whether it is 3D is always needed.
    size_needed_components |= 0b1000;
  }
  u32 size_and_is_3d_temp = size_needed_components ? PushSystemTemp() : UINT32_MAX;
  if (size_needed_components) {
    switch (instr.dimension) {
      case xenos::FetchOpDimension::k1D:
        a_.OpUBFE(dxbc::Dest::R(size_and_is_3d_temp, 0b0001), dxbc::Src::LU(24), dxbc::Src::LU(0),
                  RequestTextureFetchConstantWord(tfetch_index, 2));
        break;
      case xenos::FetchOpDimension::k2D:
      case xenos::FetchOpDimension::kCube:
        a_.OpUBFE(dxbc::Dest::R(size_and_is_3d_temp, size_needed_components),
                  dxbc::Src::LU(13, 13, 0, 0), dxbc::Src::LU(0, 13, 0, 0),
                  RequestTextureFetchConstantWord(tfetch_index, 2));
        break;
      case xenos::FetchOpDimension::k3DOrStacked:
        a_.OpUBFE(dxbc::Dest::R(size_and_is_3d_temp, 0b1000), dxbc::Src::LU(2), dxbc::Src::LU(9),
                  RequestTextureFetchConstantWord(tfetch_index, 5));
        a_.OpIEq(dxbc::Dest::R(size_and_is_3d_temp, 0b1000),
                 dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
                 dxbc::Src::LU(std::to_underlying(xenos::DataDimension::k3D)));
        if (size_needed_components & 0b0111) {
          a_.OpIf(true, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
          a_.OpUBFE(dxbc::Dest::R(size_and_is_3d_temp, size_needed_components & 0b0111),
                    dxbc::Src::LU(11, 11, 10, 0), dxbc::Src::LU(0, 11, 22, 0),
                    RequestTextureFetchConstantWord(tfetch_index, 2));
          a_.OpElse();
          a_.OpUBFE(dxbc::Dest::R(size_and_is_3d_temp, size_needed_components & 0b0111),
                    dxbc::Src::LU(13, 13, 6, 0), dxbc::Src::LU(0, 13, 26, 0),
                    RequestTextureFetchConstantWord(tfetch_index, 2));
          a_.OpEndIf();
        }
        break;
    }
    if (size_needed_components & 0b0111) {
      // Fetch constants store the size minus 1.
      a_.OpIAdd(dxbc::Dest::R(size_and_is_3d_temp, size_needed_components & 0b0111),
                dxbc::Src::R(size_and_is_3d_temp), dxbc::Src::LU(1));
      // Unnormalized coordinates address the texels of the mip a fetch constant locks the sampler
      // to with an equal minimum and maximum level, so its size is the denominator.
      if (instr.opcode == FetchOpcode::kTextureFetch &&
          instr.dimension == xenos::FetchOpDimension::k2D &&
          instr.attributes.unnormalized_coordinates) {
        u32 size_mask = size_needed_components & 0b0011;
        u32 locked_mip_temp = PushSystemTemp();
        a_.OpUBFE(dxbc::Dest::R(locked_mip_temp, 0b1100), dxbc::Src::LU(0, 0, 4, 4),
                  dxbc::Src::LU(0, 0, 2, 6), RequestTextureFetchConstantWord(tfetch_index, 4));
        a_.OpUShR(dxbc::Dest::R(locked_mip_temp, size_mask), dxbc::Src::R(size_and_is_3d_temp),
                  dxbc::Src::R(locked_mip_temp, dxbc::Src::kZZZZ));
        a_.OpUMax(dxbc::Dest::R(locked_mip_temp, size_mask), dxbc::Src::R(locked_mip_temp),
                  dxbc::Src::LU(1));
        a_.OpIEq(dxbc::Dest::R(locked_mip_temp, 0b0100),
                 dxbc::Src::R(locked_mip_temp, dxbc::Src::kZZZZ),
                 dxbc::Src::R(locked_mip_temp, dxbc::Src::kWWWW));
        a_.OpMovC(dxbc::Dest::R(size_and_is_3d_temp, size_mask),
                  dxbc::Src::R(locked_mip_temp, dxbc::Src::kZZZZ), dxbc::Src::R(locked_mip_temp),
                  dxbc::Src::R(size_and_is_3d_temp));
        PopSystemTemp();
      }
      a_.OpUToF(dxbc::Dest::R(size_and_is_3d_temp, size_needed_components & 0b0111),
                dxbc::Src::R(size_and_is_3d_temp));
    }
  }

  if (instr.opcode == FetchOpcode::kGetTextureWeights) {
    REX_ASSERT((used_result_nonzero_components & 0b1000) == 0);

    if (instr.attributes.unnormalized_coordinates) {
      // Axes with coordinates in texels need no scaling by the size.
      const u32 scale_temp = PushSystemTemp();
      LoadUnnormalizedCoordinateScale(tfetch_index, used_result_nonzero_components,
                                      size_and_is_3d_temp, scale_temp);
      a_.OpMov(dxbc::Dest::R(size_and_is_3d_temp, used_result_nonzero_components),
               dxbc::Src::R(scale_temp));
      PopSystemTemp();
    }
    bool coord_operand_temp_pushed = false;
    dxbc::Src coord_operand =
        LoadOperand(instr.operands[0], used_result_nonzero_components, coord_operand_temp_pushed);
    dxbc::Src coord_src(coord_operand);
    REX_ASSERT((size_needed_components & used_result_nonzero_components) ==
               used_result_nonzero_components);
    u32 resolution_scaled_size_components =
        used_result_nonzero_components & revert_resolution_scale_axes;
    if (resolution_scaled_size_components) {
      a_.OpAnd(dxbc::Dest::R(system_temp_result_, 0b1000),
               LoadSystemConstant(SystemConstants::Index::kTexturesResolutionScaled,
                                  offsetof(SystemConstants, textures_resolution_scaled),
                                  dxbc::Src::kXXXX),
               dxbc::Src::LU(static_cast<u32>(1) << tfetch_index));
      a_.OpIf(true, dxbc::Src::R(system_temp_result_, dxbc::Src::kWWWW));
      a_.OpMul(dxbc::Dest::R(size_and_is_3d_temp, resolution_scaled_size_components),
               dxbc::Src::R(size_and_is_3d_temp),
               dxbc::Src::LF(static_cast<f32>(draw_resolution_scale_x_),
                             static_cast<f32>(draw_resolution_scale_y_), 1.0f, 1.0f));
      a_.OpEndIf();
    }
    dxbc::Dest coord_dest(dxbc::Dest::R(system_temp_result_, used_result_nonzero_components));
    if (offsets_not_zero & used_result_nonzero_components) {
      a_.OpMAd(coord_dest, coord_operand, dxbc::Src::R(size_and_is_3d_temp), offsets_src);
    } else {
      a_.OpMul(coord_dest, coord_operand, dxbc::Src::R(size_and_is_3d_temp));
    }
    coord_src = dxbc::Src::R(system_temp_result_);
    a_.OpFrc(dxbc::Dest::R(system_temp_result_, used_result_nonzero_components), coord_src);
    if (coord_operand_temp_pushed) {
      PopSystemTemp();
    }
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
      REX_ASSERT((size_needed_components & normalized_components) == normalized_components);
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
          REX_ASSERT((size_needed_components & 0b1100) == 0b1100);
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
          REX_ASSERT((size_needed_components & 0b1000) == 0b1000);
          a_.OpMovC(dxbc::Dest::R(coord_and_sampler_temp, 0b0100),
                    dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
                    dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ),
                    coord_operand.SelectFromSwizzled(2));
        }
      }
    } else {
      if (normalized_components_with_offsets) {
        REX_ASSERT((size_needed_components & normalized_components_with_offsets) ==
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
        REX_ASSERT((size_needed_components & 0b1100) == 0b1100);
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
      case xenos::FetchOpDimension::k1D: {
        a_.OpMov(dxbc::Dest::R(coord_and_sampler_temp, 0b0110), dxbc::Src::LF(0.0f));
        // A 1D texture wider than kTexture2DCubeMaxWidthHeight is fetched from rows that wide. The
        // size temp keeps the coordinate before that in Z and whether the texture is wide in W.
        constexpr f32 kRowWidth = static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight);
        dxbc::Src width_src(dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kXXXX));
        dxbc::Dest rows_dest(dxbc::Dest::R(size_and_is_3d_temp, 0b0010));
        dxbc::Src rows_src(dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kYYYY));
        dxbc::Dest is_wide_dest(dxbc::Dest::R(size_and_is_3d_temp, 0b1000));
        dxbc::Src is_wide_src(dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
        a_.OpMov(dxbc::Dest::R(size_and_is_3d_temp, 0b0100),
                 dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kXXXX));
        a_.OpUBFE(is_wide_dest, dxbc::Src::LU(2), dxbc::Src::LU(9),
                  RequestTextureFetchConstantWord(tfetch_index, 5));
        a_.OpIEq(is_wide_dest, is_wide_src,
                 dxbc::Src::LU(std::to_underlying(xenos::DataDimension::k1D)));
        a_.OpLT(rows_dest, dxbc::Src::LF(kRowWidth), width_src);
        a_.OpAnd(is_wide_dest, is_wide_src, rows_src);
        a_.OpIf(true, is_wide_src);
        {
          dxbc::Dest x_dest(dxbc::Dest::R(coord_and_sampler_temp, 0b0001));
          dxbc::Src x_src(dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kXXXX));
          dxbc::Dest y_dest(dxbc::Dest::R(coord_and_sampler_temp, 0b0010));
          dxbc::Src y_src(dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kYYYY));
          // The texel along the whole width, with the offset in texels.
          if (instr.attributes.unnormalized_coordinates) {
            a_.OpMov(x_dest, coord_operand.SelectFromSwizzled(0));
          } else {
            a_.OpMul(x_dest, coord_operand.SelectFromSwizzled(0), width_src);
          }
          if (offsets[0] != 0.0f) {
            a_.OpAdd(x_dest, x_src, dxbc::Src::LF(offsets[0]));
          }
          a_.OpMul(x_dest, x_src, dxbc::Src::LF(1.0f / kRowWidth));
          a_.OpRoundNI(y_dest, x_src);
          a_.OpAdd(x_dest, x_src, -y_src);
          // The center of the row, of the rows the texture cache loads.
          a_.OpAdd(rows_dest, width_src, dxbc::Src::LF(-1.0f));
          a_.OpMul(rows_dest, rows_src, dxbc::Src::LF(1.0f / kRowWidth));
          a_.OpRoundNI(rows_dest, rows_src);
          a_.OpAdd(rows_dest, rows_src, dxbc::Src::LF(1.0f));
          a_.OpMin(rows_dest, rows_src,
                   dxbc::Src::LF(static_cast<f32>(xenos::kTexture1DWideMaxRows)));
          a_.OpAdd(y_dest, y_src, dxbc::Src::LF(0.5f));
          a_.OpDiv(y_dest, y_src, rows_src);
        }
        a_.OpEndIf();
      } break;
      case xenos::FetchOpDimension::k2D:
        if (guest_pixel_axes) {
          RestoreHostPixelInGuestTexel(instr, guest_pixel_axes, coord_and_sampler_temp,
                                       size_and_is_3d_temp, offsets);
        }
        if (host_pixel_axes) {
          KeepTexelFractionInHostTexel(instr, host_pixel_axes, coord_and_sampler_temp,
                                       size_and_is_3d_temp, offsets);
        }
        a_.OpMov(dxbc::Dest::R(coord_and_sampler_temp, 0b0100), dxbc::Src::LF(0.0f));
        break;
      case xenos::FetchOpDimension::kCube: {
        // SC/TC plus 1 is in 1...2. The face is the integer part of the magnitude, and the first
        // one for what isn't one.
        a_.OpAdd(dxbc::Dest::R(coord_and_sampler_temp, 0b0011),
                 dxbc::Src::R(coord_and_sampler_temp), dxbc::Src::LF(-1.0f));
        dxbc::Dest face_dest(dxbc::Dest::R(coord_and_sampler_temp, 0b0100));
        dxbc::Src face_src(dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ));
        if (offsets[2] != 0.0f) {
          a_.OpAdd(face_dest, coord_operand.SelectFromSwizzled(2), dxbc::Src::LF(offsets[2]));
        } else {
          a_.OpMov(face_dest, coord_operand.SelectFromSwizzled(2));
        }
        a_.OpRoundNI(face_dest, face_src.Abs());
        a_.OpLT(dxbc::Dest::R(coord_and_sampler_temp, 0b1000), face_src, dxbc::Src::LF(6.0f));
        a_.OpAnd(face_dest, face_src, dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kWWWW));
      } break;
      default:
        break;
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
          REX_ASSERT((size_needed_components & 0b1000) == 0b1000);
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
            REX_ASSERT((size_needed_components & 0b1000) == 0b1000);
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
      // The exponents of 2 in the scales of implicit gradients in X and Y.
      u32 grad_exponent_temp = UINT32_MAX;
      if (instr.attributes.mip_filter != xenos::TextureFilter::kBaseMap ||
          register_gradient_aniso) {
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
            case xenos::FetchOpDimension::kCube:
              grad_component_count = 3;
              break;
          }
          REX_ASSERT(grad_component_count != 0);
          u32 grad_mask = (1 << grad_component_count) - 1;
          // The gradient exponent biases in bits 22:26 and 27:31 of word 4 scale each axis's
          // gradients by a power of 2. The horizontal scale is left in the LOD component. The
          // anisotropic taps add the LOD bias to their LOD and take no exponent biases.
          dxbc::Src grad_scale_v(dxbc::Src::R(grad_v_temp, dxbc::Src::kWWWW));
          if (!register_gradient_aniso) {
            a_.OpIBFE(dxbc::Dest::R(grad_v_temp, 0b1100), dxbc::Src::LU(0, 0, 5, 5),
                      dxbc::Src::LU(0, 0, 22, 27),
                      RequestTextureFetchConstantWord(tfetch_index, 4));
            a_.OpIToF(dxbc::Dest::R(grad_v_temp, 0b1100), dxbc::Src::R(grad_v_temp));
            a_.OpAdd(dxbc::Dest::R(grad_v_temp, 0b1100), dxbc::Src::R(grad_v_temp), lod_src);
            if (tri_clamp_gradients && !instr.attributes.use_register_gradients) {
              grad_exponent_temp = PushSystemTemp();
              a_.OpMov(dxbc::Dest::R(grad_exponent_temp, 0b0011),
                       dxbc::Src::R(grad_v_temp, 0b1110));
            }
            a_.OpExp(dxbc::Dest::R(grad_v_temp, 0b1100), dxbc::Src::R(grad_v_temp));
            a_.OpMov(lod_dest, dxbc::Src::R(grad_v_temp, dxbc::Src::kZZZZ));
          }
          const bool is_cube = instr.dimension == xenos::FetchOpDimension::kCube;
          const u32 cube_face_temp = is_cube ? PushSystemTemp() : UINT32_MAX;
          const u32 cube_face_axes_temp = is_cube ? PushSystemTemp() : UINT32_MAX;
          const u32 cube_direction_temp = is_cube ? PushSystemTemp() : UINT32_MAX;
          if (is_cube) {
            LoadCubeFace(coord_and_sampler_temp, cube_face_temp, cube_face_axes_temp,
                         cube_direction_temp);
          }
          if (instr.attributes.use_register_gradients) {
            if (register_gradient_aniso) {
              a_.OpMov(dxbc::Dest::R(grad_h_lod_temp, grad_mask),
                       dxbc::Src::R(system_temp_grad_h_lod_));
              a_.OpMov(dxbc::Dest::R(grad_v_temp, grad_mask),
                       dxbc::Src::R(system_temp_grad_v_vfetch_address_));
            } else {
              // Register gradients are in the cube space for cube maps.
              a_.OpMul(dxbc::Dest::R(grad_h_lod_temp, grad_mask),
                       dxbc::Src::R(system_temp_grad_h_lod_), lod_src);
              a_.OpMul(dxbc::Dest::R(grad_v_temp, grad_mask),
                       dxbc::Src::R(system_temp_grad_v_vfetch_address_), grad_scale_v);
            }
            if (instr.attributes.unnormalized_coordinates &&
                instr.dimension != xenos::FetchOpDimension::kCube) {
              REX_ASSERT((size_needed_components & grad_mask) == grad_mask);
              for (u32 grad_temp : {grad_h_lod_temp, grad_v_temp}) {
                a_.OpMul(dxbc::Dest::R(grad_temp, grad_mask), dxbc::Src::R(grad_temp),
                         dxbc::Src::R(unnormalized_scale_temp));
                a_.OpDiv(dxbc::Dest::R(grad_temp, grad_mask), dxbc::Src::R(grad_temp),
                         dxbc::Src::R(size_and_is_3d_temp));
              }
            }
          } else {
            // Implicit gradients use coarse derivatives, as Direct3D 11.3 sampling does.
            // Those of a 1D fetch are of the coordinate before a wide texture moves it into a row.
            dxbc::Src grad_coord(
                instr.dimension == xenos::FetchOpDimension::k1D
                    ? dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ)
                    : dxbc::Src::R(is_cube ? cube_direction_temp : coord_and_sampler_temp));
            a_.OpDerivRTXCoarse(dxbc::Dest::R(grad_h_lod_temp, grad_mask), grad_coord);
            a_.OpMul(dxbc::Dest::R(grad_h_lod_temp, grad_mask), dxbc::Src::R(grad_h_lod_temp),
                     lod_src);
            a_.OpDerivRTYCoarse(dxbc::Dest::R(grad_v_temp, grad_mask), grad_coord);
            a_.OpMul(dxbc::Dest::R(grad_v_temp, grad_mask), dxbc::Src::R(grad_v_temp),
                     grad_scale_v);
          }
          if (is_cube) {
            ProjectCubeGradients(cube_face_temp, cube_face_axes_temp, grad_h_lod_temp, grad_v_temp);
            PopSystemTemp(3);
            grad_component_count = 2;
          }
          if (instr.dimension == xenos::FetchOpDimension::k1D) {
            // Along a row of a wide 1D texture, the gradient grows by the width over the row's.
            dxbc::Dest row_scale_dest(dxbc::Dest::R(size_and_is_3d_temp, 0b0010));
            dxbc::Src row_scale_src(dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kYYYY));
            a_.OpMul(row_scale_dest, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kXXXX),
                     dxbc::Src::LF(1.0f / static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight)));
            a_.OpMovC(row_scale_dest, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
                      row_scale_src, dxbc::Src::LF(1.0f));
            a_.OpMul(dxbc::Dest::R(grad_h_lod_temp, 0b0001),
                     dxbc::Src::R(grad_h_lod_temp, dxbc::Src::kXXXX), row_scale_src);
            a_.OpMul(dxbc::Dest::R(grad_v_temp, 0b0001),
                     dxbc::Src::R(grad_v_temp, dxbc::Src::kXXXX), row_scale_src);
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

      const u32 aniso_taps_temp = register_gradient_aniso ? PushSystemTemp() : UINT32_MAX;
      if (register_gradient_aniso) {
        LoadRegisterGradientAnisoTaps(instr, grad_h_lod_temp, grad_v_temp, size_and_is_3d_temp,
                                      aniso_taps_temp);
      }
      if (tri_clamp && !tri_clamp_gradients) {
        const u32 tri_clamp_temp = PushSystemTemp();
        LoadTextureTriClamp(instr, tri_clamp_temp);
        a_.OpIf(true, dxbc::Src::R(tri_clamp_temp, dxbc::Src::kXXXX));
        TextureTriClampLOD(tri_clamp_temp, grad_h_lod_temp, 3);
        a_.OpEndIf();
        PopSystemTemp();
      }

      a_.OpMov(dxbc::Dest::R(system_temp_result_, used_result_nonzero_components),
               dxbc::Src::LF(0.0f));

      const u32 fetch_variant = GetFetchVariant();
      const bool is_never_signed = fetch_variant && !(fetch_variant & kTextureFetchPlainSignedBit);
      u32 is_signed_temp = PushSystemTemp();
      if (!is_never_signed) {
        a_.OpIEq(dxbc::Dest::R(is_signed_temp, used_result_nonzero_components),
                 dxbc::Src::R(signs_temp),
                 dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kSigned)));
      }

      u32 srv_selection_temp = bindless_resources_used_ ? PushSystemTemp() : UINT32_MAX;
      u32 result_first_component;
      rex::bit_scan_forward(used_result_nonzero_components, &result_first_component);
      dxbc::Src is_all_signed_src(dxbc::Src::R(is_signed_temp).Select(result_first_component));
      dxbc::Src is_any_signed_src(dxbc::Src::R(is_signed_temp).Select(result_first_component));
      if (is_never_signed) {
        is_all_signed_src = dxbc::Src::LU(0);
      } else if (used_result_nonzero_components != (1 << result_first_component)) {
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

      if (tri_clamp_gradients) {
        // Queries the LOD of the coordinates, so before they are snapped.
        TextureTriClampGradients(instr, coord_and_sampler_temp, size_and_is_3d_temp,
                                 grad_h_lod_temp, grad_v_temp, grad_component_count,
                                 grad_exponent_temp, sampler, is_all_signed_src,
                                 srv_selection_temp);
      }
      if (coordinate_snap) {
        SnapTextureCoordinates(instr, coord_and_sampler_temp, size_and_is_3d_temp);
      }
      if (!fetch_variant || instr.dimension == xenos::FetchOpDimension::kCube) {
        ClampTextureCoordinatesToBorder(instr, coord_and_sampler_temp, size_and_is_3d_temp);
      }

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

      const auto sample = [&](u32 result_temp, const dxbc::Src& srv, u32 srv_grad_component_count) {
        dxbc::Dest result_dest(dxbc::Dest::R(result_temp, used_result_nonzero_components));
        dxbc::Src coord_src(dxbc::Src::R(coord_and_sampler_temp));
        if (register_gradient_aniso) {
          SampleRegisterGradientAnisoTaps(result_temp, used_result_nonzero_components,
                                          coord_and_sampler_temp, srv, sampler, lod_src,
                                          grad_v_temp, aniso_taps_temp);
        } else if (grad_v_temp != UINT32_MAX) {
          REX_ASSERT(srv_grad_component_count != 0);
          a_.OpSampleD(result_dest, coord_src, 3, srv, sampler, dxbc::Src::R(grad_h_lod_temp),
                       dxbc::Src::R(grad_v_temp), srv_grad_component_count);
        } else {
          a_.OpSampleL(result_dest, coord_src, 3, srv, sampler, lod_src);
        }
      };

      if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
        REX_ASSERT((size_needed_components & 0b1000) == 0b1000);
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
        bool layer_lerp_needed = false;
        if (is_stacked) {
          srv_dimension = xenos::FetchOpDimension::k2D;
          srv_grad_component_count = 2;
          layer_lerp_needed = !volume_filter_always_point;
          a_.OpElse();
          dxbc::Dest layer_dest(dxbc::Dest::R(volume_temp, 0b1000));
          dxbc::Src layer_src(dxbc::Src::R(volume_temp, dxbc::Src::kWWWW));
          dxbc::Src layer_coord_src(dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ));
          a_.OpMov(layer_dest, layer_coord_src);
          if (layer_lerp_needed) {
            // Linear filtering blends the layers with their centers around the coordinate, without
            // its rounding offset.
            a_.OpAdd(
                layer_dest, layer_src,
                dxbc::Src::LF(coordinate_snap ? -0.5f : -0.5f - kTextureCoordinateRoundingOffset));
            if (!volume_filter_always_linear) {
              a_.OpMovC(layer_dest, dxbc::Src::R(volume_temp, dxbc::Src::kXXXX), layer_src,
                        layer_coord_src);
            }
          }
          // With the fraction exact, and without infinities and NaN.
          a_.OpMax(layer_dest, layer_src, dxbc::Src::LF(-static_cast<f32>(1 << 16)));
          a_.OpMin(layer_dest, layer_src, dxbc::Src::LF(static_cast<f32>(1 << 16)));
          if (layer_lerp_needed) {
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
        u32 layer_border_temp = UINT32_MAX;
        u32 layer_border_flags_temp = UINT32_MAX;
        if (is_stacked) {
          layer_border_temp = PushSystemTemp();
          layer_border_flags_temp = PushSystemTemp();
          a_.OpUBFE(dxbc::Dest::R(layer_border_flags_temp, 0b0001), dxbc::Src::LU(2),
                    dxbc::Src::LU(17), RequestTextureFetchConstantWord(tfetch_index, 0));
          a_.OpIEq(dxbc::Dest::R(layer_border_flags_temp, 0b0001),
                   dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kXXXX), dxbc::Src::LU(3));
          a_.OpUBFE(dxbc::Dest::R(layer_border_temp, 0b0001), dxbc::Src::LU(2), dxbc::Src::LU(0),
                    RequestTextureFetchConstantWord(tfetch_index, 5));
          a_.OpSwitch(dxbc::Src::R(layer_border_temp, dxbc::Src::kXXXX));
          a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BorderColor::k_ABGR_White)));
          a_.OpMov(dxbc::Dest::R(layer_border_temp), dxbc::Src::LF(1.0f));
          a_.OpBreak();
          a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BorderColor::k_ACBYCR_Black)));
          a_.OpMov(dxbc::Dest::R(layer_border_temp), dxbc::Src::LF(0.5f, 0.0f, 0.5f, 0.0f));
          a_.OpBreak();
          a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::BorderColor::k_ACBCRY_Black)));
          a_.OpMov(dxbc::Dest::R(layer_border_temp), dxbc::Src::LF(0.0f, 0.5f, 0.5f, 0.0f));
          a_.OpBreak();
          a_.OpDefault();
          a_.OpMov(dxbc::Dest::R(layer_border_temp), dxbc::Src::LF(0.0f));
          a_.OpBreak();
          a_.OpEndSwitch();
          // ForceBCWToMax makes W white.
          a_.OpAnd(dxbc::Dest::R(layer_border_flags_temp, 0b0010),
                   RequestTextureFetchConstantWord(tfetch_index, 5),
                   dxbc::Src::LU(UINT32_C(1) << 2));
          a_.OpMovC(dxbc::Dest::R(layer_border_temp, 0b1000),
                    dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kYYYY), dxbc::Src::LF(1.0f),
                    dxbc::Src::R(layer_border_temp, dxbc::Src::kWWWW));
        }
        for (u32 layer = 0; layer < (layer_lerp_needed ? 2u : 1u); ++layer) {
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
          if (!is_never_signed) {
            a_.OpIf(false, is_all_signed_src);
          }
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
            sample(layer_value_temp, srv_unsigned, srv_grad_component_count);
          }
          if (!is_never_signed) {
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
              sample(signed_temp, srv_signed, srv_grad_component_count);
              a_.OpMovC(dxbc::Dest::R(layer_value_temp, used_result_nonzero_components),
                        dxbc::Src::R(is_signed_temp), dxbc::Src::R(signed_temp),
                        dxbc::Src::R(layer_value_temp));
              PopSystemTemp();
            }
            a_.OpEndIf();
          }
          if (is_stacked) {
            a_.OpLT(dxbc::Dest::R(layer_border_flags_temp, 0b0010),
                    dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f));
            a_.OpGE(dxbc::Dest::R(layer_border_flags_temp, 0b0100),
                    dxbc::Src::R(coord_and_sampler_temp, dxbc::Src::kZZZZ),
                    dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ));
            a_.OpOr(dxbc::Dest::R(layer_border_flags_temp, 0b0010),
                    dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kYYYY),
                    dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kZZZZ));
            a_.OpAnd(dxbc::Dest::R(layer_border_flags_temp, 0b0010),
                     dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kYYYY),
                     dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kXXXX));
            a_.OpIf(true, dxbc::Src::R(layer_border_flags_temp, dxbc::Src::kYYYY));
            a_.OpMov(dxbc::Dest::R(layer_value_temp, used_result_nonzero_components),
                     dxbc::Src::R(layer_border_temp));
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

      if (aniso_taps_temp != UINT32_MAX) {
        PopSystemTemp();
      }
      if (grad_exponent_temp != UINT32_MAX) {
        PopSystemTemp();
      }
      if (grad_v_temp != UINT32_MAX) {
        PopSystemTemp();
      }
      if (grad_h_lod_temp != UINT32_MAX) {
        PopSystemTemp();
      }
    }

    PopSystemTemp();
    if (unnormalized_scale_temp != UINT32_MAX) {
      PopSystemTemp();
    }

    // Gamma is applied after filtering as host sampler filtering is outside translator control.
    if (instr.opcode == FetchOpcode::kTextureFetch) {
      REX_ASSERT(signs_temp != UINT32_MAX);
      for (u32 i = 0; i < 4 && !GetFetchVariant(); ++i) {
        if (!(used_result_nonzero_components & (1 << i))) {
          continue;
        }
        a_.OpSwitch(dxbc::Src::R(signs_temp).Select(i));
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kUnsignedBiased)));
        DecodeTextureUnsignedBiasedComponent(tfetch_index, i);
        a_.OpBreak();
        a_.OpCase(dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kGamma)));
        ConvertTextureGammaComponent(tfetch_index, i,
                                     instr.IsPointSamplingPossible(use_computed_lod));
        a_.OpBreak();
        a_.OpEndSwitch();
      }
      if (GetFetchVariant()) {
        ConvertPlainTextureFetch(tfetch_index, signs_temp,
                                 instr.IsPointSamplingPossible(use_computed_lod),
                                 used_result_nonzero_components);
      } else {
        ConvertTextureFixedPoint(tfetch_index, instr.IsPointSamplingPossible(use_computed_lod),
                                 used_result_nonzero_components);
      }
    }
    if (signs_temp != UINT32_MAX) {
      PopSystemTemp();
    }
  }

  if (size_and_is_3d_temp != UINT32_MAX) {
    PopSystemTemp();
  }

  if (instr.opcode == FetchOpcode::kTextureFetch && !GetFetchVariant()) {
    const u32 exp_adjust_temp = PushSystemTemp();
    dxbc::Dest exp_adjust_dest(dxbc::Dest::R(exp_adjust_temp, 0b0001));
    dxbc::Src exp_adjust_src(dxbc::Src::R(exp_adjust_temp, dxbc::Src::kXXXX));
    dxbc::Dest add_exponent_dest(dxbc::Dest::R(exp_adjust_temp, 0b0010));
    dxbc::Src add_exponent_src(dxbc::Src::R(exp_adjust_temp, dxbc::Src::kYYYY));
    a_.OpIBFE(exp_adjust_dest, dxbc::Src::LU(6), dxbc::Src::LU(13),
              RequestTextureFetchConstantWord(tfetch_index, 3));
    // The swizzle's constant 1 isn't biased.
    const u32 is_constant_temp = PushSystemTemp();
    dxbc::Src is_constant_src(dxbc::Src::R(is_constant_temp));
    a_.OpAnd(dxbc::Dest::R(is_constant_temp, used_result_nonzero_components),
             RequestTextureFetchConstantWord(tfetch_index, 3),
             dxbc::Src::LU(1 << 3, 1 << 6, 1 << 9, 1 << 12));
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

void DXBCShaderTranslator::DecodeTextureUnsignedBiasedComponent(u32 tfetch_index, u32 component) {
  dxbc::Dest value_dest(dxbc::Dest::R(system_temp_result_, 1 << component));
  dxbc::Src value_src(dxbc::Src::R(system_temp_result_).Select(component));
  const u32 half_temp = PushSystemTemp();
  dxbc::Src half_src(dxbc::Src::R(half_temp, dxbc::Src::kXXXX));
  a_.OpUBFE(dxbc::Dest::R(half_temp, 0b0001), dxbc::Src::LU(kTextureConversionFieldBits),
            dxbc::Src::LU(kTextureConversionFieldBits * component),
            LoadTextureConversionBits(tfetch_index));
  a_.OpIf(true, half_src);
  {
    a_.OpIShL(dxbc::Dest::R(half_temp, 0b0001), dxbc::Src::LU(1), half_src);
    a_.OpUToF(dxbc::Dest::R(half_temp, 0b0001), half_src);
    a_.OpMAd(dxbc::Dest::R(half_temp, 0b0010), half_src, dxbc::Src::LF(2.0f), dxbc::Src::LF(-1.0f));
    a_.OpMul(value_dest, value_src, dxbc::Src::R(half_temp, dxbc::Src::kYYYY));
    a_.OpAdd(value_dest, value_src, -half_src);
    a_.OpAdd(dxbc::Dest::R(half_temp, 0b0001), half_src, dxbc::Src::LF(-1.0f));
    a_.OpDiv(value_dest, value_src, half_src);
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
    a_.OpAdd(dxbc::Dest::R(piece_temp, 0b0001), value_src, dxbc::Src::LF(0.5f + 1.0f / 256.0f));
    a_.OpRoundNI(dxbc::Dest::R(piece_temp, 0b0001), piece_src);
    a_.OpMovC(value_dest, condition_src, piece_src, value_src);
  }
  a_.OpDiv(value_dest, value_src, dxbc::Src::LF(255.0f));
  PopSystemTemp();
}

void DXBCShaderTranslator::ConvertPlainTextureFetch(u32 tfetch_index, u32 signs_temp,
                                                    bool point_sampling_possible,
                                                    u32 result_components) {
  const u32 fetch_variant = GetFetchVariant();
  // Selected, as a branch per fetch would wait for its sample.
  dxbc::Dest result_dest(dxbc::Dest::R(system_temp_result_, result_components));
  dxbc::Src result_src(dxbc::Src::R(system_temp_result_));
  const u32 value_temp = PushSystemTemp();
  dxbc::Dest value_dest(dxbc::Dest::R(value_temp, result_components));
  dxbc::Src value_src(dxbc::Src::R(value_temp));
  const u32 condition_temp = PushSystemTemp();
  dxbc::Dest condition_dest(dxbc::Dest::R(condition_temp, result_components));
  dxbc::Src condition_src(dxbc::Src::R(condition_temp));
  if (fetch_variant & kTextureFetchPlainGammaBit) {
    a_.OpMov(value_dest, result_src);
    for (u32 i = 0; i < 4; ++i) {
      if (result_components & (1 << i)) {
        ConvertTextureGammaComponent(tfetch_index, i, point_sampling_possible);
      }
    }
    a_.OpIEq(condition_dest, dxbc::Src::R(signs_temp),
             dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kGamma)));
    a_.OpMovC(result_dest, condition_src, result_src, value_src);
  }
  if (fetch_variant & kTextureFetchPlainSignedBit) {
    a_.OpIEq(condition_dest, dxbc::Src::R(signs_temp),
             dxbc::Src::LU(std::to_underlying(xenos::TextureSign::kSigned)));
    a_.OpMovC(value_dest, condition_src, dxbc::Src::LF(kTexturePlainSignedSteps),
              dxbc::Src::LF(kTexturePlainSteps));
    a_.OpMul(value_dest, result_src, value_src);
    a_.OpRoundNE(value_dest, value_src);
    a_.OpMovC(condition_dest, condition_src, dxbc::Src::LF(1.0f / kTexturePlainSignedSteps),
              dxbc::Src::LF(1.0f / kTexturePlainSteps));
    a_.OpMul(value_dest, value_src, condition_src);
    a_.OpMax(value_dest, value_src, dxbc::Src::LF(-1.0f));
  } else {
    a_.OpMul(value_dest, result_src, dxbc::Src::LF(kTexturePlainSteps));
    a_.OpRoundNE(value_dest, value_src);
    a_.OpMul(value_dest, value_src, dxbc::Src::LF(1.0f / kTexturePlainSteps));
  }
  a_.OpAnd(dxbc::Dest::R(condition_temp, 0b0001), LoadTextureConversionBits(tfetch_index),
           dxbc::Src::LU(kTextureConversionFractionBit));
  a_.OpMovC(result_dest, dxbc::Src::R(condition_temp, dxbc::Src::kXXXX), value_src, result_src);
  PopSystemTemp(2);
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

  // Uniform, so branching.
  if_any_bits(kTextureConversionPointSampledBit - 1);
  a_.OpUBFE(field_dest, dxbc::Src::LU(kTextureConversionFieldBits),
            dxbc::Src::LU(0, kTextureConversionFieldBits, 2 * kTextureConversionFieldBits,
                          3 * kTextureConversionFieldBits),
            packed);
  if_any_bits(kTextureConversionFractionBit);
  {
    // As ConvertTextureFraction.
    const auto load_min_field = [&]() {
      a_.OpUShR(dxbc::Dest::R(scale_temp, 0b0001), packed,
                dxbc::Src::LU(kTextureConversionMinFieldShift));
    };
    const dxbc::Src min_field_src(dxbc::Src::R(scale_temp, dxbc::Src::kXXXX));
    if (point_sampling_possible) {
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
    a_.OpMax(result_dest, result_src, dxbc::Src::LF(-1.0f));
  }
  a_.OpElse();
  {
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
    PopSystemTemp(2);
  }
  a_.OpEndIf();
  a_.OpEndIf();
  PopSystemTemp(2);
}

void DXBCShaderTranslator::TextureFetchLOD(const ParsedTextureFetchInstruction& instr,
                                           const dxbc::Dest& lod_dest, const dxbc::Src& lod_src) {
  // The LOD bias of the fetch constant, in bits 12:21 of word 4, is stored multiplied by 32.
  a_.OpIBFE(lod_dest, dxbc::Src::LU(10), dxbc::Src::LU(12),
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

void DXBCShaderTranslator::LoadTextureTriClamp(const ParsedTextureFetchInstruction& instr,
                                               u32 tri_clamp_temp) {
  const u32 tfetch_index = instr.operands[1].storage_index;
  dxbc::Dest value_dest(dxbc::Dest::R(tri_clamp_temp, 0b0001));
  dxbc::Src value_src(dxbc::Src::R(tri_clamp_temp, dxbc::Src::kXXXX));
  a_.OpUBFE(value_dest, dxbc::Src::LU(kTextureTriClampBits), dxbc::Src::LU(kTextureTriClampShift),
            RequestTextureFetchConstantWord(tfetch_index, 5));
  if (instr.attributes.mip_filter == xenos::TextureFilter::kUseFetchConst) {
    dxbc::Dest linear_dest(dxbc::Dest::R(tri_clamp_temp, 0b0010));
    dxbc::Src linear_src(dxbc::Src::R(tri_clamp_temp, dxbc::Src::kYYYY));
    a_.OpUBFE(linear_dest, dxbc::Src::LU(kTextureMipFilterBits),
              dxbc::Src::LU(kTextureMipFilterShift),
              RequestTextureFetchConstantWord(tfetch_index, 3));
    a_.OpIEq(linear_dest, linear_src,
             dxbc::Src::LU(std::to_underlying(xenos::TextureFilter::kLinear)));
    a_.OpAnd(value_dest, value_src, linear_src);
  }
}

void DXBCShaderTranslator::TextureTriClampLOD(u32 tri_clamp_temp, u32 lod_temp, u32 lod_component) {
  // The scale is 1 + x / 2 but for the last one, and the offset is (scale - 1) / 2.
  static_assert(kTextureTriClampScales == std::array<f32, 4>{1.0f, 1.5f, 2.0f, 4.0f});
  static_assert(kTextureTriClampOffsets == std::array<f32, 4>{0.0f, 0.25f, 0.5f, 1.5f});
  dxbc::Dest offset_dest(dxbc::Dest::R(tri_clamp_temp, 0b0001));
  dxbc::Src offset_src(dxbc::Src::R(tri_clamp_temp, dxbc::Src::kXXXX));
  dxbc::Dest scale_dest(dxbc::Dest::R(tri_clamp_temp, 0b0010));
  dxbc::Src scale_src(dxbc::Src::R(tri_clamp_temp, dxbc::Src::kYYYY));
  dxbc::Dest level_dest(dxbc::Dest::R(tri_clamp_temp, 0b0100));
  dxbc::Src level_src(dxbc::Src::R(tri_clamp_temp, dxbc::Src::kZZZZ));
  dxbc::Dest weight_dest(dxbc::Dest::R(tri_clamp_temp, 0b1000));
  dxbc::Src weight_src(dxbc::Src::R(tri_clamp_temp, dxbc::Src::kWWWW));
  dxbc::Src lod_src(dxbc::Src::R(lod_temp).Select(lod_component));
  a_.OpUToF(scale_dest, offset_src);
  a_.OpMAd(scale_dest, scale_src, dxbc::Src::LF(0.5f), dxbc::Src::LF(1.0f));
  a_.OpIEq(offset_dest, offset_src, dxbc::Src::LU(3));
  a_.OpMovC(scale_dest, offset_src, dxbc::Src::LF(kTextureTriClampScales[3]), scale_src);
  a_.OpMAd(offset_dest, scale_src, dxbc::Src::LF(0.5f), dxbc::Src::LF(-0.5f));
  a_.OpRoundNI(level_dest, lod_src);
  a_.OpAdd(weight_dest, lod_src, -level_src);
  a_.OpMul(weight_dest, weight_src, scale_src);
  a_.OpAdd(weight_dest, weight_src, -offset_src, true);
  a_.OpAdd(dxbc::Dest::R(lod_temp, 1 << lod_component), level_src, weight_src);
}

void DXBCShaderTranslator::TextureTriClampGradients(
    const ParsedTextureFetchInstruction& instr, u32 coord_and_sampler_temp, u32 size_and_is_3d_temp,
    u32 grad_h_temp, u32 grad_v_temp, u32 grad_component_count, u32 grad_exponent_temp,
    const dxbc::Src& sampler, const dxbc::Src& is_all_signed, u32 srv_selection_temp) {
  const u32 tfetch_index = instr.operands[1].storage_index;
  const u32 tri_clamp_temp = PushSystemTemp();
  LoadTextureTriClamp(instr, tri_clamp_temp);
  a_.OpIf(true, dxbc::Src::R(tri_clamp_temp, dxbc::Src::kXXXX));
  const u32 scale_temp = PushSystemTemp();
  const u32 lod_temp = PushSystemTemp();

  // Texels per unit of the coordinates.
  switch (instr.dimension) {
    case xenos::FetchOpDimension::k1D:
      // The width of the rows of a wide 1D texture.
      a_.OpMovC(dxbc::Dest::R(scale_temp, 0b0001),
                dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
                dxbc::Src::LF(static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight)),
                dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kXXXX));
      a_.OpMov(dxbc::Dest::R(scale_temp, 0b0010), dxbc::Src::LF(0.0f));
      break;
    case xenos::FetchOpDimension::k2D:
      a_.OpMov(dxbc::Dest::R(scale_temp, 0b0011), dxbc::Src::R(size_and_is_3d_temp));
      break;
    case xenos::FetchOpDimension::k3DOrStacked:
      // Between the layers of a stacked texture, the LOD doesn't change.
      a_.OpMov(dxbc::Dest::R(scale_temp, 0b0011), dxbc::Src::R(size_and_is_3d_temp));
      a_.OpMovC(dxbc::Dest::R(scale_temp, 0b0100),
                dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW),
                dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kZZZZ), dxbc::Src::LF(0.0f));
      break;
    case xenos::FetchOpDimension::kCube:
      a_.OpMov(dxbc::Dest::R(scale_temp, 0b0011),
               dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kXXXX));
      break;
  }

  // The isotropic LOD of each gradient in Z and W, with the larger one in X.
  const u32 grad_mask = (1 << grad_component_count) - 1;
  const u32 texels_temp = PushSystemTemp();
  for (u32 i = 0; i < 2; ++i) {
    a_.OpMul(dxbc::Dest::R(texels_temp, grad_mask), dxbc::Src::R(i ? grad_v_temp : grad_h_temp),
             dxbc::Src::R(scale_temp));
    dxbc::Dest square_dest(dxbc::Dest::R(lod_temp, 0b0100 << i));
    if (grad_component_count == 3) {
      a_.OpDP3(square_dest, dxbc::Src::R(texels_temp), dxbc::Src::R(texels_temp));
    } else {
      a_.OpDP2(square_dest, dxbc::Src::R(texels_temp), dxbc::Src::R(texels_temp));
    }
  }
  PopSystemTemp();
  dxbc::Dest lod_dest(dxbc::Dest::R(lod_temp, 0b0001));
  dxbc::Src lod_src(dxbc::Src::R(lod_temp, dxbc::Src::kXXXX));
  a_.OpLog(dxbc::Dest::R(lod_temp, 0b1100), dxbc::Src::R(lod_temp));
  a_.OpMul(dxbc::Dest::R(lod_temp, 0b1100), dxbc::Src::R(lod_temp), dxbc::Src::LF(0.5f));
  a_.OpMax(lod_dest, dxbc::Src::R(lod_temp, dxbc::Src::kZZZZ),
           dxbc::Src::R(lod_temp, dxbc::Src::kWWWW));

  // Implicit derivatives take the LOD of the host, which may be anisotropic, moved by what the
  // biases change in the isotropic one. A 1D texture has no anisotropy, and the derivatives of the
  // layers of a cube map aren't those across its faces.
  if (!instr.attributes.use_register_gradients && instr.dimension != xenos::FetchOpDimension::k1D &&
      instr.dimension != xenos::FetchOpDimension::kCube) {
    REX_ASSERT(grad_exponent_temp != UINT32_MAX);
    a_.OpAdd(dxbc::Dest::R(lod_temp, 0b1100), dxbc::Src::R(lod_temp),
             -dxbc::Src::R(grad_exponent_temp, 0b01000000));
    a_.OpMax(dxbc::Dest::R(lod_temp, 0b0100), dxbc::Src::R(lod_temp, dxbc::Src::kZZZZ),
             dxbc::Src::R(lod_temp, dxbc::Src::kWWWW));
    a_.OpAdd(lod_dest, lod_src, -dxbc::Src::R(lod_temp, dxbc::Src::kZZZZ));
    const bool may_be_stacked = instr.dimension == xenos::FetchOpDimension::k3DOrStacked;
    if (may_be_stacked) {
      a_.OpIf(true, dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
    }
    for (u32 is_stacked = 0; is_stacked < (may_be_stacked ? 2u : 1u); ++is_stacked) {
      if (is_stacked) {
        a_.OpElse();
      }
      const xenos::FetchOpDimension srv_dimension =
          is_stacked ? xenos::FetchOpDimension::k2D : instr.dimension;
      const u32 bindings[] = {FindOrAddTextureBinding(tfetch_index, srv_dimension, false),
                              FindOrAddTextureBinding(tfetch_index, srv_dimension, true)};
      // `lod` returns the unclamped LOD in Y.
      dxbc::Dest host_lod_dest(dxbc::Dest::R(lod_temp, 0b0010));
      dxbc::Src coord_src(dxbc::Src::R(coord_and_sampler_temp));
      if (bindless_resources_used_) {
        if (cbuffer_index_descriptor_indices_ == kBindingIndexUnallocated) {
          cbuffer_index_descriptor_indices_ = cbuffer_count_++;
        }
        const auto descriptor_index = [&](u32 binding) {
          const u32 index = texture_bindings_[binding].bindless_descriptor_index;
          return dxbc::Src::CB(cbuffer_index_descriptor_indices_,
                               std::to_underlying(CbufferRegister::kDescriptorIndices), index >> 2)
              .Select(index & 3);
        };
        a_.OpMovC(dxbc::Dest::R(srv_selection_temp, 0b1000), is_all_signed,
                  descriptor_index(bindings[1]), descriptor_index(bindings[0]));
        a_.OpLOD(host_lod_dest, coord_src, 3,
                 dxbc::Src::T(GetBindlessTextureSRVIndex(srv_dimension),
                              dxbc::Index(srv_selection_temp, 3), dxbc::Src::kYYYY),
                 sampler);
      } else {
        a_.OpIf(true, is_all_signed);
        for (u32 i = 0; i < 2; ++i) {
          if (i) {
            a_.OpElse();
          }
          const u32 binding = bindings[1 - i];
          a_.OpLOD(
              host_lod_dest, coord_src, 3,
              dxbc::Src::T(texture_bindings_[binding].bindful_srv_index,
                           std::to_underlying(SRVMainRegister::kBindfulTexturesStart) + binding,
                           dxbc::Src::kYYYY),
              sampler);
        }
        a_.OpEndIf();
      }
    }
    if (may_be_stacked) {
      a_.OpEndIf();
    }
    a_.OpAdd(lod_dest, lod_src, dxbc::Src::R(lod_temp, dxbc::Src::kYYYY));
  }

  // The gradients scaled by GetTriClampGradientScale. Zero, infinite and NaN ones keep their scale.
  a_.OpMax(lod_dest, lod_src, dxbc::Src::LF(-kTextureTriClampGradientLODMax));
  a_.OpMin(lod_dest, lod_src, dxbc::Src::LF(kTextureTriClampGradientLODMax));
  a_.OpMov(dxbc::Dest::R(lod_temp, 0b0010), lod_src);
  TextureTriClampLOD(tri_clamp_temp, lod_temp, 0);
  a_.OpAdd(lod_dest, lod_src, -dxbc::Src::R(lod_temp, dxbc::Src::kYYYY));
  a_.OpExp(lod_dest, lod_src);
  a_.OpMul(dxbc::Dest::R(grad_h_temp, grad_mask), dxbc::Src::R(grad_h_temp), lod_src);
  a_.OpMul(dxbc::Dest::R(grad_v_temp, grad_mask), dxbc::Src::R(grad_v_temp), lod_src);
  PopSystemTemp(2);
  a_.OpEndIf();
  PopSystemTemp();
}

void DXBCShaderTranslator::LoadUnnormalizedCoordinateScale(u32 tfetch_index, u32 axes,
                                                           u32 size_temp, u32 scale_temp) {
  dxbc::Dest scale_dest(dxbc::Dest::R(scale_temp, axes));
  dxbc::Src scale_src(dxbc::Src::R(scale_temp));
  // The clamp modes of the axes in bits 10:12, 13:15 and 16:18 of word 0.
  a_.OpUBFE(scale_dest, dxbc::Src::LU(3), dxbc::Src::LU(10, 13, 16, 0),
            RequestTextureFetchConstantWord(tfetch_index, 0));
  a_.OpUShR(scale_dest, dxbc::Src::LU(xenos::kUnnormalizedCoordinateClampModes), scale_src);
  a_.OpAnd(scale_dest, scale_src, dxbc::Src::LU(1));
  a_.OpMovC(scale_dest, scale_src, dxbc::Src::LF(1.0f), dxbc::Src::R(size_temp));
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
  const auto filter_is_linear = [&](xenos::TextureFilter filter, u32 bit, u32 component) {
    if (filter != xenos::TextureFilter::kUseFetchConst) {
      return dxbc::Src::LU(static_cast<u32>(filter == xenos::TextureFilter::kLinear));
    }
    a_.OpUBFE(dxbc::Dest::R(volume_temp, 1 << component), dxbc::Src::LU(1), dxbc::Src::LU(bit),
              RequestTextureFetchConstantWord(instr.operands[1].storage_index, 4));
    return dxbc::Src::R(volume_temp).Select(component);
  };
  const dxbc::Src min_filter_is_linear = filter_is_linear(instr.attributes.vol_min_filter, 1, 2);
  const dxbc::Src mag_filter_is_linear = filter_is_linear(instr.attributes.vol_mag_filter, 0, 3);
  a_.OpLT(is_linear_dest, dxbc::Src::LF(0.0f), lod_src);
  a_.OpMovC(is_linear_dest, is_minified_src, min_filter_is_linear, mag_filter_is_linear);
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
  // The nearest of the levels in bits 2:5 to 6:9 of word 4.
  a_.OpUBFE(dxbc::Dest::R(level_temp, 0b0011), dxbc::Src::LU(4), dxbc::Src::LU(2, 6, 0, 0),
            RequestTextureFetchConstantWord(tfetch_index, 4));
  a_.OpUToF(dxbc::Dest::R(level_temp, 0b0011), dxbc::Src::R(level_temp));
  if (instr.attributes.mip_filter == xenos::TextureFilter::kBaseMap) {
    a_.OpMov(level_dest, min_level_src);
  } else {
    a_.OpMax(max_level_dest, max_level_src, min_level_src);
    a_.OpMax(level_dest, dxbc::Src::R(volume_temp, dxbc::Src::kYYYY), min_level_src);
    a_.OpMin(level_dest, level_src, max_level_src);
    a_.OpAdd(level_dest, level_src, dxbc::Src::LF(0.5f));
    a_.OpRoundNI(level_dest, level_src);
    if (instr.attributes.mip_filter == xenos::TextureFilter::kUseFetchConst) {
      a_.OpUBFE(depth_dest, dxbc::Src::LU(kTextureMipFilterBits),
                dxbc::Src::LU(kTextureMipFilterShift),
                RequestTextureFetchConstantWord(tfetch_index, 3));
      a_.OpIEq(depth_dest, depth_src,
               dxbc::Src::LU(std::to_underlying(xenos::TextureFilter::kBaseMap)));
      a_.OpMovC(level_dest, depth_src, min_level_src, level_src);
    }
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
  a_.OpUBFE(scratch_dest, dxbc::Src::LU(3), dxbc::Src::LU(16),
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
  // The host texels of the axes, a row of a wide 1D texture.
  if (instr.dimension == xenos::FetchOpDimension::k1D) {
    a_.OpMovC(size_host_dest, is_3d_src,
              dxbc::Src::LF(static_cast<f32>(xenos::kTexture2DCubeMaxWidthHeight)),
              dxbc::Src::R(size_and_is_3d_temp));
  } else {
    a_.OpMov(size_host_dest, dxbc::Src::R(size_and_is_3d_temp));
    if (draw_resolution_scale_x_ > 1 || draw_resolution_scale_y_ > 1) {
      a_.OpAnd(dxbc::Dest::R(scratch_temp, 0b0001),
               LoadSystemConstant(SystemConstants::Index::kTexturesResolutionScaled,
                                  offsetof(SystemConstants, textures_resolution_scaled),
                                  dxbc::Src::kXXXX),
               dxbc::Src::LU(UINT32_C(1) << tfetch_index));
      a_.OpIf(true, dxbc::Src::R(scratch_temp, dxbc::Src::kXXXX));
      a_.OpMul(dxbc::Dest::R(size_host_temp, 0b0011), size_host_src,
               dxbc::Src::LF(static_cast<f32>(draw_resolution_scale_x_),
                             static_cast<f32>(draw_resolution_scale_y_), 1.0f, 1.0f));
      a_.OpEndIf();
    }
  }
  // In fractions of a texel.
  a_.OpMul(size_host_dest, size_host_src, dxbc::Src::LF(kTextureCoordinateFractions));
  a_.OpMul(texels_dest, dxbc::Src::R(coord_temp), size_host_src);
  if (may_be_stacked) {
    // The layers of a stacked texture aren't normalized.
    a_.OpMul(dxbc::Dest::R(scratch_temp, 0b0100), dxbc::Src::R(coord_temp),
             dxbc::Src::LF(kTextureCoordinateFractions));
    a_.OpMovC(dxbc::Dest::R(texels_temp, 0b0100), is_3d_src, texels_src, scratch_src);
  }
  constexpr f32 kFractionsMax = kTextureCoordinateMax * kTextureCoordinateFractions;
  a_.OpMin(texels_dest, texels_src, dxbc::Src::LF(kFractionsMax));
  a_.OpMax(texels_dest, texels_src, dxbc::Src::LF(-kFractionsMax));
  // The error with the sign of the coordinate.
  const u32 error_temp = PushSystemTemp();
  dxbc::Dest error_dest(dxbc::Dest::R(error_temp, axes));
  dxbc::Src error_src(dxbc::Src::R(error_temp));
  a_.OpMul(error_dest, size_host_src, dxbc::Src::LF(kTextureCoordinateInterpolationError));
  a_.OpAnd(scratch_dest, texels_src, dxbc::Src::LU(UINT32_C(1) << 31));
  a_.OpOr(error_dest, error_src, scratch_src);
  a_.OpAdd(texels_dest, texels_src, error_src);
  PopSystemTemp();
  a_.OpRoundZ(texels_dest, texels_src);
  a_.OpAdd(scratch_dest, texels_src,
           dxbc::Src::LF(kTextureCoordinateRoundingOffset * kTextureCoordinateFractions));
  a_.OpDiv(dxbc::Dest::R(coord_temp, axes), scratch_src, size_host_src);
  if (may_be_stacked) {
    a_.OpMul(dxbc::Dest::R(texels_temp, 0b0100), texels_src,
             dxbc::Src::LF(1.0f / kTextureCoordinateFractions));
    a_.OpMovC(dxbc::Dest::R(coord_temp, 0b0100), is_3d_src, dxbc::Src::R(coord_temp), texels_src);
  }
  PopSystemTemp(3);
}

void DXBCShaderTranslator::ClampTextureCoordinatesToBorder(
    const ParsedTextureFetchInstruction& instr, u32 coord_temp, u32 size_and_is_3d_temp) {
  const bool is_cube = instr.dimension == xenos::FetchOpDimension::kCube;
  const u32 axes =
      is_cube ? 0b0011 : (1 << xenos::GetFetchOpDimensionComponentCount(instr.dimension)) - 1;
  dxbc::Dest coord_dest(dxbc::Dest::R(coord_temp, axes));
  dxbc::Src coord_src(dxbc::Src::R(coord_temp));
  if (is_cube) {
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
  // The clamp modes of the axes in bits 10:12, 13:15 and 16:18 of word 0.
  a_.OpUBFE(mode_dest, dxbc::Src::LU(3), dxbc::Src::LU(10, 13, 16, 0),
            RequestTextureFetchConstantWord(instr.operands[1].storage_index, 0));
  if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
    // The clamp mode of the layers of a stacked texture is applied to their indices.
    a_.OpAnd(dxbc::Dest::R(mode_temp, 0b0100), mode_src,
             dxbc::Src::R(size_and_is_3d_temp, dxbc::Src::kWWWW));
  }
  a_.OpDiv(texel_dest, dxbc::Src::LF(1.0f), dxbc::Src::R(size_and_is_3d_temp));
  // kMirrorClampToHalfway and kMirrorClampToBorder. Nothing before the center of the first texel,
  // where the filter would take the border.
  a_.OpAnd(condition_dest, mode_src, dxbc::Src::LU(0b101));
  a_.OpIEq(condition_dest, condition_src, dxbc::Src::LU(0b101));
  a_.OpMul(clamped_dest, texel_src, dxbc::Src::LF(0.5f));
  a_.OpMax(clamped_dest, coord_src.Abs(), clamped_src);
  a_.OpMovC(coord_dest, condition_src, clamped_src, coord_src);
  // kClampToHalfway and kMirrorClampToHalfway. Point sampling takes the last texel.
  a_.OpAnd(condition_dest, mode_src, dxbc::Src::LU(0b110));
  a_.OpIEq(condition_dest, condition_src, dxbc::Src::LU(0b100));
  a_.OpMAd(texel_dest, texel_src, dxbc::Src::LF(-kTextureCoordinateRoundingOffset),
           dxbc::Src::LF(1.0f));
  a_.OpMin(clamped_dest, coord_src, texel_src);
  a_.OpMax(clamped_dest, clamped_src, dxbc::Src::LF(0.0f));
  a_.OpMovC(coord_dest, condition_src, clamped_src, coord_src);
  PopSystemTemp(4);
}

void DXBCShaderTranslator::LoadRegisterGradientAnisoTaps(const ParsedTextureFetchInstruction& instr,
                                                         u32 grad_h_lod_temp, u32 grad_v_temp,
                                                         u32 size_temp, u32 taps_temp) {
  const u32 tfetch_index = instr.operands[1].storage_index;
  constexpr u32 kXYXY = 0b01000100;
  const u32 texels_temp = PushSystemTemp();
  const u32 lengths_temp = PushSystemTemp();
  const u32 logs_temp = PushSystemTemp();
  dxbc::Src texels(dxbc::Src::R(texels_temp));
  dxbc::Src major_length(dxbc::Src::R(lengths_temp, dxbc::Src::kXXXX));
  dxbc::Src minor_length(dxbc::Src::R(lengths_temp, dxbc::Src::kYYYY));
  dxbc::Src length_min(dxbc::Src::LF(kRegisterGradientAnisoLengthMin));
  dxbc::Dest lod_dest(dxbc::Dest::R(grad_h_lod_temp, 0b1000));
  dxbc::Src lod_src(dxbc::Src::R(grad_h_lod_temp, dxbc::Src::kWWWW));

  // The maximum tap count and its logarithm. Disabled and 1:1 take one tap, up to 16:1.
  dxbc::Src max_tap_count(dxbc::Src::R(logs_temp, dxbc::Src::kZZZZ));
  dxbc::Src max_tap_count_log2(dxbc::Src::R(logs_temp, dxbc::Src::kWWWW));
  if (instr.attributes.aniso_filter == xenos::AnisoFilter::kUseFetchConst) {
    dxbc::Dest log2_dest(dxbc::Dest::R(logs_temp, 0b1000));
    a_.OpUBFE(log2_dest, dxbc::Src::LU(3), dxbc::Src::LU(25),
              RequestTextureFetchConstantWord(tfetch_index, 3));
    a_.OpUMax(log2_dest, max_tap_count_log2,
              dxbc::Src::LU(std::to_underlying(xenos::AnisoFilter::kMax11)));
    a_.OpUMin(log2_dest, max_tap_count_log2,
              dxbc::Src::LU(std::to_underlying(xenos::AnisoFilter::kMax161)));
    a_.OpIAdd(log2_dest, max_tap_count_log2, dxbc::Src::LI(-1));
    a_.OpIShL(dxbc::Dest::R(logs_temp, 0b0100), dxbc::Src::LU(1), max_tap_count_log2);
    a_.OpUToF(dxbc::Dest::R(logs_temp, 0b1100), dxbc::Src::R(logs_temp));
  } else {
    const u32 max_tap_count_log2_value =
        std::clamp(std::to_underlying(instr.attributes.aniso_filter),
                   std::to_underlying(xenos::AnisoFilter::kMax11),
                   std::to_underlying(xenos::AnisoFilter::kMax161)) -
        1;
    max_tap_count = dxbc::Src::LF(static_cast<f32>(UINT32_C(1) << max_tap_count_log2_value));
    max_tap_count_log2 = dxbc::Src::LF(static_cast<f32>(max_tap_count_log2_value));
  }

  // The major axis is the longer gradient in texels, the minor one the height of their
  // parallelogram over it.
  a_.OpMul(dxbc::Dest::R(texels_temp, 0b0011), dxbc::Src::R(grad_h_lod_temp),
           dxbc::Src::R(size_temp));
  a_.OpMul(dxbc::Dest::R(texels_temp, 0b1100), dxbc::Src::R(grad_v_temp, kXYXY),
           dxbc::Src::R(size_temp, kXYXY));
  a_.OpDP2(dxbc::Dest::R(lengths_temp, 0b0001), texels, texels);
  a_.OpDP2(dxbc::Dest::R(lengths_temp, 0b0010), dxbc::Src::R(texels_temp, 0b1110),
           dxbc::Src::R(texels_temp, 0b1110));
  a_.OpSqRt(dxbc::Dest::R(lengths_temp, 0b0011), dxbc::Src::R(lengths_temp));
  a_.OpGE(dxbc::Dest::R(lengths_temp, 0b0100), major_length, minor_length);
  a_.OpMovC(dxbc::Dest::R(grad_v_temp, 0b0011), dxbc::Src::R(lengths_temp, dxbc::Src::kZZZZ),
            dxbc::Src::R(grad_h_lod_temp), dxbc::Src::R(grad_v_temp));
  a_.OpMax(dxbc::Dest::R(lengths_temp, 0b0001), major_length, length_min);
  a_.OpMax(dxbc::Dest::R(lengths_temp, 0b0001), major_length, minor_length);
  a_.OpMul(dxbc::Dest::R(texels_temp, 0b0011), texels, dxbc::Src::R(texels_temp, 0b1011));
  a_.OpAdd(dxbc::Dest::R(lengths_temp, 0b0010), dxbc::Src::R(texels_temp, dxbc::Src::kXXXX),
           -dxbc::Src::R(texels_temp, dxbc::Src::kYYYY));
  a_.OpDiv(dxbc::Dest::R(lengths_temp, 0b0010), minor_length.Abs(), major_length);
  a_.OpMax(dxbc::Dest::R(lengths_temp, 0b0010), minor_length, length_min);

  // log2(major) - log2(anisotropy), at least log2(minor) plus the aniso bias unless that is above
  // log2(major), in 1/64 steps, then the LOD biases.
  dxbc::Src major_log2(dxbc::Src::R(logs_temp, dxbc::Src::kXXXX));
  dxbc::Dest aniso_lod_dest(dxbc::Dest::R(logs_temp, 0b0010));
  dxbc::Src aniso_lod_src(dxbc::Src::R(logs_temp, dxbc::Src::kYYYY));
  dxbc::Dest scratch_dest(dxbc::Dest::R(lengths_temp, 0b0100));
  dxbc::Src scratch_src(dxbc::Src::R(lengths_temp, dxbc::Src::kZZZZ));
  a_.OpLog(dxbc::Dest::R(logs_temp, 0b0011), dxbc::Src::R(lengths_temp));
  a_.OpUBFE(scratch_dest, dxbc::Src::LU(kRegisterGradientAnisoBiasBits),
            dxbc::Src::LU(kRegisterGradientAnisoBiasShift),
            RequestTextureFetchConstantWord(tfetch_index, 5));
  a_.OpUToF(scratch_dest, scratch_src);
  a_.OpMul(scratch_dest, scratch_src, dxbc::Src::LF(kRegisterGradientAnisoBiasScale));
  a_.OpAdd(aniso_lod_dest, aniso_lod_src, scratch_src);
  a_.OpMin(aniso_lod_dest, major_log2, aniso_lod_src);
  a_.OpAdd(scratch_dest, major_log2, -max_tap_count_log2);
  a_.OpMax(aniso_lod_dest, scratch_src, aniso_lod_src);
  a_.OpMul(aniso_lod_dest, aniso_lod_src, dxbc::Src::LF(kRegisterGradientAnisoLODSteps));
  a_.OpRoundNI(aniso_lod_dest, aniso_lod_src);
  a_.OpMul(aniso_lod_dest, aniso_lod_src, dxbc::Src::LF(1.0f / kRegisterGradientAnisoLODSteps));
  a_.OpAdd(lod_dest, aniso_lod_src, lod_src);

  // The axis ratio, the major axis and the difference of the axes rounded up to powers of two.
  dxbc::Dest taps_dest(dxbc::Dest::R(taps_temp, 0b0111));
  dxbc::Src taps_src(dxbc::Src::R(taps_temp));
  dxbc::Dest round_dest(dxbc::Dest::R(texels_temp, 0b0111));
  a_.OpDiv(dxbc::Dest::R(taps_temp, 0b0001), major_length, minor_length);
  a_.OpMov(dxbc::Dest::R(taps_temp, 0b0010), major_length);
  a_.OpAdd(dxbc::Dest::R(taps_temp, 0b0100), major_length, -minor_length);
  a_.OpMax(taps_dest, taps_src, length_min);
  a_.OpAnd(round_dest, taps_src, dxbc::Src::LU(0x007FFFFF));
  a_.OpMovC(round_dest, texels, dxbc::Src::LU(0x00800000), dxbc::Src::LU(0));
  a_.OpAnd(taps_dest, taps_src, dxbc::Src::LU(0x7F800000));
  a_.OpIAdd(taps_dest, taps_src, texels);

  // With the aniso walk bit of word 4 for the LOD, mag at most 0 and min above, the ratio of taps,
  // at most the anisotropy and the major axis, otherwise one.
  dxbc::Dest count_dest(dxbc::Dest::R(taps_temp, 0b0001));
  dxbc::Src count_src(dxbc::Src::R(taps_temp, dxbc::Src::kXXXX));
  a_.OpMin(count_dest, count_src, dxbc::Src::R(taps_temp, dxbc::Src::kYYYY));
  a_.OpMax(count_dest, count_src, dxbc::Src::LF(1.0f));
  a_.OpMin(count_dest, count_src, max_tap_count);
  a_.OpLT(scratch_dest, dxbc::Src::LF(0.0f), lod_src);
  a_.OpMovC(scratch_dest, scratch_src,
            dxbc::Src::LU(UINT32_C(1) << kRegisterGradientAnisoMinWalkShift),
            dxbc::Src::LU(UINT32_C(1) << kRegisterGradientAnisoMagWalkShift));
  a_.OpAnd(scratch_dest, scratch_src, RequestTextureFetchConstantWord(tfetch_index, 4));
  a_.OpMovC(count_dest, scratch_src, count_src, dxbc::Src::LF(1.0f));
  a_.OpDiv(dxbc::Dest::R(taps_temp, 0b0010), dxbc::Src::LF(1.0f), count_src);

  // The taps cover min(major, 2 * (major - minor) rounded up to a power of two).
  dxbc::Dest fraction_dest(dxbc::Dest::R(taps_temp, 0b0100));
  dxbc::Src fraction_src(dxbc::Src::R(taps_temp, dxbc::Src::kZZZZ));
  a_.OpAdd(fraction_dest, fraction_src, fraction_src);
  a_.OpDiv(fraction_dest, fraction_src, major_length);
  a_.OpMin(fraction_dest, fraction_src, dxbc::Src::LF(1.0f));
  PopSystemTemp(3);
}

void DXBCShaderTranslator::SampleRegisterGradientAnisoTaps(u32 result_temp, u32 result_components,
                                                           u32 coord_temp, const dxbc::Src& srv,
                                                           const dxbc::Src& sampler,
                                                           const dxbc::Src& lod,
                                                           u32 major_axis_temp, u32 taps_temp) {
  const u32 sum_temp = PushSystemTemp();
  // The coordinates of the tap in X to Z and its index in W.
  const u32 tap_temp = PushSystemTemp();
  const u32 sample_temp = PushSystemTemp();
  dxbc::Dest sum_dest(dxbc::Dest::R(sum_temp, result_components));
  dxbc::Dest index_dest(dxbc::Dest::R(tap_temp, 0b1000));
  dxbc::Src index_src(dxbc::Src::R(tap_temp, dxbc::Src::kWWWW));
  dxbc::Dest offset_dest(dxbc::Dest::R(tap_temp, 0b0100));
  dxbc::Src offset_src(dxbc::Src::R(tap_temp, dxbc::Src::kZZZZ));
  dxbc::Src tap_count_rcp(dxbc::Src::R(taps_temp, dxbc::Src::kYYYY));
  a_.OpMov(sum_dest, dxbc::Src::LF(0.0f));
  a_.OpMov(index_dest, dxbc::Src::LF(0.0f));
  a_.OpLoop();
  {
    a_.OpLT(offset_dest, index_src, dxbc::Src::R(taps_temp, dxbc::Src::kXXXX));
    a_.OpIf(false, offset_src);
    a_.OpBreak();
    a_.OpEndIf();
    // Centered on its share of the covered part.
    a_.OpAdd(offset_dest, index_src, dxbc::Src::LF(0.5f));
    a_.OpMul(offset_dest, offset_src, tap_count_rcp);
    a_.OpAdd(offset_dest, offset_src, dxbc::Src::LF(-0.5f));
    a_.OpMul(offset_dest, offset_src, dxbc::Src::R(taps_temp, dxbc::Src::kZZZZ));
    a_.OpMul(dxbc::Dest::R(tap_temp, 0b0011), dxbc::Src::R(major_axis_temp), offset_src);
    a_.OpAdd(dxbc::Dest::R(tap_temp, 0b0011), dxbc::Src::R(coord_temp), dxbc::Src::R(tap_temp));
    a_.OpMov(offset_dest, dxbc::Src::LF(0.0f));
    a_.OpSampleL(dxbc::Dest::R(sample_temp, result_components), dxbc::Src::R(tap_temp), 3, srv,
                 sampler, lod);
    a_.OpAdd(sum_dest, dxbc::Src::R(sum_temp), dxbc::Src::R(sample_temp));
    a_.OpAdd(index_dest, index_src, dxbc::Src::LF(1.0f));
  }
  a_.OpEndLoop();
  a_.OpMul(dxbc::Dest::R(result_temp, result_components), dxbc::Src::R(sum_temp), tap_count_rcp);
  PopSystemTemp(3);
}

void DXBCShaderTranslator::TextureBorderColorFrac(const ParsedTextureFetchInstruction& instr) {
  // Filters a virtual unsigned 8_8_8_8 texture of zeros with a 0xFF border in the integer steps of
  // the texture unit. Vectors have a component per axis.
  using xenos::TextureFilter;
  REX_ASSERT(instr.dimension != xenos::FetchOpDimension::kCube);
  const u32 tfetch_index = instr.operands[1].storage_index;
  const u32 axis_count = xenos::GetFetchOpDimensionComponentCount(instr.dimension);
  const u32 axes = (UINT32_C(1) << axis_count) - 1;
  auto word = [&](u32 index) { return RequestTextureFetchConstantWord(tfetch_index, index); };
  auto dest = [](u32 temp, u32 mask) { return dxbc::Dest::R(temp, mask); };
  auto src = [](u32 temp) { return dxbc::Src::R(temp); };
  auto component = [](u32 temp, u32 index) { return dxbc::Src::R(temp).Select(index); };

  // XYZ are the size of the base level, W is whether the texture is 3D.
  const u32 size_temp = PushSystemTemp();
  const u32 coord_temp = PushSystemTemp();
  const u32 temp = PushSystemTemp();
  const u32 temp_2 = PushSystemTemp();

  bool coord_operand_temp_pushed = false;
  a_.OpMov(dest(coord_temp, axes), LoadOperand(instr.operands[0], axes, coord_operand_temp_pushed));
  if (coord_operand_temp_pushed) {
    PopSystemTemp();
  }

  // The size, packed by the data dimension, stored minus 1.
  a_.OpUBFE(dest(temp_2, 0b0001), dxbc::Src::LU(2), dxbc::Src::LU(9), word(5));
  a_.OpIEq(dest(size_temp, 0b1000), component(temp_2, 0),
           dxbc::Src::LU(std::to_underlying(xenos::DataDimension::k3D)));
  a_.OpIEq(dest(temp_2, 0b1000), component(temp_2, 0),
           dxbc::Src::LU(std::to_underlying(xenos::DataDimension::k1D)));
  a_.OpUBFE(dest(size_temp, axes), dxbc::Src::LU(13, 13, 6, 0), dxbc::Src::LU(0, 13, 26, 0),
            word(2));
  a_.OpUBFE(dest(temp, axes), dxbc::Src::LU(11, 11, 10, 0), dxbc::Src::LU(0, 11, 22, 0), word(2));
  a_.OpMovC(dest(size_temp, axes), component(size_temp, 3), src(temp), src(size_temp));
  a_.OpAnd(dest(temp, 0b0001), word(2),
           dxbc::Src::LU((UINT32_C(1) << xenos::kTexture1DMaxWidthLog2) - 1));
  a_.OpMov(dest(temp, 0b0010), dxbc::Src::LU(0));
  a_.OpMovC(dest(size_temp, axes & 0b0011), component(temp_2, 3), src(temp), src(size_temp));
  a_.OpIAdd(dest(size_temp, axes), src(size_temp), dxbc::Src::LU(1));

  bool filter_lod_dependent = instr.attributes.mag_filter != instr.attributes.min_filter ||
                              instr.attributes.mag_filter == TextureFilter::kUseFetchConst;
  if (axis_count > 2) {
    filter_lod_dependent = filter_lod_dependent ||
                           instr.attributes.vol_mag_filter != instr.attributes.vol_min_filter ||
                           instr.attributes.vol_mag_filter == TextureFilter::kUseFetchConst;
  }
  const TextureFilter mip_filter = instr.attributes.mip_filter;

  // X is the LOD of the gradients in texels of the base level, without anisotropy. Y and Z are the
  // two levels, W is the weight of the second.
  const u32 lod_temp = PushSystemTemp();
  const dxbc::Src lod_src(component(lod_temp, 0));
  if (filter_lod_dependent || mip_filter != TextureFilter::kBaseMap) {
    TextureFetchLOD(instr, dest(lod_temp, 0b0001), lod_src);
    if (TextureFetchUsesComputedLOD(instr)) {
      if (!instr.attributes.unnormalized_coordinates) {
        a_.OpUToF(dest(temp_2, axes), src(size_temp));
      }
      for (u32 i = 0; i < 2; ++i) {
        if (instr.attributes.use_register_gradients) {
          a_.OpMov(dest(temp, axes),
                   src(i ? system_temp_grad_v_vfetch_address_ : system_temp_grad_h_lod_));
        } else if (i) {
          a_.OpDerivRTYCoarse(dest(temp, axes), src(coord_temp));
        } else {
          a_.OpDerivRTXCoarse(dest(temp, axes), src(coord_temp));
        }
        if (!instr.attributes.unnormalized_coordinates) {
          a_.OpMul(dest(temp, axes), src(temp), src(temp_2));
        }
        a_.OpMul(dest(temp, axes), src(temp), src(temp));
        if (axis_count > 1) {
          a_.OpAdd(dest(temp, 0b0001), component(temp, 0), component(temp, 1));
        }
        if (axis_count > 2) {
          // Stacked texture layers have no mips.
          a_.OpMovC(dest(temp, 0b0100), component(size_temp, 3), component(temp, 2),
                    dxbc::Src::LF(0.0f));
          a_.OpAdd(dest(temp, 0b0001), component(temp, 0), component(temp, 2));
        }
        a_.OpLog(dest(temp, 0b0001), component(temp, 0));
        a_.OpMul(dest(temp, 0b0001), component(temp, 0), dxbc::Src::LF(0.5f));
        // The gradient exponent biases in bits 22:26 and 27:31 of word 4.
        a_.OpIBFE(dest(temp, 0b0010), dxbc::Src::LU(5), dxbc::Src::LU(22 + 5 * i), word(4));
        a_.OpIToF(dest(temp, 0b0010), component(temp, 1));
        a_.OpAdd(dest(temp, 0b0001), component(temp, 0), component(temp, 1));
        if (i) {
          a_.OpMax(dest(temp, 0b0001), component(temp, 0), component(temp_2, 3));
          a_.OpAdd(dest(lod_temp, 0b0001), lod_src, component(temp, 0));
        } else {
          a_.OpMov(dest(temp_2, 0b1000), component(temp, 0));
        }
      }
    }
  }

  // XYZ are whether the axes are filtered linearly.
  const u32 linear_temp = PushSystemTemp();
  auto load_filter = [&](u32 filter_temp, u32 mask, TextureFilter filter, const dxbc::Src& source,
                         u32 offset, u32 count) {
    if (filter != TextureFilter::kUseFetchConst) {
      a_.OpMov(dest(filter_temp, mask),
               dxbc::Src::LU(filter == TextureFilter::kLinear ? UINT32_MAX : 0));
      return;
    }
    a_.OpUBFE(dest(filter_temp, mask), dxbc::Src::LU(count), dxbc::Src::LU(offset), source);
    a_.OpIEq(dest(filter_temp, mask), src(filter_temp),
             dxbc::Src::LU(std::to_underlying(TextureFilter::kLinear)));
  };
  // MagFilter and MinFilter are in bits 19:20 and 21:22 of word 3, VolMagFilter and VolMinFilter in
  // bits 0 and 1 of word 4.
  load_filter(linear_temp, 0b0011, instr.attributes.mag_filter, word(3), 19, 2);
  if (axis_count > 2) {
    load_filter(linear_temp, 0b0100, instr.attributes.vol_mag_filter, word(4), 0, 1);
  }
  if (filter_lod_dependent) {
    load_filter(temp, 0b0011, instr.attributes.min_filter, word(3), 21, 2);
    if (axis_count > 2) {
      load_filter(temp, 0b0100, instr.attributes.vol_min_filter, word(4), 1, 1);
    }
    a_.OpLT(dest(temp, 0b1000), dxbc::Src::LF(0.0f), lod_src);
    a_.OpMovC(dest(linear_temp, axes), component(temp, 3), src(temp), src(linear_temp));
  }

  // The mip levels between MipMinLevel and MipMaxLevel, in bits 2:5 and 6:9 of word 4.
  a_.OpUBFE(dest(temp, 0b0011), dxbc::Src::LU(4), dxbc::Src::LU(2, 6, 0, 0), word(4));
  a_.OpUMax(dest(temp, 0b0010), component(temp, 1), component(temp, 0));
  const bool has_level_1 =
      mip_filter != TextureFilter::kBaseMap && mip_filter != TextureFilter::kPoint;
  if (mip_filter == TextureFilter::kBaseMap) {
    a_.OpMov(dest(lod_temp, 0b0010), component(temp, 0));
  } else {
    a_.OpUToF(dest(temp, 0b1100), dxbc::Src::R(temp, 0b01000000));
    a_.OpMax(dest(lod_temp, 0b0001), lod_src, component(temp, 2));
    a_.OpMin(dest(lod_temp, 0b0001), lod_src, component(temp, 3));
    a_.OpAdd(dest(temp, 0b0100), lod_src, dxbc::Src::LF(0.5f));
    a_.OpRoundNI(dest(temp, 0b0100), component(temp, 2));
    // The nearest level.
    a_.OpFToU(dest(lod_temp, 0b0010), component(temp, 2));
    if (has_level_1) {
      a_.OpRoundNI(dest(temp, 0b0100), lod_src);
      a_.OpAdd(dest(lod_temp, 0b1000), lod_src, -component(temp, 2));
      a_.OpFToU(dest(temp, 0b0100), component(temp, 2));
      if (mip_filter == TextureFilter::kLinear) {
        a_.OpMov(dest(lod_temp, 0b0010), component(temp, 2));
      } else {
        // MipFilter in bits 23:24 of word 3.
        a_.OpUBFE(dest(temp, 0b1000), dxbc::Src::LU(2), dxbc::Src::LU(23), word(3));
        a_.OpIEq(dest(temp_2, 0b0011), component(temp, 3),
                 dxbc::Src::LU(std::to_underlying(TextureFilter::kLinear),
                               std::to_underlying(TextureFilter::kBaseMap), 0, 0));
        a_.OpMovC(dest(lod_temp, 0b0010), component(temp_2, 0), component(temp, 2),
                  component(lod_temp, 1));
        a_.OpMovC(dest(lod_temp, 0b0010), component(temp_2, 1), component(temp, 0),
                  component(lod_temp, 1));
        a_.OpMovC(dest(lod_temp, 0b1000), component(temp_2, 0), component(lod_temp, 3),
                  dxbc::Src::LF(0.0f));
      }
      a_.OpIAdd(dest(lod_temp, 0b0100), component(lod_temp, 1), dxbc::Src::LU(1));
      a_.OpUMin(dest(lod_temp, 0b0100), component(lod_temp, 2), component(temp, 1));
    }
  }

  // The clamp modes, in bits 10:12, 13:15 and 16:18 of word 0.
  const u32 mode_temp = PushSystemTemp();
  a_.OpUBFE(dest(mode_temp, axes), dxbc::Src::LU(3), dxbc::Src::LU(10, 13, 16, 0), word(0));
  // The mirror once modes, 5 and 7.
  const u32 mirror_temp = PushSystemTemp();
  a_.OpAnd(dest(mirror_temp, axes), src(mode_temp), dxbc::Src::LU(0b101));
  a_.OpIEq(dest(mirror_temp, axes), src(mirror_temp), dxbc::Src::LU(0b101));
  // Point sampling in the halfway modes, 4 and 5, clamps to the edge.
  const u32 border_temp = PushSystemTemp();
  a_.OpUGE(dest(border_temp, axes), src(mode_temp), dxbc::Src::LU(4));
  a_.OpAnd(dest(border_temp, axes), src(border_temp), src(linear_temp));
  a_.OpUGE(dest(temp, axes), src(mode_temp), dxbc::Src::LU(6));
  a_.OpOr(dest(border_temp, axes), src(border_temp), src(temp));

  // The texel coordinate is in 1/64 truncated toward zero. A normalized one is first truncated to
  // 24 fraction bits here and later multiplied by the size of the level exactly.
  constexpr f32 k2To24 = static_cast<f32>(1 << 24);
  const u32 coord_24_temp = PushSystemTemp();
  a_.OpMax(dest(coord_24_temp, axes), src(coord_temp), dxbc::Src::LF(-1.5f));
  a_.OpMin(dest(coord_24_temp, axes), src(coord_24_temp), dxbc::Src::LF(1.5f));
  a_.OpMul(dest(coord_24_temp, axes), src(coord_24_temp), dxbc::Src::LF(k2To24));
  a_.OpFToI(dest(coord_24_temp, axes), src(coord_24_temp));
  if (instr.attributes.unnormalized_coordinates) {
    a_.OpMax(dest(coord_temp, axes), src(coord_temp), dxbc::Src::LF(-1.5f * k2To24));
    a_.OpMin(dest(coord_temp, axes), src(coord_temp), dxbc::Src::LF(1.5f * k2To24));
    a_.OpMul(dest(coord_temp, axes), src(coord_temp), dxbc::Src::LF(64.0f));
    a_.OpFToI(dest(coord_temp, axes), src(coord_temp));
  }

  // XY are lane X and lanes YZW of the first level, ZW of the second, in 1/256 of the 0xFF of the
  // lanes.
  const u32 lanes_temp = PushSystemTemp();
  const u32 axis_size_temp = PushSystemTemp();
  const u32 texel_temp = PushSystemTemp();
  const u32 weight_temp = PushSystemTemp();
  const u32 outside_temps = PushSystemTemp(0, 2);
  for (u32 level = 0; level < (has_level_1 ? 2u : 1u); ++level) {
    a_.OpUShR(dest(axis_size_temp, axes), src(size_temp), component(lod_temp, 1 + level));
    a_.OpUMax(dest(axis_size_temp, axes), src(axis_size_temp), dxbc::Src::LU(1));
    if (axis_count > 2) {
      a_.OpMovC(dest(axis_size_temp, 0b0100), component(size_temp, 3), component(axis_size_temp, 2),
                component(size_temp, 2));
    }

    a_.OpIMax(dest(temp, axes), src(coord_24_temp), -src(coord_24_temp));
    a_.OpUMul(dest(temp_2, axes), dest(temp, axes), src(temp), src(axis_size_temp));
    a_.OpIShL(dest(temp_2, axes), src(temp_2), dxbc::Src::LU(14));
    a_.OpUShR(dest(temp, axes), src(temp), dxbc::Src::LU(18));
    a_.OpOr(dest(texel_temp, axes), src(temp_2), src(temp));
    a_.OpIAdd(dest(temp, axes), dxbc::Src::LI(0), -src(texel_temp));
    a_.OpILT(dest(temp_2, axes), src(coord_24_temp), dxbc::Src::LI(0));
    a_.OpMovC(dest(texel_temp, axes), src(temp_2), src(temp), src(texel_temp));
    if (instr.attributes.unnormalized_coordinates) {
      // The mirror once modes take an unnormalized coordinate as normalized.
      a_.OpMovC(dest(texel_temp, axes), src(mirror_temp), src(texel_temp), src(coord_temp));
    }
    const i32 offsets_64[3] = {static_cast<i32>(instr.attributes.offset_x * 64.0f),
                               static_cast<i32>(instr.attributes.offset_y * 64.0f),
                               static_cast<i32>(instr.attributes.offset_z * 64.0f)};
    for (u32 i = 0; i < axis_count; ++i) {
      if (offsets_64[i]) {
        a_.OpIAdd(dest(texel_temp, 1 << i), component(texel_temp, i), dxbc::Src::LI(offsets_64[i]));
      }
    }

    // The halfway modes clamp the coordinate to [0, size], mode 5 its magnitude.
    a_.OpIShL(dest(weight_temp, axes), src(axis_size_temp), dxbc::Src::LU(6));
    a_.OpIMax(dest(temp, axes), src(texel_temp), dxbc::Src::LI(0));
    a_.OpIMin(dest(temp, axes), src(temp), src(weight_temp));
    a_.OpIEq(dest(temp_2, axes), src(mode_temp), dxbc::Src::LU(4));
    a_.OpMovC(dest(texel_temp, axes), src(temp_2), src(temp), src(texel_temp));
    a_.OpIMax(dest(temp, axes), src(texel_temp), -src(texel_temp));
    a_.OpIMin(dest(temp, axes), src(temp), src(weight_temp));
    a_.OpIEq(dest(temp_2, axes), src(mode_temp), dxbc::Src::LU(5));
    a_.OpMovC(dest(texel_temp, axes), src(temp_2), src(temp), src(texel_temp));

    // The weight of the second tap in 1/64, and the first tap.
    a_.OpAnd(dest(temp, axes), src(linear_temp), dxbc::Src::LI(-32));
    a_.OpIAdd(dest(texel_temp, axes), src(texel_temp), src(temp));
    a_.OpAnd(dest(weight_temp, axes), src(texel_temp), dxbc::Src::LU(63));
    a_.OpAnd(dest(weight_temp, axes), src(weight_temp), src(linear_temp));
    a_.OpIShR(dest(texel_temp, axes), src(texel_temp), dxbc::Src::LU(6));
    for (u32 i = 0; i < 2; ++i) {
      a_.OpIAdd(dest(temp, axes), src(texel_temp), dxbc::Src::LU(i));
      // Mirroring takes -t - 1 for t < 0.
      a_.OpIShR(dest(temp_2, axes), src(temp), dxbc::Src::LU(31));
      a_.OpAnd(dest(temp_2, axes), src(temp_2), src(mirror_temp));
      a_.OpXOr(dest(temp, axes), src(temp), src(temp_2));
      a_.OpUGE(dest(outside_temps + i, axes), src(temp), src(axis_size_temp));
      a_.OpAnd(dest(outside_temps + i, axes), src(outside_temps + i), src(border_temp));
    }

    // The weight of the taps inside, in 1/64. The weight of the first tap stays in temp_2.
    a_.OpIAdd(dest(temp_2, axes), dxbc::Src::LU(64), -src(weight_temp));
    a_.OpMovC(dest(temp, axes), src(outside_temps), dxbc::Src::LU(0), src(temp_2));
    a_.OpMovC(dest(texel_temp, axes), src(outside_temps + 1), dxbc::Src::LU(0), src(weight_temp));
    a_.OpIAdd(dest(temp, axes), src(temp), src(texel_temp));

    // 255 times the XY border share in 1/4096, floored to 4 fraction bits in lane X and to 8 in
    // lanes YZW.
    const u32 lane_x = level * 2;
    const u32 lanes_mask = UINT32_C(0b0011) << lane_x;
    a_.OpUMul(dxbc::Dest::Null(), dest(temp, 0b0001), component(temp, 0),
              axis_count > 1 ? component(temp, 1) : dxbc::Src::LU(64));
    a_.OpIAdd(dest(temp, 0b0001), dxbc::Src::LU(4096), -component(temp, 0));
    a_.OpUMul(dxbc::Dest::Null(), dest(temp, 0b0001), component(temp, 0), dxbc::Src::LU(255));
    a_.OpUShR(dest(lanes_temp, 1 << lane_x), component(temp, 0), dxbc::Src::LU(8));
    a_.OpIShL(dest(lanes_temp, 1 << lane_x), component(lanes_temp, lane_x), dxbc::Src::LU(4));
    a_.OpUShR(dest(lanes_temp, 2 << lane_x), component(temp, 0), dxbc::Src::LU(4));
    if (axis_count > 2) {
      // Z blends the XY shares of the layers and the border, floored to 8 fraction bits.
      a_.OpMovC(dest(temp, lanes_mask), component(outside_temps, 2), dxbc::Src::LU(255 << 8),
                src(lanes_temp));
      a_.OpMovC(dest(texel_temp, lanes_mask), component(outside_temps + 1, 2),
                dxbc::Src::LU(255 << 8), src(lanes_temp));
      a_.OpUMul(dxbc::Dest::Null(), dest(temp, lanes_mask), src(temp), component(temp_2, 2));
      a_.OpUMAd(dest(temp, lanes_mask), src(texel_temp), component(weight_temp, 2), src(temp));
      a_.OpUShR(dest(lanes_temp, lanes_mask), src(temp), dxbc::Src::LU(6));
    }
  }
  if (has_level_1) {
    a_.OpUToF(dest(lanes_temp, 0b1111), src(lanes_temp));
    a_.OpAdd(dest(temp, 0b0001), dxbc::Src::LF(1.0f), -component(lod_temp, 3));
    a_.OpMul(dest(lanes_temp, 0b0011), src(lanes_temp), component(temp, 0));
    a_.OpMul(dest(temp, 0b0011), dxbc::Src::R(lanes_temp, 0b1110), component(lod_temp, 3));
    a_.OpAdd(dest(lanes_temp, 0b0011), src(lanes_temp), src(temp));
    a_.OpFToU(dest(lanes_temp, 0b0011), src(lanes_temp));
  }

  // An 8-bit lane m in 1/256 to float as floor(257m + 1/2 + (m >= 128) / 2) / 65536.
  a_.OpUShR(dest(temp, 0b0011), src(lanes_temp), dxbc::Src::LU(15));
  a_.OpIShL(dest(temp, 0b0011), src(temp), dxbc::Src::LU(7));
  a_.OpIAdd(dest(temp, 0b0011), src(temp), dxbc::Src::LU(128));
  a_.OpUMAd(dest(temp, 0b0011), src(lanes_temp), dxbc::Src::LU(257), src(temp));
  a_.OpUShR(dest(temp, 0b0011), src(temp), dxbc::Src::LU(8));
  a_.OpUToF(dest(temp, 0b0011), src(temp));
  a_.OpMul(dest(system_temp_result_, 0b1111), dxbc::Src::R(temp, 0b01010100),
           dxbc::Src::LF(1.0f / 65536.0f));

  // The 6 temps of the levels and the 10 before them.
  PopSystemTemp(6 + 10);
}

}  // namespace rex::gpu
