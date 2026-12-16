/**
 * @file        tests/unit/gpu/window_offset_dxbc_test.cpp
 * @brief       DXBC of draws with the window offset in the EDRAM bases and of their render targets.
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
#include <cmath>
#include <cstddef>
#include <cstring>
#include <functional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/settings_registry.h>
#include <rex/types.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/xenos/ucode.h>

#include "d3d12_warp_draw.h"
#include "dxbc_translate_fixture.h"
#include "gpu/xenos/d3d12/transfer_address.h"
#include "gpu/xenos/format/dxbc.h"
#include "gpu/xenos/pipeline/render_target/cache.h"
#include "gpu/xenos/pipeline/render_target/edram_dump_shader.h"
#include "gpu/xenos/pipeline/render_target/edram_dump_shader_dxbc.h"
#include "gpu/xenos/xenos_settings.h"
#include "thirdparty/dxbc/DXBCChecksum.h"
#include "ucode_corpus.h"

namespace {

using rex::f32;
using rex::u16;
using rex::u32;
using rex::u8;
using rex::gpu::d3d12::TransferAddressConstant;
using rex::test::Float4;
using rex::test::WARPDevice;
using rex::test::WARPDispatch;
using rex::test::WARPDraw;
using rex::xenos::ColorRenderTargetFormat;
using rex::xenos::ShaderType;
namespace corpus = rex::test::ucode_corpus_detail;
namespace dxbc = rex::gpu::dxbc;
namespace ucode = rex::xenos::ucode;

struct XenosOwner : rex::gpu::XenosSettings {
  XenosOwner() { REQUIRE(REX_SETTINGS().Register(*this)); }
  ~XenosOwner() { REX_SETTINGS().Unregister(*this); }
};

struct RenderTargetCacheAccess : rex::gpu::RenderTargetCache {
  using RenderTargetCache::RenderTargetKey;
};
using RenderTargetKey = RenderTargetCacheAccess::RenderTargetKey;

/** A single sampled color render target key. */
RenderTargetKey Key(u32 base_tiles, u32 pitch_tiles_at_32bpp, ColorRenderTargetFormat format,
                    bool next_period) {
  RenderTargetKey key;
  key.base_tiles = base_tiles;
  key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
  key.resource_format = static_cast<u32>(format);
  key.next_period = next_period;
  return key;
}

/** The register with PsParamGen. */
constexpr u32 kParamGenRegister = 2;

struct ParamGenOptions {
  bool param_gen = true;
  bool point = false;
  bool window_offset_in_edram_base = false;
  bool guest_pixel = false;
  u32 scale = 1;
  ShaderType type = ShaderType::kPixel;
};

/** A pixel shader exporting the PsParamGen register, or a vertex shader. */
std::vector<u32> ParamGenUcode(const ParamGenOptions& options) {
  if (options.type == ShaderType::kVertex) {
    return rex::test::BuildVertexUcode(1, 1);
  }
  const corpus::Instruction export_position =
      corpus::Export(std::to_underlying(ucode::ExportRegister::kPSColor0), kParamGenRegister);
  if (options.guest_pixel) {
    // The setting is for shaders that round the position.
    return corpus::AssembleExecs(
        {corpus::Alu(ucode::AluVectorOpcode::kFloor, 3, false, 0b0011, {kParamGenRegister, true},
                     {kParamGenRegister, true}, {0, true}),
         export_position});
  }
  return corpus::AssembleExecs({export_position});
}

void EditParamGen(const ParamGenOptions& options,
                  rex::gpu::DXBCShaderTranslator::Modification& modification) {
  if (options.type == ShaderType::kPixel) {
    modification.pixel.interpolator_mask = 0;
    if (options.param_gen) {
      modification.SetParamGenInterpolator(kParamGenRegister);
    }
    modification.pixel.param_gen_point = options.param_gen && options.point;
  }
}

