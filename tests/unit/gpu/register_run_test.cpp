/**
 * @file        tests/unit/gpu/register_run_test.cpp
 * @brief       Register runs written through WriteRegistersFromMem and one register at a time.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <catch2/benchmark/catch_benchmark.hpp>

#include <cstring>
#include <initializer_list>
#include <memory>
#include <random>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/bit.h>
#include <rex/memory.h>
#include <rex/xenos/register.h>

#include "fake_title_context.h"
#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "test_memory.h"
#include "ucode_corpus.h"
#include "xenos/shader/shader.h"

namespace {

using rex::u32;
using rex::u64;
using rex::xenos::Register;
using rex::xenos::RegisterFile;

constexpr u32 kRegisterCount = static_cast<u32>(RegisterFile::kRegisterCount);

constexpr u32 Reg(Register reg) {
  return std::to_underlying(reg);
}

/** A command processor with no worker that counts its register writes. */
class RegisterRunCommandProcessor final : public rex::gpu::CommandProcessor {
 public:
  RegisterRunCommandProcessor(rex::gpu::null::NullXenosGraphicsDriver& driver,
                              rex::test::FakeTitleContext& title)
      : CommandProcessor(&driver, rex::TitleInfo{}, title, title, title) {}

  void IssueSwap(u32, u32, u32) override {}

  void WriteRegister(u32 index, u32 value) override {
    ++write_register_calls;
    CommandProcessor::WriteRegister(index, value);
  }

  using CommandProcessor::ConstantBuffer;
  using CommandProcessor::current_constant_buffers_up_to_date_;
  using CommandProcessor::current_float_constant_map_pixel_;
  using CommandProcessor::current_float_constant_map_vertex_;
  using CommandProcessor::frame_open_;
  using CommandProcessor::GetGammaRamp256EntryTable;
  using CommandProcessor::GetGammaRampPWLRGB;
  using CommandProcessor::IsConstantBufferUpToDate;
  using CommandProcessor::ReadRegisterValue;
  using CommandProcessor::UpdateFloatConstantMaps;
  using CommandProcessor::vertex_buffers_in_sync_;
  using CommandProcessor::WriteRegistersFromMem;

  const std::unordered_map<u32, u32>& ExtendedRegisters() const {
    return extended_register_values_;
  }

  u32 write_register_calls = 0;
  u32 table_writes = 0;
  u32 pwl_writes = 0;

 protected:
  bool SetupContext() override { return true; }
  void ShutdownContext() override {}
  rex::gpu::Shader* LoadShader(rex::xenos::ShaderType, u32, const u32*, u32) override {
    return nullptr;
  }
  bool IssueDraw(rex::xenos::PrimitiveType, u32, IndexBuffer*, bool) override { return true; }
  bool IssueCopy() override { return true; }
  void OnGammaRamp256EntryTableValueWritten() override { ++table_writes; }
  void OnGammaRampPWLValueWritten() override { ++pwl_writes; }
};

/** One processor with its own register file and its own store log. */
struct Harness {
  Harness() : title(rex::test::GetTestMemory()), cp(driver, title) {}

  rex::test::FakeTitleContext title;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  RegisterRunCommandProcessor cp;
};

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

/** The values as the ring holds them, big endian. */
std::vector<u32> ToRing(const std::vector<u32>& values) {
  std::vector<u32> ring(values.size());
  for (size_t i = 0; i < values.size(); ++i) {
    ring[i] = rex::byte_swap(values[i]);
  }
  return ring;
}

/** The loop WriteRegistersFromMem ran before runs were written in bulk. */
void WritePerRegister(RegisterRunCommandProcessor& cp, u32 start, const u32* data, u32 count) {
  for (u32 i = 0; i < count; ++i) {
    cp.WriteRegister(start + i, rex::memory::load<be_u32>(data + i));
  }
}

/** The first register index whose values differ, or kRegisterCount. */
u32 FirstDifference(Harness& a, Harness& b) {
  const RegisterFile& ra = *a.driver.GetRegisterFile();
  const RegisterFile& rb = *b.driver.GetRegisterFile();
  for (u32 i = 0; i < kRegisterCount; ++i) {
    if (ra.values[i] != rb.values[i]) {
      return i;
    }
  }
  return kRegisterCount;
}

