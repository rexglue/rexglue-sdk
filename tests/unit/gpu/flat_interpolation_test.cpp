/**
 * @file        tests/unit/gpu/flat_interpolation_test.cpp
 * @brief       Flat shaded interpolators from SQ_INTERPOLATOR_CNTL through Flat copies.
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
#include <map>
#include <set>
#include <string>
#include <vector>

#include <rex/types.h>

#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::u64;
using rex::gpu::Shader;
using rex::gpu::SPIRVShaderTranslator;
using Modification = SPIRVShaderTranslator::Modification;

/** The interface variables of a translated shader and how main uses them. */
struct Interface {
  /** Location of each input or output variable, by name. */
  std::map<std::string, u32> input_locations;
  std::map<std::string, u32> output_locations;
  /** Located variables with the Flat decoration, by name. */
  std::set<std::string> flat;
  /** Variables read by OpLoad and written by OpStore, by name. */
  std::set<std::string> loaded;
  std::set<std::string> stored;
  /** Offset of each system constant by name, and its member index. */
  std::map<std::string, u32> system_constant_offsets;
  std::map<std::string, u32> system_constant_indices;
  /** Constant member indices of the access chains into the system constants. */
  std::set<u32> system_constant_chains;
};

std::string ReadString(const std::vector<u32>& words, size_t begin) {
  return reinterpret_cast<const char*>(&words[begin]);
}

Interface Scan(const std::vector<u32>& words) {
  std::map<u32, std::string> names;
  std::map<u32, std::map<u32, std::string>> member_names;
  std::map<u32, std::map<u32, u32>> member_offsets;
  std::map<u32, u32> locations;
  std::set<u32> flat;
  std::map<u32, spv::StorageClass> variables;
  std::map<u32, u32> variable_types;
  std::map<u32, u32> pointer_types;
  std::map<u32, u32> constants;
  std::set<u32> loaded, stored;
  std::vector<std::vector<u32>> access_chains;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    const u32 length = words[i] >> 16;
    switch (op) {
      case spv::OpName:
        names[words[i + 1]] = ReadString(words, i + 2);
        break;
      case spv::OpMemberName:
        member_names[words[i + 1]][words[i + 2]] = ReadString(words, i + 3);
        break;
      case spv::OpMemberDecorate:
        if (words[i + 3] == spv::DecorationOffset) {
          member_offsets[words[i + 1]][words[i + 2]] = words[i + 4];
        }
        break;
      case spv::OpDecorate:
        if (length >= 4 && words[i + 2] == spv::DecorationLocation) {
          locations[words[i + 1]] = words[i + 3];
        } else if (words[i + 2] == spv::DecorationFlat) {
          flat.insert(words[i + 1]);
        }
        break;
      case spv::OpTypePointer:
        pointer_types[words[i + 1]] = words[i + 3];
        break;
      case spv::OpConstant:
        constants[words[i + 2]] = words[i + 3];
        break;
      case spv::OpVariable:
        variables[words[i + 2]] = static_cast<spv::StorageClass>(words[i + 3]);
        variable_types[words[i + 2]] = words[i + 1];
        break;
      case spv::OpLoad:
        loaded.insert(words[i + 3]);
        break;
      case spv::OpStore:
        stored.insert(words[i + 1]);
        break;
      case spv::OpAccessChain:
        access_chains.emplace_back(words.begin() + static_cast<std::ptrdiff_t>(i + 3),
                                   words.begin() + static_cast<std::ptrdiff_t>(i + length));
        break;
      default:
        break;
    }
  }
  Interface result;
  u32 system_constants = 0;
  for (const auto& [variable, storage_class] : variables) {
    const std::string& name = names[variable];
    const u32 struct_type = pointer_types[variable_types[variable]];
    if (storage_class == spv::StorageClassUniform && names[struct_type] == "XeSystemConstants") {
      system_constants = variable;
      for (const auto& [member, member_name] : member_names[struct_type]) {
        result.system_constant_offsets[member_name] = member_offsets[struct_type][member];
        result.system_constant_indices[member_name] = member;
      }
    }
    const auto location = locations.find(variable);
    if (location == locations.end()) {
      continue;
    }
    if (storage_class == spv::StorageClassInput) {
      result.input_locations[name] = location->second;
    } else if (storage_class == spv::StorageClassOutput) {
      result.output_locations[name] = location->second;
    }
    if (flat.contains(variable)) {
      result.flat.insert(name);
    }
    if (loaded.contains(variable)) {
      result.loaded.insert(name);
    }
    if (stored.contains(variable)) {
      result.stored.insert(name);
    }
  }
  for (const std::vector<u32>& chain : access_chains) {
    if (chain.size() >= 2 && chain[0] == system_constants) {
      result.system_constant_chains.insert(constants[chain[1]]);
    }
  }
  return result;
}