/** Translates a shader with PsParamGen and passes it on. */
void TranslateParamGen(const ParamGenOptions& options,
                       const std::function<void(rex::test::PreparedDXBC&)>& use) {
  XenosOwner settings;
  rex::gpu::DXBCOptions dxbc_options;
  dxbc_options.window_offset_in_edram_base = options.window_offset_in_edram_base;
  dxbc_options.param_gen_guest_pixel = options.guest_pixel;
  std::vector<u32> words = ParamGenUcode(options);
  rex::test::PreparedDXBC prepared(
      words, options.type, false, settings, rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
      [&](rex::gpu::DXBCShaderTranslator::Modification& modification) {
        EditParamGen(options, modification);
      },
      options.scale, dxbc_options);
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  use(prepared);
}

struct SystemConstantsDeclaration {
  /** Whether the resource definition names the window offset. */
  bool named = false;
  /** The declared size of the system constants. */
  u32 vectors = 0;
  /** The float additions of the whole shader. */
  u32 additions = 0;
};

SystemConstantsDeclaration GetDeclaration(const ParamGenOptions& options) {
  SystemConstantsDeclaration declaration;
  TranslateParamGen(options, [&](rex::test::PreparedDXBC& prepared) {
    const std::vector<u8>& bytes = prepared.Bytes();
    declaration.named = std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size())
                            .find("xe_param_gen_window_offset") != std::string_view::npos;
    const rex::test::DXBCShaderStats stats = rex::test::WalkDXBCShader(bytes);
    for (size_t i = 0; i < stats.sequence.size(); ++i) {
      // The opcode, the operand, the ID, the bounds, the size and the space.
      const std::span<const u32> dwords = rex::test::InstructionDwords(stats, i);
      if (stats.sequence[i] == std::to_underlying(dxbc::Opcode::kDclConstantBuffer) &&
          dwords[3] == std::to_underlying(
                           rex::gpu::DXBCShaderTranslator::CbufferRegister::kSystemConstants)) {
        declaration.vectors = dwords[5];
      }
    }
    declaration.additions = rex::test::CountOpcode(stats, dxbc::Opcode::kAdd);
  });
  return declaration;
}

/** Assembles a compute shader with the raw buffer u0. */
std::vector<u8> AssembleCompute(u32 thread_count, u32 temp_count,
                                const std::function<void(dxbc::Assembler&)>& emit) {
  std::vector<u32> code = {dxbc::VersionToken(dxbc::ProgramType::kComputeShader, 5, 1), 0};
  dxbc::Statistics stat = {};
  dxbc::Assembler a(code, stat);
  a.OpDclGlobalFlags(dxbc::kGlobalFlagAllResourcesBound);
  a.OpDclUnorderedAccessViewRaw(0, dxbc::Src::U(dxbc::Src::kDcl, 0, 0, 0));
  a.OpDclInput(dxbc::Dest::VThreadID(0b0001));
  a.OpDclTemps(temp_count);
  a.OpDclThreadGroup(thread_count, 1, 1);
  emit(a);
  a.OpRet();
  code[1] = static_cast<u32>(code.size());

  using FourCC = dxbc::BlobHeader::FourCC;
  const std::vector<u32> signature = {0, sizeof(dxbc::Signature)};
  const std::pair<FourCC, const std::vector<u32>*> blobs[] = {
      {FourCC::kInputSignature, &signature},
      {FourCC::kOutputSignature, &signature},
      {FourCC::kShaderEx, &code}};
  std::vector<u32> container(sizeof(dxbc::ContainerHeader) / sizeof(u32) + std::size(blobs));
  for (size_t i = 0; i < std::size(blobs); ++i) {
    container[sizeof(dxbc::ContainerHeader) / sizeof(u32) + i] =
        static_cast<u32>(container.size() * sizeof(u32));
    container.push_back(std::to_underlying(blobs[i].first));
    container.push_back(static_cast<u32>(blobs[i].second->size() * sizeof(u32)));
    container.insert(container.end(), blobs[i].second->begin(), blobs[i].second->end());
  }
  std::vector<u8> bytes(container.size() * sizeof(u32));
  auto& header = *reinterpret_cast<dxbc::ContainerHeader*>(container.data());
  header.InitializeIdentification();
  header.size_bytes = static_cast<u32>(bytes.size());
  header.blob_count = static_cast<u32>(std::size(blobs));
  CalculateDXBCChecksum(reinterpret_cast<unsigned char*>(container.data()), header.size_bytes,
                        header.hash);
  std::memcpy(bytes.data(), container.data(), bytes.size());
  return bytes;
}

}  // namespace

