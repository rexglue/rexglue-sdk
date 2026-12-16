/**
 * @file        tests/unit/gpu/builtin_geometry_shader_test.cpp
 * @brief       SPIR-V of the Vulkan built-in primitive expansion geometry shaders.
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
#include <string>
#include <utility>
#include <vector>

#include <SPIRV/GLSL.std.450.h>
#include <SPIRV/spirv.hpp>

#include <rex/types.h>

#include "gpu/xenos/pipeline/shader/spirv_translator.h"
#include "gpu/xenos/vulkan/builtin_geometry_shader.h"

using rex::u32;
using rex::gpu::SPIRVShaderTranslator;
using rex::gpu::vulkan::BuildGeometryShader;
using rex::gpu::vulkan::GeometryShaderKey;
using rex::gpu::vulkan::PipelineGeometryShader;

namespace {

/** Execution mode operands of the module, each mode followed by its literals. */
std::vector<u32> GetExecutionModes(const std::vector<unsigned int>& words) {
  std::vector<u32> modes;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    if ((words[i] & 0xFFFFu) == spv::OpExecutionMode) {
      for (u32 j = 2; j < word_count; ++j) {
        modes.push_back(words[i + j]);
      }
    }
    i += word_count;
  }
  return modes;
}

/** The execution model of the only entry point, or UINT32_MAX. */
u32 GetExecutionModel(const std::vector<unsigned int>& words) {
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    if ((words[i] & 0xFFFFu) == spv::OpEntryPoint) {
      return words[i + 1];
    }
    i += word_count;
  }
  return UINT32_MAX;
}

bool Contains(const std::vector<u32>& values, u32 value) {
  for (u32 v : values) {
    if (v == value) {
      return true;
    }
  }
  return false;
}

/** Count of an opcode in the module. */
u32 CountOpcode(const std::vector<unsigned int>& words, spv::Op opcode) {
  u32 count = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    count += (words[i] & 0xFFFFu) == u32(opcode);
    i += word_count;
  }
  return count;
}

/** Count of a GLSL.std.450 instruction in the module. */
u32 CountGLSLStd450(const std::vector<unsigned int>& words, u32 instruction) {
  u32 count = 0;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    count +=
        (words[i] & 0xFFFFu) == spv::OpExtInst && word_count >= 5 && words[i + 4] == instruction;
    i += word_count;
  }
  return count;
}

/** The Offset decorations of the members of the struct named XeSystemConstants, by member name. */
std::vector<std::pair<std::string, u32>> GetSystemConstantOffsets(
    const std::vector<unsigned int>& words) {
  u32 struct_id = 0;
  std::vector<std::pair<u32, std::string>> member_names;
  std::vector<std::pair<u32, u32>> member_offsets;
  auto read_string = [&](size_t first, size_t end) {
    std::string string;
    for (size_t i = first; i < end; ++i) {
      for (u32 j = 0; j < 4; ++j) {
        char c = char((words[i] >> (8 * j)) & 0xFF);
        if (!c) {
          return string;
        }
        string.push_back(c);
      }
    }
    return string;
  };
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    const u32 opcode = words[i] & 0xFFFFu;
    if (opcode == spv::OpName && read_string(i + 2, i + word_count) == "XeSystemConstants") {
      struct_id = words[i + 1];
    }
    i += word_count;
  }
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    const u32 opcode = words[i] & 0xFFFFu;
    if (opcode == spv::OpMemberName && words[i + 1] == struct_id) {
      member_names.emplace_back(words[i + 2], read_string(i + 3, i + word_count));
    } else if (opcode == spv::OpMemberDecorate && words[i + 1] == struct_id &&
               words[i + 3] == spv::DecorationOffset) {
      member_offsets.emplace_back(words[i + 2], words[i + 4]);
    }
    i += word_count;
  }
  std::vector<std::pair<std::string, u32>> offsets;
  for (const auto& [member, name] : member_names) {
    for (const auto& [offset_member, offset] : member_offsets) {
      if (offset_member == member) {
        offsets.emplace_back(name, offset);
      }
    }
  }
  return offsets;
}

/** Storage classes of the variables in the interface of the only entry point. */
std::vector<u32> GetInterfaceStorageClasses(const std::vector<unsigned int>& words) {
  std::vector<u32> interface_ids;
  std::vector<std::pair<u32, u32>> variables;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    const u32 opcode = words[i] & 0xFFFFu;
    if (opcode == spv::OpEntryPoint) {
      // The name is null-terminated, padded to whole words.
      size_t operand = i + 3;
      while (operand < i + word_count && (words[operand] >> 24)) {
        ++operand;
      }
      for (++operand; operand < i + word_count; ++operand) {
        interface_ids.push_back(words[operand]);
      }
    } else if (opcode == spv::OpVariable) {
      variables.emplace_back(words[i + 2], words[i + 3]);
    }
    i += word_count;
  }
  std::vector<u32> storage_classes;
  for (u32 id : interface_ids) {
    for (const auto& [variable, storage_class] : variables) {
      if (variable == id) {
        storage_classes.push_back(storage_class);
      }
    }
  }
  return storage_classes;
}

