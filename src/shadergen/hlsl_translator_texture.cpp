/**
 * @file        shadergen/hlsl_translator_texture.cpp
 * @brief       Texture fetches of the HLSL back end
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <array>
#include <format>
#include <set>
#include <utility>

#include "shadergen/hlsl_texture_class.h"
#include "shadergen/hlsl_translator.h"
#include "xenos/shader/texture_fetch_field.h"

namespace rex::gpu {

namespace {

/** The names of the instructions that read one data dimension. */
struct FetchForm {
  /** The end of the names of the functions of the reference header. */
  std::string_view function;
  /** The table of the descriptor index, its number in the shared block and the end of its name. */
  u32 table;
  std::string_view index_name;
  u32 axis_count;
  /** What follows the coordinate in a vector of three gradients. */
  std::string_view padding;
};

FetchForm GetFetchForm(xenos::FetchOpDimension dimension) {
  switch (dimension) {
    case xenos::FetchOpDimension::k1D:
      return {"1D", 0, "Texture2DDescriptorIndex", 1, ", 0.0, 0.0"};
    case xenos::FetchOpDimension::k2D:
      return {"2D", 0, "Texture2DDescriptorIndex", 2, ", 0.0"};
    case xenos::FetchOpDimension::k3DOrStacked:
      return {"3D", 1, "Texture3DDescriptorIndex", 3, ""};
    case xenos::FetchOpDimension::kCube:
      return {"Cube", 2, "TextureCubeDescriptorIndex", 3, ""};
  }
  return {};
}

/** The bits of a field of an instruction that counts steps of `1 / scale`. */
u32 GetInstructionField(f32 value, f32 scale) {
  return static_cast<u32>(static_cast<i32>(value * scale));
}

/** The literal of offsets in halves of a texel, for the axes of a data dimension. */
std::string GetOffsetLiteral(xenos::FetchOpDimension dimension, u32 x, u32 y, u32 z) {
  if (dimension == xenos::FetchOpDimension::k1D) {
    return std::format("{}u", x);
  }
  if (dimension == xenos::FetchOpDimension::k2D) {
    return std::format("uint2({}u, {}u)", x, y);
  }
  return std::format("uint3({}u, {}u, {}u)", x, y, z);
}

/** The literal of the offsets of an instruction. */
std::string GetOffsetLiteral(const ParsedTextureFetchInstruction& instr) {
  return GetOffsetLiteral(instr.dimension, GetInstructionField(instr.attributes.offset_x, 2.0f),
                          GetInstructionField(instr.attributes.offset_y, 2.0f),
                          GetInstructionField(instr.attributes.offset_z, 2.0f));
}

/**
 * True when an instruction sets a filter or the anisotropy that a host sampler would take from it.
 * A base map mip filter is a level that the shader selects.
 */
bool SetsSamplerState(const ParsedTextureFetchInstruction& instr) {
  const auto& attributes = instr.attributes;
  const auto is_set = [](xenos::TextureFilter filter) {
    return filter != xenos::TextureFilter::kUseFetchConst;
  };
  return is_set(attributes.mag_filter) || is_set(attributes.min_filter) ||
         (is_set(attributes.mip_filter) &&
          attributes.mip_filter != xenos::TextureFilter::kBaseMap) ||
         attributes.aniso_filter != xenos::AnisoFilter::kUseFetchConst ||
         (instr.dimension == xenos::FetchOpDimension::k3DOrStacked &&
          (is_set(attributes.vol_mag_filter) || is_set(attributes.vol_min_filter)));
}

/**
 * Returns the part of a function name for the filter that an instruction sets for a 2D texture.
 * Empty without one, and for an instruction that sets more of a sampler or different filters.
 */
std::string_view GetSetFilter(const ParsedTextureFetchInstruction& instr) {
  const auto& attributes = instr.attributes;
  if (instr.opcode != xenos::ucode::FetchOpcode::kTextureFetch ||
      instr.dimension != xenos::FetchOpDimension::k2D ||
      attributes.mag_filter != attributes.min_filter ||
      (attributes.mip_filter != xenos::TextureFilter::kUseFetchConst &&
       attributes.mip_filter != xenos::TextureFilter::kBaseMap) ||
      attributes.aniso_filter != xenos::AnisoFilter::kUseFetchConst) {
    return {};
  }
  return attributes.mag_filter == xenos::TextureFilter::kPoint    ? "Point"
         : attributes.mag_filter == xenos::TextureFilter::kLinear ? "Linear"
                                                                  : "";
}

/** The call that applies the value rows of a slot to the call of a fetch. */
std::string WrapTextureValue(std::string call, u32 slot) {
  return std::format(
      "rexGetTextureValue({0}, REX_TEXTURE_VALUE({1}u, 0u), "
      "REX_TEXTURE_VALUE({1}u, 1u), REX_TEXTURE_VALUE({1}u, 2u))",
      call, slot);
}

}  // namespace

void HLSLShaderTranslator::ForgetCompareTaps(u32 register_index, u32 component_mask) {
  if (compare_taps_.empty()) {
    return;
  }
  for (u32 i = 0; i < 4; ++i) {
    if (component_mask & (1u << i)) {
      compare_taps_.erase(register_index * 4 + i);
    }
  }
}