std::vector<std::pair<u32, u32>> Stores(Harness& h) {
  std::vector<std::pair<u32, u32>> stores;
  for (const auto& store : h.title.GetStores()) {
    stores.emplace_back(store.address, store.value);
  }
  return stores;
}

void CheckSameState(Harness& a, Harness& b) {
  CHECK(FirstDifference(a, b) == kRegisterCount);
  CHECK(a.cp.ExtendedRegisters() == b.cp.ExtendedRegisters());
  CHECK(std::memcmp(a.cp.GetGammaRamp256EntryTable(), b.cp.GetGammaRamp256EntryTable(),
                    size_t{256} * sizeof(rex::xenos::reg::DC_LUT_30_COLOR)) == 0);
  CHECK(std::memcmp(a.cp.GetGammaRampPWLRGB(), b.cp.GetGammaRampPWLRGB(),
                    size_t{128} * 3 * sizeof(rex::xenos::reg::DC_LUT_PWL_DATA)) == 0);
  CHECK(a.cp.table_writes == b.cp.table_writes);
  CHECK(a.cp.pwl_writes == b.cp.pwl_writes);
  CHECK(Stores(a) == Stores(b));
  CHECK(a.cp.current_constant_buffers_up_to_date_ == b.cp.current_constant_buffers_up_to_date_);
  CHECK(a.cp.vertex_buffers_in_sync_[0] == b.cp.vertex_buffers_in_sync_[0]);
  CHECK(a.cp.vertex_buffers_in_sync_[1] == b.cp.vertex_buffers_in_sync_[1]);
}

/** Writes the run through WriteRegistersFromMem on `bulk` and one register at a time on `ref`. */
void WriteBoth(Harness& bulk, Harness& ref, u32 start, const std::vector<u32>& values) {
  std::vector<u32> ring = ToRing(values);
  const auto count = static_cast<u32>(values.size());
  bulk.cp.WriteRegistersFromMem(start, ring.data(), count);
  WritePerRegister(ref.cp, start, ring.data(), count);
}

/** Sets a register on both processors one at a time. */
void Preset(Harness& a, Harness& b, Register reg, u32 value) {
  a.cp.WriteRegister(Reg(reg), value);
  b.cp.WriteRegister(Reg(reg), value);
}

std::vector<u32> Sequence(u32 count, u32 seed) {
  std::vector<u32> values(count);
  for (u32 i = 0; i < count; ++i) {
    values[i] = seed + i * 0x01010101u;
  }
  return values;
}

u32 AllocateScratchPage() {
  auto& memory = rex::test::GetTestMemory();
  const u32 block = memory.SystemHeapAlloc(0x1000, 0x1000, rex::kernel::kSystemHeapPhysical);
  return memory.GetPhysicalAddress(block);
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "register runs in bulk leave the state one register at a time leaves",
                     "[gpu][xenos][register_run]") {
  auto bulk = std::make_unique<Harness>();
  auto ref = std::make_unique<Harness>();
  Preset(*bulk, *ref, Register::SCRATCH_ADDR, AllocateScratchPage());
  Preset(*bulk, *ref, Register::SCRATCH_UMSK, 0xFF);
  Preset(*bulk, *ref, Register::DC_LUT_WRITE_EN_MASK, 0b111);

  const auto run = [&](u32 start, const std::vector<u32>& values) {
    INFO("run at " << std::hex << start << ", " << std::dec << values.size() << " registers");
    WriteBoth(*bulk, *ref, start, values);
    CheckSameState(*bulk, *ref);
  };

  run(0x2300, Sequence(0x27, 0x10203040));
  run(0x0570, Sequence(0x20, 0x55000000));
  run(0x0A2F, Sequence(5, 0x00001000));
  // Table mode: RW_MODE 0, index 5, then one sequential color.
  run(Reg(Register::DC_LUT_RW_MODE), {0, 5, 0xABCDEF00});
  // 30_COLOR must use the write enable mask from before the run.
  Preset(*bulk, *ref, Register::DC_LUT_WRITE_EN_MASK, 0b101);
  run(Reg(Register::DC_LUT_30_COLOR), {0x3FF003FF, 0x12345678, 0b010});
  // PWL mode: RW_MODE 1 and index 3, all components enabled, then three PWL values.
  run(Reg(Register::DC_LUT_RW_MODE), {1, 3});
  run(Reg(Register::DC_LUT_WRITE_EN_MASK) - 1, {0, 0b111});
  for (u32 i = 0; i < 3; ++i) {
    run(Reg(Register::DC_LUT_PWL_DATA), {0x12340000u + i * 0x01000040u});
  }
  run(kRegisterCount - 0x13, Sequence(0x20, 0x77000000));
  run(Reg(Register::SHADER_CONSTANT_511_W) - 3, Sequence(8, 0x3F800000));

  CHECK(bulk->cp.table_writes == 2);
  CHECK(bulk->cp.pwl_writes == 3);
  CHECK(Stores(*bulk).size() == 8);
}