GeometryShaderKey MakeKey(PipelineGeometryShader type, u32 interpolator_count,
                          u32 user_clip_plane_count) {
  GeometryShaderKey key;
  key.type = type;
  key.interpolator_count = interpolator_count;
  key.user_clip_plane_count = user_clip_plane_count;
  return key;
}

}  // namespace

REX_TEST_CASE("Vulkan built-in geometry shaders take the input primitive of their type",
              "[gpu][vulkan]") {
  struct Case {
    PipelineGeometryShader type;
    spv::ExecutionMode input;
  };
  const Case cases[] = {
      {PipelineGeometryShader::kPointList, spv::ExecutionModeInputPoints},
      {PipelineGeometryShader::kRectangleList, spv::ExecutionModeTriangles},
      {PipelineGeometryShader::kQuadList, spv::ExecutionModeInputLinesAdjacency},
      {PipelineGeometryShader::kLineList, spv::ExecutionModeInputLines},
  };
  for (const Case& c : cases) {
    CAPTURE(static_cast<u32>(c.type));
    const std::vector<unsigned int> words =
        BuildGeometryShader(MakeKey(c.type, 2, 1), SPIRVShaderTranslator::Features(true));
    REQUIRE(words.size() > 5);
    CHECK(words[0] == spv::MagicNumber);
    CHECK(GetExecutionModel(words) == spv::ExecutionModelGeometry);
    const std::vector<u32> modes = GetExecutionModes(words);
    CHECK(Contains(modes, c.input));
    CHECK(Contains(modes, spv::ExecutionModeOutputTriangleStrip));
    CHECK(Contains(modes, spv::ExecutionModeOutputVertices));
  }
}

REX_TEST_CASE("Vulkan built-in geometry shaders pass the flat interpolator copies",
              "[gpu][vulkan][flat_interpolation]") {
  for (const PipelineGeometryShader type :
       {PipelineGeometryShader::kRectangleList, PipelineGeometryShader::kQuadList,
        PipelineGeometryShader::kLineList, PipelineGeometryShader::kSnappedTriangles}) {
    CAPTURE(static_cast<u32>(type));
    GeometryShaderKey key = MakeKey(type, 2, 1);
    key.guest_pixel_snap = type == PipelineGeometryShader::kSnappedTriangles;
    const auto count_interface = [](const std::vector<unsigned int>& words, u32 storage_class) {
      return std::ranges::count(GetInterfaceStorageClasses(words), storage_class);
    };
    const SPIRVShaderTranslator::Features features(true);
    const std::vector<unsigned int> smooth = BuildGeometryShader(key, features);
    key.flat_interpolator_copies = 1;
    const std::vector<unsigned int> flat = BuildGeometryShader(key, features);
    CHECK(count_interface(flat, spv::StorageClassInput) ==
          count_interface(smooth, spv::StorageClassInput) + 2);
    CHECK(count_interface(flat, spv::StorageClassOutput) ==
          count_interface(smooth, spv::StorageClassOutput) + 2);
    // Both copies are written again for every vertex.
    const u32 vertex_count = type == PipelineGeometryShader::kSnappedTriangles ? 3 : 4;
    CHECK(CountOpcode(flat, spv::OpStore) == CountOpcode(smooth, spv::OpStore) + 2 * vertex_count);
    CHECK(CountOpcode(flat, spv::OpEmitVertex) == CountOpcode(smooth, spv::OpEmitVertex));
    key.provoking_vertex_last = 1;
    CHECK(BuildGeometryShader(key, features) != flat);
  }
}

REX_TEST_CASE("Vulkan built-in geometry shaders follow the SPIR-V version and float controls",
              "[gpu][vulkan]") {
  const GeometryShaderKey key = MakeKey(PipelineGeometryShader::kRectangleList, 1, 0);
  SPIRVShaderTranslator::Features features(false);
  const std::vector<unsigned int> words_1_0 = BuildGeometryShader(key, features);
  REQUIRE(words_1_0.size() > 5);
  CHECK(words_1_0[1] == 0x00010000u);
  CHECK_FALSE(Contains(GetExecutionModes(words_1_0), spv::ExecutionModeRoundingModeRTE));

  features.spirv_version = 0x00010500u;
  features.rounding_mode_rte_float32 = true;
  const std::vector<unsigned int> words_1_5 = BuildGeometryShader(key, features);
  REQUIRE(words_1_5.size() > 5);
  CHECK(words_1_5[1] == 0x00010500u);
  CHECK(Contains(GetExecutionModes(words_1_5), spv::ExecutionModeRoundingModeRTE));
}