void HLSLShaderTranslator::ForgetAllCompareTaps() {
  compare_taps_.clear();
  compare_kernel_.clear();
}

void HLSLShaderTranslator::ProcessTextureFetchInstruction(
    const ParsedTextureFetchInstruction& instr) {
  ++instruction_address_;
  TrackVertexIndexWrite(instr.result);
  using xenos::ucode::FetchOpcode;
  // The console keeps these registers for each vertex or pixel, and later fetches read them.
  const auto set_register = [&](const std::string& line) {
    BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
    Line(line);
    EndInstructionPredicate(instr.is_predicated);
  };
  switch (instr.opcode) {
    case FetchOpcode::kSetTextureLOD:
      uses_register_lod_ = true;
      set_register(
          std::format("tfetchLOD = asuint({});", GetOperandComponent(instr.operands[0], 0)));
      return;
    case FetchOpcode::kSetTextureGradientsHorz:
    case FetchOpcode::kSetTextureGradientsVert:
      uses_register_gradients_ = true;
      set_register(std::format("{} = asuint({});",
                               instr.opcode == FetchOpcode::kSetTextureGradientsHorz
                                   ? "tfetchGradientH"
                                   : "tfetchGradientV",
                               GetOperand(instr.operands[0], 3)));
      return;
    case FetchOpcode::kGetTextureGradients:
      EmitTextureGradients(instr);
      return;
    case FetchOpcode::kTextureFetch:
    case FetchOpcode::kGetTextureWeights:
    case FetchOpcode::kGetTextureComputedLOD:
      break;
    default:
      Refuse(std::format("texture fetch operation {}", instr.opcode_name));
      return;
  }
  const bool is_fetch = instr.opcode == FetchOpcode::kTextureFetch;
  const auto& attributes = instr.attributes;
  if (instr.opcode == FetchOpcode::kGetTextureComputedLOD && !attributes.use_computed_lod) {
    Refuse("getCompTexLOD without the computed LOD");
    return;
  }
  const FetchForm form = GetFetchForm(instr.dimension);
  const u32 fetch_constant = instr.operands[1].storage_index;
  const u32 slot_count = layout_.descriptor_table_bytes / 4;
  if (fetch_constant >= slot_count) {
    Refuse(std::format(
        "texture fetch from fetch constant {}, the descriptor tables hold slots 0 to {}",
        fetch_constant, slot_count - 1));
    return;
  }

  if (layout_.trim_output && !GetLiveMask(instr.result)) {
    return;
  }

  const bool is_exact = IsExactSlot(fetch_constant);
  const bool is_fetch_constant_slot = !is_exact && IsFetchConstantSlot(fetch_constant);
  CountFetchConstantInstruction(fetch_constant);
  const bool is_weights = instr.opcode == FetchOpcode::kGetTextureWeights;
  const bool is_computed_lod = instr.opcode == FetchOpcode::kGetTextureComputedLOD;
  if (!is_exact && !is_weights && SetsSamplerState(instr) && GetSetFilter(instr).empty()) {
    Refuse(std::format(
        "texture fetch from fetch constant {}, which is not exact, with a filter or an anisotropy "
        "that the instruction sets. List the slot in [[exact_texture]]",
        fetch_constant));
    return;
  }
  // The host computes the LOD of a coordinate from the quad of a pixel shader.
  if (!is_exact && is_computed_lod && (!is_pixel_ || attributes.use_register_gradients)) {
    Refuse(std::format(
        "getCompTexLOD from fetch constant {}, which is not exact, in a vertex shader or with "
        "register gradients. List the slot in [[exact_texture]]",
        fetch_constant));
    return;
  }
  uses_texture_functions_ = true;
  if (is_fetch_constant_slot) {
    fetch_constant_textures_ |= u32{1} << fetch_constant;
  }
  if (is_fetch && !is_exact && instr.dimension == xenos::FetchOpDimension::kCube) {
    cube_textures_ |= u32{1} << fetch_constant;
  }
  if (is_exact) {
    uses_exact_textures_ = true;
    CountExactInstruction(fetch_constant);
  }
  const bool is_value_slot = is_fetch && !is_exact && IsValueSlot(fetch_constant);
  if (is_value_slot) {
    const u32 value_slot_count = xenos::GetTextureValueSlotCount(layout_);
    if (fetch_constant >= value_slot_count) {
      Refuse(
          std::format("texture fetch from fetch constant {}, the shared constant {} holds {} slots",
                      fetch_constant, xenos::kTextureValuesName, value_slot_count));
      return;
    }
    CountValueInstruction(fetch_constant);
    uses_texture_values_ = true;
  }
  const xenos::SharedConstant* indexes =
      layout_.FindSharedConstant(xenos::kExactTextureIndexesName);
  const u32 index_element = form.table * slot_count + fetch_constant;
  if (is_exact && is_fetch && indexes &&
      (indexes->type != xenos::SharedConstantType::kUint4 || index_element >= indexes->count * 4)) {
    Refuse(std::format(
        "texture fetch from fetch constant {}, the shared constant {} needs uint4 rows that hold "
        "the index {}",
        fetch_constant, xenos::kExactTextureIndexesName, index_element));
    return;
  }
  // A host sampler read takes the computed and the register LOD only where the console applies
  // them, as a vertex shader has neither without register gradients.
  const bool has_computed_lod =
      attributes.use_computed_lod && (is_exact || is_pixel_ || attributes.use_register_gradients);
  const bool has_register_lod =
      attributes.use_register_lod && (is_exact || has_computed_lod == attributes.use_computed_lod);
  const bool takes_host_gradients = !is_exact && is_fetch;
  const bool is_fast_fetch = is_fetch && !is_exact && !is_fetch_constant_slot;
  const std::string fetch = std::format("REX_TEXTURE_FETCH({})", fetch_constant);
  // Every instruction of an exact or a fetch constant slot reads the fetch constant.
  bool reads_fetch = !is_fast_fetch;
  const std::string coordinate = GetOperand(instr.operands[0], form.axis_count);
  std::string resource;
  std::string sampler;
  if (is_fetch || (!is_exact && is_computed_lod)) {
    const std::string name = GetSamplerName(fetch_constant);
    samplers_used_[fetch_constant].dimensions[form.table] = true;
    resource = std::format("{}_{}", name, form.index_name);
    sampler = std::format("{}_SamplerDescriptorIndex", name);
  }
  std::string gradients = "rexMakeGradients(uint3(0u, 0u, 0u), uint3(0u, 0u, 0u))";
  // What every pixel of the quad runs before the predicate test of the instruction.
  std::string quad_statement;
  std::string expression;
  if (is_fast_fetch) {
    expression = GetFastFetch(instr, {fetch, resource, sampler, coordinate}, has_computed_lod,
                              has_register_lod, is_value_slot, quad_statement, reads_fetch);
  } else {
    if (!is_exact && is_computed_lod) {
      quad_statement =
          std::format("float4 fetchLOD = getCompTexLOD{}({}, {}, {}, {}, {});", form.function,
                      resource, sampler, fetch, coordinate, attributes.unnormalized_coordinates);
    } else if (has_computed_lod && attributes.use_register_gradients) {
      uses_register_gradients_ = true;
      // The registers of a cube fetch hold face gradients, and a host sampler takes direction
      // gradients.
      if (takes_host_gradients && instr.dimension == xenos::FetchOpDimension::kCube) {
        gradients = std::format(
            "rexGetHostCubeRegisterGradients({}, {}, {}, tfetchGradientH, tfetchGradientV)", fetch,
            coordinate, attributes.unnormalized_coordinates);
      } else {
        gradients = "rexMakeGradients(tfetchGradientH, tfetchGradientV)";
      }
    } else if (has_computed_lod && is_pixel_) {
      gradients = "fetchGradients";
      if (!takes_host_gradients) {
        quad_statement = std::format(
            "rexGradients fetchGradients = rexGetQuadGradients(asuint(float3({}{})), iPos.xy, {});",
            coordinate, form.padding, instr.dimension == xenos::FetchOpDimension::kCube);
      } else if (instr.dimension == xenos::FetchOpDimension::kCube) {
        quad_statement = std::format(
            "rexGradients fetchGradients = rexGetHostCubeGradients({}, {}, {}, {});", fetch,
            coordinate, attributes.unnormalized_coordinates, GetOffsetLiteral(instr));
      } else {
        quad_statement =
            std::format("rexGradients fetchGradients = rexGetHostGradients(float3({}{}));",
                        coordinate, form.padding);
      }
    }
    if (is_computed_lod) {
      expression =
          is_exact ? std::format("getCompTexLOD{}Exact({}, {})", form.function, fetch, gradients)
                   : std::string("fetchLOD");
    } else {
      std::string weights_coordinate = coordinate;
      bool is_unnormalized = attributes.unnormalized_coordinates;
      std::string offset = GetOffsetLiteral(instr);
      // getWeights of a slot that is not exact reads the coordinate that the fetch of the slot
      // cuts, which holds the offset. Its level comes from the gradients of the instruction, which
      // count texels where its coordinate does.
      if (!is_exact && is_weights) {
        if (is_unnormalized && has_computed_lod) {
          gradients = std::format("rexMakeTexelGradients({})", gradients);
        }
        weights_coordinate = std::format("rexGetHostWeightsCoordinate{}({}, {}, {}, {})",
                                         form.function, fetch, coordinate, is_unnormalized, offset);
        is_unnormalized = false;
        offset = GetOffsetLiteral(instr.dimension, 0, 0, 0);
      }
      const std::string arguments =
          GetFetchArguments(instr, fetch, weights_coordinate, is_unnormalized, offset,
                            has_computed_lod, gradients, has_register_lod);
      if (is_fetch) {
        expression =
            std::format("tfetch{}{}({}, {}, {})", form.function,
                        is_exact ? "Exact" : "FetchConstant", resource, sampler, arguments);
        if (is_value_slot) {
          expression = WrapTextureValue(std::move(expression), fetch_constant);
        }
      } else {
        expression = std::format("getWeights{}({})", form.function, arguments);
      }
    }
  }
  if (reads_fetch) {
    reads_texture_fetch_constants_ = true;
    const u32 fetch_slot_count = xenos::GetTextureFetchSlotCount(layout_);
    if (layout_.FindSharedConstant(xenos::kTextureFetchConstantsName) &&
        fetch_constant >= fetch_slot_count) {
      Refuse(
          std::format("texture fetch from fetch constant {}, the shared constant {} holds {} slots",
                      fetch_constant, xenos::kTextureFetchConstantsName, fetch_slot_count));
      return;
    }
  }

  // A fetch from the sampler of a compare rule keeps its coordinate. The coordinate is saved before
  // the fetch, because the shader can write the fetched value over the register it came from.
  u32 rule_index = 0;
  bool is_tap = false;
  if (is_fetch && instr.dimension == xenos::FetchOpDimension::k2D &&
      !attributes.unnormalized_coordinates && !instr.is_predicated && !exec_is_predicated_ &&
      attributes.offset_x == 0.0f && attributes.offset_y == 0.0f &&
      instr.result.storage_target == InstructionStorageTarget::kRegister) {
    for (; rule_index < layout_.compare_fetch.size(); ++rule_index) {
      if (compare_rule_active_[rule_index] &&
          layout_.compare_fetch[rule_index].register_index == instr.result.storage_index) {
        break;
      }
    }
    bool stores_value = false;
    for (u32 i = 0; i < 4; ++i) {
      stores_value |= (instr.result.GetUsedWriteMask() & (1u << i)) &&
                      instr.result.components[i] == SwizzleSource::kX;
    }
    if (rule_index < layout_.compare_fetch.size() && stores_value) {
      if (compare_tap_counts_[rule_index] >= kMaxCompareTaps) {
        ++report_.compare_fetch_skipped[rule_index];
      } else {
        is_tap = true;
        Line(std::format("compareUV{}[{}] = {};", rule_index, compare_tap_counts_[rule_index],
                         coordinate));
      }
    }
  }

  std::vector<u32> classes;
  if (is_fetch && !is_tap && GetReadMask(instr.result) != 0) {
    classes = CountClassFetch(instr, fetch_constant);
  }
  if (!classes.empty()) {
    Line("#ifdef REX_TEXTURE_CLASSES");
    EmitClassFetch(instr, {fetch_constant, resource, coordinate, gradients, quad_statement},
                   classes);
    Line("#else");
  }

  // Every pixel of the quad runs the derivatives, whatever its predicate is.
  if (!quad_statement.empty()) {
    Line("{");
    ++indent_;
    Line(quad_statement);
  }
  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  StoreResult(instr.result, expression);
  EndInstructionPredicate(instr.is_predicated);
  if (!quad_statement.empty()) {
    CloseBlock();
  }
  if (!classes.empty()) {
    Line("#endif");
  }

  if (instr.result.storage_target == InstructionStorageTarget::kRegister) {
    ForgetCompareTaps(instr.result.storage_index, instr.result.GetUsedWriteMask());
    if (is_tap) {
      const CompareTap tap = {rule_index, compare_tap_counts_[rule_index], resource,
                              exec_condition_};
      for (u32 i = 0; i < 4; ++i) {
        if ((instr.result.GetUsedWriteMask() & (1u << i)) &&
            instr.result.components[i] == SwizzleSource::kX) {
          compare_taps_[instr.result.storage_index * 4 + i] = tap;
        }
      }
      compare_kernel_.push_back(tap);
      ++compare_tap_counts_[rule_index];
    }
  }
}

