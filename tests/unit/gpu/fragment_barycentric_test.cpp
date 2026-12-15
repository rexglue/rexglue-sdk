/**
 * @file        tests/unit/gpu/fragment_barycentric_test.cpp
 * @brief       Pixel shader interpolation from per-vertex values with barycentric coordinates.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <rex/types.h>
#include <rex/xenos/register.h>
#include <rex/xenos/state.h>

#include "gpu/xenos/draw_state.h"
#include "gpu/xenos/pipeline/shader/spirv.h"
#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "shader_translate_fixture.h"
#include "ucode_corpus.h"

namespace {

using rex::u32;
using rex::gpu::SPIRVShaderTranslator;
using rex::xenos::PolygonModeEnable;
using rex::xenos::PolygonType;
using rex::xenos::PrimitiveType;
using rex::xenos::RegisterFile;
namespace reg = rex::xenos::reg;

// KHR enumerants, equal to the NV ones.
constexpr u32 kCapabilityFragmentBarycentric = 5284;
constexpr u32 kDecorationPerVertex = 5285;
constexpr u32 kBuiltInBaryCoord = 5286;

struct Draw {
  PrimitiveType type = PrimitiveType::kTriangleList;
  bool tessellation = false;
  bool dual_mode = false;
  PolygonType front = PolygonType::kTriangles;
  PolygonType back = PolygonType::kTriangles;
  bool cull_front = false;
  bool cull_back = false;
};

bool Filled(const Draw& draw, bool fill_mode_non_solid = true,
            bool tessellation_wireframe = false) {
  auto regs = std::make_unique<RegisterFile>();
  reg::VGT_DRAW_INITIATOR initiator{};
  initiator.prim_type = draw.type;
  (*regs)[reg::VGT_DRAW_INITIATOR::kRegisterIndex] = initiator.value;
  reg::VGT_OUTPUT_PATH_CNTL path{};
  path.path_select = draw.tessellation ? rex::xenos::VGTOutputPath::kTessellationEnable
                                       : rex::xenos::VGTOutputPath::kVertexReuse;
  (*regs)[reg::VGT_OUTPUT_PATH_CNTL::kRegisterIndex] = path.value;
  reg::PA_SU_SC_MODE_CNTL mode{};
  mode.poly_mode = draw.dual_mode ? PolygonModeEnable::kDualMode : PolygonModeEnable::kDisabled;
  mode.polymode_front_ptype = draw.front;
  mode.polymode_back_ptype = draw.back;
  mode.cull_front = draw.cull_front;
  mode.cull_back = draw.cull_back;
  (*regs)[reg::PA_SU_SC_MODE_CNTL::kRegisterIndex] = mode.value;
  return rex::gpu::draw_state::IsRasterizedAsFilledTriangles(*regs, fill_mode_non_solid,
                                                             tessellation_wireframe);
}

/** What a translated pixel shader declares for barycentric interpolation. */
struct Interface {
  bool capability = false;
  bool extension = false;
  bool bary_coord = false;
  /** Location of each PerVertexKHR input, with its array length, and of each centroid input. */
  std::map<u32, u32> per_vertex_lengths;
  std::set<u32> centroid_locations;
  std::set<u32> input_locations;
};

