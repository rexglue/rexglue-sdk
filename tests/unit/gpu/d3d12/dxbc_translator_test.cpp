/**
 * @file        tests/unit/gpu/d3d12/dxbc_translator_test.cpp
 * @brief       The DXBC translator builds in unit_tests and its shader code walks whole.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <span>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/state.h>

#include "gpu/dxbc_translate_fixture.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "gpu/ucode_corpus.h"

namespace {

using rex::u32;
using rex::u8;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

bool StartsWithDXBC(const std::vector<u8>& bytes) {
  return bytes.size() >= 4 && std::memcmp(bytes.data(), "DXBC", 4) == 0;
}

/** A container of one SHEX chunk that holds custom data of one dword, then ret. */
std::vector<u8> HandBuiltContainer() {
  namespace dxbc = rex::gpu::dxbc;
  const u32 code[] = {
      dxbc::VersionToken(dxbc::ProgramType::kPixelShader, 5, 1),
      6,
      u32{std::to_underlying(dxbc::Opcode::kCustomData)} |
          (u32{std::to_underlying(dxbc::CustomDataClass::kComment)} << 11),
      3,
      0x12345678,
      dxbc::OpcodeToken(dxbc::Opcode::kRet, 0),
  };
  std::vector<u32> words(sizeof(dxbc::ContainerHeader) / sizeof(u32) + 1);
  auto& header = *reinterpret_cast<dxbc::ContainerHeader*>(words.data());
  header.InitializeIdentification();
  header.blob_count = 1;
  words.back() = static_cast<u32>(words.size() * sizeof(u32));
  words.push_back(std::to_underlying(dxbc::BlobHeader::FourCC::kShaderEx));
  words.push_back(sizeof(code));
  words.insert(words.end(), std::begin(code), std::end(code));
  reinterpret_cast<dxbc::ContainerHeader*>(words.data())->size_bytes =
      static_cast<u32>(words.size() * sizeof(u32));
  std::vector<u8> bytes(words.size() * sizeof(u32));
  std::memcpy(bytes.data(), words.data(), bytes.size());
  return bytes;
}

}  // namespace

REX_TEST_CASE("A trivial pixel shader translates to DXBC in RTV and ROV modes", "[gpu]") {
  XenosOwner settings;
  const std::vector<u32> ucode = rex::test::BuildTrivialPixelUcode();
  const std::vector<u8> rtv =
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, false, settings);
  const std::vector<u8> rov =
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, true, settings);
  CHECK(StartsWithDXBC(rtv));
  CHECK(StartsWithDXBC(rov));

  const rex::test::DXBCShaderStats rtv_stats = rex::test::WalkDXBCShader(rtv);
  const rex::test::DXBCShaderStats rov_stats = rex::test::WalkDXBCShader(rov);
  REQUIRE(rtv_stats.found);
  REQUIRE(rov_stats.found);
  CHECK(rtv_stats.instruction_count >= 1);
  CHECK(rov_stats.instruction_count > rtv_stats.instruction_count);
}