REX_TEST_CASE_METHOD(Fixture, "random register runs in bulk match the runs one register at a time",
                     "[gpu][xenos][register_run]") {
  auto bulk = std::make_unique<Harness>();
  auto ref = std::make_unique<Harness>();
  Preset(*bulk, *ref, Register::SCRATCH_ADDR, AllocateScratchPage());
  Preset(*bulk, *ref, Register::SCRATCH_UMSK, 0xFF);

  // The DC_LUT asserts disagree on RW_MODE, and the scratch address must stay on the page.
  constexpr std::pair<u32, u32> kAvoid[] = {
      {Reg(Register::DC_LUT_RW_MODE), Reg(Register::DC_LUT_WRITE_EN_MASK)},
      {Reg(Register::SCRATCH_UMSK), Reg(Register::SCRATCH_ADDR)},
  };
  // NOLINTNEXTLINE(bugprone-random-generator-seed): a fixed seed repeats the same runs
  std::mt19937 random(0x5EED);
  std::uniform_int_distribution<u32> start_of(0, kRegisterCount + 0xC);
  std::uniform_int_distribution<u32> length_of(1, 300);
  for (u32 n = 0; n < 2000; ++n) {
    u32 start = 0;
    u32 length = 0;
    bool avoided = true;
    while (avoided) {
      start = start_of(random);
      length = length_of(random);
      avoided = false;
      for (const auto& [first, last] : kAvoid) {
        avoided = avoided || (start <= last && start + length > first);
      }
    }
    std::vector<u32> values(length);
    for (u32& value : values) {
      value = random();
    }
    INFO("run " << n << " at " << std::hex << start << ", " << std::dec << length << " registers");
    WriteBoth(*bulk, *ref, start, values);
    const u32 difference = FirstDifference(*bulk, *ref);
    CHECK(difference == kRegisterCount);
    if (difference != kRegisterCount) {
      break;
    }
  }
  CheckSameState(*bulk, *ref);
}

REX_TEST_CASE_METHOD(Fixture,
                     "a register run calls WriteRegister only for registers with side effects",
                     "[gpu][xenos][register_run]") {
  auto h = std::make_unique<Harness>();
  auto& cp = h->cp;
  const auto calls = [&](u32 start, u32 count) {
    std::vector<u32> ring = ToRing(Sequence(count, 0x01000000));
    const u32 before = cp.write_register_calls;
    cp.WriteRegistersFromMem(start, ring.data(), count);
    return cp.write_register_calls - before;
  };
  CHECK(calls(0x2300, 0x27) == 0);
  // SCRATCH_REG0 to SCRATCH_REG7.
  CHECK(calls(0x0570, 0x20) == 8);
  // Four float constants and four fetch constants, which the backends hook.
  CHECK(calls(Reg(Register::SHADER_CONSTANT_511_W) - 3, 8) == 8);
  CHECK(calls(Reg(Register::SHADER_CONSTANT_000_X), 0x400) == 0);
  CHECK(calls(Reg(Register::SHADER_CONSTANT_FETCH_00_0), 6) == 0);
  CHECK(calls(Reg(Register::SHADER_CONSTANT_BOOL_000_031), 8) == 0);
}