Interface Scan(const std::vector<u32>& words) {
  std::map<u32, u32> constants;
  std::map<u32, u32> array_lengths;
  std::map<u32, u32> pointer_types;
  std::map<u32, u32> input_variable_types;
  std::map<u32, u32> locations;
  std::set<u32> per_vertex;
  std::set<u32> centroid;
  Interface result;
  for (size_t i = 5; i < words.size() && (words[i] >> 16); i += words[i] >> 16) {
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFF);
    const u32 length = words[i] >> 16;
    switch (op) {
      case spv::OpCapability:
        result.capability |= words[i + 1] == kCapabilityFragmentBarycentric;
        break;
      case spv::OpExtension:
        result.extension |= std::strcmp(reinterpret_cast<const char*>(&words[i + 1]),
                                        "SPV_KHR_fragment_shader_barycentric") == 0;
        break;
      case spv::OpConstant:
        constants[words[i + 2]] = words[i + 3];
        break;
      case spv::OpTypeArray:
        array_lengths[words[i + 1]] = words[i + 3];
        break;
      case spv::OpTypePointer:
        pointer_types[words[i + 1]] = words[i + 3];
        break;
      case spv::OpVariable:
        if (static_cast<spv::StorageClass>(words[i + 3]) == spv::StorageClassInput) {
          input_variable_types[words[i + 2]] = words[i + 1];
        }
        break;
      case spv::OpDecorate:
        if (length >= 4 && words[i + 2] == spv::DecorationLocation) {
          locations[words[i + 1]] = words[i + 3];
        } else if (length >= 4 && words[i + 2] == spv::DecorationBuiltIn) {
          result.bary_coord |= words[i + 3] == kBuiltInBaryCoord;
        } else if (words[i + 2] == kDecorationPerVertex) {
          per_vertex.insert(words[i + 1]);
        } else if (words[i + 2] == spv::DecorationCentroid) {
          centroid.insert(words[i + 1]);
        }
        break;
      default:
        break;
    }
  }
  for (const auto& [variable, pointer_type] : input_variable_types) {
    const auto location = locations.find(variable);
    if (location == locations.end()) {
      continue;
    }
    result.input_locations.insert(location->second);
    if (per_vertex.contains(variable)) {
      const auto array = array_lengths.find(pointer_types[pointer_type]);
      result.per_vertex_lengths[location->second] =
          array != array_lengths.end() ? constants[array->second] : 0;
    }
    if (centroid.contains(variable)) {
      result.centroid_locations.insert(location->second);
    }
  }
  return result;
}

/** Interpolators 0 to 2 with 2 centroid, translated for host render targets or the interlock. */
std::vector<u32> Translate(bool precise, bool fsi, bool feature = true) {
  rex::test::SPIRVTranslateOptions options;
  options.fsi = fsi;
  SPIRVShaderTranslator::Features features(true);
  features.fragment_shader_barycentric = feature;
  options.features = features;
  options.edit_modification = [precise](SPIRVShaderTranslator::Modification& modification) {
    modification.pixel.interpolator_mask = 0b111;
    modification.pixel.interpolators_centroid = 0b100;
    modification.pixel.precise_interpolation = precise;
  };
  return rex::test::TranslateSPIRV(rex::test::BuildPixelUcode(1, 8), options);
}

}  // namespace

REX_TEST_CASE("Barycentric interpolation is used only for filled host triangles",
              "[gpu][vulkan][barycentric]") {
  for (const PrimitiveType type :
       {PrimitiveType::kTriangleList, PrimitiveType::kTriangleStrip, PrimitiveType::kTriangleFan,
        PrimitiveType::kQuadList, PrimitiveType::kRectangleList, PrimitiveType::kPolygon}) {
    CAPTURE(static_cast<u32>(type));
    CHECK(Filled({.type = type}));
  }
  for (const PrimitiveType type :
       {PrimitiveType::kPointList, PrimitiveType::kLineList, PrimitiveType::kLineStrip,
        PrimitiveType::kLineLoop, PrimitiveType::k2DLineStrip}) {
    CAPTURE(static_cast<u32>(type));
    CHECK_FALSE(Filled({.type = type}));
    CHECK_FALSE(Filled({.type = type}, false));
  }
}

REX_TEST_CASE("Barycentric interpolation follows the polygon mode of the unculled faces",
              "[gpu][vulkan][barycentric]") {
  for (const PolygonType type : {PolygonType::kPoints, PolygonType::kLines}) {
    CAPTURE(static_cast<u32>(type));
    CHECK_FALSE(Filled({.dual_mode = true, .front = type}));
    CHECK_FALSE(Filled({.dual_mode = true, .back = type}));
    // The culled face does not decide the mode.
    CHECK(Filled({.dual_mode = true, .front = type, .cull_front = true}));
    CHECK(Filled({.dual_mode = true, .back = type, .cull_back = true}));
    // Without the dual mode, and when the host fills every polygon.
    CHECK(Filled({.dual_mode = false, .front = type, .back = type}));
    CHECK(Filled({.dual_mode = true, .front = type, .back = type}, false));
    // Rectangles are not polygonal and ignore the polygon mode.
    CHECK(Filled({.type = PrimitiveType::kRectangleList, .dual_mode = true, .front = type}));
  }
  CHECK(Filled({.dual_mode = true}));
}