std::string HLSLShaderTranslator::GetFastFetch(const ParsedTextureFetchInstruction& instr,
                                               const FastFetchOperands& operands,
                                               bool has_computed_lod, bool has_register_lod,
                                               bool is_value_slot, std::string& quad_statement,
                                               bool& reads_fetch) {
  const auto& attributes = instr.attributes;
  const FetchForm form = GetFetchForm(instr.dimension);
  const bool is_cube = instr.dimension == xenos::FetchOpDimension::kCube;
  const bool is_unnormalized = attributes.unnormalized_coordinates;
  std::string location = operands.coordinate;
  if (is_unnormalized || GetOffsetLiteral(instr) != GetOffsetLiteral(instr.dimension, 0, 0, 0)) {
    reads_fetch = true;
    location = std::format("rexGetHostCoordinate{}({}, {}, {}, {})", form.function, operands.fetch,
                           operands.coordinate, is_unnormalized, GetOffsetLiteral(instr));
  }

  uses_register_lod_ |= has_register_lod;
  std::string bias;
  if (attributes.lod_bias != 0.0f) {
    bias = FormatFloat(attributes.lod_bias);
  }
  if (has_register_lod) {
    bias += bias.empty() ? "asfloat(tfetchLOD)" : " + asfloat(tfetchLOD)";
  }

  std::string_view suffix = "Level";
  std::string argument;
  std::string gradients;
  bool samples_before_predicate = false;
  if (attributes.mip_filter == xenos::TextureFilter::kBaseMap) {
    argument = "0.0";
  } else if (has_computed_lod && attributes.use_register_gradients) {
    uses_register_gradients_ = true;
    if (is_cube) {
      reads_fetch = true;
      gradients = std::format(
          "rexGetHostCubeRegisterGradients({}, {}, {}, tfetchGradientH, tfetchGradientV)",
          operands.fetch, operands.coordinate, is_unnormalized);
    } else if (is_unnormalized) {
      gradients = std::format("rexGetHostTexelGradients{}({}, tfetchGradientH, tfetchGradientV)",
                              form.function, operands.fetch);
    } else {
      gradients = "rexMakeGradients(tfetchGradientH, tfetchGradientV)";
    }
  } else if (has_computed_lod && instr.is_predicated && !is_cube) {
    // Every pixel of the quad runs the derivatives, before the predicate of the instruction.
    quad_statement = std::format("rexGradients fetchGradients = rexGetHostGradients(float3({}{}));",
                                 location, form.padding);
    gradients = "fetchGradients";
  } else if (has_computed_lod) {
    samples_before_predicate = instr.is_predicated && GetReadMask(instr.result) != 0;
    suffix = bias.empty() ? "" : "Bias";
    argument = bias;
  } else {
    argument = bias.empty() ? "0.0" : bias;
  }
  if (!gradients.empty()) {
    suffix = "Grad";
    argument =
        bias.empty() ? gradients : std::format("rexScaleHostGradients({}, {})", gradients, bias);
  }

  // A 3D instruction reads a stacked or a 3D texture, which the fetch constant holds.
  std::string fetch_argument;
  if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
    reads_fetch = true;
    fetch_argument = std::format(", {}", operands.fetch);
  }
  std::string call = std::format("tfetch{}{}{}({}, {}{}, {}{}{})", form.function,
                                 GetSetFilter(instr), suffix, operands.resource, operands.sampler,
                                 fetch_argument, location, argument.empty() ? "" : ", ", argument);
  if (is_value_slot) {
    call = WrapTextureValue(std::move(call), instr.operands[1].storage_index);
  }
  if (samples_before_predicate) {
    quad_statement = std::format("float4 fetchSample = {};", call);
    return "fetchSample";
  }
  return call;
}

