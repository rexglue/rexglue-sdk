/**
 * @file        tests/unit/gpu/hlsl_metal_run.h
 * @brief       Compiles the shadergen files with the Metal compiler and draws with the libraries on
 *              the Metal device of the machine
 *
 * @copyright   Copyright (c) 2026 Rien Gupta <rgupta9@scu.edu>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <chrono>
#include <cstring>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <rex/types.h>

#include "hlsl_device_run.h"
#include "shadergen/metal_tool.h"
#include "shadergen/shadergen_build.h"

namespace rex::test {

/** The first four bytes of a Metal library. */
inline constexpr std::string_view kMetalLibraryMagic = "MTLB";

/** @return True when the bytes start as a Metal library. */
inline bool IsMetalLibrary(std::span<const rex::u8> bytes) {
  return bytes.size() > kMetalLibraryMagic.size() &&
         std::memcmp(bytes.data(), kMetalLibraryMagic.data(), kMetalLibraryMagic.size()) == 0;
}

/**
 * Compiles shader text with the Metal compiler of the machine, in a temporary folder that holds the
 * reference header and the shared constant include of a layout. A machine without the compiler
 * skips the test.
 */
class HLSLMetalCompiler {
 public:
  /** @param layout The layout of every shader the object compiles. It must outlive the object. */
  explicit HLSLMetalCompiler(const rex::xenos::ShaderBindingLayout& layout) : layout_(layout) {
    auto tool = rexglue::cli::FindMetal(layout.metal_compile.sdk);
    if (!tool) {
      SKIP(tool.error().message);
    }
    tool_ = std::move(*tool);
    rex::test::WriteReferenceShaderFiles(folder_.path);
    auto shared = rexglue::cli::RenderSharedConstantsShader(layout);
    REQUIRE(shared);
    WriteText(folder_.path / rex::xenos::kSharedConstantsShaderName, *shared);
  }

  /**
   * Compiles one shader with the arguments a build of the layout uses.
   *
   * @param text The text of the shader file.
   * @param type The stage.
   * @param more_arguments Arguments after the ones of the build.
   * @return The Metal library. A failed compile fails the test with the text and the diagnostics.
   */
  std::vector<rex::u8> Compile(const std::string& text, rex::xenos::ShaderContainerType type,
                               const std::vector<std::string>& more_arguments = {}) {
    const std::string name = std::format("shader{}", count_++);
    rexglue::cli::MetalRequest request;
    request.source = folder_.path / (name + ".hlsl");
    WriteText(request.source, text);
    request.arguments = rexglue::cli::MakeCompileArguments(
        layout_, rexglue::cli::ShaderTarget::kMetal, type, {folder_.path});
    request.arguments.insert(request.arguments.end(), more_arguments.begin(), more_arguments.end());
    request.object = folder_.path / (name + ".air");
    request.library = folder_.path / (name + ".metallib");
    request.dependencies = folder_.path / (name + ".d");
    rexglue::cli::MetalOutput output =
        rexglue::cli::RunMetal(tool_, request, std::chrono::minutes(5));
    if (!output.ok) {
      FAIL("the Metal compiler failed, " << output.diagnostics << "\n" << text);
    }
    return std::move(output.library);
  }

 private:
  const rex::xenos::ShaderBindingLayout& layout_;
  TempFolder folder_;
  rexglue::cli::MetalTool tool_;
  rex::u32 count_ = 0;
};

/** One vertex buffer of a Metal run and the attribute that reads it. */
struct MetalVertexStream {
  /** The attribute index, which is the location of the vertex input in the layout. */
  rex::u32 location = 0;
  /** The float components of one element, 1 to 4. */
  rex::u32 component_count = 4;
  rex::u32 stride = 16;
  std::span<const rex::u8> bytes;
};

/** One draw of a Metal run. */
struct MetalDraw {
  rex::u32 first_vertex = 0;
  rex::u32 vertex_count = 1;
};

/** What RunMetalDraws draws. */
struct MetalDrawRun {
  std::span<const rex::u8> vertex_library;
  std::span<const rex::u8> pixel_library;
  /** The name of the function in each library. */
  std::string vertex_entry;
  std::string pixel_entry;
  /** The buffer index of the three addresses in both stages. */
  rex::u32 address_buffer = 0;
  bool is_triangle_list = false;
  std::vector<MetalVertexStream> streams;
  /**
   * The constants of every draw, one block after the other. A block holds the vertex constants, the
   * pixel constants and the shared block, each from a multiple of `stage_constants_size`.
   */
  std::span<const rex::u8> constants;
  rex::u32 stage_constants_size = 0;
  rex::u32 draw_constants_size = 0;
  std::vector<MetalDraw> draws;
  rex::u32 width = 1;
  rex::u32 height = 1;
  /** The value of every component of a pixel that no draw wrote. */
  rex::f32 clear_value = 0.0f;
};

/** What RunMetalDraws read back. */
struct MetalDrawResult {
  /** The machine has no Metal device, or the device cannot load a buffer by its address. */
  bool is_unsupported = false;
  /** What failed, or empty. */
  std::string error;
  /** The four floats of every pixel of the RGBA32Float target, by y and then x. */
  std::vector<rex::f32> pixels;
};

