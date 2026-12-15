/**
 * @file        gpu/xenos/d3d12/transfer_address.h
 * @brief       EDRAM tile addressing of the render target ownership transfer pixel shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <rex/assert.h>
#include <rex/types.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/format/dxbc.h"

namespace rex::gpu::d3d12 {

/** Root constant of the transfer pixel shaders, with pitches and bases in tiles. */
union TransferAddressConstant {
  u32 constant;
  struct {
    u32 dest_pitch : xenos::kEDRAMPitchTilesBits;
    u32 source_pitch : xenos::kEDRAMPitchTilesBits;
    /**
     * Destination base minus source base, as this transforms the coordinate system, not the
     * addresses, wrapped like the sum in the shader. 0 for host_depth_source_is_copy, where
     * destination equals source.
     */
    u32 source_to_dest : xenos::kEDRAMBaseTilesBits;
    /** The source's rows are a period past its base, for 64bpp color. */
    u32 source_next_period : 1;
  };
  TransferAddressConstant() : constant(0) { REX_STATIC_ASSERT_SIZE(*this, sizeof(constant)); }
  TransferAddressConstant(u32 dest_base_tiles, u32 dest_pitch_tiles, u32 source_base_tiles,
                          u32 source_pitch_tiles, bool source_next_period)
      : dest_pitch(dest_pitch_tiles),
        source_pitch(source_pitch_tiles),
        source_to_dest((dest_base_tiles - source_base_tiles) & (xenos::kEDRAMTileCount - 1)),
        source_next_period(source_next_period) {}
  bool operator==(const TransferAddressConstant& other_constant) const {
    return constant == other_constant.constant;
  }
  bool operator!=(const TransferAddressConstant& other_constant) const {
    return !(*this == other_constant);
  }
};

/**
 * Emits the index of a destination tile in the rows of the source, each from its own base.
 *
 * @param source_temp Register and component to write, which may be the destination tile's.
 * @param dest_temp Register and component with the tile index in the destination's rows.
 * @param scratch_temp Register and component to overwrite.
 * @param address_constant A TransferAddressConstant.
 * @param next_period Whether to read source_next_period, for guest color sources.
 */
inline void EmitTransferSourceTile(dxbc::Assembler& a, u32 source_temp, u32 source_temp_component,
                                   u32 dest_temp, u32 dest_temp_component, u32 scratch_temp,
                                   u32 scratch_temp_component, const dxbc::Src& address_constant,
                                   bool next_period) {
  constexpr u32 kSourceToDestOffset = xenos::kEDRAMPitchTilesBits * 2;
  const dxbc::Dest source_dest(dxbc::Dest::R(source_temp, u32{1} << source_temp_component));
  const dxbc::Src source_src(dxbc::Src::R(source_temp).Select(source_temp_component));
  const dxbc::Dest scratch_dest(dxbc::Dest::R(scratch_temp, u32{1} << scratch_temp_component));
  const dxbc::Src scratch_src(dxbc::Src::R(scratch_temp).Select(scratch_temp_component));
  a.OpUBFE(scratch_dest, dxbc::Src::LU(xenos::kEDRAMBaseTilesBits),
           dxbc::Src::LU(kSourceToDestOffset), address_constant);
  a.OpIAdd(source_dest, dxbc::Src::R(dest_temp).Select(dest_temp_component), scratch_src);
  a.OpAnd(source_dest, source_src, dxbc::Src::LU(xenos::kEDRAMTileCount - 1));
  if (next_period) {
    // The tiles of a source in the next period are a period of rows further.
    a.OpUBFE(scratch_dest, dxbc::Src::LU(1),
             dxbc::Src::LU(kSourceToDestOffset + xenos::kEDRAMBaseTilesBits), address_constant);
    a.OpBFI(source_dest, dxbc::Src::LU(1), dxbc::Src::LU(xenos::kEDRAMBaseTilesBits), scratch_src,
            source_src);
  }
}

}  // namespace rex::gpu::d3d12
