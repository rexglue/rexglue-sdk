/**
 * @file        tests/unit/gpu/hlsl_execution_class_fetch_test.cpp
 * @brief       Translated shaders with texture classes against translated shaders without them.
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
#include <cstddef>
#include <cstring>
#include <format>
#include <future>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>

#include "gpu/hlsl_execution.h"
#include "gpu/microcode_builder.h"
#include "xenos/shader/texture_fetch_field.h"

namespace {

namespace fetch = rex::gpu::fetch;
using rex::f32;
using rex::u32;
using rex::u8;
using rex::test::Bits4;
using rex::test::Float4;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDevice;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLSharedConstants;
using rex::test::HLSLTexture;
using rex::test::MakeMove;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;
using rex::xenos::ShaderUsage;
using rex::xenos::ucode::FetchOpcode;
using shader_test::Alu;
using shader_test::AluScalarOpcode;
using shader_test::AluSwizzle;
using shader_test::Exec;
using shader_test::Fixture;
using shader_test::kFetchKeep;
using shader_test::kW;
using shader_test::kY;
using shader_test::kZ;
using shader_test::PredExec;
using shader_test::Program;
using shader_test::Sequence;
using shader_test::TexFetchFields;

using Words = std::array<u32, 6>;

/** The fetch constant of the fetches and the descriptor index of its texture. */
constexpr u32 kSlot = 3;
constexpr u32 kDescriptor = 5;
constexpr u32 kTextureSize = 64;
constexpr u32 kLevelCount = 7;
/** The width and the height of the pixels of one draw, and the draws in a row of the target. */
constexpr u32 kTileSize = 16;
constexpr u32 kTilesPerRow = 8;
constexpr u32 kTargetSize = kTileSize * kTilesPerRow;

/** One tile of the render target, with a perspective that gives each quad other gradients. */
constexpr const char* kTileShader = R"(
#include "stage_constants.hlsli"
void main(uint id : SV_VertexID, out float4 oPos : SV_Position, out float4 oTexCoord0 : TEXCOORD0)
{
    float4 tile = asfloat(readVertexConstant(0u));
    float2 corner = float2((id == 1u || id == 2u || id == 4u) ? 1.0 : 0.0,
                           (id == 2u || id == 4u || id == 5u) ? 1.0 : 0.0);
    float w = 1.0 + corner.x * 3.0 + corner.y * 5.0;
    oPos = float4((tile.xy + corner * float2(tile.z, -tile.z)) * w, 0.0, w);
    oTexCoord0 = float4(corner * float2(3.0, 2.0) - 0.7, corner.x - corner.y, 0.0);
}
)";

/** Sets a field of a fetch constant. */
void SetField(Words& words, const fetch::TextureFetchField& field, u32 value) {
  const u32 mask = (u32{1} << field.width) - 1;
  words[field.word] &= ~(mask << field.offset);
  words[field.word] |= (value & mask) << field.offset;
}

/** An 8_8_8_8 texture with linear filters and a clamp mode for both axes. */
Words MakeTextureWords(u32 clamp_mode) {
  Words words = {};
  SetField(words, fetch::kTextureClampModeFields[0], clamp_mode);
  SetField(words, fetch::kTextureClampModeFields[1], clamp_mode);
  SetField(words, fetch::kTextureFormatField,
           static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8));
  SetField(words, fetch::kTextureBasePageField, 1);
  SetField(words, fetch::kTextureSize2DFields[0], kTextureSize - 1);
  SetField(words, fetch::kTextureSize2DFields[1], kTextureSize - 1);
  for (u32 component = 0; component < 4; ++component) {
    SetField(words, fetch::kTextureSwizzleFields[component], component);
  }
  for (size_t filter = 0; filter < 3; ++filter) {
    SetField(words, fetch::kTextureFilterFields[filter], 1);
  }
  SetField(words, fetch::kTextureMipLimitFields[1], kLevelCount - 1);
  SetField(words, fetch::kTextureDimensionField,
           static_cast<u32>(rex::xenos::DataDimension::k2DOrStacked));
  return words;
}

/** One draw. */
struct State {
  Words words = {};
  /** True when the layout of MakeClassLayout has the class of the texture. */
  bool has_class = false;
};