/**
 * Draws every draw of a run into one RGBA32Float target on the default Metal device and reads the
 * target back. The pipeline names the primitive topology class of its draws. Vertex buffers take
 * the buffer indexes from 30 down. On a host other than an Apple one the result is unsupported.
 */
#ifdef __APPLE__
MetalDrawResult RunMetalDraws(const MetalDrawRun& run);
#else
inline MetalDrawResult RunMetalDraws(const MetalDrawRun&) {
  return {true, "a Metal device needs an Apple host", {}};
}
#endif

/**
 * The Metal device of the machine with the bindings of the reference shader header. It draws runs
 * without textures and without vertex buffers that a shader reads itself.
 */
class HLSLMetalDevice {
 public:
  /** @param layout The layout of every shader the device draws. It must outlive the device. */
  explicit HLSLMetalDevice(const rex::xenos::ShaderBindingLayout& layout) : layout_(layout) {}

  /**
   * Draws every draw into one RGBA32Float target of width by height pixels. A machine without a
   * Metal 3 device skips the test.
   *
   * @param run The Metal libraries of both stages, the vertex inputs and the draws.
   * @return The first color output of every pixel, by y and then x. A pixel no draw wrote holds
   *     kHLSLClearValue.
   */
  std::vector<Float4> RunPixels(const HLSLRun& run, rex::u32 width, rex::u32 height) {
    REQUIRE(IsMetalLibrary(run.vertex_shader));
    REQUIRE(IsMetalLibrary(run.pixel_shader));
    REQUIRE(run.textures.empty());
    REQUIRE(run.samplers.empty());
    REQUIRE(run.vertex_buffers.empty());
    REQUIRE(!run.draws.empty());

    MetalDrawRun metal;
    metal.vertex_library = run.vertex_shader;
    metal.pixel_library = run.pixel_shader;
    metal.is_triangle_list = run.topology == HLSLTopology::kTriangleList;
    // Only the point function of a vertex shader writes the point size.
    metal.vertex_entry = metal.is_triangle_list ? layout_.metal.entry : layout_.metal.point_entry;
    REQUIRE(!metal.vertex_entry.empty());
    metal.pixel_entry = layout_.metal.entry;
    metal.address_buffer = layout_.metal.address_buffer;
    for (const HLSLVertexInput& input : run.vertex_inputs) {
      const rex::xenos::VertexInputBinding* binding =
          layout_.FindVertexInput(0, input.usage, input.usage_index);
      REQUIRE(binding != nullptr);
      MetalVertexStream& stream = metal.streams.emplace_back();
      stream.location = binding->location;
      stream.component_count = GetFloatComponentCount(binding->format);
      REQUIRE(stream.component_count != 0);
      stream.stride = input.stride;
      stream.bytes = input.bytes;
    }

    std::vector<rex::u8> constants(size_t{kDrawConstantsSize} * run.draws.size());
    for (size_t i = 0; i < run.draws.size(); ++i) {
      const HLSLDraw& draw = run.draws[i];
      rex::u8* const block = constants.data() + size_t{kDrawConstantsSize} * i;
      REQUIRE(sizeof(Float4) * draw.vertex_constants.size() <= kStageConstantsSize);
      REQUIRE(sizeof(Float4) * draw.pixel_constants.size() <= kStageConstantsSize);
      REQUIRE(draw.shared_constants.size() <= kStageConstantsSize);
      std::memcpy(block, draw.vertex_constants.data(),
                  sizeof(Float4) * draw.vertex_constants.size());
      std::memcpy(block + kStageConstantsSize, draw.pixel_constants.data(),
                  sizeof(Float4) * draw.pixel_constants.size());
      std::memcpy(block + 2 * size_t{kStageConstantsSize}, draw.shared_constants.data(),
                  draw.shared_constants.size());
      metal.draws.push_back({draw.first_vertex, draw.vertex_count});
    }
    metal.constants = constants;
    metal.stage_constants_size = kStageConstantsSize;
    metal.draw_constants_size = kDrawConstantsSize;
    metal.width = width;
    metal.height = height;
    metal.clear_value = kHLSLClearValue;

    MetalDrawResult result = RunMetalDraws(metal);
    if (result.is_unsupported) {
      SKIP(result.error);
    }
    INFO(result.error);
    REQUIRE(result.error.empty());
    REQUIRE(result.pixels.size() == size_t{4} * width * height);
    std::vector<Float4> pixels(size_t{width} * height);
    std::memcpy(pixels.data(), result.pixels.data(), sizeof(Float4) * pixels.size());
    return pixels;
  }

 private:
  static constexpr rex::u32 kStageConstantsSize = 4096;
  static constexpr rex::u32 kDrawConstantsSize = 3 * kStageConstantsSize;

  /** @return The components of a float format, or 0 for a format that is not floats. */
  static rex::u32 GetFloatComponentCount(rex::xenos::VertexFormat format) {
    switch (format) {
      case rex::xenos::VertexFormat::k_32_FLOAT:
        return 1;
      case rex::xenos::VertexFormat::k_32_32_FLOAT:
        return 2;
      case rex::xenos::VertexFormat::k_32_32_32_FLOAT:
        return 3;
      case rex::xenos::VertexFormat::k_32_32_32_32_FLOAT:
        return 4;
      default:
        return 0;
    }
  }

  const rex::xenos::ShaderBindingLayout& layout_;
};

}  // namespace rex::test
