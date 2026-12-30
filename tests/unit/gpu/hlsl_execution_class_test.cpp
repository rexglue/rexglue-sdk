#include "rex_test.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstring>
#include <format>
#include <set>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "gpu/hlsl_device.h"
#include "gpu/texture_class_call.h"
#include "shadergen/hlsl_texture_class.h"
#include "xenos/shader/texture_fetch_field.h"

namespace {

namespace fetch = rex::gpu::fetch;
using rex::f32;
using rex::i32;
using rex::u32;
using rex::u64;
using rex::u8;
using rex::gpu::TextureClassFunction;
using rex::gpu::TextureFetchForm;
using rex::test::Bits4;
using rex::test::Float4;
using rex::test::FromBits;
using rex::test::GetBits;
using rex::test::HLSLCompiler;
using rex::test::HLSLDevice;
using rex::test::HLSLDraw;
using rex::test::HLSLRun;
using rex::test::HLSLTexture;
using rex::xenos::ShaderBindingLayout;
using rex::xenos::ShaderContainerType;

using Fields = std::span<const fetch::TextureFetchField>;

/** The width and the height of the pixels of one draw. */
constexpr u32 kTileSize = 8;
constexpr u32 kTilePixels = kTileSize * kTileSize;
/** The draws in a row and in a column of the render target. */
constexpr u32 kTilesPerRow = 32;
constexpr u32 kTargetSize = kTileSize * kTilesPerRow;

/** One tile of the render target. Constant 0 of the vertex stage holds its corner and its size. */
constexpr const char* kTileShader = R"(
#include "stage_constants.hlsli"
void main(uint id : SV_VertexID, out float4 oPos : SV_Position)
{
    float4 tile = asfloat(readVertexConstant(0u));
    float x = (id == 1u || id == 2u || id == 4u) ? tile.x + tile.z : tile.x;
    float y = (id == 2u || id == 4u || id == 5u) ? tile.y - tile.z : tile.y;
    oPos = float4(x, y, 0.0, 1.0);
}
)";

/**
 * The start of both pixel shaders. Constants 0 to 4 hold the fetch constant, the texture, the
 * register LOD, the class, the marks and the filters of the instruction. The constants from 5 on
 * hold the coordinates of the pixels of the tile, and the last one the gradient registers.
 */
constexpr const char* kPixelStart = R"(
void main(float4 iPos : SV_Position, out float4 oC0 : SV_Target0)
{
    uint4 first = readPixelConstant(0u);
    uint4 second = readPixelConstant(1u);
    uint4 third = readPixelConstant(2u);
    uint4 filters = readPixelConstant(3u);
    uint4 last = readPixelConstant(4u);
    uint pixel = (uint(iPos.y) & 7u) * 8u + (uint(iPos.x) & 7u);
    uint4 pair = readPixelConstant(5u + (pixel >> 1u));
    uint2 texCoord = (pixel & 1u) != 0u ? pair.zw : pair.xy;
    uint4 gradientBits = readPixelConstant(37u);
    uint4 result = uint4(0u, 0u, 0u, 0u);
)";

/** The arguments of a class function after kPixelStart. */
constexpr rex::test::TextureClassArguments kPixelArguments = {
    "second.z",
    {"first.x", "first.y", "first.z", "first.w", "second.x", "second.y"},
    {"texCoord.x", "texCoord.y"},
    {"last.x", "last.y"},
    {"iPos.x", "iPos.y"},
    {"gradientBits.x", "gradientBits.y", "gradientBits.z", "gradientBits.w"},
    "second.w",
    "result"};

/**
 * The rest of the pixel shader of the general function. It returns the result, or the mip levels
 * when the last constant holds 1.
 */
