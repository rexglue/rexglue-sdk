/**
 * @file        tests/unit/gpu/edram_dump_shader_test.cpp
 * @brief       SPIR-V emitted for dumping host render targets to the EDRAM buffer.
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include <rex/platform/process.h>

#include "temp_folder.h"

#include "gpu/xenos/pipeline/render_target/edram_dump_shader.h"
#include "gpu/xenos/pipeline/shader/spirv_builder.h"
#include "shadergen/run_process.h"

using rex::u32;
using rex::gpu::BuildEDRAMDumpShaderSPIRV;
using rex::gpu::EDRAMDumpOffsets;
using rex::gpu::EDRAMDumpPitches;
using rex::gpu::EDRAMDumpShaderKey;
using rex::gpu::EDRAMDumpShaderOptions;
namespace xenos = rex::xenos;

namespace {

struct Instruction {
  spv::Op op;
  std::vector<u32> operands;
};

std::vector<Instruction> Parse(const std::vector<u32>& words) {
  std::vector<Instruction> instructions;
  REQUIRE(words.size() > 5);
  for (size_t i = 5; i < words.size();) {
    u32 count = words[i] >> 16;
    REQUIRE(count != 0);
    REQUIRE(i + count <= words.size());
    Instruction instruction;
    instruction.op = static_cast<spv::Op>(words[i] & 0xFFFF);
    instruction.operands.assign(words.begin() + static_cast<std::ptrdiff_t>(i + 1),
                                words.begin() + static_cast<std::ptrdiff_t>(i + count));
    instructions.push_back(std::move(instruction));
    i += count;
  }
  return instructions;
}

EDRAMDumpShaderKey ColorKey(xenos::ColorRenderTargetFormat format,
                            xenos::MSAASamples msaa = xenos::MSAASamples::k1X) {
  EDRAMDumpShaderKey key;
  key.msaa_samples = msaa;
  key.resource_format = static_cast<u32>(format);
  return key;
}

EDRAMDumpShaderKey DepthKey(xenos::DepthRenderTargetFormat format,
                            xenos::MSAASamples msaa = xenos::MSAASamples::k1X) {
  EDRAMDumpShaderKey key;
  key.msaa_samples = msaa;
  key.resource_format = static_cast<u32>(format);
  key.is_depth = 1;
  return key;
}

/** Values of every 32-bit OpConstant. */
std::set<u32> Constants(const std::vector<u32>& words) {
  std::set<u32> constants;
  for (const Instruction& instruction : Parse(words)) {
    if (instruction.op == spv::Op::OpConstant && instruction.operands.size() == 3) {
      constants.insert(instruction.operands[2]);
    }
  }
  return constants;
}

/** Values of one decoration on any target. */
std::multiset<u32> Decorations(const std::vector<u32>& words, spv::Decoration decoration) {
  std::multiset<u32> values;
  for (const Instruction& instruction : Parse(words)) {
    if (instruction.op == spv::Op::OpDecorate && instruction.operands.size() == 3 &&
        instruction.operands[1] == static_cast<u32>(decoration)) {
      values.insert(instruction.operands[2]);
    }
  }
  return values;
}

/** Sampled component opcode (OpTypeInt or OpTypeFloat) of each image type. */
std::vector<spv::Op> ImageComponentTypes(const std::vector<u32>& words) {
  std::vector<Instruction> instructions = Parse(words);
  std::map<u32, spv::Op> scalar_types;
  for (const Instruction& instruction : instructions) {
    if (instruction.op == spv::Op::OpTypeInt || instruction.op == spv::Op::OpTypeFloat) {
      scalar_types[instruction.operands[0]] = instruction.op;
    }
  }
  std::vector<spv::Op> component_types;
  for (const Instruction& instruction : instructions) {
    if (instruction.op == spv::Op::OpTypeImage) {
      component_types.push_back(scalar_types.at(instruction.operands[1]));
    }
  }
  return component_types;
}

