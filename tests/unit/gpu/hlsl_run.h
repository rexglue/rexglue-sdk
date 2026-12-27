/**
 * @file        tests/unit/gpu/hlsl_run.h
 * @brief       Translates microcode to HLSL, compiles it with dxc and fills the shared block.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#pragma once

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <format>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include <rex/platform.h>
#include <rex/string/text.h>
#include <rex/types.h>

#include "file_text.h"
#include "gpu/microcode_builder.h"
#include "gpu/shader_container_builder.h"
#include "reference_shader.h"
#include "shadergen/dxc_tool.h"
#include "shadergen/hlsl_translator.h"
#include "shadergen/shader_binding_layout.h"
#include "shadergen/shadergen_build.h"
#include "shadergen/shadergen_shared.h"
#include "temp_folder.h"
#include "xenos/shader/shader_container.h"

namespace rex::test {

using Float4 = std::array<rex::f32, 4>;
using Bits4 = std::array<rex::u32, 4>;

/** The object format of the device of the platform. */
inline constexpr rexglue::cli::ShaderTarget kHLSLRunTarget =
    REX_PLATFORM_WIN32 ? rexglue::cli::ShaderTarget::kDXIL
    : REX_PLATFORM_MAC ? rexglue::cli::ShaderTarget::kMetal
                       : rexglue::cli::ShaderTarget::kSPIRV;

/** The tag of the tool that compiles the shaders for the device of the platform. */
#if REX_PLATFORM_MAC
#define REX_HLSL_RUN_TAG "[metal]"
#else
#define REX_HLSL_RUN_TAG "[dxc]"
#endif

/** The file name of kStageConstantsShader in the folder of an HLSLCompiler. */
inline constexpr const char* kStageConstantsShaderName = "stage_constants.hlsli";

/**
 * Two functions that read one constant of a stage where the emitted code reads it, for a shader
 * that a test writes. On Direct3D 12 the file declares the three constant buffers too.
 */
inline constexpr const char* kStageConstantsShader = R"(
#include "rexglue_shader_arithmetic.hlsli"

#ifdef __spirv__

uint4 readVertexConstant(uint index)
{
    return vk::RawBufferLoad<uint4>(g_PushConstants.VertexShaderConstants + index * 16u, 0x10);
}

uint4 readPixelConstant(uint index)
{
    return vk::RawBufferLoad<uint4>(g_PushConstants.PixelShaderConstants + index * 16u, 0x10);
}

#else

cbuffer VertexShaderConstants : register(b0, space4)
{
    uint4 g_VertexConstants[256];
};
cbuffer PixelShaderConstants : register(b1, space4)
{
    uint4 g_PixelConstants[256];
};
cbuffer SharedConstants : register(b2, space4)
{
    REX_SHARED_CONSTANT_MEMBERS
};

uint4 readVertexConstant(uint index)
{
    return g_VertexConstants[index];
}

uint4 readPixelConstant(uint index)
{
    return g_PixelConstants[index];
}

#endif
)";

/**
 * Float bit patterns that a path must keep. They are signaling NaNs, quiet NaNs, denormals, both
 * zeros, both infinities and normal numbers.
 */
inline constexpr rex::u32 kHLSLBitPatterns[] = {
    0x7F800001, 0xFF800001, 0x7FA00000, 0x7FBFFFFF, 0x7FC00000, 0xFFC00000, 0x7FC12345,
    0x7FFFFFFF, 0x00000001, 0x80000001, 0x00400000, 0x807FFFFF, 0x80000000, 0x00000000,
    0x00800000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7F7FFFFF,
};

/** @return The bits of the four components. */
inline Bits4 GetBits(const Float4& value) {
  return std::bit_cast<Bits4>(value);
}

/** @return The four floats that hold the bits. */
inline Float4 FromBits(const Bits4& bits) {
  return std::bit_cast<Float4>(bits);
}

/**
 * Builds one record for each entry of kHLSLBitPatterns. Record i holds the patterns i to i + 3,
 * so every pattern passes through every component.
 */
inline std::vector<Bits4> MakeBitPatternRecords() {
  constexpr size_t kCount = std::size(kHLSLBitPatterns);
  std::vector<Bits4> records(kCount);
  for (size_t i = 0; i < kCount; ++i) {
    for (size_t j = 0; j < 4; ++j) {
      records[i][j] = kHLSLBitPatterns[(i + j) % kCount];
    }
  }
  return records;
}

/**
 * Translates a program to HLSL. A program the translator refuses fails the test with the reason.
 *
 * @param program The microcode.
 * @param fixture The container fields around it.
 * @param layout Where the emitted code finds its inputs.
 * @return The HLSL text.
 */
inline std::string TranslateHLSL(const shader_test::Program& program, shader_test::Fixture fixture,
                                 const rex::xenos::ShaderBindingLayout& layout) {
  fixture.microcode = program.Words();
  const shader_test::Built built = shader_test::Build(fixture);
  auto container = rex::xenos::ShaderContainer::Parse(built.bytes);
  REQUIRE(container.has_value());
  auto text = rex::gpu::HLSLShaderTranslator::Translate(*container, layout);
  if (!text) {
    FAIL("the HLSL translator refused the shader, " << text.error().message);
  }
  return std::move(text->text);
}

/**
 * Compiles HLSL text with the dxc executable of the machine, in a temporary folder that holds the
 * reference header, the shared constant include of a layout and the stage constant include. A
 * machine without dxc fails the test.
 */