REX_TEST_CASE("DXBC declares the window offset in the EDRAM bases only when configured",
              "[gpu][window_offset][dxbc]") {
  ParamGenOptions options;
  const SystemConstantsDeclaration param_gen = GetDeclaration(options);
  CHECK_FALSE(param_gen.named);
  options.window_offset_in_edram_base = true;
  const SystemConstantsDeclaration param_gen_window_offset = GetDeclaration(options);
  CHECK(param_gen_window_offset.named);
  CHECK(param_gen_window_offset.vectors == param_gen.vectors + 1);
  CHECK(param_gen_window_offset.vectors ==
        offsetof(rex::gpu::DXBCShaderTranslator::SystemConstants, snap_ndc_to_guest_scale) / 16);
  // X and Y at once.
  CHECK(param_gen_window_offset.additions == param_gen.additions + 1);

  // With the point coordinates too.
  options.point = true;
  const SystemConstantsDeclaration point_window_offset = GetDeclaration(options);
  options.window_offset_in_edram_base = false;
  CHECK(point_window_offset.additions == GetDeclaration(options).additions + 1);

  // Without PsParamGen, only the declaration differs.
  for (const ShaderType type : {ShaderType::kPixel, ShaderType::kVertex}) {
    ParamGenOptions plain_options;
    plain_options.param_gen = false;
    plain_options.type = type;
    const SystemConstantsDeclaration plain = GetDeclaration(plain_options);
    plain_options.window_offset_in_edram_base = true;
    const SystemConstantsDeclaration plain_window_offset = GetDeclaration(plain_options);
    CHECK_FALSE(plain.named);
    CHECK(plain_window_offset.named);
    CHECK(plain.vectors == param_gen.vectors);
    CHECK(plain_window_offset.vectors == param_gen_window_offset.vectors);
    CHECK(plain_window_offset.additions == plain.additions);
  }
}

REX_TEST_CASE("DXBC adds the window offset in the EDRAM bases to the PsParamGen position",
              "[gpu][window_offset][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kWidth = 4;
  constexpr u32 kHeight = 16;
  std::vector<WARPDraw> draws(3);
  draws[1].param_gen_window_offset = {80.0f, 240.0f};
  // The host pixel 4 rows down is the guest row 0 of the tile.
  draws[2].param_gen_window_offset = {0.0f, -4.0f};
  // Expanded points have their coordinates too.
  const std::vector<u8> point_vertex_shader = WARPDevice::CompileVertexShader(
      "void main(uint id : SV_VertexID, out float2 c : XESPRITETEXCOORD,"
      "          out float4 p : SV_Position) {"
      "  float2 t = float2(id == 1 ? 2.0 : 0.0, id == 2 ? 2.0 : 0.0);"
      "  p = float4(t * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);"
      "  c = float2(0.25, 0.75);"
      "}");
  const auto check = [&](const ParamGenOptions& options) {
    TranslateParamGen(options, [&](rex::test::PreparedDXBC& prepared) {
      const auto pixels = device.Run(
          prepared.Bytes(), prepared.Shader(), draws, kWidth, kHeight, nullptr,
          options.point ? std::span<const u8>(point_vertex_shader) : std::span<const u8>());
      for (size_t i = 0; i < draws.size(); ++i) {
        for (u32 y = i == 2 ? 4 * options.scale : 0; y < kHeight; ++y) {
          for (u32 x = 0; x < kWidth; ++x) {
            CAPTURE(options.scale, options.guest_pixel, options.point, i, x, y);
            CAPTURE(options.window_offset_in_edram_base);
            const Float4& pixel = pixels[i][y * kWidth + x];
            std::array<f32, 2> expected = {static_cast<f32>(x) / static_cast<f32>(options.scale),
                                           static_cast<f32>(y) / static_cast<f32>(options.scale)};
            for (u32 axis = 0; axis < 2; ++axis) {
              if (options.guest_pixel) {
                expected[axis] = std::floor(expected[axis]);
              }
              if (options.window_offset_in_edram_base) {
                expected[axis] += draws[i].param_gen_window_offset[axis];
              }
              CHECK(std::abs(pixel[axis]) == expected[axis]);
            }
            // The sign of Y tells points from other primitives.
            CHECK_FALSE(std::signbit(pixel[0]));
            CHECK(std::signbit(pixel[1]) == options.point);
            if (options.point) {
              CHECK(pixel[2] == 0.25f);
              CHECK(pixel[3] == 0.75f);
            }
          }
        }
      }
    });
  };
  for (const u32 scale : {1u, 2u}) {
    for (const bool guest_pixel : {false, true}) {
      for (const bool point : {false, true}) {
        if (point && point_vertex_shader.empty()) {
          continue;
        }
        for (const bool enabled : {false, true}) {
          ParamGenOptions options;
          options.scale = scale;
          options.guest_pixel = guest_pixel;
          options.point = point;
          options.window_offset_in_edram_base = enabled;
          check(options);
        }
      }
    }
  }
}