/** Textures of two classes and of none, with other data fields in each. */
std::vector<State> MakeStates() {
  std::vector<State> states;
  constexpr std::array<u32, 3> kClampModes = {0, 2, 1};
  for (u32 i = 0; i < 24; ++i) {
    State& state = states.emplace_back();
    state.words = MakeTextureWords(kClampModes[i % 3]);
    state.has_class = i % 3 != 2;
    if (i % 3 == 1) {
      SetField(state.words, fetch::kTextureSignFields[0], 3);
      SetField(state.words, fetch::kTextureSignFields[2], 1);
    }
    // One level, two levels that the blend reads, and every level.
    const u32 lowest = i % 4 == 0 ? 2 : 0;
    const u32 highest = i % 4 == 0 ? 2 : i % 4 == 1 ? 1 : kLevelCount - 1;
    SetField(state.words, fetch::kTextureMipLimitFields[0], lowest);
    SetField(state.words, fetch::kTextureMipLimitFields[1], highest);
    SetField(state.words, fetch::kTextureLODBiasField, i % 5 * 16 - 32);
    SetField(state.words, fetch::kTextureExponentBiasField, i % 7);
  }
  return states;
}

ShaderBindingLayout MakeLayout() {
  ShaderBindingLayout layout = shader_test::MakeTestLayout();
  layout.accuracy.pixel_math = rex::xenos::Accuracy::kExact;
  layout.interpolators = {{ShaderUsage::kTexCoord, 0, false}};
  return layout;
}

/** A layout with the class of each of the textures. */
ShaderBindingLayout MakeClassLayout(std::span<const Words> textures) {
  ShaderBindingLayout layout = MakeLayout();
  for (const Words& words : textures) {
    rex::xenos::TextureClassRule& texture_class = layout.texture_classes.emplace_back();
    for (size_t word = 0; word < words.size(); ++word) {
      texture_class.words[word] = words[word] & fetch::kTextureClassMasks[word];
    }
  }
  return layout;
}

/** The layout with the first two classes of MakeStates. */
ShaderBindingLayout MakeClassLayout() {
  const std::vector<State> states = MakeStates();
  return MakeClassLayout(std::array{states[0].words, states[1].words});
}

/** A texture whose mip levels hold texels of a fixed sequence. */
HLSLTexture MakeTexture() {
  HLSLTexture texture;
  texture.descriptor_index = kDescriptor;
  texture.format = rex::test::kHLSLR32Uint;
  texture.width = kTextureSize;
  texture.height = kTextureSize;
  texture.mip_count = kLevelCount;
  u32 value = 0x9E3779B9;
  for (u32 level = 0; level < kLevelCount; ++level) {
    std::vector<u32> texels(size_t{kTextureSize >> level} * (kTextureSize >> level));
    for (u32& texel : texels) {
      value ^= value << 13;
      value ^= value >> 17;
      value ^= value << 5;
      texel = value;
    }
    std::vector<u8>& bytes = texture.subresources.emplace_back(texels.size() * sizeof(u32));
    std::memcpy(bytes.data(), texels.data(), bytes.size());
  }
  return texture;
}

std::vector<u8> MakeSharedConstants(const ShaderBindingLayout& layout, const Words& words) {
  HLSLSharedConstants shared(layout);
  shared.Set("g_AlphaTestFunction", u32{7});
  shared.Set("g_VertexIndexMax", u32{0xFFFFFF});
  shared.Set("g_PointSize", rex::test::kOnePixelPointSize);
  std::array<u32, 24> dwords = {};
  std::ranges::copy(words, dwords.begin() + kSlot * words.size());
  for (size_t row = 0; row < dwords.size() / 4; ++row) {
    shared.Set(
        rex::xenos::kTextureFetchConstantsName,
        Bits4{dwords[row * 4], dwords[row * 4 + 1], dwords[row * 4 + 2], dwords[row * 4 + 3]},
        static_cast<u32>(row));
  }
  shared.SetDescriptorIndex(rex::test::HLSLDescriptorTable::kTexture2D, kSlot, kDescriptor);
  return shared.GetBytes();
}