std::string HLSLShaderTranslator::GetFetchArguments(
    const ParsedTextureFetchInstruction& instr, const std::string& fetch,
    const std::string& coordinate, bool is_unnormalized, const std::string& offset,
    bool has_computed_lod, const std::string& gradients, bool has_register_lod) {
  const auto& attributes = instr.attributes;
  std::string volume_filters;
  if (instr.dimension == xenos::FetchOpDimension::k3DOrStacked) {
    volume_filters = std::format(", uint2({}u, {}u)", static_cast<u32>(attributes.vol_mag_filter),
                                 static_cast<u32>(attributes.vol_min_filter));
  }
  uses_register_lod_ |= has_register_lod;
  // The LOD bias is in 16ths of a level.
  return std::format("{}, {}, {}, {}, uint4({}u, {}u, {}u, {}u){}, {}, {}, {}, {}, {}u", fetch,
                     coordinate, is_unnormalized, offset, static_cast<u32>(attributes.mag_filter),
                     static_cast<u32>(attributes.min_filter),
                     static_cast<u32>(attributes.mip_filter),
                     static_cast<u32>(attributes.aniso_filter), volume_filters, has_computed_lod,
                     gradients, has_register_lod, has_register_lod ? "tfetchLOD" : "0u",
                     GetInstructionField(attributes.lod_bias, 16.0f));
}