REX_TEST_CASE("A snapping rectangle list geometry shader rounds its 4 vertices to guest pixels",
              "[gpu][vulkan]") {
  for (u32 user_clip_plane_count : {0u, 2u}) {
    CAPTURE(user_clip_plane_count);
    GeometryShaderKey key =
        MakeKey(PipelineGeometryShader::kRectangleList, 3, user_clip_plane_count);
    const std::vector<unsigned int> unsnapped =
        BuildGeometryShader(key, SPIRVShaderTranslator::Features(true));
    CHECK(CountOpcode(unsnapped, spv::OpExtInstImport) == 0);
    CHECK(GetSystemConstantOffsets(unsnapped).empty());
    key.guest_pixel_snap = 1;
    const std::vector<unsigned int> snapped =
        BuildGeometryShader(key, SPIRVShaderTranslator::Features(true));
    CHECK(CountGLSLStd450(snapped, GLSLstd450RoundEven) == 4);
    CHECK(CountGLSLStd450(snapped, GLSLstd450Ceil) == 4);
    CHECK(CountOpcode(snapped, spv::OpEmitVertex) == 4);
    using Constants = SPIRVShaderTranslator::SystemConstants;
    const std::vector<std::pair<std::string, u32>> expected_offsets = {
        {"snap_ndc_to_guest_scale", u32(offsetof(Constants, snap_ndc_to_guest_scale))},
        {"snap_ndc_to_guest_offset", u32(offsetof(Constants, snap_ndc_to_guest_offset))},
        {"snap_quantization", u32(offsetof(Constants, snap_quantization))},
        {"snap_center_offset", u32(offsetof(Constants, snap_center_offset))},
    };
    CHECK(GetSystemConstantOffsets(snapped) == expected_offsets);
  }
}

REX_TEST_CASE("Snapping single quad geometry shaders round each vertex to guest pixels",
              "[gpu][vulkan]") {
  struct Case {
    PipelineGeometryShader type;
    spv::ExecutionMode input;
    u32 vertex_count;
  };
  const Case cases[] = {
      {PipelineGeometryShader::kSnappedTriangles, spv::ExecutionModeTriangles, 3},
      {PipelineGeometryShader::kQuadList, spv::ExecutionModeInputLinesAdjacency, 4},
  };
  for (const Case& c : cases) {
    CAPTURE(static_cast<u32>(c.type));
    GeometryShaderKey key = MakeKey(c.type, 2, 1);
    key.guest_pixel_snap = 1;
    const std::vector<unsigned int> words =
        BuildGeometryShader(key, SPIRVShaderTranslator::Features(true));
    const std::vector<u32> modes = GetExecutionModes(words);
    CHECK(Contains(modes, c.input));
    CHECK(Contains(modes, spv::ExecutionModeOutputTriangleStrip));
    CHECK(CountGLSLStd450(words, GLSLstd450RoundEven) == c.vertex_count);
    CHECK(CountGLSLStd450(words, GLSLstd450Ceil) == c.vertex_count);
    CHECK(CountOpcode(words, spv::OpEmitVertex) == c.vertex_count);
    CHECK(GetSystemConstantOffsets(words).size() == 4);
  }
  // The quad list one snaps only with the bit.
  const std::vector<unsigned int> unsnapped = BuildGeometryShader(
      MakeKey(PipelineGeometryShader::kQuadList, 2, 1), SPIRVShaderTranslator::Features(true));
  CHECK(CountOpcode(unsnapped, spv::OpExtInstImport) == 0);
}

REX_TEST_CASE(
    "Vulkan built-in geometry shaders list their uniforms in the interface from SPIR-V 1.4",
    "[gpu][vulkan]") {
  GeometryShaderKey snapped_rectangles = MakeKey(PipelineGeometryShader::kRectangleList, 1, 0);
  snapped_rectangles.guest_pixel_snap = 1;
  for (const GeometryShaderKey& key :
       {MakeKey(PipelineGeometryShader::kPointList, 1, 0), snapped_rectangles}) {
    CAPTURE(static_cast<u32>(key.type));
    for (u32 spirv_version : {0x00010000u, 0x00010300u, 0x00010400u, 0x00010500u}) {
      CAPTURE(spirv_version);
      SPIRVShaderTranslator::Features features(false);
      features.spirv_version = spirv_version;
      const std::vector<u32> storage_classes =
          GetInterfaceStorageClasses(BuildGeometryShader(key, features));
      CHECK(Contains(storage_classes, spv::StorageClassInput));
      CHECK(Contains(storage_classes, spv::StorageClassOutput));
      CHECK(Contains(storage_classes, spv::StorageClassUniform) == (spirv_version >= 0x00010400u));
    }
  }
}
