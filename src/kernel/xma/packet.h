/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <stdint.h>

#include <rex/types.h>

namespace rex::kernel::xma {

static constexpr u32 kMaxFrameLength = 0x7FFF;
/** The skip count of a packet that has no next packet in its buffer. */
static constexpr u8 kNoNextPacket = 0xFF;

/**
 * Locates the first frame in a packet.
 *
 * @return The offset in bits.
 */
inline u32 GetPacketFrameOffset(const u8* packet) {
  u32 val = static_cast<u16>(((packet[0] & 0x3) << 13) | (packet[1] << 5) | (packet[2] >> 3));
  return val + 32;
}

inline u8 GetPacketSkipCount(const u8* packet) {
  return packet[3];
}

}  // namespace rex::kernel::xma