constexpr const char* kGeneralEnd = R"(
    rexTextureFetch fetch;
    fetch.words[0] = first.x;
    fetch.words[1] = first.y;
    fetch.words[2] = first.z;
    fetch.words[3] = first.w;
    fetch.words[4] = second.x;
    fetch.words[5] = second.y;
    bool isUnnormalized = (third.y & 1u) != 0u;
    bool hasComputedLOD = (third.y & 2u) != 0u;
    bool hasRegisterLOD = (third.y & 4u) != 0u;
    rexGradients gradients = rexGetQuadGradients(uint3(texCoord, 0u), iPos.xy, false);
    if ((third.y & 8u) != 0u)
    {
        gradients = rexMakeGradients(uint3(gradientBits.xy, 0u), uint3(gradientBits.zw, 0u));
    }
    if (last.z != 0u)
    {
        rexTextureLevel level = rexGetTextureLevel(
            fetch, rexGetLevelCount(0u, second.z), isUnnormalized, filters, uint2(0u, 0u),
            hasComputedLOD, gradients.horizontal, gradients.vertical, hasRegisterLOD, second.w,
            third.z);
        oC0 = asfloat(uint4(level.first, level.secondWeight, 0u, 0u));
    }
    else
    {
        oC0 = rexFetch2D(second.z, fetch, asfloat(texCoord), isUnnormalized, last.xy, filters,
                         hasComputedLOD, gradients.horizontal.xy, gradients.vertical.xy,
                         hasRegisterLOD, second.w, third.z);
    }
}
)";

/** A generator of the same numbers for every run. */
class Random {
 public:
  u32 Next() {
    state_ ^= state_ << 13;
    state_ ^= state_ >> 17;
    state_ ^= state_ << 5;
    return state_;
  }
  /** A number below `count`. */
  u32 Below(u32 count) { return static_cast<u32>((u64{Next()} * count) >> 32); }
  /** A number from 0 to 1. */
  f32 Fraction() { return static_cast<f32>(Next() >> 8) / 16777216.0f; }

 private:
  u32 state_ = 0x9E3779B9;
};

void SetField(std::array<u32, 6>& words, const fetch::TextureFetchField& field, u32 value) {
  const u32 mask = (u32{1} << field.width) - 1;
  words[field.word] &= ~(mask << field.offset);
  words[field.word] |= (value & mask) << field.offset;
}

template <size_t Count>
void SetFields(std::array<u32, 6>& words, Fields fields, const std::array<u32, Count>& values) {
  REQUIRE(fields.size() == Count);
  for (size_t i = 0; i < Count; ++i) {
    SetField(words, fields[i], values[i]);
  }
}

/** The state of one class of the test. */
struct ClassState {
  std::array<u32, 2> clamp_modes = {};
  /** The sign modes of x to w. 0 is unsigned, 1 signed, 2 biased and 3 gamma. */
  std::array<u32, 4> signs = {};
  u32 number_mode = 0;
  std::array<u32, 4> swizzle = {0, 1, 2, 3};
  /** The mip filter. 0 is point, 1 linear and 2 the base map. */
  u32 mip_filter = 1;
  u32 trilinear_threshold = 0;
  u32 border_size = 0;
  /** The offsets of x and y in halves of a texel, in two's complement. */
  std::array<u32, 2> offset = {};
  TextureFetchForm form;
};

std::vector<ClassState> MakeClassStates() {
  std::vector<ClassState> states = {
      {.clamp_modes = {0, 0}, .mip_filter = 2, .form = {}},
      {.clamp_modes = {1, 1}, .form = {}},
      {.clamp_modes = {2, 2}, .signs = {1, 1, 1, 1}, .trilinear_threshold = 1, .form = {}},
      {.clamp_modes = {3, 3}, .signs = {2, 2, 2, 2}, .mip_filter = 0, .form = {}},
      {.clamp_modes = {4, 5}, .signs = {3, 3, 3, 0}, .swizzle = {2, 1, 0, 3}, .form = {}},
      {.clamp_modes = {6, 7}, .trilinear_threshold = 2, .form = {}},
      {.clamp_modes = {6, 6}, .swizzle = {0, 0, 4, 5}, .mip_filter = 2, .form = {}},
      {.clamp_modes = {0, 2}, .border_size = 1, .form = {}},
      {.clamp_modes = {6, 6}, .number_mode = 1, .mip_filter = 0, .border_size = 1, .form = {}},
      {.clamp_modes = {2, 2}, .form = {}},
      {.clamp_modes = {7, 3}, .form = {}},
      {.clamp_modes = {2, 0},
       .signs = {0, 1, 2, 3},
       .swizzle = {3, 2, 1, 0},
       .trilinear_threshold = 3,
       .form = {}},
      {.clamp_modes = {5, 4}, .signs = {3, 1, 3, 2}, .mip_filter = 2, .border_size = 1, .form = {}},
      {.clamp_modes = {6, 1}, .signs = {3, 3, 3, 3}, .mip_filter = 0, .border_size = 1, .form = {}},
  };
  states[9].form.is_unnormalized = true;
  states[9].form.lod_bias = 8;
  states[9].offset = {1, static_cast<u32>(-3)};
  states[9].form.has_offset = true;
  states[10].form.is_unnormalized = true;
  states[10].form.has_register_lod = true;
  states[11].form.has_computed_lod = false;
  states[11].form.has_register_lod = true;
  states[13].form.lod_bias = static_cast<u32>(-5);
  states[13].offset = {static_cast<u32>(-1), 2};
  states[13].form.has_offset = true;
  // The filters of the instruction in place of the ones of the fetch constant.
  states[13].form.filters = {1, 1, 1, 0};
  return states;
}