class HLSLDxcCompiler {
 public:
  /** @param layout The layout of every shader the object compiles. It must outlive the object. */
  explicit HLSLDxcCompiler(const rex::xenos::ShaderBindingLayout& layout) : layout_(layout) {
    auto tool = rexglue::cli::FindDxc({});
    if (!tool) {
      FAIL("no dxc executable, " << tool.error().message);
    }
    tool_ = std::move(*tool);
    rex::test::WriteReferenceShaderFiles(folder_.path);
    auto shared = rexglue::cli::RenderSharedConstantsShader(layout);
    REQUIRE(shared);
    WriteText(folder_.path / rex::xenos::kSharedConstantsShaderName, *shared);
    WriteText(folder_.path / kStageConstantsShaderName, kStageConstantsShader);
  }

  /**
   * Compiles one shader with the arguments a build of the layout uses.
   *
   * @param text The HLSL text, emitted or written by a test.
   * @param type The stage.
   * @param target The object format.
   * @param more_arguments Arguments after the ones of the build.
   * @return The object. A failed compile fails the test with the text and the output of dxc.
   */
  std::vector<rex::u8> Compile(const std::string& text, rex::xenos::ShaderContainerType type,
                               rexglue::cli::ShaderTarget target = kHLSLRunTarget,
                               const std::vector<std::string>& more_arguments = {}) {
    const std::string name = std::format("shader{}", count_++);
    rexglue::cli::DxcRequest request;
    request.source = folder_.path / (name + ".hlsl");
    WriteText(request.source, text);
    request.arguments = rexglue::cli::MakeCompileArguments(layout_, target, type, {folder_.path});
    request.arguments.insert(request.arguments.end(), more_arguments.begin(), more_arguments.end());
    request.object = folder_.path / (name + ".obj");
    request.dependencies = folder_.path / (name + ".d");
    rexglue::cli::DxcOutput output = rexglue::cli::RunDxc(tool_, request, std::chrono::minutes(5));
    diagnostics_ = output.diagnostics;
    if (!output.ok) {
      FAIL("dxc failed, " << output.diagnostics << "\n" << text);
    }
    return std::move(output.object);
  }

  /** Compiles one shader to DXIL and returns its text form. */
  std::string Disassemble(const std::string& text, rex::xenos::ShaderContainerType type) {
    const std::filesystem::path assembly = folder_.path / std::format("shader{}.txt", count_);
    Compile(text, type, rexglue::cli::ShaderTarget::kDXIL,
            {"-Fc", rex::string::PathToUTF8(assembly)});
    return ReadText(assembly);
  }

  const rexglue::cli::DxcTool& GetTool() const { return tool_; }

  /** @return What dxc printed for the last compile. */
  const std::string& GetDiagnostics() const { return diagnostics_; }

 private:
  const rex::xenos::ShaderBindingLayout& layout_;
  TempFolder folder_;
  rexglue::cli::DxcTool tool_;
  std::string diagnostics_;
  rex::u32 count_ = 0;
};

/** The descriptor index tables at the start of the shared block, in their order. */
enum class HLSLDescriptorTable : rex::u8 {
  kTexture2D,
  kTexture3D,
  kTextureCube,
  kSampler,
};

/**
 * The bytes of the shared block of a layout. A value is written at the offset of its entry in the
 * shared constant table, which is the offset the generated C++ struct gives the member with that
 * name. The block starts as zeros.
 */
class HLSLSharedConstants {
 public:
  /** @param layout The layout that holds the table. It must outlive the object. */
  explicit HLSLSharedConstants(const rex::xenos::ShaderBindingLayout& layout) : layout_(&layout) {
    rex::u32 size = 4 * layout.descriptor_table_bytes;
    for (const rex::xenos::SharedConstant& constant : layout.shared_constants) {
      size = std::max(size, constant.offset + rex::xenos::GetSharedConstantSize(constant));
    }
    bytes_.resize((size_t{size} + 15) / 16 * 16);
  }

  /**
   * Writes one value, or one row of an array.
   *
   * @param name The HLSL identifier of the entry.
   * @param value The value, with the size of the type of the entry.
   * @param row The row of an array entry.
   */
  template <typename T>
  void Set(std::string_view name, const T& value, rex::u32 row = 0) {
    static_assert(std::is_trivially_copyable_v<T>);
    const rex::xenos::SharedConstant* constant = layout_->FindSharedConstant(name);
    REQUIRE(constant != nullptr);
    const size_t size = sizeof(T);
    REQUIRE(size == size_t{4} * rex::xenos::GetSharedConstantWidth(constant->type));
    REQUIRE(row < std::max(constant->count, rex::u32{1}));
    std::memcpy(bytes_.data() + constant->offset + size_t{16} * row, &value, size);
  }

  /**
   * Writes the descriptor index of one fetch constant into one table. A texture table is written
   * for the exact slots too, when the layout has their shared constant.
   */
  void SetDescriptorIndex(HLSLDescriptorTable table, rex::u32 fetch_constant, rex::u32 index) {
    REQUIRE(fetch_constant * 4 < layout_->descriptor_table_bytes);
    std::memcpy(bytes_.data() +
                    size_t{std::to_underlying(table)} * layout_->descriptor_table_bytes +
                    size_t{fetch_constant} * 4,
                &index, sizeof(index));
    const rex::xenos::SharedConstant* exact =
        layout_->FindSharedConstant(rex::xenos::kExactTextureIndexesName);
    if (table != HLSLDescriptorTable::kSampler && exact != nullptr) {
      const rex::u32 element =
          std::to_underlying(table) * (layout_->descriptor_table_bytes / 4) + fetch_constant;
      REQUIRE(element < exact->count * 4);
      std::memcpy(bytes_.data() + exact->offset + size_t{element} * 4, &index, sizeof(index));
    }
  }

  const std::vector<rex::u8>& GetBytes() const { return bytes_; }

 private:
  const rex::xenos::ShaderBindingLayout* layout_;
  std::vector<rex::u8> bytes_;
};

}  // namespace rex::test