/** A pixel shader with interpolators 0 to 2, 1 centroid, for host render targets or the FSI. */
std::vector<u32> TranslatePixel(bool interpolators_flat, bool fsi = false,
                                bool param_gen_point = false, bool precise = false) {
  rex::test::SPIRVTranslateOptions options;
  options.fsi = fsi;
  options.edit_modification = [&](Modification& modification) {
    modification.pixel.interpolator_mask = 0b111;
    modification.pixel.interpolators_centroid = 0b010;
    modification.pixel.precise_interpolation = precise;
    if (param_gen_point) {
      modification.pixel.param_gen_enable = 1;
      modification.pixel.param_gen_interpolator = 3;
      modification.pixel.param_gen_point = 1;
    }
    modification.pixel.interpolators_flat = interpolators_flat;
  };
  return rex::test::TranslateSPIRV(rex::test::BuildPixelUcode(1, 8), options);
}

/** A vertex shader writing interpolators 0 to 2. */
std::vector<u32> TranslateVertex(
    bool flat_interpolator_copies,
    Shader::HostVertexShaderType host_vertex_shader_type = Shader::HostVertexShaderType::kVertex,
    bool output_point_parameters = false) {
  rex::test::SPIRVTranslateOptions options;
  options.type = rex::xenos::ShaderType::kVertex;
  options.edit_modification = [&](Modification& modification) {
    modification.vertex.host_vertex_shader_type = host_vertex_shader_type;
    modification.vertex.interpolator_mask = 0b111;
    modification.vertex.output_point_parameters = output_point_parameters;
    modification.vertex.flat_interpolator_copies = flat_interpolator_copies;
  };
  return rex::test::TranslateSPIRV(rex::test::BuildVertexUcode(4, 3), options);
}

// NOLINTNEXTLINE(bugprone-throwing-static-initialization): test data
const std::map<std::string, u32> kInputs = {
    {"xe_in_interpolator_0", 0}, {"xe_in_interpolator_1", 1}, {"xe_in_interpolator_2", 2}};
// NOLINTNEXTLINE(bugprone-throwing-static-initialization): test data
const std::map<std::string, u32> kInputsWithFlat = {
    {"xe_in_interpolator_0", 0},      {"xe_in_interpolator_1", 1},
    {"xe_in_interpolator_2", 2},      {"xe_in_interpolator_flat_0", 3},
    {"xe_in_interpolator_flat_1", 4}, {"xe_in_interpolator_flat_2", 5}};
// NOLINTNEXTLINE(bugprone-throwing-static-initialization): test data
const std::set<std::string> kFlatInputs = {"xe_in_interpolator_flat_0", "xe_in_interpolator_flat_1",
                                           "xe_in_interpolator_flat_2"};
// NOLINTNEXTLINE(bugprone-throwing-static-initialization): test data
const std::set<std::string> kFlatOutputs = {
    "xe_out_interpolator_flat_0", "xe_out_interpolator_flat_1", "xe_out_interpolator_flat_2"};

}  // namespace

REX_TEST_CASE("Flat interpolator modification bits take free bits",
              "[gpu][vulkan][flat_interpolation]") {
  Modification pixel;
  pixel.pixel.interpolators_flat = 1;
  // The bit before precise_interpolation, which no other host render target field uses.
  CHECK(pixel.value == u64{1} << 62);
  CHECK(pixel.pixel.precise_interpolation == 0);
  CHECK(pixel.pixel.premultiply_source_alpha_fixed16_scaled == 0);

  Modification vertex;
  vertex.vertex.flat_interpolator_copies = 1;
  CHECK(vertex.value == u64{1} << 44);
}