/** The states of fetches with the gradients of registers and of fetches that read a part of the
 * result. */
std::vector<ClassState> MakeGradientAndMaskStates() {
  std::vector<ClassState> states = {
      {.clamp_modes = {0, 0}, .form = {}},
      {.clamp_modes = {2, 6}, .signs = {1, 0, 2, 3}, .trilinear_threshold = 1, .form = {}},
      {.clamp_modes = {2, 2}, .mip_filter = 0, .form = {}},
      {.clamp_modes = {1, 0}, .mip_filter = 2, .form = {}},
      {.clamp_modes = {0, 0}, .form = {}},
      {.clamp_modes = {6, 6}, .signs = {3, 1, 0, 2}, .swizzle = {3, 1, 5, 0}, .form = {}},
      {.clamp_modes = {2, 2}, .swizzle = {2, 1, 0, 3}, .form = {}},
  };
  for (size_t i = 0; i < 4; ++i) {
    states[i].form.has_register_gradients = true;
  }
  states[1].form.has_register_lod = true;
  states[1].form.lod_bias = static_cast<u32>(-7);
  states[2].form.is_unnormalized = true;
  states[2].offset = {static_cast<u32>(-2), 3};
  states[2].form.has_offset = true;
  states[4].form.result_mask = 0b0001;
  states[5].form.result_mask = 0b1010;
  states[6].form.result_mask = 0b0111;
  states[6].form.has_register_gradients = true;
  return states;
}

/** Sets the class fields of a state in a fetch constant. */
void SetClassFields(std::array<u32, 6>& words, const ClassState& state) {
  SetFields(words, Fields(fetch::kTextureClampModeFields).first(2), state.clamp_modes);
  SetFields(words, fetch::kTextureSignFields, state.signs);
  SetField(words, fetch::kTextureClampModeFields[2], 0);
  SetField(words, fetch::kTextureFormatField,
           static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8));
  SetField(words, fetch::kTextureStackedField, 0);
  SetField(words, fetch::kTextureNumberModeField, state.number_mode);
  SetFields(words, fetch::kTextureSwizzleFields, state.swizzle);
  SetFields<4>(words, fetch::kTextureFilterFields, {1, 1, state.mip_filter, 0});
  SetField(words, fetch::kTextureBorderSizeField, state.border_size);
  SetFields<2>(words, fetch::kTextureVolumeFilterFields, {0, 0});
  SetFields<2>(words, fetch::kTextureAnisoWalkFields, {0, 0});
  SetField(words, fetch::kTextureTrilinearThresholdField, state.trilinear_threshold);
  SetField(words, fetch::kTextureAnisoBiasField, 0);
  SetField(words, fetch::kTextureDimensionField,
           static_cast<u32>(rex::xenos::DataDimension::k2DOrStacked));
}

/** The texel counts of the textures. */
constexpr std::array<std::array<u32, 2>, 5> kSizes = {
    {{16, 16}, {13, 7}, {64, 3}, {1, 32}, {1, 1}}};