constexpr xenos::ColorRenderTargetFormat kColorFormats[] = {
    xenos::ColorRenderTargetFormat::k_8_8_8_8,
    xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA,
    xenos::ColorRenderTargetFormat::k_2_10_10_10,
    xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT,
    xenos::ColorRenderTargetFormat::k_16_16,
    xenos::ColorRenderTargetFormat::k_16_16_16_16,
    xenos::ColorRenderTargetFormat::k_16_16_FLOAT,
    xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT,
    xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10,
    xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16,
    xenos::ColorRenderTargetFormat::k_32_FLOAT,
    xenos::ColorRenderTargetFormat::k_32_32_FLOAT,
};

constexpr xenos::MSAASamples kSampleCounts[] = {
    xenos::MSAASamples::k1X,
    xenos::MSAASamples::k2X,
    xenos::MSAASamples::k4X,
};

void CheckComputeModule(const std::vector<u32>& words, u32 group_x = 0, u32 group_y = 0) {
  if (!group_x) {
    group_x = rex::gpu::kEDRAMDumpShaderSamplesPerGroupX;
    group_y = rex::gpu::kEDRAMDumpShaderSamplesPerGroupY;
  }
  REQUIRE(words.size() > 5);
  CHECK(words[0] == spv::MagicNumber);
  CHECK(words[1] == 0x00010000);
  u32 entry_points = 0, local_sizes = 0;
  for (const Instruction& instruction : Parse(words)) {
    if (instruction.op == spv::Op::OpEntryPoint) {
      ++entry_points;
      CHECK(instruction.operands[0] == static_cast<u32>(spv::ExecutionModel::GLCompute));
    } else if (instruction.op == spv::Op::OpExecutionMode &&
               instruction.operands[1] == static_cast<u32>(spv::ExecutionMode::LocalSize)) {
      ++local_sizes;
      REQUIRE(instruction.operands.size() == 5);
      CHECK(instruction.operands[2] == group_x);
      CHECK(instruction.operands[3] == group_y);
      CHECK(instruction.operands[4] == 1);
    }
  }
  CHECK(entry_points == 1);
  CHECK(local_sizes == 1);
}

/** Finds spirv-val on the path, or returns an empty path. */
std::filesystem::path FindSpirvVal() {
#ifdef _WIN32
  constexpr const char* kName = "spirv-val.exe";
  constexpr char kPathSeparator = ';';
#else
  constexpr const char* kName = "spirv-val";
  constexpr char kPathSeparator = ':';
#endif
  const auto path = rex::platform::GetEnvironmentValue("PATH");
  for (size_t start = 0; path && start <= path->size();) {
    const size_t end = std::min(path->find(kPathSeparator, start), path->size());
    const std::filesystem::path place =
        std::filesystem::path(path->substr(start, end - start)) / kName;
    std::error_code error;
    if (end != start && std::filesystem::is_regular_file(place, error)) {
      return place;
    }
    start = end + 1;
  }
  return {};
}

}  // namespace

TEST_CASE("EDRAM dump shader is a compute module for every dumpable key", "[gpu]") {
  EDRAMDumpShaderOptions options;
  for (xenos::MSAASamples msaa : kSampleCounts) {
    for (xenos::ColorRenderTargetFormat format : kColorFormats) {
      INFO("color format " << static_cast<u32>(format) << " msaa " << static_cast<u32>(msaa));
      EDRAMDumpShaderKey key = ColorKey(format, msaa);
      CHECK(key.IsFormatDumpable());
      CheckComputeModule(BuildEDRAMDumpShaderSPIRV(key, options));
    }
    for (u32 format = 0; format <= 1; ++format) {
      INFO("depth format " << format << " msaa " << static_cast<u32>(msaa));
      EDRAMDumpShaderKey key = DepthKey(static_cast<xenos::DepthRenderTargetFormat>(format), msaa);
      CHECK(key.IsFormatDumpable());
      CheckComputeModule(BuildEDRAMDumpShaderSPIRV(key, options));
    }
  }
}

