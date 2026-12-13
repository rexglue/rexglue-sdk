/**
 * @file        tests/unit/gpu/primitive_processor_cache_test.cpp
 * @brief       The cache of converted index buffers against guest writes to their indices.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <vector>

#include <rex/guest.h>
#include <rex/settings_registry.h>
#include <rex/xenos/register.h>

#include "fake_title_context.h"
#include "gpu_test_double.h"
#include "gpu/xenos/primitive_processor.h"
#include "gpu/xenos/xenos_settings.h"
#include "test_memory.h"

namespace {

using rex::u16;
using rex::u32;
using rex::test::RecordingPrimitiveProcessor;
using rex::test::UnusedSharedMemory;

constexpr u32 kIndexBase = 0x1000;
constexpr u32 kIndexCount = 6;
constexpr u32 kIndexBytes = kIndexCount * sizeof(u16);

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** A 16 bit triangle fan from guest memory, which a host without fans converts to a list. */
struct FanDraw {
  FanDraw()
      : memory(rex::test::GetTestMemory()),
        title(memory),
        shared(title),
        processor(registers, settings, title, shared) {
    REQUIRE(processor.Init(false));
    WriteIndices(100);
    rex::xenos::reg::VGT_DRAW_INITIATOR initiator{};
    initiator.prim_type = rex::xenos::PrimitiveType::kTriangleFan;
    initiator.source_select = rex::xenos::SourceSelect::kDMA;
    initiator.major_mode = rex::xenos::MajorMode::kExplicit;
    initiator.index_size = rex::xenos::IndexFormat::kInt16;
    initiator.num_indices = kIndexCount;
    registers[rex::xenos::Register::VGT_DRAW_INITIATOR] = initiator.value;
    rex::xenos::reg::VGT_DMA_SIZE dma_size{};
    dma_size.num_words = kIndexCount;
    dma_size.swap_mode = rex::xenos::Endian::kNone;
    registers[rex::xenos::Register::VGT_DMA_SIZE] = dma_size.value;
    registers[rex::xenos::Register::VGT_DMA_BASE] = kIndexBase;
  }

  void WriteIndices(u16 first) {
    auto* guest = memory.TranslatePhysical<u16*>(kIndexBase);
    for (u32 i = 0; i < kIndexCount; ++i) {
      guest[i] = static_cast<u16>(first + i);
    }
  }

  /** A guest write to the indices, as the write watch reports it. */
  void GuestWrite(u16 first) {
    WriteIndices(first);
    processor.OnPhysicalWrite(rex::PhysicalRange{kIndexBase, kIndexBytes}, true);
  }

  std::vector<u16> Draw() {
    rex::gpu::PrimitiveProcessor::ProcessingResult result{};
    REQUIRE(processor.Process(result));
    REQUIRE(result.host_primitive_type == rex::xenos::PrimitiveType::kTriangleList);
    return processor.ReadIndices(result);
  }

  XenosOwner settings;
  rex::kernel::GuestAddressSpace& memory;
  rex::test::FakeTitleContext title;
  UnusedSharedMemory shared;
  rex::xenos::RegisterFile registers;
  RecordingPrimitiveProcessor processor;
};

/** The triangle list of a 6 index fan whose indices start at first, the fan center last. */
std::vector<u16> FanList(u16 first) {
  std::vector<u16> list;
  for (u16 i = 1; i + 1 < kIndexCount; ++i) {
    list.insert(list.end(), {static_cast<u16>(first + i), static_cast<u16>(first + i + 1), first});
  }
  return list;
}

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "a converted index buffer is reused for the same draw",
                     "[gpu][primitive_processor]") {
  FanDraw draw;
  CHECK(draw.Draw() == FanList(100));
  CHECK(draw.Draw() == FanList(100));
  CHECK(draw.processor.Conversions() == 1);
}

REX_TEST_CASE_METHOD(Fixture, "a guest write to cached indices converts them again",
                     "[gpu][primitive_processor]") {
  FanDraw draw;
  CHECK(draw.Draw() == FanList(100));
  draw.GuestWrite(200);
  CHECK(draw.Draw() == FanList(200));
  CHECK(draw.processor.Conversions() == 2);
}

REX_TEST_CASE_METHOD(Fixture, "a conversion whose indices are written while it runs is not cached",
                     "[gpu][primitive_processor]") {
  FanDraw draw;
  draw.processor.on_convert = [&draw] {
    draw.processor.on_convert = nullptr;
    draw.GuestWrite(200);
  };
  draw.Draw();
  CHECK(draw.Draw() == FanList(200));
  CHECK(draw.processor.Conversions() == 2);
  CHECK(draw.Draw() == FanList(200));
  CHECK(draw.processor.Conversions() == 2);
}

REX_TEST_CASE_METHOD(Fixture, "a write elsewhere while a conversion runs leaves it cached",
                     "[gpu][primitive_processor]") {
  FanDraw draw;
  draw.processor.on_convert = [&draw] {
    draw.processor.on_convert = nullptr;
    draw.processor.OnPhysicalWrite(rex::PhysicalRange{kIndexBase + 0x10000, kIndexBytes}, true);
  };
  CHECK(draw.Draw() == FanList(100));
  CHECK(draw.Draw() == FanList(100));
  CHECK(draw.processor.Conversions() == 1);
}
