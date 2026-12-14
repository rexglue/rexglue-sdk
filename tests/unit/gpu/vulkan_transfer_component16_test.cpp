/**
 * @file        tests/unit/gpu/vulkan_transfer_component16_test.cpp
 * @brief       16-bit component unpacking of Vulkan render target ownership transfer shaders.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <unordered_map>
#include <vector>

#include <SPIRV/spirv.hpp>

#include <rex/types.h>
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "gpu/xenos/vulkan/transfer_component16.h"

using rex::u32;
using rex::gpu::SPIRVBuilder;
using rex::gpu::vulkan::UnpackTransferDest16Component;

namespace {

/** A fragment shader unpacking both components of a packed uint constant word. */
std::vector<u32> BuildUnpack(bool dest_is_uint, bool dest_is_float16) {
  SPIRVBuilder builder(spv::Spv_1_0, 0, nullptr);
  spv::Id ext_inst_glsl_std_450 = builder.import("GLSL.std.450");
  builder.addCapability(spv::CapabilityShader);
  builder.setMemoryModel(spv::AddressingModelLogical, spv::MemoryModelGLSL450);
  std::vector<spv::Id> param_types;
  std::vector<std::vector<spv::Decoration>> precisions;
  spv::Block* entry;
  spv::Function* main_function = builder.makeFunctionEntry(spv::NoPrecision, builder.makeVoidType(),
                                                           "main", param_types, precisions, &entry);
  spv::Id packed_word = builder.makeUintConstant(0x8001FFFFu);
  for (u32 i = 0; i < 2; ++i) {
    UnpackTransferDest16Component(builder, ext_inst_glsl_std_450, packed_word, i, dest_is_uint,
                                  dest_is_float16);
  }
  builder.leaveFunction();
  builder.addExecutionMode(main_function, spv::ExecutionModeOriginUpperLeft);
  builder.addEntryPoint(spv::ExecutionModelFragment, main_function, "main");
  std::vector<unsigned int> code;
  builder.dump(code);
  return {code.begin(), code.end()};
}

struct BitFieldExtracts {
  u32 count = 0;
  /** Extracts whose base type differs from the result type. */
  u32 base_type_mismatches = 0;
};

/** Checks the result type of every OpBitFieldSExtract or OpBitFieldUExtract against its base. */
BitFieldExtracts CheckBitFieldExtracts(const std::vector<u32>& words, spv::Op opcode) {
  std::unordered_map<u32, u32> result_types;
  BitFieldExtracts extracts;
  for (size_t i = 5; i < words.size();) {
    const u32 word_count = words[i] >> 16;
    if (!word_count) {
      break;
    }
    const auto op = static_cast<spv::Op>(words[i] & 0xFFFFu);
    // The bases are constants or bitcasts.
    if (op == spv::OpConstant || op == spv::OpBitcast) {
      result_types[words[i + 2]] = words[i + 1];
    }
    if (op == opcode) {
      ++extracts.count;
      const auto base_type = result_types.find(words[i + 3]);
      if (base_type == result_types.end() || base_type->second != words[i + 1]) {
        ++extracts.base_type_mismatches;
      }
    }
    i += word_count;
  }
  return extracts;
}

}  // namespace

REX_TEST_CASE("A Vulkan snorm16 transfer component is sign extended from a signed word",
              "[gpu][vulkan]") {
  const BitFieldExtracts extracts =
      CheckBitFieldExtracts(BuildUnpack(false, false), spv::OpBitFieldSExtract);
  CHECK(extracts.count == 2);
  CHECK(extracts.base_type_mismatches == 0);
}

REX_TEST_CASE("A Vulkan uint16 transfer component is zero extended from the uint word",
              "[gpu][vulkan]") {
  const std::vector<u32> words = BuildUnpack(true, false);
  const BitFieldExtracts extracts = CheckBitFieldExtracts(words, spv::OpBitFieldUExtract);
  CHECK(extracts.count == 2);
  CHECK(extracts.base_type_mismatches == 0);
  CHECK(CheckBitFieldExtracts(words, spv::OpBitFieldSExtract).count == 0);
}

REX_TEST_CASE("A Vulkan float16 transfer component unpacks with no bit field extract",
              "[gpu][vulkan]") {
  const std::vector<u32> words = BuildUnpack(false, true);
  CHECK(CheckBitFieldExtracts(words, spv::OpBitFieldSExtract).count == 0);
  CHECK(CheckBitFieldExtracts(words, spv::OpBitFieldUExtract).count == 0);
}