TEST_CASE("EDRAM dump shader is empty for formats it cannot pack", "[gpu]") {
  EDRAMDumpShaderOptions options;
  for (u32 format : {8u, 9u, 11u, 13u}) {
    INFO("color format " << format);
    EDRAMDumpShaderKey key = ColorKey(static_cast<xenos::ColorRenderTargetFormat>(format));
    CHECK_FALSE(key.IsFormatDumpable());
    CHECK(BuildEDRAMDumpShaderSPIRV(key, options).empty());
  }
  for (u32 format = 2; format < 16; ++format) {
    INFO("depth format " << format);
    EDRAMDumpShaderKey key = DepthKey(static_cast<xenos::DepthRenderTargetFormat>(format));
    CHECK_FALSE(key.IsFormatDumpable());
    CHECK(BuildEDRAMDumpShaderSPIRV(key, options).empty());
  }
}

TEST_CASE("EDRAM dump shader binds the descriptor sets it is given", "[gpu]") {
  EDRAMDumpShaderOptions options;
  options.descriptor_set_dest = 3;
  options.descriptor_set_source = 5;

  std::vector<u32> color =
      BuildEDRAMDumpShaderSPIRV(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8), options);
  CHECK(Decorations(color, spv::Decoration::DescriptorSet) == std::multiset<u32>{3, 5});
  CHECK(Decorations(color, spv::Decoration::Binding) == std::multiset<u32>{0, 0});
  CHECK(ImageComponentTypes(color) == std::vector<spv::Op>{spv::Op::OpTypeFloat});

  // Depth adds the stencil at binding 1 of the source set.
  std::vector<u32> depth =
      BuildEDRAMDumpShaderSPIRV(DepthKey(xenos::DepthRenderTargetFormat::kD24S8), options);
  CHECK(Decorations(depth, spv::Decoration::DescriptorSet) == std::multiset<u32>{3, 5, 5});
  CHECK(Decorations(depth, spv::Decoration::Binding) == std::multiset<u32>{0, 0, 1});
  CHECK(ImageComponentTypes(depth) ==
        std::vector<spv::Op>{spv::Op::OpTypeFloat, spv::Op::OpTypeInt});
}

TEST_CASE("EDRAM dump shader push constants are pitches then offsets", "[gpu]") {
  std::vector<u32> words = BuildEDRAMDumpShaderSPIRV(
      ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8), EDRAMDumpShaderOptions());
  std::map<u32, std::map<u32, u32>> member_offsets;
  for (const Instruction& instruction : Parse(words)) {
    if (instruction.op == spv::Op::OpMemberDecorate && instruction.operands.size() == 4 &&
        instruction.operands[2] == static_cast<u32>(spv::Decoration::Offset)) {
      member_offsets[instruction.operands[0]][instruction.operands[1]] = instruction.operands[3];
    }
  }
  bool found = false;
  for (const auto& [type, offsets] : member_offsets) {
    if (offsets.size() == rex::gpu::kEDRAMDumpShaderPushConstantCount) {
      found = true;
      CHECK(offsets.at(rex::gpu::kEDRAMDumpShaderPushConstantPitches) ==
            sizeof(u32) * rex::gpu::kEDRAMDumpShaderPushConstantPitches);
      CHECK(offsets.at(rex::gpu::kEDRAMDumpShaderPushConstantOffsets) ==
            sizeof(u32) * rex::gpu::kEDRAMDumpShaderPushConstantOffsets);
    }
  }
  CHECK(found);
}

TEST_CASE("EDRAM dump shader stores 64bpp formats as sample pairs", "[gpu]") {
  EDRAMDumpShaderOptions options;
  auto stride = [&](EDRAMDumpShaderKey key) {
    std::multiset<u32> strides =
        Decorations(BuildEDRAMDumpShaderSPIRV(key, options), spv::Decoration::ArrayStride);
    REQUIRE(strides.size() == 1);
    return *strides.begin();
  };
  CHECK(stride(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8)) == 4);
  CHECK(stride(ColorKey(xenos::ColorRenderTargetFormat::k_32_FLOAT)) == 4);
  CHECK(stride(ColorKey(xenos::ColorRenderTargetFormat::k_16_16_16_16)) == 8);
  CHECK(stride(ColorKey(xenos::ColorRenderTargetFormat::k_32_32_FLOAT)) == 8);
  CHECK(stride(DepthKey(xenos::DepthRenderTargetFormat::kD24FS8)) == 4);
}

