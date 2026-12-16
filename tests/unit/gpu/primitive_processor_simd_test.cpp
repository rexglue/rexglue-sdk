/**
 * @file        tests/unit/gpu/primitive_processor_simd_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <memory>
#include <random>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/xenos/register.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/index_conversion.h"
#include "gpu/xenos/physical_memory.h"
#include "gpu/xenos/primitive_processor.h"
#include "gpu/xenos/shared_memory.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"

namespace {

using rex::test::RecordingPrimitiveProcessor;
using rex::test::UnusedSharedMemory;

constexpr std::array<u32, 6> kCounts = {0, 1, 15, 16, 17, 70};
constexpr u16 kReset16 = 0x1234;
constexpr u32 kMask24 = 0x00FFFFFF;
constexpr u32 kReset32 = 0x00ABCDEF;

std::vector<u16> Indices16(u32 count, bool with_reset, bool with_ffff) {
  std::mt19937 engine(7 + count);
  std::vector<u16> data(count);
  for (u16& value : data) {
    value = static_cast<u16>(engine() % 0x1000);
  }
  if (count && with_reset) {
    data[count - 1] = kReset16;
  }
  if (count > 1 && with_ffff) {
    data[count / 2] = 0xFFFF;
  }
  return data;
}

std::vector<u32> Indices32(u32 count, bool with_reset) {
  std::mt19937 engine(11 + count);
  std::vector<u32> data(count);
  for (u32& value : data) {
    value = engine() & 0x0FFFFFFF;
  }
  if (count && with_reset) {
    data[count - 1] = 0xF1000000 | kReset32;
  }
  return data;
}

template <typename T>
struct AlignedCopy {
  AlignedCopy(const std::vector<T>& values, size_t offset) : storage(values.size() + 64) {
    std::copy(values.begin(), values.end(), Begin(offset));
    start = Begin(offset);
  }
  T* Begin(size_t offset) {
    void* pointer = storage.data();
    size_t space = storage.size() * sizeof(T);
    std::align(16, sizeof(T), pointer, space);
    return static_cast<T*>(pointer) + offset;
  }
  std::vector<T> storage;
  T* start;
};

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct MemoryFixture {
  MemoryFixture() { rex::test::ReleaseTestMemory(); }
  ~MemoryFixture() { rex::test::ReleaseTestMemory(); }
};

struct TessellatedDraw {
  bool processed = false;
  rex::xenos::PrimitiveType host_primitive_type = rex::xenos::PrimitiveType::kNone;
  std::vector<u16> host_indices;
};

TessellatedDraw DrawTessellated(rex::xenos::PrimitiveType primitive_type,
                                rex::xenos::SourceSelect source, u32 count,
                                bool triangle_fans_supported) {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  UnusedSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  RecordingPrimitiveProcessor processor(registers, settings, title, shared);
  REQUIRE(processor.Init(triangle_fans_supported));

  constexpr u32 kIndexBase = 0x1000;
  if (source == rex::xenos::SourceSelect::kDMA) {
    auto* guest = memory.TranslatePhysical<u16*>(kIndexBase);
    for (u32 i = 0; i < count; ++i) {
      guest[i] = static_cast<u16>(100 + i);
    }
  }
  rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = primitive_type;
  initiator.source_select = source;
  initiator.major_mode = rex::xenos::MajorMode::kExplicit;
  initiator.index_size = rex::xenos::IndexFormat::kInt16;
  initiator.num_indices = count;
  registers[rex::xenos::Register::VGT_DRAW_INITIATOR] = initiator.value;
  rex::xenos::reg::VGT_DMA_SIZE dma_size{};
  dma_size.num_words = count;
  dma_size.swap_mode = rex::xenos::Endian::kNone;
  registers[rex::xenos::Register::VGT_DMA_SIZE] = dma_size.value;
  registers[rex::xenos::Register::VGT_DMA_BASE] = kIndexBase;
  rex::xenos::reg::VGT_OUTPUT_PATH_CNTL path{};
  path.path_select = rex::xenos::VGTOutputPath::kTessellationEnable;
  registers[rex::xenos::Register::VGT_OUTPUT_PATH_CNTL] = path.value;
  rex::xenos::reg::VGT_HOS_CNTL hos{};
  hos.tess_mode = rex::xenos::TessellationMode::kDiscrete;
  registers[rex::xenos::Register::VGT_HOS_CNTL] = hos.value;

  TessellatedDraw draw;
  rex::gpu::PrimitiveProcessor::ProcessingResult result{};
  draw.processed = processor.Process(result);
  if (draw.processed) {
    draw.host_primitive_type = result.host_primitive_type;
    draw.host_indices = processor.ReadIndices(result);
  }
  return draw;
}

}  // namespace

REX_TEST_CASE("16 bit reset scans match a plain loop", "[gpu][primitive_processor]") {
  for (const u32 count : kCounts) {
    for (const bool with_reset : {false, true}) {
      for (const bool with_ffff : {false, true}) {
        const auto values = Indices16(count, with_reset, with_ffff);
        bool want_reset = false;
        bool want_ffff = false;
        for (const u16 value : values) {
          want_reset |= value == kReset16;
          want_ffff |= value == 0xFFFF;
        }
        for (size_t offset = 0; offset < 8; ++offset) {
          AlignedCopy<u16> placed(values, offset);
          INFO("count " << count << " offset " << offset);
          CHECK(rex::gpu::IsResetIndexUsed(placed.start, count, kReset16) == want_reset);
          bool used = !want_reset;
          bool ffff = !want_ffff;
          rex::gpu::Get16BitResetIndexUsage(placed.start, count, kReset16, used, ffff);
          CHECK(used == want_reset);
          CHECK(ffff == want_ffff);
        }
      }
    }
  }
}

REX_TEST_CASE("32 bit reset scan masks before comparing", "[gpu][primitive_processor]") {
  for (const u32 count : kCounts) {
    for (const bool with_reset : {false, true}) {
      const auto values = Indices32(count, with_reset);
      bool want = false;
      for (const u32 value : values) {
        want |= (value & kMask24) == kReset32;
      }
      for (size_t offset = 0; offset < 4; ++offset) {
        AlignedCopy<u32> placed(values, offset);
        INFO("count " << count << " offset " << offset);
        CHECK(rex::gpu::IsResetIndexUsed(placed.start, count, kReset32, kMask24) == want);
      }
    }
  }
}

REX_TEST_CASE("16 bit reset replacement matches a plain loop", "[gpu][primitive_processor]") {
  for (const u32 count : kCounts) {
    const auto values = Indices16(count, true, true);
    for (size_t offset = 0; offset < 8; ++offset) {
      for (size_t dest_offset = 0; dest_offset < 8; ++dest_offset) {
        AlignedCopy<u16> source(values, offset);
        AlignedCopy<u16> dest16(std::vector<u16>(count), dest_offset);
        AlignedCopy<u32> dest32(std::vector<u32>(count), dest_offset % 4);
        rex::gpu::ReplaceResetIndex16To16(dest16.start, source.start, count, kReset16);
        rex::gpu::ReplaceResetIndex16To32(dest32.start, source.start, count, kReset16);
        INFO("count " << count << " source " << offset << " dest " << dest_offset);
        for (u32 i = 0; i < count; ++i) {
          const bool reset = values[i] == kReset16;
          REQUIRE(dest16.start[i] == (reset ? u16{0xFFFF} : values[i]));
          REQUIRE(dest32.start[i] == (reset ? UINT32_MAX : u32{values[i]}));
        }
      }
    }
  }
}

namespace {

template <rex::xenos::Endian HostSwap>
void CheckReplaceResetIndex32To24() {
  for (const u32 count : kCounts) {
    const auto values = Indices32(count, true);
    for (size_t offset = 0; offset < 4; ++offset) {
      for (size_t dest_offset = 0; dest_offset < 4; ++dest_offset) {
        AlignedCopy<u32> source(values, offset);
        AlignedCopy<u32> dest(std::vector<u32>(count), dest_offset);
        rex::gpu::ReplaceResetIndex32To24<HostSwap>(dest.start, source.start, count, kReset32,
                                                    kMask24);
        INFO("count " << count << " source " << offset << " dest " << dest_offset);
        for (u32 i = 0; i < count; ++i) {
          const u32 index = values[i] & kMask24;
          const u32 want = index != kReset32 ? rex::xenos::GPUSwap(index, HostSwap) : UINT32_MAX;
          REQUIRE(dest.start[i] == want);
        }
      }
    }
  }
}

}  // namespace

REX_TEST_CASE("32 bit reset replacement matches a plain loop for every host swap",
              "[gpu][primitive_processor]") {
  CheckReplaceResetIndex32To24<rex::xenos::Endian::kNone>();
  CheckReplaceResetIndex32To24<rex::xenos::Endian::k8in16>();
  CheckReplaceResetIndex32To24<rex::xenos::Endian::k8in32>();
  CheckReplaceResetIndex32To24<rex::xenos::Endian::k16in32>();
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A tessellated triangle strip is drawn as a list that keeps its winding",
                     "[gpu][primitive_processor]") {
  const std::vector<u16> want_auto = {0, 1, 2, 2, 1, 3, 2, 3, 4};
  const std::vector<u16> want_dma = {100, 101, 102, 102, 101, 103, 102, 103, 104};
  for (const bool fans_supported : {false, true}) {
    const auto auto_draw = DrawTessellated(rex::xenos::PrimitiveType::kTriangleStrip,
                                           rex::xenos::SourceSelect::kAutoIndex, 5, fans_supported);
    REQUIRE(auto_draw.processed);
    CHECK(auto_draw.host_primitive_type == rex::xenos::PrimitiveType::kTriangleList);
    CHECK(auto_draw.host_indices == want_auto);

    const auto dma_draw = DrawTessellated(rex::xenos::PrimitiveType::kTriangleStrip,
                                          rex::xenos::SourceSelect::kDMA, 5, fans_supported);
    REQUIRE(dma_draw.processed);
    CHECK(dma_draw.host_primitive_type == rex::xenos::PrimitiveType::kTriangleList);
    CHECK(dma_draw.host_indices == want_dma);
  }
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A tessellated triangle fan is drawn as a list with or without a fan buffer",
                     "[gpu][primitive_processor]") {
  const std::vector<u16> want_auto = {1, 2, 0, 2, 3, 0, 3, 4, 0};
  const std::vector<u16> want_dma = {101, 102, 100, 102, 103, 100, 103, 104, 100};
  for (const bool fans_supported : {false, true}) {
    const auto auto_draw = DrawTessellated(rex::xenos::PrimitiveType::kTriangleFan,
                                           rex::xenos::SourceSelect::kAutoIndex, 5, fans_supported);
    REQUIRE(auto_draw.processed);
    CHECK(auto_draw.host_primitive_type == rex::xenos::PrimitiveType::kTriangleList);
    CHECK(auto_draw.host_indices == want_auto);

    const auto dma_draw = DrawTessellated(rex::xenos::PrimitiveType::kTriangleFan,
                                          rex::xenos::SourceSelect::kDMA, 5, fans_supported);
    REQUIRE(dma_draw.processed);
    CHECK(dma_draw.host_primitive_type == rex::xenos::PrimitiveType::kTriangleList);
    CHECK(dma_draw.host_indices == want_dma);
  }
}

namespace {

constexpr u32 kFanBase = 0x1000;
constexpr u32 kFanCount = 5;

/** The list a 5 index fan from first converts to. */
std::vector<u16> FanList(u16 first) {
  return {static_cast<u16>(first + 1), static_cast<u16>(first + 2), first,
          static_cast<u16>(first + 2), static_cast<u16>(first + 3), first,
          static_cast<u16>(first + 3), static_cast<u16>(first + 4), first};
}