REX_TEST_CASE("The DXBC walker counts every instruction of the chunk", "[gpu]") {
  SECTION("a hand-built chunk with custom data") {
    const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(HandBuiltContainer());
    REQUIRE(stats.found);
    CHECK(stats.instruction_count == 2);
    CHECK(stats.length_dwords == 6);
    CHECK(stats.walked_dwords == 6);
    CHECK(stats.opcodes.at(u32{std::to_underlying(rex::gpu::dxbc::Opcode::kCustomData)}) == 1);
    CHECK(stats.opcodes.at(u32{std::to_underlying(rex::gpu::dxbc::Opcode::kRet)}) == 1);
    CHECK(stats.sequence ==
          std::vector<u32>{u32{std::to_underlying(rex::gpu::dxbc::Opcode::kCustomData)},
                           u32{std::to_underlying(rex::gpu::dxbc::Opcode::kRet)}});
    CHECK(rex::test::CountOpcode(stats, rex::gpu::dxbc::Opcode::kRet) == 1);
    CHECK(rex::test::CountOpcode(stats, rex::gpu::dxbc::Opcode::kMul) == 0);
    CHECK(rex::test::FirstIndexOf(
              stats, {rex::gpu::dxbc::Opcode::kRet, rex::gpu::dxbc::Opcode::kCustomData}) == 0);
    CHECK(rex::test::LastIndexOf(
              stats, {rex::gpu::dxbc::Opcode::kRet, rex::gpu::dxbc::Opcode::kCustomData}) == 1);
    CHECK(rex::test::FirstIndexOf(stats, {rex::gpu::dxbc::Opcode::kMul}) == SIZE_MAX);
    CHECK(rex::test::LastIndexOf(stats, {rex::gpu::dxbc::Opcode::kMul}) == SIZE_MAX);
  }

  SECTION("translated shaders") {
    XenosOwner settings;
    const std::vector<u32> vertex = rex::test::BuildVertexUcode(16, 4);
    const std::vector<u32> pixel = rex::test::BuildPixelUcode(4, 32);
    const std::vector<u32> loop = rex::test::BuildLoopPixelUcode();
    const struct {
      const std::vector<u32>& ucode;
      rex::xenos::ShaderType type;
      bool rov;
    } shaders[] = {
        {vertex, rex::xenos::ShaderType::kVertex, false},
        {pixel, rex::xenos::ShaderType::kPixel, false},
        {pixel, rex::xenos::ShaderType::kPixel, true},
        {loop, rex::xenos::ShaderType::kPixel, true},
    };
    for (const auto& shader : shaders) {
      const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(
          rex::test::TranslateDXBC(shader.ucode, shader.type, shader.rov, settings));
      REQUIRE(stats.found);
      CHECK(stats.length_dwords > 2);
      CHECK(stats.walked_dwords == stats.length_dwords);
      u32 counted = 0;
      for (const auto& [opcode, count] : stats.opcodes) {
        counted += count;
      }
      CHECK(counted == stats.instruction_count);
    }
  }

  SECTION("a cut chunk stops short") {
    std::vector<u8> bytes = HandBuiltContainer();
    // The custom data claims 9 dwords, past the end of the chunk.
    const size_t custom_length = bytes.size() - 3 * sizeof(u32);
    const u32 length = 9;
    std::memcpy(bytes.data() + custom_length, &length, sizeof(length));
    const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(bytes);
    REQUIRE(stats.found);
    CHECK(stats.instruction_count == 0);
    CHECK(stats.walked_dwords < stats.length_dwords);
  }
}

REX_TEST_CASE("A pixel shader modification edit reaches the DXBC translation", "[gpu]") {
  XenosOwner settings;
  const std::vector<u32> ucode = rex::test::BuildTrivialPixelUcode();
  const rex::test::DXBCShaderStats generic = rex::test::WalkDXBCShader(
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, false, settings));
  const rex::test::DXBCShaderStats premultiplied = rex::test::WalkDXBCShader(
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kPixel, false, settings,
                               rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                               [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
                                 modification.pixel_rtv.premultiply_color_by_source_alpha = 1;
                               }));
  REQUIRE(generic.found);
  REQUIRE(premultiplied.found);
  CHECK(rex::test::CountOpcode(premultiplied, rex::gpu::dxbc::Opcode::kMul) ==
        rex::test::CountOpcode(generic, rex::gpu::dxbc::Opcode::kMul) + 1);
}

REX_TEST_CASE("The DXBC translator stores a scalar eA write with the vector eA", "[gpu]") {
  using rex::test::SecondMemExportStream;
  XenosOwner settings;
  auto translate = [&](SecondMemExportStream second) {
    const std::vector<u32> ucode = rex::test::BuildMemExportVertexUcode(second);
    rex::test::PreparedDXBC prepared(ucode, rex::xenos::ShaderType::kVertex, false, settings);
    REQUIRE(prepared.Translate());
    REQUIRE(prepared.IsValid());
    const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(prepared.Bytes());
    REQUIRE(stats.found);
    return stats.sequence;
  };
  CHECK(translate(SecondMemExportStream::kScalarW).size() >
        translate(SecondMemExportStream::kVectorXYZ).size());
}

