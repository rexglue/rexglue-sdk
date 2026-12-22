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
#include <utility>
#include <vector>

#include <SPIRV/spirv.hpp11>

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
    if (static_cast<spv::Op>(words[i] & 0xFFFFu) == spv::Op::OpExecutionMode) {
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
    if (static_cast<spv::Op>(words[i] & 0xFFFFu) == spv::Op::OpEntryPoint) {
      return words[i + 1];
    }
    i += word_count;
  }
  return UINT32_MAX;
}

template <typename T>
bool Contains(const std::vector<u32>& values, T value) {
  for (u32 v : values) {
    if (v == static_cast<u32>(value)) {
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
    count += static_cast<spv::Op>(words[i] & 0xFFFFu) == opcode;
    i += word_count;
  }
  return count;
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
    const auto opcode = static_cast<spv::Op>(words[i] & 0xFFFFu);
    if (opcode == spv::Op::OpEntryPoint) {
      // The name is null-terminated, padded to whole words.
      size_t operand = i + 3;
      while (operand < i + word_count && (words[operand] >> 24)) {
        ++operand;
      }
      for (++operand; operand < i + word_count; ++operand) {
        interface_ids.push_back(words[operand]);
      }
    } else if (opcode == spv::Op::OpVariable) {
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

REX_TEST_CASE("Vulkan built-in geometry shaders take the input primitive of their type", "[gpu]") {
  struct Case {
    PipelineGeometryShader type;
    spv::ExecutionMode input;
  };
  const Case cases[] = {
      {PipelineGeometryShader::kPointList, spv::ExecutionMode::InputPoints},
      {PipelineGeometryShader::kRectangleList, spv::ExecutionMode::Triangles},
      {PipelineGeometryShader::kQuadList, spv::ExecutionMode::InputLinesAdjacency},
  };
  for (const Case& c : cases) {
    CAPTURE(static_cast<u32>(c.type));
    const std::vector<unsigned int> words =
        BuildGeometryShader(MakeKey(c.type, 2, 1), SPIRVShaderTranslator::Features(true));
    REQUIRE(words.size() > 5);
    CHECK(words[0] == spv::MagicNumber);
    CHECK(GetExecutionModel(words) == static_cast<u32>(spv::ExecutionModel::Geometry));
    const std::vector<u32> modes = GetExecutionModes(words);
    CHECK(Contains(modes, c.input));
    CHECK(Contains(modes, spv::ExecutionMode::OutputTriangleStrip));
    CHECK(Contains(modes, spv::ExecutionMode::OutputVertices));
  }
}

REX_TEST_CASE("Vulkan built-in geometry shaders pass the flat interpolator copies", "[gpu]") {
  for (const PipelineGeometryShader type :
       {PipelineGeometryShader::kRectangleList, PipelineGeometryShader::kQuadList}) {
    CAPTURE(static_cast<u32>(type));
    GeometryShaderKey key = MakeKey(type, 2, 1);
    const auto count_interface = [](const std::vector<unsigned int>& words,
                                    spv::StorageClass storage_class) {
      return std::ranges::count(GetInterfaceStorageClasses(words), static_cast<u32>(storage_class));
    };
    const SPIRVShaderTranslator::Features features(true);
    const std::vector<unsigned int> smooth = BuildGeometryShader(key, features);
    key.flat_interpolator_copies = 1;
    const std::vector<unsigned int> flat = BuildGeometryShader(key, features);
    CHECK(count_interface(flat, spv::StorageClass::Input) ==
          count_interface(smooth, spv::StorageClass::Input) + 2);
    CHECK(count_interface(flat, spv::StorageClass::Output) ==
          count_interface(smooth, spv::StorageClass::Output) + 2);
    // Both copies are written again for every vertex.
    CHECK(CountOpcode(flat, spv::Op::OpStore) == CountOpcode(smooth, spv::Op::OpStore) + 2 * 4);
    CHECK(CountOpcode(flat, spv::Op::OpEmitVertex) == CountOpcode(smooth, spv::Op::OpEmitVertex));
    key.provoking_vertex_last = 1;
    CHECK(BuildGeometryShader(key, features) != flat);
  }
}

REX_TEST_CASE("Vulkan built-in geometry shaders follow the SPIR-V version and float controls",
              "[gpu]") {
  const GeometryShaderKey key = MakeKey(PipelineGeometryShader::kRectangleList, 1, 0);
  SPIRVShaderTranslator::Features features(false);
  const std::vector<unsigned int> words_1_0 = BuildGeometryShader(key, features);
  REQUIRE(words_1_0.size() > 5);
  CHECK(words_1_0[1] == 0x00010000u);
  CHECK_FALSE(Contains(GetExecutionModes(words_1_0), spv::ExecutionMode::RoundingModeRTE));

  features.spirv_version = 0x00010500u;
  features.rounding_mode_rte_float32 = true;
  const std::vector<unsigned int> words_1_5 = BuildGeometryShader(key, features);
  REQUIRE(words_1_5.size() > 5);
  CHECK(words_1_5[1] == 0x00010500u);
  CHECK(Contains(GetExecutionModes(words_1_5), spv::ExecutionMode::RoundingModeRTE));
}

REX_TEST_CASE(
    "Vulkan built-in geometry shaders list their uniforms in the interface from SPIR-V 1.4",
    "[gpu]") {
  // Point list expansion reads the system constants.
  const GeometryShaderKey key = MakeKey(PipelineGeometryShader::kPointList, 1, 0);
  for (u32 spirv_version : {0x00010000u, 0x00010300u, 0x00010400u, 0x00010500u}) {
    CAPTURE(spirv_version);
    SPIRVShaderTranslator::Features features(false);
    features.spirv_version = spirv_version;
    const std::vector<u32> storage_classes =
        GetInterfaceStorageClasses(BuildGeometryShader(key, features));
    CHECK(Contains(storage_classes, spv::StorageClass::Input));
    CHECK(Contains(storage_classes, spv::StorageClass::Output));
    CHECK(Contains(storage_classes, spv::StorageClass::Uniform) == (spirv_version >= 0x00010400u));
  }
}
