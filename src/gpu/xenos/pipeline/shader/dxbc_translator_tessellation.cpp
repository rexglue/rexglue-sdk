/**
 * @file        gpu/xenos/pipeline/shader/dxbc_translator_tessellation.cpp
 * @brief       Registers of continuous mode domain shaders on Direct3D 12.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xenos/pipeline/shader/dxbc_translator.h"

#include <cstddef>

namespace rex::gpu {

void DXBCShaderTranslator::StartContinuousDomainShader(
    Shader::HostVertexShaderType host_vertex_shader_type) {
  if (!GetRegisterCount()) {
    return;
  }
  const auto register_dest = [this](u32 index, u32 mask) {
    return GetCurrentShader().HasRegisterDynamicAddressing() ? dxbc::Dest::X(0, index, mask)
                                                             : dxbc::Dest::R(index, mask);
  };
  const auto control_point_index = [this](u32 control_point) {
    in_control_point_index_used_ = true;
    return dxbc::Src::VICP(control_point, kInRegisterDSControlPointIndex, dxbc::Src::kXXXX);
  };
  const dxbc::Src step =
      LoadSystemConstant(SystemConstants::Index::kTessellationFactorRange,
                         offsetof(SystemConstants, tessellation_factor_range), dxbc::Src::kXXXX);
  const dxbc::Src segments =
      LoadSystemConstant(SystemConstants::Index::kTessellationFactorRange,
                         offsetof(SystemConstants, tessellation_factor_range), dxbc::Src::kYYYY);

  const u32 temp_count = 4;
  const u32 position = PushSystemTemp(0, temp_count);
  const u32 scratch = position + 1;
  const u32 indices = position + 2;
  const u32 weights = position + 3;

  // Replaces the numbers of the points from a corner, up to the middle, with the places of them.
  const auto get_positions = [&]() {
    a_.OpAdd(dxbc::Dest::R(scratch, 0b0011), dxbc::Src::R(position), dxbc::Src::R(position));
    a_.OpEq(dxbc::Dest::R(scratch, 0b0011), dxbc::Src::R(scratch), segments);
    a_.OpMul(dxbc::Dest::R(position, 0b0011), dxbc::Src::R(position), step);
    a_.OpMovC(dxbc::Dest::R(position, 0b0011), dxbc::Src::R(scratch), dxbc::Src::LF(0.5f),
              dxbc::Src::R(position));
  };

  if (host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainCPIndexed ||
      host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainPatchIndexed) {
    const bool patch =
        host_vertex_shader_type == Shader::HostVertexShaderType::kTriangleDomainPatchIndexed;
    in_domain_location_used_ |= 0b0111;
    a_.OpMov(dxbc::Dest::R(weights, 0b0111), dxbc::Src::VDomain(0b000110));
    if (patch) {
      a_.OpMov(dxbc::Dest::R(indices, 0b0111), dxbc::Src::LF(2.0f, 1.0f, 0.0f, 0.0f));
    } else {
      for (u32 i = 0; i < 3; ++i) {
        a_.OpMov(dxbc::Dest::R(indices, 1 << i), control_point_index(2 - i));
      }
    }
    // Sort to X >= Z >= Y, scratch.y is whether an odd number of pairs was swapped.
    const auto sort = [&](u32 first, u32 second) {
      a_.OpLT(dxbc::Dest::R(scratch, 0b0001), dxbc::Src::R(weights).Select(first),
              dxbc::Src::R(weights).Select(second));
      a_.OpXOr(dxbc::Dest::R(scratch, 0b0010), dxbc::Src::R(scratch, dxbc::Src::kYYYY),
               dxbc::Src::R(scratch, dxbc::Src::kXXXX));
      const u32 mask = (1 << first) | (1 << second);
      const u32 swapped = (second << (first * 2)) | (first << (second * 2));
      for (const u32 temp : {weights, indices}) {
        a_.OpMovC(dxbc::Dest::R(temp, mask), dxbc::Src::R(scratch, dxbc::Src::kXXXX),
                  dxbc::Src::R(temp, swapped), dxbc::Src::R(temp));
      }
    };
    a_.OpMov(dxbc::Dest::R(scratch, 0b0010), dxbc::Src::LU(0));
    sort(0, 1);
    sort(0, 2);
    sort(2, 1);
    if (GetRegisterCount() >= 2) {
      if (patch) {
        // 0 to 2 for the nearest corner, plus 4 with the order of the other two swapped.
        a_.OpAdd(dxbc::Dest::R(scratch, 0b0001), dxbc::Src::LF(2.0f),
                 -dxbc::Src::R(indices, dxbc::Src::kXXXX));
        a_.OpAnd(dxbc::Dest::R(scratch, 0b0010), dxbc::Src::R(scratch, dxbc::Src::kYYYY),
                 dxbc::Src::LF(4.0f));
        a_.OpAdd(dxbc::Dest::R(scratch, 0b0001), dxbc::Src::R(scratch, dxbc::Src::kXXXX),
                 dxbc::Src::R(scratch, dxbc::Src::kYYYY));
        a_.OpMov(register_dest(1, 0b0001), control_point_index(0));
        a_.OpMov(register_dest(1, 0b0010), dxbc::Src::R(scratch, dxbc::Src::kXXXX));
      } else {
        a_.OpMov(register_dest(1, 0b0111), dxbc::Src::R(indices, 0b000110));
      }
    }
    // X is the number of the ring from the edge, Y of the point along it from the corner.
    a_.OpMul(dxbc::Dest::R(position, 0b0001), dxbc::Src::R(weights, dxbc::Src::kYYYY),
             dxbc::Src::LF(1.5f));
    a_.OpMAd(dxbc::Dest::R(position, 0b0010), dxbc::Src::R(weights, dxbc::Src::kYYYY),
             dxbc::Src::LF(0.5f), dxbc::Src::R(weights, dxbc::Src::kZZZZ));
    a_.OpMul(dxbc::Dest::R(position, 0b0011), dxbc::Src::R(position), segments);
    a_.OpRoundNE(dxbc::Dest::R(position, 0b0011), dxbc::Src::R(position));
    get_positions();
    // Two thirds of the place of the ring, truncated to 17 bits.
    a_.OpMAd(dxbc::Dest::R(weights, 0b0010), dxbc::Src::R(position, dxbc::Src::kXXXX),
             dxbc::Src::LF(0x1p18f / 3.0f), dxbc::Src::LF(0.1f));
    a_.OpRoundNI(dxbc::Dest::R(weights, 0b0010), dxbc::Src::R(weights, dxbc::Src::kYYYY));
    a_.OpMul(dxbc::Dest::R(weights, 0b0010), dxbc::Src::R(weights, dxbc::Src::kYYYY),
             dxbc::Src::LF(0x1p-17f));
    a_.OpMAd(dxbc::Dest::R(weights, 0b0100), dxbc::Src::R(weights, dxbc::Src::kYYYY),
             dxbc::Src::LF(-0.5f), dxbc::Src::R(position, dxbc::Src::kYYYY));
    a_.OpAdd(dxbc::Dest::R(weights, 0b0001), dxbc::Src::LF(1.0f),
             -dxbc::Src::R(weights, dxbc::Src::kYYYY));
    a_.OpAdd(dxbc::Dest::R(weights, 0b0001), dxbc::Src::R(weights, dxbc::Src::kXXXX),
             -dxbc::Src::R(weights, dxbc::Src::kZZZZ));
    a_.OpMov(register_dest(0, 0b0111), dxbc::Src::R(weights));
    PopSystemTemp(temp_count);
    return;
  }

  const bool line =
      host_vertex_shader_type == Shader::HostVertexShaderType::kLineDomainCPIndexed ||
      host_vertex_shader_type == Shader::HostVertexShaderType::kLineDomainPatchIndexed;
  const u32 coordinates = line ? 0b0001 : 0b0011;
  in_domain_location_used_ |= coordinates;
  a_.OpMul(dxbc::Dest::R(position, coordinates), dxbc::Src::VDomain(), segments);
  a_.OpRoundNE(dxbc::Dest::R(position, coordinates), dxbc::Src::R(position));
  if (line) {
    a_.OpMov(dxbc::Dest::R(position, 0b0010), dxbc::Src::LF(0.0f));
  }
  a_.OpAdd(dxbc::Dest::R(scratch, 0b0011), segments, -dxbc::Src::R(position));
  // Z and W are whether X and Y are nearer to 1.
  a_.OpLT(dxbc::Dest::R(scratch, 0b1100), dxbc::Src::R(scratch, 0b01000000),
          dxbc::Src::R(position, 0b01000000));
  a_.OpMin(dxbc::Dest::R(position, 0b0011), dxbc::Src::R(position), dxbc::Src::R(scratch));
  get_positions();
  const dxbc::Src far_x = dxbc::Src::R(scratch, dxbc::Src::kZZZZ);
  const dxbc::Src far_y = dxbc::Src::R(scratch, dxbc::Src::kWWWW);

  switch (host_vertex_shader_type) {
    case Shader::HostVertexShaderType::kLineDomainCPIndexed:
      for (u32 i = 0; i < 2; ++i) {
        a_.OpMov(dxbc::Dest::R(indices, 1 << i), control_point_index(i));
      }
      a_.OpMovC(dxbc::Dest::R(indices, 0b0011), far_x, dxbc::Src::R(indices, 0b0001),
                dxbc::Src::R(indices));
      a_.OpMov(register_dest(0, 0b0001), dxbc::Src::R(position));
      a_.OpMov(register_dest(0, 0b0110), dxbc::Src::R(indices, 0b010000));
      break;

    case Shader::HostVertexShaderType::kLineDomainPatchIndexed:
      a_.OpAnd(dxbc::Dest::R(scratch, 0b0001), far_x, dxbc::Src::LF(1.0f));
      a_.OpMov(register_dest(0, 0b0001), dxbc::Src::R(position));
      a_.OpMov(register_dest(0, 0b0010), dxbc::Src::R(scratch, dxbc::Src::kXXXX));
      a_.OpMov(register_dest(0, 0b0100), control_point_index(0));
      break;

    case Shader::HostVertexShaderType::kQuadDomainCPIndexed:
      for (u32 i = 0; i < 4; ++i) {
        a_.OpMov(dxbc::Dest::R(indices, 1 << i), control_point_index(i));
      }
      a_.OpMovC(dxbc::Dest::R(indices), far_x, dxbc::Src::R(indices, 0b10110001),
                dxbc::Src::R(indices));
      a_.OpMovC(dxbc::Dest::R(indices), far_y, dxbc::Src::R(indices, 0b00011011),
                dxbc::Src::R(indices));
      a_.OpMov(register_dest(0, 0b0011), dxbc::Src::R(position));
      a_.OpMov(register_dest(0, 0b0100), dxbc::Src::R(indices, dxbc::Src::kXXXX));
      if (GetRegisterCount() >= 2) {
        a_.OpMov(register_dest(1, 0b0111), dxbc::Src::R(indices, 0b111001));
      }
      break;

    case Shader::HostVertexShaderType::kQuadDomainPatchIndexed:
      a_.OpMov(register_dest(0, 0b0001), control_point_index(0));
      a_.OpMov(register_dest(0, 0b0110), dxbc::Src::R(position, 0b010000));
      if (GetRegisterCount() >= 2) {
        a_.OpMovC(dxbc::Dest::R(scratch, 0b0011), far_x, dxbc::Src::LF(1.0f, 2.0f, 0.0f, 0.0f),
                  dxbc::Src::LF(0.0f, 3.0f, 0.0f, 0.0f));
        a_.OpMovC(dxbc::Dest::R(scratch, 0b0001), far_y, dxbc::Src::R(scratch, dxbc::Src::kYYYY),
                  dxbc::Src::R(scratch, dxbc::Src::kXXXX));
        a_.OpMov(register_dest(1, 0b0001), dxbc::Src::R(scratch, dxbc::Src::kXXXX));
      }
      break;

    default:
      REX_UNHANDLED_CASE(host_vertex_shader_type);
      break;
  }
  PopSystemTemp(temp_count);
}

void DXBCShaderTranslator::StartDiscreteTriangleDomainShader() {
  if (!GetRegisterCount()) {
    return;
  }
  const auto register_dest = [this](u32 index, u32 mask) {
    return GetCurrentShader().HasRegisterDynamicAddressing() ? dxbc::Dest::X(0, index, mask)
                                                             : dxbc::Dest::R(index, mask);
  };
  const dxbc::Src step =
      LoadSystemConstant(SystemConstants::Index::kTessellationFactorRange,
                         offsetof(SystemConstants, tessellation_factor_range), dxbc::Src::kXXXX);
  const dxbc::Src segments =
      LoadSystemConstant(SystemConstants::Index::kTessellationFactorRange,
                         offsetof(SystemConstants, tessellation_factor_range), dxbc::Src::kYYYY);
  const dxbc::Src one = dxbc::Src::LF(1.0f);

  const u32 temp_count = 4;
  const u32 weights = PushSystemTemp(0, temp_count);
  const u32 scratch = weights + 1;
  const u32 indices = weights + 2;
  const u32 corner = weights + 3;

  // X is the row of points, with as many segments as its number, Y is the point along the host's
  // edge. In each of its segments, every other row goes on by one point, so a cell between two rows
  // is one triangle for either diagonal.
  in_domain_location_used_ |= 0b0011;
  a_.OpMov(dxbc::Dest::R(scratch, 0b0001), segments);
  a_.OpMAd(dxbc::Dest::R(scratch, 0b0010), segments, dxbc::Src::LF(2.0f), dxbc::Src::LF(-1.0f));
  a_.OpMul(dxbc::Dest::R(scratch, 0b0011), dxbc::Src::VDomain(), dxbc::Src::R(scratch));
  a_.OpRoundNE(dxbc::Dest::R(scratch, 0b0011), dxbc::Src::R(scratch));
  a_.OpAdd(dxbc::Dest::R(weights, 0b0100), segments, -dxbc::Src::R(scratch, dxbc::Src::kXXXX));
  a_.OpAdd(dxbc::Dest::R(weights, 0b0001), dxbc::Src::R(scratch, dxbc::Src::kYYYY),
           -dxbc::Src::R(weights, dxbc::Src::kZZZZ));
  a_.OpMAd(dxbc::Dest::R(weights, 0b0001), dxbc::Src::R(weights, dxbc::Src::kXXXX),
           dxbc::Src::LF(0.5f), dxbc::Src::LF(0.5f));
  a_.OpRoundNI(dxbc::Dest::R(weights, 0b0001), dxbc::Src::R(weights, dxbc::Src::kXXXX));
  a_.OpMax(dxbc::Dest::R(weights, 0b0001), dxbc::Src::R(weights, dxbc::Src::kXXXX),
           dxbc::Src::LF(0.0f));
  a_.OpMin(dxbc::Dest::R(weights, 0b0001), dxbc::Src::R(weights, dxbc::Src::kXXXX),
           dxbc::Src::R(scratch, dxbc::Src::kXXXX));
  a_.OpAdd(dxbc::Dest::R(weights, 0b0010), dxbc::Src::R(scratch, dxbc::Src::kXXXX),
           -dxbc::Src::R(weights, dxbc::Src::kXXXX));
  in_control_point_index_used_ = true;
  for (u32 i = 0; i < 3; ++i) {
    a_.OpMov(dxbc::Dest::R(indices, 1 << i),
             dxbc::Src::VICP(2 - i, kInRegisterDSControlPointIndex, dxbc::Src::kXXXX));
  }

  a_.OpEq(dxbc::Dest::R(corner, 0b0111), dxbc::Src::R(weights), segments);
  a_.OpOr(dxbc::Dest::R(corner, 0b1000), dxbc::Src::R(corner, dxbc::Src::kXXXX),
          dxbc::Src::R(corner, dxbc::Src::kYYYY));
  a_.OpOr(dxbc::Dest::R(corner, 0b1000), dxbc::Src::R(corner, dxbc::Src::kWWWW),
          dxbc::Src::R(corner, dxbc::Src::kZZZZ));
  // Between two corners, Z is the third one, and Y the nearer one or else the first of the two.
  a_.OpEq(dxbc::Dest::R(scratch, 0b0111), dxbc::Src::R(weights), dxbc::Src::LF(0.0f));
  a_.OpMovC(dxbc::Dest::R(scratch, 0b0111), dxbc::Src::R(corner, dxbc::Src::kWWWW),
            dxbc::Src::LU(0), dxbc::Src::R(scratch));
  for (const u32 temp : {weights, indices}) {
    a_.OpMovC(dxbc::Dest::R(temp, 0b0111), dxbc::Src::R(scratch, dxbc::Src::kYYYY),
              dxbc::Src::R(temp, 0b010010), dxbc::Src::R(temp));
    a_.OpMovC(dxbc::Dest::R(temp, 0b0111), dxbc::Src::R(scratch, dxbc::Src::kXXXX),
              dxbc::Src::R(temp, 0b001001), dxbc::Src::R(temp));
  }
  a_.OpOr(dxbc::Dest::R(scratch, 0b0001), dxbc::Src::R(scratch, dxbc::Src::kXXXX),
          dxbc::Src::R(scratch, dxbc::Src::kYYYY));
  a_.OpOr(dxbc::Dest::R(scratch, 0b0001), dxbc::Src::R(scratch, dxbc::Src::kXXXX),
          dxbc::Src::R(scratch, dxbc::Src::kZZZZ));
  a_.OpLT(dxbc::Dest::R(scratch, 0b0010), dxbc::Src::R(weights, dxbc::Src::kYYYY),
          dxbc::Src::R(weights, dxbc::Src::kXXXX));
  a_.OpAnd(dxbc::Dest::R(scratch, 0b0010), dxbc::Src::R(scratch, dxbc::Src::kXXXX),
           dxbc::Src::R(scratch, dxbc::Src::kYYYY));
  for (const u32 temp : {weights, indices}) {
    a_.OpMovC(dxbc::Dest::R(temp, 0b0011), dxbc::Src::R(scratch, dxbc::Src::kYYYY),
              dxbc::Src::R(temp, 0b0001), dxbc::Src::R(temp));
  }
  if (GetRegisterCount() >= 2) {
    a_.OpMov(register_dest(1, 0b0111), dxbc::Src::R(indices, 0b000110));
  }

  a_.OpMul(dxbc::Dest::R(weights, 0b0011), dxbc::Src::R(weights), step);
  a_.OpAdd(dxbc::Dest::R(scratch, 0b0010), one, -dxbc::Src::R(weights, dxbc::Src::kXXXX));
  a_.OpMovC(dxbc::Dest::R(weights, 0b0010), dxbc::Src::R(scratch, dxbc::Src::kXXXX),
            dxbc::Src::R(scratch, dxbc::Src::kYYYY), dxbc::Src::R(weights, dxbc::Src::kYYYY));
  a_.OpAdd(dxbc::Dest::R(weights, 0b0100), dxbc::Src::R(scratch, dxbc::Src::kYYYY),
           -dxbc::Src::R(weights, dxbc::Src::kYYYY));
  a_.OpAnd(dxbc::Dest::R(corner, 0b0111), dxbc::Src::R(corner), one);
  a_.OpMovC(dxbc::Dest::R(weights, 0b0111), dxbc::Src::R(corner, dxbc::Src::kWWWW),
            dxbc::Src::R(corner), dxbc::Src::R(weights));
  a_.OpMov(register_dest(0, 0b0111), dxbc::Src::R(weights));
  PopSystemTemp(temp_count);
}

}  // namespace rex::gpu