u32 GetLevelCount(const std::array<u32, 2>& size) {
  return static_cast<u32>(std::bit_width(std::max(size[0], size[1])));
}

/** A view of random texels that is large enough for a border of one texel at each mip level. */
HLSLTexture MakeTexture(u32 descriptor, const std::array<u32, 2>& size, Random& random) {
  HLSLTexture texture;
  texture.descriptor_index = descriptor;
  texture.format = rex::test::kHLSLR32Uint;
  texture.mip_count = GetLevelCount(size);
  std::array<u32, 2> view_size = {1, 1};
  for (u32 level = 0; level < texture.mip_count; ++level) {
    for (size_t axis = 0; axis < 2; ++axis) {
      const u32 level_size = std::max(size[axis] >> level, u32{1}) + 2;
      view_size[axis] = std::max(view_size[axis], level_size << level);
    }
  }
  texture.width = view_size[0];
  texture.height = view_size[1];
  for (u32 level = 0; level < texture.mip_count; ++level) {
    std::vector<u32> words(size_t{view_size[0] >> level} * (view_size[1] >> level));
    for (u32& word : words) {
      word = random.Next();
    }
    std::vector<u8>& bytes = texture.subresources.emplace_back(words.size() * sizeof(u32));
    std::memcpy(bytes.data(), words.data(), bytes.size());
  }
  return texture;
}

/** One draw of a tile. */
struct Tile {
  u32 class_index = 0;
  u32 texture = 0;
  std::array<u32, 6> words = {};
  u32 register_lod = 0;
  /** The float bits of the horizontal gradient of x and y, then of the vertical one. */
  std::array<u32, 4> gradients = {};
  std::array<std::array<u32, 2>, kTilePixels> coordinates = {};
};

/** The mip limits of the tiles, where kLastLevel is the last level of the texture. */
constexpr u32 kLastLevel = 16;
constexpr std::array<std::array<u32, 2>, 8> kMipLimits = {
    {{0, kLastLevel}, {0, 0}, {1, kLastLevel}, {3, 1}, {0, 15}, {2, 2}, {0, 1}, {15, 0}}};

/** The coordinates of the pixels of a tile, which a number selects. */
void SetCoordinates(Tile& tile, u32 type, const std::array<u32, 2>& size, bool is_unnormalized,
                    Random& random) {
  constexpr std::array<u32, 12> kPatterns = {0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC12345,
                                             0x7F800001, 0x00000001, 0x807FFFFF, 0x80000000,
                                             0x00000000, 0x7F7FFFFF, 0xFF7FFFFF, 0x4B800001};
  std::array<f32, 2> start = {};
  std::array<std::array<f32, 2>, 2> step = {};
  for (size_t axis = 0; axis < 2; ++axis) {
    start[axis] = random.Fraction() * 4.0f - 2.0f;
    for (f32& value : step[axis]) {
      // An eighth of a texel to 16 texels in each pixel.
      const f32 texels = static_cast<f32>(u32{1} << random.Below(8)) / 8.0f;
      value = (random.Fraction() * 2.0f - 1.0f) * texels / static_cast<f32>(size[axis]);
    }
  }
  for (u32 pixel = 0; pixel < kTilePixels; ++pixel) {
    const u32 row = pixel / kTileSize;
    for (size_t axis = 0; axis < 2; ++axis) {
      const f32 texel_count = static_cast<f32>(size[axis]);
      f32 value = start[axis] + step[axis][0] * static_cast<f32>(pixel % kTileSize) +
                  step[axis][1] * static_cast<f32>(row);
      if (type == 1) {
        // Multiples of a 64th of a texel around the edges of the address modes.
        const f32 edge = static_cast<f32>(random.Below(5)) - 2.0f;
        const f32 offset = static_cast<f32>(random.Below(257)) - 128.0f;
        value = edge + offset / (64.0f * texel_count);
      } else if (type == 2) {
        value = (random.Fraction() - 0.5f) * static_cast<f32>(u32{1} << random.Below(24));
      }
      value = is_unnormalized ? value * texel_count : value;
      tile.coordinates[pixel][axis] = std::bit_cast<u32>(value);
      if (type == 3 && random.Below(3) == 0) {
        tile.coordinates[pixel][axis] = kPatterns[random.Below(kPatterns.size())];
      }
    }
  }
}

