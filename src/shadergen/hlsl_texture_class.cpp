#include "shadergen/hlsl_texture_class.h"

#include <array>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/assert.h>
#include <rex/types.h>
#include <rex/xenos/fetch.h>
#include <rex/xenos/format.h>

#include "shadergen/hlsl_folding_code_emitter.h"
#include "shadergen/texture_blend_code.h"
#include "shadergen/texture_decode_code.h"
#include "shadergen/texture_fetch_code.h"
#include "xenos/shader/texture_fetch_field.h"
#include "xenos/shader/texture_format_row.h"
#include "xenos/shader/texture_lod_code.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace rex::gpu {

namespace {

using Emitter = FoldingCodeEmitter;
using Value = Emitter::Value;
using Blender = fetch::TapBlendCodeEmitter<Emitter>;

constexpr u32 kPointFilter = static_cast<u32>(xenos::TextureFilter::kPoint);
constexpr u32 kLinearFilter = static_cast<u32>(xenos::TextureFilter::kLinear);
constexpr u32 kBaseMapFilter = static_cast<u32>(xenos::TextureFilter::kBaseMap);

constexpr std::array<std::string_view, 6> kWordNames = {"word0", "word1", "word2",
                                                        "word3", "word4", "word5"};

/** The names of the parameters with the offset of the instruction. */
constexpr std::array<std::string_view, 2> kOffsetNames = {"offsetX", "offsetY"};

/** The names of the parameters that take the result. */
constexpr std::array<std::string_view, 4> kResultNames = {"x", "y", "z", "w"};

/** The names of the four words of a texel that a tap loads. */
constexpr std::array<std::array<std::string_view, 4>, 4> kTexelNames = {{
    {"texel0.x", "texel0.y", "texel0.z", "texel0.w"},
    {"texel1.x", "texel1.y", "texel1.z", "texel1.w"},
    {"texel2.x", "texel2.y", "texel2.z", "texel2.w"},
    {"texel3.x", "texel3.y", "texel3.z", "texel3.w"},
}};

/** The names of the sums of the four bytes of each component over the mip levels. */
constexpr std::array<std::array<std::string_view, 4>, 4> kSumNames = {{
    {"sumX0", "sumX1", "sumX2", "sumX3"},
    {"sumY0", "sumY1", "sumY2", "sumY3"},
    {"sumZ0", "sumZ1", "sumZ2", "sumZ3"},
    {"sumW0", "sumW1", "sumW2", "sumW3"},
}};

/** The filters of a fetch between the instruction and the fetch constant. */
fetch::LevelFields<u32> GetLevelFields(const std::array<u32, 6>& words,
                                       const std::array<u32, 4>& filters,
                                       const std::array<u32, 2>& volume_filters) {
  fetch::HostCodeEmitter e;
  const fetch::TextureFetchWords<u32> fetch_words = {words, words};
  fetch::LevelFields<u32> fields = {};
  for (size_t i = 0; i < filters.size(); ++i) {
    fields.filters[i] = fetch::EmitFilter(e, fetch_words, fetch::kTextureFilterFields[i],
                                          filters[i], i < 3 ? 3 : 7);
  }
  for (size_t i = 0; i < volume_filters.size(); ++i) {
    fields.volume_filters[i] = fetch::EmitFilter(
        e, fetch_words, fetch::kTextureVolumeFilterFields[i], volume_filters[i], 3);
  }
  return fields;
}

/** The body of the function of one class and one instruction. */
class ClassFunction {
 public:
  ClassFunction(const std::array<u32, 6>& words, const TextureFetchForm& form)
      : form_(form), row_(fetch::kTextureFormatRows[GetFormat(words)]) {
    for (size_t i = 0; i < words.size(); ++i) {
      words_.class_words[i] = e_.Constant(words[i] & fetch::kTextureClassMasks[i]);
      words_.data_words[i] = Value(kWordNames[i]);
    }
    for (size_t i = 0; i < 4; ++i) {
      channel_fields_[i] = {
          e_.Constant(row_.components[i].word), e_.Constant(row_.components[i].offset),
          e_.Constant(row_.components[i].width), e_.Constant(row_.components[i].grid)};
    }
  }