bool HLSLShaderTranslator::IsClassFetch(const ParsedTextureFetchInstruction& instr) {
  return instr.opcode == xenos::ucode::FetchOpcode::kTextureFetch &&
         instr.dimension == xenos::FetchOpDimension::k2D;
}

TextureFetchForm HLSLShaderTranslator::GetClassFetchForm(
    const ParsedTextureFetchInstruction& instr) {
  const auto& attributes = instr.attributes;
  TextureFetchForm form;
  form.is_unnormalized = attributes.unnormalized_coordinates;
  form.has_offset = attributes.offset_x != 0.0f || attributes.offset_y != 0.0f;
  form.filters = {static_cast<u32>(attributes.mag_filter), static_cast<u32>(attributes.min_filter),
                  static_cast<u32>(attributes.mip_filter),
                  static_cast<u32>(attributes.aniso_filter)};
  form.has_computed_lod = attributes.use_computed_lod;
  form.has_register_lod = attributes.use_register_lod;
  form.lod_bias = GetInstructionField(attributes.lod_bias, 16.0f);
  return form;
}

bool HLSLShaderTranslator::AppliesToSlot(std::span<const u64> shaders, std::span<const u32> slots,
                                         u32 slot) const {
  return (shaders.empty() || std::ranges::find(shaders, hash_) != shaders.end()) &&
         (slots.empty() || std::ranges::find(slots, slot) != slots.end());
}

bool HLSLShaderTranslator::IsExactSlot(u32 slot) const {
  return layout_.accuracy.textures == xenos::Accuracy::kExact ||
         std::ranges::any_of(layout_.exact_texture_rules, [&](const xenos::ExactTextureRule& rule) {
           return AppliesToSlot(rule.shaders, rule.slots, slot);
         });
}