REX_TEST_CASE("The DXBC memexport checks all 12 bits of the Z marker of eA", "[gpu]") {
  XenosOwner settings;
  const std::vector<u32> ucode =
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant);
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(
      rex::test::TranslateDXBC(ucode, rex::xenos::ShaderType::kVertex, false, settings));
  REQUIRE(stats.found);
  auto has_immediate = [&](std::initializer_list<u32> immediate) {
    return !std::ranges::search(stats.code, immediate).empty();
  };
  CHECK(has_immediate(
      {rex::xenos::kMemExportAddressCheckShifts[0], rex::xenos::kMemExportAddressCheckShifts[1],
       rex::xenos::kMemExportAddressCheckShifts[2], rex::xenos::kMemExportAddressCheckShifts[3]}));
  CHECK(has_immediate(
      {rex::xenos::kMemExportAddressCheckValues[0], rex::xenos::kMemExportAddressCheckValues[1],
       rex::xenos::kMemExportAddressCheckValues[2], rex::xenos::kMemExportAddressCheckValues[3]}));
  CHECK(has_immediate({30, 23, 20, 23}));
  CHECK(has_immediate({0x1, 0x96, 0x4B0, 0x96}));
  // The exponent only check of Z.
  CHECK_FALSE(has_immediate({30, 23, 23, 23}));
  CHECK_FALSE(has_immediate({0x1, 0x96, 0x96, 0x96}));
}

REX_TEST_CASE("The DXBC vertex fetch masks the buffer base to physical memory", "[gpu]") {
  XenosOwner settings;
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(rex::test::TranslateDXBC(
      rex::test::BuildVertexUcode(1, 0), rex::xenos::ShaderType::kVertex, false, settings));
  REQUIRE(stats.found);
  // The base of the strided address, then the base of the bounds check with the size mask.
  CHECK(rex::test::CountOpcodeWithImmediate(stats, rex::gpu::dxbc::Opcode::kAnd, 0x1FFFFFFC) >= 1);
  const std::initializer_list<u32> bounds_masks = {0x1FFFFFFC, 0x03FFFFFC, 0x40000000, 0};
  CHECK_FALSE(std::ranges::search(stats.code, bounds_masks).empty());
}

REX_TEST_CASE("The DXBC memexport masks the stream base to physical memory", "[gpu]") {
  XenosOwner settings;
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(rex::test::TranslateDXBC(
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant),
      rex::xenos::ShaderType::kVertex, false, settings));
  REQUIRE(stats.found);
  CHECK(rex::test::CountOpcodeWithImmediate(stats, rex::gpu::dxbc::Opcode::kAnd, 0x1FFFFFFF) >= 1);
}

namespace {

/** A decoded operand of a DXBC instruction. */
struct DXBCOperand {
  u32 type = 0;
  /** The write mask of a destination, or 0. */
  u32 mask = 0;
  /** The register index of a temp. */
  u32 index = 0;
  std::vector<u32> immediate;
};

/** The operands of the instruction at the sequence index. */
std::vector<DXBCOperand> DecodeDXBCOperands(const rex::test::DXBCShaderStats& stats, size_t i) {
  const std::span<const u32> dwords = rex::test::InstructionDwords(stats, i);
  std::vector<DXBCOperand> operands;
  size_t at = 1 + (dwords[0] >> 31);
  while (at < dwords.size()) {
    const u32 length = rex::test::DXBCOperandDwords(dwords, at);
    if (!length) {
      break;
    }
    const u32 token = dwords[at];
    DXBCOperand& operand = operands.emplace_back();
    operand.type = (token >> 12) & 0xFF;
    if (operand.type == std::to_underlying(rex::gpu::dxbc::OperandType::kImmediate32)) {
      operand.immediate.assign(dwords.begin() + static_cast<std::ptrdiff_t>(at + 1),
                               dwords.begin() + static_cast<std::ptrdiff_t>(at + length));
    } else {
      if ((token & 3) == 2 && ((token >> 2) & 3) == 0) {
        operand.mask = (token >> 4) & 0xF;
      }
      operand.index = dwords[at + 1 + (token >> 31)];
    }
    at += length;
  }
  return operands;
}

bool IsTemp(const DXBCOperand& operand) {
  return operand.type == std::to_underlying(rex::gpu::dxbc::OperandType::kTemp);
}

bool IsImmediate(const DXBCOperand& operand, u32 value) {
  return !operand.immediate.empty() &&
         std::ranges::all_of(operand.immediate, [value](u32 v) { return v == value; });
}

rex::test::DXBCShaderStats TranslateMemExport(const XenosOwner& settings) {
  rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(rex::test::TranslateDXBC(
      rex::test::BuildMemExportVertexUcode(rex::test::SecondMemExportStream::kConstant),
      rex::xenos::ShaderType::kVertex, false, settings));
  REQUIRE(stats.found);
  return stats;
}

}  // namespace