REX_TEST_CASE("DXBC transfers find the tiles of a destination in the rows of the source",
              "[gpu][window_offset][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kTiles = rex::xenos::kEDRAMTileCount;
  // The guest source in x, and the host depth source, which is never in the next period, in y.
  const std::vector<u8> shader = AssembleCompute(64, 3, [](dxbc::Assembler& a) {
    using dxbc::Dest;
    using dxbc::Src;
    a.OpIShL(Dest::R(2, 0b1000), Src::VThreadID(Src::kXXXX), Src::LU(3));
    // r0.z = destination tile, r0.y = constant, r0.x, r1 and r2 are scratch.
    a.OpLdRaw(Dest::R(0, 0b0011), Src::R(2, Src::kWWWW), Src::U(0, 0));
    a.OpMov(Dest::R(0, 0b0100), Src::R(0, Src::kXXXX));
    rex::gpu::d3d12::EmitTransferSourceTile(a, 1, 3, 0, 2, 2, 0, Src::R(0, Src::kYYYY), true);
    a.OpMov(Dest::R(1, 0b0001), Src::R(1, Src::kWWWW));
    rex::gpu::d3d12::EmitTransferSourceTile(a, 0, 2, 0, 2, 0, 3, Src::R(0, Src::kYYYY), false);
    a.OpMov(Dest::R(1, 0b0010), Src::R(0, Src::kZZZZ));
    a.OpStoreRaw(Dest::U(0, 0, 0b0011), Src::R(2, Src::kWWWW), Src::R(1));
  });

  struct Case {
    RenderTargetKey dest;
    RenderTargetKey source;
    u32 dest_tile;
  };
  std::vector<Case> cases;
  WARPDispatch dispatch;
  constexpr u32 kMaxPitch = (u32{1} << rex::xenos::kEDRAMPitchTilesBits) - 1;
  constexpr u32 kBases[] = {0, 1, 320, 1152, 1792, kTiles - 1};
  for (const u32 dest_base : kBases) {
    for (const u32 source_base : kBases) {
      for (const bool next_period : {false, true}) {
        for (const u32 dest_tile :
             {0u, 1u, 63u, 320u, 1000u, kTiles - 1, kTiles, kTiles + 100, 2 * kTiles - 1}) {
          // With all bits of the pitches set around the base.
          const Case& added = cases.emplace_back(
              Case{Key(dest_base, 255, ColorRenderTargetFormat::k_8_8_8_8, false),
                   Key(source_base, 255, ColorRenderTargetFormat::k_16_16_16_16, next_period),
                   dest_tile});
          const TransferAddressConstant constant(added.dest.base_tiles, kMaxPitch,
                                                 added.source.base_tiles, kMaxPitch,
                                                 added.source.next_period);
          dispatch.buffer.push_back(dest_tile);
          dispatch.buffer.push_back(constant.constant);
        }
      }
    }
  }
  dispatch.groups[0] = static_cast<u32>((cases.size() + 63) / 64);
  device.Dispatch(shader, dispatch);
  for (size_t i = 0; i < cases.size(); ++i) {
    RenderTargetKey source = cases[i].source;
    CAPTURE(cases[i].dest.base_tiles, source.base_tiles, source.next_period, cases[i].dest_tile);
    const u32 edram_tile = (cases[i].dest.base_tiles + cases[i].dest_tile) % kTiles;
    CHECK(dispatch.buffer[i * 2] == source.GetRowsTileIndex(edram_tile));
    source.next_period = 0;
    CHECK(dispatch.buffer[i * 2 + 1] == source.GetRowsTileIndex(edram_tile));
  }
}