struct FanDraws {
  std::vector<u16> first;
  std::vector<u16> second;
  size_t conversions = 0;
  /** What the processor returned for the fault as needing no watch. */
  rex::PhysicalRange unwatch{0, UINT32_MAX};
};

/**
 * Draws a 16 bit DMA fan at base twice, with its indices from first_index and then second_index. A
 * write_address other than UINT32_MAX notifies the listeners of a fault there during the first
 * conversion, before the indices are read. A writeback_address other than UINT32_MAX writes the
 * second indices there as GPU output instead of at base, through GetPhysicalForWriteback.
 */
FanDraws DrawFanTwice(u16 first_index, u16 second_index, u32 write_address, u32 base = kFanBase,
                      u32 writeback_address = UINT32_MAX) {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  UnusedSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  RecordingPrimitiveProcessor processor(registers, settings, title, shared);
  REQUIRE(processor.Init(false));

  auto write_indices = [&](u16 first, u16* guest) {
    for (u32 i = 0; i < kFanCount; ++i) {
      guest[i] = static_cast<u16>(first + i);
    }
  };
  rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = rex::xenos::PrimitiveType::kTriangleFan;
  initiator.source_select = rex::xenos::SourceSelect::kDMA;
  initiator.major_mode = rex::xenos::MajorMode::kExplicit;
  initiator.index_size = rex::xenos::IndexFormat::kInt16;
  initiator.num_indices = kFanCount;
  registers[rex::xenos::Register::VGT_DRAW_INITIATOR] = initiator.value;
  rex::xenos::reg::VGT_DMA_SIZE dma_size{};
  dma_size.num_words = kFanCount;
  dma_size.swap_mode = rex::xenos::Endian::kNone;
  registers[rex::xenos::Register::VGT_DMA_SIZE] = dma_size.value;
  registers[rex::xenos::Register::VGT_DMA_BASE] = base;

  FanDraws draws;
  bool written = write_address == UINT32_MAX;
  processor.on_convert = [&] {
    if (written) {
      return;
    }
    written = true;
    for (rex::IPhysicalWriteListener* listener : title.listeners) {
      const rex::PhysicalRange unwatch = listener->OnPhysicalWrite({write_address, 0x1000}, false);
      if (listener == static_cast<rex::IPhysicalWriteListener*>(&processor)) {
        draws.unwatch = unwatch;
      }
    }
  };

  rex::gpu::PrimitiveProcessor::ProcessingResult result{};
  write_indices(first_index, memory.TranslatePhysical<u16*>(base));
  REQUIRE(processor.Process(result));
  draws.first = processor.ReadIndices(result);
  if (writeback_address == UINT32_MAX) {
    write_indices(second_index, memory.TranslatePhysical<u16*>(base));
  } else {
    u16* guest = rex::gpu::GetPhysicalForWriteback<u16>(title, &processor, writeback_address,
                                                        kFanCount * sizeof(u16));
    REQUIRE(guest);
    write_indices(second_index, guest);
  }
  REQUIRE(processor.Process(result));
  draws.second = processor.ReadIndices(result);
  draws.conversions = processor.Conversions();
  return draws;
}

}  // namespace

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A converted index buffer written during its conversion is converted again",
                     "[gpu][primitive_processor]") {
  // The fault fires before the store lands, so the first draw still sees the old indices. A fault
  // elsewhere in the 256 KB bucket also unwatches the indices.
  for (const u32 write_address : {kFanBase, 0x10000u}) {
    INFO("write at " << write_address);
    const FanDraws draws = DrawFanTwice(100, 200, write_address);
    CHECK(draws.first == FanList(100));
    CHECK(draws.second == FanList(200));
    CHECK(draws.conversions == 2);
  }
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A converted index buffer is reused when no write overlaps its conversion",
                     "[gpu][primitive_processor]") {
  for (const u32 write_address : {UINT32_MAX, 0x80000u}) {
    INFO("write at " << write_address);
    const FanDraws draws = DrawFanTwice(100, 100, write_address);
    CHECK(draws.first == FanList(100));
    CHECK(draws.second == FanList(100));
    CHECK(draws.conversions == 1);
  }
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A write in another bucket does not unwatch a pending index conversion",
                     "[gpu][primitive_processor]") {
  // The kernel unwatches at most what each listener returns. Shared memory returns its 64 page
  // block, which is 1 MB on 16 KiB pages, so the processor has to stop at the written bucket.
  const FanDraws draws = DrawFanTwice(100, 100, 0x1000, 0x41000);
  CHECK(draws.unwatch.address == 0);
  CHECK(draws.unwatch.length == 0x40000);
  CHECK(draws.second == FanList(100));
  CHECK(draws.conversions == 1);
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "A GPU writeback over a converted index buffer converts it again",
                     "[gpu][primitive_processor]") {
  // Resolve and memexport readback write guest memory without a write watch firing.
  for (const u32 writeback_address : {kFanBase, 0xC0000000u | kFanBase, kFanBase + 4}) {
    INFO("writeback at " << writeback_address);
    const FanDraws draws = DrawFanTwice(100, 200, UINT32_MAX, kFanBase, writeback_address);
    CHECK(draws.first == FanList(100));
    CHECK(draws.conversions == 2);
    if (writeback_address == kFanBase + 4) {
      // Overlapping the tail: the indices are 100, 101, 200, 201, 202.
      CHECK(draws.second == std::vector<u16>{101, 200, 100, 200, 201, 100, 201, 202, 100});
    } else {
      CHECK(draws.second == FanList(200));
    }
  }
}