void HLSLShaderTranslator::CountExactInstruction(u32 slot) {
  for (size_t i = 0; i < layout_.exact_texture_rules.size(); ++i) {
    const xenos::ExactTextureRule& rule = layout_.exact_texture_rules[i];
    if (AppliesToSlot(rule.shaders, rule.slots, slot)) {
      ++report_.exact_texture[i];
    }
  }
}

bool HLSLShaderTranslator::IsFetchConstantSlot(u32 slot) const {
  return weights_slots_.contains(slot) ||
         std::ranges::any_of(layout_.fetch_constant_texture_rules,
                             [&](const xenos::FetchConstantTextureRule& rule) {
                               return AppliesToSlot(rule.shaders, rule.slots, slot);
                             });
}

void HLSLShaderTranslator::CountFetchConstantInstruction(u32 slot) {
  for (size_t i = 0; i < layout_.fetch_constant_texture_rules.size(); ++i) {
    const xenos::FetchConstantTextureRule& rule = layout_.fetch_constant_texture_rules[i];
    if (AppliesToSlot(rule.shaders, rule.slots, slot)) {
      ++report_.fetch_constant_texture[i];
    }
  }
}

bool HLSLShaderTranslator::IsValueSlot(u32 slot) const {
  return std::ranges::any_of(layout_.value_texture_rules, [&](const xenos::ValueTextureRule& rule) {
    return AppliesToSlot(rule.shaders, rule.slots, slot);
  });
}

void HLSLShaderTranslator::CountValueInstruction(u32 slot) {
  for (size_t i = 0; i < layout_.value_texture_rules.size(); ++i) {
    const xenos::ValueTextureRule& rule = layout_.value_texture_rules[i];
    if (AppliesToSlot(rule.shaders, rule.slots, slot)) {
      ++report_.value_texture[i];
    }
  }
}

void HLSLShaderTranslator::SelectWeightsSlots() {
  for (const Shader::TextureBinding& binding : GetCurrentShader().GetTextureBindings()) {
    if (binding.fetch_instr.opcode == xenos::ucode::FetchOpcode::kGetTextureWeights) {
      weights_slots_.insert(binding.fetch_constant);
    }
  }
}

void HLSLShaderTranslator::SelectTextureClasses() {
  if (layout_.texture_classes.empty()) {
    return;
  }
  has_predicated_flow_ = HasPredicatedFlow();
  std::map<u32, std::set<u32>> classes;
  for (const Shader::TextureBinding& binding : GetCurrentShader().GetTextureBindings()) {
    if (!IsClassFetch(binding.fetch_instr)) {
      continue;
    }
    const TextureFetchForm form = GetClassFetchForm(binding.fetch_instr);
    for (u32 i = 0; i < layout_.texture_classes.size(); ++i) {
      const xenos::TextureClassRule& texture_class = layout_.texture_classes[i];
      if (IsExactSlot(binding.fetch_constant) &&
          AppliesToSlot(texture_class.shaders, texture_class.slots, binding.fetch_constant) &&
          HasTextureClassFunction(texture_class.words, form)) {
        classes[binding.fetch_constant].insert(i);
      }
    }
  }
  for (const auto& [slot, indexes] : classes) {
    std::vector<u32>& selected = slot_classes_[slot];
    selected.assign(indexes.begin(), indexes.end());
    selected.resize(std::min<size_t>(selected.size(), layout_.texture_class_limit));
  }
}

bool HLSLShaderTranslator::HasPredicatedFlow() const {
  using xenos::ucode::ControlFlowOpcode;
  const Shader& shader = GetCurrentShader();
  for (u32 pair = 0; pair < shader.GetCFPairIndexBound(); ++pair) {
    std::array<xenos::ucode::ControlFlowInstruction, 2> instructions;
    xenos::ucode::UnpackControlFlowInstructions(shader.GetUcodeData().data() + size_t{pair} * 3,
                                                instructions.data());
    for (const xenos::ucode::ControlFlowInstruction& instruction : instructions) {
      switch (instruction.GetOpcode()) {
        case ControlFlowOpcode::kCondExecPredEnd:
          return true;
        case ControlFlowOpcode::kLoopEnd:
          if (instruction.loop_end.IsPredicatedBreak()) {
            return true;
          }
          break;
        case ControlFlowOpcode::kCondJmp:
          if (!instruction.cond_jmp.IsUnconditional() && instruction.cond_jmp.IsPredicated()) {
            return true;
          }
          break;
        default:
          break;
      }
    }
  }
  return false;
}

u32 HLSLShaderTranslator::GetReadMask(const InstructionResult& result) const {
  const u32 live_mask = GetLiveMask(result);
  u32 mask = 0;
  for (u32 i = 0; i < 4; ++i) {
    if ((live_mask & (1u << i)) && result.components[i] <= SwizzleSource::kW) {
      mask |= 1u << static_cast<u32>(result.components[i]);
    }
  }
  return mask;
}