/** Removes the calls of `rexFetchAnyClass`, which leaves a fetch without a class no result. */
std::string RemoveFallback(std::string text) {
  constexpr std::string_view kCall = "rexFetchAnyClass(";
  size_t count = 0;
  for (size_t at = text.find(kCall); at != std::string::npos; at = text.find(kCall)) {
    text.erase(at, text.find(';', at) + 1 - at);
    ++count;
  }
  CHECK(count != 0);
  return text;
}

/** The objects of one program without classes, with them, and with no function for the rest. */
struct Shaders {
  std::vector<u8> general;
  std::vector<u8> classes;
  std::vector<u8> only_classes;
};

Shaders CompileShaders(HLSLCompiler& compiler, const Program& program, const Fixture& fixture,
                       ShaderContainerType type) {
  const std::string general = rex::test::TranslateHLSL(program, fixture, MakeLayout());
  const std::string classes = rex::test::TranslateHLSL(program, fixture, MakeClassLayout());
  // A compile takes several seconds, and two of them run at the same time.
  const ShaderBindingLayout layout = MakeLayout();
  HLSLCompiler general_compiler(layout);
  auto general_shader =
      std::async(std::launch::async, [&] { return general_compiler.Compile(general, type); });
  Shaders shaders;
  shaders.classes = compiler.Compile(classes, type);
  shaders.only_classes = compiler.Compile(RemoveFallback(classes), type);
  shaders.general = general_shader.get();
  return shaders;
}

/**
 * Checks the results of the three shaders of a program.
 *
 * @param get_state Returns the state of a result.
 */
template <typename GetState>
void CheckResults(std::span<const Bits4> general, std::span<const Bits4> classes,
                  std::span<const Bits4> only_classes, GetState get_state) {
  REQUIRE(classes.size() == general.size());
  REQUIRE(only_classes.size() == general.size());
  size_t matched = 0;
  size_t class_results = 0;
  size_t class_matched = 0;
  size_t other_changed = 0;
  std::string report;
  for (size_t i = 0; i < general.size(); ++i) {
    const State& state = get_state(i);
    matched += classes[i] == general[i];
    if (classes[i] != general[i] && report.size() < 2000) {
      report += std::format(
          "result {} words {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} without classes {:08X} {:08X} "
          "{:08X} {:08X} with classes {:08X} {:08X} {:08X} {:08X}\n",
          i, state.words[0], state.words[1], state.words[2], state.words[3], state.words[4],
          state.words[5], general[i][0], general[i][1], general[i][2], general[i][3], classes[i][0],
          classes[i][1], classes[i][2], classes[i][3]);
    }
    if (state.has_class) {
      ++class_results;
      class_matched += only_classes[i] == general[i];
    } else {
      other_changed += only_classes[i] != general[i];
    }
  }
  INFO(report);
  INFO(std::format("matched {} of {} results", matched, general.size()));
  CHECK(matched == general.size());
  // The textures of the classes take their functions, and the other ones do not.
  CHECK(class_matched == class_results);
  CHECK(other_changed > (general.size() - class_results) / 4);
  CHECK(std::set<Bits4>(general.begin(), general.end()).size() > general.size() / 8);
}

/**
 * Checks a pixel shader that reads the interpolator in r0.
 *
 * @param has_partial_quads True for a program that fetches in a block which the pixels with r0.z
 *     above 0 skip. The quads on the diagonal of a tile hold pixels of both kinds.
 */