/** The gradient registers of a tile, from a 64th of a texel to 32 texels and other numbers. */
void SetGradients(Tile& tile, const std::array<u32, 2>& size, bool is_unnormalized,
                  Random& random) {
  constexpr std::array<u32, 6> kPatterns = {0x7F800000, 0xFFC00000, 0x00000001,
                                            0x80000000, 0x47FFE000, 0x7F7FFFFF};
  for (size_t i = 0; i < tile.gradients.size(); ++i) {
    const f32 texels = static_cast<f32>(u32{1} << random.Below(12)) / 64.0f;
    const f32 value = (random.Fraction() * 2.0f - 1.0f) * texels;
    tile.gradients[i] =
        std::bit_cast<u32>(is_unnormalized ? value : value / static_cast<f32>(size[i % 2]));
    if (random.Below(16) == 0) {
      tile.gradients[i] = kPatterns[random.Below(kPatterns.size())];
    }
  }
}

/** Tiles of every class with other data fields and coordinates in each. */
std::vector<Tile> MakeTiles(std::span<const ClassState> states, Random& random) {
  constexpr u32 kTilesPerClass = 64;
  std::vector<Tile> tiles;
  for (u32 class_index = 0; class_index < states.size(); ++class_index) {
    for (u32 i = 0; i < kTilesPerClass; ++i) {
      Tile& tile = tiles.emplace_back();
      tile.class_index = class_index;
      // 40 pairs of a size and mip limits, with the coordinates of the types in turn.
      tile.texture = i % kSizes.size();
      const std::array<u32, 2>& size = kSizes[tile.texture];
      const std::array<u32, 2>& limits = kMipLimits[i % kMipLimits.size()];
      // The bits of no field are random, as no function reads them.
      for (u32& word : tile.words) {
        word = random.Next();
      }
      SetClassFields(tile.words, states[class_index]);
      SetFields<2>(tile.words, Fields(fetch::kTextureSize2DFields).first(2),
                   {size[0] - 1, size[1] - 1});
      SetFields<2>(tile.words, fetch::kTextureMipLimitFields,
                   {limits[0], limits[1] == kLastLevel ? GetLevelCount(size) - 1 : limits[1]});
      // From -2 to 2 levels, and every number for some tiles.
      if (i % 4 != 0) {
        SetField(tile.words, fetch::kTextureLODBiasField, random.Below(129) - 64);
      }
      if (i % 3 != 0) {
        SetField(tile.words, fetch::kTextureExponentBiasField, random.Below(9) - 4);
      }
      if (i % 16 == 5) {
        SetField(tile.words, fetch::kTextureBasePageField, 0);
      }
      tile.register_lod = std::bit_cast<u32>(random.Fraction() * 8.0f - 2.0f);
      SetCoordinates(tile, (i / 2) % 4, size, states[class_index].form.is_unnormalized, random);
      SetGradients(tile, size, states[class_index].form.is_unnormalized, random);
    }
  }
  return tiles;
}

/**
 * Draws the tiles and returns the bits of their pixels, tile after tile.
 *
 * @param has_levels True for the mip levels of the general shader in place of its result.
 */
