/**
 * @file        tests/unit/gpu/register_reset_defaults_test.cpp
 * @brief       Context register values after a reset, from the table and through a driver.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <memory>
#include <utility>

#include <rex/xenos/register.h>

#include "fake_driver_context.h"
#include "fake_title_context.h"
#include "gpu/xenos/null/null_xenos_graphics_driver.h"
#include "gpu/xenos/register_reset_defaults.h"
#include "test_memory.h"

namespace {

using rex::u32;
using rex::gpu::kRegisterResetDefaults;
using rex::xenos::Register;
using rex::xenos::RegisterFile;

struct Fixture {
  Fixture() { rex::test::ReleaseTestMemory(); }
  ~Fixture() { rex::test::ReleaseTestMemory(); }
};

u32 Index(Register reg) {
  return static_cast<u32>(std::to_underlying(reg));
}

bool InTable(u32 index) {
  return std::any_of(kRegisterResetDefaults.begin(), kRegisterResetDefaults.end(),
                     [index](const auto& entry) { return Index(entry.reg) == index; });
}

}  // namespace

REX_TEST_CASE("register reset defaults name each register once with a non-zero value",
              "[gpu][xenos][registers]") {
  for (size_t i = 0; i < kRegisterResetDefaults.size(); ++i) {
    const auto& entry = kRegisterResetDefaults[i];
    CAPTURE(Index(entry.reg));
    CHECK(entry.value != 0);
    CHECK(Index(entry.reg) < RegisterFile::kRegisterCount);
    CHECK(RegisterFile::GetRegisterInfo(Index(entry.reg)) != nullptr);
    for (size_t j = i + 1; j < kRegisterResetDefaults.size(); ++j) {
      CHECK(kRegisterResetDefaults[j].reg != entry.reg);
    }
  }
}

REX_TEST_CASE("register reset defaults hold the reset values", "[gpu][xenos][registers]") {
  auto regs = std::make_unique<RegisterFile>();
  rex::gpu::ApplyRegisterResetDefaults(*regs);

  const RegisterFile& r = *regs;
  CHECK(r[Register::VGT_MAX_VTX_INDX] == 0x0000FFFFu);
  CHECK(r[Register::VGT_MULTI_PRIM_IB_RESET_INDX] == 0x0000FFFFu);
  const auto scissor_br = r.Get<rex::xenos::reg::PA_SC_SCREEN_SCISSOR_BR>();
  CHECK(scissor_br.br_x == 8192);
  CHECK(scissor_br.br_y == 8192);
  CHECK(r[Register::RB_STENCILREFMASK_BF] == 0x00FFFF00u);
  CHECK(r[Register::PA_SU_POINT_SIZE] == 0x00080008u);
  const auto point_minmax = r.Get<rex::xenos::reg::PA_SU_POINT_MINMAX>();
  CHECK(point_minmax.min_size == 0x10);
  CHECK(point_minmax.max_size == 0x400);
  CHECK(r[Register::PA_SU_LINE_CNTL] == 8u);
  CHECK(r[Register::PA_SC_LINE_CNTL] == 0x400u);
  // GPU_VERTEX_REUSE_DEPTH and GPU_DEALLOC_DIST in d3d9gpu.h.
  CHECK(r[Register::VGT_VERTEX_REUSE_BLOCK_CNTL] == 14u);
  CHECK(r[Register::VGT_HOS_REUSE_DEPTH] == 14u);
  CHECK(r[Register::VGT_OUT_DEALLOC_CNTL] == 16u);
  CHECK(r.Get<float>(Register::PA_CL_GB_VERT_CLIP_ADJ) == 2.0f);
  CHECK(r.Get<float>(Register::PA_CL_GB_VERT_DISC_ADJ) == 1.0f);
  CHECK(r.Get<float>(Register::PA_CL_GB_HORZ_CLIP_ADJ) == 2.0f);
  CHECK(r.Get<float>(Register::PA_CL_GB_HORZ_DISC_ADJ) == 1.0f);
  CHECK(r[Register::PA_SC_AA_MASK] == 0x0000FFFFu);

  // The backends add 1.0 to the tessellation levels, so they stay at 0.
  CHECK(r[Register::VGT_HOS_MAX_TESS_LEVEL] == 0u);
  CHECK(r[Register::VGT_HOS_MIN_TESS_LEVEL] == 0u);
}

REX_TEST_CASE("register reset defaults leave every other register as it is",
              "[gpu][xenos][registers]") {
  auto regs = std::make_unique<RegisterFile>();
  for (u32 i = 0; i < RegisterFile::kRegisterCount; ++i) {
    regs->values[i] = i * 0x9E3779B1u + 1;
  }
  rex::gpu::ApplyRegisterResetDefaults(*regs);

  u32 changed = 0;
  for (u32 i = 0; i < RegisterFile::kRegisterCount; ++i) {
    if (regs->values[i] != i * 0x9E3779B1u + 1) {
      ++changed;
      CHECK(InTable(i));
    }
  }
  CHECK(changed == kRegisterResetDefaults.size());
}

namespace {

// Attaches a null driver and returns its register file as the title first sees it.
std::unique_ptr<RegisterFile> RegistersAtAttach(bool reset_defaults) {
  auto& memory = rex::test::GetTestMemory();
  rex::test::FakeTitleContext title(memory);
  rex::test::FakeDriverContext context;
  rex::gpu::null::NullXenosGraphicsDriver driver;
  REQUIRE(driver.Initialize(context));
  REQUIRE(driver.register_reset_defaults.Set(reset_defaults));
  REQUIRE(driver.AttachTitle(rex::TitleInfo{}, title, title, title));

  auto regs = std::make_unique<RegisterFile>();
  for (u32 i = 0; i < RegisterFile::kRegisterCount; ++i) {
    if (RegisterFile::GetRegisterInfo(i) != nullptr) {
      regs->values[i] = driver.ReadRegister(i);
    }
  }
  driver.DetachTitle();
  CHECK(driver.register_reset_defaults.Reset());
  driver.Shutdown();
  return regs;
}

}  // namespace

REX_TEST_CASE_METHOD(Fixture, "context registers start at 0 without register reset defaults",
                     "[gpu][xenos][registers]") {
  const auto regs = RegistersAtAttach(false);
  for (const auto& entry : kRegisterResetDefaults) {
    CAPTURE(Index(entry.reg));
    CHECK(regs->values[Index(entry.reg)] == 0u);
  }
}

REX_TEST_CASE_METHOD(Fixture, "context registers start at the reset values with the setting on",
                     "[gpu][xenos][registers]") {
  const auto regs = RegistersAtAttach(true);
  for (const auto& entry : kRegisterResetDefaults) {
    CAPTURE(Index(entry.reg));
    CHECK(regs->values[Index(entry.reg)] == entry.value);
  }
  CHECK(regs->values[Index(Register::VGT_HOS_MAX_TESS_LEVEL)] == 0u);
}