void CheckPixelProgram(const Program& program, bool has_partial_quads = false) {
  const ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> vertex_shader = compiler.Compile(kTileShader, ShaderContainerType::kVertex);
  Fixture fixture;
  fixture.vertex = false;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}};
  fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
  const Shaders shaders = CompileShaders(compiler, program, fixture, ShaderContainerType::kPixel);

  const std::vector<State> states = MakeStates();
  REQUIRE(states.size() <= size_t{kTilesPerRow} * kTilesPerRow);
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.topology = rex::test::HLSLTopology::kTriangleList;
  run.textures.push_back(MakeTexture());
  for (u32 i = 0; i < states.size(); ++i) {
    constexpr f32 kTile = 2.0f / static_cast<f32>(kTilesPerRow);
    const u32 row = i / kTilesPerRow;
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_count = 6;
    draw.vertex_constants = {{static_cast<f32>(i % kTilesPerRow) * kTile - 1.0f,
                              1.0f - static_cast<f32>(row) * kTile, kTile, 0.0f}};
    draw.shared_constants = MakeSharedConstants(layout, states[i].words);
  }
  // Metal leaves a derivative undefined in a block that a part of a quad runs, and an Apple GPU
  // gives the fetches of such a quad other bits from one draw to the next.
  const bool skips_partial_quads =
      has_partial_quads && rex::test::kHLSLRunTarget == rexglue::cli::ShaderTarget::kMetal;
  std::vector<size_t> tiles;
  const auto draw_tiles = [&](std::span<const u8> pixel_shader) {
    run.pixel_shader = pixel_shader;
    const std::vector<Float4> target = device.RunPixels(run, kTargetSize, kTargetSize);
    std::vector<Bits4> results;
    tiles.clear();
    for (size_t i = 0; i < states.size() * kTileSize * kTileSize; ++i) {
      const size_t tile = i / (size_t{kTileSize} * kTileSize);
      const size_t tile_x = i % kTileSize;
      const size_t tile_y = i / kTileSize % kTileSize;
      if (skips_partial_quads && tile_x / 2 == tile_y / 2) {
        continue;
      }
      const size_t x = tile % kTilesPerRow * kTileSize + tile_x;
      const size_t y = tile / kTilesPerRow * kTileSize + tile_y;
      results.push_back(GetBits(target[y * kTargetSize + x]));
      tiles.push_back(tile);
    }
    return results;
  };
  const std::vector<Bits4> general = draw_tiles(shaders.general);
  const std::vector<Bits4> classes = draw_tiles(shaders.classes);
  const std::vector<Bits4> only_classes = draw_tiles(shaders.only_classes);
  CheckResults(general, classes, only_classes,
               [&](size_t i) -> const State& { return states[tiles[i]]; });
}

/** A fetch of the texture at r0.xy. */
TexFetchFields MakeFetch(u32 destination) {
  TexFetchFields fields;
  fields.constant = kSlot;
  fields.destination = destination;
  return fields;
}

/** Sets the predicate for the pixels with r0.z above 0. */
Alu MakeSetPredicate() {
  Alu alu;
  alu.scalar_opcode = AluScalarOpcode::kSetpGt;
  alu.src3_register = 0;
  alu.src3_swizzle = AluSwizzle(kZ, kY, kZ, kZ);
  return alu;
}

/**
 * Returns the number of texture handles that `rexFetchByClass` creates in its entry block, and in
 * every other block, in a disassembled shader.
 */
std::array<size_t, 2> CountTextureHandles(const std::string& assembly) {
  // The resource class 0 is the one of a texture.
  constexpr std::string_view kCreateHandle = "@dx.op.createHandle(i32 57, i8 0,";
  const size_t name = assembly.find("rexFetchByClass", assembly.find("\ndefine internal "));
  REQUIRE(name != std::string::npos);
  const std::string function = assembly.substr(name, assembly.find("\n}", name) - name);
  const size_t entry_end = function.find("; <label>:");
  std::array<size_t, 2> counts = {};
  for (size_t at = function.find(kCreateHandle); at != std::string::npos;
       at = function.find(kCreateHandle, at + 1)) {
    ++counts[at < entry_end ? 0 : 1];
  }
  return counts;
}

/**
 * Checks that `rexFetchByClass` creates its one texture handle in its entry block, in a shader with
 * a fetch after a write of the predicate and of the LOD register. Returns the HLSL of the shader.
 */