REX_TEST_CASE("The DXBC EDRAM dump reads a source in the next period a period of rows further",
              "[gpu][window_offset][edram_dump][dxbc][warp]") {
  REQUIRE_WARP(device);
  constexpr u32 kTiles = rex::xenos::kEDRAMTileCount;
  constexpr u32 kTileRows = rex::xenos::kEDRAMTileHeightSamples;
  constexpr u32 kTileColumns = rex::xenos::kEDRAMTileWidthSamples / 2;
  constexpr u32 kTileDwords = rex::xenos::kEDRAMTileWidthSamples * kTileRows;
  constexpr u32 kDumpPitch = 20;
  constexpr u32 kDumpWidth = 4;
  constexpr u32 kDumpHeight = 3;

  rex::gpu::EDRAMDumpShaderKey shader_key;
  shader_key.resource_format = static_cast<u32>(ColorRenderTargetFormat::k_16_16_16_16);
  rex::gpu::EDRAMDumpShaderDXBCOptions options;
  options.source_is_uint = true;
  std::vector<u32> words;
  REQUIRE(rex::gpu::BuildEDRAMDumpShaderDXBC(shader_key, options, words));
  const std::span<const u8> shader(reinterpret_cast<const u8*>(words.data()),
                                   words.size() * sizeof(u32));

  // The texels are their coordinates.
  const auto texel = [](u32 x, u32 y) {
    return std::array<u16, 4>{static_cast<u16>(x), static_cast<u16>(y), 0x1234,
                              static_cast<u16>(x ^ y)};
  };
  WARPDispatch dispatch;
  const u32 pitch_tiles = Key(0, 8, ColorRenderTargetFormat::k_16_16_16_16, false).GetPitchTiles();
  dispatch.texture_format = DXGI_FORMAT_R16G16B16A16_UINT;
  dispatch.texture_width = pitch_tiles * kTileColumns;
  dispatch.texture_height = (kTiles + 400) / pitch_tiles * kTileRows;
  for (u32 y = 0; y < dispatch.texture_height; ++y) {
    for (u32 x = 0; x < dispatch.texture_width; ++x) {
      const std::array<u16, 4> value = texel(x, y);
      dispatch.texels.insert(dispatch.texels.end(), reinterpret_cast<const u8*>(value.data()),
                             reinterpret_cast<const u8*>(value.data() + value.size()));
    }
  }
  dispatch.buffer_format = DXGI_FORMAT_R32G32_UINT;
  dispatch.buffer_format_dwords = 2;
  dispatch.groups = {kDumpWidth, kDumpHeight, 1};

  for (const bool next_period : {false, true}) {
    const RenderTargetKey key = Key(1792, 8, ColorRenderTargetFormat::k_16_16_16_16, next_period);
    // Before the end of the EDRAM, across it and after it.
    for (const u32 dump_base : {1800u, 2030u, 10u}) {
      rex::gpu::EDRAMDumpOffsets offsets;
      offsets.dispatch_first_tile = key.GetUnwrappedTileIndex(dump_base);
      offsets.source_base_tiles = key.base_tiles;
      offsets.source_next_period = key.next_period;
      rex::gpu::EDRAMDumpPitches pitches;
      pitches.dest_pitch = kDumpPitch;
      pitches.source_pitch = key.GetPitchTiles();
      dispatch.constants = {offsets.offsets, pitches.pitches};
      dispatch.buffer.assign(size_t{kTiles} * kTileDwords, 0xDEADBEEF);

      std::vector<u32> expected = dispatch.buffer;
      for (u32 tile = 0; tile < kDumpWidth * kDumpHeight; ++tile) {
        const u32 edram_tile =
            (dump_base + tile / kDumpWidth * kDumpPitch + tile % kDumpWidth) % kTiles;
        const u32 source_tile = key.GetRowsTileIndex(edram_tile);
        for (u32 i = 0; i < kTileColumns * kTileRows; ++i) {
          const std::array<u16, 4> value =
              texel(source_tile % pitch_tiles * kTileColumns + i % kTileColumns,
                    source_tile / pitch_tiles * kTileRows + i / kTileColumns);
          std::memcpy(&expected[size_t{edram_tile} * kTileDwords + i * 2], value.data(),
                      sizeof(value));
        }
      }
      device.Dispatch(shader, dispatch);
      CAPTURE(next_period, dump_base);
      const auto mismatch = std::ranges::mismatch(dispatch.buffer, expected);
      const size_t first_mismatch = static_cast<size_t>(mismatch.in1 - dispatch.buffer.begin());
      CHECK(first_mismatch == expected.size());
    }
  }
}