REX_TEST_CASE("The DXBC memexport adds the signed round bias to the value", "[gpu]") {
  XenosOwner settings;
  const rex::test::DXBCShaderStats stats = TranslateMemExport(settings);
  constexpr u32 kBFI = std::to_underlying(rex::gpu::dxbc::Opcode::kBFI);
  constexpr u32 kAdd = std::to_underlying(rex::gpu::dxbc::Opcode::kAdd);
  u32 round_biases = 0;
  for (size_t i = 0; i + 1 < stats.sequence.size(); ++i) {
    if (stats.sequence[i] != kBFI) {
      continue;
    }
    const std::vector<DXBCOperand> bfi = DecodeDXBCOperands(stats, i);
    // bfi bias, 31, 0, 0.5, value: copysign(0.5, value).
    if (bfi.size() != 5 || !IsImmediate(bfi[1], 31) || !IsImmediate(bfi[2], 0) ||
        !IsImmediate(bfi[3], 0x3F000000) || !IsTemp(bfi[0]) || !IsTemp(bfi[4])) {
      continue;
    }
    ++round_biases;
    CHECK(bfi[0].index != bfi[4].index);
    REQUIRE(stats.sequence[i + 1] == kAdd);
    const std::vector<DXBCOperand> add = DecodeDXBCOperands(stats, i + 1);
    REQUIRE(add.size() == 3);
    CHECK(add[0].index == bfi[4].index);
    CHECK(add[1].index == bfi[4].index);
    CHECK(add[2].index == bfi[0].index);
  }
  // The packed 8, 16 and 32 bpp formats and 16_16_16_16.
  CHECK(round_biases >= 2);
}

REX_TEST_CASE("The DXBC memexport scales a 1 bit signed normalized channel by 0", "[gpu]") {
  XenosOwner settings;
  const rex::test::DXBCShaderStats stats = TranslateMemExport(settings);
  constexpr u32 kMul = std::to_underlying(rex::gpu::dxbc::Opcode::kMul);
  const std::vector<u32> snorm_1_5_5_5 = {std::bit_cast<u32>(15.0f), std::bit_cast<u32>(15.0f),
                                          std::bit_cast<u32>(15.0f), 0};
  u32 scales = 0;
  for (size_t i = 0; i < stats.sequence.size(); ++i) {
    if (stats.sequence[i] != kMul) {
      continue;
    }
    const std::vector<DXBCOperand> mul = DecodeDXBCOperands(stats, i);
    if (mul.size() == 3 && mul[2].immediate == snorm_1_5_5_5) {
      ++scales;
      CHECK(mul[0].mask == 0b1111);
    }
  }
  CHECK(scales >= 1);
}

