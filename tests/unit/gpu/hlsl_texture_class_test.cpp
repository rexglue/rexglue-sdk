#include "rex_test.h"

#include <array>
#include <cstddef>
#include <initializer_list>
#include <string>
#include <utility>

#include <rex/types.h>
#include <rex/xenos/format.h>

#include "gpu/texture_class_call.h"
#include "shadergen/hlsl_texture_class.h"
#include "xenos/shader/texture_fetch_field.h"

namespace {

namespace fetch = rex::gpu::fetch;
using rex::u32;
using rex::gpu::HasTextureClassFunction;
using rex::gpu::IsLODForMipLevels;
using rex::gpu::RenderTextureClassFunction;
using rex::gpu::TextureFetchForm;

constexpr u32 kPoint = 0;
constexpr u32 kLinear = 1;

/** A fetch constant with values in some of its fields. */
std::array<u32, 6> MakeWords(
    std::initializer_list<std::pair<fetch::TextureFetchField, u32>> fields) {
  std::array<u32, 6> words = {};
  for (const auto& [field, value] : fields) {
    words[field.word] |= value << field.offset;
  }
  return words;
}

/** An 8_8_8_8 texture with linear filters. */
std::array<u32, 6> MakeBilinearWords(u32 mip_filter = kLinear) {
  return MakeWords(
      {{fetch::kTextureFormatField, static_cast<u32>(rex::xenos::TextureFormat::k_8_8_8_8)},
       {fetch::kTextureFilterFields[0], kLinear},
       {fetch::kTextureFilterFields[1], kLinear},
       {fetch::kTextureFilterFields[2], mip_filter},
       {fetch::kTextureDimensionField, 1}});
}

size_t CountText(const std::string& text, const std::string& part) {
  size_t count = 0;
  for (size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + 1)) {
    ++count;
  }
  return count;
}

}  // namespace

REX_TEST_CASE(
    "The LOD of a fetch selects mip levels alone when the filters of its levels are equal",
    "[gpu][hlsl]") {
  constexpr std::array<u32, 4> kConstantFilters = {3, 3, 3, 7};
  constexpr std::array<u32, 2> kConstantVolumeFilters = {3, 3};
  const auto is_for_levels = [&](const std::array<u32, 6>& words) {
    return IsLODForMipLevels(words, kConstantFilters, kConstantVolumeFilters);
  };
  CHECK(is_for_levels(MakeBilinearWords()));
  // The instruction holds another magnification filter, or an anisotropy filter.
  CHECK_FALSE(IsLODForMipLevels(MakeBilinearWords(), {kPoint, 3, 3, 7}, {3, 3}));
  CHECK_FALSE(IsLODForMipLevels(MakeBilinearWords(), {3, 3, 3, 2}, {3, 3}));

  const std::array<u32, 6> other_filter = MakeWords({{fetch::kTextureFilterFields[0], kLinear},
                                                     {fetch::kTextureFilterFields[1], kPoint},
                                                     {fetch::kTextureDimensionField, 1}});
  CHECK_FALSE(is_for_levels(other_filter));
  const std::array<u32, 6> anisotropic =
      MakeWords({{fetch::kTextureFilterFields[3], 2}, {fetch::kTextureDimensionField, 1}});
  CHECK_FALSE(is_for_levels(anisotropic));

  // The filters between layers count for a stacked and for a 3D texture.
  const auto make_volume_words = [](u32 dimension, u32 stacked, u32 magnification) {
    return MakeWords({{fetch::kTextureVolumeFilterFields[0], magnification},
                      {fetch::kTextureVolumeFilterFields[1], kLinear},
                      {fetch::kTextureStackedField, stacked},
                      {fetch::kTextureDimensionField, dimension}});
  };
  CHECK(is_for_levels(make_volume_words(1, 0, kPoint)));
  CHECK_FALSE(is_for_levels(make_volume_words(1, 1, kPoint)));
  CHECK_FALSE(is_for_levels(make_volume_words(2, 0, kPoint)));
  CHECK(is_for_levels(make_volume_words(1, 1, kLinear)));
  CHECK(is_for_levels(make_volume_words(2, 0, kLinear)));
  CHECK_FALSE(IsLODForMipLevels(make_volume_words(2, 0, kLinear), kConstantFilters, {kPoint, 3}));
}

REX_TEST_CASE("A class function exists for 2D 8_8_8_8 textures with linear filters",
              "[gpu][hlsl]") {
  const TextureFetchForm form;
  CHECK(HasTextureClassFunction(MakeBilinearWords(), form));
  const auto has_function = [&form](const fetch::TextureFetchField& field, u32 bits) {
    std::array<u32, 6> words = MakeBilinearWords();
    words[field.word] ^= bits << field.offset;
    return HasTextureClassFunction(words, form);
  };
  CHECK_FALSE(has_function(fetch::kTextureFormatField, 1));
  CHECK_FALSE(has_function(fetch::kTextureStackedField, 1));
  CHECK_FALSE(has_function(fetch::kTextureDimensionField, 1));
  CHECK_FALSE(has_function(fetch::kTextureFilterFields[0], 1));
  CHECK_FALSE(has_function(fetch::kTextureFilterFields[3], 2));
  TextureFetchForm point = form;
  point.filters = {kPoint, kPoint, 3, 7};
  CHECK_FALSE(HasTextureClassFunction(MakeBilinearWords(), point));
}