TEST_CASE("EDRAM dump shader tiles follow the resolution scale", "[gpu]") {
  EDRAMDumpShaderOptions native;
  EDRAMDumpShaderOptions scaled;
  scaled.resolution_scale_x = 3;
  scaled.resolution_scale_y = 2;

  // Tile width, tile height and tile size in samples.
  std::set<u32> native_32 = Constants(
      BuildEDRAMDumpShaderSPIRV(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8), native));
  CHECK(native_32.count(80));
  CHECK(native_32.count(16));
  CHECK(native_32.count(80 * 16));
  CHECK_FALSE(native_32.count(240 * 32));

  std::set<u32> scaled_32 = Constants(
      BuildEDRAMDumpShaderSPIRV(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8), scaled));
  CHECK(scaled_32.count(240));
  CHECK(scaled_32.count(32));
  CHECK(scaled_32.count(240 * 32));
  CHECK_FALSE(scaled_32.count(80 * 16));

  std::set<u32> scaled_64 = Constants(
      BuildEDRAMDumpShaderSPIRV(ColorKey(xenos::ColorRenderTargetFormat::k_32_32_FLOAT), scaled));
  CHECK(scaled_64.count(120));
  CHECK(scaled_64.count(120 * 32));

  // Depth swaps the 40-sample halves, offset by half a scaled tile.
  std::set<u32> scaled_depth = Constants(
      BuildEDRAMDumpShaderSPIRV(DepthKey(xenos::DepthRenderTargetFormat::kD24S8), scaled));
  CHECK(scaled_depth.count(120));
  CHECK(scaled_depth.count(static_cast<u32>(-120)));
}

TEST_CASE("EDRAM dump shader samples a uint source only for uint color views", "[gpu]") {
  EDRAMDumpShaderOptions options;
  options.source_is_uint = true;
  CHECK(ImageComponentTypes(BuildEDRAMDumpShaderSPIRV(
            ColorKey(xenos::ColorRenderTargetFormat::k_32_FLOAT), options)) ==
        std::vector<spv::Op>{spv::Op::OpTypeInt});
  // Formats packed from normalized or 7e3 values never sample an integer view.
  CHECK(ImageComponentTypes(BuildEDRAMDumpShaderSPIRV(
            ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8), options)) ==
        std::vector<spv::Op>{spv::Op::OpTypeFloat});
  CHECK(ImageComponentTypes(BuildEDRAMDumpShaderSPIRV(
            ColorKey(xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT), options)) ==
        std::vector<spv::Op>{spv::Op::OpTypeFloat});
  // Depth is always sampled as float with a uint stencil.
  CHECK(ImageComponentTypes(
            BuildEDRAMDumpShaderSPIRV(DepthKey(xenos::DepthRenderTargetFormat::kD24S8), options)) ==
        std::vector<spv::Op>{spv::Op::OpTypeFloat, spv::Op::OpTypeInt});
}

TEST_CASE("EDRAM dump shader options affect only the keys they apply to", "[gpu]") {
  EDRAMDumpShaderOptions base;
  auto changes = [&](EDRAMDumpShaderKey key, auto set_option) {
    EDRAMDumpShaderOptions changed = base;
    set_option(changed);
    return BuildEDRAMDumpShaderSPIRV(key, base) != BuildEDRAMDumpShaderSPIRV(key, changed);
  };
  auto gamma = [](EDRAMDumpShaderOptions& options) { options.gamma_as_unorm16 = true; };
  auto float16 = [](EDRAMDumpShaderOptions& options) { options.source_16_is_float = true; };
  auto round = [](EDRAMDumpShaderOptions& options) { options.depth_float24_round = true; };
  auto msaa_2x = [](EDRAMDumpShaderOptions& options) {
    options.msaa_2x_attachments_supported = true;
  };

  CHECK(changes(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA), gamma));
  CHECK_FALSE(changes(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8), gamma));

  CHECK(changes(ColorKey(xenos::ColorRenderTargetFormat::k_16_16), float16));
  CHECK(changes(ColorKey(xenos::ColorRenderTargetFormat::k_16_16_16_16), float16));
  CHECK_FALSE(changes(ColorKey(xenos::ColorRenderTargetFormat::k_32_FLOAT), float16));
  CHECK_FALSE(changes(DepthKey(xenos::DepthRenderTargetFormat::kD24S8), float16));

  CHECK(changes(DepthKey(xenos::DepthRenderTargetFormat::kD24FS8), round));
  CHECK_FALSE(changes(DepthKey(xenos::DepthRenderTargetFormat::kD24S8), round));
  CHECK_FALSE(changes(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8), round));

  CHECK(changes(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8, xenos::MSAASamples::k2X),
                msaa_2x));
  CHECK_FALSE(changes(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8), msaa_2x));
  CHECK_FALSE(changes(ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8, xenos::MSAASamples::k4X),
                      msaa_2x));
}