  std::string Render() {
    fields_ = fetch::EmitTexelFields(e_, words_);
    lanes_ = Blender(e_).GetLanes(row_.decode_class, channel_fields_, fields_.signs,
                                  fields_.border_color, fields_.force_alpha);
    level_ = EmitLevel();
    blend_ = fetch::EmitFetchBlend(e_, level_.second_weight, level_.tap_count);
    const Value is_unnormalized = Emitter::Bool(form_.is_unnormalized);
    static constexpr std::array<std::string_view, 2> kCoordinates = {"texCoordX", "texCoordY"};
    for (size_t axis = 0; axis < 2; ++axis) {
      coordinates_[axis] = fetch::EmitAxisCoordinate(e_, Value(kCoordinates[axis]),
                                                     fields_.clamp_modes[axis], is_unnormalized);
    }

    Sums sums;
    for (std::array<Value, 4>& sum : sums) {
      sum.fill(e_.Constant(0));
    }
    if (blend_.level_count.known) {
      sums = AddLevel(sums, e_.Constant(0));
    } else {
      sums = EmitLevelLoop(sums);
    }

    std::array<Value, 4> decoded;
    for (u32 component = 0; component < 4; ++component) {
      decoded[component] = Blender(e_).LevelResult(
          Blender::GetLevelRule(row_.decode_class),
          e_.Constant(static_cast<u32>(row_.decode_class)), sums[component],
          channel_fields_[component], e_.Constant(static_cast<u32>(row_.gamma_curve)),
          GetSource(component), lanes_, blend_.is_sum, fields_.number_mode);
    }
    const Value is_border =
        fetch::EmitPointBorder(e_, level_.is_linear, blend_.is_sum, Emitter::Bool(false));
    const std::array<Value, 4> result = fetch::TexelDecodeCodeEmitter<Emitter>(e_).Result(
        decoded, is_border, fields_.border_color, fields_.force_alpha, fields_.exponent_bias,
        fields_.swizzle);
    for (size_t component = 0; component < 4; ++component) {
      if (form_.result_mask & (1u << component)) {
        e_.Write(std::format("\t{} = {};\n", kResultNames[component], result[component].text),
                 {result[component]});
      }
    }
    return e_.GetText();
  }

  /** Returns the format number of a fetch constant. */
  static u32 GetFormat(const std::array<u32, 6>& words) {
    fetch::HostCodeEmitter e;
    return fetch::EmitTextureFetchField(e, words[fetch::kTextureFormatField.word],
                                        fetch::kTextureFormatField);
  }

 private:
  /** The sums of the four bytes of each component, as LevelBlendCodeEmitter gives them. */
  using Sums = std::array<std::array<Value, 4>, 4>;

  Blender::Source GetSource(u32 component) {
    return Blender(e_).GetSource(component, row_.sign_components[component], channel_fields_,
                                 fields_.signs);
  }

  fetch::SelectedLevel<Value> EmitLevel() {
    std::array<Value, 4> filters;
    for (size_t i = 0; i < filters.size(); ++i) {
      filters[i] = e_.Constant(form_.filters[i]);
    }
    // A fetch of a 2D texture reads no layers.
    const Value zero = e_.Constant(0);
    const std::array<Value, 2> volume_filters = {zero, zero};
    const fetch::LevelFields<Value> fields = fetch::EmitLevelFields(
        e_, words_, filters, volume_filters, Emitter::Bool(form_.is_unnormalized));
    const std::array<Value, 2> arguments = {zero, Value("textureIndex")};
    const Value level_count = e_.Call("rexGetLevelCount", arguments);
    Value level = zero;
    if (form_.has_computed_lod && fields.filters[2].known != kBaseMapFilter) {
      level = EmitComputedLevel(fields);
    }
    if (form_.has_register_lod) {
      level = fetch::EmitRegisterSum(e_, level, Value("registerLOD"));
    }
    return fetch::EmitSelectedLevel(e_, words_, fields, level, zero, e_.Constant(form_.lod_bias),
                                    level_count);
  }