namespace {

using rex::gpu::PrimitiveProcessor;

constexpr u32 kPatchBase = 0x2000;

struct PatchDraw {
  PrimitiveProcessor::ProcessingResult result{};
  std::vector<u32> host_indices;
};

/**
 * Draws 32 bit DMA quad patches at kPatchBase once per tessellation mode without full 32 bit
 * indices, with guest words holding host_words swapped by endian.
 */
std::vector<PatchDraw> DrawQuadPatches(const std::vector<u32>& host_words,
                                       rex::xenos::Endian endian,
                                       const std::vector<rex::xenos::TessellationMode>& modes,
                                       size_t* conversions = nullptr) {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  UnusedSharedMemory shared(title);
  rex::xenos::RegisterFile registers;
  RecordingPrimitiveProcessor processor(registers, settings, title, shared);
  processor.allow_32bit_conversions = true;
  REQUIRE(processor.Init(true, false));

  auto* guest = memory.TranslatePhysical<u32*>(kPatchBase);
  for (size_t i = 0; i < host_words.size(); ++i) {
    guest[i] = rex::xenos::GPUSwap(host_words[i], endian);
  }
  const u32 count = static_cast<u32>(host_words.size());
  rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = rex::xenos::PrimitiveType::kQuadPatch;
  initiator.source_select = rex::xenos::SourceSelect::kDMA;
  initiator.major_mode = rex::xenos::MajorMode::kExplicit;
  initiator.index_size = rex::xenos::IndexFormat::kInt32;
  initiator.num_indices = count;
  registers[rex::xenos::Register::VGT_DRAW_INITIATOR] = initiator.value;
  rex::xenos::reg::VGT_DMA_SIZE dma_size{};
  dma_size.num_words = count * 2;
  dma_size.swap_mode = endian;
  registers[rex::xenos::Register::VGT_DMA_SIZE] = dma_size.value;
  registers[rex::xenos::Register::VGT_DMA_BASE] = kPatchBase;
  rex::xenos::reg::VGT_OUTPUT_PATH_CNTL path{};
  path.path_select = rex::xenos::VGTOutputPath::kTessellationEnable;
  registers[rex::xenos::Register::VGT_OUTPUT_PATH_CNTL] = path.value;

  std::vector<PatchDraw> draws;
  for (const rex::xenos::TessellationMode mode : modes) {
    rex::xenos::reg::VGT_HOS_CNTL hos{};
    hos.tess_mode = mode;
    registers[rex::xenos::Register::VGT_HOS_CNTL] = hos.value;
    PatchDraw& draw = draws.emplace_back();
    REQUIRE(processor.Process(draw.result));
    if (draw.result.index_buffer_type == PrimitiveProcessor::kHostConverted) {
      draw.host_indices = processor.ReadConvertedIndices32(draw.result);
    }
  }
  if (conversions) {
    *conversions = processor.Conversions();
  }
  return draws;
}

std::vector<u32> FloatBits(const std::vector<float>& values) {
  std::vector<u32> bits;
  bits.reserve(values.size());
  for (const float value : values) {
    bits.push_back(std::bit_cast<u32>(value));
  }
  return bits;
}

}  // namespace