TEST_CASE("EDRAM dump shader output is deterministic", "[gpu]") {
  EDRAMDumpShaderOptions options;
  options.resolution_scale_x = 2;
  options.resolution_scale_y = 2;
  EDRAMDumpShaderKey key =
      DepthKey(xenos::DepthRenderTargetFormat::kD24FS8, xenos::MSAASamples::k4X);
  CHECK(BuildEDRAMDumpShaderSPIRV(key, options) == BuildEDRAMDumpShaderSPIRV(key, options));
}

TEST_CASE("EDRAM dump pitches and offsets pack where the shader extracts them", "[gpu]") {
  EDRAMDumpPitches pitches;
  pitches.dest_pitch = 0x2A5;
  pitches.source_pitch = 0x13C;
  CHECK(pitches.pitches == (0x2A5u | (0x13Cu << xenos::kEDRAMPitchTilesBits)));

  EDRAMDumpOffsets offsets;
  // dispatch_first_tile has one bit beyond the tile count for wrapping.
  offsets.dispatch_first_tile = xenos::kEDRAMTileCount + 5;
  offsets.source_base_tiles = xenos::kEDRAMTileCount - 1;
  CHECK(offsets.offsets == ((xenos::kEDRAMTileCount + 5) |
                            ((xenos::kEDRAMTileCount - 1) << (xenos::kEDRAMBaseTilesBits + 1))));

  EDRAMDumpShaderKey key =
      DepthKey(xenos::DepthRenderTargetFormat::kD24FS8, xenos::MSAASamples::k4X);
  // Depth sorts after every color key with the same low bits.
  CHECK(ColorKey(xenos::ColorRenderTargetFormat::k_32_32_FLOAT, xenos::MSAASamples::k4X) < key);
}

TEST_CASE("EDRAM dump shaders that encode gamma pass spirv-val", "[gpu]") {
  const std::filesystem::path validator = FindSpirvVal();
  if (validator.empty()) {
    SKIP("spirv-val is not on the path");
  }
  EDRAMDumpShaderOptions options;
  options.gamma_as_unorm16 = true;
  const rex::test::TempFolder folder("rex_dump_shader_");
  for (xenos::MSAASamples msaa : kSampleCounts) {
    for (bool direct : {false, true}) {
      INFO("msaa " << static_cast<u32>(msaa) << " direct " << direct);
      EDRAMDumpShaderKey key = ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA, msaa);
      key.direct_resolve = direct;
      const std::vector<u32> words = BuildEDRAMDumpShaderSPIRV(key, options);
      REQUIRE_FALSE(words.empty());
      const std::filesystem::path module = folder.path / "dump.spv";
      std::ofstream(module, std::ios::binary)
          .write(reinterpret_cast<const char*>(words.data()),
                 static_cast<std::streamsize>(words.size() * sizeof(u32)));
      const rexglue::cli::ProcessResult result = rexglue::cli::RunProcess(
          validator, {"--target-env", "vulkan1.0", module.string()}, std::chrono::minutes(1));
      INFO(result.output);
      INFO(result.error);
      REQUIRE(result.started);
      CHECK_FALSE(result.timed_out);
      CHECK(result.status == 0);
    }
  }
}

namespace {

EDRAMDumpShaderKey Direct(EDRAMDumpShaderKey key) {
  key.direct_resolve = 1;
  return key;
}

}  // namespace