  /**
   * Emits the level of the gradients, or 0 for a texture whose mip level fields leave one level.
   * That level is the highest one under every LOD.
   */
  Value EmitComputedLevel(const fetch::LevelFields<Value>& fields) {
    const Value zero = e_.Constant(0);
    const Value lowest = fetch::EmitField(e_, words_, fetch::kTextureMipLimitFields[0]);
    const Value highest = fetch::EmitField(e_, words_, fetch::kTextureMipLimitFields[1]);
    const Value has_levels = e_.Compare(alu::IntCompare::kLess, lowest, highest);
    const Value level = e_.Variable("computed", zero);
    e_.Write(std::format("\tif ({})\n\t{{\n", has_levels.text), {has_levels});
    std::array<Value, 2> horizontal = {Value("gradientHX"), Value("gradientHY")};
    std::array<Value, 2> vertical = {Value("gradientVX"), Value("gradientVY")};
    if (!form_.has_register_gradients) {
      e_.Write(
          "\trexGradients gradients = rexGetQuadGradients(uint3(texCoordX, texCoordY, 0u), "
          "float2(pixelX, pixelY), false);\n");
      horizontal = {Value("gradients.horizontal.x"), Value("gradients.horizontal.y")};
      vertical = {Value("gradients.vertical.x"), Value("gradients.vertical.y")};
    }
    const auto gradient_level =
        fetch::EmitGradientLevel(e_, horizontal, vertical, fields.size_logs);
    e_.Assign(level, fetch::TextureLODCodeEmitter<Emitter>(e_).AnisotropicLevel(
                         gradient_level.level, zero, fields.filters[3]));
    e_.Write("\t}\n");
    return level;
  }

  /** Emits the loop over one or two mip levels and returns the variables of the sums. */
  Sums EmitLevelLoop(const Sums& start) {
    Sums sums;
    for (size_t component = 0; component < 4; ++component) {
      for (size_t byte = 0; byte < 4; ++byte) {
        sums[component][byte] = e_.Variable(kSumNames[component][byte], start[component][byte]);
      }
    }
    e_.Write(
        std::format("\t[loop] for (uint i = 0u; i < {}; ++i)\n\t{{\n", blend_.level_count.text),
        {blend_.level_count});
    const Sums next = AddLevel(sums, Value("i"));
    for (size_t component = 0; component < 4; ++component) {
      for (size_t byte = 0; byte < 4; ++byte) {
        e_.Assign(sums[component][byte], next[component][byte]);
      }
    }
    e_.Write("\t}\n");
    return sums;
  }

  /** Emits the sums with one more mip level. */
  Sums AddLevel(const Sums& sums, const Value& index) {
    const Value zero = e_.Constant(0);
    const Value one = e_.Constant(1);
    const fetch::WeightedLevel<Value> level =
        fetch::EmitWeightedLevel(e_, level_, blend_.first_weight, index, one);
    std::array<fetch::AxisTaps<Value>, 2> taps;
    for (size_t axis = 0; axis < 2; ++axis) {
      const Value& clamp_mode = fields_.clamp_modes[axis];
      const Value size =
          fetch::TextureLODCodeEmitter<Emitter>(e_).LevelSize(fields_.sizes[axis], level.mip);
      const Value offset = form_.has_offset ? Value(kOffsetNames[axis]) : zero;
      const auto coordinate =
          fetch::EmitLevelCoordinate(e_, coordinates_[axis], offset, size, clamp_mode);
      taps[axis] = fetch::EmitLinearAxisTaps(e_, coordinate, size, clamp_mode, fields_.border_size);
    }
    const auto texels = fetch::EmitBilinearTexels(
        e_, taps[0], taps[1], e_.Constant(row_.unit_shift_x), e_.Constant(row_.unit_shift_y));

    fetch::TexelDecodeCodeEmitter<Emitter> decoder(e_);
    Blender::Taps loaded;
    loaded.is_border = texels.is_border;
    loaded.weights = texels.weights;
    std::array<Value, 4> positions;
    for (size_t tap = 0; tap < 4; ++tap) {
      const Value& column = texels.columns[tap & 1].index;
      const Value& row = texels.rows[tap >> 1].index;
      e_.Write(
          std::format("\tuint4 texel{} = rexLoadUnit(0u, textureIndex, uint3({}, {}, 0u), {});\n",
                      tap, column.text, row.text, level.mip.text),
          {column, row, level.mip});
      for (size_t word = 0; word < 4; ++word) {
        loaded.texels[tap][word] = Value(kTexelNames[tap][word]);
      }
      positions[tap] = decoder.PositionOffset(
          texels.positions[tap], e_.Constant(row_.position_shift), e_.Constant(row_.position_flip));
    }

    Blender blender(e_);
    fetch::LevelBlendCodeEmitter<Emitter> blends(e_);
    Sums result;
    for (u32 component = 0; component < 4; ++component) {
      const Value component_value = e_.Constant(component);
      const Blender::ChannelField& field = channel_fields_[component];
      std::array<Value, 4> offsets;
      for (size_t tap = 0; tap < 4; ++tap) {
        offsets[tap] =
            decoder.GetComponentOffset(row_.decode_class, component_value, positions[tap]);
      }
      const std::array<Value, 4> channels =
          blender.GetChannels(row_.decode_class, loaded, offsets, field);
      const Blender::LevelOperands operands =
          blender.LevelComponent(row_.decode_class, loaded, channels, offsets, field,
                                 e_.Constant(static_cast<u32>(row_.gamma_curve)), component_value,
                                 GetSource(component), lanes_, fields_.number_mode);
      const std::array<Value, 4> bytes =
          blends.Bytes(operands.words, loaded.weights, operands.is_signed);
      result[component] = blends.AddLevel(sums[component], bytes, operands.bits,
                                          {level.weight, blend_.weight_bits, blend_.is_sum},
                                          {zero, Emitter::Bool(false)});
    }
    return result;
  }