REX_TEST_CASE("DXBC ROV output wraps around the end of the EDRAM",
              "[gpu][window_offset][dxbc][warp][rov]") {
  REQUIRE_WARP(device);
  // The rows of a tile with the window offset in its base can go past the last EDRAM tile.
  constexpr u32 kEDRAMDwords = rex::xenos::kEDRAMSizeBytes / sizeof(u32);
  std::vector<WARPDraw> draws(4);
  rex::test::WARPEDRAM edram;
  for (u32 i = 0; i < draws.size(); ++i) {
    draws[i].constants[0] = {1.0f, 0.0f, 0.0f, static_cast<f32>(i) / 255.0f};
    edram.dwords.push_back(0xDEADBEEF);
  }
  edram.set = [&](rex::gpu::DXBCShaderTranslator::SystemConstants& system, size_t draw) {
    system.edram_rt_base_dwords_scaled[0] = kEDRAMDwords + static_cast<u32>(draw);
    system.edram_rt_format_flags[0] =
        rex::gpu::RenderTargetCache::AddPSIColorFormatFlags(ColorRenderTargetFormat::k_8_8_8_8);
    std::ranges::fill(system.edram_rt_clamp[0], 1.0f);
    system.edram_rt_clamp[0][0] = system.edram_rt_clamp[0][1] = 0.0f;
    system.edram_rt_blend_factors_ops[0] =
        std::to_underlying(rex::xenos::BlendFactor::kOne) * 0x00010001u;
  };
  XenosOwner settings;
  const std::vector<u32> words = corpus::AssembleExecs(
      {corpus::Alu(ucode::AluVectorOpcode::kMax, 0, false, 0b1111, {0, false}, {0, false},
                   {0, true}),
       corpus::Export(std::to_underlying(ucode::ExportRegister::kPSColor0), 0)});
  rex::test::PreparedDXBC prepared(words, ShaderType::kPixel, true, settings,
                                   rex::gpu::GraphicsProvider::GPUVendorID::kNvidia,
                                   [](rex::gpu::DXBCShaderTranslator::Modification& modification) {
                                     modification.pixel.interpolator_mask = 0;
                                     modification.pixel.rov_depth_stencil_disabled = 1;
                                   });
  REQUIRE(prepared.Translate());
  REQUIRE(prepared.IsValid());
  device.Run(prepared.Bytes(), prepared.Shader(), draws, 1, 1, nullptr, {}, &edram);
  for (u32 i = 0; i < draws.size(); ++i) {
    CAPTURE(i);
    CHECK(edram.dwords[i] == ((i << 24) | 0xFF));
  }
}