REX_TEST_CASE_METHOD(Fixture, "a shader constant write marks the constant buffers that read it",
                     "[gpu][xenos][register_run]") {
  using Buffer = RegisterRunCommandProcessor::ConstantBuffer;
  constexpr u32 kAllBuffers = 0x1F;
  constexpr u32 kFirst = Reg(Register::SHADER_CONSTANT_000_X);
  auto bulk = std::make_unique<Harness>();
  auto ref = std::make_unique<Harness>();

  const auto set_maps = [&](u64 vertex_0, u64 vertex_3, u64 pixel_0, u64 pixel_all) {
    for (RegisterRunCommandProcessor* cp : {&bulk->cp, &ref->cp}) {
      cp->frame_open_ = true;
      for (u32 i = 0; i < 4; ++i) {
        cp->current_float_constant_map_vertex_[i] = 0;
        cp->current_float_constant_map_pixel_[i] = pixel_all;
      }
      cp->current_float_constant_map_vertex_[0] = vertex_0;
      cp->current_float_constant_map_vertex_[3] = vertex_3;
      cp->current_float_constant_map_pixel_[0] |= pixel_0;
    }
  };
  const auto run = [&](u32 start, u32 count) {
    INFO("run at " << std::hex << start << ", " << std::dec << count << " registers");
    bulk->cp.current_constant_buffers_up_to_date_ = kAllBuffers;
    ref->cp.current_constant_buffers_up_to_date_ = kAllBuffers;
    WriteBoth(*bulk, *ref, start, Sequence(count, 0x3F800000));
    CheckSameState(*bulk, *ref);
    return bulk->cp.current_constant_buffers_up_to_date_;
  };
  const auto without = [](std::initializer_list<Buffer> buffers) {
    u32 mask = kAllBuffers;
    for (Buffer buffer : buffers) {
      mask &= ~(u32{1} << std::to_underlying(buffer));
    }
    return mask;
  };

  set_maps(0b10, u64{1} << 63, 0b1, 0);
  CHECK(run(kFirst, 4) == kAllBuffers);
  CHECK(run(kFirst + 4, 4) == without({Buffer::kFloatVertex}));
  CHECK(run(kFirst + 8, 4) == kAllBuffers);
  // Constants 255 and 256, the last vertex constant and the first pixel constant.
  CHECK(run(kFirst + 255 * 4, 8) == without({Buffer::kFloatVertex, Buffer::kFloatPixel}));
  CHECK(run(kFirst + 256 * 4, 1) == without({Buffer::kFloatPixel}));

  // With every pixel constant read, constant 0 is what reads out of the range give.
  set_maps(0, 0, 0, UINT64_MAX);
  CHECK(run(kFirst, 4) == without({Buffer::kFloatPixel}));
  CHECK(run(kFirst, 1) == without({Buffer::kFloatPixel}));
  CHECK(run(kFirst + 4, 4) == kAllBuffers);

  CHECK(run(Reg(Register::SHADER_CONSTANT_BOOL_000_031), 4) == without({Buffer::kBoolLoop}));
  CHECK(run(Reg(Register::SHADER_CONSTANT_FETCH_00_0) + 6, 6) == without({Buffer::kFetch}));

  bulk->cp.frame_open_ = false;
  ref->cp.frame_open_ = false;
  CHECK(run(kFirst, 0x800) == kAllBuffers);
}