std::vector<Bits4> RunTiles(HLSLDevice& device, std::span<const u8> vertex_shader,
                            std::span<const u8> pixel_shader,
                            const std::vector<HLSLTexture>& textures,
                            std::span<const ClassState> states, std::span<const Tile> tiles,
                            bool has_levels) {
  REQUIRE(tiles.size() <= size_t{kTilesPerRow} * kTilesPerRow);
  HLSLRun run;
  run.vertex_shader = vertex_shader;
  run.pixel_shader = pixel_shader;
  run.topology = rex::test::HLSLTopology::kTriangleList;
  run.textures = textures;
  for (u32 i = 0; i < tiles.size(); ++i) {
    const Tile& tile = tiles[i];
    const ClassState& state = states[tile.class_index];
    const TextureFetchForm& form = state.form;
    const u32 row = i / kTilesPerRow;
    HLSLDraw& draw = run.draws.emplace_back();
    draw.vertex_count = 6;
    constexpr f32 kTile = 2.0f / static_cast<f32>(kTilesPerRow);
    draw.vertex_constants = {{static_cast<f32>(i % kTilesPerRow) * kTile - 1.0f,
                              1.0f - static_cast<f32>(row) * kTile, kTile, 0.0f}};
    const u32 marks = static_cast<u32>(form.is_unnormalized) |
                      static_cast<u32>(form.has_computed_lod) << 1 |
                      static_cast<u32>(form.has_register_lod) << 2 |
                      static_cast<u32>(form.has_register_gradients) << 3;
    const std::array<u32, 6>& words = tile.words;
    draw.pixel_constants = {
        FromBits({words[0], words[1], words[2], words[3]}),
        FromBits({words[4], words[5], tile.texture, tile.register_lod}),
        FromBits({tile.class_index, marks, form.lod_bias, 0}), FromBits(form.filters),
        FromBits({state.offset[0], state.offset[1], static_cast<u32>(has_levels), 0})};
    for (u32 pixel = 0; pixel < kTilePixels; pixel += 2) {
      const std::array<u32, 2>& left = tile.coordinates[pixel];
      const std::array<u32, 2>& right = tile.coordinates[pixel + 1];
      draw.pixel_constants.push_back(FromBits({left[0], left[1], right[0], right[1]}));
    }
    draw.pixel_constants.push_back(FromBits(tile.gradients));
  }
  const std::vector<Float4> target = device.RunPixels(run, kTargetSize, kTargetSize);
  std::vector<Bits4> pixels;
  pixels.reserve(tiles.size() * kTilePixels);
  for (size_t i = 0; i < tiles.size(); ++i) {
    for (u32 pixel = 0; pixel < kTilePixels; ++pixel) {
      const size_t x = i % kTilesPerRow * kTileSize + pixel % kTileSize;
      const size_t y = i / kTilesPerRow * kTileSize + pixel / kTileSize;
      pixels.push_back(GetBits(target[y * kTargetSize + x]));
    }
  }
  return pixels;
}

/** The text of the pixel shader that runs the function of the class of a tile. */
std::string RenderClassShader(std::span<const TextureClassFunction> classes) {
  return "#include \"rexglue_shader.hlsli\"\n#include \"stage_constants.hlsli\"\n" +
         rex::test::RenderTextureClassFunctions(classes) + kPixelStart +
         rex::test::RenderTextureClassFetch("third.x", kPixelArguments) +
         "    oC0 = asfloat(result);\n}\n";
}

/** The results of the tiles of one class. */
struct ClassCounts {
  std::set<Bits4> results;
  /** The pairs of a mip level and a weight of the tiles with a computed level. */
  std::set<Bits4> computed_levels;
  size_t computed_tiles = 0;
  size_t constant_tiles = 0;
};