REX_TEST_CASE("Each RTV output is multiplied by the source alpha by its own DXBC mask bit",
              "[gpu]") {
  XenosOwner settings;
  using rex::gpu::DXBCShaderTranslator;
  for (u32 rt = 0; rt < rex::xenos::kMaxColorRenderTargets; ++rt) {
    CAPTURE(rt);
    const std::vector<u32> ucode =
        rex::test::ucode_corpus_detail::AssembleExecs({rex::test::ucode_corpus_detail::Export(
            std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0) + rt, 0)});
    const auto count_muls = [&](u32 color_mask, u32 alpha_mask) {
      const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(rex::test::TranslateDXBC(
          ucode, rex::xenos::ShaderType::kPixel, false, settings,
          rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
          [color_mask, alpha_mask](DXBCShaderTranslator::Modification& modification) {
            modification.pixel_rtv.premultiply_color_by_source_alpha = color_mask;
            modification.pixel_rtv.premultiply_alpha_by_source_alpha = alpha_mask;
          }));
      REQUIRE(stats.found);
      return rex::test::CountOpcode(stats, rex::gpu::dxbc::Opcode::kMul);
    };
    const u32 bit = u32{1} << rt;
    const u32 plain = count_muls(0, 0);
    CHECK(count_muls(bit, 0) == plain + 1);
    CHECK(count_muls(0, bit) == plain + 1);
    CHECK(count_muls(bit, bit) == plain + 2);
    // Bits of other render targets leave this one alone.
    CHECK(count_muls(0b1111 & ~bit, 0b1111 & ~bit) == plain);
  }
}

REX_TEST_CASE("The DXBC RTV view of the pixel modification shares the common fields", "[gpu]") {
  using Modification = rex::gpu::DXBCShaderTranslator::Modification;
  Modification modification;
  modification.value = 0;
  modification.pixel.interpolator_mask = 0x8421;
  modification.pixel.interpolators_centroid = 0x0180;
  modification.pixel.param_gen_enable = 1;
  modification.pixel.param_gen_interpolator = 0b1010;
  modification.pixel.param_gen_point = 1;
  modification.pixel.dynamic_addressable_register_count = 0x65;
  modification.pixel.depth_stencil_mode = Modification::DepthStencilMode::kFloat24Rounding;
  CHECK(modification.pixel_rtv.interpolator_mask == 0x8421);
  CHECK(modification.pixel_rtv.interpolators_centroid == 0x0180);
  CHECK(modification.pixel_rtv.param_gen_enable == 1);
  CHECK(modification.pixel_rtv.param_gen_interpolator == 0b1010);
  CHECK(modification.pixel_rtv.param_gen_point == 1);
  CHECK(modification.pixel_rtv.dynamic_addressable_register_count == 0x65);
  CHECK(modification.pixel_rtv.depth_stencil_mode ==
        Modification::DepthStencilMode::kFloat24Rounding);
  CHECK(modification.pixel_rtv.premultiply_color_by_source_alpha == 0);
  CHECK(modification.pixel_rtv.premultiply_alpha_by_source_alpha == 0);
  // The masks end inside the 64 bits.
  modification.pixel_rtv.premultiply_color_by_source_alpha = 0b1111;
  modification.pixel_rtv.premultiply_alpha_by_source_alpha = 0b1111;
  CHECK(modification.pixel.interpolator_mask == 0x8421);
  CHECK(modification.pixel.dynamic_addressable_register_count == 0x65);
  CHECK(modification.pixel.depth_stencil_mode == Modification::DepthStencilMode::kFloat24Rounding);
  CHECK(modification.pixel_rtv.premultiply_color_by_source_alpha == 0b1111);
  CHECK(modification.pixel_rtv.premultiply_alpha_by_source_alpha == 0b1111);
}