REX_TEST_CASE_METHOD(Fixture,
                     "register runs through WriteRegistersFromMem, one at a time and in bulk",
                     "[gpu][xenos][register_run][benchmark]") {
  auto h = std::make_unique<Harness>();
  // No scratch register is written back, so the store log does not grow.
  h->cp.WriteRegister(Reg(Register::SCRATCH_UMSK), 0);
  std::vector<u32> known = ToRing(Sequence(0x27, 0x10203040));
  std::vector<u32> block = ToRing(Sequence(0x400, 0x01000000));
  std::vector<u32> scratch = ToRing(Sequence(0x20, 0x55000000));
  auto& cp = h->cp;
  BENCHMARK("baseline: an empty call") {
    return cp.write_register_calls;
  };
  BENCHMARK("old: 0x2300-0x2326, 39 known registers") {
    WritePerRegister(cp, 0x2300, known.data(), 0x27);
    return cp.write_register_calls;
  };
  BENCHMARK("new: 0x2300-0x2326, 39 known registers") {
    cp.WriteRegistersFromMem(0x2300, known.data(), 0x27);
    return cp.write_register_calls;
  };
  BENCHMARK("old: 0x2000-0x203F, 16 known and 48 unknown registers") {
    WritePerRegister(cp, 0x2000, block.data(), 0x40);
    return cp.write_register_calls;
  };
  BENCHMARK("new: 0x2000-0x203F, 16 known and 48 unknown registers") {
    cp.WriteRegistersFromMem(0x2000, block.data(), 0x40);
    return cp.write_register_calls;
  };
  BENCHMARK("old: 0x2000-0x23FF, the context block") {
    WritePerRegister(cp, 0x2000, block.data(), 0x400);
    return cp.write_register_calls;
  };
  BENCHMARK("new: 0x2000-0x23FF, the context block") {
    cp.WriteRegistersFromMem(0x2000, block.data(), 0x400);
    return cp.write_register_calls;
  };
  cp.frame_open_ = true;
  for (u32 i = 0; i < 4; ++i) {
    cp.current_float_constant_map_vertex_[i] = 0xF0F0F0F0F0F0F0F0;
    cp.current_float_constant_map_pixel_[i] = 0x0F0F0F0F0F0F0F0F;
  }
  std::vector<u32> constants = ToRing(Sequence(0x40, 0x3F800000));
  BENCHMARK("16 float constants, one register at a time") {
    WritePerRegister(cp, Reg(Register::SHADER_CONSTANT_000_X), constants.data(), 0x40);
    return cp.write_register_calls;
  };
  BENCHMARK("16 float constants, as a run") {
    cp.WriteRegistersFromMem(Reg(Register::SHADER_CONSTANT_000_X), constants.data(), 0x40);
    return cp.write_register_calls;
  };
  BENCHMARK("one fetch constant, as a run") {
    cp.WriteRegistersFromMem(Reg(Register::SHADER_CONSTANT_FETCH_00_0), constants.data(), 6);
    return cp.write_register_calls;
  };
  BENCHMARK("8 bool constants, as a run") {
    cp.WriteRegistersFromMem(Reg(Register::SHADER_CONSTANT_BOOL_000_031), constants.data(), 8);
    return cp.write_register_calls;
  };
  BENCHMARK("old: 0x0570-0x058F, across the scratch registers") {
    WritePerRegister(cp, 0x0570, scratch.data(), 0x20);
    return cp.write_register_calls;
  };
  BENCHMARK("new: 0x0570-0x058F, across the scratch registers") {
    cp.WriteRegistersFromMem(0x0570, scratch.data(), 0x20);
    return cp.write_register_calls;
  };
  CHECK(h->title.GetStores().empty());
  CHECK(h->driver.GetRegisterFile()->values[0x23FF] == rex::memory::load<be_u32>(&block[0x3FF]));
}

REX_TEST_CASE_METHOD(Fixture, "a change of float constant usage invalidates the float buffers",
                     "[gpu][xenos][register_run]") {
  using Buffer = RegisterRunCommandProcessor::ConstantBuffer;
  auto h = std::make_unique<Harness>();
  auto& cp = h->cp;
  const std::vector<u32> vertex_ucode =
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant, false);
  const std::vector<u32> pixel_ucode = rex::test::BuildTrivialPixelUcode();
  rex::gpu::Shader vertex(rex::xenos::ShaderType::kVertex, 1, vertex_ucode.data(),
                          vertex_ucode.size(), std::endian::native);
  rex::gpu::Shader pixel(rex::xenos::ShaderType::kPixel, 2, pixel_ucode.data(), pixel_ucode.size(),
                         std::endian::native);
  rex::string::StringBuffer disassembly;
  vertex.AnalyzeUcode(disassembly, {});
  pixel.AnalyzeUcode(disassembly, {});
  REQUIRE(vertex.GetConstantRegisterMap().float_count != 0);
  REQUIRE(pixel.GetConstantRegisterMap().float_count == 0);
  const auto invalidate_none = [&] { cp.current_constant_buffers_up_to_date_ = 0x1F; };

  invalidate_none();
  cp.UpdateFloatConstantMaps(vertex, &pixel);
  CHECK_FALSE(cp.IsConstantBufferUpToDate(Buffer::kFloatVertex));
  CHECK(cp.IsConstantBufferUpToDate(Buffer::kFloatPixel));
  CHECK(std::memcmp(cp.current_float_constant_map_vertex_,
                    vertex.GetConstantRegisterMap().float_bitmap,
                    sizeof(cp.current_float_constant_map_vertex_)) == 0);

  invalidate_none();
  cp.UpdateFloatConstantMaps(vertex, nullptr);
  CHECK(cp.current_constant_buffers_up_to_date_ == 0x1F);

  BENCHMARK("float constant maps of an unchanged pair of shaders") {
    cp.UpdateFloatConstantMaps(vertex, &pixel);
    return cp.current_constant_buffers_up_to_date_;
  };
}