  const TextureFetchForm& form_;
  const fetch::TextureFormatRow& row_;
  Emitter e_;
  fetch::TextureFetchWords<Value> words_;
  std::array<Blender::ChannelField, 4> channel_fields_;
  fetch::TexelFields<Value> fields_;
  Blender::Lanes lanes_;
  fetch::SelectedLevel<Value> level_;
  fetch::FetchBlend<Value> blend_;
  std::array<fetch::AxisCoordinate<Emitter>, 2> coordinates_;
};

/** A parameter of the function of a class. */
struct Parameter {
  std::string_view type;
  std::string_view name;
};

std::vector<Parameter> GetParameters(const TextureFetchForm& form) {
  std::vector<Parameter> parameters = {{"uint", "textureIndex"}};
  for (size_t word = 0; word < kWordNames.size(); ++word) {
    if (fetch::kTextureDataMasks[word] != 0) {
      parameters.push_back({"uint", kWordNames[word]});
    }
  }
  parameters.insert(parameters.end(), {{"uint", "texCoordX"}, {"uint", "texCoordY"}});
  if (form.has_offset) {
    for (const std::string_view name : kOffsetNames) {
      parameters.push_back({"uint", name});
    }
  }
  if (form.has_computed_lod && form.has_register_gradients) {
    for (const std::string_view name : {"gradientHX", "gradientHY", "gradientVX", "gradientVY"}) {
      parameters.push_back({"uint", name});
    }
  } else if (form.has_computed_lod) {
    parameters.insert(parameters.end(), {{"float", "pixelX"}, {"float", "pixelY"}});
  }
  if (form.has_register_lod) {
    parameters.push_back({"uint", "registerLOD"});
  }
  for (size_t component = 0; component < kResultNames.size(); ++component) {
    if (form.result_mask & (1u << component)) {
      parameters.push_back({"out uint", kResultNames[component]});
    }
  }
  return parameters;
}

}  // namespace

bool IsLODForMipLevels(const std::array<u32, 6>& words, const std::array<u32, 4>& filters,
                       const std::array<u32, 2>& volume_filters) {
  fetch::HostCodeEmitter e;
  const fetch::LevelFields<u32> fields = GetLevelFields(words, filters, volume_filters);
  const u32 stacked = fetch::EmitTextureFetchField(e, words[fetch::kTextureStackedField.word],
                                                   fetch::kTextureStackedField);
  const auto dimension = static_cast<xenos::DataDimension>(fetch::EmitTextureFetchField(
      e, words[fetch::kTextureDimensionField.word], fetch::kTextureDimensionField));
  const bool has_layers = dimension == xenos::DataDimension::k3D ||
                          (dimension == xenos::DataDimension::k2DOrStacked && stacked != 0);
  // The anisotropy filters 0 and 1 are off.
  return fields.filters[0] == fields.filters[1] && fields.filters[3] <= 1 &&
         (!has_layers || fields.volume_filters[0] == fields.volume_filters[1]);
}