REX_TEST_CASE("Only pixel shaders discard in DXBC for a kill", "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  using Scalar = rex::xenos::ucode::ALUScalarOpcode;
  using Vector = rex::xenos::ucode::ALUVectorOpcode;
  using rex::xenos::ShaderType;
  XenosOwner settings;
  const std::vector<u32> ucode = detail::AssembleExecs(
      {detail::ALU(Vector::kKillGt, 1, false, 0b1111, {0, true}, {1, true}, {0, true}),
       detail::ALU(Vector::kMax, 2, false, 0, {0, true}, {0, true}, {0, true}, Scalar::kKillsGt, 2,
                   0b0001)});
  const auto discards = [&](ShaderType type) {
    const rex::test::DXBCShaderStats stats =
        rex::test::WalkDXBCShader(rex::test::TranslateDXBC(ucode, type, false, settings));
    REQUIRE(stats.found);
    return rex::test::CountOpcode(stats, rex::gpu::dxbc::Opcode::kDiscard);
  };
  CHECK(discards(ShaderType::kPixel) == 2);
  CHECK(discards(ShaderType::kVertex) == 0);
}

REX_TEST_CASE("The DXBC translator reports the fetch constants that a fetch filters", "[gpu]") {
  XenosOwner settings;
  const std::vector<u32> ucode = rex::test::BuildForcedFilteringPixelUcode();
  rex::test::PreparedDXBC prepared(ucode, rex::xenos::ShaderType::kPixel, false, settings);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  CHECK(prepared.Shader().GetUsedTextureMaskAfterTranslation() == 0xFF);
  CHECK(prepared.Shader().GetForcedFilteringTextureMaskAfterTranslation() ==
        rex::test::kForcedFilteringFetchMask);
}

namespace {

/** Translates a pixel shader with the console's vertex math and the given texture_fetch. */
rex::test::DXBCShaderStats TranslateTextureFetches(const std::vector<u32>& ucode,
                                                   const XenosOwner& settings,
                                                   rex::gpu::MathAccuracy texture_fetch) {
  rex::test::PreparedDXBC prepared(ucode, rex::xenos::ShaderType::kPixel, false, settings);
  rex::gpu::DXBCOptions options = rex::test::ConsoleDXBCOptions();
  options.texture_fetch = texture_fetch;
  prepared.Translator().SetOptions(options);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(prepared.Bytes());
  REQUIRE(stats.found);
  REQUIRE(stats.walked_dwords == stats.length_dwords);
  return stats;
}

}  // namespace

REX_TEST_CASE("DXBC fast texture fetches leave the coordinates and fractions to the host sampler",
              "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  XenosOwner settings;
  CHECK(settings.texture_fetch.Get() == "fast");
  CHECK(rex::gpu::DXBCOptions{}.texture_fetch == rex::gpu::MathAccuracy::kFast);
  // A bilinear 2D fetch, linear mag and min filters in the instruction.
  detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
  constexpr u32 kLinear = std::to_underlying(rex::xenos::TextureFilter::kLinear);
  fetch.words[1] = (fetch.words[1] & ~(u32{0b1111} << 12)) | (kLinear << 12) | (kLinear << 14);
  const std::vector<u32> ucode = detail::AssembleExecs(
      {fetch, detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)});
  const auto translate = [&](rex::gpu::MathAccuracy texture_fetch) {
    return TranslateTextureFetches(ucode, settings, texture_fetch);
  };
  const rex::test::DXBCShaderStats fast = translate(rex::gpu::MathAccuracy::kFast);
  const rex::test::DXBCShaderStats exact = translate(rex::gpu::MathAccuracy::kExact);
  using Opcode = rex::gpu::dxbc::Opcode;
  CHECK(rex::test::CountOpcode(exact, Opcode::kRoundNE) ==
        rex::test::CountOpcode(fast, Opcode::kRoundNE) + 1);
  CHECK(rex::test::CountOpcode(exact, Opcode::kRoundZ) ==
        rex::test::CountOpcode(fast, Opcode::kRoundZ) + 1);
  INFO("instructions, exact " << exact.instruction_count << ", fast " << fast.instruction_count);
  CHECK(exact.instruction_count > fast.instruction_count + 16);
}

