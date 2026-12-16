/**
 * @file        tests/unit/gpu/guest_index_buffer_test.cpp
 * @brief       The order and the byte order of guest indices.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */
#include "rex_test.h"

#include <array>

#include <rex/types.h>

#include "gpu/xenos/guest_index_buffer.h"

namespace {

using rex::u32;
using rex::u8;
using rex::gpu::GuestIndexBuffer;
using rex::xenos::Endian;
using rex::xenos::IndexFormat;

/** 16 bytes from a multiple of 4. */
constexpr std::array<u8, 16> kMemory = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                        0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F, 0x10};

std::array<u32, 3> ReadThree(IndexFormat format, Endian endian, u32 base) {
  const GuestIndexBuffer buffer(format, endian, base, 8);
  return {buffer.Read(kMemory.data(), 0), buffer.Read(kMemory.data(), 1),
          buffer.Read(kMemory.data(), 2)};
}

}  // namespace

REX_TEST_CASE("Guest indices are taken from dwords after their bytes are swapped", "[gpu]") {
  using Three = std::array<u32, 3>;
  CHECK(ReadThree(IndexFormat::kInt16, Endian::k8in16, 0x1000) == Three{0x0102, 0x0304, 0x0506});
  CHECK(ReadThree(IndexFormat::kInt16, Endian::k8in16, 0x1002) == Three{0x0304, 0x0506, 0x0708});
  CHECK(ReadThree(IndexFormat::kInt16, Endian::kNone, 0x1000) == Three{0x0201, 0x0403, 0x0605});
  // Swapping all 32 bits brings the second index of a dword first.
  CHECK(ReadThree(IndexFormat::kInt16, Endian::k8in32, 0x1000) == Three{0x0304, 0x0102, 0x0708});
  CHECK(ReadThree(IndexFormat::kInt16, Endian::k8in32, 0x1002) == Three{0x0102, 0x0708, 0x0506});
  CHECK(ReadThree(IndexFormat::kInt16, Endian::k16in32, 0x1000) == Three{0x0403, 0x0201, 0x0807});
  CHECK(ReadThree(IndexFormat::kInt32, Endian::k8in32, 0x1000) ==
        Three{0x01020304, 0x05060708, 0x090A0B0C});
  CHECK(rex::gpu::GetSingleIndexEndian(IndexFormat::kInt16, Endian::k8in32) == Endian::k8in16);
  CHECK(rex::gpu::GetSingleIndexEndian(IndexFormat::kInt16, Endian::k16in32) == Endian::kNone);
  CHECK(rex::gpu::GetSingleIndexEndian(IndexFormat::kInt32, Endian::k16in32) == Endian::k16in32);
}

REX_TEST_CASE("The size of a guest index buffer is in 16-bit units", "[gpu]") {
  const GuestIndexBuffer wide(IndexFormat::kInt32, Endian::k8in32, 0x1000, 4);
  CHECK(wide.GetCount() == 2);
  CHECK(wide.Read(kMemory.data(), 1) == 0x05060708);
  CHECK(wide.Read(kMemory.data(), 2) == 0);
  CHECK(wide.GetReadSize(5) == 8);
  const GuestIndexBuffer narrow(IndexFormat::kInt16, Endian::k8in16, 0x1002, 3);
  CHECK(narrow.GetCount() == 3);
  CHECK(narrow.GetReadAddress() == 0x1000);
  CHECK(narrow.GetReadSize(3) == 8);
  CHECK(narrow.Read(kMemory.data(), 3) == 0);
}
