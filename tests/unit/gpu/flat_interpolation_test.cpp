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

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>

#include "gpu/xenos/draw_state.h"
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
      modification.SetParamGenInterpolator(3);
      modification.pixel.param_gen_point = 1;
    }
    if (fsi) {
      modification.pixel_interlock.interpolators_flat = interpolators_flat;
    } else {
      modification.pixel.interpolators_flat = interpolators_flat;
    }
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

  Modification pixel_interlock;
  pixel_interlock.pixel_interlock.interpolators_flat = 1;
  CHECK(pixel_interlock.value == u64{1} << 44);

  Modification vertex;
  vertex.vertex.flat_interpolator_copies = 1;
  // After guest_pixel_snap, the last vertex field.
  CHECK(vertex.value == u64{1} << 44);
  CHECK(vertex.vertex.guest_pixel_snap == 0);
  vertex.vertex.guest_pixel_snap = 1;
  CHECK(vertex.value == ((u64{1} << 44) | (u64{1} << 43)));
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

REX_TEST_CASE("Pixel shaders have Flat copies only with the bit of their render target path",
              "[gpu][vulkan][flat_interpolation]") {
  const Interface plain = Scan(TranslatePixel(false));
  CHECK(plain.input_locations == kInputs);
  CHECK(plain.flat.empty());
  CHECK_FALSE(plain.system_constant_chains.contains(
      plain.system_constant_indices.at("interpolators_flat")));
  const Interface interlock = Scan(TranslatePixel(true, true));
  CHECK(interlock.input_locations == kInputsWithFlat);
  CHECK(std::ranges::includes(interlock.flat, kFlatInputs));
  const Interface interlock_plain = Scan(TranslatePixel(false, true));
  CHECK(interlock_plain.input_locations == kInputs);
  CHECK_FALSE(interlock_plain.flat.contains("xe_in_interpolator_flat_0"));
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

namespace {

using rex::xenos::PrimitiveType;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;

/** Flat interpolators of a draw of the type with the param_shade bits. */
u32 FlatCopies(u32 interpolator_mask, u32 param_shade, PrimitiveType type,
               const rex::gpu::draw_state::FlatInterpolationHost& host) {
  auto regs = std::make_unique<RegisterFile>();
  reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = type;
  (*regs)[reg::VGT_DRAW_INITIATOR::kRegisterIndex] = initiator.value;
  reg::SQ_INTERPOLATOR_CNTL interpolator_cntl{};
  interpolator_cntl.param_shade = param_shade;
  // The sampling pattern does not decide flat shading.
  interpolator_cntl.sampling_pattern = 0xFFFF;
  (*regs)[reg::SQ_INTERPOLATOR_CNTL::kRegisterIndex] = interpolator_cntl.value;
  return rex::gpu::draw_state::GetFlatInterpolatorCopies(*regs, interpolator_mask, host);
}

/** MoltenVK on Apple GPUs: 124 vertex output and fragment input components. */
constexpr rex::gpu::draw_state::FlatInterpolationHost kHost = {
    .max_output_locations = 31,
    .max_input_locations = 31,
};

}  // namespace

REX_TEST_CASE("Flat interpolators are those read with a clear param_shade bit",
              "[gpu][vulkan][flat_interpolation]") {
  for (const PrimitiveType type :
       {PrimitiveType::kTriangleList, PrimitiveType::kTriangleStrip, PrimitiveType::kTriangleFan,
        PrimitiveType::kLineList, PrimitiveType::kLineStrip, PrimitiveType::kLineLoop,
        PrimitiveType::kQuadList, PrimitiveType::kRectangleList}) {
    CAPTURE(static_cast<u32>(type));
    CHECK(FlatCopies(0b1011, 0xFFFF, type, kHost) == 0);
    CHECK(FlatCopies(0b1011, 0xFFFE, type, kHost) == 0b0001);
    CHECK(FlatCopies(0b1011, 0xFFF0, type, kHost) == 0b1011);
    // Interpolators the pixel shader does not read stay out.
    CHECK(FlatCopies(0b1011, 0x0000, type, kHost) == 0b1011);
    CHECK(FlatCopies(0b0000, 0x0000, type, kHost) == 0);
  }
}

REX_TEST_CASE("Points keep flat interpolators interpolated", "[gpu][vulkan][flat_interpolation]") {
  // Every corner of a point sprite has the same interpolators.
  CHECK(FlatCopies(0b1, 0, PrimitiveType::kPointList, kHost) == 0);
}

REX_TEST_CASE("Flat interpolator copies must fit in the host interpolator locations",
              "[gpu][vulkan][flat_interpolation]") {
  // 15 interpolators and their copies fit in 30 locations, 16 do not fit in 31.
  CHECK(FlatCopies(0x7FFF, 0xFFFE, PrimitiveType::kTriangleList, kHost) == 0b1);
  CHECK(FlatCopies(0xFFFF, 0xFFFE, PrimitiveType::kTriangleList, kHost) == 0);
  // The Vulkan minimum of 64 components holds 8 interpolators with their copies.
  rex::gpu::draw_state::FlatInterpolationHost minimum = kHost;
  minimum.max_output_locations = 16;
  minimum.max_input_locations = 16;
  CHECK(FlatCopies(0x00FF, 0, PrimitiveType::kTriangleList, minimum) == 0x00FF);
  CHECK(FlatCopies(0x01FF, 0, PrimitiveType::kTriangleList, minimum) == 0);
  // Either stage limits.
  rex::gpu::draw_state::FlatInterpolationHost output = kHost;
  output.max_output_locations = 15;
  CHECK(FlatCopies(0xFF, 0, PrimitiveType::kTriangleList, output) == 0);
  rex::gpu::draw_state::FlatInterpolationHost input = kHost;
  input.max_input_locations = 15;
  CHECK(FlatCopies(0xFF, 0, PrimitiveType::kTriangleList, input) == 0);
}

namespace {

bool ProvokingVertexLast(bool provoking_vtx_last, bool interpolators_flat, bool host_last,
                         PrimitiveType type = PrimitiveType::kTriangleList,
                         bool geometry_shader = false) {
  auto regs = std::make_unique<RegisterFile>();
  reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = type;
  (*regs)[reg::VGT_DRAW_INITIATOR::kRegisterIndex] = initiator.value;
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.provoking_vtx_last = provoking_vtx_last;
  (*regs)[reg::PA_SU_SC_MODE_CNTL::kRegisterIndex] = mode.value;
  return rex::gpu::draw_state::IsHostProvokingVertexLast(*regs, interpolators_flat, geometry_shader,
                                                         host_last);
}

}  // namespace

REX_TEST_CASE("The host takes the last vertex for flat interpolators with provoking_vtx_last",
              "[gpu][vulkan][flat_interpolation]") {
  for (const PrimitiveType type :
       {PrimitiveType::kTriangleList, PrimitiveType::kTriangleStrip, PrimitiveType::kLineList,
        PrimitiveType::kLineStrip, PrimitiveType::kLineLoop}) {
    CAPTURE(static_cast<u32>(type));
    CHECK(ProvokingVertexLast(true, true, true, type));
  }
  // The first vertex, as Direct3D, without the register bit.
  CHECK_FALSE(ProvokingVertexLast(false, true, true));
  // Only draws with flat interpolator copies change the pipeline.
  CHECK_FALSE(ProvokingVertexLast(true, false, true));
  // Hosts without VK_EXT_provoking_vertex per pipeline keep the first vertex.
  CHECK_FALSE(ProvokingVertexLast(true, true, false));
  // Triangle lists from fans, polygons and quads already have it first, and rectangles expanded in
  // the vertex shader copy their first guest vertex to every corner.
  for (const PrimitiveType type :
       {PrimitiveType::kTriangleFan, PrimitiveType::kPolygon, PrimitiveType::kQuadList,
        PrimitiveType::kQuadStrip, PrimitiveType::kRectangleList}) {
    CAPTURE(static_cast<u32>(type));
    CHECK_FALSE(ProvokingVertexLast(true, true, true, type));
  }
  // Geometry shaders take it without VK_EXT_provoking_vertex, and split quads by it.
  for (const PrimitiveType type : {PrimitiveType::kTriangleList, PrimitiveType::kLineStrip,
                                   PrimitiveType::kQuadList, PrimitiveType::kRectangleList}) {
    CAPTURE(static_cast<u32>(type));
    CHECK(ProvokingVertexLast(true, true, false, type, true));
    CHECK(ProvokingVertexLast(true, false, false, type, true) ==
          (type == PrimitiveType::kQuadList));
    CHECK_FALSE(ProvokingVertexLast(false, true, false, type, true));
  }
}
