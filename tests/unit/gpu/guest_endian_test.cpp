/**
 * @file        tests/unit/gpu/guest_endian_test.cpp
 * @brief       Guest memory stores and loads with the GPUENDIAN swap of a PM4 address operand.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <array>
#include <chrono>
#include <cstring>
#include <thread>
#include <utility>
#include <vector>

#include <rex/xenos/format.h>
#include <rex/xenos/packet.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/guest_endian.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "gpu/xenos/screen_extent.h"
#include "test_memory.h"

namespace {

using rex::u16;
using rex::u32;
using rex::u8;
using rex::xenos::Endian;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

constexpr std::array<Endian, 4> kEndians = {Endian::kNone, Endian::k8in16, Endian::k8in32,
                                            Endian::k16in32};

/** Where each memory byte of a dword comes from in the GPU's little endian dword, per mode. */
constexpr std::array<std::array<u32, 4>, 4> kBytePermutations = {{
    {0, 1, 2, 3},
    {1, 0, 3, 2},
    {3, 2, 1, 0},
    {2, 3, 0, 1},
}};

/** The memory bytes for little endian GPU bytes under a swap, built without GPUSwap. */
std::vector<u8> Swapped(const std::vector<u8>& little_endian, Endian endian) {
  const auto& permutation = kBytePermutations[std::to_underlying(endian)];
  std::vector<u8> result(little_endian.size());
  for (size_t i = 0; i < little_endian.size(); ++i) {
    result[i] = little_endian[(i & ~size_t(3)) + permutation[i & 3]];
  }
  return result;
}

std::vector<u8> LittleEndianWords(const rex::gpu::ScreenExtentReport& words) {
  std::vector<u8> bytes;
  for (u16 word : words) {
    bytes.push_back(u8(word));
    bytes.push_back(u8(word >> 8));
  }
  return bytes;
}

std::vector<u8> ReadBytes(rex::kernel::GuestAddressSpace& memory, u32 physical, size_t size) {
  std::vector<u8> bytes(size);
  std::memcpy(bytes.data(), memory.TranslatePhysical<const u8*>(physical), size);
  return bytes;
}

u32 GetBig(rex::kernel::GuestAddressSpace& memory, u32 physical) {
  return memory.TranslatePhysical<const be_u32*>(physical)->Load(std::memory_order_acquire);
}

u32 AllocatePhysical(rex::kernel::GuestAddressSpace& memory) {
  const u32 block = memory.SystemHeapAlloc(0x4000, 0x1000, rex::kernel::kSystemHeapPhysical);
  REQUIRE(block != 0);
  return memory.GetPhysicalAddress(block);
}

}  // namespace

REX_TEST_CASE("Guest endian operands split into a dword address and a swap", "[gpu][endian]") {
  for (Endian endian : kEndians) {
    const auto split = rex::gpu::SplitGuestEndianAddress(0x1234567C | std::to_underlying(endian));
    CHECK(split.address == 0x1234567C);
    CHECK(split.endian == endian);
  }
}

REX_TEST_CASE_METHOD(Fixture, "Guest endian stores and loads follow each swap mode",
                     "[gpu][endian]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  const u32 base = AllocatePhysical(memory);
  const std::vector<u8> value_bytes = {0x44, 0x33, 0x22, 0x11};

  for (u32 i = 0; i < kEndians.size(); ++i) {
    CAPTURE(i);
    const u32 operand = (base + i * 0x10) | i;
    REQUIRE(rex::gpu::StoreReleaseWithEndian(title, operand, 0x11223344));
    CHECK(ReadBytes(memory, base + i * 0x10, 4) == Swapped(value_bytes, kEndians[i]));
    auto loaded = rex::gpu::LoadAcquireWithEndian(title, operand);
    REQUIRE(loaded);
    CHECK(*loaded == 0x11223344);
  }
  // k8in32 is the guest CPU's own order, kNone the GPU's.
  CHECK(GetBig(memory, base + 0x20) == 0x11223344);
  CHECK(GetBig(memory, base + 0x00) == 0x44332211);
}

REX_TEST_CASE_METHOD(Fixture, "Guest endian word stores pack two words per dword",
                     "[gpu][endian]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  const u32 base = AllocatePhysical(memory);
  const std::array<u16, 4> words = {0x0102, 0x0304, 0x0506, 0x0708};
  const std::array<std::vector<u8>, 4> expected = {{
      {0x02, 0x01, 0x04, 0x03, 0x06, 0x05, 0x08, 0x07},
      {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08},
      {0x03, 0x04, 0x01, 0x02, 0x07, 0x08, 0x05, 0x06},
      {0x04, 0x03, 0x02, 0x01, 0x08, 0x07, 0x06, 0x05},
  }};
  for (u32 i = 0; i < kEndians.size(); ++i) {
    CAPTURE(i);
    const u32 address = base + i * 0x10;
    std::memset(memory.TranslatePhysical<u8*>(address), 0xEE, 0x10);
    REQUIRE(rex::gpu::StoreReleaseWordsWithEndian(title, address | i, words));
    CHECK(ReadBytes(memory, address, 8) == expected[i]);
    // Nothing past the last word.
    CHECK(ReadBytes(memory, address + 8, 4) == std::vector<u8>(4, 0xEE));
  }
}

REX_TEST_CASE_METHOD(Fixture, "EVENT_WRITE_EXT writes the screen extent in its endian mode",
                     "[gpu][endian][extent]") {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  const u32 ring = AllocatePhysical(memory);
  const u32 writeback = ring + 0x1000;
  const u32 reports = ring + 0x2000;
  constexpr u32 kStride = 0x20;
  constexpr u32 kWritePointerRegister = 0x01C5;

  std::vector<u32> packets;
  for (u32 i = 0; i < kEndians.size(); ++i) {
    std::memset(memory.TranslatePhysical<u8*>(reports + i * kStride), 0xEE, kStride);
    packets.insert(packets.end(), {rex::xenos::BuildPacketType3(rex::xenos::PM4_EVENT_WRITE_EXT, 2),
                                   rex::xenos::SCREEN_EXT_RPT, (reports + i * kStride) | i});
  }
  for (u32 i = 0; i < packets.size(); ++i) {
    *memory.TranslatePhysical<be_u32*>(ring + i * 4) = packets[i];
  }
  driver.InitializeRingBuffer(ring, 9);
  driver.EnableReadPointerWriteBack(writeback, 6);
  driver.WriteRegister(kWritePointerRegister, u32(packets.size()));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (GetBig(memory, writeback) != packets.size() &&
         std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE(GetBig(memory, writeback) == packets.size());

  REQUIRE_FALSE(driver.screen_extent_init_empty.Get());
  const rex::gpu::ScreenExtentReport& report = rex::gpu::kScreenExtentLegacyReport;
  const std::vector<u8> little_endian = LittleEndianWords(report);
  for (u32 i = 0; i < kEndians.size(); ++i) {
    CAPTURE(i);
    const u32 address = reports + i * kStride;
    CHECK(ReadBytes(memory, address, 12) == Swapped(little_endian, kEndians[i]));
    CHECK(ReadBytes(memory, address + 12, 4) == std::vector<u8>(4, 0xEE));
  }
  // k8in16, the mode D3D uses, gives the guest CPU big endian words.
  for (u32 w = 0; w < report.size(); ++w) {
    CHECK(memory.TranslatePhysical<const be_u16*>(reports + kStride + w * 2)
              ->Load(std::memory_order_acquire) == report[w]);
  }

  driver.DetachTitle();
  driver.Shutdown();
}