bool HasTextureClassFunction(const std::array<u32, 6>& words, const TextureFetchForm& form) {
  fetch::HostCodeEmitter e;
  const u32 stacked = fetch::EmitTextureFetchField(e, words[fetch::kTextureStackedField.word],
                                                   fetch::kTextureStackedField);
  const u32 dimension = fetch::EmitTextureFetchField(e, words[fetch::kTextureDimensionField.word],
                                                     fetch::kTextureDimensionField);
  constexpr std::array<u32, 2> kVolumeFilters = {kPointFilter, kPointFilter};
  return dimension == static_cast<u32>(xenos::DataDimension::k2DOrStacked) && stacked == 0 &&
         ClassFunction::GetFormat(words) == static_cast<u32>(xenos::TextureFormat::k_8_8_8_8) &&
         GetLevelFields(words, form.filters, kVolumeFilters).filters[0] == kLinearFilter &&
         IsLODForMipLevels(words, form.filters, kVolumeFilters);
}

std::string RenderTextureClassFunction(u32 index, const std::array<u32, 6>& words,
                                       const TextureFetchForm& form) {
  REX_ASSERT(HasTextureClassFunction(words, form));
  std::string parameters;
  for (const Parameter& parameter : GetParameters(form)) {
    parameters +=
        std::format("{}{} {}", parameters.empty() ? "" : ", ", parameter.type, parameter.name);
  }
  return std::format(
      "\nvoid rexFetchClass{}({})\n"
      "{{\n"
      "{}"
      "}}\n",
      index, parameters, ClassFunction(words, form).Render());
}

std::string RenderTextureClassSwitch(std::span<const TextureClassFunction> functions) {
  std::string cases;
  for (size_t i = 0; i < functions.size(); ++i) {
    std::string arguments;
    for (const Parameter& parameter : GetParameters(functions[i].form)) {
      arguments += std::format("{}{}", arguments.empty() ? "" : ", ", parameter.name);
    }
    cases +=
        std::format("\tcase {}u:\n\t\trexFetchClass{}({});\n\t\tbreak;\n", i + 1, i, arguments);
  }
  // The first line creates the texture handle in the entry block. The software Direct3D 12 renderer
  // removes the device when it is created inside a condition and the call is under a predicate.
  return std::format(
      "\n[noinline]\n"
      "void rexFetchByClass(uint classNumber, uint textureIndex, uint word0, uint word1, uint "
      "word2, uint word3, uint word4, uint word5, uint texCoordX, uint texCoordY, uint "
      "unnormalized, uint offsetX, uint offsetY, uint magFilter, uint minFilter, uint mipFilter, "
      "uint anisoFilter, uint computedLOD, uint usesQuadGradients, float pixelX, float pixelY, "
      "uint gradientHX, uint gradientHY, uint gradientVX, uint gradientVY, uint usesRegisterLOD, "
      "uint registerLOD, uint instructionBias, out uint x, out uint y, out uint z, out uint w)\n"
      "{{\n"
      "\tw = rexGetLevelCount(0u, textureIndex);\n"
      "\tx = 0u;\n"
      "\ty = 0u;\n"
      "\tz = 0u;\n"
      "\tswitch (classNumber)\n"
      "\t{{\n"
      "{}"
      "\tdefault:\n"
      "\t\trexFetchAnyClass(textureIndex, word0, word1, word2, word3, word4, word5, texCoordX, "
      "texCoordY, unnormalized, offsetX, offsetY, magFilter, minFilter, mipFilter, anisoFilter, "
      "computedLOD, usesQuadGradients, pixelX, pixelY, gradientHX, gradientHY, gradientVX, "
      "gradientVY, usesRegisterLOD, registerLOD, instructionBias, x, y, z, w);\n"
      "\t\tbreak;\n"
      "\t}}\n"
      "}}\n",
      cases);
}

}  // namespace rex::gpu