std::string CheckEntryHandle(const TexFetchFields& fields, std::span<const Words> classes,
                             bool is_vertex = false) {
  TexFetchFields level;
  level.opcode = static_cast<u32>(FetchOpcode::kSetTextureLOD);
  level.source_swizzle = 0b101010;
  Program program;
  program.Add(Exec(0, 5, Sequence({false, false, true, true, false}), true));
  program.AddBody(MakeSetPredicate());
  program.AddBody(MakeMove(1, false, 0, true));
  program.AddBody(level);
  program.AddBody(fields);
  program.AddBody(MakeMove(0, true, 1, true));
  Fixture fixture;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}};
  if (!is_vertex) {
    fixture.vertex = false;
    fixture.pixel_outputs = rex::xenos::kPixelOutputColor0;
  }
  const std::string text = rex::test::TranslateHLSL(program, fixture, MakeClassLayout(classes));
  const ShaderBindingLayout layout = MakeLayout();
  HLSLCompiler compiler(layout);
  const ShaderContainerType type =
      is_vertex ? ShaderContainerType::kVertex : ShaderContainerType::kPixel;
  const std::string assembly = compiler.Disassemble(text, type);
  CHECK(CountTextureHandles(assembly) == std::array<size_t, 2>{1, 0});
  return text;
}

}  // namespace

REX_TEST_CASE("A translated fetch gives the same bits with and without texture classes",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  program.AddBody(MakeFetch(1));
  program.AddBody(MakeMove(0, true, 1, true));
  CheckPixelProgram(program);
}

REX_TEST_CASE(
    "A translated fetch that reads one component gives the same bits with and without texture "
    "classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  Program program;
  program.Add(Exec(0, 2, Sequence({true, false}), true));
  TexFetchFields fields = MakeFetch(1);
  fields.destination_swizzle = shader_test::FetchSwizzle(kFetchKeep, kW, kFetchKeep, kFetchKeep);
  fields.offset_x = 3;
  fields.lod_bias = -9;
  program.AddBody(fields);
  program.AddBody(MakeMove(0, true, 1, true, 0b0010));
  CheckPixelProgram(program);
}

REX_TEST_CASE("A predicated translated fetch gives the same bits with and without texture classes",
              "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  Program program;
  program.Add(Exec(0, 4, Sequence({false, false, true, false}), true));
  program.AddBody(MakeSetPredicate());
  program.AddBody(MakeMove(1, false, 0, true));
  TexFetchFields fields = MakeFetch(1);
  fields.predicated = true;
  fields.predicate_condition = true;
  program.AddBody(fields);
  program.AddBody(MakeMove(0, true, 1, true));
  CheckPixelProgram(program);
}

REX_TEST_CASE(
    "A translated fetch in a predicated exec gives the same bits with and without texture classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  Program program;
  program.Add(Exec(0, 2, 0));
  program.Add(PredExec(false, 2, 1, Sequence({true})));
  program.Add(Exec(3, 1, 0, true));
  program.AddBody(MakeSetPredicate());
  program.AddBody(MakeMove(1, false, 0, true));
  TexFetchFields fields = MakeFetch(1);
  fields.offset_y = -1;
  program.AddBody(fields);
  program.AddBody(MakeMove(0, true, 1, true));
  CheckPixelProgram(program, true);
}

REX_TEST_CASE(
    "A translated fetch with register gradients and a register LOD gives the same bits with and "
    "without texture classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  TexFetchFields gradients;
  gradients.opcode = static_cast<u32>(FetchOpcode::kGetTextureGradients);
  gradients.destination = 1;
  TexFetchFields horizontal;
  horizontal.opcode = static_cast<u32>(FetchOpcode::kSetTextureGradientsHorz);
  horizontal.source = 1;
  horizontal.source_swizzle = 0b101000;
  TexFetchFields vertical = horizontal;
  vertical.opcode = static_cast<u32>(FetchOpcode::kSetTextureGradientsVert);
  vertical.source_swizzle = 0b111101;
  TexFetchFields level;
  level.opcode = static_cast<u32>(FetchOpcode::kSetTextureLOD);
  level.source_swizzle = 0b101010;
  TexFetchFields fields = MakeFetch(2);
  fields.register_gradients = true;
  fields.register_lod = true;
  Program program;
  program.Add(Exec(0, 4, Sequence({true, true, true, true})));
  program.Add(Exec(4, 2, Sequence({true, false}), true));
  program.AddBody(gradients);
  program.AddBody(horizontal);
  program.AddBody(vertical);
  program.AddBody(level);
  program.AddBody(fields);
  program.AddBody(MakeMove(0, true, 2, true));
  CheckPixelProgram(program);
}