REX_TEST_CASE("a 24 bit tessellation factor keeps the sign, the exponent and NaN",
              "[gpu][primitive_processor][tessellation]") {
  auto round_trip = [](float factor) {
    const u32 encoded = PrimitiveProcessor::TessellationFactorTo24Bit(std::bit_cast<u32>(factor));
    CHECK(encoded <= rex::xenos::kVertexIndexMask);
    return std::bit_cast<float>(encoded << PrimitiveProcessor::kTessellationFactor24BitShift);
  };
  for (const float factor : {0.0f, 1.0f, 4.0f, 7.5f, 14.0f, 63.0f, -2.0f}) {
    CHECK(round_trip(factor) == factor);
  }
  // Only the low 8 mantissa bits are dropped.
  CHECK(round_trip(std::bit_cast<float>(0x3F8000FFu)) == 1.0f);
  CHECK(std::isinf(round_trip(std::bit_cast<float>(0x7F800000u))));
  // A NaN with only low mantissa bits must not turn into infinity.
  CHECK(std::isnan(round_trip(std::bit_cast<float>(0x7F800001u))));
  CHECK(std::isnan(round_trip(std::bit_cast<float>(0xFFC00000u))));
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "Adaptive edge factors survive the 24 bit index conversion as float bits",
                     "[gpu][primitive_processor][tessellation]") {
  const std::vector<float> factors = {7.5f, 4.0f, 0.0f, 15.0f, 1.0f, 2.5f, 3.0f, 0.5f};
  for (const rex::xenos::Endian endian :
       {rex::xenos::Endian::kNone, rex::xenos::Endian::k8in32, rex::xenos::Endian::k16in32}) {
    INFO("endian " << static_cast<u32>(endian));
    const auto draws =
        DrawQuadPatches(FloatBits(factors), endian, {rex::xenos::TessellationMode::kAdaptive});
    const PatchDraw& draw = draws[0];
    REQUIRE(draw.result.index_buffer_type == PrimitiveProcessor::kHostConverted);
    CHECK(draw.result.host_tessellation_factors_24bit);
    CHECK(draw.result.host_shader_index_endian == rex::xenos::Endian::kNone);
    REQUIRE(draw.host_indices.size() == factors.size());
    for (size_t i = 0; i < factors.size(); ++i) {
      CHECK(draw.host_indices[i] <= rex::xenos::kVertexIndexMask);
      CHECK(std::bit_cast<float>(draw.host_indices[i]
                                 << PrimitiveProcessor::kTessellationFactor24BitShift) ==
            factors[i]);
    }
  }
}