REX_TEST_CASE("Pixel shaders read a Flat copy of every interpolator after the others",
              "[gpu][vulkan][flat_interpolation]") {
  const Interface interface = Scan(TranslatePixel(true));
  CHECK(interface.input_locations == kInputsWithFlat);
  CHECK(interface.flat == kFlatInputs);
  for (const std::string& name : kFlatInputs) {
    CAPTURE(name);
    CHECK(interface.loaded.contains(name));
  }
  // The mask of the flat interpolators is a system constant.
  REQUIRE(interface.system_constant_offsets.contains("interpolators_flat"));
  CHECK(interface.system_constant_offsets.at("interpolators_flat") ==
        offsetof(SPIRVShaderTranslator::SystemConstants, interpolators_flat));
  CHECK(interface.system_constant_chains.contains(
      interface.system_constant_indices.at("interpolators_flat")));
}

REX_TEST_CASE("Flat interpolator copies follow the point coordinates",
              "[gpu][vulkan][flat_interpolation]") {
  const Interface interface = Scan(TranslatePixel(true, false, true));
  CHECK(interface.input_locations.at("xe_in_interpolator_2") == 2);
  CHECK(interface.input_locations.at("xe_in_point_coordinates") == 3);
  CHECK(interface.input_locations.at("xe_in_interpolator_flat_0") == 4);
  CHECK(interface.input_locations.at("xe_in_interpolator_flat_1") == 5);
  CHECK(interface.input_locations.at("xe_in_interpolator_flat_2") == 6);
  CHECK(interface.flat == kFlatInputs);
}

REX_TEST_CASE("Flat interpolator copies coexist with barycentric interpolation",
              "[gpu][vulkan][flat_interpolation]") {
  const Interface interface = Scan(TranslatePixel(true, false, false, true));
  CHECK(interface.input_locations == kInputsWithFlat);
  CHECK(interface.flat == kFlatInputs);
}

REX_TEST_CASE("Pixel shaders have no Flat copies without the bit or with the interlock",
              "[gpu][vulkan][flat_interpolation]") {
  const Interface plain = Scan(TranslatePixel(false));
  CHECK(plain.input_locations == kInputs);
  CHECK(plain.flat.empty());
  CHECK_FALSE(plain.system_constant_chains.contains(
      plain.system_constant_indices.at("interpolators_flat")));
  // On the interlock the bit belongs to rt2_format.
  const Interface interlock = Scan(TranslatePixel(true, true));
  CHECK(interlock.input_locations == kInputs);
  CHECK(interlock.flat.empty());
}

REX_TEST_CASE("Vertex shaders write a copy of every interpolator after the others",
              "[gpu][vulkan][flat_interpolation]") {
  const Interface interface = Scan(TranslateVertex(true));
  CHECK(interface.output_locations ==
        std::map<std::string, u32>{{"xe_out_interpolator_0", 0},
                                   {"xe_out_interpolator_1", 1},
                                   {"xe_out_interpolator_2", 2},
                                   {"xe_out_interpolator_flat_0", 3},
                                   {"xe_out_interpolator_flat_1", 4},
                                   {"xe_out_interpolator_flat_2", 5}});
  // Interpolation decorations are taken from the pixel shader.
  CHECK(interface.flat.empty());
  for (const std::string& name : kFlatOutputs) {
    CAPTURE(name);
    CHECK(interface.stored.contains(name));
  }

  const Interface plain = Scan(TranslateVertex(false));
  CHECK(plain.output_locations == std::map<std::string, u32>{{"xe_out_interpolator_0", 0},
                                                             {"xe_out_interpolator_1", 1},
                                                             {"xe_out_interpolator_2", 2}});
}

REX_TEST_CASE("Expanded rectangles and points write the flat interpolator copies",
              "[gpu][vulkan][flat_interpolation]") {
  const Interface rectangle =
      Scan(TranslateVertex(true, Shader::HostVertexShaderType::kRectangleListAsTriangleStrip));
  CHECK(rectangle.output_locations.at("xe_out_interpolator_flat_0") == 3);
  CHECK(rectangle.output_locations.at("xe_out_interpolator_flat_2") == 5);
  for (const std::string& name : kFlatOutputs) {
    CAPTURE(name);
    CHECK(rectangle.stored.contains(name));
  }

  // After the point coordinates, as in the pixel shader.
  const Interface point =
      Scan(TranslateVertex(true, Shader::HostVertexShaderType::kPointListAsTriangleStrip, true));
  CHECK(point.output_locations.at("xe_out_point_coordinates") == 3);
  CHECK(point.output_locations.at("xe_out_interpolator_flat_0") == 4);
  CHECK(point.output_locations.at("xe_out_interpolator_flat_2") == 6);
  for (const std::string& name : kFlatOutputs) {
    CAPTURE(name);
    CHECK(point.stored.contains(name));
  }
}