REX_TEST_CASE(
    "A translated fetch of a vertex shader gives the same bits with and without texture classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  constexpr u32 kCoordinates = 32;
  Program program;
  program.Add(Exec(0, 3, Sequence({false, true, false}), true));
  program.AddBody(MakeMove(1, false, 0, false));
  TexFetchFields fields = MakeFetch(2);
  fields.source = 1;
  program.AddBody(fields);
  program.AddBody(MakeMove(0, true, 2, true));
  Fixture fixture;
  fixture.interpolators = {{ShaderUsage::kTexCoord, 0, 0}};

  const ShaderBindingLayout layout = MakeLayout();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const Shaders shaders = CompileShaders(compiler, program, fixture, ShaderContainerType::kVertex);
  const std::vector<State> states = MakeStates();
  HLSLRun run;
  run.textures.push_back(MakeTexture());
  for (const State& state : states) {
    for (u32 i = 0; i < kCoordinates; ++i) {
      HLSLDraw& draw = run.draws.emplace_back();
      const f32 step = static_cast<f32>(i);
      draw.vertex_constants = {{step * 0.093f - 1.1f, 0.8f - step * 0.041f, 0.0f, 0.0f}};
      draw.shared_constants = MakeSharedConstants(layout, state.words);
    }
  }
  const auto run_vertices = [&](std::span<const u8> vertex_shader) {
    run.vertex_shader = vertex_shader;
    std::vector<Bits4> results;
    for (const std::vector<Float4>& vertex : device.RunVertices(run)) {
      // Entry 0 of a captured vertex is the position.
      results.push_back(GetBits(vertex[1]));
    }
    return results;
  };
  CheckResults(run_vertices(shaders.general), run_vertices(shaders.classes),
               run_vertices(shaders.only_classes),
               [&states](size_t i) -> const State& { return states[i / kCoordinates]; });
}

REX_TEST_CASE("The function of the texture classes creates its texture handle in the entry block",
              "[gpu][hlsl][dxc]") {
  const std::vector<State> states = MakeStates();
  const std::array<Words, 2> two_classes = {states[0].words, states[1].words};
  const std::string text = CheckEntryHandle(MakeFetch(1), std::span(two_classes).first(1));
  CheckEntryHandle(MakeFetch(1), two_classes);
  std::array<Words, 1> base_map = {states[0].words};
  SetField(base_map[0], fetch::kTextureFilterFields[2],
           static_cast<u32>(rex::xenos::TextureFilter::kBaseMap));
  CheckEntryHandle(MakeFetch(1), base_map);

  // Without its first line the function creates a handle in the block of each case.
  std::string changed = text;
  const std::string_view first_line = "\tw = rexGetLevelCount(0u, textureIndex);\n";
  const size_t at = changed.find(first_line);
  REQUIRE(at != std::string::npos);
  changed.replace(at, first_line.size(), "\tw = 0u;\n");
  const ShaderBindingLayout layout = MakeLayout();
  HLSLCompiler compiler(layout);
  const std::string assembly = compiler.Disassemble(changed, ShaderContainerType::kPixel);
  CHECK(CountTextureHandles(assembly) == std::array<size_t, 2>{0, 2});
}

REX_TEST_CASE(
    "The function of the texture classes creates its texture handle in the entry block for every "
    "instruction form",
    "[gpu][hlsl][dxc]") {
  const std::vector<State> states = MakeStates();
  const std::array<Words, 2> classes = {states[0].words, states[1].words};
  TexFetchFields register_lod = MakeFetch(1);
  register_lod.register_lod = true;
  CheckEntryHandle(register_lod, classes);
  TexFetchFields one_component = MakeFetch(1);
  one_component.destination_swizzle =
      shader_test::FetchSwizzle(kFetchKeep, kW, kFetchKeep, kFetchKeep);
  CheckEntryHandle(one_component, classes);
  CheckEntryHandle(MakeFetch(1), classes, true);
  TexFetchFields predicated = MakeFetch(1);
  predicated.predicated = true;
  predicated.predicate_condition = true;
  CheckEntryHandle(predicated, classes);
}