namespace {

/**
 * Counts the instructions of an opcode in the shader body that are outside every branch of the
 * body. The body is the if or switch that follows the first loop.
 */
u32 CountOutsideBranches(const rex::test::DXBCShaderStats& stats, rex::gpu::dxbc::Opcode opcode) {
  using Opcode = rex::gpu::dxbc::Opcode;
  const size_t loop = rex::test::FirstIndexOf(stats, {Opcode::kLoop});
  REQUIRE(loop < stats.sequence.size());
  rex::i32 depth = 0;
  u32 count = 0;
  for (const u32 instruction : std::span(stats.sequence).subspan(loop + 2)) {
    if (instruction == std::to_underlying(Opcode::kIf) ||
        instruction == std::to_underlying(Opcode::kSwitch)) {
      ++depth;
    } else if (instruction == std::to_underlying(Opcode::kEndIf) ||
               instruction == std::to_underlying(Opcode::kEndSwitch)) {
      --depth;
    } else if (!depth && instruction == std::to_underlying(opcode)) {
      ++count;
    }
  }
  return count;
}

}  // namespace

REX_TEST_CASE("DXBC fast 2D fetches without an offset read the size only in the border branch",
              "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  XenosOwner settings;
  const auto translate = [&](u32 offsets) {
    detail::Instruction fetch = detail::TextureFetch2D(1, 0, 0);
    // The offsets of X and Y in 1/2 texel steps.
    fetch.words[2] |= (offsets << 16) | (offsets << 21);
    const std::vector<u32> ucode = detail::AssembleExecs(
        {fetch,
         detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)});
    return TranslateTextureFetches(ucode, settings, rex::gpu::MathAccuracy::kFast);
  };
  const rex::test::DXBCShaderStats without_offset = translate(0);
  const rex::test::DXBCShaderStats with_offset = translate(1);
  using Opcode = rex::gpu::dxbc::Opcode;
  CHECK(rex::test::CountOpcode(without_offset, Opcode::kUBFE) ==
        rex::test::CountOpcode(with_offset, Opcode::kUBFE));
  CHECK(CountOutsideBranches(without_offset, Opcode::kUBFE) + 1 ==
        CountOutsideBranches(with_offset, Opcode::kUBFE));
  INFO("instructions, without an offset " << without_offset.instruction_count << ", with one "
                                          << with_offset.instruction_count);
  CHECK(without_offset.instruction_count < with_offset.instruction_count);
}

REX_TEST_CASE("DXBC fast texture fetches keep the cut on constants that getWeights reads",
              "[gpu]") {
  namespace detail = rex::test::ucode_corpus_detail;
  XenosOwner settings;
  constexpr u32 kLinear = std::to_underlying(rex::xenos::TextureFilter::kLinear);
  // getWeights of the constant, then bilinear tfetch2D of tf0 and of tf1.
  const auto cuts = [&](u32 weights_constant, rex::gpu::MathAccuracy texture_fetch) {
    detail::Instruction weights = detail::TextureFetch2D(3, 0, weights_constant);
    weights.words[0] = (weights.words[0] & ~u32{0b11111}) |
                       std::to_underlying(rex::xenos::ucode::FetchOpcode::kGetTextureWeights);
    std::array<detail::Instruction, 2> fetches = {detail::TextureFetch2D(1, 0, 0),
                                                  detail::TextureFetch2D(2, 0, 1)};
    for (detail::Instruction& fetch : fetches) {
      fetch.words[1] = (fetch.words[1] & ~(u32{0b1111} << 12)) | (kLinear << 12) | (kLinear << 14);
    }
    const std::vector<u32> ucode = detail::AssembleExecs(
        {weights, fetches[0], fetches[1],
         detail::Export(std::to_underlying(rex::xenos::ucode::ExportRegister::kPSColor0), 1)});
    return rex::test::CountOpcode(TranslateTextureFetches(ucode, settings, texture_fetch),
                                  rex::gpu::dxbc::Opcode::kRoundZ);
  };
  const u32 none_shared = cuts(2, rex::gpu::MathAccuracy::kFast);
  CHECK(cuts(0, rex::gpu::MathAccuracy::kFast) == none_shared + 1);
  CHECK(cuts(1, rex::gpu::MathAccuracy::kFast) == none_shared + 1);
  CHECK(cuts(0, rex::gpu::MathAccuracy::kExact) == none_shared + 2);
}