std::vector<u32> HLSLShaderTranslator::CountClassFetch(const ParsedTextureFetchInstruction& instr,
                                                       u32 slot) {
  std::vector<u32> places;
  if (layout_.texture_classes.empty() || !IsClassFetch(instr) || !IsExactSlot(slot)) {
    return places;
  }
  const TextureFetchForm form = GetClassFetchForm(instr);
  const std::vector<u32>& selected = slot_classes_[slot];
  for (u32 i = 0; i < layout_.texture_classes.size(); ++i) {
    const xenos::TextureClassRule& texture_class = layout_.texture_classes[i];
    if (!AppliesToSlot(texture_class.shaders, texture_class.slots, slot)) {
      continue;
    }
    if (!HasTextureClassFunction(texture_class.words, form)) {
      ++report_.texture_class_without_function[i];
      continue;
    }
    const auto found = std::ranges::find(selected, i);
    if (found == selected.end()) {
      ++report_.texture_class_over_limit[i];
      continue;
    }
    ++report_.texture_class[i];
    places.push_back(static_cast<u32>(found - selected.begin()));
  }
  return places;
}

u32 HLSLShaderTranslator::AddClassFunction(const TextureClassFunction& function) {
  const auto found = std::ranges::find(class_functions_, function);
  const u32 index = static_cast<u32>(found - class_functions_.begin());
  if (found == class_functions_.end()) {
    class_functions_.push_back(function);
  }
  return index;
}

std::string HLSLShaderTranslator::GetClassTestName(u32 slot, u32 place) {
  return std::format("slot{}Class{}", slot, place);
}

std::string HLSLShaderTranslator::GetClassWordName(u32 slot, size_t word) {
  return std::format("slot{}Word{}", slot, word);
}

std::string HLSLShaderTranslator::GetClassTextureName(u32 slot) {
  return std::format("slot{}Texture", slot);
}

std::string HLSLShaderTranslator::GetClassTest(u32 slot, u32 place) const {
  const std::array<u32, 6>& words = layout_.texture_classes[slot_classes_.at(slot)[place]].words;
  std::string test;
  for (size_t word = 0; word < words.size(); ++word) {
    if (fetch::kTextureClassMasks[word] != 0) {
      test +=
          std::format("{}({} & 0x{:08X}u) == 0x{:08X}u", test.empty() ? "" : " && ",
                      GetClassWordName(slot, word), fetch::kTextureClassMasks[word], words[word]);
    }
  }
  return std::format("bool {} = {};", GetClassTestName(slot, place), test);
}

void HLSLShaderTranslator::EmitClassFetch(const ParsedTextureFetchInstruction& instr,
                                          const ClassFetch& fetch, std::span<const u32> classes) {
  const auto& attributes = instr.attributes;
  TextureFetchForm form = GetClassFetchForm(instr);
  // The pixels of a quad share a derivative only where all of them run it.
  const bool uses_quad = !fetch.quad_gradients.empty() && !instr.is_predicated &&
                         !exec_is_predicated_ && !has_predicated_flow_;
  form.has_register_gradients = form.has_computed_lod && !uses_quad;
  form.result_mask = GetReadMask(instr.result);

  Line("{");
  ++indent_;
  std::string gradients = "0u, 0u, 0u, 0u";
  if (form.has_register_gradients) {
    Line(fetch.quad_gradients.empty()
             ? std::format("rexGradients fetchGradients = {};", fetch.gradients)
             : fetch.quad_gradients);
    gradients =
        "fetchGradients.horizontal.x, fetchGradients.horizontal.y, fetchGradients.vertical.x, "
        "fetchGradients.vertical.y";
  }
  const std::string_view pixel = uses_quad ? "iPos.x, iPos.y" : "0.0, 0.0";
  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  Line(std::format("uint2 fetchCoord = asuint({});", fetch.coordinate));
  Line("uint fetchX, fetchY, fetchZ, fetchW;");
  const std::string_view register_lod = form.has_register_lod ? "tfetchLOD" : "0u";

  class_resources_[fetch.slot] = fetch.resource;
  const std::string resource = GetClassTextureName(fetch.slot);
  std::string class_number;
  for (const u32 place : classes) {
    class_tests_.insert({fetch.slot, place});
    const u32 function = AddClassFunction(
        {layout_.texture_classes[slot_classes_.at(fetch.slot)[place]].words, form});
    class_number += std::format("{} ? {}u : ", GetClassTestName(fetch.slot, place), function + 1);
  }
  std::string words;
  for (size_t word = 0; word < fetch::kTextureClassMasks.size(); ++word) {
    words += GetClassWordName(fetch.slot, word) + ", ";
  }
  Line(std::format(
      "rexFetchByClass({}0u, {}, {}fetchCoord.x, fetchCoord.y, {}u, {}u, {}u, {}u, {}u, {}u, {}u, "
      "{}u, {}u, {}, {}, {}u, {}, {}u, fetchX, fetchY, fetchZ, fetchW);",
      class_number, resource, words, static_cast<u32>(form.is_unnormalized),
      GetInstructionField(attributes.offset_x, 2.0f),
      GetInstructionField(attributes.offset_y, 2.0f), form.filters[0], form.filters[1],
      form.filters[2], form.filters[3], static_cast<u32>(form.has_computed_lod),
      static_cast<u32>(uses_quad), pixel, gradients, static_cast<u32>(form.has_register_lod),
      register_lod, form.lod_bias));
  StoreResult(instr.result, "asfloat(uint4(fetchX, fetchY, fetchZ, fetchW))");
  EndInstructionPredicate(instr.is_predicated);
  CloseBlock();
}