/** Checks that the class functions of the states give the bits of the general function. */
void CheckClassStates(std::span<const ClassState> states) {
  std::vector<TextureClassFunction> classes;
  for (const ClassState& state : states) {
    TextureClassFunction& texture_class = classes.emplace_back();
    SetClassFields(texture_class.words, state);
    texture_class.form = state.form;
    CAPTURE(classes.size());
    REQUIRE(rex::gpu::HasTextureClassFunction(texture_class.words, texture_class.form));
  }
  Random random;
  std::vector<HLSLTexture> textures;
  textures.reserve(kSizes.size());
  for (u32 i = 0; i < kSizes.size(); ++i) {
    textures.push_back(MakeTexture(i, kSizes[i], random));
  }
  const std::vector<Tile> tiles = MakeTiles(states, random);

  ShaderBindingLayout layout = rex::xenos::MakeReferenceLayout();
  layout.interpolators.clear();
  HLSLDevice device(layout);
  HLSLCompiler compiler(layout);
  const std::vector<u8> vertex_shader = compiler.Compile(kTileShader, ShaderContainerType::kVertex);
  const std::vector<u8> class_shader =
      compiler.Compile(RenderClassShader(classes), ShaderContainerType::kPixel);
  const std::vector<u8> general_shader = compiler.Compile(
      std::string("#include \"rexglue_shader.hlsli\"\n#include \"stage_constants.hlsli\"\n") +
          kPixelStart + kGeneralEnd,
      ShaderContainerType::kPixel);
  const auto run = [&](std::span<const u8> shader, bool has_levels) {
    return RunTiles(device, vertex_shader, shader, textures, states, tiles, has_levels);
  };
  const std::vector<Bits4> results = run(class_shader, false);
  std::vector<Bits4> expected = run(general_shader, false);
  const std::vector<Bits4> levels = run(general_shader, true);

  // The class shader leaves 0 in the components that its function does not write.
  for (size_t i = 0; i < expected.size(); ++i) {
    const u32 result_mask = states[tiles[i / kTilePixels].class_index].form.result_mask;
    for (u32 component = 0; component < 4; ++component) {
      if (!(result_mask & (1u << component))) {
        expected[i][component] = 0;
      }
    }
  }

  size_t matched = 0;
  size_t reported = 0;
  std::string report;
  std::vector<ClassCounts> counts(states.size());
  for (size_t i = 0; i < expected.size(); ++i) {
    const Tile& tile = tiles[i / kTilePixels];
    ClassCounts& count = counts[tile.class_index];
    count.results.insert(expected[i]);
    const auto get_limit = [&tile](size_t limit) {
      const fetch::TextureFetchField& field = fetch::kTextureMipLimitFields[limit];
      return (tile.words[field.word] >> field.offset) & ((u32{1} << field.width) - 1);
    };
    const bool is_computed = get_limit(0) < get_limit(1);
    if (is_computed) {
      count.computed_levels.insert(levels[i]);
    }
    if (i % kTilePixels == 0) {
      ++(is_computed ? count.computed_tiles : count.constant_tiles);
    }
    matched += results[i] == expected[i];
    if (results[i] != expected[i] && reported < 16) {
      ++reported;
      const std::array<u32, 6>& words = tile.words;
      const std::array<u32, 2>& coordinate = tile.coordinates[i % kTilePixels];
      report += std::format(
          "class {} tile {} pixel {} texture {} words {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} "
          "coordinate {:08X} {:08X} lod {:08X} general {:08X} {:08X} {:08X} {:08X} class {:08X} "
          "{:08X} {:08X} {:08X}\n",
          tile.class_index, i / kTilePixels, i % kTilePixels, tile.texture, words[0], words[1],
          words[2], words[3], words[4], words[5], coordinate[0], coordinate[1], tile.register_lod,
          expected[i][0], expected[i][1], expected[i][2], expected[i][3], results[i][0],
          results[i][1], results[i][2], results[i][3]);
    }
  }
  INFO(report);
  INFO(std::format("matched {} of {} pixels", matched, expected.size()));
  CHECK(matched == expected.size());
  for (size_t i = 0; i < counts.size(); ++i) {
    CAPTURE(i, counts[i].computed_levels.size(), counts[i].results.size());
    CHECK(counts[i].results.size() > 100);
    CHECK(counts[i].computed_tiles > 0);
    CHECK(counts[i].constant_tiles > 0);
    // The base map filter selects one level.
    CHECK((counts[i].computed_levels.size() > 3 || states[i].mip_filter == 2));
  }
}

}  // namespace

REX_TEST_CASE(
    "The class functions give the bits of the general function for generated states of the first "
    "classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const std::vector<ClassState> states = MakeClassStates();
  CheckClassStates(std::span(states).first(states.size() / 2));
}

REX_TEST_CASE(
    "The class functions give the bits of the general function for generated states of the last "
    "classes",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  const std::vector<ClassState> states = MakeClassStates();
  CheckClassStates(std::span(states).subspan(states.size() / 2));
}

REX_TEST_CASE(
    "The class functions give the bits of the general function for register gradients and read "
    "masks",
    "[gpu][hlsl]" REX_HLSL_RUN_TAG) {
  CheckClassStates(MakeGradientAndMaskStates());
}
