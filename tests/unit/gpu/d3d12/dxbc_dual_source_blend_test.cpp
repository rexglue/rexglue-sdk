/**
 * @file        tests/unit/gpu/d3d12/dxbc_dual_source_blend_test.cpp
 * @brief       DXBC side of RT0 dual-source blending, built only with the Direct3D 12 translator.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstddef>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/ucode.h>

#include "gpu/dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/shader/dxbc_translator.h"
#include "gpu/xenos/xenos_settings.h"
#include "gpu/ucode_corpus.h"

namespace {

using rex::u32;
using rex::gpu::draw_state::RT0DualSource;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

/** A pixel shader exporting r0 to oC0, and to oC1 with rt1. */
std::vector<u32> PixelUcode(bool rt1) {
  namespace detail = rex::test::ucode_corpus_detail;
  using rex::xenos::ucode::ExportRegister;
  std::vector<detail::Instruction> instructions{
      detail::Export(std::to_underlying(ExportRegister::kPSColor0), 0)};
  if (rt1) {
    instructions.push_back(detail::Export(std::to_underlying(ExportRegister::kPSColor1), 0));
  }
  return detail::AssembleExecs(instructions);
}

/** SV_Target semantic index and register of each output signature parameter named SV_Target. */
std::vector<std::pair<u32, u32>> DXBCTargets(const std::vector<rex::u8>& container) {
  namespace dxbc = rex::gpu::dxbc;
  const auto read = [&container](size_t offset) {
    u32 value = 0;
    if (offset + sizeof(value) <= container.size()) {
      std::memcpy(&value, container.data() + offset, sizeof(value));
    }
    return value;
  };
  std::vector<std::pair<u32, u32>> targets;
  const u32 blob_count = read(offsetof(dxbc::ContainerHeader, blob_count));
  for (u32 i = 0; i < blob_count; ++i) {
    const u32 blob_offset = read(sizeof(dxbc::ContainerHeader) + sizeof(u32) * i);
    if (read(blob_offset) != std::to_underlying(dxbc::BlobHeader::FourCC::kOutputSignature)) {
      continue;
    }
    const size_t body = size_t{blob_offset} + sizeof(dxbc::BlobHeader);
    dxbc::Signature signature;
    std::memcpy(&signature, container.data() + body, sizeof(signature));
    for (u32 j = 0; j < signature.parameter_count; ++j) {
      dxbc::SignatureParameter parameter;
      std::memcpy(&parameter,
                  container.data() + body + signature.parameter_info_ptr + sizeof(parameter) * j,
                  sizeof(parameter));
      const char* name =
          reinterpret_cast<const char*>(container.data() + body + parameter.semantic_name_ptr);
      if (std::string(name) == "SV_Target") {
        targets.emplace_back(parameter.semantic_index, parameter.register_index);
      }
    }
  }
  return targets;
}

std::vector<rex::u8> TranslateDXBCPixel(const XenosOwner& settings, bool rt1,
                                        bool dual_source_blend) {
  return rex::test::TranslateDXBC(
      PixelUcode(rt1), rex::xenos::ShaderType::kPixel, false, settings,
      rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [dual_source_blend](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        modification.pixel_rtv.rt0_dual_source =
            dual_source_blend ? RT0DualSource::kTimes32 : RT0DualSource::kNone;
      });
}

}  // namespace

REX_TEST_CASE("DXBC RT0 writes SV_Target1 only with dual-source blending", "[gpu]") {
  using rex::gpu::dxbc::Opcode;
  XenosOwner settings;
  const std::vector<rex::u8> plain = TranslateDXBCPixel(settings, false, false);
  const std::vector<rex::u8> dual = TranslateDXBCPixel(settings, false, true);
  CHECK(DXBCTargets(plain) == std::vector<std::pair<u32, u32>>{{0, 0}});
  CHECK(DXBCTargets(dual) == std::vector<std::pair<u32, u32>>{{0, 0}, {1, 1}});
  const rex::test::DXBCShaderStats plain_stats = rex::test::WalkDXBCShader(plain);
  const rex::test::DXBCShaderStats dual_stats = rex::test::WalkDXBCShader(dual);
  REQUIRE(dual_stats.found);
  CHECK(dual_stats.walked_dwords == dual_stats.length_dwords);
  CHECK(rex::test::CountOpcode(dual_stats, Opcode::kDclOutput) ==
        rex::test::CountOpcode(plain_stats, Opcode::kDclOutput) + 1);
  CHECK(rex::test::CountOpcode(dual_stats, Opcode::kMul) ==
        rex::test::CountOpcode(plain_stats, Opcode::kMul) + 1);

  // A shader writing another target never gets the second output.
  const std::vector<rex::u8> two_targets = TranslateDXBCPixel(settings, true, true);
  CHECK(DXBCTargets(two_targets) == std::vector<std::pair<u32, u32>>{{0, 0}, {1, 1}});
  CHECK(rex::test::CountOpcode(rex::test::WalkDXBCShader(two_targets), Opcode::kDclOutput) ==
        rex::test::CountOpcode(rex::test::WalkDXBCShader(TranslateDXBCPixel(settings, true, false)),
                               Opcode::kDclOutput));
}

REX_TEST_CASE("The DXBC render target view modification shares the common pixel fields", "[gpu]") {
  using Modification = rex::gpu::DXBCShaderTranslator::Modification;
  Modification modification;
  modification.pixel.interpolator_mask = 0x8421;
  modification.pixel.interpolators_centroid = 0x0180;
  modification.pixel.param_gen_enable = 1;
  modification.pixel.param_gen_interpolator = 0b1010;
  modification.pixel.param_gen_point = 1;
  modification.pixel.dynamic_addressable_register_count = 0x65;
  modification.pixel.depth_stencil_mode = Modification::DepthStencilMode::kFloat24Rounding;
  modification.pixel_rtv.premultiply_color_by_source_alpha = 0b0001;
  modification.pixel_rtv.premultiply_alpha_by_source_alpha = 0b1000;
  CHECK(modification.pixel_rtv.interpolator_mask == 0x8421);
  CHECK(modification.pixel_rtv.interpolators_centroid == 0x0180);
  CHECK(modification.pixel_rtv.param_gen_enable == 1);
  CHECK(modification.pixel_rtv.param_gen_interpolator == 0b1010);
  CHECK(modification.pixel_rtv.param_gen_point == 1);
  CHECK(modification.pixel_rtv.dynamic_addressable_register_count == 0x65);
  CHECK(modification.pixel_rtv.depth_stencil_mode ==
        Modification::DepthStencilMode::kFloat24Rounding);
  CHECK(modification.pixel_rtv.premultiply_color_by_source_alpha == 0b0001);
  CHECK(modification.pixel_rtv.premultiply_alpha_by_source_alpha == 0b1000);
  CHECK(modification.pixel_rtv.rt0_dual_source == RT0DualSource::kNone);

  Modification dual;
  dual.pixel_rtv.rt0_dual_source = RT0DualSource::kTimes32;
  CHECK(dual.value == rex::u64{1} << 56);
  CHECK(dual.pixel.rov_rt1_format == 0b1000);
}