void HLSLShaderTranslator::EmitTextureGradients(const ParsedTextureFetchInstruction& instr) {
  if (!is_pixel_) {
    Refuse("getGradients in a vertex shader");
    return;
  }
  if (layout_.trim_output && !GetLiveMask(instr.result)) {
    return;
  }
  uses_texture_functions_ = true;
  // Every pixel of the quad runs the derivatives, whatever its predicate is.
  Line("{");
  ++indent_;
  Line(std::format("float4 fetchGradients = getGradients({}, iPos.xy, {});",
                   GetOperand(instr.operands[0], 2),
                   instr.dimension == xenos::FetchOpDimension::kCube));
  BeginInstructionPredicate(instr.is_predicated, instr.predicate_condition);
  StoreResult(instr.result, "fetchGradients");
  EndInstructionPredicate(instr.is_predicated);
  CloseBlock();
  if (instr.result.storage_target == InstructionStorageTarget::kRegister) {
    ForgetCompareTaps(instr.result.storage_index, instr.result.GetUsedWriteMask());
  }
}

std::string HLSLShaderTranslator::GetCompareCenter(const CompareTap& tap) const {
  std::string sum;
  u32 count = 0;
  for (const CompareTap& other : compare_kernel_) {
    if (other.texture != tap.texture ||
        (other.condition.is_bool && !(other.condition == exec_condition_))) {
      continue;
    }
    sum += std::format("{}compareUV{}[{}]", count ? " + " : "", other.rule, other.index);
    ++count;
  }
  return std::format("(({}) / {}.0)", sum, count);
}

bool HLSLShaderTranslator::TryEmitCompareFetch(const ParsedALUInstruction& instr) {
  if (compare_taps_.empty()) {
    return false;
  }
  const InstructionResult& result = instr.vector_and_constant_result;
  const InstructionOperand& tap_operand = instr.vector_operands[0];
  const InstructionOperand& ref_operand = instr.vector_operands[1];
  const auto is_plain_register = [](const InstructionOperand& operand) {
    return operand.storage_source == InstructionStorageSource::kRegister &&
           operand.storage_addressing_mode == InstructionStorageAddressingMode::kAbsolute &&
           !operand.is_negated && !operand.is_absolute_value;
  };
  if (result.storage_target != InstructionStorageTarget::kRegister ||
      result.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
      !is_plain_register(tap_operand) || result.storage_index == tap_operand.storage_index) {
    return false;
  }
  if (ref_operand.storage_source == InstructionStorageSource::kRegister &&
      (ref_operand.storage_addressing_mode != InstructionStorageAddressingMode::kAbsolute ||
       result.storage_index == ref_operand.storage_index)) {
    return false;
  }

  // The compare is per component, so the components of the result that something reads decide
  // which components of the operands it needs.
  const u32 mask = layout_.trim_output ? GetLiveMask(result) : result.GetUsedWriteMask();
  u32 required = 0;
  for (u32 i = 0; i < 4; ++i) {
    if ((mask & (1u << i)) && result.components[i] >= SwizzleSource::kX &&
        result.components[i] <= SwizzleSource::kW) {
      required |=
          1u << (static_cast<u32>(result.components[i]) - static_cast<u32>(SwizzleSource::kX));
    }
  }
  if (!required) {
    return false;
  }
  std::array<const CompareTap*, 4> taps = {};
  u32 rule_index = 0;
  bool first = true;
  for (u32 c = 0; c < 4; ++c) {
    if (!(required & (1u << c))) {
      continue;
    }
    const SwizzleSource source = tap_operand.GetComponent(c);
    if (static_cast<u32>(source) > 3) {
      return false;
    }
    const auto found = compare_taps_.find(tap_operand.storage_index * 4 + static_cast<u32>(source));
    if (found == compare_taps_.end() || (!first && found->second.rule != rule_index)) {
      return false;
    }
    // A tap fetched under a bool constant test holds only in blocks under the same test.
    if (found->second.condition.is_bool && !(found->second.condition == exec_condition_)) {
      return false;
    }
    first = false;
    rule_index = found->second.rule;
    taps[c] = &found->second;
  }

  const xenos::CompareFetchRule& rule = layout_.compare_fetch[rule_index];
  std::string components[4];
  for (u32 c = 0; c < 4; ++c) {
    if (!taps[c]) {
      components[c] = "0.0";
      continue;
    }
    // The tap register stays read, so the fetch that wrote it and its saved coordinate stay.
    (void)GetOperandComponent(tap_operand, c);
    std::string call = ReplaceAll(rule.function, "{texture}", taps[c]->texture);
    call = ReplaceAll(call, "{uv}", std::format("compareUV{}[{}]", rule_index, taps[c]->index));
    call = ReplaceAll(call, "{ref}", GetOperandComponent(ref_operand, c));
    call = ReplaceAll(call, "{center}", GetCompareCenter(*taps[c]));
    components[c] = std::move(call);
    ++report_.compare_fetch[rule_index];
  }
  Line(std::format("v = float4({}, {}, {}, {});", components[0], components[1], components[2],
                   components[3]));
  return true;
}

}  // namespace rex::gpu