TEST_CASE("EDRAM direct resolve shader is a compute module for every dumpable key", "[gpu]") {
  EDRAMDumpShaderOptions options;
  for (xenos::MSAASamples msaa : kSampleCounts) {
    for (xenos::ColorRenderTargetFormat format : kColorFormats) {
      INFO("color format " << static_cast<u32>(format) << " msaa " << static_cast<u32>(msaa));
      std::vector<u32> words = BuildEDRAMDumpShaderSPIRV(Direct(ColorKey(format, msaa)), options);
      CheckComputeModule(words, rex::gpu::kEDRAMDumpShaderResolveThreadsPerGroupX,
                         rex::gpu::kEDRAMDumpShaderResolveThreadsPerGroupY);
      CHECK(words != BuildEDRAMDumpShaderSPIRV(ColorKey(format, msaa), options));
    }
    for (u32 format = 0; format <= 1; ++format) {
      INFO("depth format " << format << " msaa " << static_cast<u32>(msaa));
      CheckComputeModule(
          BuildEDRAMDumpShaderSPIRV(
              Direct(DepthKey(static_cast<xenos::DepthRenderTargetFormat>(format), msaa)), options),
          rex::gpu::kEDRAMDumpShaderResolveThreadsPerGroupX,
          rex::gpu::kEDRAMDumpShaderResolveThreadsPerGroupY);
    }
  }
}

TEST_CASE("EDRAM direct resolve shader stores 16-byte blocks to the destination set", "[gpu]") {
  EDRAMDumpShaderOptions options;
  options.descriptor_set_dest = 2;
  options.descriptor_set_source = 4;
  for (EDRAMDumpShaderKey key : {ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8),
                                 ColorKey(xenos::ColorRenderTargetFormat::k_32_32_FLOAT),
                                 DepthKey(xenos::DepthRenderTargetFormat::kD24FS8)}) {
    std::vector<u32> words = BuildEDRAMDumpShaderSPIRV(Direct(key), options);
    CHECK(Decorations(words, spv::Decoration::ArrayStride) == std::multiset<u32>{16});
    std::multiset<u32> sets = Decorations(words, spv::Decoration::DescriptorSet);
    CHECK(sets.count(2) == 1);
    CHECK(sets.count(4) == (key.is_depth ? 2u : 1u));
  }
}

TEST_CASE("EDRAM direct resolve shader is empty with resolution scaling", "[gpu]") {
  EDRAMDumpShaderOptions scaled;
  scaled.resolution_scale_x = 2;
  EDRAMDumpShaderKey key = ColorKey(xenos::ColorRenderTargetFormat::k_8_8_8_8);
  CHECK(BuildEDRAMDumpShaderSPIRV(Direct(key), scaled).empty());
  // The dump still supports it.
  CHECK_FALSE(BuildEDRAMDumpShaderSPIRV(key, scaled).empty());
}

TEST_CASE("EDRAM dump and direct resolve shaders share every push constant offset", "[gpu]") {
  for (bool direct : {false, true}) {
    EDRAMDumpShaderKey key = ColorKey(xenos::ColorRenderTargetFormat::k_16_16_16_16);
    key.direct_resolve = direct;
    std::vector<u32> words = BuildEDRAMDumpShaderSPIRV(key, EDRAMDumpShaderOptions());
    std::map<u32, std::map<u32, u32>> member_offsets;
    for (const Instruction& instruction : Parse(words)) {
      if (instruction.op == spv::Op::OpMemberDecorate && instruction.operands.size() == 4 &&
          instruction.operands[2] == static_cast<u32>(spv::Decoration::Offset)) {
        member_offsets[instruction.operands[0]][instruction.operands[1]] = instruction.operands[3];
      }
    }
    bool found = false;
    for (const auto& [type, offsets] : member_offsets) {
      if (offsets.size() == rex::gpu::kEDRAMDumpShaderPushConstantCount) {
        found = true;
        for (const auto& [member, offset] : offsets) {
          CHECK(offset == sizeof(u32) * member);
        }
      }
    }
    CHECK(found);
  }
  // Below the 128 bytes Vulkan guarantees.
  CHECK(sizeof(u32) * rex::gpu::kEDRAMDumpShaderPushConstantCount <= 128);
}