REX_TEST_CASE_METHOD(MemoryFixture, "A GPU writeback elsewhere keeps a converted index buffer",
                     "[gpu][primitive_processor]") {
  // The writeback range is exact, so a write next to the indices in the same bucket keeps them.
  for (const u32 writeback_address : {kFanBase + kFanCount * 2, kFanBase - 0x10, 0x80000u}) {
    INFO("writeback at " << writeback_address);
    const FanDraws draws = DrawFanTwice(100, 200, UINT32_MAX, kFanBase, writeback_address);
    CHECK(draws.second == FanList(100));
    CHECK(draws.conversions == 1);
  }
}

REX_TEST_CASE_METHOD(MemoryFixture, "A converted index buffer in a mirror reads physical memory",
                     "[gpu][primitive_processor]") {
  // 0xC0000000 and up is the tail writeback and XPS range, which mirrors physical memory. A write
  // to the physical indices converts them again.
  const FanDraws draws = DrawFanTwice(100, 200, kFanBase, 0xC0000000u | kFanBase);
  CHECK(draws.first == FanList(100));
  CHECK(draws.second == FanList(200));
  CHECK(draws.conversions == 2);
}

REX_TEST_CASE_METHOD(MemoryFixture, "A guest index buffer in a mirror has its physical base",
                     "[gpu][primitive_processor]") {
  XenosOwner settings;
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::TestSharedMemory shared(title);
  shared.record = true;
  rex::xenos::RegisterFile registers;
  RecordingPrimitiveProcessor processor(registers, settings, title, shared);
  REQUIRE(processor.Init(false));

  constexpr u32 kCount = 6;
  rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = rex::xenos::PrimitiveType::kTriangleList;
  initiator.source_select = rex::xenos::SourceSelect::kDMA;
  initiator.major_mode = rex::xenos::MajorMode::kExplicit;
  initiator.index_size = rex::xenos::IndexFormat::kInt16;
  initiator.num_indices = kCount;
  registers[rex::xenos::Register::VGT_DRAW_INITIATOR] = initiator.value;
  rex::xenos::reg::VGT_DMA_SIZE dma_size{};
  dma_size.num_words = kCount;
  dma_size.swap_mode = rex::xenos::Endian::kNone;
  registers[rex::xenos::Register::VGT_DMA_SIZE] = dma_size.value;

  for (const u32 base : {0x20002000u, 0x60002000u, 0xA0002000u, 0xC0002000u}) {
    INFO("base " << base);
    registers[rex::xenos::Register::VGT_DMA_BASE] = base;
    rex::gpu::PrimitiveProcessor::ProcessingResult result{};
    REQUIRE(processor.Process(result));
    CHECK(result.index_buffer_type ==
          rex::gpu::PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA);
    CHECK(result.guest_index_base == 0x2000);
  }
  // Only the first draw uploads, the others find the physical pages valid.
  REQUIRE(shared.recorded.size() == 1);
  CHECK(shared.recorded[0].first == 0x2000u >> shared.PageSizeLog2());
}

REX_TEST_CASE_METHOD(MemoryFixture,
                     "One buffer converts apart for adaptive factors and 24 bit patch indices",
                     "[gpu][primitive_processor][tessellation]") {
  const std::vector<u32> words = {0x40F00000u, 0x00000005u, 0x01000006u, 0x00000007u};
  size_t conversions = 0;
  const auto draws = DrawQuadPatches(
      words, rex::xenos::Endian::k8in32,
      {rex::xenos::TessellationMode::kAdaptive, rex::xenos::TessellationMode::kDiscrete,
       rex::xenos::TessellationMode::kAdaptive},
      &conversions);
  CHECK(conversions == 2);
  CHECK(draws[0].result.host_tessellation_factors_24bit);
  CHECK(draws[0].host_indices[0] == 0x0040F000u);
  CHECK_FALSE(draws[1].result.host_tessellation_factors_24bit);
  CHECK(draws[1].host_indices == std::vector<u32>{0x00F00000u, 5u, 6u, 7u});
  CHECK(draws[2].result.host_tessellation_factors_24bit);
  CHECK(draws[2].host_indices == draws[0].host_indices);
}