REX_TEST_CASE("Barycentric interpolation of tessellated draws", "[gpu][vulkan][barycentric]") {
  CHECK(Filled({.type = PrimitiveType::kTrianglePatch, .tessellation = true}));
  CHECK(Filled({.type = PrimitiveType::kQuadPatch, .tessellation = true}));
  CHECK_FALSE(Filled({.type = PrimitiveType::kLinePatch, .tessellation = true}));
  CHECK_FALSE(Filled({.type = PrimitiveType::kTrianglePatch, .tessellation = true}, true, true));
  // The wireframe needs fillModeNonSolid, and applies to tessellated draws only.
  CHECK(Filled({.type = PrimitiveType::kTrianglePatch, .tessellation = true}, false, true));
  CHECK(Filled({}, true, true));
  CHECK_FALSE(Filled({.type = PrimitiveType::kTrianglePatch,
                      .tessellation = true,
                      .dual_mode = true,
                      .front = PolygonType::kLines}));
}

REX_TEST_CASE("The precise interpolation bit is shared by both pixel modifications",
              "[gpu][vulkan][barycentric]") {
  SPIRVShaderTranslator::Modification modification;
  modification.pixel.precise_interpolation = 1;
  // The last bit, so no earlier field moves.
  CHECK(modification.value == rex::u64{1} << 63);
  CHECK(modification.pixel_interlock.precise_interpolation == 1);
  CHECK(modification.pixel_interlock.param_gen_point == 0);
  CHECK(modification.pixel_interlock.depth_stencil_off == 0);
  CHECK(modification.pixel_interlock.rt2_format == 0);
  CHECK(modification.pixel_interlock.rt3_format == 0);
  CHECK(modification.pixel.depth_stencil_mode ==
        SPIRVShaderTranslator::Modification::DepthStencilMode::kNoModifiers);

  SPIRVShaderTranslator::Modification interlock;
  interlock.pixel_interlock.rt2_format = 0xF;
  CHECK(interlock.pixel_interlock.precise_interpolation == 0);
  CHECK(interlock.pixel.precise_interpolation == 0);
  interlock.pixel_interlock.precise_interpolation = 1;
  CHECK(interlock.value == ((rex::u64{1} << 63) | (rex::u64{0xF} << 59)));
}

REX_TEST_CASE("Precise interpolation reads the non-centroid interpolators per vertex",
              "[gpu][vulkan][barycentric]") {
  for (const bool fsi : {false, true}) {
    CAPTURE(fsi);
    const Interface interface = Scan(Translate(true, fsi));
    CHECK(interface.capability);
    CHECK(interface.extension);
    CHECK(interface.bary_coord);
    CHECK(interface.per_vertex_lengths == std::map<u32, u32>{{0, 3}, {1, 3}});
    CHECK(interface.centroid_locations == std::set<u32>{2});
    CHECK(interface.input_locations.contains(0));
    CHECK(interface.input_locations.contains(1));
    CHECK(interface.input_locations.contains(2));
  }
}

REX_TEST_CASE("Pixel shaders are unchanged without precise interpolation or the feature",
              "[gpu][vulkan][barycentric]") {
  for (const bool fsi : {false, true}) {
    CAPTURE(fsi);
    const std::vector<u32> plain = Translate(false, fsi);
    const Interface interface = Scan(plain);
    CHECK_FALSE(interface.capability);
    CHECK_FALSE(interface.extension);
    CHECK_FALSE(interface.bary_coord);
    CHECK(interface.per_vertex_lengths.empty());
    CHECK(interface.centroid_locations == std::set<u32>{2});
    // The bit is ignored without the device feature.
    CHECK(Translate(true, fsi, false) == plain);
    CHECK(Translate(false, fsi, false) == plain);
  }
}