REX_TEST_CASE("A class function has the same text for every texture of the class", "[gpu][hlsl]") {
  TextureFetchForm form;
  form.has_register_lod = true;
  const std::array<u32, 6> words = MakeBilinearWords();
  const std::string text = RenderTextureClassFunction(0, words, form);
  CHECK(text == RenderTextureClassFunction(0, words, form));
  std::array<u32, 6> other = words;
  for (size_t word = 0; word < other.size(); ++word) {
    other[word] |= ~fetch::kTextureClassMasks[word];
  }
  CHECK(text == RenderTextureClassFunction(0, other, form));
  CHECK(text.starts_with("\nvoid rexFetchClass0(uint textureIndex, uint word1, "));
  CHECK(RenderTextureClassFunction(1, words, form).find("rexFetchClass1(") != std::string::npos);
}

REX_TEST_CASE("The switch of the class functions calls each with its parameters", "[gpu][hlsl]") {
  std::array<rex::gpu::TextureClassFunction, 2> functions;
  for (rex::gpu::TextureClassFunction& function : functions) {
    function.words = MakeBilinearWords();
  }
  functions[1].form.has_register_gradients = true;
  functions[1].form.has_register_lod = true;
  functions[1].form.result_mask = 0b1001;
  const std::string text = rex::gpu::RenderTextureClassSwitch(functions);
  CAPTURE(text);
  CHECK(text.starts_with(
      "\nREX_NOINLINE\nvoid rexFetchByClass(uint classNumber, uint textureIndex, "));
  CHECK(text.find("REX_OUT(uint) w)\n{\n\tw = rexGetLevelCount(0u, textureIndex);\n") !=
        std::string::npos);
  CHECK(text.find("\tcase 1u:\n\t\trexFetchClass0(textureIndex, word1, word2, word3, word4, word5, "
                  "texCoordX, texCoordY, pixelX, pixelY, x, y, z, w);\n\t\tbreak;\n") !=
        std::string::npos);
  CHECK(text.find("\tcase 2u:\n\t\trexFetchClass1(textureIndex, word1, word2, word3, word4, word5, "
                  "texCoordX, texCoordY, gradientHX, gradientHY, gradientVX, gradientVY, "
                  "registerLOD, x, w);\n\t\tbreak;\n") != std::string::npos);
  CHECK(text.find("\tdefault:\n\t\trexFetchAnyClass(textureIndex, word0, word1, ") !=
        std::string::npos);
}

REX_TEST_CASE("A class function computes only the components in the result mask", "[gpu][hlsl]") {
  std::array<u32, 6> words = MakeBilinearWords();
  for (u32 component = 0; component < 4; ++component) {
    const fetch::TextureFetchField& field = fetch::kTextureSwizzleFields[component];
    words[field.word] |= component << field.offset;
  }
  TextureFetchForm form;
  const std::string all = RenderTextureClassFunction(0, words, form);
  CHECK(all.find("REX_OUT(uint) x, REX_OUT(uint) y, REX_OUT(uint) z, REX_OUT(uint) w)") !=
        std::string::npos);
  form.result_mask = 0b0100;
  const std::string one = RenderTextureClassFunction(0, words, form);
  CAPTURE(one);
  CHECK(one.find(", REX_OUT(uint) z)") != std::string::npos);
  CHECK(CountText(one, "REX_OUT(uint) ") == 1);
  CHECK(CountText(one, " = ") < CountText(all, " = "));
  for (const char* sum : {"sumX", "sumY", "sumW"}) {
    CHECK(all.find(sum) != std::string::npos);
    CHECK(one.find(sum) == std::string::npos);
  }
  CHECK(one.find("sumZ") != std::string::npos);
}

REX_TEST_CASE("A class function computes a level only for a texture with several mip levels",
              "[gpu][hlsl]") {
  constexpr u32 kBaseMap = 2;
  const TextureFetchForm form;
  const std::string base_map = RenderTextureClassFunction(0, MakeBilinearWords(kBaseMap), form);
  CAPTURE(base_map);
  CHECK(base_map.find("rexGetQuadGradients") == std::string::npos);
  CHECK(base_map.find("rexGetGradientLog") == std::string::npos);
  CHECK(base_map.find("REX_LOOP") == std::string::npos);
  CHECK(CountText(base_map, "rexLoadUnit(") == 4);

  const std::string trilinear = RenderTextureClassFunction(0, MakeBilinearWords(), form);
  CAPTURE(trilinear);
  const size_t condition = trilinear.find("\tif (");
  REQUIRE(condition != std::string::npos);
  CHECK(trilinear.find("rexGetQuadGradients") > condition);
  CHECK(trilinear.find("rexGetGradientLog") > condition);
  CHECK(CountText(trilinear, "REX_LOOP") == 1);
  CHECK(CountText(trilinear, "rexLoadUnit(") == 4);
}
