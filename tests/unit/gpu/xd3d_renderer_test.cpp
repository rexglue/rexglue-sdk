/**
 * @file        tests/unit/gpu/xd3d_renderer_test.cpp
 * @brief       The XD3D renderer behind a kernel device without a window, on WARP or Vulkan
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "rex_test.h"
#include "object_app.h"

#include <catch2/benchmark/catch_benchmark.hpp>
#include <catch2/generators/catch_generators.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <future>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <rex/gpu/xd3d.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/guest.h>
#include <rex/hash.h>
#include <rex/kernel/xd3d.h>
#include <rex/kernel/function_dispatcher.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/shim.h>
#include <rex/kernel/thread_state.h>
#include <rex/kernel/title_runtime.h>
#include <rex/logging/logger.h>
#include <rex/module.h>
#include <rex/path_settings.h>
#include <rex/platform/file.h>
#include <rex/platform/native_window.h>
#include <rex/platform/thread.h>
#include <rex/ppc/context.h>
#include <rex/ppc/image.h>
#include <rex/ppc/recompiled_code.h>
#include <rex/settings_registry.h>
#include <rex/title.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/shader_cache.h>
#include <rex/xenos/state.h>
#include <rex/xenos/texture.h>

#include "codegen/tool_runtime.h"
#include "elapsed.h"
#include "gpu/cpu_code_emitter.h"
#include "gpu/shader_container_builder.h"
#include "gpu/vulkan_test_device.h"
#include "gpu/xd3d/format.h"
#include "gpu/xenos/texture_value_rows.h"
#include "kernel/test_access.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "shadergen/shader_binding_layout.h"
#include "shadergen/shadergen_build.h"
#include "shadergen/shadergen_cache.h"
#include "shadergen/texture_gamma_code.h"
#include "temp_folder.h"
#include "test_memory.h"

#if REX_PLATFORM_WIN32
#include <windows.h>
#endif

namespace {

using namespace std::chrono_literals;

namespace xd3d = rex::gpu::xd3d;
namespace kernel_xd3d = rex::kernel::xd3d;

constexpr rex::u32 kFormat = static_cast<rex::u32>(rex::xenos::TextureFormat::k_8_8_8_8);
constexpr rex::u32 kWidth = 64;
constexpr rex::u32 kHeight = 32;
constexpr rex::u64 kTargetPixels = rex::u64{kWidth} * kHeight;
constexpr rex::u32 kClearTarget = 1;
constexpr rex::u32 kImmediate = 0x80000000;
constexpr bool kD3D12 = REX_PLATFORM_WIN32;
constexpr rex::u32 kConstantNaN = 0x7FC12345;
constexpr std::array<rex::f32, 8> kTargetStrip{-2.0f, 2.0f, 2.0f, 2.0f, -2.0f, -2.0f, 2.0f, -2.0f};
// Covers the left half of the target with and without the half pixel shift.
constexpr std::array<rex::f32, 8> kLeftStrip{-2.0f, 2.0f,  -0.0078125f, 2.0f,
                                             -2.0f, -2.0f, -0.0078125f, -2.0f};

// A zstd frame with one stored block, which holds the encoded header of an empty SPIR-V module.
constexpr rex::u8 kSPIRVFrame[] = {
    0x28, 0xB5, 0x2F, 0xFD, 0x20, 32,        // zstd header with the decoded size
    0x01, 0x01, 0x00,                        // last block, stored, 32 bytes
    24,   0,    0,    0,                     // encoded size of the module
    0x4C, 0x4F, 0x4D, 0x53,                  // smol-v
    0x00, 0x00, 0x01, 0x01,                  // SPIR-V 1.0 in encoding 1
    0,    0,    0,    0,    1,    0,  0, 0,  // generator and bound
    0,    0,    0,    0,                     // schema
    20,   0,    0,    0,                     // decoded size of the module
    0,    0,    0,    0,                     // no module without the alpha test
};
// A zstd frame with one stored block of four bytes.
constexpr rex::u8 kDXILFrame[] = {0x28, 0xB5, 0x2F, 0xFD, 0x20, 4, 0x21, 0x00, 0x00, 0, 0, 0, 0};
constexpr rex::xenos::ShaderCacheEntry kShaderEntries[] = {
    {.hash = 1, .dxil_size = 4, .spirv_size = 20}};
constexpr rex::xenos::ShaderLayoutConstant kShaderConstants[] = {
    {.name = "g_PointSize", .offset = 0, .size = 8}};
constexpr rex::xenos::ShaderCache kShaderCache(kShaderEntries, {.bytes = kDXILFrame, .size = 4},
                                               {.bytes = kSPIRVFrame, .size = 20}, {},
                                               {.constants = kShaderConstants,
                                                .inputs = {},
                                                .shared_constants_size = 16,
                                                .constant_register_space = 10});

class NoInterrupts final : public rex::IGuestInterrupts {
 public:
  rex::Result<void> RaiseGraphicsInterrupt(rex::u32, rex::u32) override { return {}; }
  rex::Result<void> RunInterruptRoutine(rex::u32, std::span<const rex::u64>, rex::u32) override {
    return {};
  }
  rex::Result<rex::ScopeGuard> StartHostThread(
      std::string_view, rex::MoveOnlyFunction<void(std::stop_token)>) override {
    return rex::Err<rex::ScopeGuard>(rex::ErrorCategory::kRuntime, "no host threads");
  }
};

// The thread that presents, a test in place of the SDK for kTest.
enum class Presenter : rex::u8 { kSDK, kTest };

class DeviceProvider final : public rex::Module {
 public:
  DeviceProvider(xd3d::RenderDevice& device, Presenter presenter)
      : device_(device), presenter_(presenter) {}

  REX_MODULE_NAME(rex::ModuleName("test_xd3d_device"))
  REX_SERVES_FROM(device_, xd3d::RenderDevice)

  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    modules_ = factory.Get<rex::IModuleManager>();
    return {};
  }

  rex::Result<void> PreInit(rex::IModuleManager& modules) override {
    return presenter_ == Presenter::kTest ? modules.Load(rex::modules::kGraphicsXD3D)
                                          : rex::Result<void>{};
  }

  rex::gpu::IGraphicsDriver* GetDriver() const {
    return modules_->GetInterface<rex::gpu::IGraphicsDriver>(rex::modules::kGraphicsXD3D);
  }

 private:
  xd3d::RenderDevice& device_;
  Presenter presenter_;
  rex::IModuleManager* modules_ = nullptr;
};

class RendererApp final : public rex::test::ObjectApp<rex::codegen::ToolApp> {
 public:
  RendererApp(rex::IModule& device_module, Presenter presenter, std::string_view command_thread)
      : ObjectApp("xd3d_renderer_test"),
        device_module_(device_module),
        presenter_(presenter),
        command_thread_(command_thread) {
    rex::test::ReleaseTestMemory();
    rex::test::ResetTitlePaths();
  }

  // The caller keeps the device module, and the modules stop before the app is destroyed.
  ~RendererApp() override { Shutdown(); }

  rex::Result<rex::codegen::ToolRuntime> OpenTitle() { return Open(folder_.path); }

  void SetValidation(bool enable) { validation_ = enable; }

 protected:
  std::vector<rex::DeclaredModule> DeclareModules() override {
    std::vector<rex::DeclaredModule> list = ObjectApp::DeclareModules();
    list.push_back(
        {.name = device_module_.GetName(), .is_required = true, .compiled_in = &device_module_});
    list.push_back({.name = rex::modules::kGraphicsXD3D});
    return list;
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(ToolApp::OnConfigure(settings));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(REX_PATHS().cache_root.SetText(rex::SettingLayer::kTitle,
                                                (folder_.path / "cache").string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "gpu.xd3d.host_api",
                                  kD3D12 ? "d3d12" : "vulkan"));
    REX_TRY_VOID(
        settings.SetText(rex::SettingLayer::kTitle, "gpu.xd3d.command_thread", command_thread_));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle,
                                  kD3D12 ? "gpu.d3d12.debug" : "gpu.vulkan.validation",
                                  validation_ ? "true" : "false"));
    if (kD3D12) {
      REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "gpu.d3d12.adapter", "-2"));
    }
    return GetGraphics().GetSettings().driver.SetText(
        rex::SettingLayer::kTitle, presenter_ == Presenter::kTest ? "none" : "rexgpu-xd3d");
  }

 private:
  rex::IModule& device_module_;
  Presenter presenter_;
  std::string command_thread_;
  bool validation_ = true;
  rex::test::TempFolder folder_{"rex_xd3d_"};
};

struct XD3DTitleImage {
  explicit XD3DTitleImage(bool layout = true, bool absent = true) {
    if (layout) {
      values.push_back({"xd3d.constants_offset", 0x100});
      values.push_back({"xd3d.registers_offset", 0x2100});
      values.push_back({"xd3d.dirty_masks_offset", 0x40});
    }
    if (absent) {
      for (const auto& entry : rex::kernel::shim::kRegistry) {
        if (entry.group == rex::kernel::shim::Group::kXD3D) {
          names.push_back("xd3d.absent." + std::string(entry.name));
        }
      }
      for (const std::string& name : names) {
        values.push_back({name.c_str(), 1});
      }
    }
    values.push_back({nullptr, 0});
    image = rex::test::MakeTitleImage();
    image.shim_values = values.data();
    image.shader_cache = []() -> const rex::xenos::ShaderCache& { return kShaderCache; };
  }

  std::vector<std::string> names;
  std::vector<rex::ppc::PPCShimConfigValue> values;
  rex::ppc::PPCImage image{};
};

std::vector<rex::u8> GetTitleShaderContainer(bool vertex) {
  shader_test::Fixture fixture;
  fixture.vertex = vertex;
  return shader_test::Build(fixture).bytes;
}

// Past the values of the XD3D layout.
constexpr rex::u32 kProjectIndexOffset = 2528;

rex::xenos::ShaderBindingLayout MakeProjectLayout() {
  rex::xenos::ShaderBindingLayout layout = rex::xenos::MakeXD3DLayout();
  layout.shared_constants.push_back(
      {"g_ProjectTextureIndex", rex::xenos::SharedConstantType::kUint, kProjectIndexOffset, 0});
  return layout;
}

class DrawShaders {
 public:
  DrawShaders() {
    using rex::xenos::GeometryShaderType;
    using rex::xenos::ShaderContainerType;
    constexpr rex::u64 kVertexHash = 1;
    constexpr rex::u64 kPixelHash = 2;
    constexpr rex::u64 kNegativeTexelHash = 3;
    constexpr rex::u64 kBlueTexelHash = 4;
    constexpr rex::u64 kSecondRowTexelHash = 5;
    constexpr rex::u64 kFarVertexHash = 6;
    constexpr rex::u64 kNaNConstantHash = 7;
    constexpr rex::u64 kEqualTexelHash = 8;
    constexpr rex::u64 kFullscreenVertexHash = 9;
    constexpr rex::u64 kSecondLevelTexelHash = 10;
    constexpr rex::u64 kCopyTexelHash = 11;
    constexpr rex::u64 kLastFaceHash = 12;
    constexpr rex::u64 kIndexedVertexHash = 13;
    constexpr rex::u64 kConstantDepthVertexHash = 14;
    constexpr rex::u64 kProjectTexelHash = 15;
    constexpr rex::u64 kFilteredTexelHash = 16;
    constexpr rex::u64 kSecondSliceTexelHash = 17;
    constexpr rex::u64 kLastFaceTexelHash = 18;
    constexpr rex::u64 kPositiveTexelHash = 19;
    const rex::test::TempFolder work{"rex_xd3d_shaders_"};
    rexglue::cli::BuildInput input;
    input.layout = layout_;
    input.targets = {kD3D12 ? rexglue::cli::ShaderTarget::kDXIL
                            : rexglue::cli::ShaderTarget::kSPIRV};
    input.work_directory = work.path;

    std::string declarations =
        rex::xenos::RenderGeometryShader(layout_, GeometryShaderType::kClipPlane);
    declarations.erase(declarations.rfind("#include"));
    const std::string vertex_text = declarations + R"(
rexGeometryInput main([[vk::location(0)]] uint2 position : POSITION0)
{
    rexGeometryInput output = (rexGeometryInput)0;
    output.position = float4(asfloat(position), VERTEX_DEPTH, 1.0);
    output.position.xy += g_HalfPixelOffset * output.position.w;
    return output;
}
)";
    const std::string indexed_vertex_text = declarations + R"(
rexGeometryInput main([[vk::location(0)]] uint2 position : POSITION0,
                      [[vk::location(5)]] uint expectedIndex : TEXCOORD0,
                      uint vertexIndex : SV_VertexID)
{
    rexGeometryInput output = (rexGeometryInput)0;
    const bool isExpected = int(vertexIndex) + g_VertexIndexOffset == asint(expectedIndex);
    output.position = float4(asfloat(position), isExpected ? 0.0 : 2.0, 1.0);
    output.position.xy += g_HalfPixelOffset * output.position.w;
    return output;
}
)";
    const std::string texture_text =
        "Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);\n"
        "#ifdef __spirv__\n"
        "struct PushConstants { uint64_t vertex; uint64_t pixel; uint64_t shared_block; };\n"
        "[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;\n"
        "#define TEXTURE_INDEX vk::RawBufferLoad<uint>(g_PushConstants.shared_block)\n"
        "#define TEXTURE_INDEX_1 vk::RawBufferLoad<uint>(g_PushConstants.shared_block + 4)\n"
        "#else\n"
        "cbuffer TextureIndexes : register(" +
        layout_.shared_cbuffer_register + R"()
{
    uint TEXTURE_INDEX;
    uint TEXTURE_INDEX_1;
};
#endif
)";
    const std::string texel_text = texture_text + R"(
#ifndef LEVEL
#define LEVEL 0
#endif
float4 main() : SV_Target0
{
    const float4 texel = g_Texture2DDescriptorHeap[TEXTURE_INDEX].Load(int3(0, ROW, LEVEL));
    if (!(CONDITION))
    {
        discard;
    }
    return float4(1, 1, 1, 1);
}
)";
    // The index of the texture comes from the constant that the project added.
    const std::string project_texel_text =
        "Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);\n"
        "#ifdef __spirv__\n"
        "struct PushConstants { uint64_t vertex; uint64_t pixel; uint64_t shared_block; };\n"
        "[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;\n"
        "#define TEXTURE_INDEX vk::RawBufferLoad<uint>(g_PushConstants.shared_block + " +
        std::to_string(kProjectIndexOffset) +
        ")\n"
        "#else\n"
        "cbuffer TextureIndexes : register(" +
        layout_.shared_cbuffer_register + ") { uint TEXTURE_INDEX : packoffset(c" +
        std::to_string(kProjectIndexOffset / 16) +
        "); };\n"
        "#endif\n"
        R"(
float4 main() : SV_Target0
{
    if (!(g_Texture2DDescriptorHeap[TEXTURE_INDEX].Load(int3(0, 0, 0)).z > 0.5))
    {
        discard;
    }
    return float4(1, 1, 1, 1);
}
)";
    // The entries of slot 0 in the tables of the 2D indices, the 3D indices, the cube indices and
    // the samplers, which follow each other.
    const auto table_text =
        [this](std::initializer_list<std::pair<std::string_view, rex::u32>> entries) {
          std::string spirv =
              "struct PushConstants { uint64_t vertex; uint64_t pixel; uint64_t shared_block; };\n"
              "[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;\n";
          std::string d3d12 =
              "cbuffer TextureIndexes : register(" + layout_.shared_cbuffer_register + ") {";
          for (const auto& [name, table] : entries) {
            const rex::u32 offset = table * layout_.descriptor_table_bytes;
            spirv += "#define " + std::string(name) +
                     " vk::RawBufferLoad<uint>(g_PushConstants.shared_block + " +
                     std::to_string(offset) + ")\n";
            d3d12 += " uint " + std::string(name) + " : packoffset(c" +
                     std::to_string(offset / 16) + "." + std::string(1, "xyzw"[offset % 16 / 4]) +
                     ");";
          }
          return "#ifdef __spirv__\n" + spirv + "#else\n" + d3d12 + " };\n#endif\n";
        };
    const std::string second_slice_texel_text =
        "Texture3D<float4> g_Texture3DDescriptorHeap[] : register(t0, space1);\n" +
        table_text({{"TEXTURE_INDEX", 1}}) + R"(
float4 main() : SV_Target0
{
    if (!(g_Texture3DDescriptorHeap[TEXTURE_INDEX].Load(int4(0, 0, 1, 0)).z > 0.5))
    {
        discard;
    }
    return float4(1, 1, 1, 1);
}
)";
    const std::string last_face_texel_text =
        "TextureCube<float4> g_TextureCubeDescriptorHeap[] : register(t0, space2);\n"
        "SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);\n" +
        table_text({{"TEXTURE_INDEX", 2}, {"SAMPLER_INDEX", 3}}) + R"(
float4 main() : SV_Target0
{
    const float4 texel = g_TextureCubeDescriptorHeap[TEXTURE_INDEX].SampleLevel(
        g_SamplerDescriptorHeap[SAMPLER_INDEX], float3(0, 0, -1), 0);
    if (!(texel.z > 0.5))
    {
        discard;
    }
    return float4(1, 1, 1, 1);
}
)";
    const std::string filtered_texel_text =
        "Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);\n"
        "SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);\n" +
        table_text({{"TEXTURE_INDEX", 0}, {"SAMPLER_INDEX", 3}}) +
        R"(
float4 main() : SV_Target0
{
    const float4 texel = g_Texture2DDescriptorHeap[TEXTURE_INDEX].SampleLevel(
        g_SamplerDescriptorHeap[SAMPLER_INDEX], float2(0.5, 0.5), 0);
    if (!(texel.z > 62.0 / 255.0 && texel.z < 67.0 / 255.0))
    {
        discard;
    }
    return float4(1, 1, 1, 1);
}
)";
    const std::string constant_text =
        "#ifdef __spirv__\n"
        "struct PushConstants { uint64_t vertex; uint64_t pixel; uint64_t shared_block; };\n"
        "[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;\n"
        "#define CONSTANT_BITS vk::RawBufferLoad<uint>(g_PushConstants.pixel)\n"
        "#else\n"
        "cbuffer PixelConstants : register(" +
        layout_.pixel_constants.cbuffer_register + R"()
{
    uint CONSTANT_BITS;
};
#endif
float4 main() : SV_Target0
{
    if (CONSTANT_BITS != )" +
        std::to_string(kConstantNaN) + R"(u)
    {
        discard;
    }
    return float4(1, 1, 1, 1);
}
)";
    const std::string constant_depth_text =
        "#ifdef __spirv__\n"
        "#define VERTEX_DEPTH vk::RawBufferLoad<float>(g_PushConstants." +
        layout_.vertex_constants.push_member +
        ")\n"
        "#else\n"
        "cbuffer VertexConstants : register(" +
        layout_.vertex_constants.cbuffer_register + R"()
{
    float VERTEX_DEPTH;
};
#endif
)";
    const std::string pass_text = R"(
#ifdef __spirv__
struct PassConstants { [[vk::offset(24)]] uint texture_index; };
[[vk::push_constant]] ConstantBuffer<PassConstants> g_PassConstants;
#define PASS_TEXTURE_INDEX g_PassConstants.texture_index
#else
cbuffer PassConstants : register(b3, space10)
{
    uint PASS_TEXTURE_INDEX;
};
#endif
)";
    const std::string copy_texel_text = pass_text + R"(
Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);
float4 main(float4 position : SV_Position) : SV_Target0
{
    return g_Texture2DDescriptorHeap[PASS_TEXTURE_INDEX].Load(int3(int2(position.xy), 0));
}
)";
    const std::string last_face_text = pass_text + R"(
TextureCube<float4> g_TextureCubeDescriptorHeap[] : register(t0, space0);
SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);
float4 main() : SV_Target0
{
    return g_TextureCubeDescriptorHeap[PASS_TEXTURE_INDEX].SampleLevel(g_SamplerDescriptorHeap[0],
                                                                       float3(0, 0, -1), 0);
}
)";
    const std::string equal_texel_text = texture_text + R"(
float4 main(float4 position : SV_Position) : SV_Target0
{
    int3 texel = int3(int2(position.xy), 0);
    float4 difference = abs(g_Texture2DDescriptorHeap[TEXTURE_INDEX].Load(texel) -
                            g_Texture2DDescriptorHeap[TEXTURE_INDEX_1].Load(texel));
    if (any(difference > 1.5 / 255.0))
    {
        discard;
    }
    return float4(1, 1, 1, 1);
}
)";

    input.shaders = {
        {.hash = kVertexHash,
         .name = "vertex",
         .type = ShaderContainerType::kVertex,
         .text = "#define VERTEX_DEPTH 0.0\n" + vertex_text},
        {.hash = kFarVertexHash,
         .name = "far_vertex",
         .type = ShaderContainerType::kVertex,
         .text = "#define VERTEX_DEPTH 2.0\n" + vertex_text},
        {.hash = kConstantDepthVertexHash,
         .name = "constant_depth_vertex",
         .type = ShaderContainerType::kVertex,
         .text = constant_depth_text + vertex_text},
        {.hash = kIndexedVertexHash,
         .name = "indexed_vertex",
         .type = ShaderContainerType::kVertex,
         .text = indexed_vertex_text},
        {.hash = kFullscreenVertexHash,
         .name = "fullscreen_vertex",
         .type = ShaderContainerType::kVertex,
         .text = "float4 main(uint index : SV_VertexID) : SV_Position\n"
                 "{\n"
                 "    float2 corner = float2((index << 1) & 2, index & 2);\n"
                 "    return float4(corner * 2.0 - 1.0, 0.0, 1.0);\n"
                 "}\n"},
        {.hash = kPixelHash,
         .name = "pixel",
         .type = ShaderContainerType::kPixel,
         .text = "float4 main() : SV_Target0 { return float4(1, 1, 1, 1); }\n"},
        {.hash = kNegativeTexelHash,
         .name = "negative_texel",
         .type = ShaderContainerType::kPixel,
         .text = "#define ROW 0\n#define CONDITION texel.x <= -0.5\n" + texel_text},
        {.hash = kBlueTexelHash,
         .name = "blue_texel",
         .type = ShaderContainerType::kPixel,
         .text = "#define ROW 0\n#define CONDITION texel.z > 0.5\n" + texel_text},
        {.hash = kPositiveTexelHash,
         .name = "positive_texel",
         .type = ShaderContainerType::kPixel,
         .text = "#define ROW 0\n#define CONDITION texel.z > 0.0\n" + texel_text},
        {.hash = kProjectTexelHash,
         .name = "project_texel",
         .type = ShaderContainerType::kPixel,
         .text = project_texel_text},
        {.hash = kFilteredTexelHash,
         .name = "filtered_texel",
         .type = ShaderContainerType::kPixel,
         .text = filtered_texel_text},
        {.hash = kSecondSliceTexelHash,
         .name = "second_slice_texel",
         .type = ShaderContainerType::kPixel,
         .text = second_slice_texel_text},
        {.hash = kLastFaceTexelHash,
         .name = "last_face_texel",
         .type = ShaderContainerType::kPixel,
         .text = last_face_texel_text},
        {.hash = kSecondRowTexelHash,
         .name = "second_row_texel",
         .type = ShaderContainerType::kPixel,
         .text = "#define ROW 1\n#define CONDITION texel.z > 0.5\n" + texel_text},
        {.hash = kSecondLevelTexelHash,
         .name = "second_level_texel",
         .type = ShaderContainerType::kPixel,
         .text = "#define ROW 0\n#define LEVEL 1\n#define CONDITION texel.z > 0.5\n" + texel_text},
        {.hash = kCopyTexelHash,
         .name = "copy_texel",
         .type = ShaderContainerType::kPixel,
         .text = copy_texel_text},
        {.hash = kLastFaceHash,
         .name = "last_face",
         .type = ShaderContainerType::kPixel,
         .text = last_face_text},
        {.hash = kNaNConstantHash,
         .name = "nan_constant",
         .type = ShaderContainerType::kPixel,
         .text = constant_text},
        {.hash = kEqualTexelHash,
         .name = "equal_texel",
         .type = ShaderContainerType::kPixel,
         .text = equal_texel_text},
        {.hash = rex::xenos::kRectangleGeometryShaderHash,
         .name = "rectangle_geometry",
         .text = rex::xenos::RenderGeometryShader(layout_, GeometryShaderType::kRectangle),
         .is_geometry_shader = true},
        {.hash = rex::xenos::kClipPlaneGeometryShaderHash,
         .name = "clip_plane_geometry",
         .text = rex::xenos::RenderGeometryShader(layout_, GeometryShaderType::kClipPlane),
         .is_geometry_shader = true},
        {.hash = rex::xenos::kClipPlaneLineGeometryShaderHash,
         .name = "clip_plane_line_geometry",
         .text = rex::xenos::RenderGeometryShader(layout_, GeometryShaderType::kClipPlaneLine),
         .is_geometry_shader = true},
        {.hash = rex::xenos::kClipPlanePointGeometryShaderHash,
         .name = "clip_plane_point_geometry",
         .text = rex::xenos::RenderGeometryShader(layout_, GeometryShaderType::kClipPlanePoint),
         .is_geometry_shader = true}};

    rexglue::cli::BuildOutput output;
    const rex::Result<void> compiled = rexglue::cli::CompileShaders(input, output);
    INFO((compiled ? std::string() : compiled.error().message));
    REQUIRE(compiled);
    INFO((output.failures.empty() ? std::string() : output.failures.front()));
    REQUIRE(output.failures.empty());

    std::vector<rexglue::cli::CompiledShader> cached;
    for (rexglue::cli::CompiledShader& shader : output.shaders) {
      if (shader.is_geometry_shader) {
        cached.push_back(std::move(shader));
      } else {
        (shader.hash == kVertexHash                ? vertex_
         : shader.hash == kFarVertexHash           ? far_vertex_
         : shader.hash == kIndexedVertexHash       ? indexed_vertex_
         : shader.hash == kConstantDepthVertexHash ? constant_depth_vertex_
         : shader.hash == kFullscreenVertexHash    ? fullscreen_vertex_
         : shader.hash == kPixelHash               ? pixel_
         : shader.hash == kBlueTexelHash           ? blue_texel_
         : shader.hash == kPositiveTexelHash       ? positive_texel_
         : shader.hash == kProjectTexelHash        ? project_texel_
         : shader.hash == kFilteredTexelHash       ? filtered_texel_
         : shader.hash == kSecondSliceTexelHash    ? second_slice_texel_
         : shader.hash == kLastFaceTexelHash       ? last_face_texel_
         : shader.hash == kSecondRowTexelHash      ? second_row_texel_
         : shader.hash == kSecondLevelTexelHash    ? second_level_texel_
         : shader.hash == kCopyTexelHash           ? copy_texel_
         : shader.hash == kLastFaceHash            ? last_face_
         : shader.hash == kNaNConstantHash         ? nan_constant_
         : shader.hash == kNegativeTexelHash       ? negative_texel_
                                                   : equal_texel_) = std::move(shader);
      }
    }
    for (const bool vertex : {true, false}) {
      const rex::Result<rex::u64> hash = rex::xenos::GetShaderHash(GetTitleShaderContainer(vertex));
      REQUIRE(hash);
      cached.push_back(vertex ? vertex_ : pixel_);
      cached.back().hash = *hash;
    }
    auto files = rexglue::cli::RenderShaderCache(cached, input.targets);
    INFO((files ? std::string() : files.error().message));
    REQUIRE(files);
    files_ = std::move(*files);

    for (const rex::xenos::SharedConstant& constant : layout_.shared_constants) {
      const rex::u32 size = rex::xenos::GetSharedConstantSize(constant);
      shared_constants_size_ =
          std::max(shared_constants_size_, (constant.offset + size + 15) / 16 * 16);
      constants_.push_back({.name = constant.name, .offset = constant.offset, .size = size});
    }
    value_constants_ = constants_;
    value_constants_.push_back(
        {.name = "g_TextureValues", .offset = shared_constants_size_, .size = kValueRowBytes});
    few_value_constants_ = constants_;
    few_value_constants_.push_back(
        {.name = "g_TextureValues", .offset = shared_constants_size_, .size = kFewValueRowBytes});
    for (const rex::xenos::VertexInputBinding& binding : layout_.vertex_inputs) {
      inputs_.push_back({.usage = static_cast<rex::u8>(binding.usage),
                         .usage_index = binding.usage_index,
                         .location = static_cast<rex::u8>(binding.location),
                         .decode_in_shader = true});
    }
    cache_ = CreateCache(files_.entries, inputs_);
  }

  std::unique_ptr<const rex::xenos::ShaderCache> CreateCache(
      std::span<const rex::xenos::ShaderCacheEntry> entries,
      std::span<const rex::xenos::ShaderVertexInput> inputs, bool half_pixel_offset = true,
      rex::u64 converted_vertex_format_mask = 0) const {
    return std::make_unique<const rex::xenos::ShaderCache>(
        entries,
        rex::xenos::CompressedShaderObjects{.bytes = files_.dxil, .size = files_.dxil_size},
        rex::xenos::CompressedShaderObjects{.bytes = files_.spirv, .size = files_.spirv_size},
        rex::xenos::CompressedShaderObjects{},
        rex::xenos::ShaderLayout{.constants = constants_,
                                 .inputs = inputs,
                                 .shared_constants_size = shared_constants_size_,
                                 .texture_slot_count = layout_.descriptor_table_bytes / 4,
                                 .constant_register_space = 10,
                                 .half_pixel_offset = half_pixel_offset,
                                 .converted_vertex_format_mask = converted_vertex_format_mask});
  }

  const rex::xenos::ShaderCache& GetCache() const { return *cache_; }
  xd3d::ShaderBytecode GetVertexShader() const {
    return {.d3d12 = vertex_.dxil, .vulkan = vertex_.spirv};
  }
  /** Places every vertex behind the far plane. */
  xd3d::ShaderBytecode GetFarVertexShader() const {
    return {.d3d12 = far_vertex_.dxil, .vulkan = far_vertex_.spirv};
  }
  /** Places a vertex behind the far plane when TEXCOORD0 does not hold its vertex index. */
  xd3d::ShaderBytecode GetIndexedVertexShader() const {
    return {.d3d12 = indexed_vertex_.dxil, .vulkan = indexed_vertex_.spirv};
  }
  /** Places every vertex at the depth in component x of vertex constant 0. */
  xd3d::ShaderBytecode GetConstantDepthVertexShader() const {
    return {.d3d12 = constant_depth_vertex_.dxil, .vulkan = constant_depth_vertex_.spirv};
  }
  /** Covers the target of a full screen pass with one triangle. */
  xd3d::ShaderBytecode GetFullscreenVertexShader() const {
    return {.d3d12 = fullscreen_vertex_.dxil, .vulkan = fullscreen_vertex_.spirv};
  }
  xd3d::ShaderBytecode GetPixelShader() const {
    return {.d3d12 = pixel_.dxil, .vulkan = pixel_.spirv};
  }
  /** Discards every pixel unless the first texel of texture 0 has a red value below -0.5. */
  xd3d::ShaderBytecode GetNegativeTexelShader() const {
    return {.d3d12 = negative_texel_.dxil, .vulkan = negative_texel_.spirv};
  }
  /** Discards every pixel unless the first texel of texture 0 has a blue value above 0.5. */
  xd3d::ShaderBytecode GetBlueTexelShader() const {
    return {.d3d12 = blue_texel_.dxil, .vulkan = blue_texel_.spirv};
  }
  /** Discards every pixel unless the first texel of texture 0 has a blue value above 0. */
  xd3d::ShaderBytecode GetPositiveTexelShader() const {
    return {.d3d12 = positive_texel_.dxil, .vulkan = positive_texel_.spirv};
  }
  /** Reads as GetBlueTexelShader does, with the texture index in g_ProjectTextureIndex. */
  xd3d::ShaderBytecode GetProjectTexelShader() const {
    return {.d3d12 = project_texel_.dxil, .vulkan = project_texel_.spirv};
  }
  /**
   * Discards every pixel unless the sampler of slot 0 reads 64.5 / 255 in blue between the two
   * texels of texture 0.
   */
  xd3d::ShaderBytecode GetFilteredTexelShader() const {
    return {.d3d12 = filtered_texel_.dxil, .vulkan = filtered_texel_.spirv};
  }
  /** Discards every pixel unless the second slice of volume 0 has a blue value above 0.5. */
  xd3d::ShaderBytecode GetSecondSliceTexelShader() const {
    return {.d3d12 = second_slice_texel_.dxil, .vulkan = second_slice_texel_.spirv};
  }
  /** Discards every pixel unless face 5 of cube 0 has a blue value above 0.5. */
  xd3d::ShaderBytecode GetLastFaceTexelShader() const {
    return {.d3d12 = last_face_texel_.dxil, .vulkan = last_face_texel_.spirv};
  }
  /** Copies the texels of the first texture of a full screen pass to a target of its size. */
  xd3d::ShaderBytecode GetCopyTexelShader() const {
    return {.d3d12 = copy_texel_.dxil, .vulkan = copy_texel_.spirv};
  }
  /** Fills the target of a full screen pass with the center of face 5 of its first texture. */
  xd3d::ShaderBytecode GetLastFaceShader() const {
    return {.d3d12 = last_face_.dxil, .vulkan = last_face_.spirv};
  }
  /** Discards each pixel whose texels in texture 0 and texture 1 differ. */
  xd3d::ShaderBytecode GetEqualTexelShader() const {
    return {.d3d12 = equal_texel_.dxil, .vulkan = equal_texel_.spirv};
  }
  /** Reads the first texel of the second row as GetBlueTexelShader reads that of the first. */
  xd3d::ShaderBytecode GetSecondRowTexelShader() const {
    return {.d3d12 = second_row_texel_.dxil, .vulkan = second_row_texel_.spirv};
  }
  /** Reads the first texel of the second level as GetBlueTexelShader reads that of the first. */
  xd3d::ShaderBytecode GetSecondLevelTexelShader() const {
    return {.d3d12 = second_level_texel_.dxil, .vulkan = second_level_texel_.spirv};
  }
  /**
   * The layout of the draw shaders with the value rows of 32 slots after the other constants, or
   * of 2 slots with `few`.
   */
  std::unique_ptr<const rex::xenos::ShaderCache> CreateValueRowCache(
      std::span<const rex::xenos::ShaderCacheEntry> entries,
      std::span<const rex::xenos::ShaderVertexInput> inputs, bool few = false) const {
    const rex::u32 row_bytes = few ? kFewValueRowBytes : kValueRowBytes;
    return std::make_unique<const rex::xenos::ShaderCache>(
        entries,
        rex::xenos::CompressedShaderObjects{.bytes = files_.dxil, .size = files_.dxil_size},
        rex::xenos::CompressedShaderObjects{.bytes = files_.spirv, .size = files_.spirv_size},
        rex::xenos::CompressedShaderObjects{},
        rex::xenos::ShaderLayout{.constants = few ? few_value_constants_ : value_constants_,
                                 .inputs = inputs,
                                 .shared_constants_size = shared_constants_size_ + row_bytes,
                                 .texture_slot_count = layout_.descriptor_table_bytes / 4,
                                 .constant_register_space = 10});
  }

  /** Discards every pixel unless component x of pixel constant 0 has the bits of kConstantNaN. */
  xd3d::ShaderBytecode GetNaNConstantShader() const {
    return {.d3d12 = nan_constant_.dxil, .vulkan = nan_constant_.spirv};
  }

 private:
  const rex::xenos::ShaderBindingLayout layout_ = MakeProjectLayout();
  // Three rows of four floats for each of 32 slots.
  static constexpr rex::u32 kValueRowBytes = 1536;
  static constexpr rex::u32 kFewValueRowBytes = 96;
  std::vector<rex::xenos::ShaderLayoutConstant> constants_;
  std::vector<rex::xenos::ShaderLayoutConstant> value_constants_;
  std::vector<rex::xenos::ShaderLayoutConstant> few_value_constants_;
  std::vector<rex::xenos::ShaderVertexInput> inputs_;
  rex::u32 shared_constants_size_ = 0;
  rexglue::cli::ShaderCacheFiles files_;
  std::unique_ptr<const rex::xenos::ShaderCache> cache_;
  rexglue::cli::CompiledShader vertex_;
  rexglue::cli::CompiledShader far_vertex_;
  rexglue::cli::CompiledShader indexed_vertex_;
  rexglue::cli::CompiledShader constant_depth_vertex_;
  rexglue::cli::CompiledShader pixel_;
  rexglue::cli::CompiledShader negative_texel_;
  rexglue::cli::CompiledShader blue_texel_;
  rexglue::cli::CompiledShader positive_texel_;
  rexglue::cli::CompiledShader project_texel_;
  rexglue::cli::CompiledShader filtered_texel_;
  rexglue::cli::CompiledShader second_slice_texel_;
  rexglue::cli::CompiledShader last_face_texel_;
  rexglue::cli::CompiledShader fullscreen_vertex_;
  rexglue::cli::CompiledShader equal_texel_;
  rexglue::cli::CompiledShader second_row_texel_;
  rexglue::cli::CompiledShader second_level_texel_;
  rexglue::cli::CompiledShader copy_texel_;
  rexglue::cli::CompiledShader last_face_;
  rexglue::cli::CompiledShader nan_constant_;
};

const DrawShaders& GetDrawShaders() {
  static const DrawShaders kShaders;
  return kShaders;
}

const rex::xenos::ShaderCache& GetDrawShaderCache() {
  return GetDrawShaders().GetCache();
}

// The cache of the draw shaders without the clip plane shader.
const rex::xenos::ShaderCache& GetOtherShaderCache() {
  static const std::vector<rex::xenos::ShaderCacheEntry> kEntries = [] {
    const auto source = GetDrawShaderCache().GetEntries();
    std::vector<rex::xenos::ShaderCacheEntry> entries(source.begin(), source.end());
    const auto clip = std::ranges::find(entries, rex::xenos::kClipPlaneGeometryShaderHash,
                                        &rex::xenos::ShaderCacheEntry::hash);
    if (clip != entries.end()) {
      --clip->hash;
    }
    return entries;
  }();
  static const auto kCache =
      GetDrawShaders().CreateCache(kEntries, GetDrawShaderCache().GetLayout().inputs);
  return *kCache;
}

const rex::xenos::ShaderCache& GetOtherLayoutCache() {
  static const std::vector<rex::xenos::ShaderVertexInput> kInputs = [] {
    const auto source = GetDrawShaderCache().GetLayout().inputs;
    std::vector<rex::xenos::ShaderVertexInput> inputs(source.begin(), source.end());
    std::swap(inputs.front().location, inputs.back().location);
    return inputs;
  }();
  static const auto kCache =
      GetDrawShaders().CreateCache(GetDrawShaderCache().GetEntries(), kInputs);
  return *kCache;
}

// The entries of the draw shaders with a change in the entry of one shader of the title.
template <typename Change>
std::vector<rex::xenos::ShaderCacheEntry> CreateChangedEntries(bool vertex, const Change& change) {
  const auto source = GetDrawShaderCache().GetEntries();
  std::vector<rex::xenos::ShaderCacheEntry> entries(source.begin(), source.end());
  const rex::Result<rex::u64> hash = rex::xenos::GetShaderHash(GetTitleShaderContainer(vertex));
  REQUIRE(hash);
  const auto shader = std::ranges::find(entries, *hash, &rex::xenos::ShaderCacheEntry::hash);
  REQUIRE(shader != entries.end());
  change(*shader);
  return entries;
}

// A shader of the title that reads texture 0 by the fetch constant method.
void ReadFetchConstant(rex::xenos::ShaderCacheEntry& entry) {
  entry.fetch_constant_textures = 1;
}

const rex::xenos::ShaderCache& GetFetchConstantCache() {
  static const std::vector<rex::xenos::ShaderCacheEntry> kEntries =
      CreateChangedEntries(false, ReadFetchConstant);
  static const auto kCache =
      GetDrawShaders().CreateCache(kEntries, GetDrawShaderCache().GetLayout().inputs);
  return *kCache;
}

const rex::xenos::ShaderCache& GetVertexFetchConstantCache() {
  static const std::vector<rex::xenos::ShaderCacheEntry> kEntries =
      CreateChangedEntries(true, ReadFetchConstant);
  static const auto kCache =
      GetDrawShaders().CreateCache(kEntries, GetDrawShaderCache().GetLayout().inputs);
  return *kCache;
}

const rex::xenos::ShaderCache& GetValueRowCache() {
  static const auto kCache = GetDrawShaders().CreateValueRowCache(
      GetDrawShaderCache().GetEntries(), GetDrawShaderCache().GetLayout().inputs);
  return *kCache;
}

const rex::xenos::ShaderCache& GetFewValueRowCache() {
  static const auto kCache = GetDrawShaders().CreateValueRowCache(
      GetDrawShaderCache().GetEntries(), GetDrawShaderCache().GetLayout().inputs, true);
  return *kCache;
}

const rex::xenos::ShaderCache& GetFetchConstantValueRowCache() {
  static const auto kCache = GetDrawShaders().CreateValueRowCache(
      GetFetchConstantCache().GetEntries(), GetDrawShaderCache().GetLayout().inputs);
  return *kCache;
}

// The vertex shader of the title reads the vertex buffer of location 0.
const rex::xenos::ShaderCache& GetVertexBufferInputCache() {
  static const std::vector<rex::xenos::ShaderCacheEntry> kEntries = CreateChangedEntries(
      true, [](rex::xenos::ShaderCacheEntry& entry) { entry.vertex_buffer_inputs = 1; });
  static const auto kCache =
      GetDrawShaders().CreateCache(kEntries, GetDrawShaderCache().GetLayout().inputs);
  return *kCache;
}

const rex::xenos::ShaderCache& GetUnshiftedLayoutCache() {
  static const auto kCache = GetDrawShaders().CreateCache(
      GetDrawShaderCache().GetEntries(), GetDrawShaderCache().GetLayout().inputs, false);
  return *kCache;
}

// The layout of the draw shaders with a format list that has only 8_8_8_8.
const rex::xenos::ShaderCache& GetOneFormatCache() {
  static const auto kCache = GetDrawShaders().CreateCache(
      GetDrawShaderCache().GetEntries(), GetDrawShaderCache().GetLayout().inputs, true,
      rex::u64{1} << static_cast<rex::u32>(rex::xenos::VertexFormat::k_8_8_8_8));
  return *kCache;
}

rex::u32 GetConstantOffset(std::string_view name) {
  const auto& constants = GetDrawShaderCache().GetLayout().constants;
  const auto found = std::ranges::find(constants, name, &rex::xenos::ShaderLayoutConstant::name);
  REQUIRE(found != constants.end());
  return found->offset;
}

template <typename T>
T ReadConstant(std::span<const std::byte> constants, rex::u32 offset) {
  REQUIRE(offset + sizeof(T) <= constants.size());
  T value{};
  std::memcpy(&value, constants.data() + offset, sizeof(T));
  return value;
}

rex::xenos::TextureFetch ReadTextureFetch(std::span<const std::byte> constants, rex::u32 slot) {
  constexpr rex::u32 kFetchBytes = sizeof(rex::xenos::TextureFetch);
  return ReadConstant<rex::xenos::TextureFetch>(
      constants, GetConstantOffset("g_TextureFetchConstants") + slot * kFetchBytes);
}

struct DrawTitleImage : XD3DTitleImage {
  DrawTitleImage() {
    GetDrawShaders();
    image.shader_cache = &GetDrawShaderCache;
  }
};

struct VulkanRequirement : rex::test::VulkanTestDevice {};

// Fails the test case when the graphics layer reports an error during its life.
class GraphicsErrors final : public rex::log::ILogSink {
 public:
  GraphicsErrors() : guard_(REX_LOGGER().AddSink(*this)) {
    // The sink starts with the lines of earlier test cases.
    std::lock_guard lock(mutex_);
    errors_.clear();
  }

  ~GraphicsErrors() override {
    guard_.Reset();
    CAPTURE(errors_);
    CHECK(errors_.empty());
  }

  void Write(const rex::log::Message& message) override {
    if (message.level == rex::log::Level::kError && message.text.starts_with("NRI")) {
      std::lock_guard lock(mutex_);
      errors_.emplace_back(message.text);
    }
  }

  void Flush() override {}

 private:
  std::mutex mutex_;
  std::vector<std::string> errors_;
  rex::ScopeGuard guard_;  // after the members that Write uses
};

enum class GeometryShader : rex::u8 { kUnused, kUsed };

class XD3DRendererFixture {
 public:
  // The command thread is on unless a test compares it with direct calls, on any processor count.
  explicit XD3DRendererFixture(xd3d::RenderDevice& device, Presenter presenter = Presenter::kSDK,
                               std::string_view command_thread = "on",
                               GeometryShader geometry_shader = GeometryShader::kUnused)
      : device_(device), provider_(device, presenter), app_(provider_, presenter, command_thread) {
    if constexpr (!kD3D12) {
      // Validation fails the geometry shaders on a device with the least limit of Vulkan.
      constexpr rex::u32 kGeometryInputComponents = 81;
      const VulkanRequirement vulkan;
      app_.SetValidation(geometry_shader == GeometryShader::kUnused ||
                         vulkan.GetMaxGeometryInputComponents() >= kGeometryInputComponents);
    }
    auto tool = app_.OpenTitle();
    INFO((tool ? std::string() : tool.error().message));
    REQUIRE(tool);
    tool_ = std::make_unique<rex::codegen::ToolRuntime>(std::move(*tool));
  }

  ~XD3DRendererFixture() { Detach(); }

  rex::VideoMode video_mode{}; /**< The video mode of the next attach. */

  rex::kernel::TitleRuntime& GetRuntime() const { return tool_->GetRuntime(); }

  rex::gpu::IGraphicsDriver* GetDriver() const { return provider_.GetDriver(); }

  rex::Result<void> Attach(const XD3DTitleImage& library) { return Attach(device_, library); }

  rex::Result<void> Attach(xd3d::RenderDevice& device, const XD3DTitleImage& library) {
    return device.AttachTitle(
        {tool_->GetRuntime().GetGuestMemory(), &library.image, nullptr, video_mode});
  }

  void RequireAttach(const XD3DTitleImage& library) {
    const rex::Result<void> attached = Attach(library);
    INFO((attached ? std::string() : attached.error().message));
    REQUIRE(attached);
  }

  void Detach() {
    if (rex::gpu::IGraphicsDriver* driver = provider_.GetDriver()) {
      driver->DetachTitle();
    }
    device_.DetachTitle();
  }

 private:
  GraphicsErrors graphics_errors_;  // first, so it sees the shutdown of the app
  xd3d::RenderDevice& device_;
  DeviceProvider provider_;
  RendererApp app_;
  std::unique_ptr<rex::codegen::ToolRuntime> tool_;
};

rex::u32 BindTarget(xd3d::RenderDevice& device) {
  const rex::u32 surface = device.GetTextureManager().CreateSurface(kWidth, kHeight, kFormat, 0, 0);
  REQUIRE(surface != 0);
  device.GetStateManager().SetRenderTarget(0, surface);
  return surface;
}

void SwapTarget(xd3d::RenderDevice& device) {
  const rex::u32 target = device.GetStateManager().GetRenderTarget(0);
  device.GetPresentManager().Swap(target, 0);
  device.ReleaseResource(target);
}

void ClearAndSwap(xd3d::RenderDevice& device) {
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF00FF00, 1.0, 0, 0);
  SwapTarget(device);
}

// A window of the platform. Windows only, the type is kNone on another platform.
class TestWindow {
 public:
  static constexpr rex::u32 kSize = 128;

#if REX_PLATFORM_WIN32
  TestWindow()
      : handle_(CreateWindowExW(0, L"STATIC", L"xd3d_renderer_test", WS_POPUP, 0, 0, kSize, kSize,
                                nullptr, nullptr, GetModuleHandleW(nullptr), nullptr)) {}
  ~TestWindow() {
    if (handle_ != nullptr) {
      DestroyWindow(handle_);
    }
  }
  TestWindow(const TestWindow&) = delete;
  TestWindow& operator=(const TestWindow&) = delete;

  rex::NativeWindow Get() const {
    using Type = rex::NativeWindow::Type;
    return {.type = handle_ != nullptr ? Type::kWin32 : Type::kNone, .window = handle_};
  }

 private:
  HWND handle_;
#else
  static rex::NativeWindow Get() { return {}; }
#endif
};

// Starts a swap that shows a frame, and returns when the title counted it.
std::future<void> StartSwap(xd3d::RenderDevice& device) {
  const kernel_xd3d::PresentManagerBase& present = device.GetPresentManager();
  const rex::u32 swaps = present.GetSwapCount();
  std::future<void> swap = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  while (present.GetSwapCount() == swaps && swap.wait_for(1ms) != std::future_status::ready) {}
  return swap;
}

// Releases a blocked swap, to prevent a hang after a failed check.
void UnblockSwap(std::future<void>& swap, kernel_xd3d::PresentManagerBase& present) {
  NoInterrupts interrupts;
  while (swap.wait_for(10ms) != std::future_status::ready) {
    present.RaiseVBlank(interrupts);
  }
}

// Swaps a frame and raises the vertical blanks that its wait needs.
void SwapFrame(xd3d::RenderDevice& device) {
  std::future<void> swap = StartSwap(device);
  UnblockSwap(swap, device.GetPresentManager());
}

void PresentOnce(rex::gpu::IGraphicsDriver& driver) {
  REQUIRE(driver.BeginPresent());
  driver.EndPresent();
}

class FloatTextureManager final : public xd3d::TextureManager {
 public:
  using TextureManager::TextureManager;

 protected:
  xd3d::HostFormat GetSurfaceFormat(const xd3d::TitleSurfaceInfo&) override {
    return xd3d::HostFormat::kRGBA16F;
  }
};

class FloatRenderDevice final : public xd3d::RenderDevice {
 public:
  FloatRenderDevice() { SetTextureManager(std::make_unique<FloatTextureManager>(*this)); }
};

// Scales surfaces by a factor that a test can change. A texture keeps the choice of the base.
class ScalingTextureManager final : public xd3d::TextureManager {
 public:
  using TextureManager::TextureManager;

  rex::f32 scale = 2.0f;
  xd3d::HostTexture* resolve_source = nullptr;
  std::optional<rex::u32> sample_override;

 protected:
  rex::u32 GetSurfaceSampleCount(const xd3d::TitleSurfaceInfo& surface) override {
    return sample_override ? *sample_override : TextureManager::GetSurfaceSampleCount(surface);
  }
  void CopyResolve(const xd3d::ResolveCopy& copy) override {
    xd3d::ResolveCopy changed = copy;
    if (resolve_source != nullptr) {
      changed.source = resolve_source;
    }
    TextureManager::CopyResolve(changed);
  }
  rex::Vec2 GetSurfaceScale(const xd3d::TitleSurfaceInfo& surface) override {
    if (surface.is_texture) {
      return TextureManager::GetSurfaceScale(surface);
    }
    return {scale, scale};
  }
};

class ScalingRenderDevice final : public xd3d::RenderDevice {
 public:
  ScalingRenderDevice() {
    auto manager = std::make_unique<ScalingTextureManager>(*this);
    texture_manager = manager.get();
    SetTextureManager(std::move(manager));
  }

  ScalingTextureManager* texture_manager = nullptr;
};

class ForwardingTextureManager final : public xd3d::TextureManager {
 public:
  using TextureManager::TextureManager;

  xd3d::HostTexture* GetHostTexture(rex::u32 address) override {
    return TextureManager::GetHostTexture(address);
  }
};

class ForwardingRenderDevice final : public xd3d::RenderDevice {
 public:
  ForwardingRenderDevice() { SetTextureManager(std::make_unique<ForwardingTextureManager>(*this)); }
};

// Returns the texture a test gives for one address without a call of the renderer.
class OverrideTextureManager final : public xd3d::TextureManager {
 public:
  using TextureManager::TextureManager;

  rex::u32 replaced_address = 0;
  xd3d::HostTexture* replacement = nullptr;
  std::function<void()> after_base;

  xd3d::HostTexture* GetHostTexture(rex::u32 address) override {
    if (address != 0 && address == replaced_address) {
      return replacement;
    }
    xd3d::HostTexture* texture = TextureManager::GetHostTexture(address);
    if (after_base) {
      after_base();
    }
    return texture;
  }
};

// Runs the function a test gives in place of each draw.
class OverrideDrawManager final : public xd3d::DrawManager {
 public:
  using xd3d::DrawManager::DrawManager;

  std::function<void(xd3d::DrawCall&)> override_draw;
  std::function<void(xd3d::DrawCallState&)> override_state;
  std::function<void(std::span<std::byte>)> fill_constants;
  std::function<void(rex::u32, xd3d::SamplerState&)> override_sampler;

  void DrawBase(xd3d::DrawCall& draw) { xd3d::DrawManager::Draw(draw); }

 protected:
  void Draw(xd3d::DrawCall& draw) override {
    if (override_draw) {
      override_draw(draw);
    } else {
      DrawBase(draw);
    }
  }

  void OverrideDrawState(xd3d::DrawCallState& state) override {
    if (override_state) {
      override_state(state);
    }
  }

  void OverrideSamplerState(rex::u32 slot, xd3d::SamplerState& sampler) override {
    if (override_sampler) {
      override_sampler(slot, sampler);
    }
  }

  void FillSharedConstants(std::span<std::byte> constants) override {
    if (fill_constants) {
      fill_constants(constants);
    }
  }
};

class OverrideDrawRenderDevice final : public xd3d::RenderDevice {
 public:
  OverrideDrawRenderDevice() {
    auto manager = std::make_unique<OverrideDrawManager>(*this);
    draw_manager = manager.get();
    SetDrawManager(std::move(manager));
  }

  OverrideDrawManager* draw_manager = nullptr;
};

class OverrideTextureRenderDevice final : public xd3d::RenderDevice {
 public:
  OverrideTextureRenderDevice() {
    auto textures = std::make_unique<OverrideTextureManager>(*this);
    texture_manager = textures.get();
    SetTextureManager(std::move(textures));
    auto draws = std::make_unique<OverrideDrawManager>(*this);
    draw_manager = draws.get();
    SetDrawManager(std::move(draws));
  }

  OverrideTextureManager* texture_manager = nullptr;
  OverrideDrawManager* draw_manager = nullptr;
};

class ExtraFramePresentManager final : public xd3d::PresentManager {
 public:
  using xd3d::PresentManager::PresentManager;

  bool swaps_extra_frame = false;
  bool swaps_frame_between = false;

 protected:
  void WaitAfterSwap() override {
    if (swaps_extra_frame) {
      return;
    }
    if (swaps_frame_between) {
      swaps_extra_frame = true;
      Swap(0, 0);
      swaps_extra_frame = false;
    }
    xd3d::PresentManager::WaitAfterSwap();
  }
};

class ExtraFrameRenderDevice final : public xd3d::RenderDevice {
 public:
  ExtraFrameRenderDevice() {
    auto manager = std::make_unique<ExtraFramePresentManager>(*this);
    present_manager = manager.get();
    SetPresentManager(std::move(manager));
  }

  ExtraFramePresentManager* present_manager = nullptr;
};

// Waits for a test to release it and then for a time of its own.
class TimedPresentManager final : public xd3d::PresentManager {
 public:
  using xd3d::PresentManager::PresentManager;

  std::promise<void> entered;
  std::promise<void> release;
  std::chrono::steady_clock::time_point time;
  std::chrono::steady_clock::time_point returned;
  rex::u32 render_width = 0;

 protected:
  void WaitAfterSwap() override {
    render_width = GetRenderDevice().GetTextureManager().GetRenderSize().width;
    entered.set_value();
    release.get_future().wait();
    rex::platform::SleepUntil(time);
    returned = std::chrono::steady_clock::now();
  }
};

class TimedRenderDevice final : public xd3d::RenderDevice {
 public:
  TimedRenderDevice() {
    auto manager = std::make_unique<TimedPresentManager>(*this);
    present_manager = manager.get();
    SetPresentManager(std::move(manager));
  }

  TimedPresentManager* present_manager = nullptr;
};

// Returns the aspect ratio a test gives, shows the frame a test selects and counts the calls.
class FramePresentManager final : public xd3d::PresentManager {
 public:
  using xd3d::PresentManager::PresentManager;

  enum class Show : rex::u8 { kFrame, kNothing, kOther };

  std::optional<rex::f32> aspect_override;
  rex::f32 presented_aspect = -1.0f;
  xd3d::PixelSize window;
  Show show = Show::kFrame;
  xd3d::HostTexture* other = nullptr;
  int frames = 0;
  const xd3d::HostTexture* given = nullptr;

 protected:
  std::optional<rex::f32> ComputePresentAspectRatio(xd3d::PixelSize window_size) override {
    window = window_size;
    const std::optional<rex::f32> aspect =
        aspect_override ? aspect_override
                        : xd3d::PresentManager::ComputePresentAspectRatio(window_size);
    presented_aspect = aspect.value_or(0.0f);
    return aspect;
  }
  void ShowFrame(xd3d::HostTexture& frame) override {
    ++frames;
    given = &frame;
    if (show == Show::kFrame) {
      xd3d::PresentManager::ShowFrame(frame);
    } else if (show == Show::kOther) {
      xd3d::PresentManager::ShowFrame(*other);
      // A second call in one swap does nothing.
      xd3d::PresentManager::ShowFrame(frame);
    }
  }
};

// Returns the values a test gives, and keeps what the renderer passes.
class FrameTextureManager final : public xd3d::TextureManager {
 public:
  using TextureManager::TextureManager;

  std::optional<xd3d::PixelSize> render_override;
  std::optional<xd3d::PixelSize> window_override;
  std::optional<rex::u32> sample_override;
  xd3d::PixelSize title;
  xd3d::PixelSize window;
  rex::xenos::TextureFormat format{};
  std::optional<rex::u32> edram_base;
  rex::i32 exponent_bias = 0;
  int resolve_copies = 0;
  std::function<void(const xd3d::ResolveCopy&)> copy_resolve;

  void CopyResolve(const xd3d::ResolveCopy& copy) override {
    ++resolve_copies;
    if (copy_resolve) {
      copy_resolve(copy);
      return;
    }
    TextureManager::CopyResolve(copy);
  }

  xd3d::PixelSize ComputeRenderSize(xd3d::PixelSize title_size,
                                    xd3d::PixelSize window_size) override {
    title = title_size;
    window = window_size;
    return render_override ? *render_override
                           : TextureManager::ComputeRenderSize(
                                 title_size, window_override.value_or(window_size));
  }

 protected:
  rex::Vec2 GetSurfaceScale(const xd3d::TitleSurfaceInfo& surface) override {
    format = surface.format;
    edram_base = surface.edram_base;
    exponent_bias = surface.exponent_bias;
    return TextureManager::GetSurfaceScale(surface);
  }
  rex::u32 GetSurfaceSampleCount(const xd3d::TitleSurfaceInfo& surface) override {
    return sample_override ? *sample_override : TextureManager::GetSurfaceSampleCount(surface);
  }
};

class FrameRenderDevice final : public xd3d::RenderDevice {
 public:
  FrameRenderDevice() {
    auto present = std::make_unique<FramePresentManager>(*this);
    present_manager = present.get();
    SetPresentManager(std::move(present));
    auto textures = std::make_unique<FrameTextureManager>(*this);
    texture_manager = textures.get();
    SetTextureManager(std::move(textures));
    auto draws = std::make_unique<OverrideDrawManager>(*this);
    draw_manager = draws.get();
    SetDrawManager(std::move(draws));
  }

  FramePresentManager* present_manager = nullptr;
  FrameTextureManager* texture_manager = nullptr;
  OverrideDrawManager* draw_manager = nullptr;
};

// Swaps of these parameters do not wait.
kernel_xd3d::PresentParameters MakeParameters(rex::u32 width, rex::u32 height) {
  kernel_xd3d::PresentParameters parameters{};
  parameters.back_buffer_width = width;
  parameters.back_buffer_height = height;
  parameters.presentation_interval = kImmediate;
  return parameters;
}

void Reset(xd3d::RenderDevice& device, rex::u32 width, rex::u32 height) {
  const kernel_xd3d::PresentParameters parameters = MakeParameters(width, height);
  device.Reset(rex::memory::MappedPtr<const kernel_xd3d::PresentParameters>::FromHost(&parameters));
}

void Swap(xd3d::RenderDevice& device) {
  device.GetPresentManager().Swap(0, 0);
}

void SetRuntimeSetting(std::string_view name, std::string_view value) {
  const rex::Result<void> set = REX_SETTINGS().SetText(rex::SettingLayer::kRuntime, name, value);
  INFO((set ? std::string() : set.error().message));
  REQUIRE(set);
}

rex::u32 CreateSurfaceOf(xd3d::RenderDevice& device, rex::u32 width, rex::u32 height,
                         rex::u32 multisample = 0) {
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(width, height, kFormat, multisample, 0);
  REQUIRE(surface != 0);
  return surface;
}

// A position of two floats on stream 0, and the end element.
std::array<kernel_xd3d::VertexElement, 2> GetPositionElements() {
  return {{{.stream = 0,
            .offset = 0,
            .type = static_cast<rex::u32>(rex::xenos::VertexFormat::k_32_32_FLOAT),
            .method = 0,
            .usage = 0,
            .usage_index = 0,
            .padding = 0},
           {.stream = 0xFF,
            .offset = 0,
            .type = 0,
            .method = 0,
            .usage = 0,
            .usage_index = 0,
            .padding = 0}}};
}

void PrepareDraws(xd3d::RenderDevice& device) {
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x4000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  device.SetDeviceAddress(*address);
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  REQUIRE(registers);
  rex::xenos::reg::PA_CL_VTE_CNTL transform{};
  transform.vport_x_scale_ena = 1;
  registers->vertex_transform_control = transform.value;
  registers->color_mask = 0xF;

  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF000000, 1.0, 0, 0);

  const std::array<kernel_xd3d::VertexElement, 2> elements = GetPositionElements();
  xd3d::ShaderManager& shaders = device.GetShaderManager();
  const rex::u32 declaration = shaders.CreateVertexDeclaration(
      rex::memory::MappedPtr<const kernel_xd3d::VertexElement>::FromHost(elements.data()));
  const rex::u32 vertex =
      shaders.CreateHostShader(rex::xenos::ShaderType::kVertex, GetDrawShaders().GetVertexShader());
  const rex::u32 pixel =
      shaders.CreateHostShader(rex::xenos::ShaderType::kPixel, GetDrawShaders().GetPixelShader());
  REQUIRE(declaration != 0);
  REQUIRE(vertex != 0);
  REQUIRE(pixel != 0);
  xd3d::StateManager& states = device.GetStateManager();
  states.SetVertexDeclaration(declaration);
  states.SetVertexShader(vertex);
  states.SetPixelShader(pixel);
}

std::array<rex::be_f32, 8> MakeTitleStrip(const std::array<rex::f32, 8>& positions) {
  std::array<rex::be_f32, 8> strip{};
  std::ranges::copy(positions, strip.begin());
  return strip;
}

rex::u32 CreateTitleShader(xd3d::RenderDevice& device, std::span<const rex::u8> container,
                           bool vertex) {
  const rex::Result<rex::u32> function =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(function);
  std::memcpy(device.GetMemory().GetView().TranslateVirtual(*function), container.data(),
              container.size());
  const rex::u32 shader = vertex ? device.GetShaderManager().CreateVertexShader(*function)
                                 : device.GetShaderManager().CreatePixelShader(*function);
  REQUIRE(shader != 0);
  return shader;
}

void SetHostPixelShader(xd3d::RenderDevice& device, const xd3d::ShaderBytecode& bytecode) {
  const rex::u32 shader =
      device.GetShaderManager().CreateHostShader(rex::xenos::ShaderType::kPixel, bytecode);
  REQUIRE(shader != 0);
  device.GetStateManager().SetPixelShader(shader);
}

bool DrawPositions(xd3d::RenderDevice& device, rex::xenos::PrimitiveType type,
                   std::span<const rex::f32> positions) {
  const std::vector<rex::be_f32> vertices(positions.begin(), positions.end());
  return device.GetDrawManager().DrawHostVertices(type, std::as_bytes(std::span(vertices)),
                                                  2 * sizeof(rex::be_f32));
}

void DrawStrip(xd3d::RenderDevice& device) {
  device.GetDrawManager().DrawVertices(
      static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), 0, 4);
}

constexpr rex::u32 kVertexDataOffset = 0x1000;

struct TitleVertices {
  rex::u32 header = 0;
  rex::u32 data = 0;
  std::span<rex::be_f32> positions; /**< Two strips of four vertices, zero at the start. */
};

// Binds a vertex buffer with a header that the title wrote.
TitleVertices BindTitleVertices(xd3d::RenderDevice& device) {
  constexpr rex::u32 kVertexBufferType = 1;
  constexpr rex::u32 kVertexFetchType = 3;
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x2000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  TitleVertices vertices{.header = *address, .data = *address + kVertexDataOffset, .positions = {}};
  vertices.positions = {view.TranslateVirtual<rex::be_f32*>(vertices.data),
                        2 * kTargetStrip.size()};
  std::ranges::fill(vertices.positions, rex::be_f32(0.0f));
  auto* header = view.TranslateVirtual<kernel_xd3d::BufferHeader*>(vertices.header);
  header->resource.common = kVertexBufferType;
  header->address = vertices.data | kVertexFetchType;
  header->size = static_cast<rex::u32>(kTargetStrip.size() * sizeof(rex::be_f32));
  device.GetStateManager().SetStreamSource(0, vertices.header, 0, 2 * sizeof(rex::be_f32), 0);
  return vertices;
}

// Stream 0 holds the four vertices of kTargetStrip.
void BindTargetStrip(xd3d::RenderDevice& device) {
  xd3d::BufferManager& buffers = device.GetBufferManager();
  const rex::u32 vertices = buffers.CreateVertexBuffer(sizeof(kTargetStrip), 0, 0);
  REQUIRE(vertices != 0);
  std::ranges::copy(kTargetStrip, device.GetMemory().GetView().TranslateVirtual<rex::be_f32*>(
                                      buffers.LockVertexBuffer(vertices, 0, 0, 0)));
  buffers.UnlockVertexBuffer(vertices);
  device.GetStateManager().SetStreamSource(0, vertices, 0, 2 * sizeof(rex::be_f32), 0);
}

template <typename Index, size_t Count>
rex::u32 CreateIndices(xd3d::RenderDevice& device, rex::u32 format,
                       const std::array<Index, Count>& order) {
  xd3d::BufferManager& buffers = device.GetBufferManager();
  const rex::u32 indices = buffers.CreateIndexBuffer(sizeof(order), 0, format, 0);
  REQUIRE(indices != 0);
  std::ranges::copy(order, device.GetMemory().GetView().TranslateVirtual<Index*>(
                               buffers.LockIndexBuffer(indices, 0, 0, 0)));
  buffers.UnlockIndexBuffer(indices);
  return indices;
}

constexpr rex::u32 kTitleIndex16 = 1;
constexpr rex::u32 kTitleIndex16In32 = 2;
constexpr rex::u32 kTitleIndex32 = 6;

// Writes indices and a header for them that no create function returned.
template <typename Index, size_t Count>
void WriteTitleIndices(xd3d::RenderDevice& device, rex::u32 header_address, rex::u32 data,
                       rex::u32 format, const std::array<Index, Count>& indices) {
  constexpr rex::u32 kIndexBufferType = 2;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  std::ranges::copy(indices, view.TranslateVirtual<Index*>(data));
  auto* header = view.TranslateVirtual<kernel_xd3d::BufferHeader*>(header_address);
  header->resource.common = kIndexBufferType | (format << 29);
  header->address = data;
  header->size = static_cast<rex::u32>(sizeof(indices));
}

// As WriteTitleIndices, for vertices.
template <typename Word, size_t Count>
void WriteTitleVertices(xd3d::RenderDevice& device, rex::u32 header_address, rex::u32 data,
                        const std::array<Word, Count>& vertices) {
  constexpr rex::u32 kVertexBufferType = 1;
  constexpr rex::u32 kVertexFetchType = 3;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  std::ranges::copy(vertices, view.TranslateVirtual<Word*>(data));
  auto* header = view.TranslateVirtual<kernel_xd3d::BufferHeader*>(header_address);
  header->resource.common = kVertexBufferType;
  header->address = data | kVertexFetchType;
  header->size = static_cast<rex::u32>(sizeof(vertices));
}

void DrawIndexedTriangles(xd3d::RenderDevice& device, rex::u32 header, rex::u32 count) {
  device.GetStateManager().SetIndices(header);
  device.GetDrawManager().DrawIndexedVertices(
      static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleList), 0, 0, count);
}

void SetOnlyClipPlane(xd3d::RenderDevice& device, rex::u32 index,
                      const std::array<rex::be_f32, 4>& plane) {
  device.GetStateManager().SetClipPlane(
      index, rex::memory::MappedPtr<const rex::be_f32>::FromHost(plane.data()));
  rex::xenos::reg::PA_CL_CLIP_CNTL clip{};
  clip.ucp_ena = 1u << index;
  device.GetRegisters()->clip_control = clip.value;
}

rex::u64 WaitForPixels(xd3d::RenderDevice& device, const xd3d::OcclusionQuery& query) {
  device.GetPresentManager().Swap(0, 0);
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  std::optional<rex::u64> pixels = query.GetResult();
  while (!pixels && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
    pixels = query.GetResult();
  }
  REQUIRE(pixels);
  return pixels.value_or(0);
}

template <typename Draws>
rex::u64 CountPixels(xd3d::RenderDevice& device, const Draws& draws) {
  const std::unique_ptr<xd3d::OcclusionQuery> query =
      device.GetQueryManager().CreateOcclusionQuery();
  REQUIRE(query);
  query->Begin();
  draws();
  query->End();
  return WaitForPixels(device, *query);
}

rex::u64 CountTargetPixels(xd3d::RenderDevice& device) {
  return CountPixels(device, [&device] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  });
}

// Without a texture, this shader discards every pixel.
void SetDiscardingShader(xd3d::RenderDevice& device) {
  const rex::u32 pixel = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kPixel, GetDrawShaders().GetNegativeTexelShader());
  REQUIRE(pixel != 0);
  device.GetStateManager().SetPixelShader(pixel);
}

// The path of the only pipeline list in the cache folder, empty for none.
std::filesystem::path FindPipelineList() {
  const std::filesystem::path folder = REX_PATHS().cache_root.Get() / "xd3d";
  std::error_code error;
  for (const auto& file : std::filesystem::directory_iterator(folder, error)) {
    if (file.path().filename().string().ends_with("_pipelines.bin")) {
      return file.path();
    }
  }
  return {};
}

std::vector<rex::u8> ReadPipelineList() {
  const std::filesystem::path path = FindPipelineList();
  REQUIRE_FALSE(path.empty());
  const auto list = rex::platform::ReadHostFile(path);
  REQUIRE(list);
  return *list;
}

constexpr size_t kListRunOffset = 28;

// The bytes of each pipeline key at the end of a pipeline list, in the order of the list. The run
// of its last use follows each key.
std::vector<std::vector<rex::u8>> GetListedKeys(const std::vector<rex::u8>& list) {
  constexpr size_t kKeySizeOffset = 8;
  constexpr size_t kKeyCountOffset = 24;
  REQUIRE(list.size() >= kKeyCountOffset + sizeof(rex::u32));
  rex::u32 key_size = 0;
  rex::u32 key_count = 0;
  std::memcpy(&key_size, list.data() + kKeySizeOffset, sizeof(key_size));
  std::memcpy(&key_count, list.data() + kKeyCountOffset, sizeof(key_count));
  const size_t record_size = key_size + sizeof(rex::u32);
  const size_t keys_size = record_size * key_count;
  REQUIRE(list.size() >= keys_size);
  std::vector<std::vector<rex::u8>> keys;
  auto at = list.end() - static_cast<std::ptrdiff_t>(keys_size);
  for (rex::u32 i = 0; i < key_count; ++i, at += static_cast<std::ptrdiff_t>(record_size)) {
    keys.emplace_back(at, at + key_size);
  }
  return keys;
}

// The position of the last run of one key in a pipeline list.
size_t GetListedRunOffset(const std::vector<rex::u8>& list, size_t index) {
  const std::vector<std::vector<rex::u8>> keys = GetListedKeys(list);
  REQUIRE(index < keys.size());
  const size_t record_size = keys[index].size() + sizeof(rex::u32);
  return list.size() - (keys.size() - index) * record_size + keys[index].size();
}

rex::u32 GetListWord(const std::vector<rex::u8>& list, size_t offset) {
  rex::u32 word = 0;
  REQUIRE(list.size() >= offset + sizeof(word));
  std::memcpy(&word, list.data() + offset, sizeof(word));
  return word;
}

void SetListWord(std::vector<rex::u8>& list, size_t offset, rex::u32 word) {
  REQUIRE(list.size() >= offset + sizeof(word));
  std::memcpy(list.data() + offset, &word, sizeof(word));
}

// The number of pipelines in the only pipeline list of the cache folder.
rex::u32 CountListedPipelines() {
  constexpr size_t kKeyCountOffset = 24;
  const std::vector<rex::u8> list = ReadPipelineList();
  rex::u32 count = 0;
  REQUIRE(list.size() >= kKeyCountOffset + sizeof(count));
  std::memcpy(&count, list.data() + kKeyCountOffset, sizeof(count));
  return count;
}

// Returns the progress after no pipeline is left to build, or after 10 seconds.
xd3d::PipelineProgress WaitForPipelines(const xd3d::ShaderManager& shaders) {
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  xd3d::PipelineProgress progress = shaders.GetPipelineProgress();
  while (progress.built != progress.total && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
    progress = shaders.GetPipelineProgress();
  }
  return progress;
}

constexpr auto kDepthFormat = static_cast<rex::u32>(rex::xenos::TextureFormat::k_24_8);
constexpr rex::u32 kClearDepth = 0x10;

// Draws at depth 0 pass the depth test where the depth is above 0.
void PrepareDepthDraws(xd3d::RenderDevice& device) {
  PrepareDraws(device);
  const rex::u32 depth =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
  REQUIRE(depth != 0);
  device.GetStateManager().SetDepthStencilSurface(depth);
  rex::xenos::reg::RB_DEPTHCONTROL control{};
  control.z_enable = 1;
  control.zfunc = rex::xenos::CompareFunction::kLess;
  device.GetRegisters()->depth_control = control.value;
}

void SetTitleViewport(xd3d::RenderDevice& device, rex::u32 x, rex::u32 y, rex::u32 width,
                      rex::u32 height) {
  kernel_xd3d::Viewport viewport{};
  viewport.x = x;
  viewport.y = y;
  viewport.width = width;
  viewport.height = height;
  viewport.max_z = 1.0f;
  device.GetStateManager().SetViewport(
      rex::memory::MappedPtr<const kernel_xd3d::Viewport>::FromHost(&viewport));
}

xd3d::HostTextureInfo GetInfo(xd3d::RenderDevice& device, rex::u32 address) {
  xd3d::TextureManager& textures = device.GetTextureManager();
  const xd3d::HostTexture* texture = textures.GetHostTexture(address);
  REQUIRE(texture);
  return textures.GetTextureInfo(*texture);
}

rex::u32 CreateColorTexture(xd3d::RenderDevice& device) {
  constexpr rex::u32 kTextureType = 3;
  const rex::u32 texture =
      device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, 1, 0, kFormat, 0, kTextureType);
  REQUIRE(texture != 0);
  return texture;
}

// A null source resolves the whole target.
void ResolveTarget(xd3d::RenderDevice& device, rex::u32 texture,
                   const kernel_xd3d::Rect* source = nullptr) {
  device.GetTextureManager().Resolve(
      0, rex::memory::MappedPtr<const kernel_xd3d::Rect>::FromHost(source), texture, {}, 0, 0, {},
      1.0, 0, 0);
}

constexpr rex::u32 kColorSwizzle = 0x688u << 18;

// A texture of 32 bit texels whose bytes all have one value.
rex::u32 CreateFilledTexture(xd3d::RenderDevice& device, rex::u32 format, rex::u8 value) {
  constexpr rex::u32 kTextureType = 3;
  const rex::u32 texture =
      device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, 1, 0, format, 0, kTextureType);
  REQUIRE(texture != 0);
  kernel_xd3d::LockedRect rect{};
  device.GetTextureManager().LockRect(
      texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
  REQUIRE(rect.bits != 0);
  std::memset(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits), value,
              static_cast<size_t>(rex::i32{rect.pitch}) * kHeight);
  device.UnlockDeviceResource(texture, 0, 0);
  return texture;
}

// Color formats with red, green, blue and alpha in this order.
constexpr rex::u32 kColorFormat = kFormat | kColorSwizzle;

using Color = std::array<rex::f32, 4>;
constexpr Color kNoColor{0.0f, 0.0f, 0.0f, 0.0f};
constexpr Color kRed{1.0f, 0.0f, 0.0f, 1.0f};
constexpr Color kGreen{0.0f, 1.0f, 0.0f, 1.0f};
constexpr rex::u32 kRedClear = 0xFFFF0000;
constexpr rex::u32 kGreenClear = 0xFF00FF00;

rex::u32 CreateSurfaceAt(xd3d::RenderDevice& device, rex::u32 base, rex::u32 width, rex::u32 height,
                         rex::u32 format = kColorFormat, rex::u32 multisample = 0) {
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  auto* parameters = device.GetMemory().GetView().TranslateVirtual<rex::be_u32*>(*address);
  parameters[0] = base;
  parameters[1] = 0;
  parameters[2] = 0;
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(width, height, format, multisample, *address);
  REQUIRE(surface != 0);
  return surface;
}

rex::u32 GetEdramBase(xd3d::RenderDevice& device, rex::u32 surface) {
  const auto* header =
      device.GetMemory().GetView().TranslateVirtual<const kernel_xd3d::SurfaceHeader*>(surface);
  return header->depth_info & 0xFFF;
}

rex::u32 GetSurfaceIndex(xd3d::RenderDevice& device, rex::u32 surface) {
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* texture = textures.GetHostTexture(surface);
  REQUIRE(texture);
  return textures.GetTextureIndex(*texture, xd3d::TextureDimension::k2D);
}

void ClearSurface(xd3d::RenderDevice& device, rex::u32 surface, rex::u32 color) {
  device.GetStateManager().SetRenderTarget(0, surface);
  device.GetDrawManager().Clear(0, {}, kClearTarget, color, 1.0, 0, 0);
}

// Counts the texels of a texture that have a color. The draws go to a surface at the end of the
// EDRAM, and each count swaps.
class TexelCounter {
 public:
  static constexpr rex::u32 kMaxWidth = 160;
  static constexpr rex::u32 kMaxHeight = 64;

  explicit TexelCounter(xd3d::RenderDevice& device) : device_(device) {
    PrepareDraws(device);
    target_ = CreateSurfaceAt(device, 2000, kMaxWidth, kMaxHeight);
    pixel_ = device.GetShaderManager().CreateHostShader(rex::xenos::ShaderType::kPixel,
                                                        GetDrawShaders().GetEqualTexelShader());
    REQUIRE(pixel_ != 0);
    expected_ = device.GetTextureManager().CreateHostTexture("expected color",
                                                             {.width = 4 * kMaxWidth,
                                                              .height = 4 * kMaxHeight,
                                                              .format = xd3d::HostFormat::kRGBA32F,
                                                              .render_target = true});
    REQUIRE(expected_);
  }

  rex::u32 CreateTexture(rex::u32 width, rex::u32 height, rex::u32 format = kColorFormat) const {
    constexpr rex::u32 kTextureType = 3;
    const rex::u32 texture =
        device_.GetTextureManager().CreateTexture(width, height, 1, 1, 0, format, 0, kTextureType);
    REQUIRE(texture != 0);
    return texture;
  }

  rex::u64 Count(rex::u32 texture, const Color& color, rex::u32 width, rex::u32 height,
                 xd3d::HostTexture* replacement = nullptr) const {
    device_.GetTextureManager().ClearTexture(*expected_, {color[0], color[1], color[2], color[3]});
    xd3d::StateManager& states = device_.GetStateManager();
    states.SetDepthStencilSurface(0);
    states.SetRenderTarget(0, target_);
    SetTitleViewport(device_, 0, 0, width, height);
    states.SetTexture(0, texture, 0);
    states.SetHostTexture(0, replacement);
    states.SetHostTexture(1, expected_);
    states.SetPixelShader(pixel_);
    device_.GetRegisters()->depth_control = 0;
    return CountPixels(device_, [&] {
      CHECK(DrawPositions(device_, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    });
  }

  /** Resolves a whole surface to a new texture and counts its texels. */
  rex::u64 CountResolved(rex::u32 surface, const Color& color, rex::u32 width, rex::u32 height,
                         rex::u32 format = kColorFormat) const {
    const rex::u32 texture = CreateTexture(width, height, format);
    device_.GetStateManager().SetRenderTarget(0, surface);
    ResolveTarget(device_, texture);
    return Count(texture, color, width, height);
  }

 private:
  xd3d::RenderDevice& device_;
  rex::u32 target_ = 0;
  rex::u32 pixel_ = 0;
  xd3d::HostTexture* expected_ = nullptr;
};

// A header of the title for a color texture at the address of its texels.
struct TitleTexture {
  rex::u32 address = 0;
  kernel_xd3d::TextureHeader* header = nullptr;
  std::span<rex::u8> texels;
};

constexpr rex::u32 kTitleTexelBytes = 0x8000;

rex::u32 AllocateTitleTexels(xd3d::RenderDevice& device, rex::u8 value,
                             rex::u32 size = kTitleTexelBytes) {
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(size, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  std::memset(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(*address), value, size);
  return *address;
}

TitleTexture CreateTitleTexture(xd3d::RenderDevice& device, rex::u32 texels) {
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  TitleTexture texture{.address = *address,
                       .header = view.TranslateVirtual<kernel_xd3d::TextureHeader*>(*address),
                       .texels = {view.TranslateVirtual<rex::u8*>(texels), kTitleTexelBytes}};
  *texture.header =
      *view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(CreateColorTexture(device));
  texture.header->fetch[1] = texture.header->fetch[1] | texels;
  texture.header->fetch[3] = texture.header->fetch[3] | (kColorSwizzle >> 17);
  return texture;
}

template <typename Change>
void ChangeHeader(const TitleTexture& texture, const Change& change) {
  std::array<rex::u32, 6> words{};
  std::ranges::copy(texture.header->fetch, words.begin());
  auto fetch = std::bit_cast<rex::xenos::TextureFetch>(words);
  change(fetch);
  std::ranges::copy(std::bit_cast<std::array<rex::u32, 6>>(fetch), texture.header->fetch);
}

constexpr rex::u32 kLargeSize = 2048;
constexpr rex::u32 kLargeTexelBytes = kLargeSize * kLargeSize * 4;

// A tiled texture whose load takes much longer than the start of a thread.
TitleTexture CreateLargeTexture(xd3d::RenderDevice& device, rex::u32 texels) {
  TitleTexture texture = CreateTitleTexture(device, texels);
  ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) {
    fetch.size_2d.width = kLargeSize - 1;
    fetch.size_2d.height = kLargeSize - 1;
    fetch.pitch = kLargeSize / 32;
    fetch.tiled = 1;
  });
  texture.texels = {texture.texels.data(), kLargeTexelBytes};
  return texture;
}

TitleTexture CreateLargeTexture(xd3d::RenderDevice& device, rex::u8 value) {
  return CreateLargeTexture(device, AllocateTitleTexels(device, value, kLargeTexelBytes));
}

// Returns when the thread that loads the texture runs.
std::future<xd3d::HostTexture*> StartTextureLoad(xd3d::RenderDevice& device, rex::u32 address) {
  std::promise<void> started;
  const std::future<void> running = started.get_future();
  std::future<xd3d::HostTexture*> load =
      std::async(std::launch::async, [&device, address, signal = std::move(started)]() mutable {
        signal.set_value();
        return device.GetTextureManager().GetHostTexture(address);
      });
  running.wait();
  return load;
}

void WriteTexels(xd3d::RenderDevice& device, const TitleTexture& texture,
                 const std::array<rex::u8, 4>& texel) {
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* written = textures.GetHostTexture(texture.address);
  REQUIRE(written);
  const std::vector<std::array<rex::u8, 4>> texels(kTargetPixels, texel);
  textures.WriteHostTexture(*written, 0, 0, std::as_bytes(std::span(texels)), 4 * kWidth);
}

// A texture of the project whose left half is green and whose right half is red.
xd3d::HostTexture* CreateGreenAndRedTexture(xd3d::RenderDevice& device,
                                            const xd3d::HostTextureInfo& info) {
  constexpr std::array<rex::u8, 4> kGreenTexel{0, 0xFF, 0, 0xFF};
  constexpr std::array<rex::u8, 4> kRedTexel{0xFF, 0, 0, 0xFF};
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* texture = textures.CreateHostTexture("green and red", info);
  REQUIRE(texture);
  const size_t slices = info.dimension == xd3d::TextureDimension::k3D ? info.depth : 1;
  std::vector<std::array<rex::u8, 4>> texels(size_t{info.width} * info.height * slices, kRedTexel);
  for (size_t row = 0; row < info.height * slices; ++row) {
    std::ranges::fill(std::span(texels).subspan(row * info.width, info.width / 2), kGreenTexel);
  }
  textures.WriteHostTexture(*texture, 0, 0, std::as_bytes(std::span(texels)), 4 * info.width);
  return texture;
}

rex::u64 CountTexturePixels(xd3d::RenderDevice& device, const TitleTexture& texture) {
  device.GetStateManager().SetTexture(0, texture.address, 0);
  return CountTargetPixels(device);
}

// The shader for blue texels draws every pixel for a texture that was resolved after this.
void ClearToGray(xd3d::RenderDevice& device) {
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFFA0A0A0, 1.0, 0, 0);
}

rex::u32 AllocateTitleHeader(xd3d::RenderDevice& device) {
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  return *address;
}

// Writes the header of a declaration as XGSetVertexDeclaration does.
void WriteTitleDeclaration(xd3d::RenderDevice& device, rex::u32 address,
                           std::span<const kernel_xd3d::VertexElement> elements) {
  constexpr rex::u32 kDeclarationType = 0x100005;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* words = view.TranslateVirtual<rex::be_u32*>(address);
  words[0] = kDeclarationType;
  words[1] = 1;
  words[6] = static_cast<rex::u32>(elements.size());
  std::memcpy(&words[13], elements.data(), elements.size_bytes());
}

// Writes the header of a render target as XGSetSurfaceHeader does.
void WriteTitleSurface(xd3d::RenderDevice& device, rex::u32 address, rex::u32 base, rex::u32 width,
                       rex::u32 height, rex::u32 multisample = 0) {
  constexpr rex::u32 kSurfaceType = 4;
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::SurfaceHeader*>(address);
  *header = {};
  header->resource.common = kSurfaceType;
  header->resource.reference_count = 1;
  header->surface_info = width | (multisample << 16);
  header->depth_info = base;
  header->size_bits = ((width - 1) << 18) | ((height - 1) << 3);
  header->format = kColorFormat;
}

constexpr rex::u32 kLockCountStep = 0x100;
constexpr rex::u32 kRingBufferOffset = 0x30;

struct LockFlags {
  rex::u32 surface = 0;
  rex::u32 texture = 0;
  rex::u32 box = 0;
  rex::u32 vertex = 0;
  rex::u32 index = 0;
};
LockFlags g_lock_flags;

struct TitleDevice {
  xd3d::RenderDevice* device = nullptr;
  rex::u32 back_buffer = 0;
  rex::u32 depth = 0;
};
TitleDevice g_title_device;

void AddLockCount(PPCContext& ctx, rex::u8* base, rex::u32 step) {
  auto* common = rex::memory::GuestToHostPointer<rex::be_u32*>(base, ctx.r3.u32);
  *common = *common + step;
}

REX_FUNC(OriginalSurfaceLock) {
  g_lock_flags.surface = ctx.r6.u32;
}

REX_FUNC(OriginalTextureLock) {
  g_lock_flags.texture = ctx.r7.u32;
  AddLockCount(ctx, base, kLockCountStep);
}

REX_FUNC(OriginalBoxLock) {
  g_lock_flags.box = ctx.r7.u32;
}

REX_FUNC(OriginalVertexLock) {
  g_lock_flags.vertex = ctx.r6.u32;
  ctx.r3.u64 = 0;
}

REX_FUNC(OriginalIndexLock) {
  g_lock_flags.index = ctx.r6.u32;
  ctx.r3.u64 = 0;
}

REX_FUNC(OriginalResourceUnlock) {
  AddLockCount(ctx, base, 0u - kLockCountStep);
}

REX_FUNC(OriginalGpuInitialize) {
  ctx.r3.u64 = 0;
}

// Creates the automatic surfaces and binds them, as the function of a title does.
REX_FUNC(OriginalInitializePresentation) {
  xd3d::RenderDevice& device = *g_title_device.device;
  xd3d::TextureManager& textures = device.GetTextureManager();
  g_title_device.back_buffer = textures.CreateSurface(kWidth, kHeight, kFormat, 0, 0);
  g_title_device.depth = textures.CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
  device.GetStateManager().SetRenderTarget(0, g_title_device.back_buffer);
  device.GetStateManager().SetDepthStencilSurface(g_title_device.depth);
  ctx.r3.u64 = 1;
}

REX_FUNC(OriginalInitializeApiState) {
  ctx.r3.u64 = 0;
}

const rex::ppc::PPCOriginalFunction kTitleOriginals[] = {
    {"D3DSurface_LockRect", OriginalSurfaceLock},
    {"D3DTexture_LockRect", OriginalTextureLock},
    {"D3D__Lock3DSurface", OriginalBoxLock},
    {"D3DVertexBuffer_Lock", OriginalVertexLock},
    {"D3DIndexBuffer_Lock", OriginalIndexLock},
    {"D3DResource_Unlock", OriginalResourceUnlock},
    {"D3D__XenonGpu_Initialize", OriginalGpuInitialize},
    {"D3D__InitializePresentationParameters", OriginalInitializePresentation},
    {"D3D__InitializeApiState", OriginalInitializeApiState},
    {nullptr, nullptr},
};

struct OriginalsTitleImage : XD3DTitleImage {
  OriginalsTitleImage() {
    values.back() = {"xd3d.ring_buffer_offset", kRingBufferOffset};
    values.push_back({nullptr, 0});
    image.shim_values = values.data();
    image.shim_originals = kTitleOriginals;
  }
};

bool Contains(const rex::Result<void>& result, std::string_view text) {
  return !result && result.error().message.find(text) != std::string::npos;
}

int g_ownership_acquired = 0;
int g_ownership_released = 0;
std::vector<rex::u32> g_callback_contexts;
std::array<rex::f32, 4> g_fill_color{};

REX_FUNC(OriginalSetup) {
  ctx.r3.u64 = 1;
}

REX_FUNC(OriginalAcquireOwnership) {
  ++g_ownership_acquired;
}

REX_FUNC(OriginalReleaseOwnership) {
  ++g_ownership_released;
}

REX_FUNC(RecordCallbackContext) {
  g_callback_contexts.push_back(ctx.r3.u32);
}

REX_FUNC(FillWithColor) {
  std::ranges::copy(g_fill_color, rex::memory::GuestToHostPointer<rex::be_f32*>(base, ctx.r3.u32));
}

const rex::ppc::PPCOriginalFunction kSetupOriginals[] = {
    {"D3D__XenonGpu_Initialize", OriginalSetup},
    {"D3D__InitializePresentationParameters", OriginalSetup},
    {"D3D__InitializeApiState", OriginalSetup},
    {"D3DDevice_AcquireThreadOwnership", OriginalAcquireOwnership},
    {"D3DDevice_ReleaseThreadOwnership", OriginalReleaseOwnership},
    {nullptr, nullptr},
};

// A title whose setup functions do nothing, so InitializeHardwareDevice succeeds.
struct SetupTitleImage : XD3DTitleImage {
  SetupTitleImage() {
    values.insert(values.end() - 1, {"xd3d.ring_buffer_offset", 0x30});
    image.shim_values = values.data();
    image.shim_originals = kSetupOriginals;
  }
};

// Binds the state of a title thread to the calling thread, which can then call title functions.
class TitleThread {
 public:
  TitleThread(rex::kernel::TitleRuntime& runtime, rex::kernel::GuestMemory& memory)
      : state_(0, AllocateStack(memory), 0, &rex::kernel::GetAddressSpace(runtime), &runtime),
        previous_(rex::kernel::ThreadState::Get()) {
    rex::kernel::ThreadState::Bind(&state_);
  }

  ~TitleThread() { rex::kernel::ThreadState::Bind(previous_); }

 private:
  static rex::u32 AllocateStack(rex::kernel::GuestMemory& memory) {
    const rex::Result<rex::u32> stack =
        memory.Allocate(0x10000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
    REQUIRE(stack);
    return *stack + 0xF000;
  }

  rex::kernel::ThreadState state_;
  rex::kernel::ThreadState* previous_;
};

class UninitializeCountingRenderDevice final : public xd3d::RenderDevice {
 public:
  void UninitializeDevice() override {
    ++uninitialized;
    xd3d::RenderDevice::UninitializeDevice();
  }

  int uninitialized = 0;
};

class CountedRenderDevice final : public xd3d::RenderDevice {
 public:
  CountedRenderDevice() { ++created; }
  ~CountedRenderDevice() override { ++destroyed; }

  static inline int created = 0;
  static inline int destroyed = 0;
};

class CountedDeviceModule final : public xd3d::DeviceModule<CountedRenderDevice> {
 public:
  REX_MODULE_NAME(rex::ModuleName("test_xd3d_device_module"))

  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    modules_ = factory.Get<rex::IModuleManager>();
    return DeviceModule::Connect(factory);
  }

  rex::gpu::IGraphicsDriver* GetDriver() const {
    return modules_->GetInterface<rex::gpu::IGraphicsDriver>(rex::modules::kGraphicsXD3D);
  }

 private:
  rex::IModuleManager* modules_ = nullptr;
};

void AllocateDevice(xd3d::RenderDevice& device) {
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x4000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  device.SetDeviceAddress(*address);
}

// Draws with a mipmapped texture in one slot and reads the sampler of the slot.
class SamplerReader {
 public:
  struct Values {
    rex::u32 max_anisotropy = 0;
    rex::u32 index = 0;  // 0 is the fixed linear sampler, which replaces a refused one.
  };

  static constexpr rex::u32 kSlot = 3;

  explicit SamplerReader(OverrideDrawRenderDevice& device) : device_(device) {
    constexpr rex::u32 kTextureType = 3;
    const rex::u32 texture = device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, kLevels,
                                                                      0, kFormat, 0, kTextureType);
    REQUIRE(texture != 0);
    device.GetStateManager().SetTexture(kSlot, texture, 0);
    device.draw_manager->override_sampler = [this](rex::u32 slot,
                                                   const xd3d::SamplerState& sampler) {
      if (slot == kSlot) {
        values_.max_anisotropy = sampler.max_anisotropy;
      }
    };
    device.draw_manager->fill_constants = [this](std::span<std::byte> constants) {
      constexpr rex::u32 kSamplerTable = 3;
      const rex::u32 entry =
          kSamplerTable * GetDrawShaderCache().GetLayout().texture_slot_count + kSlot;
      REQUIRE((entry + 1) * sizeof(rex::u32) <= constants.size());
      std::memcpy(&values_.index, constants.data() + entry * sizeof(rex::u32),
                  sizeof(values_.index));
    };
  }

  Values Draw(rex::xenos::TextureFilter mag, rex::xenos::TextureFilter min,
              rex::xenos::TextureFilter mip, rex::xenos::AnisoFilter anisotropy) {
    auto& words = device_.GetConstants()->texture_fetch[kSlot];
    rex::xenos::TextureFetch fetch{};
    fetch.dword_3 = words[3];
    fetch.dword_4 = words[4];
    fetch.mag_filter = mag;
    fetch.min_filter = min;
    fetch.mip_filter = mip;
    fetch.aniso_filter = anisotropy;
    fetch.mip_max_level = kLevels - 1;
    words[3] = fetch.dword_3;
    words[4] = fetch.dword_4;
    CHECK(DrawPositions(device_, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    return values_;
  }

 private:
  static constexpr rex::u32 kLevels = 3;

  OverrideDrawRenderDevice& device_;
  Values values_;
};

constexpr std::array kMipFilters{rex::xenos::TextureFilter::kPoint,
                                 rex::xenos::TextureFilter::kLinear,
                                 rex::xenos::TextureFilter::kBaseMap};

}  // namespace

REX_TEST_CASE("an XD3D device module has a new device in each run", "[gpu]") {
  if constexpr (!kD3D12) {
    const VulkanRequirement vulkan;
  }
  CountedRenderDevice::created = 0;
  CountedRenderDevice::destroyed = 0;
  CountedDeviceModule module;
  CHECK(module.GetServedInterfaces().size() == 1);
  CHECK(module.QueryInterface(xd3d::RenderDevice::kInterface.name,
                              xd3d::RenderDevice::kInterface.version) == nullptr);
  const XD3DTitleImage library;
  for (int run = 1; run <= 2; ++run) {
    CAPTURE(run);
    RendererApp app(module, Presenter::kSDK, "on");
    const auto tool = app.OpenTitle();
    INFO((tool ? std::string() : tool.error().message));
    REQUIRE(tool);
    CHECK(CountedRenderDevice::created == run);
    CHECK(CountedRenderDevice::destroyed == run - 1);
    CountedRenderDevice& device = module.GetDevice();
    CHECK(module.QueryInterface(xd3d::RenderDevice::kInterface.name,
                                xd3d::RenderDevice::kInterface.version) ==
          static_cast<rex::IInterface*>(&device));
    const rex::Result<void> attached = device.AttachTitle(
        {tool->GetRuntime().GetGuestMemory(), &library.image, nullptr, rex::VideoMode{}});
    INFO((attached ? std::string() : attached.error().message));
    REQUIRE(attached);
    module.GetDriver()->DetachTitle();
    device.DetachTitle();
  }
  CHECK(CountedRenderDevice::destroyed == 2);
  CHECK(REX_XD3D_RENDER_DEVICE() == nullptr);
}

REX_TEST_CASE("the XD3D renderer starts without a window and stops", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  CHECK(device.IsVulkan() == !kD3D12);
  CHECK(device.GetPresentManager().GetWindowSize() == xd3d::PixelSize{});
}

REX_TEST_CASE("the XD3D renderer draws the same pixels with and without the command thread",
              "[gpu]") {
  const std::string_view command_thread = GENERATE("on", "off");
  CAPTURE(command_thread);
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, command_thread);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter counter(device);
  const rex::u32 surface = CreateSurfaceAt(device, 0, kWidth, kHeight);

  // Uploads and resolves between draws.
  ClearSurface(device, surface, kRedClear);
  CHECK(counter.CountResolved(surface, kRed, kWidth, kHeight) == kTargetPixels);
  const rex::u32 filled = CreateFilledTexture(device, kColorFormat, 0xFF);
  CHECK(counter.Count(filled, {1.0f, 1.0f, 1.0f, 1.0f}, kWidth, kHeight) == kTargetPixels);
  ClearSurface(device, surface, kGreenClear);
  CHECK(counter.CountResolved(surface, kGreen, kWidth, kHeight) == kTargetPixels);
}

REX_TEST_CASE("an XD3D query counts over a submit, with and without the command thread", "[gpu]") {
  const std::string_view command_thread = GENERATE("on", "off");
  CAPTURE(command_thread);
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, command_thread);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const auto pixels = CountPixels(device, [&device] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    device.GetPresentManager().Swap(0, 0);
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  });
  CHECK(pixels == 2 * kTargetPixels);
}

REX_TEST_CASE("many XD3D command lists in one frame finish in order", "[gpu]") {
  constexpr rex::u32 kEventType = 8;
  constexpr rex::u32 kEnd = 1;
  constexpr int kLists = 16;
  const std::string_view command_thread = GENERATE("on", "off");
  CAPTURE(command_thread);
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, command_thread);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  const rex::Result<rex::u32> query =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(query);
  const rex::u32 data = *query + 0x100;
  device.GetMemory().GetView().TranslateVirtual<rex::be_u32*>(*query)[1] = kEventType;
  xd3d::QueryManager& queries = device.GetQueryManager();

  // Each poll of an open event query submits the list.
  for (int i = 0; i < kLists; ++i) {
    device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF00FF00, 1.0, 0, 0);
    queries.Issue(*query, kEnd);
    queries.GetData(*query, data, 4, 0);
  }
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  rex::i32 pending = 1;
  while (pending != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
    pending = queries.GetData(*query, data, 4, 0);
  }
  CHECK(pending == 0);
}

REX_TEST_CASE("an XD3D renderer detaches during a present with the command thread", "[gpu]") {
  const TestWindow window;
  if (window.Get().type == rex::NativeWindow::Type::kNone) {
    SKIP("no window is available");
  }
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);
  rex::gpu::IGraphicsDriver* driver = renderer.GetDriver();
  if (!driver->SetSurface(window.Get())) {
    SKIP("the graphics adapter cannot present to a window");
  }
  driver->ResizeSurface(TestWindow::kSize, TestWindow::kSize);
  ClearAndSwap(device);
  REQUIRE(driver->BeginPresent());
  renderer.Detach();
  driver->EndPresent();

  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);
  ClearAndSwap(device);
  CHECK(driver->BeginPresent());
  driver->EndPresent();
}

REX_TEST_CASE("attaching a title without the XD3D offsets fails with their names", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  CHECK(Contains(renderer.Attach(XD3DTitleImage(false, true)), "constants"));
  CHECK(Contains(renderer.Attach(XD3DTitleImage(true, false)), "Direct3D_CreateDevice"));

  xd3d::RenderDevice without_driver;
  const XD3DTitleImage library;
  CHECK(Contains(renderer.Attach(without_driver, library), "rex::gpu-xd3d"));
}

REX_TEST_CASE("an XD3D renderer detaches twice and attaches again", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  CHECK_FALSE(renderer.Attach(XD3DTitleImage(false, true)));
  renderer.Detach();

  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  const std::unique_ptr<xd3d::OcclusionQuery> query =
      device.GetQueryManager().CreateOcclusionQuery();
  REQUIRE(query);
  query->Begin();
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFFFF0000, 1.0, 0, 0);
  renderer.Detach();
  renderer.Detach();

  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);
  ClearAndSwap(device);
  CHECK(device.GetPresentManager().GetSwapCount() == 1);
}

REX_TEST_CASE("a texture manager of the project scales the surfaces", "[gpu]") {
  ScalingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const rex::u32 surface = BindTarget(device);
  const xd3d::HostTexture* texture = device.GetTextureManager().GetHostTexture(surface);
  REQUIRE(texture);
  const xd3d::HostTextureInfo info = device.GetTextureManager().GetTextureInfo(*texture);
  CHECK(info.width == 2 * kWidth);
  CHECK(info.height == 2 * kHeight);
  CHECK(info.title_width == kWidth);
  CHECK(info.title_height == kHeight);
}

REX_TEST_CASE("a texture manager of the project selects the host format of color surfaces",
              "[gpu]") {
  FloatRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::TextureManager& textures = device.GetTextureManager();
  const auto get_format = [&textures](rex::u32 surface) {
    const xd3d::HostTexture* texture = textures.GetHostTexture(surface);
    REQUIRE(texture);
    return textures.GetTextureInfo(*texture).format;
  };
  CHECK(get_format(BindTarget(device)) == xd3d::HostFormat::kRGBA16F);
  const rex::u32 resolved = CreateColorTexture(device);
  ResolveTarget(device, resolved);
  CHECK(get_format(resolved) == xd3d::HostFormat::kRGBA16F);
  const rex::u32 depth = textures.CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
  CHECK(get_format(depth) == xd3d::HostFormat::kD32FS8);
}

REX_TEST_CASE("an XD3D surface with 16 bit fixed point components has a floating point format",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const auto get_format = [&](rex::xenos::TextureFormat format) {
    const rex::u32 surface = device.GetTextureManager().CreateSurface(
        kWidth, kHeight, static_cast<rex::u32>(format), 0, 0);
    REQUIRE(surface != 0);
    return GetInfo(device, surface).format;
  };
  CHECK(get_format(rex::xenos::TextureFormat::k_16_16_EDRAM) == xd3d::HostFormat::kRG16F);
  CHECK(get_format(rex::xenos::TextureFormat::k_16_16_16_16_EDRAM) == xd3d::HostFormat::kRGBA16F);
}

REX_TEST_CASE("a draw takes the user clip planes that the title enabled", "[gpu]") {
  xd3d::RenderDevice device;
  xd3d::StateManager& states = device.GetStateManager();
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);

  const std::array<rex::be_f32, 4> plane{1.0f, 2.0f, 3.0f, 4.0f};
  states.SetClipPlane(2, rex::memory::MappedPtr<const rex::be_f32>::FromHost(plane.data()));
  std::array<rex::be_f32, 4> returned{};
  states.GetClipPlane(2, rex::memory::MappedPtr<rex::be_f32>::FromHost(returned.data()));
  CHECK(returned == plane);

  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x4000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  device.SetDeviceAddress(*address);
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  REQUIRE(registers);
  rex::xenos::reg::PA_CL_CLIP_CNTL clip{};
  registers->clip_control = clip.value;
  CHECK(states.GetDrawState().clip_plane_mask == 0);
  clip.ucp_ena = 1u << 2;
  registers->clip_control = clip.value;
  const xd3d::DrawCallState draw = states.GetDrawState();
  CHECK(draw.clip_plane_mask == 1u << 2);
  CHECK(draw.clip_planes[2] == std::array{1.0f, 2.0f, 3.0f, 4.0f});
  CHECK_FALSE(draw.clip_plane_cull_only);
  clip.ucp_cull_only_ena = 1;
  registers->clip_control = clip.value;
  CHECK(states.GetDrawState().clip_plane_cull_only);
  clip.clip_disable = 1;
  registers->clip_control = clip.value;
  CHECK(states.GetDrawState().clip_plane_mask == 0);
}

REX_TEST_CASE("the XD3D renderer returns the targets and shaders that were set", "[gpu]") {
  static constexpr std::array<rex::u8, 16> kBytecode{};
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);

  const rex::u32 surface = BindTarget(device);
  CHECK(device.GetStateManager().GetHostRenderTarget(0) ==
        device.GetTextureManager().GetHostTexture(surface));
  CHECK(device.GetStateManager().GetHostDepthTarget() == nullptr);

  const rex::u32 shader = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kVertex, {.d3d12 = kBytecode, .vulkan = kBytecode});
  REQUIRE(shader != 0);
  const rex::u32 pixel = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kPixel, {.d3d12 = kBytecode, .vulkan = kBytecode});
  REQUIRE(pixel != 0);
  device.GetStateManager().SetVertexShader(shader);
  device.GetStateManager().SetPixelShader(pixel);
  const rex::u32 references = device.AddResourceReference(shader);
  rex::be_u32 current_vertex = 0;
  rex::be_u32 current_pixel = 0;
  device.GetStateManager().GetVertexShader(
      rex::memory::MappedPtr<rex::be_u32>::FromHost(&current_vertex));
  device.GetStateManager().GetPixelShader(
      rex::memory::MappedPtr<rex::be_u32>::FromHost(&current_pixel));
  CHECK(current_vertex == shader);
  CHECK(current_pixel == pixel);
  CHECK(device.AddResourceReference(shader) == references + 2);
  // The count of the create call and the one of the getter.
  CHECK(device.AddResourceReference(pixel) == 3);
}

REX_TEST_CASE("the XD3D getters of bound resources add one reference", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::StateManager& states = device.GetStateManager();
  const auto check_reference = [&device](rex::u32 resource, const auto& get) {
    REQUIRE(resource != 0);
    const rex::u32 references = device.AddResourceReference(resource);
    CHECK(get() == resource);
    CHECK(device.AddResourceReference(resource) == references + 2);
  };

  const rex::u32 target = BindTarget(device);
  check_reference(target, [&] { return states.GetRenderTarget(0); });

  const rex::u32 depth =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
  states.SetDepthStencilSurface(depth);
  check_reference(depth, [&] { return states.GetDepthStencilSurface(); });

  static constexpr std::array<rex::u8, 16> kBytecode{};
  const rex::u32 vertex_shader = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kVertex, {.d3d12 = kBytecode, .vulkan = kBytecode});
  states.SetVertexShader(vertex_shader);
  check_reference(vertex_shader, [&] {
    rex::be_u32 current = 0;
    states.GetVertexShader(rex::memory::MappedPtr<rex::be_u32>::FromHost(&current));
    return rex::u32{current};
  });
  const rex::u32 pixel_shader = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kPixel, {.d3d12 = kBytecode, .vulkan = kBytecode});
  states.SetPixelShader(pixel_shader);
  check_reference(pixel_shader, [&] {
    rex::be_u32 current = 0;
    states.GetPixelShader(rex::memory::MappedPtr<rex::be_u32>::FromHost(&current));
    return rex::u32{current};
  });

  const auto elements = GetPositionElements();
  const rex::u32 declaration = device.GetShaderManager().CreateVertexDeclaration(
      rex::memory::MappedPtr<const kernel_xd3d::VertexElement>::FromHost(elements.data()));
  states.SetVertexDeclaration(declaration);
  check_reference(declaration, [&] { return states.GetVertexDeclaration(); });

  const rex::u32 texture = CreateColorTexture(device);
  states.SetTexture(0, texture, 0);
  check_reference(texture, [&] { return states.GetTexture(0); });

  const rex::u32 vertices = device.GetBufferManager().CreateVertexBuffer(64, 0, 0);
  states.SetStreamSource(0, vertices, 0, 16, 0);
  check_reference(vertices, [&] { return states.GetStreamSource(0, {}, {}); });

  const rex::u32 indices = device.GetBufferManager().CreateIndexBuffer(64, 0, 1, 0);
  states.SetIndices(indices);
  check_reference(indices, [&] { return states.GetIndices(); });
}

REX_TEST_CASE("an XD3D fence of the renderer is complete when it is inserted", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);

  const rex::u32 first = device.InsertFence();
  const rex::u32 second = device.InsertFence();
  CHECK(first != second);
  CHECK(device.IsFencePending(second) == 0);
  device.WaitForFence(second);
  CHECK(device.SetRingBufferParameters(0) == 0);
  CHECK(device.GetDrawManager().EndZPass() == 0);
}

REX_TEST_CASE("an XD3D draw of streamed indices and vertices covers the target", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::DrawManager& draws = device.GetDrawManager();
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  constexpr rex::u32 kIndex16 = 1;
  constexpr rex::u32 kIndex32 = 6;
  constexpr rex::u32 kStride = 2 * sizeof(rex::be_f32);

  const auto draw = [&](rex::xenos::PrimitiveType type, rex::u32 format, const auto& order) {
    rex::be_u32 index_address = 0;
    rex::be_u32 vertex_address = 0;
    REQUIRE(draws.BeginIndexedVertices(
                static_cast<rex::u32>(type), 4, 8, static_cast<rex::u32>(order.size()), format,
                kStride, rex::memory::MappedPtr<rex::be_u32>::FromHost(&index_address),
                rex::memory::MappedPtr<rex::be_u32>::FromHost(&vertex_address)) == 0);
    auto* positions = view.TranslateVirtual<rex::be_f32*>(vertex_address);
    std::ranges::fill(std::span(positions, 8), rex::be_f32(0.0f));
    std::ranges::copy(kTargetStrip, positions + 8);
    using Index = std::remove_cvref_t<decltype(order)>::value_type;
    std::ranges::copy(order, view.TranslateVirtual<Index*>(index_address));
    draws.EndIndexedVertices();
  };

  CHECK(CountPixels(device, [&] {
          draw(rex::xenos::PrimitiveType::kTriangleStrip, kIndex16,
               std::array<rex::be_u16, 4>{0, 1, 2, 3});
        }) == kTargetPixels);
  CHECK(CountPixels(device, [&] {
          draw(rex::xenos::PrimitiveType::kQuadList, kIndex32,
               std::array<rex::be_u32, 4>{0, 1, 3, 2});
        }) == kTargetPixels);
}

REX_TEST_CASE("an XD3D shader that the title registers draws with the hash of its container",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kVirtualSize = 0x30;
  constexpr rex::u32 kPhysicalSize = 0x10;
  constexpr rex::u32 kPhysical = 0x800;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  xd3d::StateManager& states = device.GetStateManager();

  const auto register_shader = [&](rex::u32 header_bytes, rex::u32 flags) {
    const rex::Result<rex::u32> shader =
        device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
    REQUIRE(shader);
    std::array<rex::u8, kVirtualSize + kPhysicalSize> container{};
    const std::array<rex::be_u32, 3> words{flags, kVirtualSize, kPhysicalSize};
    std::memcpy(container.data(), words.data(), sizeof(words));
    std::ranges::fill(std::span(container).subspan(kVirtualSize), rex::u8{0x5A});
    std::memcpy(view.TranslateVirtual(*shader + header_bytes), container.data(), kVirtualSize);
    std::memcpy(view.TranslateVirtual(*shader + kPhysical), container.data() + kVirtualSize,
                kPhysicalSize);
    const rex::Result<rex::u64> hash = rex::xenos::GetShaderHash(container);
    REQUIRE(hash);
    if (flags & 1) {
      device.GetShaderManager().RegisterVertexShader(*shader, *shader + kPhysical);
      states.SetVertexShader(*shader);
    } else {
      device.GetShaderManager().RegisterPixelShader(*shader, *shader + kPhysical);
      states.SetPixelShader(*shader);
    }
    return *hash;
  };

  const rex::u64 vertex = register_shader(872, 0x102A1101);
  const rex::u64 pixel = register_shader(40, 0x102A1100);
  const xd3d::DrawCallState draw = states.GetDrawState();
  CHECK(draw.vertex_shader_hash == vertex);
  CHECK(draw.pixel_shader_hash == pixel);
}

REX_TEST_CASE("an XD3D shader sets its bool and loop literals each time the title sets it",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  kernel_xd3d::DeviceConstants* constants = device.GetConstants();
  const auto create = [&device](const shader_test::Fixture& fixture) {
    return CreateTitleShader(device, shader_test::Build(fixture).bytes, fixture.vertex);
  };
  shader_test::Fixture fixture;
  fixture.ints = {{0x2324, {0x103, 0x203}}, {0x2330, {0x303}}};
  fixture.bools = {{0x2300, {{0xFFFFFFFC, 0x2}}}};
  const rex::u32 vertex = create(fixture);
  fixture.vertex = false;
  fixture.ints = {{0x2360, {0x403}}};
  // A literal outside the bool and loop constants writes nothing.
  fixture.bools = {{0x2314, {{0, 0x5}}}, {0x22FC, {{0, 0x5}}}};
  const rex::u32 pixel = create(fixture);
  constants->vertex_bools[0] = 0x11;
  constants->pixel_floats[255][3] = 1.0f;

  states.SetVertexShader(vertex);
  states.SetPixelShader(pixel);
  CHECK(constants->vertex_bools[0] == 0x12u);
  CHECK(constants->vertex_loops[0] == 0u);
  CHECK(constants->vertex_loops[1] == 0x103u);
  CHECK(constants->vertex_loops[2] == 0x203u);
  CHECK(constants->vertex_loops[4] == 0x303u);
  CHECK(constants->pixel_bools[1] == 0x5u);
  CHECK(constants->pixel_loops[0] == 0x403u);
  CHECK(constants->pixel_floats[255][3] == 1.0f);

  constants->vertex_loops[1] = 7;
  states.SetVertexShader(0);
  CHECK(constants->vertex_loops[1] == 7u);
  states.SetVertexShader(vertex);
  CHECK(constants->vertex_loops[1] == 0x103u);
}

REX_TEST_CASE("an XD3D draw has the bool and loop literals of the shader that its override selects",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  kernel_xd3d::DeviceConstants* constants = device.GetConstants();
  shader_test::Fixture fixture;
  fixture.vertex = false;
  const auto create = [&](rex::u32 loop, rex::u32 bools) {
    fixture.ints = {{0x2360, {loop}}};
    fixture.bools = {{0x2310, {{0xFFFFFFF0, bools}}}};
    const std::vector<rex::u8> container = shader_test::Build(fixture).bytes;
    const rex::Result<rex::u64> hash = rex::xenos::GetShaderHash(container);
    REQUIRE(hash);
    device.GetShaderManager().ReplaceShader(*hash, GetDrawShaders().GetPixelShader());
    states.SetPixelShader(CreateTitleShader(device, container, false));
    return *hash;
  };
  const rex::u64 selected_hash = create(7, 0x2);
  constants->pixel_bools[0] = 0x50;
  const rex::u64 bound_hash = create(3, 0x1);

  using Values = std::array<rex::u32, 2>;
  Values values{};
  const rex::u32 bool_offset = GetConstantOffset("g_BooleansArray") + 4 * 4;
  const rex::u32 loop_offset = GetConstantOffset("g_LoopConstants") + 16 * 4 * 4;
  device.draw_manager->fill_constants = [&](std::span<std::byte> shared) {
    values = {ReadConstant<rex::u32>(shared, bool_offset),
              ReadConstant<rex::u32>(shared, loop_offset)};
  };
  rex::u64 hash = selected_hash;
  rex::u64 drawn_hash = 0;
  device.draw_manager->override_state = [&](xd3d::DrawCallState& state) {
    drawn_hash = state.pixel_shader_hash;
    state.pixel_shader_hash = hash;
  };

  bool drawn = DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip);
  CHECK(drawn);
  CHECK(drawn_hash == bound_hash);
  CHECK(values == Values{0x52, 7});
  CHECK(constants->pixel_bools[0] == 0x51u);
  CHECK(constants->pixel_loops[0] == 3u);
  hash = bound_hash;
  // A change of the project applies from the next frame.
  Swap(device);
  drawn = DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip);
  CHECK(drawn);
  CHECK(values == Values{0x51, 3});
}

REX_TEST_CASE("the hash of an XD3D shader of the project selects it in a draw", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const xd3d::ShaderManager& shaders = device.GetShaderManager();
  const rex::u32 selected = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kPixel, GetDrawShaders().GetPixelShader());
  const rex::u32 bound = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kPixel, GetDrawShaders().GetNaNConstantShader());
  REQUIRE(selected != 0);
  REQUIRE(bound != 0);
  device.GetStateManager().SetPixelShader(bound);
  CHECK(CountTargetPixels(device) == 0);
  CHECK(shaders.GetShaderHash(bound) != shaders.GetShaderHash(selected));
  CHECK(shaders.GetShaderHash(0) == 0);

  device.draw_manager->override_state = [&](xd3d::DrawCallState& state) {
    CHECK(state.pixel_shader_hash == shaders.GetShaderHash(bound));
    state.pixel_shader_hash = shaders.GetShaderHash(selected);
  };
  CHECK(CountTargetPixels(device) == kTargetPixels);
}

REX_TEST_CASE("XD3D swaps without a present thread do not block without an interval", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  BindTarget(device);

  constexpr rex::u32 kUnknownInterval = 8;
  for (const rex::u32 interval : {kImmediate, kUnknownInterval}) {
    present.SetPresentationInterval(interval);
    std::future<void> swaps = std::async(std::launch::async, [&device] {
      ClearAndSwap(device);
      ClearAndSwap(device);
    });
    CHECK(swaps.wait_for(5s) == std::future_status::ready);
    UnblockSwap(swaps, present);
  }
  CHECK(present.GetSwapCount() == 4);
}

REX_TEST_CASE("an XD3D swap without an interval waits until the window takes its frame", "[gpu]") {
  const TestWindow window;
  if (window.Get().type == rex::NativeWindow::Type::kNone) {
    SKIP("no window is available");
  }
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  present.SetPresentationInterval(kImmediate);
  BindTarget(device);
  rex::gpu::IGraphicsDriver* driver = renderer.GetDriver();
  if (!driver->SetSurface(window.Get())) {
    SKIP("the graphics adapter cannot present to a window");
  }
  driver->ResizeSurface(TestWindow::kSize, TestWindow::kSize);
  REQUIRE(driver->BeginPresent());
  driver->EndPresent();

  std::future<void> taken = StartSwap(device);
  CHECK(taken.wait_for(50ms) == std::future_status::timeout);
  CHECK(driver->BeginPresent());
  driver->EndPresent();
  CHECK(taken.wait_for(5s) == std::future_status::ready);
  UnblockSwap(taken, present);

  std::future<void> minimized = StartSwap(device);
  CHECK(minimized.wait_for(50ms) == std::future_status::timeout);
  driver->ResizeSurface(0, 0);
  CHECK_FALSE(driver->BeginPresent());
  CHECK(minimized.wait_for(5s) == std::future_status::ready);
  UnblockSwap(minimized, present);

  driver->ResizeSurface(TestWindow::kSize, TestWindow::kSize);
  REQUIRE(driver->BeginPresent());
  driver->EndPresent();
  std::future<void> closed = StartSwap(device);
  CHECK(closed.wait_for(50ms) == std::future_status::timeout);
  CHECK(driver->SetSurface({}));
  CHECK(closed.wait_for(5s) == std::future_status::ready);
  UnblockSwap(closed, present);
}

REX_TEST_CASE("an XD3D title without an interval swaps once for each blank in a minimized window",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  present.SetPresentationInterval(kImmediate);
  BindTarget(device);
  rex::gpu::IGraphicsDriver* driver = renderer.GetDriver();
  using WindowType = rex::NativeWindow::Type;
  // A window without an area gets no swap chain, and the renderer does not read the handles.
  int handle = 0;
  if (!driver->SetSurface({.type = kD3D12 ? WindowType::kWin32 : WindowType::kX11,
                           .window = &handle,
                           .display = &handle})) {
    SKIP("the graphics adapter cannot present to a window");
  }
  driver->ResizeSurface(0, 0);
  CHECK_FALSE(driver->BeginPresent());

  ClearAndSwap(device);
  std::future<void> second = StartSwap(device);
  CHECK(second.wait_for(50ms) == std::future_status::timeout);
  NoInterrupts interrupts;
  present.RaiseVBlank(interrupts);
  CHECK(second.wait_for(5s) == std::future_status::ready);
  UnblockSwap(second, present);

  CHECK(driver->SetSurface({}));
  std::future<void> without_window = std::async(std::launch::async, [&device] {
    ClearAndSwap(device);
    ClearAndSwap(device);
  });
  CHECK(without_window.wait_for(5s) == std::future_status::ready);
  UnblockSwap(without_window, present);
}

// The frame limit marks each frame after the first one as limited for the title.
REX_TEST_CASE("XD3D shows two waiting frames in the order of their swaps", "[gpu]") {
  const TestWindow window;
  if (window.Get().type == rex::NativeWindow::Type::kNone) {
    SKIP("no window is available");
  }
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  rex::gpu::IGraphicsDriver* driver = renderer.GetDriver();
  if (!driver->SetSurface(window.Get())) {
    SKIP("the graphics adapter cannot present to a window");
  }
  driver->ResizeSurface(TestWindow::kSize, TestWindow::kSize);
  PresentOnce(*driver);

  SetRuntimeSetting("gpu.frame_limit", "1000");
  SwapFrame(device);
  SwapFrame(device);

  const rex::gpu::FrameStatus first = driver->WaitForFrame(0);
  CHECK(first.new_frame);
  CHECK_FALSE(first.frame_limit_applied);
  PresentOnce(*driver);
  const rex::gpu::FrameStatus second = driver->WaitForFrame(0);
  CHECK(second.new_frame);
  CHECK(second.frame_limit_applied);
  PresentOnce(*driver);
  CHECK_FALSE(driver->WaitForFrame(0).new_frame);
}

REX_TEST_CASE("a full XD3D frame queue shows only the newest frame", "[gpu]") {
  const TestWindow window;
  if (window.Get().type == rex::NativeWindow::Type::kNone) {
    SKIP("no window is available");
  }
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  rex::gpu::IGraphicsDriver* driver = renderer.GetDriver();
  if (!driver->SetSurface(window.Get())) {
    SKIP("the graphics adapter cannot present to a window");
  }
  driver->ResizeSurface(TestWindow::kSize, TestWindow::kSize);

  // The window holds one frame, and two more can wait.
  SwapFrame(device);
  PresentOnce(*driver);
  SetRuntimeSetting("gpu.frame_limit", "1000");
  SwapFrame(device);
  SwapFrame(device);
  SwapFrame(device);

  const rex::gpu::FrameStatus newest = driver->WaitForFrame(0);
  CHECK(newest.new_frame);
  CHECK(newest.frame_limit_applied);
  PresentOnce(*driver);
  CHECK_FALSE(driver->WaitForFrame(0).new_frame);
}

REX_TEST_CASE("an XD3D frame does not wait for more than a few presents in a row", "[gpu]") {
  const TestWindow window;
  if (window.Get().type == rex::NativeWindow::Type::kNone) {
    SKIP("no window is available");
  }
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  rex::gpu::IGraphicsDriver* driver = renderer.GetDriver();
  if (!driver->SetSurface(window.Get())) {
    SKIP("the graphics adapter cannot present to a window");
  }
  driver->ResizeSurface(TestWindow::kSize, TestWindow::kSize);
  PresentOnce(*driver);

  SwapFrame(device);
  bool waits = true;
  for (int i = 0; i < 8 && waits; ++i) {
    SwapFrame(device);
    PresentOnce(*driver);
    waits = driver->WaitForFrame(0).new_frame;
  }
  CHECK_FALSE(waits);
}

REX_TEST_CASE("no XD3D frame waits after the first present of a restored window", "[gpu]") {
  const TestWindow window;
  if (window.Get().type == rex::NativeWindow::Type::kNone) {
    SKIP("no window is available");
  }
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  rex::gpu::IGraphicsDriver* driver = renderer.GetDriver();
  if (!driver->SetSurface(window.Get())) {
    SKIP("the graphics adapter cannot present to a window");
  }
  driver->ResizeSurface(TestWindow::kSize, TestWindow::kSize);
  PresentOnce(*driver);

  driver->ResizeSurface(0, 0);
  CHECK_FALSE(driver->BeginPresent());
  SwapFrame(device);
  SwapFrame(device);
  driver->ResizeSurface(TestWindow::kSize, TestWindow::kSize);
  PresentOnce(*driver);
  CHECK_FALSE(driver->WaitForFrame(0).new_frame);
}

REX_TEST_CASE("XD3D swaps more frames than it keeps without a window", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  present.SetPresentationInterval(kImmediate);
  BindTarget(device);
  rex::gpu::IGraphicsDriver* driver = renderer.GetDriver();

  std::future<void> swaps = std::async(std::launch::async, [&device] {
    for (int i = 0; i < 8; ++i) {
      ClearAndSwap(device);
    }
  });
  CHECK(swaps.wait_for(5s) == std::future_status::ready);
  UnblockSwap(swaps, present);
  CHECK(present.GetSwapCount() == 8);
  CHECK(driver->WaitForFrame(0).new_frame);
  CHECK_FALSE(driver->WaitForFrame(0).new_frame);
}

REX_TEST_CASE("the frame limit paces an XD3D title without an interval", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);
  SetRuntimeSetting("gpu.frame_limit", "20");

  // The first swap starts the pace and does not wait.
  const auto start = std::chrono::steady_clock::now();
  for (int i = 0; i < 5; ++i) {
    ClearAndSwap(device);
  }
  CHECK(rex::test::MillisSince(start) >= 199);
}

REX_TEST_CASE("an XD3D swap waits for the slower of the interval and the frame limit", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  BindTarget(device);
  NoInterrupts interrupts;

  SetRuntimeSetting("gpu.frame_limit", "1000");
  ClearAndSwap(device);
  std::future<void> second = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(second.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(second.wait_for(5s) == std::future_status::ready);
  UnblockSwap(second, present);

  SetRuntimeSetting("gpu.frame_limit", "10");
  for (int i = 0; i < 10; ++i) {
    present.RaiseVBlank(interrupts);
  }
  const auto start = std::chrono::steady_clock::now();
  ClearAndSwap(device);
  present.RaiseVBlank(interrupts);
  std::future<void> limited = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(limited.wait_for(5s) == std::future_status::ready);
  UnblockSwap(limited, present);
  CHECK(rex::test::MillisSince(start) >= 99);
}

REX_TEST_CASE("the XD3D renderer measures the GPU time of its frames", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);

  CHECK_FALSE(device.GetGPUFrameTime().has_value());
  for (int i = 0; i < 6; ++i) {
    ClearAndSwap(device);
  }
  CHECK(device.GetGPUFrameTime().value_or(0.0) > 0.0);
}

REX_TEST_CASE("each XD3D swap waits for its own vertical blank", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  BindTarget(device);
  NoInterrupts interrupts;

  ClearAndSwap(device);
  std::future<void> second = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(second.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(second.wait_for(5s) == std::future_status::ready);
  UnblockSwap(second, present);

  std::future<void> without_draw =
      std::async(std::launch::async, [&device] { SwapTarget(device); });
  CHECK(without_draw.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(without_draw.wait_for(5s) == std::future_status::ready);
  UnblockSwap(without_draw, present);

  const rex::u32 blanks = present.GetVBlankCount();
  std::future<void> third = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(third.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(third.wait_for(5s) == std::future_status::ready);
  UnblockSwap(third, present);
  CHECK(present.GetVBlankCount() == blanks + 1);
}

REX_TEST_CASE("a late XD3D swap takes the current vertical blank below its threshold", "[gpu]") {
  constexpr rex::u32 kNever = 0;
  constexpr rex::u32 kAlways = 100;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  BindTarget(device);
  NoInterrupts interrupts;

  for (const rex::u32 threshold : {kNever, kAlways}) {
    device.GetStateManager().SetRenderState(
        kernel_xd3d::RenderStateType::kPresentImmediateThreshold, threshold);
    for (int i = 0; i < 4; ++i) {
      present.RaiseVBlank(interrupts);
    }
    ClearAndSwap(device);
    std::future<void> next = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
    CHECK(next.wait_for(threshold == kAlways ? 5s : 50ms) ==
          (threshold == kAlways ? std::future_status::ready : std::future_status::timeout));
    present.RaiseVBlank(interrupts);
    CHECK(next.wait_for(5s) == std::future_status::ready);
    UnblockSwap(next, present);
  }
}

REX_TEST_CASE("a synchronized XD3D swap does not wait for its interval again", "[gpu]") {
  constexpr rex::u32 kEverySecondBlank = 2;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  present.SetPresentationInterval(kEverySecondBlank);
  BindTarget(device);
  NoInterrupts interrupts;

  present.RaiseVBlank(interrupts);
  ClearAndSwap(device);
  std::future<void> synchronized =
      std::async(std::launch::async, [&present] { present.SynchronizeToPresentationInterval(); });
  CHECK(synchronized.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(synchronized.wait_for(5s) == std::future_status::ready);
  UnblockSwap(synchronized, present);

  std::future<void> second = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(second.wait_for(5s) == std::future_status::ready);
  UnblockSwap(second, present);
  std::future<void> third = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(third.wait_for(50ms) == std::future_status::timeout);
  UnblockSwap(third, present);
}

REX_TEST_CASE("an XD3D swap without an interval ends the synchronization before it", "[gpu]") {
  constexpr rex::u32 kEverySecondBlank = 2;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  present.SetPresentationInterval(kEverySecondBlank);
  BindTarget(device);
  NoInterrupts interrupts;

  present.RaiseVBlank(interrupts);
  ClearAndSwap(device);
  present.RaiseVBlank(interrupts);
  present.SynchronizeToPresentationInterval();
  present.SetPresentationInterval(kImmediate);
  ClearAndSwap(device);

  present.SetPresentationInterval(kEverySecondBlank);
  std::future<void> next = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(next.wait_for(50ms) == std::future_status::timeout);
  UnblockSwap(next, present);
}

REX_TEST_CASE("a project swaps an extra XD3D frame without a wait", "[gpu]") {
  ExtraFrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  BindTarget(device);
  NoInterrupts interrupts;

  ClearAndSwap(device);
  device.present_manager->swaps_extra_frame = true;
  std::future<void> extra = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(extra.wait_for(5s) == std::future_status::ready);
  UnblockSwap(extra, present);

  device.present_manager->swaps_extra_frame = false;
  std::future<void> next = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(next.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(next.wait_for(5s) == std::future_status::ready);
  UnblockSwap(next, present);
}

REX_TEST_CASE("a project swaps an XD3D frame between two frames at the pace of the title",
              "[gpu]") {
  ExtraFrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  BindTarget(device);
  NoInterrupts interrupts;

  ClearAndSwap(device);
  device.present_manager->swaps_frame_between = true;
  for (int i = 0; i < 2; ++i) {
    std::future<void> next = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
    CHECK(next.wait_for(50ms) == std::future_status::timeout);
    present.RaiseVBlank(interrupts);
    CHECK(next.wait_for(5s) == std::future_status::ready);
    UnblockSwap(next, present);
  }
  CHECK(present.GetSwapCount() == 5);
}

kernel_xd3d::SwapStatus QuerySwaps(xd3d::RenderDevice& device) {
  kernel_xd3d::SwapStatus status{};
  device.GetPresentManager().QuerySwapStatus(
      rex::memory::MappedPtr<kernel_xd3d::SwapStatus>::FromHost(&status));
  return status;
}

REX_TEST_CASE("the XD3D swap status counts the swaps until their vertical blank", "[gpu]") {
  ExtraFrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  BindTarget(device);
  NoInterrupts interrupts;
  present.SetSwapMode(1);
  device.present_manager->swaps_extra_frame = true;

  for (int i = 0; i < 3; ++i) {
    ClearAndSwap(device);
  }
  CHECK(u32{QuerySwaps(device).swap} == 3);
  CHECK(u32{QuerySwaps(device).enqueued_count} == 3);
  present.RaiseVBlank(interrupts);
  CHECK(u32{QuerySwaps(device).enqueued_count} == 2);
}

REX_TEST_CASE("an asynchronous XD3D title waits until no swap is queued", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  BindTarget(device);
  present.SetSwapMode(1);

  std::future<void> title = std::async(std::launch::async, [&device] {
    for (int i = 0; i < 3; ++i) {
      ClearAndSwap(device);
    }
    while (u32{QuerySwaps(device).enqueued_count} != 0) {
      std::this_thread::sleep_for(1ms);
    }
  });
  NoInterrupts interrupts;
  for (int i = 0; i < 500 && title.wait_for(10ms) != std::future_status::ready; ++i) {
    present.RaiseVBlank(interrupts);
  }
  CHECK(title.wait_for(0ms) == std::future_status::ready);
}

std::vector<rex::u32> g_swap_numbers;

REX_FUNC(RecordSwapNumber) {
  g_swap_numbers.push_back(
      rex::memory::GuestToHostPointer<kernel_xd3d::SwapData*>(base, ctx.r3.u32)->swap);
}

REX_TEST_CASE("the XD3D swap callback runs once for each swap", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  rex::kernel::FunctionDispatcher& dispatcher =
      rex::kernel::GetFunctionDispatcher(renderer.GetRuntime());
  constexpr rex::u32 kCodeBase = 0x8F000000;
  REQUIRE(dispatcher.InitializeFunctionTable(kCodeBase, 0x10000, kCodeBase, 0x100000,
                                             /*is_entrypoint=*/true));
  const rex::u32 callback = dispatcher.AllocateThunk(&RecordSwapNumber, 0);
  REQUIRE(callback != 0);
  xd3d::PresentManager& present = device.GetPresentManager();
  present.SetPresentationInterval(kImmediate);
  BindTarget(device);
  present.SetSwapCallback(callback);
  g_swap_numbers.clear();

  ClearAndSwap(device);
  ClearAndSwap(device);

  CHECK(g_swap_numbers == std::vector<rex::u32>{1, 2});
}

REX_FUNC(ShowSwapImmediately) {
  auto* data = rex::memory::GuestToHostPointer<kernel_xd3d::SwapData*>(base, ctx.r3.u32);
  data->swap_vblank = data->last_vblank;
}

REX_TEST_CASE("an XD3D swap that its callback shows earlier sets the pace of the next swap",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  rex::kernel::FunctionDispatcher& dispatcher =
      rex::kernel::GetFunctionDispatcher(renderer.GetRuntime());
  constexpr rex::u32 kCodeBase = 0x8F000000;
  REQUIRE(dispatcher.InitializeFunctionTable(kCodeBase, 0x10000, kCodeBase, 0x100000,
                                             /*is_entrypoint=*/true));
  const rex::u32 callback = dispatcher.AllocateThunk(&ShowSwapImmediately, 0);
  REQUIRE(callback != 0);
  xd3d::PresentManager& present = device.GetPresentManager();
  present.SetPresentationInterval(1);
  BindTarget(device);
  NoInterrupts interrupts;
  present.RaiseVBlank(interrupts);

  present.SetSwapCallback(callback);
  ClearAndSwap(device);
  present.SetSwapCallback(0);
  CHECK(present.GetLastSwapVBlank() == 1);

  std::future<void> next = StartSwap(device);
  CHECK(next.wait_for(5s) == std::future_status::ready);
  UnblockSwap(next, present);
}

REX_TEST_CASE("a project waits after an XD3D swap without the renderer lock", "[gpu]") {
  TimedRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  Reset(device, kWidth, kHeight);
  BindTarget(device);
  TimedPresentManager& present = *device.present_manager;
  present.time = std::chrono::steady_clock::now() + 100ms;

  std::future<void> entered = present.entered.get_future();
  std::future<void> swap = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(entered.wait_for(5s) == std::future_status::ready);
  std::future<void> other = std::async(std::launch::async, [&device] {
    device.GetPresentManager().SynchronizeToPresentationInterval();
  });
  CHECK(other.wait_for(5s) == std::future_status::ready);
  present.release.set_value();
  swap.get();
  CHECK(present.render_width == kWidth);
  CHECK(present.returned >= present.time);
}

REX_TEST_CASE("an XD3D draw over the whole target covers every pixel", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);

  const rex::u64 covered = CountPixels(device, [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  });
  CHECK(covered == kTargetPixels);
}

REX_TEST_CASE("a draw manager of the project skips an XD3D draw", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  int draws = 0;
  xd3d::DrawCallState::HostViewport viewport{};
  device.draw_manager->override_draw = [&](const xd3d::DrawCall& draw) {
    ++draws;
    viewport = draw.state.viewport;
  };

  const rex::u64 covered = CountPixels(device, [&] {
    CHECK_FALSE(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  });
  CHECK(covered == 0);
  CHECK(draws == 1);
  CHECK(viewport.x == 0.0f);
  CHECK(viewport.width == static_cast<rex::f32>(kWidth));
  CHECK(viewport.height == static_cast<rex::f32>(kHeight));
  CHECK(viewport.scissor_right == static_cast<rex::i32>(kWidth));
  CHECK(viewport.scissor_bottom == static_cast<rex::i32>(kHeight));
}

REX_TEST_CASE("a draw manager of the project changes the state of an XD3D draw", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  device.draw_manager->override_state = [](xd3d::DrawCallState& state) {
    state.viewport.scissor_right = static_cast<rex::i32>(kWidth / 4);
  };
  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };

  CHECK(CountPixels(device, draw) == kTargetPixels / 4);
  device.draw_manager->override_state = nullptr;
  CHECK(CountPixels(device, draw) == kTargetPixels);
}

REX_TEST_CASE("a draw manager of the project moves a viewport by half a host pixel", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  // The edges are at 16.75 and 32.25 pixels, and 0.5 pixels further right after the move.
  const std::array<rex::f32, 8> strip{-0.4921875f, 2.0f,  -0.0078125f, 2.0f,
                                      -0.4921875f, -2.0f, -0.0078125f, -2.0f};
  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, strip));
  };

  CHECK(CountPixels(device, draw) == rex::u64{15} * kHeight);
  device.draw_manager->override_state = [](xd3d::DrawCallState& state) {
    state.viewport.x += 0.5f;
  };
  CHECK(CountPixels(device, draw) == rex::u64{16} * kHeight);
}

REX_TEST_CASE("a draw manager of the project surrounds one XD3D draw", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const std::unique_ptr<xd3d::OcclusionQuery> query =
      device.GetQueryManager().CreateOcclusionQuery();
  REQUIRE(query);
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    query->Begin();
    device.draw_manager->DrawBase(draw);
    // The second call draws nothing.
    device.draw_manager->DrawBase(draw);
    query->End();
  };

  CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  CHECK(WaitForPixels(device, *query) == kTargetPixels);
}

REX_TEST_CASE("an XD3D clear of absent color targets keeps the depth", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::DrawManager& draws = device.GetDrawManager();
  const rex::u32 color = states.GetRenderTarget(0);
  draws.Clear(0, {}, kClearDepth, 0, 1.0, 0, 0);
  CHECK(CountTargetPixels(device) == kTargetPixels);

  states.SetRenderTarget(0, 0);
  draws.Clear(0, {}, kClearTarget | kClearDepth, 0, 0.0, 0, 0);
  states.SetRenderTarget(0, color);
  CHECK(CountTargetPixels(device) == kTargetPixels);

  states.SetRenderTarget(0, 0);
  draws.Clear(0, {}, kClearDepth, 0, 0.0, 0, 0);
  states.SetRenderTarget(0, color);
  CHECK(CountTargetPixels(device) == 0);

  constexpr rex::u32 kOnePassZPass = 2;
  states.SetRenderTarget(0, 0);
  draws.BeginTiling(0, 1, {}, {}, 1.0, 0);
  states.SetRenderTarget(0, color);
  CHECK(CountTargetPixels(device) == 0);
  states.SetRenderTarget(0, 0);
  draws.BeginTiling(kOnePassZPass, 1, {}, {}, 1.0, 0);
  states.SetRenderTarget(0, color);
  CHECK(CountTargetPixels(device) == kTargetPixels);
}

REX_TEST_CASE("XD3D draws and clears use a color target after an empty slot", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 color = states.GetRenderTarget(0);
  states.SetRenderTarget(0, 0);
  states.SetRenderTarget(1, color);
  CHECK(CountTargetPixels(device) == kTargetPixels);

  PrepareDepthDraws(device);
  states.SetRenderTarget(0, 0);
  constexpr rex::u32 kClearTarget1 = 2;
  device.GetDrawManager().Clear(0, {}, kClearTarget1 | kClearDepth, 0, 0.0, 0, 0);
  CHECK(CountTargetPixels(device) == 0);
  device.GetDrawManager().Clear(0, {}, kClearTarget1 | kClearDepth, 0, 1.0, 0, 0);
  CHECK(CountTargetPixels(device) == kTargetPixels);
}

REX_TEST_CASE("an XD3D draw is clipped by the user clip planes of the title", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  // A mirrored y finds no pixel of the upper half under the second plane.
  const std::array<rex::f32, 8> upper_half{-2.0f, 2.0f, 2.0f, 2.0f, -2.0f, 0.0f, 2.0f, 0.0f};

  SetOnlyClipPlane(device, 0, {1.0f, 0.0f, 0.0f, 0.0f});
  const rex::u64 right = CountPixels(device, [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  });
  CHECK(right >= kTargetPixels / 2 - kHeight);
  CHECK(right <= kTargetPixels / 2);

  SetOnlyClipPlane(device, 1, {0.0f, 1.0f, 0.0f, -0.5f});
  const rex::u64 top = CountPixels(device, [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, upper_half));
  });
  CHECK(top >= kTargetPixels / 4);
  CHECK(top <= kTargetPixels / 4 + kWidth);
}

REX_TEST_CASE("the user clip planes of the title clip XD3D lines and remove points by their center",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  rex::xenos::reg::PA_SU_POINT_MINMAX size{};
  size.min_size = 64;
  size.max_size = 64;
  device.GetRegisters()->point_size_range = size.value;
  SetOnlyClipPlane(device, 0, {1.0f, 0.0f, 0.0f, 0.0f});
  const auto count = [&](rex::xenos::PrimitiveType type, const auto& positions) {
    return CountPixels(device, [&] { CHECK(DrawPositions(device, type, positions)); });
  };

  const rex::u64 line =
      count(rex::xenos::PrimitiveType::kLineList, std::array{-2.0f, 0.3f, 2.0f, 0.3f});
  CHECK(line >= kWidth / 2 - 1);
  CHECK(line <= kWidth / 2 + 1);

  CHECK(count(rex::xenos::PrimitiveType::kPointList, std::array{0.05f, 0.0f}) >= 56);
  CHECK(count(rex::xenos::PrimitiveType::kPointList, std::array{-0.05f, 0.0f}) == 0);
}

REX_TEST_CASE("an XD3D user clip plane that only culls removes whole primitives", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const auto set_plane = [&](const std::array<rex::be_f32, 4>& plane) {
    SetOnlyClipPlane(device, 0, plane);
    rex::xenos::reg::PA_CL_CLIP_CNTL clip{};
    clip.value = device.GetRegisters()->clip_control;
    clip.ucp_cull_only_ena = 1;
    device.GetRegisters()->clip_control = clip.value;
  };

  set_plane({1.0f, 0.0f, 0.0f, 0.0f});
  CHECK(CountTargetPixels(device) == kTargetPixels);
  set_plane({1.0f, 0.0f, 0.0f, -3.0f});
  CHECK(CountTargetPixels(device) == 0);

  device.draw_manager->override_state = [](xd3d::DrawCallState& state) {
    state.clip_plane_cull_only = false;
  };
  set_plane({1.0f, 0.0f, 0.0f, 0.0f});
  const rex::u64 cut = CountTargetPixels(device);
  CHECK(cut >= kTargetPixels / 2 - kHeight);
  CHECK(cut <= kTargetPixels / 2);
}

REX_TEST_CASE("an XD3D shader reads the NaN that the title wrote to a float constant", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetNaNConstantShader());
  kernel_xd3d::DeviceConstants* constants = device.GetConstants();
  rex::be_u64* masks = device.GetDirtyMasks();
  REQUIRE(constants);
  REQUIRE(masks);
  constexpr rex::u32 kPixelMask = 1;
  const auto count_pixels = [&](rex::u32 bits) {
    constants->pixel_floats[0][0] = std::bit_cast<rex::f32>(bits);
    masks[kPixelMask] = ~rex::u64{0};
    return CountTargetPixels(device);
  };
  CHECK(count_pixels(kConstantNaN) == kTargetPixels);
  CHECK(count_pixels(0) == 0);
  CHECK(count_pixels(kConstantNaN) == kTargetPixels);
}

REX_TEST_CASE("the title viewport and scissor clip an XD3D draw without the viewport transform",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  device.GetRegisters()->vertex_transform_control = 0;
  xd3d::StateManager& states = device.GetStateManager();
  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  CHECK(CountPixels(device, draw) == kTargetPixels);

  kernel_xd3d::Viewport viewport{};
  viewport.x = 8;
  viewport.y = 4;
  viewport.width = 20;
  viewport.height = 10;
  viewport.max_z = 1.0f;
  states.SetViewport(rex::memory::MappedPtr<const kernel_xd3d::Viewport>::FromHost(&viewport));
  CHECK(CountPixels(device, draw) == 200);

  kernel_xd3d::Rect scissor{};
  scissor.left = 0;
  scissor.top = 6;
  scissor.right = 18;
  scissor.bottom = static_cast<rex::i32>(kHeight);
  states.SetScissorRect(rex::memory::MappedPtr<const kernel_xd3d::Rect>::FromHost(&scissor));
  CHECK(CountPixels(device, draw) == 200);
  states.SetRenderState(kernel_xd3d::RenderStateType::kScissorTestEnable, 1);
  CHECK(CountPixels(device, draw) == 80);
}

REX_TEST_CASE("XD3D clears stay inside the viewport and the scissor rectangle", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::DrawManager& draws = device.GetDrawManager();
  const auto count_cleared = [&] {
    SetTitleViewport(device, 0, 0, kWidth, kHeight);
    states.SetRenderState(kernel_xd3d::RenderStateType::kScissorTestEnable, 0);
    return CountPixels(device, [&] {
      CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    });
  };
  // The draws are at depth 0 and pass where the depth was cleared to 1.
  draws.Clear(0, {}, kClearDepth, 0, 0.0, 0, 0);
  SetTitleViewport(device, 8, 4, 20, 10);
  draws.Clear(0, {}, kClearDepth, 0, 1.0, 0, 0);
  CHECK(count_cleared() == 200);

  draws.Clear(0, {}, kClearDepth, 0, 0.0, 0, 0);
  const kernel_xd3d::Rect scissor{
      .left = 0, .top = 6, .right = 18, .bottom = static_cast<rex::i32>(kHeight)};
  SetTitleViewport(device, 8, 4, 20, 10);
  states.SetScissorRect(rex::memory::MappedPtr<const kernel_xd3d::Rect>::FromHost(&scissor));
  states.SetRenderState(kernel_xd3d::RenderStateType::kScissorTestEnable, 1);
  draws.Clear(0, {}, kClearDepth, 0, 1.0, 0, 0);
  CHECK(count_cleared() == 80);

  draws.Clear(0, {}, kClearDepth, 0, 0.0, 0, 0);
  draws.Clear(0, rex::memory::MappedPtr<const kernel_xd3d::Rect>::FromHost(&scissor), kClearDepth,
              0, 1.0, 0, 0);
  CHECK(count_cleared() == 0);
}

REX_TEST_CASE("XD3D tiling clears the whole target and resets the viewport", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  xd3d::DrawManager& draws = device.GetDrawManager();
  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  draws.Clear(0, {}, kClearDepth, 0, 0.0, 0, 0);

  SetTitleViewport(device, 8, 4, 20, 10);
  draws.BeginTiling(0, 1, {}, {}, 1.0, 0);
  CHECK(CountPixels(device, draw) == kTargetPixels);

  SetTitleViewport(device, 8, 4, 20, 10);
  draws.EndTiling(0, {}, 0, {}, 1.0, 0, 0);
  CHECK(CountPixels(device, draw) == kTargetPixels);

  constexpr rex::u32 kSkipClear = 1;
  draws.BeginTiling(kSkipClear, 1, {}, {}, 0.0, 0);
  CHECK(CountPixels(device, draw) == kTargetPixels);
}

REX_TEST_CASE("the clear of an XD3D resolve covers the resolved rectangle", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  constexpr rex::u32 kDepthSource = 0x4;
  constexpr rex::u32 kClearResolvedDepth = 0x200;
  const auto count_cleared = [&](const kernel_xd3d::Rect* source, rex::u32 texture,
                                 rex::u32 level) {
    device.GetDrawManager().Clear(0, {}, kClearDepth, 0, 0.0, 0, 0);
    device.GetTextureManager().Resolve(
        kDepthSource | kClearResolvedDepth,
        rex::memory::MappedPtr<const kernel_xd3d::Rect>::FromHost(source), texture, {}, level, 0,
        {}, 1.0, 0, 0);
    return CountPixels(device, [&] {
      CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    });
  };

  // The right and the bottom edge round up to a multiple of 8.
  const kernel_xd3d::Rect source{.left = 8, .top = 4, .right = 28, .bottom = 14};
  CHECK(count_cleared(&source, 0, 0) == rex::u64{24} * 12);
  CHECK(count_cleared(nullptr, 0, 0) == kTargetPixels);

  constexpr rex::u32 kTextureType = 3;
  const rex::u32 texture = device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, 2, 0,
                                                                    kDepthFormat, 0, kTextureType);
  REQUIRE(texture != 0);
  CHECK(count_cleared(nullptr, texture, 0) == kTargetPixels);
  CHECK(count_cleared(nullptr, texture, 1) == kTargetPixels / 4);
}

REX_TEST_CASE("an occlusion query counts each sample of an XD3D surface", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kFourSamples = 2;
  const rex::u32 surface = CreateSurfaceOf(device, kWidth, kHeight, kFourSamples);
  device.GetStateManager().SetRenderTarget(0, surface);
  CHECK(CountTargetPixels(device) == rex::u64{4} * kTargetPixels);
}

REX_TEST_CASE("an XD3D draw covers the samples of the multisample mask", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kFourSamples = 2;
  const rex::u32 surface = CreateSurfaceOf(device, kWidth, kHeight, kFourSamples);
  device.GetStateManager().SetRenderTarget(0, surface);
  const auto count_samples = [&](rex::u32 mask) {
    device.GetRegisters()->multisample_mask = mask;
    return CountTargetPixels(device);
  };
  CHECK(count_samples(0xFFFF) == rex::u64{4} * kTargetPixels);
  CHECK(count_samples(0x1111) == kTargetPixels);
  CHECK(count_samples(0x5555) == rex::u64{2} * kTargetPixels);
}

REX_TEST_CASE("an XD3D resolve reads the samples that its flags select", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  rex::xenos::reg::PA_SU_VTX_CNTL control{};
  control.pix_center = rex::xenos::PixelCenter::kOGLHalf;
  device.GetRegisters()->vertex_control = control.value;
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kFourSamples = 2;
  const rex::u32 surface = CreateSurfaceOf(device, kWidth, kHeight, kFourSamples);
  REQUIRE(GetInfo(device, surface).sample_count == 4);
  states.SetRenderTarget(0, surface);
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF000000, 1.0, 0, 0);
  rex::xenos::reg::RB_BLENDCONTROL blend{};
  blend.color_srcblend = rex::xenos::BlendFactor::kOne;
  blend.alpha_srcblend = rex::xenos::BlendFactor::kOne;
  device.GetRegisters()->blend_control0 = blend.value;
  // The left half of the first column, which holds two samples of each pixel.
  constexpr rex::f32 kRight = -1.0f + 2.0f * 0.5f / static_cast<rex::f32>(kWidth);
  CHECK(DrawPositions(
      device, rex::xenos::PrimitiveType::kTriangleStrip,
      std::to_array<rex::f32>({-2.0f, 2.0f, kRight, 2.0f, -2.0f, -2.0f, kRight, -2.0f})));

  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const auto count_white_pixels = [&](rex::u32 fragments) {
    const rex::u32 texture = CreateColorTexture(device);
    states.SetRenderTarget(0, surface);
    device.GetTextureManager().Resolve(fragments << 4, {}, texture, {}, 0, 0, {}, 1.0, 0, 0);
    states.SetRenderTarget(0, target);
    states.SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  CHECK(count_white_pixels(1) == kTargetPixels);
  CHECK(count_white_pixels(2) == kTargetPixels);
  CHECK(count_white_pixels(3) == 0);
  CHECK(count_white_pixels(4) == 0);
  CHECK(count_white_pixels(5) == kTargetPixels);
  CHECK(count_white_pixels(6) == 0);
}

REX_TEST_CASE("an XD3D resolve averages the depth samples that its flags select", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  rex::xenos::reg::PA_SU_VTX_CNTL vertex_control{};
  vertex_control.pix_center = rex::xenos::PixelCenter::kOGLHalf;
  registers->vertex_control = vertex_control.value;
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kFourSamples = 2;
  constexpr rex::u32 kDepthSource = 0x4;
  const rex::u32 color = CreateSurfaceOf(device, kWidth, kHeight, kFourSamples);

  // Two samples of each pixel of the first column have the depth 0.25 and the others have 1.
  constexpr rex::f32 kRight = -1.0f + 2.0f * 0.5f / static_cast<rex::f32>(kWidth);
  const auto count_far_pixels = [&](rex::xenos::TextureFormat format, rex::u32 fragments) {
    const rex::u32 title_format = static_cast<rex::u32>(format);
    const rex::u32 depth =
        device.GetTextureManager().CreateSurface(kWidth, kHeight, title_format, kFourSamples, 0);
    REQUIRE(depth != 0);
    constexpr rex::u32 kTextureType = 3;
    const rex::u32 texture = device.GetTextureManager().CreateTexture(
        kWidth, kHeight, 1, 1, 0, title_format, 0, kTextureType);
    REQUIRE(texture != 0);
    states.SetRenderTarget(0, color);
    states.SetDepthStencilSurface(depth);
    SetHostPixelShader(device, GetDrawShaders().GetPixelShader());
    device.GetDrawManager().Clear(0, {}, kClearDepth, 0, 1.0, 0, 0);
    kernel_xd3d::Viewport viewport{};
    viewport.width = kWidth;
    viewport.height = kHeight;
    viewport.min_z = 0.25f;
    viewport.max_z = 1.0f;
    states.SetViewport(rex::memory::MappedPtr<const kernel_xd3d::Viewport>::FromHost(&viewport));
    rex::xenos::reg::RB_DEPTHCONTROL control{};
    control.z_enable = 1;
    control.z_write_enable = 1;
    control.zfunc = rex::xenos::CompareFunction::kAlways;
    registers->depth_control = control.value;
    CHECK(DrawPositions(
        device, rex::xenos::PrimitiveType::kTriangleStrip,
        std::to_array<rex::f32>({-2.0f, 2.0f, kRight, 2.0f, -2.0f, -2.0f, kRight, -2.0f})));
    device.GetTextureManager().Resolve(kDepthSource | (fragments << 4), {}, texture, {}, 0, 0, {},
                                       1.0, 0, 0);
    registers->depth_control = 0;
    states.SetDepthStencilSurface(0);
    states.SetRenderTarget(0, target);
    SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
    states.SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  using Format = rex::xenos::TextureFormat;
  CHECK(count_far_pixels(Format::k_24_8, 1) == 0);
  CHECK(count_far_pixels(Format::k_24_8, 3) == kTargetPixels);
  CHECK(count_far_pixels(Format::k_24_8, 5) == 0);
  CHECK(count_far_pixels(Format::k_24_8, 0) == kTargetPixels);
  // The average of the codes of 0.25 and 1 is the code of 0.5.
  CHECK(count_far_pixels(Format::k_24_8_FLOAT, 3) == kTargetPixels);
  CHECK(count_far_pixels(Format::k_24_8_FLOAT, 0) == 0);
}

REX_TEST_CASE("an XD3D resolve of a depth surface gives a color texture its bits", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kDepthSource = 0x4;
  constexpr rex::u32 kClearStencil = 0x20;
  constexpr rex::u32 kFourSamples = 2;
  // The first component is the low byte, which holds the stencil.
  constexpr rex::u32 kStencilInBlueSwizzle = 0x608u << 18;
  constexpr rex::u32 kReversedColorSwizzle = 0x60Au << 18;
  constexpr rex::u32 kHighDepthInBlueSwizzle = 0x6C8u << 18;
  for (const rex::u32 multisample : {0u, kFourSamples}) {
    CAPTURE(multisample);
    const rex::u32 color = CreateSurfaceOf(device, kWidth, kHeight, multisample);
    const rex::u32 surface =
        device.GetTextureManager().CreateSurface(kWidth, kHeight, kDepthFormat, multisample, 0);
    REQUIRE(surface != 0);
    const auto count_pixels = [&](rex::u32 swizzle, rex::f64 depth, rex::u32 stencil) {
      constexpr rex::u32 kTextureType = 3;
      const rex::u32 texture = device.GetTextureManager().CreateTexture(
          kWidth, kHeight, 1, 1, 0, kFormat | swizzle, 0, kTextureType);
      REQUIRE(texture != 0);
      states.SetRenderTarget(0, color);
      states.SetDepthStencilSurface(surface);
      device.GetDrawManager().Clear(0, {}, kClearDepth | kClearStencil, 0, depth, stencil, 0);
      device.GetTextureManager().Resolve(kDepthSource, {}, texture, {}, 0, 0, {}, 1.0, 0, 0);
      states.SetDepthStencilSurface(0);
      states.SetRenderTarget(0, target);
      states.SetTexture(0, texture, 0);
      return CountTargetPixels(device);
    };
    CHECK(count_pixels(kStencilInBlueSwizzle, 0.0, 0xFF) == kTargetPixels);
    CHECK(count_pixels(kStencilInBlueSwizzle, 1.0, 0) == 0);
    CHECK(count_pixels(kReversedColorSwizzle, 0.0, 0xFF) == kTargetPixels);
    CHECK(count_pixels(kReversedColorSwizzle, 1.0, 0) == 0);
    CHECK(count_pixels(kHighDepthInBlueSwizzle, 0.75, 0) == kTargetPixels);
    CHECK(count_pixels(kHighDepthInBlueSwizzle, 0.25, 0xFF) == 0);
    // The third component is the middle byte of the depth.
    CHECK(count_pixels(kColorSwizzle, 0xF000 / 16777215.0, 0) == kTargetPixels);
    CHECK(count_pixels(kColorSwizzle, 0.25, 0) == 0);
  }
}

REX_TEST_CASE("an XD3D resolve writes one slice of a volume texture", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kVolumeTextureType = 17;
  constexpr rex::u32 kFourSamples = 2;
  for (const rex::u32 multisample : {0u, kFourSamples}) {
    CAPTURE(multisample);
    const rex::u32 surface = CreateSurfaceOf(device, kWidth, kHeight, multisample);
    const rex::u32 volume = device.GetTextureManager().CreateTexture(
        kWidth, kHeight, 4, 1, 0, kFormat, 0, kVolumeTextureType);
    REQUIRE(volume != 0);
    // A 2D fetch of the volume reads its first slice.
    const auto count_after_resolve = [&](rex::u32 color, rex::u32 slice) {
      states.SetRenderTarget(0, surface);
      device.GetDrawManager().Clear(0, {}, kClearTarget, color, 1.0, 0, 0);
      device.GetTextureManager().Resolve(0, {}, volume, {}, 0, slice, {}, 1.0, 0, 0);
      states.SetRenderTarget(0, target);
      states.SetTexture(0, volume, 0);
      return CountTargetPixels(device);
    };
    CHECK(count_after_resolve(0xFFFFFFFF, 1) == 0);
    CHECK(count_after_resolve(0xFFFFFFFF, 0) == kTargetPixels);
    CHECK(count_after_resolve(0xFF000000, 3) == kTargetPixels);
    CHECK(count_after_resolve(0xFF000000, 0) == 0);
  }
}

REX_TEST_CASE("an XD3D resolve of a target with two alpha bits rounds the alpha", "[gpu]") {
  using rex::xenos::TextureFormat;
  auto used = std::make_unique<xd3d::RenderDevice>();
  TextureFormat format = TextureFormat::k_16_16_16_16_FLOAT;
  bool rounds = true;
  SECTION("a texture with the default format") {}
  SECTION("a float texture that the project selected") {
    used = std::make_unique<FloatRenderDevice>();
    format = TextureFormat::k_8_8_8_8;
    rounds = false;
  }
  SECTION("a float texture of the title in a renderer that selects this format") {
    used = std::make_unique<FloatRenderDevice>();
  }
  xd3d::RenderDevice& device = *used;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 surface = device.GetTextureManager().CreateSurface(
      kWidth, kHeight, static_cast<rex::u32>(rex::xenos::TextureFormat::k_2_10_10_10_FLOAT_EDRAM),
      0, 0);
  REQUIRE(surface != 0);
  constexpr rex::u32 kTextureType = 3;
  constexpr rex::u32 kAlphaInBlueSwizzle = 0x6C8u << 18;
  const rex::u32 texture = device.GetTextureManager().CreateTexture(
      kWidth, kHeight, 1, 1, 0, static_cast<rex::u32>(format) | kAlphaInBlueSwizzle, 0,
      kTextureType);
  REQUIRE(texture != 0);
  const auto count_pixels = [&](rex::u32 color) {
    states.SetRenderTarget(0, surface);
    device.GetDrawManager().Clear(0, {}, kClearTarget, color, 1.0, 0, 0);
    constexpr rex::u32 kDoubledColor = 1u << 26;
    device.GetTextureManager().Resolve(kDoubledColor, {}, texture, {}, 0, 0, {}, 1.0, 0, 0);
    states.SetRenderTarget(0, target);
    states.SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  // An alpha of 0.2 becomes 1 / 3, which the resolve doubles.
  CHECK(count_pixels(0x33000000) == (rounds ? kTargetPixels : 0));
  CHECK(count_pixels(0x26000000) == 0);
}

REX_TEST_CASE("the pixel center of the title selects the half pixel shift of an XD3D draw",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  // The right edge is a quarter pixel after the first eight columns.
  constexpr rex::f32 kRight = -1.0f + 2.0f * 8.25f / static_cast<rex::f32>(kWidth);
  const std::array<rex::f32, 8> columns{-2.0f, 2.0f, kRight, 2.0f, -2.0f, -2.0f, kRight, -2.0f};
  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, columns));
  };
  CHECK(CountPixels(device, draw) == rex::u64{9} * kHeight);

  rex::xenos::reg::PA_SU_VTX_CNTL control{};
  control.pix_center = rex::xenos::PixelCenter::kOGLHalf;
  device.GetRegisters()->vertex_control = control.value;
  CHECK(CountPixels(device, draw) == rex::u64{8} * kHeight);
}

REX_TEST_CASE("an XD3D draw without clipping clamps its depth", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  CHECK_FALSE(device.GetStateManager().GetDrawState().depth_clamp);

  rex::xenos::reg::PA_CL_CLIP_CNTL clip{};
  clip.clip_disable = 1;
  device.GetRegisters()->clip_control = clip.value;
  CHECK(device.GetStateManager().GetDrawState().depth_clamp);
  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  CHECK(CountPixels(device, draw) == kTargetPixels);
}

REX_TEST_CASE("XD3D draws that differ in unused state share a pipeline", "[gpu]") {
  using rex::xenos::BlendFactor;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.poly_offset_front_enable = 1;
  registers->mode_control = mode.value;
  const auto draw_with_offsets = [&] {
    for (const rex::f32 offset : {0.0f, 0.25f}) {
      registers->polygon_offset_front_offset = offset;
      CountTargetPixels(device);
    }
  };
  const auto draw_with_factors = [&] {
    for (const BlendFactor factor : {BlendFactor::kZero, BlendFactor::kOneMinusSrcAlpha}) {
      rex::xenos::reg::RB_BLENDCONTROL control{};
      control.color_srcblend = BlendFactor::kSrcAlpha;
      control.color_destblend = factor;
      registers->blend_control0 = control.value;
      CountTargetPixels(device);
    }
  };
  rex::u32 expected = 0;
  SECTION("the depth bias without the depth test") {
    registers->depth_control = 0;
    draw_with_offsets();
    expected = 1;
  }
  SECTION("the depth bias with the depth test") {
    draw_with_offsets();
    expected = 2;
  }
  SECTION("the blend factors without a color write") {
    registers->color_mask = 0;
    draw_with_factors();
    expected = 1;
  }
  SECTION("the blend factors with a color write") {
    draw_with_factors();
    expected = 2;
  }
  renderer.Detach();
  CHECK(CountListedPipelines() == expected);
}

REX_TEST_CASE("an XD3D draw without an output adds no pipeline", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  device.GetStateManager().SetVertexShader(
      CreateTitleShader(device, GetTitleShaderContainer(true), true));
  device.GetStateManager().SetPixelShader(
      CreateTitleShader(device, GetTitleShaderContainer(false), false));
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  const auto draw = [&device] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  registers->depth_control = 0;
  draw();
  registers->color_mask = 0;
  rex::u32 expected = 2;
  SECTION("no write") {
    draw();
    expected = 1;
  }
  SECTION("an occlusion query") {
    CHECK(CountPixels(device, draw) == kTargetPixels);
  }
  SECTION("a depth write") {
    rex::xenos::reg::RB_DEPTHCONTROL control{};
    control.z_enable = 1;
    control.z_write_enable = 1;
    control.zfunc = rex::xenos::CompareFunction::kAlways;
    registers->depth_control = control.value;
    draw();
  }
  SECTION("a stencil write") {
    rex::xenos::reg::RB_DEPTHCONTROL control{};
    control.stencil_enable = 1;
    control.stencilfunc = rex::xenos::CompareFunction::kAlways;
    control.stencilzpass = rex::xenos::StencilOp::kReplace;
    registers->depth_control = control.value;
    rex::xenos::reg::RB_STENCILREFMASK masks{};
    masks.stencilref = 1;
    masks.stencilmask = 0xFF;
    masks.stencilwritemask = 0xFF;
    registers->stencil_ref_mask = masks.value;
    draw();
  }
  SECTION("a pixel shader of the project") {
    SetHostPixelShader(device, GetDrawShaders().GetPixelShader());
    draw();
  }
  renderer.Detach();
  CHECK(CountListedPipelines() == expected);
}

REX_TEST_CASE("an XD3D blend over a target with two alpha bits keeps the larger alpha", "[gpu]") {
  using rex::xenos::BlendFactor;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  rex::xenos::reg::RB_BLENDCONTROL control{};
  control.color_srcblend = BlendFactor::kSrcAlpha;
  control.color_destblend = BlendFactor::kOneMinusSrcAlpha;
  control.alpha_srcblend = BlendFactor::kSrcAlpha;
  control.alpha_destblend = BlendFactor::kOneMinusSrcAlpha;
  device.GetRegisters()->blend_control0 = control.value;
  xd3d::StateManager& states = device.GetStateManager();
  CHECK(states.GetDrawState().blend[0].op_alpha == rex::xenos::BlendOp::kAdd);

  const rex::u32 surface = device.GetTextureManager().CreateSurface(
      kWidth, kHeight, static_cast<rex::u32>(rex::xenos::TextureFormat::k_2_10_10_10_FLOAT_EDRAM),
      0, 0);
  REQUIRE(surface != 0);
  states.SetRenderTarget(0, surface);
  const xd3d::BlendState blend = states.GetDrawState().blend[0];
  CHECK(blend.op_alpha == rex::xenos::BlendOp::kMax);
  CHECK(blend.source_alpha == BlendFactor::kOne);
  CHECK(blend.destination_alpha == BlendFactor::kOne);
  CHECK(blend.op == rex::xenos::BlendOp::kAdd);
  CHECK(blend.source == BlendFactor::kSrcAlpha);
}

REX_TEST_CASE("XD3D keeps the alpha test of the title with samples that a project adds", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  registers->color_mask = 0x7;
  rex::xenos::reg::RB_BLENDCONTROL blend{};
  blend.color_srcblend = rex::xenos::BlendFactor::kOne;
  blend.alpha_srcblend = rex::xenos::BlendFactor::kOne;
  registers->blend_control0 = blend.value;
  rex::xenos::reg::RB_DEPTHCONTROL depth{};
  depth.z_enable = 1;
  depth.z_write_enable = 1;
  depth.zfunc = rex::xenos::CompareFunction::kGreaterEqual;
  registers->depth_control = depth.value;
  rex::xenos::reg::RB_COLORCONTROL color{};
  color.alpha_test_enable = 1;
  color.alpha_func = rex::xenos::CompareFunction::kGreater;
  registers->color_control = color.value;
  xd3d::StateManager& states = device.GetStateManager();

  constexpr rex::u32 kFourSamples = 2;
  const rex::u32 title_samples = CreateSurfaceOf(device, kWidth, kHeight, kFourSamples);
  states.SetRenderTarget(0, title_samples);
  REQUIRE(GetInfo(device, title_samples).sample_count == 4);
  CHECK_FALSE(states.GetDrawState().alpha_to_coverage);

  device.texture_manager->sample_override = 4;
  const rex::u32 added_samples = CreateSurfaceOf(device, kWidth, kHeight);
  states.SetRenderTarget(0, added_samples);
  REQUIRE(GetInfo(device, added_samples).sample_count == 4);
  CHECK_FALSE(states.GetDrawState().alpha_to_coverage);
  depth.z_write_enable = 0;
  registers->depth_control = depth.value;
  CHECK(states.GetDrawState().depth_function == rex::xenos::CompareFunction::kGreaterEqual);
}

REX_TEST_CASE("the XD3D draw state does not depend on the primitive type of the last draw",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.cull_back = 1;
  device.GetRegisters()->mode_control = mode.value;
  const xd3d::StateManager& states = device.GetStateManager();
  CHECK(states.GetDrawState().cull_back);
  CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kLineList, kTargetStrip));
  CHECK(states.GetDrawState().cull_back);
}

REX_TEST_CASE("an XD3D replacement texture without a title size has the size of the title texture",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  rex::xenos::TextureFetch fetch{};
  device.draw_manager->fill_constants = [&fetch](std::span<std::byte> constants) {
    fetch = ReadTextureFetch(constants, 0);
  };
  const auto create = [&device](rex::u32 title_width, rex::u32 title_height) {
    xd3d::HostTexture* texture = device.GetTextureManager().CreateHostTexture(
        "replacement", {.width = 4 * kWidth,
                        .height = 4 * kHeight,
                        .format = xd3d::HostFormat::kRGBA8,
                        .title_width = title_width,
                        .title_height = title_height});
    REQUIRE(texture);
    return texture;
  };
  const auto draw_size = [&](xd3d::HostTexture* texture) {
    device.GetStateManager().SetHostTexture(0, texture);
    const bool drawn =
        DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip);
    CHECK(drawn);
    return xd3d::PixelSize{rex::u32{fetch.size_2d.width} + 1, rex::u32{fetch.size_2d.height} + 1};
  };
  xd3d::HostTexture* replacement = create(0, 0);

  xd3d::PixelSize size = draw_size(replacement);
  CHECK(size == xd3d::PixelSize{4 * kWidth, 4 * kHeight});
  device.GetStateManager().SetTexture(0, CreateColorTexture(device), 0);
  size = draw_size(replacement);
  CHECK(size == xd3d::PixelSize{kWidth, kHeight});
  size = draw_size(create(2 * kWidth, 2 * kHeight));
  CHECK(size == xd3d::PixelSize{2 * kWidth, 2 * kHeight});
}

REX_TEST_CASE("a title texture that the project selects keeps its signs in the fetch constant",
              "[gpu]") {
  using rex::xenos::TextureSign;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  rex::xenos::TextureFetch fetch{};
  device.draw_manager->fill_constants = [&fetch](std::span<std::byte> constants) {
    fetch = ReadTextureFetch(constants, 0);
  };
  const TitleTexture selected = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  ChangeHeader(selected, [](rex::xenos::TextureFetch& header) {
    header.sign_x = TextureSign::kGamma;
    header.sign_y = TextureSign::kGamma;
    header.sign_z = TextureSign::kGamma;
  });
  xd3d::HostTexture* host = device.GetTextureManager().GetHostTexture(selected.address);
  REQUIRE(host);
  device.GetStateManager().SetTexture(0, CreateColorTexture(device), 0);
  device.GetStateManager().SetHostTexture(0, host);
  const bool drawn = DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip);
  CHECK(drawn);
  const TextureSign sign_x = fetch.sign_x;
  const TextureSign sign_w = fetch.sign_w;
  CHECK(sign_x == TextureSign::kGamma);
  CHECK(sign_w == TextureSign::kUnsigned);
}

REX_TEST_CASE("an XD3D texture stage samples its last texture after a null texture", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  CHECK_FALSE(states.GetHostTexture(3));
  states.SetTexture(3, CreateColorTexture(device), 0);
  xd3d::HostTexture* texture = states.GetHostTexture(3);
  REQUIRE(texture);
  const rex::u32 fetch = device.GetConstants()->texture_fetch[3][0];

  states.SetTexture(3, 0, 0);
  CHECK(states.GetTexture(3) == 0);
  CHECK(states.GetHostTexture(3) == texture);
  CHECK(device.GetConstants()->texture_fetch[3][0] == fetch);
}

REX_TEST_CASE("an anisotropic XD3D texture has a host sampler with each mip filter", "[gpu]") {
  using rex::xenos::AnisoFilter;
  using rex::xenos::TextureFilter;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SamplerReader samplers(device);
  SetRuntimeSetting("gpu.anisotropy", "0");
  for (const TextureFilter mip : kMipFilters) {
    INFO(static_cast<rex::u32>(mip));
    const auto isotropic =
        samplers.Draw(TextureFilter::kLinear, TextureFilter::kLinear, mip, AnisoFilter::kDisabled);
    const auto anisotropic =
        samplers.Draw(TextureFilter::kLinear, TextureFilter::kLinear, mip, AnisoFilter::kMax41);
    CHECK(isotropic.max_anisotropy == 1);
    CHECK(anisotropic.max_anisotropy == 4);
    CHECK(isotropic.index != 0);
    CHECK(anisotropic.index != 0);
    CHECK(anisotropic.index != isotropic.index);
  }
}

REX_TEST_CASE("the anisotropy setting applies to each XD3D texture with linear filters", "[gpu]") {
  using rex::xenos::AnisoFilter;
  using rex::xenos::TextureFilter;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SamplerReader samplers(device);
  for (const TextureFilter mip : kMipFilters) {
    INFO(static_cast<rex::u32>(mip));
    for (const AnisoFilter title : {AnisoFilter::kDisabled, AnisoFilter::kMax161}) {
      const auto draw = [&](TextureFilter mag, TextureFilter min) {
        return samplers.Draw(mag, min, mip, title);
      };
      SetRuntimeSetting("gpu.anisotropy", "1");
      const auto off = draw(TextureFilter::kLinear, TextureFilter::kLinear);
      CHECK(off.max_anisotropy == 1);
      SetRuntimeSetting("gpu.anisotropy", "2");
      CHECK(draw(TextureFilter::kLinear, TextureFilter::kLinear).max_anisotropy == 2);
      SetRuntimeSetting("gpu.anisotropy", "16");
      CHECK(draw(TextureFilter::kLinear, TextureFilter::kLinear).max_anisotropy == 16);
      SetRuntimeSetting("gpu.anisotropy", "4");
      const auto on = draw(TextureFilter::kLinear, TextureFilter::kLinear);
      CHECK(on.max_anisotropy == 4);
      CHECK(on.index != 0);
      CHECK(on.index != off.index);
      CHECK(draw(TextureFilter::kPoint, TextureFilter::kLinear).max_anisotropy == 1);
      CHECK(draw(TextureFilter::kLinear, TextureFilter::kPoint).max_anisotropy == 1);
    }
  }
}

REX_TEST_CASE("each XD3D sampler state keeps its own host sampler", "[gpu]") {
  using rex::xenos::AnisoFilter;
  using rex::xenos::TextureFilter;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SamplerReader samplers(device);
  // More states than the renderer keeps for a lookup without the key of the host sampler.
  constexpr rex::i32 kStates = 200;
  const auto draw = [&](rex::i32 state) {
    auto& words = device.GetConstants()->texture_fetch[SamplerReader::kSlot];
    rex::xenos::TextureFetch fetch{};
    fetch.dword_4 = words[4];
    fetch.lod_bias = state - kStates / 2;
    words[4] = fetch.dword_4;
    return samplers
        .Draw(TextureFilter::kLinear, TextureFilter::kLinear, TextureFilter::kPoint,
              AnisoFilter::kDisabled)
        .index;
  };
  std::vector<rex::u32> indices;
  indices.reserve(static_cast<size_t>(kStates));
  for (rex::i32 state = 0; state < kStates; ++state) {
    indices.push_back(draw(state));
  }
  for (rex::i32 state = 0; state < kStates; ++state) {
    INFO(state);
    CHECK(draw(state) == indices[static_cast<size_t>(state)]);
  }
  std::ranges::sort(indices);
  CHECK(indices.front() != 0);
  CHECK(std::ranges::adjacent_find(indices) == indices.end());
}

REX_TEST_CASE("an XD3D sampler override applies to a slot whose shader reads the fetch constant",
              "[gpu]") {
  using rex::xenos::ClampMode;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  library.image.shader_cache = &GetFetchConstantCache;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  device.GetStateManager().SetPixelShader(
      CreateTitleShader(device, GetTitleShaderContainer(false), false));
  device.GetStateManager().SetTexture(0, CreateColorTexture(device), 0);
  auto& words = device.GetConstants()->texture_fetch[0];
  rex::xenos::TextureFetch title{};
  title.dword_0 = words[0];
  title.dword_4 = words[4];
  title.clamp_x = ClampMode::kClampToHalfway;
  title.clamp_y = ClampMode::kClampToEdge;
  title.lod_bias = -32;
  words[0] = title.dword_0;
  words[4] = title.dword_4;

  int calls = 0;
  xd3d::SamplerState sampler{};
  device.draw_manager->override_sampler = [&](rex::u32, xd3d::SamplerState& changed) {
    ++calls;
    sampler = changed;
    changed.clamp_x = ClampMode::kRepeat;
    changed.clamp_y = ClampMode::kRepeat;
    changed.lod_bias = 1.5f;
  };
  rex::xenos::TextureFetch fetch{};
  device.draw_manager->fill_constants = [&fetch](std::span<std::byte> constants) {
    fetch = ReadTextureFetch(constants, 0);
  };
  for (int i = 0; i < 2; ++i) {
    const bool drawn =
        DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip);
    CHECK(drawn);
    const ClampMode clamp_x = fetch.clamp_x;
    const ClampMode clamp_y = fetch.clamp_y;
    const rex::i32 lod_bias = fetch.lod_bias;
    CHECK(clamp_x == ClampMode::kRepeat);
    CHECK(clamp_y == ClampMode::kClampToEdge);
    CHECK(lod_bias == 48);
  }
  CHECK(calls == 1);
  CHECK(sampler.clamp_x == ClampMode::kClampToHalfway);
  CHECK(sampler.lod_bias == -1.0f);
}

REX_TEST_CASE("an XD3D indexed draw adds the base vertex to its indices", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);

  xd3d::BufferManager& buffers = device.GetBufferManager();
  constexpr rex::u32 kIndex16 = 1;
  const rex::u32 vertices = buffers.CreateVertexBuffer(16 * sizeof(rex::be_f32), 0, 0);
  const rex::u32 indices = buffers.CreateIndexBuffer(4 * sizeof(rex::be_u16), 0, kIndex16, 0);
  REQUIRE(vertices != 0);
  REQUIRE(indices != 0);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* positions =
      view.TranslateVirtual<rex::be_f32*>(buffers.LockVertexBuffer(vertices, 0, 0, 0));
  std::ranges::fill(std::span(positions, 8), rex::be_f32(0.0f));
  std::ranges::copy(kTargetStrip, positions + 8);
  buffers.UnlockVertexBuffer(vertices);
  const std::array<rex::be_u16, 4> order{0, 1, 2, 3};
  std::ranges::copy(order,
                    view.TranslateVirtual<rex::be_u16*>(buffers.LockIndexBuffer(indices, 0, 0, 0)));
  buffers.UnlockIndexBuffer(indices);
  device.GetStateManager().SetStreamSource(0, vertices, 0, 2 * sizeof(rex::be_f32), 0);
  device.GetStateManager().SetIndices(indices);

  const rex::u64 covered = CountPixels(device, [&] {
    device.GetDrawManager().DrawIndexedVertices(
        static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), 4, 0, 4);
  });
  CHECK(covered == kTargetPixels);
}

REX_TEST_CASE("an XD3D index buffer is read in the byte order of its format", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);

  // The word swap of this format exchanges the two indices of each word.
  constexpr rex::u32 kIndex16In32 = 2;
  device.GetStateManager().SetIndices(
      CreateIndices(device, kIndex16In32, std::array<rex::be_u16, 6>{1, 0, 1, 2, 2, 3}));
  CHECK(CountPixels(device, [&] {
          device.GetDrawManager().DrawIndexedVertices(
              static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleList), 0, 0, 6);
        }) == kTargetPixels);

  device.GetStateManager().SetIndices(
      CreateIndices(device, kIndex16In32, std::array<rex::be_u16, 6>{0, 0, 3, 1, 0, 2}));
  CHECK(CountPixels(device, [&] {
          device.GetDrawManager().DrawIndexedVertices(
              static_cast<rex::u32>(rex::xenos::PrimitiveType::kQuadList), 0, 1, 4);
        }) == kTargetPixels);
}

REX_TEST_CASE("an XD3D draw ignores the high byte of a 32 bit index", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);

  constexpr rex::u32 kIndex32 = 6;
  device.GetStateManager().SetIndices(CreateIndices(
      device, kIndex32,
      std::array<rex::be_u32, 6>{0x01000000, 0x80000001, 2, 0xFF000001, 0x01000003, 0x02000002}));
  CHECK(CountPixels(device, [&] {
          device.GetDrawManager().DrawIndexedVertices(
              static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleList), 0, 0, 6);
        }) == kTargetPixels);
}

REX_TEST_CASE("an XD3D strip ends at index 0xFFFF only with primitive reset enabled", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);

  constexpr rex::u32 kVertexCount = 0x10000;
  constexpr rex::u32 kStride = 2 * sizeof(rex::be_f32);
  xd3d::BufferManager& buffers = device.GetBufferManager();
  const rex::u32 vertices = buffers.CreateVertexBuffer(kVertexCount * kStride, 0, 0);
  REQUIRE(vertices != 0);
  auto* positions = device.GetMemory().GetView().TranslateVirtual<rex::be_f32*>(
      buffers.LockVertexBuffer(vertices, 0, 0, 0));
  std::ranges::fill(std::span(positions, size_t{kVertexCount} * 2), rex::be_f32(0.0f));
  std::ranges::copy(kTargetStrip, positions);
  buffers.UnlockVertexBuffer(vertices);
  device.GetStateManager().SetStreamSource(0, vertices, 0, kStride, 0);
  constexpr rex::u32 kIndex16 = 1;
  device.GetStateManager().SetIndices(
      CreateIndices(device, kIndex16, std::array<rex::be_u16, 5>{0, 1, 0xFFFF, 2, 3}));

  const auto draw = [&] {
    device.GetDrawManager().DrawIndexedVertices(
        static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), 0, 0, 5);
  };
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  device.GetRegisters()->mode_control = mode.value;
  device.GetRegisters()->primitive_reset_index = 0xFFFF;
  CHECK(CountPixels(device, draw) != 0);
  mode.multi_prim_ib_ena = 1;
  device.GetRegisters()->mode_control = mode.value;
  CHECK(CountPixels(device, draw) == 0);
}

REX_TEST_CASE("an XD3D draw reads the indices past the size of its index buffer", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);

  constexpr rex::u32 kIndexBufferType = 2;
  constexpr rex::u32 kIndex16 = 1u << 29;
  constexpr rex::u32 kIndex16In32 = 2u << 29;
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const rex::u32 data = *address + 0x100;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel_xd3d::BufferHeader*>(*address);
  header->address = data;
  device.GetStateManager().SetIndices(*address);

  const auto check_sizes = [&](rex::u32 format, const std::array<rex::be_u16, 8>& indices) {
    header->resource.common = kIndexBufferType | format;
    std::ranges::copy(indices, view.TranslateVirtual<rex::be_u16*>(data));
    for (const rex::u32 size : {0u, 8u, 14u}) {
      CAPTURE(format, size);
      header->size = size;
      CHECK(CountPixels(device, [&] {
              device.GetDrawManager().DrawIndexedVertices(
                  static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleList), 0, 1, 6);
            }) == kTargetPixels);
    }
  };
  check_sizes(kIndex16, {0, 0, 1, 2, 1, 3, 2, 0});
  check_sizes(kIndex16In32, {0, 0, 2, 1, 3, 1, 0, 2});
}

REX_TEST_CASE("XD3D draws read each index buffer of a memory block", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const std::array<rex::u32, 4> headers{*address, *address + 0x20, *address + 0x40,
                                        *address + 0x60};
  const rex::u32 data = *address + 0x100;
  REQUIRE(device.GetBufferManager().TrackPhysicalMemory(data, 0x800));

  SECTION("at several offsets") {
    WriteTitleIndices(device, headers[0], data, kTitleIndex16,
                      std::array<rex::be_u16, 6>{0, 1, 2, 2, 1, 3});
    WriteTitleIndices(device, headers[1], data + 0x20, kTitleIndex16, std::array<rex::be_u16, 6>{});
    WriteTitleIndices(device, headers[2], data + 0x44, kTitleIndex16,
                      std::array<rex::be_u16, 6>{0, 1, 2, 2, 1, 3});
    WriteTitleIndices(device, headers[3], data + 0x60, kTitleIndex32,
                      std::array<rex::be_u32, 6>{0, 1, 2, 2, 1, 3});
    const rex::u64 pixels = CountPixels(device, [&] {
      for (const rex::u32 header : headers) {
        DrawIndexedTriangles(device, header, 6);
      }
    });
    CHECK(pixels == 3 * kTargetPixels);
  }
  SECTION("at one address with two byte orders") {
    // The second byte order exchanges the indices of each pair, and the triangle has no area.
    const std::array<rex::be_u16, 4> indices{0, 1, 2, 1};
    WriteTitleIndices(device, headers[0], data, kTitleIndex16, indices);
    WriteTitleIndices(device, headers[1], data, kTitleIndex16In32, indices);
    const auto count_pixels = [&](std::initializer_list<rex::u32> drawn) {
      return CountPixels(device, [&] {
        for (const rex::u32 header : drawn) {
          DrawIndexedTriangles(device, header, 3);
        }
      });
    };
    const rex::u64 triangle = count_pixels({headers[0]});
    CHECK(triangle != 0);
    for (int frame = 0; frame < 3; ++frame) {
      CAPTURE(frame);
      rex::u64 pixels = count_pixels({headers[1]});
      CHECK(pixels == 0);
      pixels = count_pixels({headers[0], headers[1], headers[0]});
      CHECK(pixels == 2 * triangle);
    }
  }
}

REX_TEST_CASE("an XD3D rectangle list covers the whole rectangle", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const std::array<rex::f32, 6> corners{-2.0f, 2.0f, 2.0f, 2.0f, -2.0f, -2.0f};

  const rex::u64 covered = CountPixels(device, [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kRectangleList, corners));
  });
  CHECK(covered == kTargetPixels);
}

REX_TEST_CASE("the far plane clips an XD3D triangle and no rectangle", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const rex::u32 vertex = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kVertex, GetDrawShaders().GetFarVertexShader());
  REQUIRE(vertex != 0);
  device.GetStateManager().SetVertexShader(vertex);
  const std::array<rex::f32, 6> corners{-2.0f, 2.0f, 2.0f, 2.0f, -2.0f, -2.0f};

  const rex::u64 triangle = CountPixels(device, [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleList, corners));
  });
  CHECK(triangle == 0);
  const rex::u64 rectangle = CountPixels(device, [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kRectangleList, corners));
  });
  CHECK(rectangle == kTargetPixels);
}

REX_TEST_CASE("XD3D render targets keep their contents when their scale changes", "[gpu]") {
  ScalingRenderDevice device;
  device.texture_manager->scale = 1.0f;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 color = states.GetRenderTarget(0);
  const rex::u32 depth =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
  REQUIRE(depth != 0);
  states.SetDepthStencilSurface(depth);
  rex::xenos::reg::RB_DEPTHCONTROL control{};
  control.z_enable = 1;
  control.zfunc = rex::xenos::CompareFunction::kLess;
  device.GetRegisters()->depth_control = control.value;
  device.GetDrawManager().Clear(0, {}, kClearDepth, 0, 0.0, 0, 0);

  device.texture_manager->scale = 2.0f;
  device.GetTextureManager().RecreateRenderTargets();
  CHECK(GetInfo(device, color).width == kWidth);
  Swap(device);
  CHECK(GetInfo(device, color).width == 2 * kWidth);
  CHECK(GetInfo(device, color).has_content);
  CHECK(GetInfo(device, depth).width == 2 * kWidth);
  CHECK(GetInfo(device, depth).has_content);

  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  // The draw is at depth 0, which is not less than the cleared depth.
  CHECK(CountPixels(device, draw) == 0);
  device.GetDrawManager().Clear(0, {}, kClearDepth, 0, 1.0, 0, 0);
  CHECK(CountPixels(device, draw) == kTargetPixels);
}

REX_TEST_CASE("a resolve of a whole XD3D surface gives the texture its scale", "[gpu]") {
  ScalingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  const rex::u32 texture = CreateColorTexture(device);

  ResolveTarget(device, texture);
  CHECK(GetInfo(device, texture).width == 2 * kWidth);
  CHECK(GetInfo(device, texture).height == 2 * kHeight);
  CHECK(GetInfo(device, texture).has_content);

  device.texture_manager->scale = 1.0f;
  BindTarget(device);
  ResolveTarget(device, texture);
  CHECK(GetInfo(device, texture).width == kWidth);

  kernel_xd3d::LockedRect locked{};
  device.GetTextureManager().LockRect(
      texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&locked), {}, 0);
  REQUIRE(static_cast<rex::u32>(locked.bits) != 0);
  device.UnlockDeviceResource(texture, 0, 0);

  device.texture_manager->scale = 2.0f;
  BindTarget(device);
  ResolveTarget(device, texture);
  CHECK(GetInfo(device, texture).width == 2 * kWidth);
}

REX_TEST_CASE("an override of an XD3D resolve passes a texture without a title size", "[gpu]") {
  ScalingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  device.texture_manager->resolve_source =
      CreateGreenAndRedTexture(device, {.width = 2 * kWidth,
                                        .height = 2 * kHeight,
                                        .format = xd3d::HostFormat::kRGBA8,
                                        .render_target = true});
  // A draw cannot read the surface in place of a texture with another component order.
  constexpr rex::u32 kReversedColors = 0x60Au << 18;
  const rex::u32 texture = texels.CreateTexture(kWidth, kHeight, kFormat | kReversedColors);
  ClearSurface(device, CreateSurfaceOf(device, kWidth, kHeight), 0xFF000000);
  ResolveTarget(device, texture);
  rex::u64 pixels = texels.Count(texture, kGreen, kWidth, kHeight);
  CHECK(pixels == kTargetPixels / 2);
  pixels = texels.Count(texture, kRed, kWidth, kHeight);
  CHECK(pixels == kTargetPixels / 2);
}

REX_TEST_CASE("a partial XD3D resolve decides the scale of a texture once", "[gpu]") {
  ScalingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  const rex::u32 texture = CreateColorTexture(device);
  const kernel_xd3d::Rect left{.left = 0,
                               .top = 0,
                               .right = static_cast<rex::i32>(kWidth / 2),
                               .bottom = static_cast<rex::i32>(kHeight)};

  ResolveTarget(device, texture, &left);
  CHECK(GetInfo(device, texture).width == 2 * kWidth);

  device.texture_manager->scale = 1.0f;
  BindTarget(device);
  ResolveTarget(device, texture, &left);
  CHECK(GetInfo(device, texture).width == 2 * kWidth);
}

REX_TEST_CASE("a partially resolved XD3D texture takes the new scale of its source", "[gpu]") {
  ScalingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const rex::u32 surface = BindTarget(device);
  const rex::u32 texture = CreateColorTexture(device);
  const kernel_xd3d::Rect left{.left = 0,
                               .top = 0,
                               .right = static_cast<rex::i32>(kWidth / 2),
                               .bottom = static_cast<rex::i32>(kHeight)};
  ResolveTarget(device, texture, &left);

  // The base chooses the scale of textures, and the setting is 1.
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  device.GetTextureManager().RecreateRenderTargets();
  Swap(device);
  CHECK(GetInfo(device, texture).width == 2 * kWidth);

  device.texture_manager->scale = 3.0f;
  device.GetTextureManager().RecreateRenderTargets();
  Swap(device);
  CHECK(GetInfo(device, surface).width == 3 * kWidth);
  CHECK(GetInfo(device, texture).width == 3 * kWidth);
  CHECK(GetInfo(device, texture).has_content);
}

REX_TEST_CASE("the XD3D renderer limits a scale to the largest texture of the host", "[gpu]") {
  constexpr rex::u32 kWide = 1024;
  constexpr rex::u32 kScale = 64;
  ScalingRenderDevice device;
  device.texture_manager->scale = static_cast<rex::f32>(kScale);
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);

  const rex::u32 surface = device.GetTextureManager().CreateSurface(kWide, 1, kFormat, 0, 0);
  REQUIRE(surface != 0);
  const xd3d::HostTextureInfo info = GetInfo(device, surface);
  CHECK(info.width >= 16384);
  CHECK(info.width < kWide * kScale);
  CHECK(info.width == kWide * info.height);
}

REX_TEST_CASE("the XD3D slope bias follows the scale of the depth target", "[gpu]") {
  ScalingRenderDevice device;
  xd3d::StateManager& states = device.GetStateManager();
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x4000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  device.SetDeviceAddress(*address);
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  REQUIRE(registers);
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.poly_offset_front_enable = 1;
  registers->mode_control = mode.value;
  registers->polygon_offset_front_scale = 16.0f;
  const rex::f32 unscaled = states.GetDrawState().depth_bias_slope;
  REQUIRE(unscaled != 0.0f);

  const rex::u32 depth =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
  REQUIRE(depth != 0);
  states.SetDepthStencilSurface(depth);
  CHECK(states.GetDrawState().depth_bias_slope == 2.0f * unscaled);
}

REX_TEST_CASE("D3DResource_Unlock uploads a buffer with a header of the title again", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);

  constexpr rex::u32 kVertexBufferType = 1;
  constexpr rex::u32 kVertexFetchType = 3;
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const rex::u32 data = *address + 0x100;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel_xd3d::BufferHeader*>(*address);
  header->resource.common = kVertexBufferType;
  header->address = data | kVertexFetchType;
  header->size = static_cast<rex::u32>(kTargetStrip.size() * sizeof(rex::be_f32));
  auto* positions = view.TranslateVirtual<rex::be_f32*>(data);
  std::ranges::fill(std::span(positions, kTargetStrip.size()), rex::be_f32(0.0f));
  device.GetStateManager().SetStreamSource(0, *address, 0, 2 * sizeof(rex::be_f32), 0);

  const auto draw = [&] {
    device.GetDrawManager().DrawVertices(
        static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), 0, 4);
  };
  CHECK(CountPixels(device, draw) == 0);
  std::ranges::copy(kTargetStrip, positions);
  device.UnlockDeviceResource(*address, 0, 0);
  CHECK(CountPixels(device, draw) == kTargetPixels);
}

REX_TEST_CASE("an XD3D draw keeps the vertices it had when the title syncs its memory", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  xd3d::BufferManager& buffers = device.GetBufferManager();
  REQUIRE(buffers.TrackPhysicalMemory(vertices.data, 0x1000));
  const auto sync = [&](const auto& positions) {
    std::ranges::copy(positions, vertices.positions.begin());
    buffers.SyncPhysicalMemory(vertices.data, static_cast<rex::u32>(sizeof(positions)));
  };
  constexpr std::array<rex::f32, 8> kNothing{};

  for (int frame = 0; frame < 4; ++frame) {
    CHECK(CountPixels(device, [&] {
            sync(kTargetStrip);
            DrawStrip(device);
            sync(kNothing);
            DrawStrip(device);
            DrawStrip(device);
            sync(kTargetStrip);
            DrawStrip(device);
          }) == 2 * kTargetPixels);
  }
  sync(kNothing);
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == 0);
}

REX_TEST_CASE("an XD3D draw reads a vertex buffer header that crosses a page", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);

  constexpr rex::u32 kVertexBufferType = 1;
  constexpr rex::u32 kVertexFetchType = 3;
  constexpr rex::u32 kPageSize = 0x1000;
  constexpr rex::u32 kStrip = static_cast<rex::u32>(kTargetStrip.size() * sizeof(rex::be_f32));
  // The header starts 0x10 bytes before the end of a page, so it spans two pages.
  constexpr rex::u32 kHeaderOffset = kPageSize - 0x10;
  const rex::Result<rex::u32> address = device.GetMemory().Allocate(
      kHeaderOffset + sizeof(kernel_xd3d::BufferHeader) + size_t{2} * kStrip, 0x1000,
      rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const rex::u32 header_address = *address + kHeaderOffset;
  const rex::u32 full_data = header_address + sizeof(kernel_xd3d::BufferHeader);
  const rex::u32 empty_data = full_data + kStrip;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  std::ranges::fill(
      std::span(view.TranslateVirtual<rex::be_f32*>(full_data), 2 * kTargetStrip.size()),
      rex::be_f32(0.0f));
  std::ranges::copy(kTargetStrip, view.TranslateVirtual<rex::be_f32*>(full_data));
  auto* header = view.TranslateVirtual<kernel_xd3d::BufferHeader*>(header_address);
  header->resource.common = kVertexBufferType;
  header->address = full_data | kVertexFetchType;
  header->size = kStrip;
  device.GetStateManager().SetStreamSource(0, header_address, 0, 2 * sizeof(rex::be_f32), 0);

  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == kTargetPixels);
  // The header changes in place, still through the address that crosses the page.
  header->address = empty_data | kVertexFetchType;
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == 0);
}

REX_TEST_CASE("an XD3D unlock uploads a buffer in tracked memory again", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  REQUIRE(device.GetBufferManager().TrackPhysicalMemory(vertices.data, 0x1000));
  const auto write = [&](const auto& positions) {
    std::ranges::copy(positions, vertices.positions.begin());
    device.UnlockDeviceResource(vertices.header, 0, 0);
  };
  constexpr std::array<rex::f32, 8> kNothing{};

  for (int frame = 0; frame < 4; ++frame) {
    CHECK(CountPixels(device, [&] {
            write(kTargetStrip);
            DrawStrip(device);
            write(kNothing);
            DrawStrip(device);
            write(kTargetStrip);
            DrawStrip(device);
          }) == 2 * kTargetPixels);
  }
  write(kNothing);
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == 0);

  // A buffer of the second half of the vertices.
  std::ranges::copy(kTargetStrip, vertices.positions.begin());
  const rex::u32 second = vertices.header + rex::u32{sizeof(kernel_xd3d::BufferHeader)};
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel_xd3d::BufferHeader*>(second);
  *header = *view.TranslateVirtual<const kernel_xd3d::BufferHeader*>(vertices.header);
  header->address = header->address + 16;
  header->size = 16;
  device.UnlockDeviceResource(second, 0, 0);
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == kTargetPixels);
}

REX_TEST_CASE("an XD3D draw keeps its vertices when a larger buffer overlaps them", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  REQUIRE(device.GetBufferManager().TrackPhysicalMemory(vertices.data, 0x1000));
  std::ranges::copy(kTargetStrip, vertices.positions.begin());

  CHECK(CountPixels(device, [&] {
          DrawStrip(device);
          std::ranges::fill(vertices.positions, rex::be_f32(0.0f));
          auto* header = device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::BufferHeader*>(
              vertices.header);
          header->size = 2 * header->size;
          DrawStrip(device);
        }) == kTargetPixels);
}

REX_TEST_CASE("an XD3D draw keeps the vertices it had when the title unlocks their buffer",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::BufferManager& buffers = device.GetBufferManager();
  const rex::u32 buffer = buffers.CreateVertexBuffer(sizeof(kTargetStrip), 0, 0);
  REQUIRE(buffer != 0);
  device.GetStateManager().SetStreamSource(0, buffer, 0, 2 * sizeof(rex::be_f32), 0);
  const auto write = [&](const auto& positions) {
    std::ranges::copy(positions, device.GetMemory().GetView().TranslateVirtual<rex::be_f32*>(
                                     buffers.LockVertexBuffer(buffer, 0, 0, 0)));
    buffers.UnlockVertexBuffer(buffer);
  };
  constexpr std::array<rex::f32, 8> kNothing{};

  for (int frame = 0; frame < 4; ++frame) {
    CHECK(CountPixels(device, [&] {
            write(kTargetStrip);
            DrawStrip(device);
            write(kNothing);
            DrawStrip(device);
            write(kTargetStrip);
            DrawStrip(device);
            write(kNothing);
            DrawStrip(device);
          }) == 2 * kTargetPixels);
  }
}

REX_TEST_CASE("each XD3D draw of a list uses the buffers that the title bound last", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices empty = BindTitleVertices(device);
  const TitleVertices full = BindTitleVertices(device);
  std::ranges::copy(kTargetStrip, full.positions.begin());
  xd3d::BufferManager& buffers = device.GetBufferManager();
  constexpr rex::u32 kIndex16 = 1;
  const auto create_indices = [&](const std::array<rex::be_u16, 4>& order) {
    const rex::u32 indices = buffers.CreateIndexBuffer(sizeof(order), 0, kIndex16, 0);
    REQUIRE(indices != 0);
    std::ranges::copy(order, device.GetMemory().GetView().TranslateVirtual<rex::be_u16*>(
                                 buffers.LockIndexBuffer(indices, 0, 0, 0)));
    buffers.UnlockIndexBuffer(indices);
    return indices;
  };
  const rex::u32 strip = create_indices({0, 1, 2, 3});
  const rex::u32 point = create_indices({0, 0, 0, 0});
  xd3d::StateManager& states = device.GetStateManager();
  const auto draw = [&](rex::u32 vertices, rex::u32 indices) {
    states.SetStreamSource(0, vertices, 0, 2 * sizeof(rex::be_f32), 0);
    states.SetIndices(indices);
    device.GetDrawManager().DrawIndexedVertices(
        static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), 0, 0, 4);
  };

  CHECK(CountPixels(device, [&] {
          draw(full.header, strip);
          draw(full.header, strip);
          draw(full.header, point);
          draw(empty.header, strip);
          draw(full.header, strip);
        }) == 3 * kTargetPixels);
}

REX_TEST_CASE("each XD3D draw of a list uses the stencil reference and pipeline of its registers",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  constexpr rex::u32 kClearStencil = 0x20;
  device.GetDrawManager().Clear(0, {}, kClearDepth | kClearStencil, 0, 1.0, 5, 0);
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  const auto draw = [&](bool stencil, rex::u32 reference) {
    rex::xenos::reg::RB_DEPTHCONTROL control{};
    control.stencil_enable = stencil ? 1 : 0;
    control.stencilfunc = rex::xenos::CompareFunction::kEqual;
    registers->depth_control = control.value;
    rex::xenos::reg::RB_STENCILREFMASK masks{};
    masks.stencilref = reference;
    masks.stencilmask = 0xFF;
    registers->stencil_ref_mask = masks.value;
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };

  CHECK(CountPixels(device, [&] {
          draw(true, 5);
          draw(true, 5);
          draw(true, 4);
          draw(false, 4);
          draw(true, 5);
          draw(false, 5);
          draw(true, 4);
        }) == 5 * kTargetPixels);
}

REX_TEST_CASE("each XD3D draw of a list goes to the target that the title bound last", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 whole = CreateSurfaceOf(device, kWidth, kHeight);
  const rex::u32 quarter = CreateSurfaceOf(device, kWidth / 2, kHeight / 2);
  const auto draw = [&](rex::u32 surface) {
    states.SetRenderTarget(0, surface);
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };

  CHECK(CountPixels(device, [&] {
          draw(whole);
          draw(quarter);
          draw(whole);
          device.ReleaseResource(quarter);
          draw(CreateSurfaceOf(device, kWidth / 2, kHeight));
        }) == 2 * kTargetPixels + kTargetPixels / 4 + kTargetPixels / 2);
}

REX_TEST_CASE("each XD3D draw of a list samples the texture that the title bound last", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const rex::u32 pixel = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kPixel, GetDrawShaders().GetNegativeTexelShader());
  REQUIRE(pixel != 0);
  xd3d::StateManager& states = device.GetStateManager();
  states.SetPixelShader(pixel);
  const rex::u32 source = CreateColorTexture(device);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  constexpr rex::u32 kMinusOne = 0x81;
  constexpr rex::u32 kSignedModes = 0x55 << 2;
  const rex::Result<rex::u32> memory =
      device.GetMemory().Allocate(0x20000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(memory);
  const rex::u32 negative_data = *memory + 0x1000;
  const rex::u32 zero_data = *memory + 0x10000;
  std::memset(view.TranslateVirtual<rex::u8*>(negative_data), kMinusOne, 0x8000);
  std::memset(view.TranslateVirtual<rex::u8*>(zero_data), 0, 0x8000);
  const rex::u32 base_fetch =
      view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(source)->fetch[1];
  const auto write_header = [&](rex::u32 address, rex::u32 data) {
    auto* header = view.TranslateVirtual<kernel_xd3d::TextureHeader*>(address);
    *header = *view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(source);
    header->fetch[0] = header->fetch[0] | kSignedModes;
    header->fetch[1] = base_fetch | data;
    return address;
  };
  const rex::u32 negative = write_header(*memory, negative_data);
  const rex::u32 zero = write_header(*memory + 0x100, zero_data);
  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  const auto draw_with = [&](rex::u32 texture) {
    states.SetTexture(0, texture, 0);
    draw();
  };

  CHECK(CountPixels(device, [&] {
          draw_with(negative);
          draw_with(negative);
          draw_with(zero);
          states.SetHostTexture(0, device.GetTextureManager().GetHostTexture(negative));
          draw();
          draw_with(zero);
          draw_with(negative);
          write_header(negative, zero_data);
          draw_with(negative);
        }) == 4 * kTargetPixels);
}

REX_TEST_CASE("an XD3D draw follows a buffer header that the title changes in memory", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  std::ranges::copy(kTargetStrip, vertices.positions.begin());
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::BufferHeader*>(vertices.header);
  const rex::u32 full = header->address;
  const rex::u32 empty = full + static_cast<rex::u32>(sizeof(kTargetStrip));
  const auto draw = [&](rex::u32 address) {
    header->address = address;
    DrawStrip(device);
  };

  CHECK(CountPixels(device, [&] {
          draw(full);
          draw(full);
          draw(empty);
          draw(full);
          header->address = empty;
          device.GetBufferManager().OffsetResourceAddress(vertices.header, 0);
          draw(full);
        }) == 4 * kTargetPixels);
  REQUIRE(device.GetBufferManager().TrackPhysicalMemory(vertices.data, 0x1000));
  CHECK(CountPixels(device, [&] {
          draw(full);
          draw(empty);
        }) == kTargetPixels);
  device.GetBufferManager().UntrackPhysicalMemory(vertices.data);
  CHECK(CountPixels(device, [&] { draw(full); }) == kTargetPixels);
}

REX_TEST_CASE("an XD3D draw reads the vertices that the title wrote after it set their address",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  const auto count_pixels = [&](const auto& positions) {
    // The library of the test does not change the address, which the header has already.
    device.GetBufferManager().OffsetResourceAddress(vertices.header, 0);
    std::ranges::copy(positions, vertices.positions.begin());
    return CountPixels(device, [&] { DrawStrip(device); });
  };
  constexpr std::array<rex::f32, kTargetStrip.size()> kNoArea{};
  for (int frame = 0; frame < 3; ++frame) {
    CAPTURE(frame);
    CHECK(count_pixels(kTargetStrip) == kTargetPixels);
    CHECK(count_pixels(kNoArea) == 0);
  }
}

REX_TEST_CASE("each XD3D draw uses its own buffer when a title has thousands of them", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kBuffers = 2400;
  constexpr rex::u32 kFullDistance = 8;
  constexpr rex::u32 kHeaderBytes = sizeof(kernel_xd3d::BufferHeader);
  constexpr rex::u32 kDataOffset = 0x13000;
  static_assert(kBuffers * kHeaderBytes <= kDataOffset);
  const rex::Result<rex::u32> headers = device.GetMemory().Allocate(
      kDataOffset + 0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(headers);
  const rex::u32 full = *headers + kDataOffset;
  const rex::u32 empty = full + static_cast<rex::u32>(sizeof(kTargetStrip));
  for (rex::u32 i = 0; i < kBuffers; ++i) {
    const bool is_full = i % kFullDistance == 0;
    WriteTitleVertices(device, *headers + i * kHeaderBytes, is_full ? full : empty,
                       is_full ? MakeTitleStrip(kTargetStrip) : std::array<rex::be_f32, 8>{});
  }
  xd3d::BufferManager& buffers = device.GetBufferManager();
  REQUIRE(buffers.TrackPhysicalMemory(full, 0x1000));
  const auto draw_from = [&](rex::u32 first) {
    return CountPixels(device, [&] {
      for (rex::u32 i = first; i < kBuffers; ++i) {
        device.GetStateManager().SetStreamSource(0, *headers + i * kHeaderBytes, 0,
                                                 2 * sizeof(rex::be_f32), 0);
        DrawStrip(device);
      }
    });
  };

  const rex::u32 renderer_buffer = buffers.CreateVertexBuffer(sizeof(kTargetStrip), 0, 0);
  REQUIRE(renderer_buffer != 0);
  device.GetStateManager().SetStreamSource(0, renderer_buffer, 0, 2 * sizeof(rex::be_f32), 0);
  DrawStrip(device);
  CHECK(device.ReleaseResource(renderer_buffer) == 0);
  CHECK(draw_from(kBuffers / 2) == kBuffers / 2 / kFullDistance * kTargetPixels);
  buffers.UntrackPhysicalMemory(full);
  REQUIRE(buffers.TrackPhysicalMemory(full, 0x1000));
  for (int pass = 0; pass < 2; ++pass) {
    CHECK(draw_from(0) == kBuffers / kFullDistance * kTargetPixels);
  }
}

REX_TEST_CASE("an XD3D draw reads the last buffer of a stream that the title set to null",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  std::ranges::copy(kTargetStrip, vertices.positions.begin());
  xd3d::StateManager& states = device.GetStateManager();
  const auto& fetch = device.GetConstants()->vertex_fetch[17];
  const rex::u32 address = fetch[0];
  const rex::u32 size = fetch[1];
  constexpr rex::u32 kStride = 2 * sizeof(rex::be_f32);
  const auto draw = [&] { DrawStrip(device); };

  states.SetStreamSource(0, 0, 4, 0, 0);
  CHECK(fetch[0] == address);
  CHECK(fetch[1] == size);
  CHECK(CountPixels(device, draw) == kTargetPixels);

  states.SetStreamSource(0, 0, 4, kStride, 0);
  rex::be_u32 offset = 1u;
  rex::be_u32 stride = 1u;
  CHECK(states.GetStreamSource(0, rex::memory::MappedPtr<rex::be_u32>::FromHost(&offset),
                               rex::memory::MappedPtr<rex::be_u32>::FromHost(&stride)) == 0);
  CHECK(offset == 0u);
  CHECK(stride == kStride);
  CHECK(CountPixels(device, draw) == kTargetPixels);

  // The title can write another resource over the header of a buffer that it does not bind.
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::BufferHeader*>(vertices.header);
  header->address = vertices.data + 4;
  CHECK(CountPixels(device, draw) == 0);
}

REX_TEST_CASE("the shared constants of an XD3D draw follow the title", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const rex::u32 boolean_offset = GetConstantOffset("g_BooleansArray");
  const rex::u32 loop_offset = GetConstantOffset("g_LoopConstants");
  const rex::u32 fetch_offset = GetConstantOffset("g_TextureFetchConstants");
  const rex::u32 plane_offset = GetConstantOffset("g_ClipPlanes");
  constexpr rex::u32 kSlot = 5;
  struct Values {
    rex::u32 boolean = 0;
    rex::u32 loop_count = 0;
    rex::u32 fetch = 0;
    rex::f32 plane = 0.0f;

    bool operator==(const Values&) const = default;
  };
  Values values;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    values.boolean = ReadConstant<rex::u32>(constants, boolean_offset);
    values.loop_count = ReadConstant<rex::u32>(constants, loop_offset);
    values.fetch = ReadConstant<rex::u32>(constants, fetch_offset + kSlot * 6 * 4);
    values.plane = ReadConstant<rex::f32>(constants, plane_offset);
  };
  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    return values;
  };
  kernel_xd3d::DeviceConstants* constants = device.GetConstants();

  CHECK(draw() == Values{});
  constants->vertex_bools[0] = 0x10;
  CHECK(draw() == Values{.boolean = 0x10});
  constants->vertex_loops[0] = 7;
  constants->texture_fetch[kSlot][0] = 0x20;
  CHECK(draw() == Values{.boolean = 0x10, .loop_count = 7, .fetch = 0x20});
  device.draw_manager->MarkSharedConstantsDirty();
  CHECK(draw() == Values{.boolean = 0x10, .loop_count = 7, .fetch = 0x20});
  SetOnlyClipPlane(device, 0, {1.0f, 0.0f, 0.0f, 0.0f});
  CHECK(draw().plane == 1.0f);
  device.GetRegisters()->clip_control = 0;
  constants->vertex_bools[0] = 0;
  constants->texture_fetch[kSlot][0] = 0;
  CHECK(draw() == Values{.loop_count = 7});
}

REX_TEST_CASE("XD3D clip planes move with the half pixel offset of the vertex shaders", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  DrawTitleImage library;
  bool shifted = true;
  SECTION("shaders with the offset") {}
  SECTION("shaders without the offset") {
    library.image.shader_cache = &GetUnshiftedLayoutCache;
    shifted = false;
  }
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const auto& constants = GetDrawShaderCache().GetLayout().constants;
  const auto planes =
      std::ranges::find(constants, "g_ClipPlanes", &rex::xenos::ShaderLayoutConstant::name);
  REQUIRE(planes != constants.end());
  std::array<rex::f32, 4> plane{};
  device.draw_manager->fill_constants = [&](std::span<std::byte> block) {
    REQUIRE(planes->offset + sizeof(plane) <= block.size());
    std::memcpy(plane.data(), block.data() + planes->offset, sizeof(plane));
  };
  rex::xenos::reg::PA_SU_VTX_CNTL control{};
  control.pix_center = rex::xenos::PixelCenter::kD3DZero;
  device.GetRegisters()->vertex_control = control.value;
  SetOnlyClipPlane(device, 0, {1.0f, 0.0f, 0.0f, 0.0f});
  CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  CHECK(plane[0] == 1.0f);
  CHECK((plane[3] != 0.0f) == shifted);
}

REX_TEST_CASE("each XD3D draw of a list uses the registers that the title wrote last", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::f32 kRight = -1.0f + 2.0f * 8.25f / static_cast<rex::f32>(kWidth);
  const std::array<rex::f32, 8> columns{-2.0f, 2.0f, kRight, 2.0f, -2.0f, -2.0f, kRight, -2.0f};
  const auto draw = [&](rex::xenos::PixelCenter center) {
    rex::xenos::reg::PA_SU_VTX_CNTL control{};
    control.pix_center = center;
    device.GetRegisters()->vertex_control = control.value;
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, columns));
  };

  CHECK(CountPixels(device, [&] {
          draw(rex::xenos::PixelCenter::kD3DZero);
          draw(rex::xenos::PixelCenter::kOGLHalf);
          draw(rex::xenos::PixelCenter::kD3DZero);
        }) == rex::u64{9 + 8 + 9} * kHeight);
}

REX_TEST_CASE("an XD3D draw keeps its state after a full screen pass and a resolve", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  std::ranges::copy(kTargetStrip, vertices.positions.begin());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::HostTexture* pass_target =
      device.GetTextureManager().GetHostTexture(CreateSurfaceOf(device, kWidth, kHeight));
  REQUIRE(pass_target);
  const rex::u32 resolved = CreateColorTexture(device);
  constexpr rex::f32 kHalfPixel = 0.5f;
  SetTitleViewport(device, 0, 0, kWidth / 2, kHeight);

  CHECK(CountPixels(device, [&] {
          DrawStrip(device);
          states.SetTexture(1, resolved, 0);
          ResolveTarget(device, resolved);
          DrawStrip(device);
        }) == kTargetPixels);
  const std::unique_ptr<xd3d::OcclusionQuery> query =
      device.GetQueryManager().CreateOcclusionQuery();
  REQUIRE(query);
  DrawStrip(device);
  const std::array<rex::f32, 4> constants{kHalfPixel, kHalfPixel, kHalfPixel, kHalfPixel};
  xd3d::FullscreenPass pass;
  pass.pixel = GetDrawShaders().GetPixelShader();
  pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
  pass.target = pass_target;
  pass.constants = std::as_bytes(std::span(constants));
  CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
  query->Begin();
  DrawStrip(device);
  query->End();
  CHECK(WaitForPixels(device, *query) == kTargetPixels / 2);
}

REX_TEST_CASE("an XD3D full screen pass reads the stored alpha of a surface", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  xd3d::TextureManager& textures = device.GetTextureManager();
  // The swizzle gives a texture of this format the alpha 1.
  constexpr rex::u32 kOpaqueColors = kFormat | (0xA88u << 18);
  const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kOpaqueColors, 0, 0);
  REQUIRE(surface != 0);
  ClearSurface(device, surface, 0x00FF0000);
  const std::array<xd3d::HostTexture*, 1> sources{textures.GetHostTexture(surface)};
  REQUIRE(sources[0]);
  xd3d::HostTexture* scratch =
      textures.CreateHostTexture("scratch", {.width = kWidth,
                                             .height = kHeight,
                                             .format = xd3d::HostFormat::kRGBA8,
                                             .render_target = true});
  REQUIRE(scratch);
  xd3d::FullscreenPass pass;
  pass.pixel = GetDrawShaders().GetCopyTexelShader();
  pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
  pass.target = scratch;
  pass.textures = sources;
  CHECK(device.GetDrawManager().DrawFullscreenPass(pass));

  const rex::u32 copied = texels.CreateTexture(kWidth, kHeight);
  xd3d::HostTexture* destination = textures.GetHostTexture(copied);
  REQUIRE(destination);
  textures.CopyTexture(*destination, *scratch);
  const rex::u64 pixels = texels.Count(copied, {1.0f, 0.0f, 0.0f, 0.0f}, kWidth, kHeight);
  CHECK(pixels == kTargetPixels);
}

// Counts the pixels that a draw with the blue value of face 5 of a cube writes.
rex::u64 CountLastFacePixels(xd3d::RenderDevice& device, xd3d::HostTexture& cube) {
  xd3d::HostTexture* scratch =
      device.GetTextureManager().CreateHostTexture("face", {.width = kWidth,
                                                            .height = kHeight,
                                                            .format = xd3d::HostFormat::kRGBA8,
                                                            .render_target = true});
  REQUIRE(scratch);
  const std::array<xd3d::HostTexture*, 1> sources{&cube};
  xd3d::FullscreenPass pass;
  pass.pixel = GetDrawShaders().GetLastFaceShader();
  pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
  pass.target = scratch;
  pass.textures = sources;
  CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
  device.GetStateManager().SetHostTexture(0, scratch);
  return CountTargetPixels(device);
}

REX_TEST_CASE("an XD3D full screen pass draws to each face of a cube", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::HostTexture* cube = device.GetTextureManager().CreateHostTexture(
      "cube", {.width = kHeight,
               .height = kHeight,
               .format = xd3d::HostFormat::kRGBA8,
               .dimension = xd3d::TextureDimension::kCube,
               .render_target = true});
  REQUIRE(cube);
  device.GetTextureManager().ClearTexture(*cube, {0.0f, 0.0f, 0.0f, 0.0f});
  xd3d::FullscreenPass pass;
  pass.pixel = GetDrawShaders().GetPixelShader();
  pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
  pass.target = cube;
  constexpr rex::u32 kFaces = 6;
  for (rex::u32 face = 0; face < kFaces; ++face) {
    CAPTURE(face);
    const rex::u64 pixels = CountLastFacePixels(device, *cube);
    CHECK(pixels == 0);
    pass.target_layer = face;
    CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
  }
  const rex::u64 pixels = CountLastFacePixels(device, *cube);
  CHECK(pixels == kTargetPixels);
  pass.target_layer = kFaces;
  CHECK_FALSE(device.GetDrawManager().DrawFullscreenPass(pass));
}

REX_TEST_CASE("an XD3D full screen pass with the default blend state writes its target", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* target =
      textures.CreateHostTexture("pass target", {.width = kWidth,
                                                 .height = kHeight,
                                                 .format = xd3d::HostFormat::kRGBA8,
                                                 .render_target = true});
  REQUIRE(target);
  textures.ClearTexture(*target, {0.0f, 0.0f, 0.0f, 1.0f});
  xd3d::FullscreenPass pass;
  pass.pixel = GetDrawShaders().GetPixelShader();
  pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
  pass.target = target;
  pass.blend = xd3d::BlendState{};
  CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
  device.GetStateManager().SetHostTexture(0, target);
  const rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("an XD3D occlusion query counts one host pixel of a scaled surface", "[gpu]") {
  ScalingRenderDevice device;
  device.texture_manager->scale = 4.0f;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  rex::xenos::reg::PA_SU_VTX_CNTL control{};
  control.pix_center = rex::xenos::PixelCenter::kOGLHalf;
  device.GetRegisters()->vertex_control = control.value;
  constexpr rex::f32 kHostPixels = 1.2f;
  constexpr rex::f32 kRight = -1.0f + 2.0f * kHostPixels / (4.0f * kWidth);
  constexpr rex::f32 kBottom = 1.0f - 2.0f * kHostPixels / (4.0f * kHeight);
  const auto draw = [&](rex::f32 right) {
    return CountPixels(device, [&] {
      CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip,
                          std::array{-2.0f, 2.0f, right, 2.0f, -2.0f, kBottom, right, kBottom}));
    });
  };
  CHECK(draw(kRight) == 1);
  CHECK(draw(-1.5f) == 0);
}

REX_TEST_CASE("an XD3D draw of pointer vertices reads its indices from memory of the title",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  constexpr rex::u32 kFirstVertex = 3;
  constexpr rex::u32 kIndex16 = 1;
  constexpr rex::u32 kIndex32 = 6;
  const rex::u32 index_data = vertices.data + 0x100;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  std::ranges::fill(vertices.positions, rex::be_f32(100.0f));
  std::ranges::copy(kTargetStrip, vertices.positions.begin() + ptrdiff_t{2} * kFirstVertex);
  const auto count_pixels = [&](rex::u32 format) {
    return CountPixels(device, [&] {
      device.GetDrawManager().DrawIndexedVerticesUP(
          static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), kFirstVertex, 4, 4,
          index_data, format, vertices.data, 2 * sizeof(rex::be_f32));
    });
  };
  std::ranges::copy(std::array<rex::be_u16, 4>{3, 4, 5, 6},
                    view.TranslateVirtual<rex::be_u16*>(index_data));
  CHECK(count_pixels(kIndex16) == kTargetPixels);
  std::ranges::copy(std::array<rex::be_u32, 4>{3, 4, 5, 6},
                    view.TranslateVirtual<rex::be_u32*>(index_data));
  CHECK(count_pixels(kIndex32) == kTargetPixels);
}

REX_TEST_CASE("each XD3D draw of pointer vertices uses the memory of its call", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  const auto draw = [&](const std::array<rex::f32, 8>& positions) {
    std::ranges::copy(positions, vertices.positions.begin());
    device.GetDrawManager().DrawVerticesUP(
        static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), 4, vertices.data,
        2 * sizeof(rex::be_f32));
  };
  constexpr std::array<rex::f32, 8> kNothing{};
  const std::array<rex::be_f32, 8> left_strip = MakeTitleStrip(kLeftStrip);
  const std::array<rex::be_f32, 8> target_strip = MakeTitleStrip(kTargetStrip);

  const rex::u64 covered = CountPixels(device, [&] {
    draw(kTargetStrip);
    draw(kNothing);
    draw(kTargetStrip);
    device.draw_manager->override_draw = [&](xd3d::DrawCall& draw_call) {
      CHECK(draw_call.GetPrimitiveType() == rex::xenos::PrimitiveType::kTriangleStrip);
      CHECK(draw_call.GetVertexStride() == 2 * sizeof(rex::be_f32));
      CHECK(draw_call.GetVertexAddress() == vertices.data);
      const std::span<std::byte> bytes = draw_call.GetVertices();
      CHECK(std::ranges::equal(bytes, std::as_bytes(std::span(left_strip))));
      REQUIRE(bytes.size() == sizeof(kTargetStrip));
      std::ranges::copy(std::as_bytes(std::span(target_strip)), bytes.begin());
      device.draw_manager->DrawBase(draw_call);
    };
    draw(kLeftStrip);
  });
  CHECK(covered == 3 * kTargetPixels);
  CHECK(std::ranges::equal(vertices.positions.first(kLeftStrip.size()), kLeftStrip, {},
                           [](const rex::be_f32& value) { return value.Get(); }));

  device.draw_manager->override_draw = [](xd3d::DrawCall& draw_call) {
    std::ignore = draw_call.GetVertices();
  };
  CHECK(CountPixels(device, [&] { draw(kTargetStrip); }) == 0);

  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw_call) {
    if (draw_call.GetVertexStride() == 0) {
      device.draw_manager->DrawBase(draw_call);
      return;
    }
    CHECK(device.GetDrawManager().DrawHostVertices(
        draw_call.GetPrimitiveType(), draw_call.GetVertices(), draw_call.GetVertexStride()));
  };
  CHECK(CountPixels(device, [&] { draw(kLeftStrip); }) == kTargetPixels / 2);
}

REX_TEST_CASE("an XD3D draw keeps its vertices when its override draws", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const auto stream = [&](std::span<const rex::f32> positions) {
    constexpr rex::u32 kStride = 2 * sizeof(rex::be_f32);
    const rex::u32 address = device.GetDrawManager().BeginVertices(
        static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip),
        static_cast<rex::u32>(positions.size() / 2), kStride);
    REQUIRE(address != 0);
    std::ranges::copy(positions,
                      device.GetMemory().GetView().TranslateVirtual<rex::be_f32*>(address));
    device.GetDrawManager().EndVertices();
  };
  constexpr std::array<rex::f32, 8> kNothing{};
  constexpr std::array<rex::f32, 16> kMoreNothing{};
  const std::array<rex::be_f32, 8> left_strip = MakeTitleStrip(kLeftStrip);
  const std::array<rex::be_f32, 8> target_strip = MakeTitleStrip(kTargetStrip);
  constexpr rex::u32 kIndex16 = 1;
  bool inner = false;

  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    CHECK(draw.GetVertexAddress() == 0);
    CHECK(draw.GetVertexStride() == 2 * sizeof(rex::be_f32));
    if (!inner) {
      inner = true;
      stream(kNothing);
      stream(kMoreNothing);
      inner = false;
    }
    device.draw_manager->DrawBase(draw);
  };
  const rex::u64 streamed = CountPixels(device, [&] {
    stream(kTargetStrip);
    stream(kTargetStrip);
  });
  CHECK(streamed == 2 * kTargetPixels);

  const rex::u64 indexed = CountPixels(device, [&] {
    rex::be_u32 index_address = 0;
    rex::be_u32 vertex_address = 0;
    const rex::i32 result = device.GetDrawManager().BeginIndexedVertices(
        static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), 0, 4, 4, kIndex16,
        2 * sizeof(rex::be_f32), rex::memory::MappedPtr<rex::be_u32>::FromHost(&index_address),
        rex::memory::MappedPtr<rex::be_u32>::FromHost(&vertex_address));
    REQUIRE(result == 0);
    const auto view = device.GetMemory().GetView();
    std::ranges::copy(kTargetStrip, view.TranslateVirtual<rex::be_f32*>(vertex_address));
    std::ranges::copy(std::array<rex::be_u16, 4>{0, 1, 2, 3},
                      view.TranslateVirtual<rex::be_u16*>(index_address));
    device.GetDrawManager().EndIndexedVertices();
  });
  CHECK(indexed == kTargetPixels);

  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    const std::span<std::byte> bytes = draw.GetVertices();
    REQUIRE(bytes.size() == sizeof(kTargetStrip));
    if (inner) {
      std::ranges::copy(std::as_bytes(std::span(left_strip)), bytes.begin());
    } else {
      std::ranges::copy(std::as_bytes(std::span(target_strip)), bytes.begin());
      inner = true;
      stream(kNothing);
      inner = false;
      CHECK(draw.GetVertices().data() == bytes.data());
      CHECK(std::ranges::equal(bytes, std::as_bytes(std::span(target_strip))));
    }
    device.draw_manager->DrawBase(draw);
  };
  const rex::u64 changed = CountPixels(device, [&] {
    stream(kNothing);
    stream(kNothing);
  });
  CHECK(changed == 2 * (kTargetPixels + kTargetPixels / 2));
}

REX_TEST_CASE("an XD3D draw without vertices of the title has the vertex stride 0", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  int draws = 0;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    ++draws;
    CHECK(draw.GetVertexStride() == 0);
    CHECK(draw.GetVertexAddress() == 0);
    CHECK(draw.GetVertices().empty());
    device.draw_manager->DrawBase(draw);
  };

  bool drawn = false;
  const rex::u64 covered = CountPixels(device, [&] {
    DrawStrip(device);
    drawn = DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip);
  });
  CHECK(drawn);
  CHECK(covered == 2 * kTargetPixels);
  CHECK(draws == 2);
}

REX_TEST_CASE("CPU cost of an XD3D draw", "[gpu][benchmark]") {
  constexpr int kDraws = 1000;
  constexpr rex::u32 kManyVertices = 512;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  // Every position is zero, and the draws cover no pixel.
  const TitleVertices vertices = BindTitleVertices(device);
  const auto measure = [&](Catch::Benchmark::Chronometer& meter, const auto& draw) {
    // Returns after the host finished the draws of the last run.
    const rex::u64 covered = CountTargetPixels(device);
    CHECK(covered == kTargetPixels);
    meter.measure([&] {
      for (int i = 0; i < kDraws; ++i) {
        draw();
      }
    });
  };
  const auto draw_stream = [&] { DrawStrip(device); };
  const auto draw_passed = [&](rex::u32 count) {
    device.GetDrawManager().DrawVerticesUP(
        static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), count, vertices.data,
        2 * sizeof(rex::be_f32));
  };

  BENCHMARK_ADVANCED("1000 draws of a vertex buffer")(Catch::Benchmark::Chronometer meter) {
    measure(meter, draw_stream);
  };
  const rex::Result<rex::u32> headers =
      device.GetMemory().Allocate(0x2000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(headers);
  constexpr rex::u32 kIndexBuffers = 64;
  constexpr rex::u32 kDistance = 0x20;
  const rex::u32 index_data = *headers + 0x1000;
  for (rex::u32 i = 0; i < kIndexBuffers; ++i) {
    WriteTitleIndices(device, *headers + i * kDistance, index_data + i * kDistance, kTitleIndex16,
                      std::array<rex::be_u16, 6>{0, 1, 2, 2, 1, 3});
  }
  REQUIRE(device.GetBufferManager().TrackPhysicalMemory(index_data, 0x1000));
  BENCHMARK_ADVANCED("1000 draws of 64 index buffers in one memory block")
  (Catch::Benchmark::Chronometer meter) {
    rex::u32 buffer = 0;
    measure(meter, [&] {
      DrawIndexedTriangles(device, *headers + buffer * kDistance, 6);
      buffer = (buffer + 1) % kIndexBuffers;
    });
  };

  constexpr rex::u32 kFrameDraws = 2000;
  constexpr rex::u32 kFrameVertexBuffers = 1195;
  constexpr rex::u32 kFrameIndexBuffers = 1108;
  constexpr rex::u32 kFrameTextures = 16;
  constexpr rex::u32 kFrameTextureSlots = 12;
  constexpr rex::u32 kFrameHeaders = 0x12000;
  constexpr rex::u32 kFrameData = 0x10000;
  constexpr rex::u32 kIndexDistance = 0x10;
  const rex::Result<rex::u32> frame = device.GetMemory().Allocate(
      kFrameHeaders + kFrameData, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(frame);
  const rex::u32 frame_vertex_headers = *frame + kFrameIndexBuffers * kDistance;
  const rex::u32 frame_vertex_data = *frame + kFrameHeaders + kFrameIndexBuffers * kIndexDistance;
  for (rex::u32 i = 0; i < kFrameIndexBuffers; ++i) {
    WriteTitleIndices(device, *frame + i * kDistance, *frame + kFrameHeaders + i * kIndexDistance,
                      kTitleIndex16, std::array<rex::be_u16, 6>{0, 1, 2, 2, 1, 3});
  }
  for (rex::u32 i = 0; i < kFrameVertexBuffers; ++i) {
    WriteTitleVertices(device, frame_vertex_headers + i * kDistance,
                       frame_vertex_data + i * kDistance, std::array<rex::be_f32, 8>{});
  }
  REQUIRE(device.GetBufferManager().TrackPhysicalMemory(*frame + kFrameHeaders, kFrameData));
  std::array<rex::u32, kFrameTextures> frame_textures{};
  for (rex::u32 i = 0; i < kFrameTextures; ++i) {
    frame_textures[i] = CreateFilledTexture(device, kColorFormat, static_cast<rex::u8>(i));
  }
  for (rex::u32 slot = 0; slot < kFrameTextureSlots; ++slot) {
    device.GetStateManager().SetTexture(slot, frame_textures[slot], 0);
  }
  BENCHMARK_ADVANCED("2000 draws of 2303 buffers and 16 textures")
  (Catch::Benchmark::Chronometer meter) {
    const rex::u64 covered = CountTargetPixels(device);
    CHECK(covered == kTargetPixels);
    meter.measure([&] {
      for (rex::u32 i = 0; i < kFrameDraws; ++i) {
        device.GetStateManager().SetTexture(i % kFrameTextureSlots,
                                            frame_textures[i % kFrameTextures], 0);
        device.GetStateManager().SetStreamSource(
            0, frame_vertex_headers + (i % kFrameVertexBuffers) * kDistance, 0,
            2 * sizeof(rex::be_f32), 0);
        DrawIndexedTriangles(device, *frame + (i % kFrameIndexBuffers) * kDistance, 6);
      }
    });
  };
  for (rex::u32 slot = 0; slot < kFrameTextureSlots; ++slot) {
    device.GetStateManager().SetTexture(slot, 0, 0);
  }
  device.GetStateManager().SetStreamSource(0, vertices.header, 0, 2 * sizeof(rex::be_f32), 0);

  BENCHMARK_ADVANCED("1000 draws of 4 passed vertices")(Catch::Benchmark::Chronometer meter) {
    measure(meter, [&] { draw_passed(4); });
  };
  BENCHMARK_ADVANCED("1000 draws of 512 passed vertices")(Catch::Benchmark::Chronometer meter) {
    measure(meter, [&] { draw_passed(kManyVertices); });
  };

  device.draw_manager->override_state = [](xd3d::DrawCallState& state) {
    state.alpha_reference = 0.5f;
  };
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    std::ignore = draw.GetVertices();
    device.draw_manager->DrawBase(draw);
  };
  BENCHMARK_ADVANCED("1000 overridden draws of a vertex buffer")
  (Catch::Benchmark::Chronometer meter) {
    measure(meter, draw_stream);
  };
  BENCHMARK_ADVANCED("1000 overridden draws of 4 passed vertices")
  (Catch::Benchmark::Chronometer meter) {
    measure(meter, [&] { draw_passed(4); });
  };
  BENCHMARK_ADVANCED("1000 overridden draws of 512 passed vertices")
  (Catch::Benchmark::Chronometer meter) {
    measure(meter, [&] { draw_passed(kManyVertices); });
  };
}

REX_TEST_CASE("the XD3D title size comes from the back buffer or the video mode", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  renderer.video_mode = {.width = 640, .height = 480};
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  const FrameTextureManager& textures = *device.texture_manager;
  using ParametersPtr = rex::memory::MappedPtr<const kernel_xd3d::PresentParameters>;

  device.InitializeHardwareDevice({});
  CHECK(present.GetBackBufferWidth() == 0);
  CHECK(textures.title == xd3d::PixelSize{640, 480});
  CHECK(textures.GetRenderSize() == xd3d::PixelSize{640, 480});
  Swap(device);
  CHECK(device.present_manager->presented_aspect == 640.0f / 480.0f);

  const kernel_xd3d::PresentParameters created = MakeParameters(800, 600);
  device.CreateDevice(0, 0, 0, 0, ParametersPtr::FromHost(&created), {});
  CHECK(present.GetBackBufferWidth() == 800);
  CHECK(present.GetBackBufferHeight() == 600);
  device.InitializeHardwareDevice({});
  CHECK(textures.title == xd3d::PixelSize{800, 600});

  const kernel_xd3d::PresentParameters initialized = MakeParameters(1024, 576);
  device.InitializeHardwareDevice(ParametersPtr::FromHost(&initialized));
  CHECK(textures.title.width == 1024);

  Reset(device, 1280, 720);
  CHECK(textures.title.width == 1280);
  CHECK(textures.GetRenderSize().height == 720);
  Reset(device, 0, 0);
  CHECK(textures.title.width == 640);

  // Without a back buffer size the first swapped texture corrects the video mode.
  const rex::u32 texture = CreateColorTexture(device);
  present.Swap(texture, 0);
  CHECK(textures.title == xd3d::PixelSize{kWidth, kHeight});
}

REX_TEST_CASE("the XD3D frame size follows its settings while the title runs", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const xd3d::TextureManager& textures = device.GetTextureManager();
  Reset(device, 1280, 720);
  const rex::u32 frame = CreateSurfaceOf(device, 1280, 720);
  const rex::u32 small = CreateSurfaceOf(device, kWidth, kHeight);
  CHECK(GetInfo(device, frame).width == 1280);
  CHECK(GetInfo(device, frame).scale_x == 1.0f);
  Swap(device);
  CHECK(device.present_manager->presented_aspect == 1280.0f / 720.0f);

  SetRuntimeSetting("gpu.xd3d.render_size", "1920x1080");
  Swap(device);
  CHECK(textures.GetRenderSize() == xd3d::PixelSize{1920, 1080});
  CHECK(GetInfo(device, frame).width == 1920);
  CHECK(GetInfo(device, frame).height == 1080);
  CHECK(GetInfo(device, frame).scale_y == 1.5f);
  CHECK(GetInfo(device, small).width == kWidth * 3 / 2);

  SetRuntimeSetting("gpu.xd3d.present_aspect_ratio", "4:3");
  Swap(device);
  CHECK(device.present_manager->presented_aspect == 4.0f / 3.0f);
  SetRuntimeSetting("gpu.xd3d.present_aspect_ratio", "stretch");
  Swap(device);
  CHECK(device.present_manager->presented_aspect == 0.0f);
  // Without a window auto is the ratio of the video mode.
  SetRuntimeSetting("gpu.xd3d.present_aspect_ratio", "auto");
  Swap(device);
  CHECK(device.present_manager->presented_aspect == 1280.0f / 720.0f);

  // Without a window the window size is the title size.
  SetRuntimeSetting("gpu.xd3d.render_size", "auto");
  Swap(device);
  CHECK(textures.GetRenderSize().width == 1280);
  CHECK(GetInfo(device, frame).width == 1280);
}

REX_TEST_CASE("the XD3D present manager returns the aspect ratio of the last swap", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const xd3d::PresentManager& present = device.GetPresentManager();
  Reset(device, 1280, 720);
  CHECK_FALSE(present.GetPresentAspectRatio().has_value());

  SetRuntimeSetting("gpu.xd3d.present_aspect_ratio", "4:3");
  Swap(device);
  CHECK(present.GetPresentAspectRatio() == 4.0f / 3.0f);
  SetRuntimeSetting("gpu.xd3d.present_aspect_ratio", "stretch");
  Swap(device);
  CHECK_FALSE(present.GetPresentAspectRatio().has_value());
  device.present_manager->aspect_override = 2.0f;
  Swap(device);
  CHECK(present.GetPresentAspectRatio() == 2.0f);
}

REX_TEST_CASE("the XD3D settings exist while the XD3D driver is loaded", "[gpu]") {
  CHECK(xd3d::GetSettings() == nullptr);
  {
    FrameRenderDevice device;
    XD3DRendererFixture renderer(device);
    xd3d::XD3DSettings* settings = xd3d::GetSettings();
    REQUIRE(settings != nullptr);
    const rex::Result<void> set = settings->present_aspect_ratio.Set("4:3");
    REQUIRE(set);
    const XD3DTitleImage library;
    renderer.RequireAttach(library);
    Reset(device, 1280, 720);
    Swap(device);
    CHECK(device.GetPresentManager().GetPresentAspectRatio() == 4.0f / 3.0f);
  }
  CHECK(xd3d::GetSettings() == nullptr);
}

REX_TEST_CASE("XD3D texture info holds the sample count the title requested", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  device.texture_manager->sample_override = 4;
  Reset(device, 1280, 720);
  const rex::u32 single = CreateSurfaceOf(device, kWidth, kHeight);
  const rex::u32 multisampled = CreateSurfaceOf(device, kWidth, kHeight, 1);
  CHECK(GetInfo(device, single).sample_count == 4);
  CHECK(GetInfo(device, single).title_sample_count == 1);
  CHECK(GetInfo(device, multisampled).title_sample_count == 2);

  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* project =
      textures.CreateHostTexture("project", {.width = kWidth,
                                             .height = kHeight,
                                             .format = xd3d::HostFormat::kRGBA8,
                                             .render_target = true,
                                             .title_sample_count = 4});
  REQUIRE(project != nullptr);
  CHECK(textures.GetTextureInfo(*project).title_sample_count == 1);
}

REX_TEST_CASE("the XD3D render size fits the picture into the window", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  SetRuntimeSetting("gpu.xd3d.render_size", "auto");
  Reset(device, 1280, 720);
  FrameTextureManager& textures = *device.texture_manager;
  constexpr xd3d::PixelSize kTitle{1280, 720};
  CHECK(textures.ComputeRenderSize(kTitle, {}) == kTitle);
  CHECK(textures.ComputeRenderSize(kTitle, {1920, 1200}) == xd3d::PixelSize{1920, 1080});
  SetRuntimeSetting("gpu.xd3d.present_aspect_ratio", "stretch");
  CHECK(textures.ComputeRenderSize(kTitle, {1920, 1200}) == xd3d::PixelSize{1920, 1200});
}

REX_TEST_CASE("the XD3D picture takes the aspect ratio and the size of the window", "[gpu]") {
  const TestWindow window;
  if (window.Get().type == rex::NativeWindow::Type::kNone) {
    SKIP("no window is available");
  }
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kTest);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  if (!renderer.GetDriver()->SetSurface(window.Get())) {
    SKIP("the graphics adapter cannot present to a window");
  }
  renderer.GetDriver()->ResizeSurface(256, 128);
  SetRuntimeSetting("gpu.xd3d.present_aspect_ratio", "auto");
  SetRuntimeSetting("gpu.xd3d.render_size", "auto");
  Reset(device, 1280, 720);
  CHECK(device.GetTextureManager().GetRenderSize() == xd3d::PixelSize{256, 128});
  BindTarget(device);
  std::future<void> swap = StartSwap(device);
  UnblockSwap(swap, device.GetPresentManager());
  CHECK(device.present_manager->presented_aspect == 2.0f);
  CHECK(device.present_manager->window == xd3d::PixelSize{256, 128});
}

REX_TEST_CASE("the XD3D driver refuses a window without a handle", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  using WindowType = rex::NativeWindow::Type;
  for (const WindowType type : {WindowType::kWin32, WindowType::kCocoa, WindowType::kWayland,
                                WindowType::kX11, WindowType::kAndroid}) {
    CHECK(Contains(renderer.GetDriver()->SetSurface({.type = type}), "no handle"));
  }
  renderer.GetDriver()->ResizeSurface(1920, 1200);
  CHECK(device.GetPresentManager().GetWindowSize() == xd3d::PixelSize{});
  CHECK(renderer.GetDriver()->SetSurface({}));
}

REX_TEST_CASE("a project changes the XD3D render size, aspect ratio and sample count", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  FrameTextureManager& textures = *device.texture_manager;
  textures.render_override = xd3d::PixelSize{2560, 1440};
  device.present_manager->aspect_override = 2.0f;
  Reset(device, 1280, 720);
  CHECK(textures.title == xd3d::PixelSize{1280, 720});
  CHECK(textures.GetRenderSize() == xd3d::PixelSize{2560, 1440});
  const rex::u32 frame = CreateSurfaceOf(device, 1280, 720);
  const rex::u32 scene = CreateSurfaceOf(device, 1024, 576);
  const rex::u32 multisampled = CreateSurfaceOf(device, kWidth, kHeight, 1);
  CHECK(GetInfo(device, frame).width == 2560);
  CHECK(GetInfo(device, scene).width == 2048);
  CHECK(GetInfo(device, scene).height == 1152);
  CHECK(GetInfo(device, scene).title_width == 1024);

  textures.render_override = xd3d::PixelSize{1280, 720};
  Swap(device);
  CHECK(GetInfo(device, scene).width == 1024);
  CHECK(GetInfo(device, frame).width == 1280);
  CHECK(device.present_manager->presented_aspect == 2.0f);

  textures.sample_override = 4;
  Swap(device);
  CHECK(GetInfo(device, scene).sample_count == 1);
  textures.RecreateRenderTargets();
  CHECK(GetInfo(device, scene).sample_count == 1);
  Swap(device);
  CHECK(GetInfo(device, scene).sample_count == 4);
  CHECK(GetInfo(device, frame).sample_count == 4);
  CHECK(GetInfo(device, multisampled).sample_count == 4);
  textures.sample_override = 1;
  textures.RecreateRenderTargets();
  Swap(device);
  CHECK(GetInfo(device, multisampled).sample_count == 1);
}

REX_TEST_CASE("the XD3D present aspect ratio uses the window of the render size", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  SetRuntimeSetting("gpu.xd3d.present_aspect_ratio", "auto");
  SetRuntimeSetting("gpu.xd3d.render_size", "auto");
  device.texture_manager->window_override = xd3d::PixelSize{800, 600};
  Reset(device, 1280, 720);
  CHECK(device.present_manager->window == xd3d::PixelSize{800, 600});
  CHECK(device.present_manager->presented_aspect == 800.0f / 600.0f);
  CHECK(device.GetTextureManager().GetRenderSize() == xd3d::PixelSize{800, 600});
}

REX_TEST_CASE("XD3D samples of a small target keep the depth test of a frame surface", "[gpu]") {
  ScalingRenderDevice device;
  device.texture_manager->scale = 1.0f;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  device.texture_manager->sample_override = 4;
  Reset(device, 2 * kWidth, 2 * kHeight);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 depth =
      device.GetTextureManager().CreateSurface(2 * kWidth, 2 * kHeight, kDepthFormat, 0, 0);
  REQUIRE(depth != 0);
  states.SetDepthStencilSurface(depth);
  CHECK(GetInfo(device, states.GetRenderTarget(0)).sample_count == 4);
  CHECK(GetInfo(device, depth).sample_count == 4);
  rex::xenos::reg::RB_DEPTHCONTROL control{};
  control.z_enable = 1;
  control.zfunc = rex::xenos::CompareFunction::kLess;
  device.GetRegisters()->depth_control = control.value;

  const auto draw = [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  // The draw is at depth 0, which is not less than a cleared depth of 0.
  device.GetDrawManager().Clear(0, {}, kClearDepth, 0, 0.0, 0, 0);
  CHECK(CountPixels(device, draw) == 0);
  device.GetDrawManager().Clear(0, {}, kClearDepth, 0, 1.0, 0, 0);
  CHECK(CountPixels(device, draw) == kTargetPixels);
}

REX_TEST_CASE("an XD3D surface starts with the content of the last surface at its EDRAM base",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  const auto count_white_pixels = [&](rex::u32 surface) {
    const rex::u32 texture = CreateColorTexture(device);
    states.SetRenderTarget(0, surface);
    ResolveTarget(device, texture);
    states.SetRenderTarget(0, target);
    states.SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  const rex::Result<rex::u32> parameters =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(parameters);
  *device.GetMemory().GetView().TranslateVirtual<rex::be_u32*>(*parameters) = 720;
  const auto create_surface = [&](rex::u32 height, rex::u32 surface_parameters) {
    const rex::u32 surface =
        device.GetTextureManager().CreateSurface(kWidth, height, kFormat, 0, surface_parameters);
    REQUIRE(surface != 0);
    return surface;
  };
  const auto create_white_surface = [&](rex::u32 surface_parameters) {
    const rex::u32 surface = create_surface(kHeight, surface_parameters);
    states.SetRenderTarget(0, surface);
    device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFFFFFFFF, 1.0, 0, 0);
    states.SetRenderTarget(0, target);
    return surface;
  };

  create_white_surface(*parameters);
  CHECK(count_white_pixels(create_surface(kHeight, *parameters)) == kTargetPixels);

  create_white_surface(*parameters);
  CHECK(count_white_pixels(create_surface(2 * kHeight, *parameters)) == 0);

  device.ReleaseResource(create_white_surface(*parameters));
  Swap(device);
  CHECK(count_white_pixels(create_surface(kHeight, *parameters)) == kTargetPixels);

  // Surfaces without parameters have no common base.
  create_white_surface(0);
  CHECK(count_white_pixels(create_surface(kHeight, 0)) == 0);
}

REX_TEST_CASE("a project selects the XD3D frame that the window shows", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  FramePresentManager& present = *device.present_manager;
  BindTarget(device);
  present.other =
      device.GetTextureManager().CreateHostTexture("picture", {.width = kWidth,
                                                               .height = kHeight,
                                                               .format = xd3d::HostFormat::kRGBA8,
                                                               .render_target = true});
  REQUIRE(present.other);
  NoInterrupts interrupts;

  ClearAndSwap(device);
  present.show = FramePresentManager::Show::kNothing;
  std::future<void> kept = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(kept.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(kept.wait_for(5s) == std::future_status::ready);
  UnblockSwap(kept, present);

  present.show = FramePresentManager::Show::kOther;
  std::future<void> shown = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(shown.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(shown.wait_for(5s) == std::future_status::ready);
  UnblockSwap(shown, present);
  CHECK(present.frames == 3);

  present.SetPresentationInterval(kImmediate);
  SwapTarget(device);
  CHECK(present.frames == 4);
  // A swap without a front texture shows no frame.
  Swap(device);
  CHECK(present.frames == 4);
}

REX_TEST_CASE("an XD3D surface keeps the EDRAM base and the exponent bias of the title", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* parameters = view.TranslateVirtual<rex::be_u32*>(*address);
  parameters[0] = 720;
  parameters[1] = 0;
  parameters[2] = static_cast<rex::u32>(-3);

  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kFormat, 0, *address);
  REQUIRE(surface != 0);
  CHECK(device.texture_manager->edram_base == 720u);
  CHECK(device.texture_manager->exponent_bias == -3);
  const auto* header = view.TranslateVirtual<const kernel_xd3d::SurfaceHeader*>(surface);
  const rex::u32 info = header->depth_info;
  CHECK((info & 0xFFF) == 720);
  CHECK(((info >> 20) & 0x3F) == 0x3D);

  device.texture_manager->edram_base.reset();
  device.texture_manager->exponent_bias = 0;
  device.GetTextureManager().RecreateRenderTargets();
  Swap(device);
  CHECK(device.texture_manager->edram_base == 720u);
  CHECK(device.texture_manager->exponent_bias == -3);

  parameters[0] = 0;
  CHECK(device.GetTextureManager().CreateSurface(kWidth, kHeight, kFormat, 0, *address) != 0);
  CHECK(device.texture_manager->edram_base == 0u);

  CreateSurfaceOf(device, kWidth, kHeight);
  CHECK_FALSE(device.texture_manager->edram_base.has_value());
  CHECK(device.texture_manager->exponent_bias == 0);
}

REX_TEST_CASE("a project gets the format of an XD3D surface without the other format bits",
              "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kFormat | kColorSwizzle, 0, 0);
  REQUIRE(surface != 0);
  CHECK(device.texture_manager->format == rex::xenos::TextureFormat::k_8_8_8_8);
  device.texture_manager->format = {};
  device.GetTextureManager().RecreateRenderTargets();
  Swap(device);
  CHECK(device.texture_manager->format == rex::xenos::TextureFormat::k_8_8_8_8);
}

REX_TEST_CASE("the header of an XD3D surface holds its EDRAM size in bytes", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::TextureManager& textures = device.GetTextureManager();
  constexpr auto kHalfFormat =
      static_cast<rex::u32>(rex::xenos::TextureFormat::k_16_16_16_16_FLOAT);
  const auto get_size = [&](rex::u32 format) {
    const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, format, 0, 0);
    REQUIRE(surface != 0);
    const auto* header =
        device.GetMemory().GetView().TranslateVirtual<const kernel_xd3d::SurfaceHeader*>(surface);
    return rex::u32{header->size};
  };

  CHECK(get_size(kFormat) == 2 * 5120);
  CHECK(get_size(kHalfFormat) == 4 * 5120);
  CHECK(textures.GetSurfaceSize(1280, 720, kFormat, 0) == 720);
  CHECK(textures.GetSurfaceSize(1280, 720, kFormat, 1) == 1440);
  CHECK(textures.GetSurfaceSize(1280, 720, kFormat, 2) == 2880);
}

REX_TEST_CASE("the number and the size of XD3D surfaces have no EDRAM limit", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  constexpr rex::u32 kFourSamples = 2;
  constexpr auto kHalfFormat =
      static_cast<rex::u32>(rex::xenos::TextureFormat::k_16_16_16_16_FLOAT);
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 first = textures.CreateSurface(1280, 720, kHalfFormat, kFourSamples, 0);
  const rex::u32 second = textures.CreateSurface(1280, 720, kHalfFormat, kFourSamples, 0);
  CHECK(first != 0);
  CHECK(second != 0);
  CHECK(textures.GetHostTexture(first) != textures.GetHostTexture(second));
  CHECK(GetEdramBase(device, second) == 0);

  // A second release of a surface gives it to one later surface only.
  device.ReleaseResource(first);
  device.DestroyResource(first);
  const rex::u32 third = textures.CreateSurface(1280, 720, kHalfFormat, kFourSamples, 0);
  const rex::u32 fourth = textures.CreateSurface(1280, 720, kHalfFormat, kFourSamples, 0);
  CHECK(textures.GetHostTexture(third) != textures.GetHostTexture(fourth));
}

REX_TEST_CASE("an XD3D surface shows the picture of a released one with its size", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const auto create = [&](rex::u32 format) {
    return device.GetTextureManager().CreateSurface(kWidth, kHeight, format, 0, 0);
  };

  SECTION("the same surface without a swap") {
    const rex::u32 first = create(kColorFormat);
    ClearSurface(device, first, kGreenClear);
    device.ReleaseResource(first);
    CHECK(texels.CountResolved(create(kColorFormat), kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("the same surface after a swap") {
    const rex::u32 first = create(kColorFormat);
    ClearSurface(device, first, kGreenClear);
    device.ReleaseResource(first);
    Swap(device);
    CHECK(texels.CountResolved(create(kColorFormat), kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("the same surface after a smaller one") {
    const rex::u32 first = create(kColorFormat);
    ClearSurface(device, first, kGreenClear);
    device.ReleaseResource(first);
    const rex::u32 smaller =
        device.GetTextureManager().CreateSurface(kWidth, kHeight / 2, kColorFormat, 0, 0);
    REQUIRE(smaller != 0);
    ClearSurface(device, smaller, kRedClear);
    device.ReleaseResource(smaller);
    CHECK(texels.CountResolved(create(kColorFormat), kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("a bound surface becomes the new one") {
    const rex::u32 first = create(kColorFormat);
    device.GetStateManager().SetRenderTarget(0, first);
    device.ReleaseResource(first);
    const rex::u32 second = create(kColorFormat);
    CHECK(device.GetStateManager().GetHostRenderTarget(0) ==
          device.GetTextureManager().GetHostTexture(second));
  }
  SECTION("a pending resolve keeps the picture of the released surface") {
    const rex::u32 first = create(kColorFormat);
    const rex::u32 texture = texels.CreateTexture(kWidth, kHeight);
    ClearSurface(device, first, kGreenClear);
    ResolveTarget(device, texture);
    device.ReleaseResource(first);
    ClearSurface(device, create(kColorFormat), kRedClear);
    CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("a pending resolve keeps its picture after a smaller surface") {
    const rex::u32 first = create(kColorFormat);
    const rex::u32 texture = texels.CreateTexture(kWidth, kHeight);
    ClearSurface(device, first, kGreenClear);
    ResolveTarget(device, texture);
    device.ReleaseResource(first);
    const rex::u32 smaller =
        device.GetTextureManager().CreateSurface(kWidth, kHeight / 2, kColorFormat, 0, 0);
    REQUIRE(smaller != 0);
    ClearSurface(device, smaller, kRedClear);
    CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("a surface that is not used for many swaps is destroyed") {
    constexpr int kUnusedSwaps = 902;
    const rex::u32 first = create(kColorFormat);
    ClearSurface(device, first, kGreenClear);
    device.GetStateManager().SetRenderTarget(0, 0);
    device.ReleaseResource(first);
    for (int i = 0; i < kUnusedSwaps; ++i) {
      Swap(device);
    }
    CHECK(texels.CountResolved(create(kColorFormat), kNoColor, kWidth, kHeight) == kTargetPixels);
  }
}

REX_TEST_CASE("an XD3D surface starts with the picture of a released one with other samples",
              "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::StateManager& states = device.GetStateManager();
  constexpr rex::u32 kTwoSamples = 1;
  const auto create_with_samples = [&](rex::u32 host_samples, rex::u32 multisample) {
    device.texture_manager->sample_override = host_samples;
    const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kColorFormat, multisample, 0);
    REQUIRE(surface != 0);
    return surface;
  };
  const auto release_filled = [&](rex::u32 color) {
    const rex::u32 scene = create_with_samples(4, kTwoSamples);
    REQUIRE(GetInfo(device, scene).sample_count == 4);
    ClearSurface(device, scene, color);
    device.ReleaseResource(scene);
  };

  SECTION("in each frame, after a smaller surface") {
    for (const auto& [clear, color] :
         {std::pair{kGreenClear, kGreen}, std::pair{kRedClear, kRed}}) {
      release_filled(clear);
      const rex::u32 smaller = textures.CreateSurface(kWidth, kHeight / 2, kColorFormat, 0, 0);
      REQUIRE(smaller != 0);
      ClearSurface(device, smaller, 0);
      device.ReleaseResource(smaller);
      const rex::u32 merged = create_with_samples(1, 0);
      CHECK(texels.CountResolved(merged, color, kWidth, kHeight) == kTargetPixels);
      device.ReleaseResource(merged);
      Swap(device);
    }
  }
  SECTION("a draw without the alpha keeps the alpha of the picture") {
    constexpr rex::u32 kColorsWithoutAlpha = 7;
    constexpr Color kWhite{1.0f, 1.0f, 1.0f, 1.0f};
    release_filled(kRedClear);
    const rex::u32 merged = create_with_samples(1, 0);
    states.SetRenderTarget(0, merged);
    SetTitleViewport(device, 0, 0, kWidth, kHeight);
    SetHostPixelShader(device, GetDrawShaders().GetPixelShader());
    rex::xenos::reg::RB_BLENDCONTROL blend{};
    blend.color_srcblend = rex::xenos::BlendFactor::kOne;
    blend.alpha_srcblend = rex::xenos::BlendFactor::kOne;
    device.GetRegisters()->blend_control0 = blend.value;
    device.GetRegisters()->color_mask = kColorsWithoutAlpha;
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    device.GetRegisters()->color_mask = 0xF;
    CHECK(texels.CountResolved(merged, kWhite, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("a later surface leaves the picture until it is copied") {
    release_filled(kGreenClear);
    const rex::u32 merged = create_with_samples(1, 0);
    ClearSurface(device, create_with_samples(4, kTwoSamples), kRedClear);
    CHECK(texels.CountResolved(merged, kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("texels of the project replace the picture") {
    constexpr Color kWhite{1.0f, 1.0f, 1.0f, 1.0f};
    release_filled(kGreenClear);
    const rex::u32 merged = create_with_samples(1, 0);
    xd3d::HostTexture* texture = textures.GetHostTexture(merged);
    REQUIRE(texture);
    const std::vector<std::byte> white(size_t{4} * kWidth * kHeight, std::byte{0xFF});
    textures.WriteHostTexture(*texture, 0, 0, white, 4 * kWidth);
    CHECK(texels.CountResolved(merged, kWhite, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("a full clear replaces the picture") {
    release_filled(kGreenClear);
    const rex::u32 merged = create_with_samples(1, 0);
    ClearSurface(device, merged, kRedClear);
    CHECK(texels.CountResolved(merged, kRed, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("a resolve before the first draw") {
    release_filled(kGreenClear);
    const rex::u32 merged = create_with_samples(1, 0);
    const rex::u32 texture = texels.CreateTexture(kWidth, kHeight);
    states.SetRenderTarget(0, merged);
    ResolveTarget(device, texture);
    ClearSurface(device, create_with_samples(4, kTwoSamples), kRedClear);
    CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("a draw without a color write gives no picture") {
    const rex::u32 unwritten = create_with_samples(2, kTwoSamples);
    release_filled(kGreenClear);
    states.SetRenderTarget(0, unwritten);
    device.GetRegisters()->color_mask = 0;
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    device.GetRegisters()->color_mask = 0xF;
    device.ReleaseResource(unwritten);
    CHECK(texels.CountResolved(create_with_samples(1, 0), kGreen, kWidth, kHeight) ==
          kTargetPixels);
  }
  SECTION("a refresh destroys the released surfaces") {
    release_filled(kGreenClear);
    Swap(device);
    device.texture_manager->sample_override.reset();
    textures.RecreateRenderTargets();
    Swap(device);
    CHECK(texels.CountResolved(create_with_samples(4, kTwoSamples), kNoColor, kWidth, kHeight) ==
          kTargetPixels);
  }
}

REX_TEST_CASE("XD3D surfaces with equal host samples share a released one", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  device.texture_manager->sample_override = 1;
  constexpr rex::u32 kTwoSamples = 1;
  const rex::u32 first = CreateSurfaceOf(device, kWidth, kHeight, kTwoSamples);
  const xd3d::HostTexture* texture = device.GetTextureManager().GetHostTexture(first);
  device.ReleaseResource(first);
  CHECK(device.GetTextureManager().GetHostTexture(CreateSurfaceOf(device, kWidth, kHeight)) ==
        texture);
}

REX_TEST_CASE("a new XD3D depth surface starts at the far depth", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  CHECK(CountTargetPixels(device) == kTargetPixels);
}

REX_TEST_CASE("an XD3D surface at a base takes the picture that is drawn after its creation",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const rex::u32 first = CreateSurfaceAt(device, 0, kWidth, kHeight);
  const rex::u32 second = CreateSurfaceAt(device, 0, kWidth, kHeight);
  const rex::u32 other = CreateSurfaceAt(device, 100, kWidth, kHeight);
  ClearSurface(device, first, kGreenClear);
  CHECK(texels.CountResolved(second, kGreen, kWidth, kHeight) == kTargetPixels);
  CHECK(texels.CountResolved(other, kNoColor, kWidth, kHeight) == kTargetPixels);
}

REX_TEST_CASE("XD3D draws to a surface that the title built in its own memory", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const rex::u32 surface = AllocateTitleHeader(device);
  WriteTitleSurface(device, surface, 0, kWidth, kHeight);
  xd3d::TextureManager& textures = device.GetTextureManager();
  const auto* header =
      device.GetMemory().GetView().TranslateVirtual<const kernel_xd3d::SurfaceHeader*>(surface);

  ClearSurface(device, surface, kGreenClear);
  CHECK(texels.CountResolved(surface, kGreen, kWidth, kHeight) == kTargetPixels);

  SECTION("a surface of the renderer at the same place takes the picture") {
    CHECK(texels.CountResolved(CreateSurfaceAt(device, 0, kWidth, kHeight), kGreen, kWidth,
                               kHeight) == kTargetPixels);
  }
  SECTION("a header with another size makes another surface") {
    WriteTitleSurface(device, surface, 0, kWidth, 2 * kHeight);
    xd3d::HostTexture* changed = textures.GetHostTexture(surface);
    REQUIRE(changed);
    CHECK(textures.GetTextureInfo(*changed).height == 2 * kHeight);
    ClearSurface(device, surface, kGreenClear);
    CHECK(texels.CountResolved(surface, kGreen, kWidth, 2 * kHeight) == 2 * kTargetPixels);
  }
  SECTION("a destroyed surface is not the next surface of the renderer") {
    device.DestroyResource(surface);
    CHECK(header->resource.reference_count == 1);
    CHECK(CreateSurfaceAt(device, 0, kWidth, kHeight) != surface);
    Swap(device);
    CHECK(textures.GetHostTexture(surface) != nullptr);
  }
  SECTION("a header that is no surface any more has no texture") {
    WriteTitleSurface(device, surface, 0, kWidth, kHeight);
    device.GetMemory()
        .GetView()
        .TranslateVirtual<kernel_xd3d::SurfaceHeader*>(surface)
        ->resource.common = 1;
    CHECK(textures.GetHostTexture(surface) == nullptr);
  }
}

REX_TEST_CASE("an XD3D surface of the title shares the picture at its EDRAM base in each frame",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const rex::u32 title = AllocateTitleHeader(device);
  WriteTitleSurface(device, title, 0, kWidth, kHeight);
  const rex::u32 back_buffer = CreateSurfaceAt(device, 0, kWidth, kHeight);
  for (int frame = 0; frame < 2; ++frame) {
    CAPTURE(frame);
    ClearSurface(device, back_buffer, kRedClear);
    ClearSurface(device, title, kGreenClear);
    CHECK(texels.CountResolved(back_buffer, kGreen, kWidth, kHeight) == kTargetPixels);
    ClearSurface(device, back_buffer, kRedClear);
    CHECK(texels.CountResolved(title, kRed, kWidth, kHeight) == kTargetPixels);
  }

  // The title destroys its surface and sets the header again.
  device.DestroyResource(title);
  Swap(device);
  ClearSurface(device, back_buffer, kRedClear);
  ClearSurface(device, title, kGreenClear);
  CHECK(texels.CountResolved(back_buffer, kGreen, kWidth, kHeight) == kTargetPixels);
  ClearSurface(device, back_buffer, kRedClear);
  CHECK(texels.CountResolved(title, kRed, kWidth, kHeight) == kTargetPixels);
}

REX_TEST_CASE("an XD3D surface takes the picture of a pooled surface of the title", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const rex::u32 title = AllocateTitleHeader(device);
  WriteTitleSurface(device, title, 0, kWidth, kHeight);
  const rex::u32 back_buffer = CreateSurfaceAt(device, 0, kWidth, kHeight);
  ClearSurface(device, back_buffer, kRedClear);
  ClearSurface(device, title, kGreenClear);

  SECTION("the header gets another base") {
    WriteTitleSurface(device, title, 100, kWidth, kHeight);
    device.GetStateManager().SetRenderTarget(0, title);
    CHECK(texels.CountResolved(back_buffer, kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("the title destroys its surface") {
    device.DestroyResource(title);
    Swap(device);
    CHECK(texels.CountResolved(back_buffer, kGreen, kWidth, kHeight) == kTargetPixels);
  }
}

REX_TEST_CASE("XD3D keeps a surface of the title that it sets again before the swap", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const rex::u32 title = AllocateTitleHeader(device);
  WriteTitleSurface(device, title, 0, kWidth, kHeight);
  ClearSurface(device, title, kRedClear);
  device.DestroyResource(title);

  rex::u32 base = 0;
  SECTION("with the same header") {}
  SECTION("with another base") {
    base = 100;
  }
  WriteTitleSurface(device, title, base, kWidth, kHeight);
  device.GetStateManager().SetRenderTarget(0, title);
  Swap(device);
  device.GetDrawManager().Clear(0, {}, kClearTarget, kGreenClear, 1.0, 0, 0);
  CHECK(texels.CountResolved(title, kGreen, kWidth, kHeight) == kTargetPixels);
}

REX_TEST_CASE("XD3D keeps a texture whose header replaces a destroyed surface before the swap",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const rex::u32 title = AllocateTitleHeader(device);
  WriteTitleSurface(device, title, 0, kWidth, kHeight);
  ClearSurface(device, title, kRedClear);
  device.DestroyResource(title);

  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  *view.TranslateVirtual<kernel_xd3d::TextureHeader*>(title) =
      *view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(CreateColorTexture(device));
  device.GetStateManager().SetTexture(0, title, 0);
  Swap(device);
  CHECK(device.GetStateManager().GetTexture(0) == title);
}

REX_TEST_CASE("an XD3D surface with more samples has the pixels of a larger one as its samples",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  constexpr rex::u32 kFourSamples = 2;
  const rex::u32 large = AllocateTitleHeader(device);
  const rex::u32 small = AllocateTitleHeader(device);
  WriteTitleSurface(device, large, 0, 2 * kWidth, 2 * kHeight);
  WriteTitleSurface(device, small, 0, kWidth, kHeight, kFourSamples);
  const kernel_xd3d::Rect column{.left = 0, .top = 0, .right = 1, .bottom = 2 * kHeight};
  for (int frame = 0; frame < 2; ++frame) {
    CAPTURE(frame);
    ClearSurface(device, large, frame == 0 ? kGreenClear : kRedClear);
    device.GetDrawManager().Clear(
        1, rex::memory::MappedPtr<const kernel_xd3d::Rect>::FromHost(&column), kClearTarget,
        frame == 0 ? kRedClear : kGreenClear, 1.0, 0, 0);
    const Color& color = frame == 0 ? kGreen : kRed;
    CHECK(texels.CountResolved(small, color, kWidth, kHeight) == kTargetPixels - kHeight);
    CHECK(texels.CountResolved(small, {0.5f, 0.5f, 0.0f, 1.0f}, kWidth, kHeight) == kHeight);
  }
}

REX_TEST_CASE("an XD3D resolve to a texture of integers stores the color as a part of the largest",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  std::optional<TexelCounter> texels;
  std::optional<TitleTexture> texture;
  const auto attach = [&](const rex::xenos::ShaderCache& (*cache)()) {
    library.image.shader_cache = cache;
    renderer.RequireAttach(library);
    texels.emplace(device);
    texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  };
  xd3d::TextureManager& textures = device.GetTextureManager();
  const auto set_header = [&](bool integer, rex::xenos::TextureSign sign) {
    ChangeHeader(*texture, [&](rex::xenos::TextureFetch& fetch) {
      fetch.format = rex::xenos::TextureFormat::k_16_16_16_16;
      fetch.num_format = integer ? 1 : 0;
      fetch.exp_adjust = -11;
      fetch.sign_x = sign;
    });
  };
  const auto count = [&](const Color& surface_color, rex::i32 exponent, const Color& expected) {
    const rex::u32 surface = textures.CreateSurface(
        kWidth, kHeight, static_cast<rex::u32>(rex::xenos::TextureFormat::k_16_16_16_16_FLOAT), 0,
        0);
    REQUIRE(surface != 0);
    xd3d::HostTexture* const host = textures.GetHostTexture(surface);
    REQUIRE(host);
    textures.ClearTexture(*host,
                          {surface_color[0], surface_color[1], surface_color[2], surface_color[3]});
    device.GetStateManager().SetRenderTarget(0, surface);
    textures.Resolve(static_cast<rex::u32>(exponent) << 26, {}, texture->address, {}, 0, 0, {}, 1.0,
                     0, 0);
    return texels->Count(texture->address, expected, kWidth, kHeight);
  };
  constexpr rex::i32 kExponent = 11;
  constexpr rex::f32 kPart = 2048.0f / 65535.0f;

  SECTION("a layout with the value rows") {
    attach(&GetValueRowCache);
    for (const auto sign :
         {rex::xenos::TextureSign::kUnsigned, rex::xenos::TextureSign::kUnsignedBiased}) {
      CAPTURE(static_cast<rex::u32>(sign));
      set_header(true, sign);
      CHECK(count({2.0f, 0.5f, 8.0f, 32.0f}, kExponent,
                  {2.0f * kPart, 0.5f * kPart, 8.0f * kPart, 1.0f}) == kTargetPixels);
      // The integers have 16 bits and no sign.
      CHECK(count({64.0f, -1.0f, 16.0f, 0.0f}, kExponent, {1.0f, 0.0f, 16.0f * kPart, 0.0f}) ==
            kTargetPixels);
      set_header(false, sign);
      CHECK(count({3.0f, 1.0f, 2.0f, 4.0f}, -2, {0.75f, 0.25f, 0.5f, 1.0f}) == kTargetPixels);
    }
  }

  SECTION("a layout without the value rows") {
    attach(&GetDrawShaderCache);
    set_header(true, rex::xenos::TextureSign::kUnsigned);
    CHECK(count({3.0f, 1.0f, 2.0f, 4.0f}, -2, {0.75f, 0.25f, 0.5f, 1.0f}) == kTargetPixels);
    CHECK(count({2.0f, 0.5f, 8.0f, 32.0f}, -5, {0.0625f, 0.015625f, 0.25f, 1.0f}) == kTargetPixels);
  }
}

REX_TEST_CASE("an XD3D resolve applies the exponent bias of the surface", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const rex::u32 parameters = AllocateTitleHeader(device);
  auto* const words = device.GetMemory().GetView().TranslateVirtual<rex::be_u32*>(parameters);
  words[0] = 100;
  words[2] = 1;
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kColorFormat, 0, parameters);
  REQUIRE(surface != 0);
  constexpr rex::u32 kQuarterClear = 0x40404040;
  ClearSurface(device, surface, kQuarterClear);
  constexpr rex::f32 kHalf = 128.0f / 255.0f;
  CHECK(texels.CountResolved(surface, {kHalf, kHalf, kHalf, kHalf}, kWidth, kHeight) ==
        kTargetPixels);
}

REX_TEST_CASE("an XD3D surface with other samples does not take the memory of a released one",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  const rex::u32 first = CreateSurfaceOf(device, kWidth, kHeight);
  const rex::u32 index = GetSurfaceIndex(device, first);
  device.ReleaseResource(first);
  Swap(device);

  constexpr rex::u32 kFourSamples = 2;
  const rex::u32 second = CreateSurfaceOf(device, kWidth, kHeight, kFourSamples);
  CHECK(GetSurfaceIndex(device, second) != index);
}

REX_TEST_CASE("a draw reads an unchanged XD3D resolve without a copy", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  xd3d::StateManager& states = device.GetStateManager();
  const int& copies = device.texture_manager->resolve_copies;
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  const rex::u32 texture = texels.CreateTexture(kWidth, kHeight);
  ClearSurface(device, surface, kGreenClear);
  ResolveTarget(device, texture);
  CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
  CHECK(copies == 0);

  // A bound source is copied, even when the draw does not write to it.
  states.SetRenderTarget(0, surface);
  states.SetTexture(0, texture, 0);
  device.GetRegisters()->color_mask = 0;
  CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  device.GetRegisters()->color_mask = 0xF;
  CHECK(copies == 1);
  ClearSurface(device, surface, kRedClear);
  CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
  CHECK(copies == 1);
}

REX_TEST_CASE("a project uses the textures of an XD3D draw while it fills the constants", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  const rex::u32 texture = texels.CreateTexture(kWidth, kHeight);
  ClearSurface(device, surface, kGreenClear);
  ResolveTarget(device, texture);
  xd3d::HostTexture* source = textures.GetHostTexture(surface);
  xd3d::HostTexture* resolved = textures.GetHostTexture(texture);
  REQUIRE(source);
  REQUIRE(resolved);

  SECTION("the index of a resolved texture") {
    device.draw_manager->fill_constants = [&](std::span<std::byte>) {
      const rex::u32 index = textures.GetTextureIndex(*resolved, xd3d::TextureDimension::k2D);
      CHECK(index != 0);
      CHECK(index == textures.GetTextureIndex(*source, xd3d::TextureDimension::k2D));
    };
    CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("new content of the resolved surface") {
    device.draw_manager->fill_constants = [&](std::span<std::byte>) {
      textures.ClearTexture(*source, {1.0f, 0.0f, 0.0f, 1.0f});
    };
    CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
  }
  SECTION("new content of the resolved texture") {
    device.draw_manager->fill_constants = [&](std::span<std::byte>) {
      textures.ClearTexture(*resolved, {1.0f, 0.0f, 0.0f, 1.0f});
    };
    CHECK(texels.Count(texture, kRed, kWidth, kHeight) == kTargetPixels);
  }
}

REX_TEST_CASE("an XD3D resolve of a smaller surface keeps the rest of the last resolve", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const rex::u32 texture = texels.CreateTexture(kWidth, 2 * kHeight);
  ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, 2 * kHeight), kGreenClear);
  ResolveTarget(device, texture);
  ClearSurface(device, CreateSurfaceAt(device, 100, kWidth, kHeight), kRedClear);
  ResolveTarget(device, texture);

  CHECK(texels.Count(texture, kRed, kWidth, 2 * kHeight) == kTargetPixels);
  CHECK(texels.Count(texture, kGreen, kWidth, 2 * kHeight) == kTargetPixels);
}

REX_TEST_CASE("an XD3D resolve to a texture with another view of its texels is copied", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const int& copies = device.texture_manager->resolve_copies;
  constexpr rex::u32 kGammaColors = 0x3Fu << 9;
  constexpr rex::u32 kReversedSwizzle = 0x60Au << 18;
  const auto create = [&](rex::u32 format) {
    const rex::u32 surface =
        device.GetTextureManager().CreateSurface(kWidth, kHeight, format, 0, 0);
    REQUIRE(surface != 0);
    ClearSurface(device, surface, kGreenClear);
    return surface;
  };

  SECTION("another component order") {
    CHECK(texels.CountResolved(create(kColorFormat), kGreen, kWidth, kHeight,
                               kFormat | kReversedSwizzle) == kTargetPixels);
    CHECK(copies == 1);
  }
  SECTION("the first resolve of a gamma surface") {
    const rex::u32 surface = create(kColorFormat | kGammaColors);
    const rex::u32 texture = texels.CreateTexture(kWidth, kHeight);
    ResolveTarget(device, texture);
    CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
    CHECK(copies == 1);
    device.GetStateManager().SetRenderTarget(0, surface);
    ResolveTarget(device, texture);
    CHECK(texels.Count(texture, kGreen, kWidth, kHeight) == kTargetPixels);
    CHECK(copies == 1);
  }
}

REX_TEST_CASE("an XD3D texture keeps red and blue for each component order", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  using Format = rex::xenos::TextureFormat;
  // The alpha is 1 in both orders.
  constexpr rex::u32 kForwardOrder = 0xA88u << 18;
  constexpr rex::u32 kReversedOrder = 0xA0Au << 18;
  const auto word = [](Format format) { return static_cast<rex::u32>(format); };

  SECTION("a resolve") {
    constexpr rex::u32 kFourSamples = 2;
    for (const rex::u32 multisample : {0u, kFourSamples}) {
      for (const rex::u32 surface_format :
           {kFormat | kForwardOrder, word(Format::k_2_10_10_10_FLOAT_EDRAM) | kForwardOrder,
            word(Format::k_2_10_10_10_AS_16_16_16_16) | kReversedOrder}) {
        const rex::u32 surface =
            CreateSurfaceAt(device, 0, kWidth, kHeight, surface_format, multisample);
        ClearSurface(device, surface, kRedClear);
        for (const Format format :
             {Format::k_2_10_10_10, Format::k_2_10_10_10_AS_16_16_16_16, Format::k_5_6_5,
              Format::k_10_11_11, Format::k_16_16_16_16_FLOAT}) {
          for (const rex::u32 order : {kForwardOrder, kReversedOrder}) {
            CAPTURE(multisample, surface_format, word(format), order);
            CHECK(texels.CountResolved(surface, kRed, kWidth, kHeight, word(format) | order) ==
                  kTargetPixels);
          }
        }
        device.ReleaseResource(surface);
      }
    }
  }
  SECTION("a resolve to a texture whose order the title changed") {
    const rex::u32 surface = CreateSurfaceAt(device, 0, kWidth, kHeight);
    ClearSurface(device, surface, kRedClear);
    for (const rex::u32 order : {kForwardOrder, kReversedOrder}) {
      CAPTURE(order);
      const rex::u32 texture = texels.CreateTexture(kWidth, kHeight, kFormat | order);
      const TitleTexture changed{
          .address = texture,
          .header =
              device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture),
          .texels = {}};
      ChangeHeader(changed, [&](rex::xenos::TextureFetch& fetch) {
        fetch.swizzle = (kForwardOrder ^ kReversedOrder ^ order) >> 18;
      });
      device.GetStateManager().SetRenderTarget(0, surface);
      ResolveTarget(device, texture);
      CHECK(texels.Count(texture, kRed, kWidth, kHeight) == kTargetPixels);
    }
  }
  SECTION("texels of the title") {
    struct RedTexel {
      Format format;
      rex::u32 order;
      rex::u32 texel;
    };
    for (const RedTexel& red : {RedTexel{Format::k_2_10_10_10, kForwardOrder, 0x3FF},
                                RedTexel{Format::k_2_10_10_10, kReversedOrder, 0x3FFu << 20},
                                RedTexel{Format::k_5_6_5, kForwardOrder, 0x001F001F},
                                RedTexel{Format::k_5_6_5, kReversedOrder, 0xF800F800},
                                RedTexel{Format::k_10_11_11, kForwardOrder, 0x7FF},
                                RedTexel{Format::k_10_11_11, kReversedOrder, 0x3FFu << 22}}) {
      CAPTURE(word(red.format), red.order);
      constexpr rex::u32 kEndian8In32 = 2u << 6;
      const rex::u32 texture =
          texels.CreateTexture(kWidth, kHeight, word(red.format) | red.order | kEndian8In32);
      kernel_xd3d::LockedRect rect{};
      device.GetTextureManager().LockRect(
          texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
      REQUIRE(rect.bits != 0);
      const std::span words(device.GetMemory().GetView().TranslateVirtual<rex::be_u32*>(rect.bits),
                            static_cast<size_t>(rex::i32{rect.pitch}) / 4 * kHeight);
      std::ranges::fill(words, rex::be_u32(red.texel));
      device.UnlockDeviceResource(texture, 0, 0);
      CHECK(texels.Count(texture, kRed, kWidth, kHeight) == kTargetPixels);
    }
  }
}

REX_TEST_CASE("XD3D surfaces at one EDRAM base keep the picture that was drawn to them", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  const rex::u32 first = CreateSurfaceAt(device, 0, kWidth, kHeight);
  const rex::u32 second = CreateSurfaceAt(device, 0, kWidth, kHeight);
  ClearSurface(device, first, kGreenClear);
  const rex::u32 resolved = texels.CreateTexture(kWidth, kHeight);
  ResolveTarget(device, resolved);
  ClearSurface(device, second, kRedClear);
  CHECK(texels.Count(resolved, kGreen, kWidth, kHeight) == kTargetPixels);
  CHECK(texels.CountResolved(first, kGreen, kWidth, kHeight) == kTargetPixels);
  CHECK(texels.CountResolved(second, kRed, kWidth, kHeight) == kTargetPixels);

  // A released surface keeps its picture while a surface of another size is drawn at the base.
  device.ReleaseResource(second);
  ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, 2 * kHeight), kGreenClear);
  const rex::u32 third = CreateSurfaceAt(device, 0, kWidth, kHeight);
  CHECK(texels.CountResolved(third, kRed, kWidth, kHeight) == kTargetPixels);
}

REX_TEST_CASE("the XD3D renderer counts the references of its device", "[gpu]") {
  UninitializeCountingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const SetupTitleImage library;
  renderer.RequireAttach(library);
  AllocateDevice(device);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  REQUIRE(device.InitializeHardwareDevice(nullptr) == 1);

  CHECK(device.AddReference() == 2);
  CHECK(device.ReleaseReference() == 1);
  CHECK(device.uninitialized == 0);
  CHECK(device.ReleaseReference() == 0);
  CHECK(device.ReleaseReference() == 0);
  CHECK(device.uninitialized == 1);
}

REX_TEST_CASE("a failed XD3D hardware initialization leaves one reference to release", "[gpu]") {
  UninitializeCountingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  REQUIRE(device.InitializeHardwareDevice(nullptr) == 0);

  CHECK(device.ReleaseReference() == 0);
  CHECK(device.uninitialized == 1);
}

REX_TEST_CASE("the XD3D renderer leaves the device without an owner thread", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const SetupTitleImage library;
  renderer.RequireAttach(library);
  AllocateDevice(device);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  g_ownership_acquired = 0;
  g_ownership_released = 0;

  REQUIRE(device.InitializeHardwareDevice(nullptr) == 1);
  CHECK(g_ownership_released == 1);
  device.AcquireThreadOwnership();
  device.ReleaseThreadOwnership();

  CHECK(g_ownership_acquired == 0);
  CHECK(g_ownership_released == 1);
}

REX_TEST_CASE("the XD3D renderer gives the title a command ring that nothing reads", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const SetupTitleImage library;
  renderer.RequireAttach(library);
  AllocateDevice(device);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  CHECK(device.KickOff() == 0);
  REQUIRE(device.InitializeHardwareDevice(nullptr) == 1);

  auto* ring = device.GetMemory().GetView().TranslateVirtual<rex::be_u32*>(
      device.GetDeviceAddress() + kRingBufferOffset);
  const rex::u32 start = ring[0];
  CHECK(start != 0);
  CHECK(ring[2] > start);
  CHECK(ring[1] > ring[2]);

  // The title asks for a new part of the ring when it is behind the last word.
  ring[0] = ring[2] + 4;
  CHECK(device.KickOff() == start);
  CHECK(ring[0] == start);

  const rex::Result<rex::u32> size =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(size);
  REQUIRE(device.GetMemory().Store(*size, rex::be_u32(0x100000)));
  CHECK(device.AllocateRingBuffer(0, *size, 0) == 0);

  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  CHECK(view.TryTranslateVirtual<const rex::be_u32*>(start) != nullptr);
  renderer.Detach();
  CHECK(view.TryTranslateVirtual<const rex::be_u32*>(start) == nullptr);
}

REX_TEST_CASE("XD3D Present shows the back buffer and counts one swap", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const SetupTitleImage library;
  renderer.RequireAttach(library);
  AllocateDevice(device);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  const rex::u32 back_buffer = BindTarget(device);
  REQUIRE(device.InitializeHardwareDevice(nullptr) == 1);
  FramePresentManager& present = *device.present_manager;
  present.SetPresentationInterval(kImmediate);
  BindTarget(device);
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF00FF00, 1.0, 0, 0);

  present.Present();

  CHECK(present.GetSwapCount() == 1);
  CHECK(present.frames == 1);
  CHECK(present.given == device.GetTextureManager().GetHostTexture(back_buffer));
  CHECK(device.GetStateManager().GetHostRenderTarget(0) == present.given);
}

REX_TEST_CASE("an XD3D command callback runs once with its context", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  rex::kernel::FunctionDispatcher& dispatcher =
      rex::kernel::GetFunctionDispatcher(renderer.GetRuntime());
  constexpr rex::u32 kCodeBase = 0x8F000000;
  REQUIRE(dispatcher.InitializeFunctionTable(kCodeBase, 0x10000, kCodeBase, 0x100000,
                                             /*is_entrypoint=*/true));
  const rex::u32 callback = dispatcher.AllocateThunk(&RecordCallbackContext, 0);
  REQUIRE(callback != 0);
  g_callback_contexts.clear();

  device.GetPresentManager().InsertCallback(1, callback, 0x1234);
  device.GetPresentManager().InsertCallback(1, 0, 0x5678);

  CHECK(g_callback_contexts == std::vector<rex::u32>{0x1234});
}

REX_TEST_CASE("an XD3D lock that reaches the title skips the cache invalidation", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const OriginalsTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  constexpr rex::u32 kReadOnly = 0x10;
  constexpr rex::u32 kNoInvalidation = 0x2;
  kernel_xd3d::LockedRect rect{};
  kernel_xd3d::LockedBox box{};
  const auto locked_rect = rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect);
  g_lock_flags = {};

  xd3d::TextureManager& textures = device.GetTextureManager();
  textures.LockSurface(*address, locked_rect, {}, kReadOnly);
  textures.LockRect(*address, 0, locked_rect, {}, kReadOnly);
  textures.LockBox(*address, 0, rex::memory::MappedPtr<kernel_xd3d::LockedBox>::FromHost(&box), {},
                   kReadOnly);
  device.GetBufferManager().LockVertexBuffer(*address, 0, 0, kReadOnly);
  device.GetBufferManager().LockIndexBuffer(*address, 0, 0, kReadOnly);

  CHECK(g_lock_flags.surface == (kReadOnly | kNoInvalidation));
  CHECK(g_lock_flags.texture == (kReadOnly | kNoInvalidation));
  CHECK(g_lock_flags.box == (kReadOnly | kNoInvalidation));
  CHECK(g_lock_flags.vertex == (kReadOnly | kNoInvalidation));
  CHECK(g_lock_flags.index == (kReadOnly | kNoInvalidation));
}

REX_TEST_CASE("the XD3D renderer loads a texture at the physical address in the title header",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const rex::u32 source = CreateColorTexture(device);
  const rex::Result<rex::u32> address = device.GetMemory().Allocate(
      0x10000, 0x10000, rex::kernel::GuestProtect::kReadWrite, rex::kernel::GuestHeap::kPhysical);
  REQUIRE(address);
  REQUIRE(*address >= 0xA0000000);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel_xd3d::TextureHeader*>(*address);
  *header = *view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(source);
  header->fetch[1] = header->fetch[1] | (*address + 0x1000);

  CHECK(GetInfo(device, *address).has_content);
}

REX_TEST_CASE("the XD3D renderer samples a texture with signed components as signed values",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetNegativeTexelShader());
  const rex::u32 source = CreateColorTexture(device);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  constexpr rex::u32 kMinusOne = 0x81;
  constexpr rex::u32 kSignedModes = 0x55 << 2;
  const auto count_pixels = [&](rex::u32 sign_modes, rex::u32 swizzle = 0) {
    const rex::Result<rex::u32> address =
        device.GetMemory().Allocate(0x10000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
    REQUIRE(address);
    std::memset(view.TranslateVirtual<rex::u8*>(*address + 0x1000), kMinusOne, 0x8000);
    auto* header = view.TranslateVirtual<kernel_xd3d::TextureHeader*>(*address);
    *header = *view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(source);
    header->fetch[0] = header->fetch[0] | sign_modes;
    header->fetch[1] = header->fetch[1] | (*address + 0x1000);
    header->fetch[3] = header->fetch[3] | (swizzle << 1);
    device.GetStateManager().SetTexture(0, *address, 0);
    return CountPixels(device, [&] {
      CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    });
  };

  CHECK(count_pixels(0) == 0);
  CHECK(count_pixels(kSignedModes) == kTargetPixels);
  constexpr rex::u32 kReversedColors = 2 | (1 << 3) | (3 << 9);
  const rex::u64 pixels = count_pixels(kSignedModes, kReversedColors);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("an XD3D texture of a title header is read again only for a header with other texels",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  const auto count_pixels = [&] {
    device.GetStateManager().SetTexture(0, texture.address, 0);
    return CountTargetPixels(device);
  };
  rex::u64 pixels = count_pixels();
  CHECK(pixels == kTargetPixels);

  // A write without an unlock shows when the renderer reads the memory.
  std::ranges::fill(texture.texels, rex::u8{0});
  const std::array<rex::be_u32, 6> fetch = std::to_array(texture.header->fetch);
  constexpr rex::u32 kLinearClampBorder = 6u << 10;
  constexpr rex::u32 kLinearFilters = 0x15u << 19;
  constexpr rex::u32 kExponentBias = 1u << 13;
  constexpr rex::u32 kBorderColor = 1;
  texture.header->fetch[0] = fetch[0] | kLinearClampBorder;
  pixels = count_pixels();
  CHECK(pixels == kTargetPixels);
  texture.header->fetch[3] = fetch[3] | kLinearFilters | kExponentBias;
  pixels = count_pixels();
  CHECK(pixels == kTargetPixels);
  texture.header->fetch[5] = fetch[5] | kBorderColor;
  pixels = count_pixels();
  CHECK(pixels == kTargetPixels);
  constexpr rex::u32 kGammaColors = 0x3Fu << 2;
  texture.header->fetch[0] = fetch[0] | kGammaColors;
  pixels = count_pixels();
  CHECK(pixels == 0);
  texture.header->fetch[0] = fetch[0];
  pixels = count_pixels();
  CHECK(pixels == kTargetPixels);

  constexpr rex::u32 kEndian = 1u << 6;
  texture.header->fetch[1] = fetch[1] ^ kEndian;
  pixels = count_pixels();
  CHECK(pixels == 0);
}

REX_TEST_CASE(
    "an XD3D resolve through one title header is visible through every header of its texels",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texels = AllocateTitleTexels(device, 0);
  const TitleTexture resolved = CreateTitleTexture(device, texels);
  const TitleTexture other = CreateTitleTexture(device, texels);
  rex::u64 pixels = CountTexturePixels(device, resolved);
  CHECK(pixels == 0);
  pixels = CountTexturePixels(device, other);
  CHECK(pixels == 0);

  ClearToGray(device);
  ResolveTarget(device, resolved.address);
  pixels = CountTexturePixels(device, other);
  CHECK(pixels == kTargetPixels);
  pixels = CountTexturePixels(device, CreateTitleTexture(device, texels));
  CHECK(pixels == kTargetPixels);

  SECTION("an unlock reads the memory") {
    device.UnlockDeviceResource(other.address, 0, 0);
    pixels = CountTexturePixels(device, resolved);
    CHECK(pixels == 0);
  }
  SECTION("a refresh reads the memory") {
    device.GetTextureManager().ReloadTexture(other.address);
    pixels = CountTexturePixels(device, resolved);
    CHECK(pixels == 0);
  }
  SECTION("a discarded resolve keeps the earlier one") {
    device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF000000, 1.0, 0, 0);
    ResolveTarget(device, resolved.address);
    device.GetTextureManager().DiscardResolve(other.address);
    pixels = CountTexturePixels(device, resolved);
    CHECK(pixels == kTargetPixels);
  }
}

REX_TEST_CASE("a new XD3D title header reads the texels that the title wrote after a resolve",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texels = AllocateTitleTexels(device, 0);
  const TitleTexture resolved = CreateTitleTexture(device, texels);
  const TitleTexture moved = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  rex::u64 pixels = CountTexturePixels(device, moved);
  CHECK(pixels == 0);
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF000000, 1.0, 0, 0);
  ResolveTarget(device, resolved.address);
  pixels = CountTexturePixels(device, resolved);
  CHECK(pixels == 0);
  std::ranges::fill(resolved.texels, rex::u8{160});

  SECTION("a write without a call") {
    pixels = CountTexturePixels(device, CreateTitleTexture(device, texels));
    CHECK(pixels == kTargetPixels);
    pixels = CountTexturePixels(device, resolved);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a write without a call and then another resolve") {
    ResolveTarget(device, resolved.address);
    pixels = CountTexturePixels(device, CreateTitleTexture(device, texels));
    CHECK(pixels == 0);
    pixels = CountTexturePixels(device, resolved);
    CHECK(pixels == 0);
  }
  SECTION("an unlock and then another resolve") {
    device.UnlockDeviceResource(resolved.address, 0, 0);
    ResolveTarget(device, resolved.address);
    pixels = CountTexturePixels(device, CreateTitleTexture(device, texels));
    CHECK(pixels == 0);
  }
  SECTION("an unlock before the first use of the header") {
    const TitleTexture written = CreateTitleTexture(device, texels);
    device.UnlockDeviceResource(written.address, 0, 0);
    pixels = CountTexturePixels(device, written);
    CHECK(pixels == kTargetPixels);
    pixels = CountTexturePixels(device, resolved);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a refresh before the first use of the header") {
    const TitleTexture written = CreateTitleTexture(device, texels);
    device.GetTextureManager().ReloadTexture(written.address);
    pixels = CountTexturePixels(device, written);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("an unlock through a header that had other texels") {
    moved.header->fetch[1] = resolved.header->fetch[1];
    device.UnlockDeviceResource(moved.address, 0, 0);
    pixels = CountTexturePixels(device, moved);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("the title destroyed the resolved header") {
    device.DestroyResource(resolved.address);
    const TitleTexture written = CreateTitleTexture(device, texels);
    pixels = CountTexturePixels(device, written);
    CHECK(pixels == kTargetPixels);
    Swap(device);
    pixels = CountTexturePixels(device, written);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("the resolved header has other texels") {
    resolved.header->fetch[1] = moved.header->fetch[1];
    pixels = CountTexturePixels(device, CreateTitleTexture(device, texels));
    CHECK(pixels == kTargetPixels);
  }
}

REX_TEST_CASE("an XD3D title finds each of its surfaces after it destroyed half of them", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr size_t kSurfaces = 1500;
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  const xd3d::HostTexture* const host_texture = textures.GetHostTexture(texture);
  REQUIRE(host_texture != nullptr);
  std::vector<rex::u32> surfaces;
  const auto create = [&] {
    for (size_t i = 0; i < kSurfaces; ++i) {
      surfaces.push_back(textures.GetSurfaceLevel(texture, 0));
      REQUIRE(surfaces.back() != 0);
    }
  };
  const auto has_host_texture = [&](rex::u32 surface) {
    return textures.GetHostTexture(surface) == host_texture;
  };

  create();
  CHECK(std::ranges::all_of(surfaces, has_host_texture));
  std::vector<rex::u32> kept;
  for (size_t i = 0; i < surfaces.size(); ++i) {
    if (i % 2 == 0) {
      kept.push_back(surfaces[i]);
    } else {
      device.ReleaseResource(surfaces[i]);
    }
  }
  Swap(device);
  CHECK(std::ranges::all_of(kept, has_host_texture));
  surfaces = std::move(kept);
  create();
  CHECK(std::ranges::all_of(surfaces, has_host_texture));
  CHECK(has_host_texture(texture));
}

REX_TEST_CASE("threads that use one XD3D resource together count each reference", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kThreads = 4;
  constexpr rex::u32 kReferences = 5000;
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  const rex::u32 surface = textures.GetSurfaceLevel(texture, 0);
  REQUIRE(surface != 0);
  const xd3d::HostTexture* const host_texture = textures.GetHostTexture(texture);
  REQUIRE(host_texture != nullptr);
  const rex::u32 count = device.AddResourceReference(texture);

  std::vector<std::future<bool>> threads;
  threads.reserve(kThreads);
  for (rex::u32 i = 0; i < kThreads; ++i) {
    threads.push_back(std::async(std::launch::async, [&] {
      bool found = true;
      for (rex::u32 reference = 0; reference < kReferences; ++reference) {
        device.AddResourceReference(texture);
        found = textures.GetHostTexture(surface) == host_texture && found;
      }
      return found;
    }));
  }
  for (std::future<bool>& thread : threads) {
    CHECK(thread.wait_for(std::chrono::seconds(60)) == std::future_status::ready);
    CHECK(thread.get());
  }
  CHECK(device.AddResourceReference(texture) == count + kThreads * kReferences + 1);
}

REX_TEST_CASE("a thread that uses an XD3D resource waits for the draw of another thread", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  const rex::u32 count = device.AddResourceReference(texture);
  std::future<rex::u32> other;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    other = std::async(std::launch::async, [&] { return device.AddResourceReference(texture); });
    CHECK(other.wait_for(50ms) == std::future_status::timeout);
    CHECK(device.AddResourceReference(texture) == count + 1);
    CHECK(other.wait_for(50ms) == std::future_status::timeout);
    device.draw_manager->DrawBase(draw);
  };

  CHECK(CountTargetPixels(device) == kTargetPixels);
  REQUIRE(other.valid());
  CHECK(other.wait_for(5s) == std::future_status::ready);
  CHECK(other.get() == count + 2);
}

REX_TEST_CASE("the XD3D renderer detaches after the draw of another thread", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  std::future<void> detach;
  device.draw_manager->override_draw = [&](const xd3d::DrawCall&) {
    detach = std::async(std::launch::async, [&] { renderer.GetDriver()->DetachTitle(); });
    CHECK(detach.wait_for(20ms) == std::future_status::timeout);
  };
  CHECK_FALSE(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  REQUIRE(detach.valid());
  detach.get();
  renderer.Detach();

  device.draw_manager->override_draw = nullptr;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  CHECK(CountTargetPixels(device) == kTargetPixels);
}

REX_TEST_CASE("threads that load the texels of one XD3D title texture share a host texture",
              "[gpu]") {
  ForwardingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texels = AllocateTitleTexels(device, 160, kLargeTexelBytes);
  const TitleTexture first = CreateLargeTexture(device, texels);
  const TitleTexture second = CreateLargeTexture(device, texels);
  std::future<xd3d::HostTexture*> load = StartTextureLoad(device, first.address);
  std::future<xd3d::HostTexture*> same_header = StartTextureLoad(device, first.address);
  std::future<xd3d::HostTexture*> other_header = StartTextureLoad(device, second.address);
  rex::u64 pixels = CountTexturePixels(device, first);
  CHECK(pixels == kTargetPixels);
  const xd3d::HostTexture* texture = load.get();
  CHECK(texture != nullptr);
  CHECK(same_header.get() == texture);
  CHECK(other_header.get() == texture);
  CHECK(device.GetTextureManager().GetHostTexture(first.address) == texture);
  pixels = CountTexturePixels(device, second);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("an XD3D title swaps while threads load its textures", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const std::array textures{CreateLargeTexture(device, rex::u8{160}),
                            CreateLargeTexture(device, rex::u8{0}),
                            CreateLargeTexture(device, rex::u8{160})};
  std::vector<std::future<xd3d::HostTexture*>> loads;
  loads.reserve(textures.size());
  for (const TitleTexture& texture : textures) {
    loads.push_back(StartTextureLoad(device, texture.address));
  }
  for (int i = 0; i < 6; ++i) {
    Swap(device);
  }
  for (std::future<xd3d::HostTexture*>& load : loads) {
    CHECK(load.get() != nullptr);
  }
  rex::u64 pixels = CountTexturePixels(device, textures[0]);
  CHECK(pixels == kTargetPixels);
  pixels = CountTexturePixels(device, textures[1]);
  CHECK(pixels == 0);
  pixels = CountTexturePixels(device, textures[2]);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("an XD3D title removes a texture while a thread loads it", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texels = AllocateTitleTexels(device, 0, kLargeTexelBytes);
  const TitleTexture texture = CreateLargeTexture(device, texels);
  const TitleTexture next = CreateLargeTexture(device, rex::u8{160});
  // A read of the freed texels ends the test with an access violation.
  SetRuntimeSetting("runtime.protect_on_release", "true");
  std::future<xd3d::HostTexture*> load = StartTextureLoad(device, texture.address);
  // A thread that starts after the removal finds no texture.
  texture.header->resource.common = 0;
  SECTION("evicted") {
    device.GetTextureManager().EvictTexture(texture.address);
  }
  SECTION("destroyed") {
    device.DestroyResource(texture.address);
  }
  const rex::Result<void> freed = device.GetMemory().Free(texels);
  CHECK(freed);
  std::ignore = load.get();
  const rex::u64 pixels = CountTexturePixels(device, next);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("an XD3D unlock during the load of a title texture shows the new texels", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texels = AllocateTitleTexels(device, 0, kLargeTexelBytes);
  const TitleTexture texture = CreateLargeTexture(device, texels);
  std::future<xd3d::HostTexture*> load = StartTextureLoad(device, texture.address);
  std::ranges::fill(texture.texels, rex::u8{160});
  device.UnlockDeviceResource(texture.address, 0, 0);
  CHECK(load.get() != nullptr);
  const rex::u64 pixels = CountTexturePixels(device, texture);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("an XD3D resolve during the load of a title texture stays", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texels = AllocateTitleTexels(device, 0, kLargeTexelBytes);
  const TitleTexture loaded = CreateLargeTexture(device, texels);
  const TitleTexture other = CreateLargeTexture(device, texels);
  const auto check_resolve = [&](const TitleTexture& resolved) {
    ClearToGray(device);
    std::future<xd3d::HostTexture*> load = StartTextureLoad(device, loaded.address);
    ResolveTarget(device, resolved.address);
    CHECK(load.get() != nullptr);
    rex::u64 pixels = CountTexturePixels(device, loaded);
    CHECK(pixels == kTargetPixels);
    pixels = CountTexturePixels(device, other);
    CHECK(pixels == kTargetPixels);
  };
  SECTION("through the header of the load") {
    check_resolve(loaded);
  }
  SECTION("through another header") {
    check_resolve(other);
  }
}

REX_TEST_CASE("the XD3D renderer detaches while a thread loads a title texture", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleTexture texture = CreateLargeTexture(device, rex::u8{160});
  std::future<xd3d::HostTexture*> load = StartTextureLoad(device, texture.address);
  renderer.Detach();
  std::ignore = load.get();

  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u64 pixels = CountTexturePixels(device, texture);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("an XD3D title texture has the same texels from GetHostTexture and SetTexture",
              "[gpu]") {
  using rex::xenos::Endian;
  using rex::xenos::TextureFormat;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetEqualTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  for (const auto& [format, endian] :
       {std::pair{TextureFormat::k_8_8_8_8, Endian::kNone},
        std::pair{TextureFormat::k_8_8_8_8, Endian::k8in32},
        std::pair{TextureFormat::k_5_6_5, Endian::k8in16},
        std::pair{TextureFormat::k_5_6_5, Endian::k8in32},
        std::pair{TextureFormat::k_10_11_11, Endian::k8in32},
        std::pair{TextureFormat::k_16_16_16_16_FLOAT, Endian::k8in16},
        std::pair{TextureFormat::k_DXT1, Endian::k8in16}}) {
    for (const bool tiled : {false, true}) {
      CAPTURE(static_cast<rex::u32>(format), static_cast<rex::u32>(endian), tiled);
      const auto create_texture = [&](rex::u32 factor) {
        const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
        for (size_t i = 0; i < texture.texels.size(); ++i) {
          texture.texels[i] = static_cast<rex::u8>((i * factor) >> 4);
        }
        ChangeHeader(texture, [&](rex::xenos::TextureFetch& fetch) {
          fetch.format = format;
          fetch.endianness = endian;
          fetch.pitch = 4;
          fetch.tiled = tiled ? 1 : 0;
        });
        return texture;
      };
      constexpr rex::u32 kFactor = 7919;
      const TitleTexture loaded = create_texture(kFactor);
      REQUIRE(device.GetTextureManager().GetHostTexture(loaded.address) != nullptr);
      states.SetTexture(0, loaded.address, 0);
      states.SetTexture(1, create_texture(kFactor).address, 0);
      rex::u64 pixels = CountTargetPixels(device);
      CHECK(pixels == kTargetPixels);
      states.SetTexture(1, create_texture(0).address, 0);
      pixels = CountTargetPixels(device);
      CHECK(pixels < kTargetPixels);
    }
  }
}

REX_TEST_CASE("an XD3D title header keeps its resolve when another header of the texels is removed",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texels = AllocateTitleTexels(device, 0);
  const TitleTexture first = CreateTitleTexture(device, texels);
  const TitleTexture second = CreateTitleTexture(device, texels);
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::StateManager& states = device.GetStateManager();

  const auto check_removal = [&](const TitleTexture& removed, const TitleTexture& kept) {
    REQUIRE(textures.GetHostTexture(first.address));
    REQUIRE(textures.GetHostTexture(second.address));
    ClearToGray(device);
    ResolveTarget(device, removed.address);
    states.SetTexture(1, removed.address, 0);
    states.SetTexture(0, kept.address, 0);
    SECTION("evicted") {
      textures.EvictTexture(removed.address);
      rex::u64 pixels = CountTargetPixels(device);
      CHECK(pixels == kTargetPixels);
      pixels = CountTexturePixels(device, removed);
      CHECK(pixels == kTargetPixels);
    }
    SECTION("destroyed") {
      device.DestroyResource(removed.address);
      rex::u64 pixels = CountTargetPixels(device);
      CHECK(pixels == kTargetPixels);
      Swap(device);
      pixels = CountTargetPixels(device);
      CHECK(pixels == kTargetPixels);
    }
    SECTION("changed") {
      ChangeHeader(removed,
                   [](rex::xenos::TextureFetch& fetch) { fetch.size_2d.width = kWidth / 2 - 1; });
      states.SetTexture(1, removed.address, 0);
      rex::u64 pixels = CountTargetPixels(device);
      CHECK(pixels == kTargetPixels);
      pixels = CountTexturePixels(device, removed);
      CHECK(pixels == 0);
    }
  };
  SECTION("the first header") {
    check_removal(first, second);
  }
  SECTION("the second header") {
    check_removal(second, first);
  }
}

REX_TEST_CASE("a discarded first XD3D resolve shows the earlier content of the texture", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const auto count_after_discard = [&](const TitleTexture& texture) {
    device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF000000, 1.0, 0, 0);
    ResolveTarget(device, texture.address);
    device.GetTextureManager().DiscardResolve(texture.address);
    return CountTexturePixels(device, texture);
  };
  SECTION("the memory of the title") {
    const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
    const rex::u64 pixels = count_after_discard(texture);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a host write") {
    const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
    WriteTexels(device, texture, {0, 0, 0xFF, 0xFF});
    const rex::u64 pixels = count_after_discard(texture);
    CHECK(pixels == kTargetPixels);
  }
}

REX_TEST_CASE("an XD3D title texture has the scale of a resolved surface until an unlock",
              "[gpu]") {
  ScalingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF000000, 1.0, 0, 0);
  ResolveTarget(device, texture.address);
  rex::f32 scale = GetInfo(device, texture.address).scale_x;
  CHECK(scale == 2.0f);
  SECTION("a discard shows the memory of the title") {
    device.GetTextureManager().DiscardResolve(texture.address);
    const rex::u64 pixels = CountTexturePixels(device, texture);
    CHECK(pixels != 0);
  }
  SECTION("an unlock reads the memory") {
    rex::u64 pixels = CountTexturePixels(device, texture);
    CHECK(pixels == 0);
    device.UnlockDeviceResource(texture.address, 0, 0);
    scale = GetInfo(device, texture.address).scale_x;
    CHECK(scale == 1.0f);
    pixels = CountTexturePixels(device, texture);
    CHECK(pixels != 0);
  }
}

REX_TEST_CASE("an XD3D title header adds the levels before its first one", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  constexpr rex::u32 kMipOffset = 0x4000;
  const auto create_texture = [&](rex::u8 value, rex::u32 first_level) {
    const rex::u32 texels = AllocateTitleTexels(device, value);
    const TitleTexture texture = CreateTitleTexture(device, texels);
    ChangeHeader(texture, [texels, first_level](rex::xenos::TextureFetch& fetch) {
      fetch.mip_filter = rex::xenos::TextureFilter::kPoint;
      fetch.mip_min_level = first_level;
      fetch.mip_max_level = 1;
      fetch.mip_address = (texels + kMipOffset) >> 12;
    });
    return texture;
  };
  const auto set_first_level = [](const TitleTexture& texture, rex::u32 level) {
    ChangeHeader(texture,
                 [level](rex::xenos::TextureFetch& fetch) { fetch.mip_min_level = level; });
  };

  SECTION("a resolve to the first level stays") {
    const TitleTexture texture = create_texture(0, 1);
    rex::u64 pixels = CountTexturePixels(device, texture);
    CHECK(pixels == 0);
    ClearToGray(device);
    ResolveTarget(device, texture.address);
    set_first_level(texture, 0);
    pixels = CountTexturePixels(device, texture);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a level that the header removed is read again") {
    const TitleTexture texture = create_texture(160, 0);
    rex::u64 pixels = CountTexturePixels(device, texture);
    CHECK(pixels == kTargetPixels);
    set_first_level(texture, 1);
    pixels = CountTexturePixels(device, texture);
    CHECK(pixels == kTargetPixels);
    std::ranges::fill(texture.texels.first(kMipOffset), rex::u8{0});
    set_first_level(texture, 0);
    pixels = CountTexturePixels(device, texture);
    CHECK(pixels == 0);
  }
}

REX_TEST_CASE("a host write to an XD3D texture is visible through every header of its texels",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter counter(device);
  const rex::u32 texels = AllocateTitleTexels(device, 0);
  const TitleTexture written = CreateTitleTexture(device, texels);
  constexpr std::array<rex::u8, 4> kGreenTexel{0, 0xFF, 0, 0xFF};
  constexpr rex::u64 kHalf = kTargetPixels / 2;

  SECTION("a header that the title sets later") {
    WriteTexels(device, written, kGreenTexel);
    rex::u64 pixels =
        counter.Count(CreateTitleTexture(device, texels).address, kGreen, kWidth, kHeight);
    CHECK(pixels == kTargetPixels);
    pixels = counter.Count(written.address, kGreen, kWidth, kHeight);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a copy of a texture of the project") {
    xd3d::TextureManager& textures = device.GetTextureManager();
    xd3d::HostTexture* source =
        textures.CreateHostTexture("source", {.width = kWidth,
                                              .height = kHeight,
                                              .format = xd3d::HostFormat::kRGBA8,
                                              .render_target = true});
    xd3d::HostTexture* destination = textures.GetHostTexture(written.address);
    REQUIRE(source);
    REQUIRE(destination);
    textures.ClearTexture(*source, {0.0f, 1.0f, 0.0f, 1.0f});
    textures.CopyTexture(*destination, *source);
    const rex::u64 pixels =
        counter.Count(CreateTitleTexture(device, texels).address, kGreen, kWidth, kHeight);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a multisample resolve to a part of the written texture") {
    constexpr rex::u32 kFourSamples = 2;
    WriteTexels(device, written, kGreenTexel);
    ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, kHeight, kColorFormat, kFourSamples),
                 kRedClear);
    const kernel_xd3d::Rect half{.left = 0,
                                 .top = 0,
                                 .right = static_cast<rex::i32>(kWidth / 2),
                                 .bottom = static_cast<rex::i32>(kHeight)};
    ResolveTarget(device, written.address, &half);
    rex::u64 pixels = counter.Count(written.address, kRed, kWidth, kHeight);
    CHECK(pixels == kHalf);
    pixels = counter.Count(written.address, kGreen, kWidth, kHeight);
    CHECK(pixels == kHalf);
  }
}

REX_TEST_CASE("a copy between XD3D textures of different sizes has the whole picture", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 texture = texels.CreateTexture(kWidth, kHeight);
  xd3d::HostTexture* destination = textures.GetHostTexture(texture);
  REQUIRE(destination);
  xd3d::HostTextureInfo info{.width = 2 * kWidth,
                             .height = 2 * kHeight,
                             .format = xd3d::HostFormat::kRGBA8,
                             .render_target = true};
  const auto check_copy = [&] {
    CHECK(textures.GetTextureInfo(*destination).scale_x == 1.0f);
    rex::u64 pixels = texels.Count(texture, kGreen, kWidth, kHeight);
    CHECK(pixels == kTargetPixels / 2);
    pixels = texels.Count(texture, kRed, kWidth, kHeight);
    CHECK(pixels == kTargetPixels / 2);
  };

  SECTION("a larger source with the title size of the destination") {
    info.title_width = kWidth;
    info.title_height = kHeight;
    xd3d::HostTexture* source = CreateGreenAndRedTexture(device, info);
    CHECK(textures.GetTextureInfo(*source).scale_x == 2.0f);
    CHECK(textures.GetTextureInfo(*source).scale_y == 2.0f);
    textures.CopyTexture(*destination, *source);
    check_copy();
  }
  SECTION("a larger source without a title size") {
    xd3d::HostTexture* source = CreateGreenAndRedTexture(device, info);
    textures.CopyTexture(*destination, *source);
    check_copy();
  }
  SECTION("a smaller source without a title size") {
    info.width = kWidth / 2;
    info.height = kHeight / 2;
    xd3d::HostTexture* source = CreateGreenAndRedTexture(device, info);
    textures.CopyTexture(*destination, *source);
    // The filter mixes the colors of the two columns in the middle.
    const rex::u64 pixels = texels.Count(texture, kGreen, kWidth, kHeight);
    CHECK(pixels == rex::u64{kWidth / 2 - 1} * kHeight);
  }
  SECTION("the first layer of an array and the first slice of a volume") {
    info.depth = 2;
    info.render_target = false;
    for (const auto dimension : {xd3d::TextureDimension::k2DArray, xd3d::TextureDimension::k3D}) {
      CAPTURE(static_cast<rex::u32>(dimension));
      info.dimension = dimension;
      textures.ClearTexture(*destination, {});
      textures.CopyTexture(*destination, *CreateGreenAndRedTexture(device, info));
      check_copy();
    }
  }
}

REX_TEST_CASE("a copy to an XD3D title texture that had no resolve has red and blue in order",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter texels(device);
  xd3d::TextureManager& textures = device.GetTextureManager();
  constexpr rex::u32 kReversedColors = 2 | (1 << 3) | (3 << 9);
  xd3d::HostTexture* source = CreateGreenAndRedTexture(device, {.width = 2 * kWidth,
                                                                .height = 2 * kHeight,
                                                                .format = xd3d::HostFormat::kRGBA8,
                                                                .render_target = true});
  for (const rex::u32 swizzle : {kColorSwizzle >> 18, kReversedColors}) {
    CAPTURE(swizzle);
    const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
    ChangeHeader(texture, [swizzle](rex::xenos::TextureFetch& fetch) { fetch.swizzle = swizzle; });
    xd3d::HostTexture* destination = textures.GetHostTexture(texture.address);
    REQUIRE(destination);
    textures.CopyTexture(*destination, *source);
    rex::u64 pixels = texels.Count(texture.address, kGreen, kWidth, kHeight);
    CHECK(pixels == kTargetPixels / 2);
    pixels = texels.Count(texture.address, kRed, kWidth, kHeight);
    CHECK(pixels == kTargetPixels / 2);
  }
}

REX_TEST_CASE("a copy of an XD3D depth surface has the depth of one sample", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  rex::xenos::reg::PA_SU_VTX_CNTL vertex_control{};
  vertex_control.pix_center = rex::xenos::PixelCenter::kOGLHalf;
  registers->vertex_control = vertex_control.value;
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 target = states.GetRenderTarget(0);
  device.texture_manager->sample_override = 4;
  const rex::u32 color = CreateSurfaceOf(device, kWidth, kHeight);
  const rex::u32 depth = textures.CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
  REQUIRE(depth != 0);
  const xd3d::HostTextureInfo info = GetInfo(device, depth);
  REQUIRE(info.sample_count == 4);
  constexpr rex::u32 kTextureType = 3;
  const rex::u32 texture =
      textures.CreateTexture(kWidth, kHeight, 1, 1, 0, kDepthFormat, 0, kTextureType);
  REQUIRE(texture != 0);

  // Two samples of each pixel of the first column have the depth 0.25 and the others have 1.
  states.SetRenderTarget(0, color);
  states.SetDepthStencilSurface(depth);
  device.GetDrawManager().Clear(0, {}, kClearDepth, 0, 1.0, 0, 0);
  kernel_xd3d::Viewport viewport{};
  viewport.width = kWidth;
  viewport.height = kHeight;
  viewport.min_z = 0.25f;
  viewport.max_z = 1.0f;
  states.SetViewport(rex::memory::MappedPtr<const kernel_xd3d::Viewport>::FromHost(&viewport));
  rex::xenos::reg::RB_DEPTHCONTROL control{};
  control.z_enable = 1;
  control.z_write_enable = 1;
  control.zfunc = rex::xenos::CompareFunction::kAlways;
  registers->depth_control = control.value;
  constexpr rex::f32 kRight = -1.0f + 2.0f * 0.5f / static_cast<rex::f32>(kWidth);
  CHECK(DrawPositions(
      device, rex::xenos::PrimitiveType::kTriangleStrip,
      std::to_array<rex::f32>({-2.0f, 2.0f, kRight, 2.0f, -2.0f, -2.0f, kRight, -2.0f})));

  xd3d::HostTexture* source = textures.GetHostTexture(depth);
  xd3d::HostTexture* destination = textures.GetHostTexture(texture);
  REQUIRE(source);
  REQUIRE(destination);
  textures.CopyTexture(*destination, *source);
  registers->depth_control = 0;
  states.SetDepthStencilSurface(0);
  states.SetRenderTarget(0, target);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  states.SetTexture(0, texture, 0);
  // The average of the samples is above 0.5, and the first sample is not.
  const rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == 0);
}

REX_TEST_CASE("a host write that an XD3D texture cannot take logs an error", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::TextureManager& textures = device.GetTextureManager();
  const std::vector<std::byte> texels(kTargetPixels * 4);
  const auto count_errors = [&](const xd3d::HostTextureInfo& info, rex::u32 level, rex::u32 layer) {
    xd3d::HostTexture* texture = textures.CreateHostTexture("written", info);
    REQUIRE(texture);
    rex::log::LogCaptureSink sink;
    const auto sink_guard = REX_LOGGER().AddSink(sink);
    const rex::u64 start = sink.GetLatestSequence();
    textures.WriteHostTexture(*texture, level, layer, texels, 4 * kWidth);
    std::vector<rex::log::CapturedMessage> messages;
    sink.CopySince(start, messages);
    return std::ranges::count(messages, rex::log::Level::kError, &rex::log::CapturedMessage::level);
  };
  const xd3d::HostTextureInfo color{
      .width = kWidth, .height = kHeight, .format = xd3d::HostFormat::kRGBA8};
  xd3d::HostTextureInfo volume = color;
  volume.depth = 2;
  volume.dimension = xd3d::TextureDimension::k3D;
  xd3d::HostTextureInfo depth = color;
  depth.format = xd3d::HostFormat::kD32F;
  xd3d::HostTextureInfo multisample = color;
  multisample.sample_count = 4;
  multisample.render_target = true;

  auto errors = count_errors(color, 0, 0);
  CHECK(errors == 0);
  errors = count_errors(color, 1, 0);
  CHECK(errors == 1);
  errors = count_errors(volume, 0, 1);
  CHECK(errors == 1);
  errors = count_errors(depth, 0, 0);
  CHECK(errors == 1);
  errors = count_errors(multisample, 0, 0);
  CHECK(errors == 1);
}

REX_TEST_CASE("ClearTexture clears every level of an XD3D texture", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetSecondLevelTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* texture =
      textures.CreateHostTexture("levels", {.width = kWidth,
                                            .height = kHeight,
                                            .levels = 2,
                                            .format = xd3d::HostFormat::kRGBA8,
                                            .render_target = true});
  REQUIRE(texture);
  textures.ClearTexture(*texture, {1.0f, 1.0f, 1.0f, 1.0f});
  device.GetStateManager().SetHostTexture(0, texture);
  const rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("ClearTexture clears every face of an XD3D cube", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* cube =
      textures.CreateHostTexture("cube", {.width = kHeight,
                                          .height = kHeight,
                                          .format = xd3d::HostFormat::kRGBA8,
                                          .dimension = xd3d::TextureDimension::kCube,
                                          .render_target = true});
  REQUIRE(cube);
  for (const rex::f32 value : {0.0f, 1.0f}) {
    CAPTURE(value);
    textures.ClearTexture(*cube, {value, value, value, value});
    const rex::u64 pixels = CountLastFacePixels(device, *cube);
    CHECK(pixels == (value == 0.0f ? 0 : kTargetPixels));
  }
}

REX_TEST_CASE("an XD3D resolve to a signed texture keeps red and blue in a reversed order",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetNegativeTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kReversedColors = 2 | (1 << 3) | (3 << 9);
  // Red is -1 as a signed component.
  constexpr rex::u32 kNegativeRedClear = 0xFF810000;
  constexpr rex::u32 kFourSamples = 2;
  for (const auto& [multisample, volume] : {std::pair{0u, false}, std::pair{kFourSamples, false},
                                            std::pair{0u, true}, std::pair{kFourSamples, true}}) {
    CAPTURE(multisample, volume);
    const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
    if (volume) {
      ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) {
        fetch.dimension = rex::xenos::DataDimension::k3D;
        fetch.dword_2 = 0;
        fetch.size_3d.width = kWidth - 1;
        fetch.size_3d.height = kHeight - 1;
        fetch.size_3d.depth = 1;
      });
    }
    ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) {
      fetch.sign_x = rex::xenos::TextureSign::kSigned;
      fetch.sign_y = rex::xenos::TextureSign::kSigned;
      fetch.sign_z = rex::xenos::TextureSign::kSigned;
      fetch.sign_w = rex::xenos::TextureSign::kSigned;
      fetch.swizzle = kReversedColors;
    });
    ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, kHeight, kColorFormat, multisample),
                 kNegativeRedClear);
    ResolveTarget(device, texture.address);
    states.SetRenderTarget(0, target);
    rex::u64 pixels = CountTexturePixels(device, texture);
    CHECK(pixels == kTargetPixels);

    ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) {
      fetch.clamp_x = rex::xenos::ClampMode::kClampToEdge;
    });
    pixels = CountTexturePixels(device, texture);
    CHECK(pixels == kTargetPixels);
  }
}

REX_TEST_CASE("a signed XD3D texture with a reversed order has red in the red channel", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetNegativeTexelShader());
  constexpr rex::u32 kReversedColors = 2 | (1 << 3) | (3 << 9);
  constexpr rex::u8 kMinusOne = 0x81;

  SECTION("a host write") {
    const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
    ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) {
      fetch.sign_x = rex::xenos::TextureSign::kSigned;
      fetch.sign_y = rex::xenos::TextureSign::kSigned;
      fetch.sign_z = rex::xenos::TextureSign::kSigned;
      fetch.sign_w = rex::xenos::TextureSign::kSigned;
      fetch.swizzle = kReversedColors;
    });
    const xd3d::HostTextureInfo info = GetInfo(device, texture.address);
    CHECK(info.format == xd3d::HostFormat::kRGBA8);
    WriteTexels(device, texture, {kMinusOne, 0, 0, 0});
    const rex::u64 pixels = CountTexturePixels(device, texture);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a texture that the title creates") {
    constexpr rex::u32 kSignedModes = 0x55 << 9;
    const rex::u32 texture =
        CreateFilledTexture(device, kFormat | kSignedModes | (kReversedColors << 18), kMinusOne);
    device.GetStateManager().SetTexture(0, texture, 0);
    const rex::u64 pixels = CountTargetPixels(device);
    CHECK(pixels == kTargetPixels);
  }
}

REX_TEST_CASE("a signed XD3D title header shows the resolve of an unsigned header", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetNegativeTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kReversedColors = 2 | (1 << 3) | (3 << 9);
  constexpr rex::u32 kSignedModes = 0x55 << 2;
  // Red is -1 as a signed component.
  constexpr rex::u32 kNegativeRedClear = 0xFF810000;
  const auto count_pixels = [&](rex::u32 texture) {
    states.SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  const auto resolve = [&](rex::u32 texture, bool copied) {
    ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, kHeight), kNegativeRedClear);
    ResolveTarget(device, texture);
    states.SetRenderTarget(0, target);
    if (copied) {
      const rex::u64 pixels = count_pixels(texture);
      CHECK(pixels == 0);
    }
    CHECK(GetInfo(device, texture).format == xd3d::HostFormat::kBGRA8);
  };
  const auto make_signed = [](kernel_xd3d::TextureHeader& header) {
    header.fetch[0] = header.fetch[0] | kSignedModes;
  };
  for (const bool copied : {false, true}) {
    CAPTURE(copied);
    const rex::u32 texels = AllocateTitleTexels(device, 0);
    const TitleTexture texture = CreateTitleTexture(device, texels);
    ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kReversedColors; });
    resolve(texture.address, copied);

    const TitleTexture other = CreateTitleTexture(device, texels);
    *other.header = *texture.header;
    make_signed(*other.header);
    rex::u64 pixels = count_pixels(other.address);
    CHECK(pixels == kTargetPixels);
    CHECK(textures.GetHostTexture(other.address) == textures.GetHostTexture(texture.address));

    const TitleTexture changed = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
    ChangeHeader(changed, [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kReversedColors; });
    resolve(changed.address, copied);
    make_signed(*changed.header);
    pixels = count_pixels(changed.address);
    CHECK(pixels == kTargetPixels);

    constexpr rex::u32 kTextureType = 3;
    const rex::u32 created = textures.CreateTexture(
        kWidth, kHeight, 1, 1, 0, kFormat | (kReversedColors << 18), 0, kTextureType);
    REQUIRE(created != 0);
    resolve(created, copied);
    make_signed(
        *device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(created));
    pixels = count_pixels(created);
    CHECK(pixels == kTargetPixels);
  }
}

REX_TEST_CASE("an override of an XD3D resolve copies with CopyTexture", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetNegativeTexelShader());
  device.texture_manager->copy_resolve = [&device](const xd3d::ResolveCopy& copy) {
    device.GetTextureManager().CopyTexture(*copy.destination, *copy.source);
  };
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) {
    fetch.sign_x = rex::xenos::TextureSign::kSigned;
    fetch.sign_y = rex::xenos::TextureSign::kSigned;
    fetch.sign_z = rex::xenos::TextureSign::kSigned;
    fetch.sign_w = rex::xenos::TextureSign::kSigned;
    fetch.swizzle = 2 | (1 << 3) | (3 << 9);
  });
  // Red is -1 as a signed component.
  constexpr rex::u32 kNegativeRedClear = 0xFF810000;
  ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, kHeight), kNegativeRedClear);
  ResolveTarget(device, texture.address);
  states.SetRenderTarget(0, target);
  const rex::u64 pixels = CountTexturePixels(device, texture);
  CHECK(pixels == kTargetPixels);
  CHECK(device.texture_manager->resolve_copies == 1);
}

REX_TEST_CASE("a partial XD3D resolve has the component order of its title header", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter counter(device);
  const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, kHeight), kRedClear);
  ResolveTarget(device, texture.address);
  constexpr rex::u32 kReversedColors = 2 | (1 << 3) | (3 << 9);
  ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kReversedColors; });
  const kernel_xd3d::Rect half{.left = 0,
                               .top = 0,
                               .right = static_cast<rex::i32>(kWidth / 2),
                               .bottom = static_cast<rex::i32>(kHeight)};
  ResolveTarget(device, texture.address, &half);
  rex::u64 pixels = counter.Count(texture.address, kRed, kWidth, kHeight);
  CHECK(pixels == kTargetPixels / 2);
  // The first resolve has red in the component that the changed header reads as blue.
  pixels = counter.Count(texture.address, {0.0f, 0.0f, 1.0f, 1.0f}, kWidth, kHeight);
  CHECK(pixels == kTargetPixels / 2);
}

REX_TEST_CASE("a copy between XD3D title textures keeps a changed component order", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter counter(device);
  constexpr rex::u32 kForwardColors = (1 << 3) | (2 << 6) | (3 << 9);
  constexpr rex::u32 kReversedColors = 2 | (1 << 3) | (3 << 9);
  rex::u32 destination_order = kForwardColors;
  SECTION("with the same stored order") {}
  SECTION("with different stored orders") {
    destination_order = kReversedColors;
  }
  const TitleTexture source = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  const TitleTexture destination = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  ChangeHeader(source,
               [](rex::xenos::TextureFetch& fetch) { fetch.size_2d.width = kWidth / 2 - 1; });
  ChangeHeader(destination,
               [&](rex::xenos::TextureFetch& fetch) { fetch.swizzle = destination_order; });
  const kernel_xd3d::Rect half{.left = 0,
                               .top = 0,
                               .right = static_cast<rex::i32>(kWidth / 2),
                               .bottom = static_cast<rex::i32>(kHeight)};
  ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, kHeight), kRedClear);
  ResolveTarget(device, source.address, &half);
  ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, kHeight), 0xFF000000);
  ResolveTarget(device, destination.address, &half);
  for (const TitleTexture& texture : {source, destination}) {
    ChangeHeader(texture, [](rex::xenos::TextureFetch& fetch) {
      fetch.swizzle = fetch.swizzle == kForwardColors ? kReversedColors : kForwardColors;
    });
  }

  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* from = textures.GetHostTexture(source.address);
  xd3d::HostTexture* to = textures.GetHostTexture(destination.address);
  REQUIRE(from);
  REQUIRE(to);
  textures.CopyTexture(*to, *from);
  // The changed header of the source reads the red component of its resolve as blue.
  constexpr Color kBlue{0.0f, 0.0f, 1.0f, 1.0f};
  rex::u64 pixels = counter.Count(destination.address, kBlue, kWidth, kHeight);
  CHECK(pixels == kTargetPixels / 2);

  for (const xd3d::HostFormat format :
       {xd3d::HostFormat::kRGBA8, xd3d::HostFormat::kBGRA8, xd3d::HostFormat::kRGBA16F}) {
    CAPTURE(static_cast<rex::u32>(format));
    xd3d::HostTexture* project = textures.CreateHostTexture(
        "copy", {.width = kWidth / 2, .height = kHeight, .format = format, .render_target = true});
    REQUIRE(project);
    from = textures.GetHostTexture(source.address);
    REQUIRE(from);
    textures.CopyTexture(*project, *from);
    pixels = counter.Count(source.address, kBlue, kWidth / 2, kHeight, project);
    CHECK(pixels == kTargetPixels / 2);
  }
}

REX_TEST_CASE("an XD3D texture stage keeps its swizzle when a second header reads the texels",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 texels = AllocateTitleTexels(device, 160);
  const TitleTexture first = CreateTitleTexture(device, texels);
  const TitleTexture second = CreateTitleTexture(device, texels);
  const auto halve_width = [](rex::xenos::TextureFetch& fetch) {
    fetch.size_2d.width = kWidth / 2 - 1;
  };
  states.SetTexture(0, first.address, 0);
  ChangeHeader(first, halve_width);
  states.SetTexture(1, first.address, 0);
  ChangeHeader(second, halve_width);
  constexpr rex::u32 kZeroColors = 4 | (4 << 3) | (4 << 6) | (4 << 9);
  ChangeHeader(second, [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kZeroColors; });
  states.SetTexture(2, second.address, 0);
  rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);
  pixels = CountTexturePixels(device, second);
  CHECK(pixels == 0);
}

REX_TEST_CASE("an XD3D host texture has the swizzle of the title header that returned it",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 texels = AllocateTitleTexels(device, 160);
  const TitleTexture first = CreateTitleTexture(device, texels);
  const TitleTexture second = CreateTitleTexture(device, texels);
  constexpr rex::u32 kZeroColors = 4 | (4 << 3) | (4 << 6) | (4 << 9);
  ChangeHeader(second, [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kZeroColors; });
  states.SetTexture(0, first.address, 0);
  states.SetTexture(1, second.address, 0);

  xd3d::HostTexture* texture = textures.GetHostTexture(first.address);
  REQUIRE(texture);
  const rex::u32 first_index = textures.GetTextureIndex(*texture, xd3d::TextureDimension::k2D);
  states.SetHostTexture(0, texture);
  REQUIRE(textures.GetHostTexture(second.address) == texture);
  const rex::u32 second_index = textures.GetTextureIndex(*texture, xd3d::TextureDimension::k2D);
  CHECK(first_index != second_index);
  states.SetTexture(1, second.address, 0);
  const rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);

  REQUIRE(states.GetHostTexture(0) == texture);
  rex::u32 index = textures.GetTextureIndex(*texture, xd3d::TextureDimension::k2D);
  CHECK(index == first_index);
  REQUIRE(states.GetHostTexture(1) == texture);
  index = textures.GetTextureIndex(*texture, xd3d::TextureDimension::k2D);
  CHECK(index == second_index);
}

REX_TEST_CASE("an XD3D texture stage follows two title headers of one texture that alternate",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 texels = AllocateTitleTexels(device, 160);
  const TitleTexture first = CreateTitleTexture(device, texels);
  const TitleTexture second = CreateTitleTexture(device, texels);
  constexpr rex::u32 kZeroColors = 4 | (4 << 3) | (4 << 6) | (4 << 9);
  ChangeHeader(second, [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kZeroColors; });
  REQUIRE(textures.GetHostTexture(first.address) == textures.GetHostTexture(second.address));

  for (int i = 0; i < 2; ++i) {
    rex::u64 pixels = CountTexturePixels(device, first);
    CHECK(pixels == kTargetPixels);
    pixels = CountTexturePixels(device, second);
    CHECK(pixels == 0);
  }
}

// A texture of the project whose bytes all have one value.
xd3d::HostTexture* CreateProjectTexture(xd3d::RenderDevice& device, rex::u8 value) {
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* texture = textures.CreateHostTexture(
      "project", {.width = kWidth, .height = kHeight, .format = xd3d::HostFormat::kRGBA8});
  REQUIRE(texture);
  const std::vector<rex::u8> texels(4 * kTargetPixels, value);
  textures.WriteHostTexture(*texture, 0, 0, std::as_bytes(std::span(texels)), 4 * kWidth);
  return texture;
}

REX_TEST_CASE("an XD3D stage that gets its texture again follows changes of the header", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  const auto set_swizzle = [&title](rex::u32 swizzle) {
    ChangeHeader(title, [swizzle](rex::xenos::TextureFetch& fetch) { fetch.swizzle = swizzle; });
  };
  constexpr rex::u32 kColors = kColorSwizzle >> 18;
  constexpr rex::u32 kZeroColors = 4 | (4 << 3) | (4 << 6) | (4 << 9);
  states.SetTexture(0, title.address, 0);
  rex::u64 pixels = CountTexturePixels(device, title);
  CHECK(pixels == kTargetPixels);

  SECTION("in its own calls") {
    set_swizzle(kZeroColors);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == 0);
    set_swizzle(kColors);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("in a call for another stage in between") {
    xd3d::HostTexture* const texture = textures.GetHostTexture(title.address);
    REQUIRE(texture);
    const auto get_index = [&textures, texture] {
      return textures.GetTextureIndex(*texture, xd3d::TextureDimension::k2D);
    };
    const rex::u32 first_index = get_index();
    set_swizzle(kZeroColors);
    states.SetTexture(1, title.address, 0);
    rex::u32 index = get_index();
    CHECK(index != first_index);
    set_swizzle(kColors);
    states.SetTexture(0, title.address, 0);
    index = get_index();
    CHECK(index == first_index);
  }
  SECTION("after a texture of the project") {
    states.SetHostTexture(0, CreateProjectTexture(device, 0));
    pixels = CountTargetPixels(device);
    CHECK(pixels == 0);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("after its host texture was destroyed") {
    std::ranges::fill(title.texels, rex::u8{0});
    textures.EvictTexture(title.address);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == 0);
    std::ranges::fill(title.texels, rex::u8{160});
    textures.EvictTexture(title.address);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == kTargetPixels);
  }
}

REX_TEST_CASE("an XD3D stage follows a header that an override of GetHostTexture changes",
              "[gpu]") {
  OverrideTextureRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  OverrideTextureManager& textures = *device.texture_manager;
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  device.GetStateManager().SetTexture(0, title.address, 0);
  rex::u64 pixels = CountTexturePixels(device, title);
  CHECK(pixels == kTargetPixels);

  textures.after_base = [&title] {
    constexpr rex::u32 kZeroColors = 4 | (4 << 3) | (4 << 6) | (4 << 9);
    ChangeHeader(title, [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kZeroColors; });
  };
  device.GetStateManager().SetTexture(0, title.address, 0);
  textures.after_base = nullptr;
  pixels = CountTargetPixels(device);
  CHECK(pixels == 0);
}

REX_TEST_CASE("an override of GetHostTexture runs each time an XD3D stage gets its texture again",
              "[gpu]") {
  OverrideTextureRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  OverrideTextureManager& textures = *device.texture_manager;
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  textures.replacement = CreateProjectTexture(device, 255);
  for (int i = 0; i < 3; ++i) {
    states.SetTexture(0, title.address, 0);
  }
  xd3d::HostTexture* const texture = states.GetHostTexture(0);
  REQUIRE(texture);
  CHECK(texture != textures.replacement);
  textures.replaced_address = title.address;
  states.SetTexture(0, title.address, 0);
  CHECK(states.GetHostTexture(0) == textures.replacement);
  textures.replaced_address = 0;
  states.SetTexture(0, title.address, 0);
  CHECK(states.GetHostTexture(0) == texture);
}

REX_TEST_CASE("two XD3D texture stages sample one texture with two swizzles", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texture = CreateFilledTexture(device, kFormat | kColorSwizzle, 160);
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
  constexpr rex::u32 kBlueSwizzleShift = 1 + 2 * 3;
  constexpr rex::u32 kZeroSwizzle = 4;
  device.GetStateManager().SetTexture(0, texture, 0);
  header->fetch[3] =
      (header->fetch[3] & ~(7u << kBlueSwizzleShift)) | (kZeroSwizzle << kBlueSwizzleShift);
  device.GetStateManager().SetTexture(1, texture, 0);
  rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);
  device.GetStateManager().SetTexture(0, texture, 0);
  pixels = CountTargetPixels(device);
  CHECK(pixels == 0);
}

REX_TEST_CASE("an XD3D draw copies a resolve before its constants when a stage has a new swizzle",
              "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kTextureType = 3;
  const rex::u32 texture = device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, 1, 0,
                                                                    kColorFormat, 0, kTextureType);
  REQUIRE(texture != 0);
  const rex::u32 other = device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, 1, 0,
                                                                  kColorFormat, 0, kTextureType);
  REQUIRE(other != 0);
  ClearSurface(device, CreateSurfaceAt(device, 0, kWidth, kHeight), 0xFFFFFFFF);
  ResolveTarget(device, texture);
  states.SetRenderTarget(0, target);
  states.SetTexture(0, texture, 0);
  states.SetTexture(1, texture, 0);

  bool binds_other = false;
  SECTION("after the same texture") {}
  SECTION("after another texture with the new swizzle") {
    binds_other = true;
  }
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
  auto* other_header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(other);
  const int& copies = device.texture_manager->resolve_copies;
  int copies_before_sampler = 0;
  device.draw_manager->override_sampler = [&](rex::u32 slot, const xd3d::SamplerState&) {
    if (slot == 0) {
      copies_before_sampler = copies;
    }
  };
  const rex::u64 pixels = CountPixels(device, [&] {
    for (int i = 0; i < 2; ++i) {
      CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
    }
    CHECK(copies == 0);
    constexpr rex::u32 kSwizzleBits = 0xFFFu << 1;
    constexpr rex::u32 kZeroColors = (4 | (4 << 3) | (4 << 6) | (4 << 9)) << 1;
    const rex::u32 fetch = header->fetch[3];
    header->fetch[3] = (fetch & ~kSwizzleBits) | kZeroColors;
    if (binds_other) {
      other_header->fetch[3] = rex::u32{header->fetch[3]};
      states.SetTexture(1, other, 0);
    }
    states.SetTexture(1, texture, 0);
    header->fetch[3] = fetch;
    states.SetTexture(0, texture, 0);
    // The draw reads the sampler state of the first stage again.
    device.GetConstants()->texture_fetch[0][0] =
        device.GetConstants()->texture_fetch[0][0] ^ (1u << 10);
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  });
  CHECK(copies_before_sampler == 1);
  CHECK(pixels == 3 * kTargetPixels);
}

REX_TEST_CASE("the XD3D renderer samples a texture with gamma components as linear values",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  constexpr rex::u32 kGammaColors = 0x3Fu << 9;
  // The value 160 is 0.63 before the curve and 0.35 after it.
  constexpr rex::u8 kValue = 160;
  const auto count_pixels = [&](rex::u32 format) {
    device.GetStateManager().SetTexture(0, CreateFilledTexture(device, format, kValue), 0);
    return CountTargetPixels(device);
  };

  CHECK(count_pixels(kFormat | kColorSwizzle) == kTargetPixels);
  CHECK(count_pixels(kFormat | kColorSwizzle | kGammaColors) == 0);
}

REX_TEST_CASE("an XD3D replacement of a texture with gamma components gives linear values",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* replacement = textures.CreateHostTexture(
      "replacement", {.width = kWidth, .height = kHeight, .format = xd3d::HostFormat::kRGBA8});
  REQUIRE(replacement);
  // The value 160 is 0.63 before the curve and 0.35 after it.
  const std::vector<rex::u8> texels(4 * kTargetPixels, 160);
  textures.WriteHostTexture(*replacement, 0, 0, std::as_bytes(std::span(texels)), 4 * kWidth);
  constexpr rex::u32 kGammaColors = 0x3Fu << 9;
  constexpr rex::u8 kWhite = 255;
  const rex::u32 stored = CreateFilledTexture(device, kColorFormat, kWhite);
  const rex::u32 gamma = CreateFilledTexture(device, kColorFormat | kGammaColors, kWhite);

  states.SetTexture(0, stored, 0);
  states.SetHostTexture(0, replacement);
  rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);
  states.SetTexture(0, gamma, 0);
  states.SetHostTexture(0, replacement);
  pixels = CountTargetPixels(device);
  CHECK(pixels == 0);

  for (const rex::u32 texture : {stored, gamma}) {
    xd3d::HostTexture* host = textures.GetHostTexture(texture);
    REQUIRE(host);
    textures.SetTextureForDimension(*host, xd3d::TextureDimension::k2D, replacement);
  }
  states.SetTexture(0, stored, 0);
  pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);
  states.SetTexture(0, gamma, 0);
  pixels = CountTargetPixels(device);
  CHECK(pixels == 0);
}

REX_TEST_CASE("a resolve of an XD3D gamma surface to a gamma texture keeps the linear values",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kTextureType = 3;
  constexpr rex::u32 kGammaFormat = kFormat | kColorSwizzle | (0x3Fu << 9);
  const auto count_pixels = [&](rex::u32 surface_format) {
    xd3d::TextureManager& textures = device.GetTextureManager();
    const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, surface_format, 0, 0);
    const rex::u32 texture =
        textures.CreateTexture(kWidth, kHeight, 1, 1, 0, kGammaFormat, 0, kTextureType);
    REQUIRE(surface != 0);
    REQUIRE(texture != 0);
    states.SetRenderTarget(0, surface);
    // The value 160 is 0.63 before the curve and 0.35 after it.
    device.GetDrawManager().Clear(0, {}, kClearTarget, 0xA0A0A0A0, 1.0, 0, 0);
    ResolveTarget(device, texture);
    states.SetRenderTarget(0, target);
    states.SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };

  CHECK(count_pixels(kGammaFormat) == kTargetPixels);
  CHECK(count_pixels(kFormat | kColorSwizzle) == 0);
}

REX_TEST_CASE("a project format of XD3D textures keeps the gamma curve and the signs of the title",
              "[gpu]") {
  FloatRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kGammaFormat = kColorFormat | (0x3Fu << 9);
  constexpr rex::u32 kSignedFormat = kColorFormat | (0x55u << 9);
  const auto resolve = [&](rex::u32 surface_format, rex::u32 texture_format, rex::u32 color) {
    constexpr rex::u32 kTextureType = 3;
    xd3d::TextureManager& textures = device.GetTextureManager();
    const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, surface_format, 0, 0);
    const rex::u32 texture =
        textures.CreateTexture(kWidth, kHeight, 1, 1, 0, texture_format, 0, kTextureType);
    REQUIRE(surface != 0);
    REQUIRE(texture != 0);
    ClearSurface(device, surface, color);
    ResolveTarget(device, texture);
    states.SetRenderTarget(0, target);
    states.SetTexture(0, texture, 0);
    return texture;
  };

  SECTION("the curve") {
    SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
    // The value 160 is 0.63 before the curve and 0.35 after it.
    std::ignore = resolve(kColorFormat, kGammaFormat, 0xA0A0A0A0);
    const rex::u64 pixels = CountTargetPixels(device);
    CHECK(pixels == 0);
  }
  SECTION("linear values need no curve") {
    SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
    const rex::u32 texture = resolve(kGammaFormat, kGammaFormat, 0xA0A0A0A0);
    const xd3d::HostTextureInfo info = GetInfo(device, texture);
    CHECK(info.format == xd3d::HostFormat::kRGBA16F);
    const rex::u64 pixels = CountTargetPixels(device);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("the signs") {
    SetHostPixelShader(device, GetDrawShaders().GetNegativeTexelShader());
    // Red is -1 as a signed component.
    std::ignore = resolve(kColorFormat, kSignedFormat, 0xFF810000);
    const rex::u64 pixels = CountTargetPixels(device);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("signed numbers need no signed view") {
    using rex::xenos::TextureFormat;
    constexpr rex::u32 kTextureType = 3;
    constexpr rex::u32 kSurfaceFormat =
        static_cast<rex::u32>(TextureFormat::k_16_16_16_16_EDRAM) | kColorSwizzle;
    constexpr rex::u32 kTextureFormat =
        static_cast<rex::u32>(TextureFormat::k_16_16_16_16) | kColorSwizzle | (0x55u << 9);
    SetHostPixelShader(device, GetDrawShaders().GetNegativeTexelShader());
    xd3d::TextureManager& textures = device.GetTextureManager();
    const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kSurfaceFormat, 0, 0);
    const rex::u32 texture =
        textures.CreateTexture(kWidth, kHeight, 1, 1, 0, kTextureFormat, 0, kTextureType);
    REQUIRE(surface != 0);
    REQUIRE(texture != 0);
    xd3d::HostTexture* host = textures.GetHostTexture(surface);
    REQUIRE(host);
    // The first resolves need the signed view of the format that the project replaces.
    ClearSurface(device, textures.CreateSurface(kWidth, kHeight, kColorFormat, 0, 0), kRedClear);
    ResolveTarget(device, texture);
    ResolveTarget(device, texture);
    CHECK(GetInfo(device, texture).format != xd3d::HostFormat::kRGBA16F);
    states.SetRenderTarget(0, surface);
    textures.ClearTexture(*host, {-0.75f, 0.0f, 0.0f, 0.0f});
    ResolveTarget(device, texture);
    states.SetRenderTarget(0, target);
    states.SetTexture(0, texture, 0);
    const rex::u64 pixels = CountTargetPixels(device);
    CHECK(pixels == kTargetPixels);
  }
}

REX_TEST_CASE("a copy of the linear values of an XD3D gamma surface keeps them linear", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kTextureType = 3;
  constexpr rex::u32 kGammaFormat = kFormat | kColorSwizzle | (0x3Fu << 9);
  // The value is 0.35 after the curve.
  constexpr rex::f32 kValue = 160.0f / 255.0f;
  const auto create_texture = [&] {
    const rex::u32 texture =
        textures.CreateTexture(kWidth, kHeight, 1, 1, 0, kGammaFormat, 0, kTextureType);
    REQUIRE(texture != 0);
    return texture;
  };
  const auto count_pixels = [&](rex::u32 texture) {
    states.SetRenderTarget(0, target);
    states.SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kGammaFormat, 0, 0);
  REQUIRE(surface != 0);
  ClearSurface(device, surface, 0xA0A0A0A0);
  const rex::u32 resolved = create_texture();

  SECTION("a resolve that the project draws") {
    device.texture_manager->copy_resolve = [&](const xd3d::ResolveCopy& copy) {
      textures.ClearTexture(*copy.destination, {kValue, kValue, kValue, kValue});
    };
    ResolveTarget(device, resolved);
    const rex::u64 pixels = count_pixels(resolved);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a full screen pass") {
    ResolveTarget(device, resolved);
    xd3d::HostTexture* scratch =
        textures.CreateHostTexture("scratch", {.width = kWidth,
                                               .height = kHeight,
                                               .format = xd3d::HostFormat::kRGBA8,
                                               .render_target = true});
    REQUIRE(scratch);
    const std::array<xd3d::HostTexture*, 1> sources{textures.GetHostTexture(resolved)};
    REQUIRE(sources[0]);
    xd3d::FullscreenPass pass;
    pass.pixel = GetDrawShaders().GetCopyTexelShader();
    pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
    pass.target = scratch;
    pass.textures = sources;
    CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
    states.SetRenderTarget(0, target);
    states.SetTexture(0, resolved, 0);
    states.SetHostTexture(0, scratch);
    const rex::u64 replaced_pixels = CountTargetPixels(device);
    CHECK(replaced_pixels == kTargetPixels);
    const rex::u32 copied = create_texture();
    xd3d::HostTexture* destination = textures.GetHostTexture(copied);
    REQUIRE(destination);
    textures.CopyTexture(*destination, *scratch);
    const rex::u64 pixels = count_pixels(copied);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a clear writes the values of the title") {
    ResolveTarget(device, resolved);
    rex::u64 pixels = count_pixels(resolved);
    CHECK(pixels == kTargetPixels);
    xd3d::HostTexture* cleared = textures.GetHostTexture(resolved);
    REQUIRE(cleared);
    textures.ClearTexture(*cleared, {kValue, kValue, kValue, kValue});
    pixels = count_pixels(resolved);
    CHECK(pixels == 0);
  }
}

constexpr rex::u32 kByteFormat = static_cast<rex::u32>(rex::xenos::TextureFormat::k_8);
constexpr rex::u32 kGammaFormatSigns = 0x3Fu << 9;
constexpr rex::u32 kGammaFetchSigns = 0x3Fu << 2;

TitleTexture CreateByteTitleTexture(xd3d::RenderDevice& device, rex::u32 texels) {
  constexpr rex::u32 kTextureType = 3;
  const rex::u32 created = device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, 1, 0,
                                                                    kByteFormat, 0, kTextureType);
  REQUIRE(created != 0);
  const rex::u32 address = AllocateTitleHeader(device);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  TitleTexture texture{.address = address,
                       .header = view.TranslateVirtual<kernel_xd3d::TextureHeader*>(address),
                       .texels = {view.TranslateVirtual<rex::u8*>(texels), kTitleTexelBytes}};
  *texture.header = *view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(created);
  texture.header->fetch[1] = texture.header->fetch[1] | texels;
  return texture;
}

TitleTexture CreateGammaByteTexture(xd3d::RenderDevice& device, rex::u8 value) {
  const TitleTexture texture = CreateByteTitleTexture(device, AllocateTitleTexels(device, value));
  texture.header->fetch[0] = texture.header->fetch[0] | kGammaFetchSigns;
  return texture;
}

void FillLockedTexture(xd3d::RenderDevice& device, rex::u32 texture, rex::u8 value) {
  kernel_xd3d::LockedRect rect{};
  device.GetTextureManager().LockRect(
      texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
  REQUIRE(rect.bits != 0);
  std::memset(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits), value,
              static_cast<size_t>(rex::i32{rect.pitch}) * kHeight);
  device.UnlockDeviceResource(texture, 0, 0);
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits with gamma components has the values of the "
    "console",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const auto count_pixels = [&](rex::u32 format, rex::u8 value) {
    device.GetStateManager().SetTexture(0, CreateFilledTexture(device, format, value), 0);
    return CountTargetPixels(device);
  };

  // The curve of the console gives 129 / 255 for 192 and 127 / 255 for 191, and the sRGB curve
  // gives more than a half for both.
  CHECK(count_pixels(kByteFormat, 192) == kTargetPixels);
  CHECK(count_pixels(kByteFormat | kGammaFormatSigns, 192) == kTargetPixels);
  CHECK(count_pixels(kByteFormat, 191) == kTargetPixels);

  const rex::u32 texture = CreateFilledTexture(device, kByteFormat | kGammaFormatSigns, 191);
  CHECK(GetInfo(device, texture).format == xd3d::HostFormat::kR8);
  device.GetStateManager().SetTexture(0, texture, 0);
  CHECK(CountTargetPixels(device) == 0);
  CHECK(GetInfo(device, texture).format == xd3d::HostFormat::kR8);

  using rex::xenos::TextureFormat;
  constexpr rex::u32 kGammaFirstSign = 3u << 9;
  constexpr rex::u32 kAlphaOfOne = 5u << 27;
  constexpr rex::u32 kAlphaOfFourth = 3u << 27;
  CHECK(count_pixels(static_cast<rex::u32>(TextureFormat::k_8_A) | kGammaFormatSigns, 191) == 0);
  CHECK(count_pixels(static_cast<rex::u32>(TextureFormat::k_8_B) | kGammaFormatSigns, 191) == 0);
  CHECK(count_pixels(kByteFormat | kGammaFirstSign, 191) == 0);
  CHECK(count_pixels(kByteFormat | kGammaFormatSigns | kAlphaOfOne, 191) == 0);
  // The fourth component has no gamma sign mode.
  CHECK(count_pixels(kByteFormat | kGammaFormatSigns | kAlphaOfFourth, 191) == kTargetPixels);
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits has the linear value of the console for each code",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TexelCounter counter(device);
  // The linear values are whole 255ths.
  for (const auto& [code, linear] :
       {std::pair{0u, 0u}, std::pair{2u, 1u}, std::pair{63u, 16u}, std::pair{95u, 32u},
        std::pair{136u, 72u}, std::pair{191u, 127u}, std::pair{192u, 129u},
        std::pair{255u, 255u}}) {
    CAPTURE(code);
    const rex::u32 texture =
        counter.CreateTexture(kWidth, kHeight, kByteFormat | kGammaFormatSigns);
    FillLockedTexture(device, texture, static_cast<rex::u8>(code));
    const auto count = [&](rex::f32 offset) {
      const rex::f32 value = (static_cast<rex::f32>(linear) + offset) / 255.0f;
      return counter.Count(texture, {value, value, value, value}, kWidth, kHeight);
    };
    // The shader accepts a difference of 1.5 / 255, and the two counts accept a fourth of it.
    CHECK(count(1.25f) == kTargetPixels);
    CHECK(count(-1.25f) == kTargetPixels);
  }
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits with gamma components reads 0 for the code 0",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetPositiveTexelShader());
  const auto count_pixels = [&](rex::u32 format, rex::u8 value) {
    device.GetStateManager().SetTexture(0, CreateFilledTexture(device, format, value), 0);
    return CountTargetPixels(device);
  };

  CHECK(count_pixels(kByteFormat | kGammaFormatSigns, 0) == 0);
  CHECK(count_pixels(kByteFormat | kGammaFormatSigns, 2) == kTargetPixels);
  CHECK(count_pixels(kByteFormat, 1) == kTargetPixels);
}

REX_TEST_CASE("the gamma curve of the XD3D renderer is that of a fetch constant slot", "[gpu]") {
  rex::test::CPUCodeEmitter emitter;
  rex::gpu::fetch::TextureGammaCodeEmitter<rex::test::CPUCodeEmitter> gamma(emitter);
  for (rex::u32 code = 0; code < 256; ++code) {
    CAPTURE(code);
    CHECK(xd3d::GetLinearByte(code) == gamma.Byte(code));
  }
  CHECK_FALSE(emitter.IsMisused());
}

constexpr rex::u32 kValueSwizzle = 0 | (1u << 3) | (2u << 6) | (3u << 9);

/** Packs the sources of result components x to w, 4 for the constant 0 and 5 for 1. */
constexpr rex::u32 GetValueSwizzle(rex::u32 x, rex::u32 y, rex::u32 z, rex::u32 w) {
  return x | (y << 3) | (z << 6) | (w << 9);
}

rex::xenos::TextureFetch GetValueFetch(rex::xenos::TextureFormat format, rex::u32 signs,
                                       bool is_integer, rex::i32 exponent,
                                       rex::u32 swizzle = kValueSwizzle) {
  rex::xenos::TextureFetch fetch{};
  fetch.dword_0 = signs << 2;
  fetch.format = format;
  fetch.num_format = is_integer ? 1 : 0;
  fetch.swizzle = swizzle;
  fetch.exp_adjust = exponent;
  return fetch;
}

/** Gives the source of a texture whose view is selected with the words of its fetch constant. */
xd3d::TextureValueSource GetValueSource(const rex::xenos::TextureFetch& fetch, nri::Format format) {
  const rex::u32 format_word = static_cast<rex::u32>(fetch.format) |
                               (((fetch.dword_0 >> 2) & 0xFF) << xd3d::kSignShift) |
                               (rex::u32{fetch.num_format} << xd3d::kNumFormatShift) |
                               (rex::u32{fetch.swizzle} << xd3d::kSwizzleShift);
  return {.fetch = fetch, .view_format = format_word, .format = format};
}

REX_TEST_CASE(
    "the value rows of the XD3D renderer follow the signs, the number format and the "
    "swizzle of the fetch constant",
    "[gpu]") {
  using Format = rex::xenos::TextureFormat;
  using Row = rex::gpu::TextureValueRow;
  constexpr rex::f32 kNoLimit = -std::numeric_limits<rex::f32>::infinity();
  constexpr Row kSame;
  constexpr rex::u32 kBiased = 0xAA;
  constexpr rex::u32 kSigned = 0x55;
  constexpr auto kByteScale = static_cast<rex::f32>(255.0 / 127.0);
  constexpr auto kByteOffset = static_cast<rex::f32>(-128.0 / 127.0);
  constexpr auto kWordScale = static_cast<rex::f32>(65535.0 / 32767.0);
  constexpr auto kWordOffset = static_cast<rex::f32>(-32768.0 / 32767.0);
  constexpr Row kBiasedByte{kByteScale, kByteOffset, -1.0f};
  constexpr Row kBiasedWord{kWordScale, kWordOffset, -1.0f};
  const auto scaled = [&](rex::f32 scale) { return Row{scale, -0.0f, kNoLimit}; };
  const auto all = [](const Row& row) { return std::array<Row, 4>{row, row, row, row}; };

  struct Case {
    std::string_view name;
    xd3d::TextureValueSource source;
    std::array<Row, 4> rows;
    bool is_complete = true;
  };
  std::vector<Case> cases;
  const auto add = [&](std::string_view name, const rex::xenos::TextureFetch& fetch,
                       nri::Format format, const std::array<Row, 4>& rows,
                       bool is_complete = true) -> Case& {
    return cases.emplace_back(name, GetValueSource(fetch, format), rows, is_complete);
  };

  add("unsigned fractions", GetValueFetch(Format::k_8_8_8_8, 0, false, 0), nri::Format::RGBA8_UNORM,
      all(kSame));
  add("integers of 16 bits with constants",
      GetValueFetch(Format::k_16_16_16_16, 0, true, -11, GetValueSwizzle(0, 1, 4, 5)),
      nri::Format::RGBA16_UNORM,
      {scaled(65535.0f / 2048.0f), scaled(65535.0f / 2048.0f), kSame, kSame});
  {
    const Row biased{65535.0f / 32768.0f, -1.0f, kNoLimit};
    add("biased integers of 16 bits with an unsigned fourth",
        GetValueFetch(Format::k_16_16_16_16, 0x2A, true, -15), nri::Format::RGBA16_UNORM,
        {biased, biased, biased, scaled(65535.0f / 32768.0f)});
  }
  add("biased fractions of a block format", GetValueFetch(Format::k_DXT4_5, kBiased, false, 0),
      nri::Format::BC3_RGBA_UNORM, all(kBiasedByte));
  add("fractions of 16 bits with an exponent", GetValueFetch(Format::k_16_16_16_16, 0, false, 6),
      nri::Format::RGBA16_UNORM, all(scaled(64.0f)));
  add("fractions of 10 bits with an exponent",
      GetValueFetch(Format::k_2_10_10_10_AS_16_16_16_16, 0, false, -1),
      nri::Format::R10_G10_B10_A2_UNORM, all(scaled(0.5f)));
  add("signed fractions with a signed view", GetValueFetch(Format::k_8_8_8_8, kSigned, false, 2),
      nri::Format::RGBA8_UNORM, all(scaled(4.0f)));
  add("signed fractions without a signed view", GetValueFetch(Format::k_8_8_8_8, kSigned, false, 2),
      nri::Format::BGRA8_UNORM, all(scaled(4.0f)), false);
  add("signed and unsigned fractions", GetValueFetch(Format::k_8_8_8_8, 0x05, false, 0),
      nri::Format::RGBA8_UNORM, all(kSame), false);
  add("signed integers", GetValueFetch(Format::k_16_16_16_16, kSigned, true, 0),
      nri::Format::RGBA16_UNORM, all(kSame), false);
  add("integers of a packed format", GetValueFetch(Format::k_5_6_5, 0, true, 0),
      nri::Format::RGBA8_UNORM, all(kSame), false);
  add("gamma fractions with an sRGB view", GetValueFetch(Format::k_8_8_8_8, 0x3F, false, 0),
      nri::Format::RGBA8_UNORM, all(kSame));
  add("gamma fractions without an sRGB view", GetValueFetch(Format::k_16_16_16_16, 0x3F, false, 0),
      nri::Format::RGBA16_UNORM, all(kSame), false);
  add("floats with signs", GetValueFetch(Format::k_16_16_16_16_FLOAT, kBiased, false, 3),
      nri::Format::RGBA16_SFLOAT, all(scaled(8.0f)));
  add("expanded floats with biased signs",
      GetValueFetch(Format::k_16_16_16_16_EXPAND, kBiased, false, 3), nri::Format::RGBA16_SFLOAT,
      all(scaled(8.0f)), false);
  add("two components of 16 bits read from the third and fourth",
      GetValueFetch(Format::k_16_16, 0x82, false, 0, GetValueSwizzle(2, 3, 0, 1)),
      nri::Format::RG16_UNORM, {kBiasedWord, kSame, kBiasedWord, kSame});
  add("two block components read from the third and fourth",
      GetValueFetch(Format::k_DXN, 0x82, false, 0, GetValueSwizzle(2, 3, 0, 1)),
      nri::Format::BC5_RG_UNORM, {kBiasedByte, kSame, kBiasedByte, kSame});
  add("integers of a texture that holds the numbers",
      GetValueFetch(Format::k_16_16_16_16, 0, true, -11), nri::Format::RGBA16_UNORM,
      all(scaled(1.0f / 2048.0f)))
      .source.holds_numbers = true;
  add("an exponent of the texture", GetValueFetch(Format::k_16_16_16_16, 0, false, -1),
      nri::Format::RGBA16_UNORM, all(scaled(4.0f)))
      .source.exponent = 3;
  add("integers of a fetch constant slot", GetValueFetch(Format::k_16_16_16_16, 0, true, -11),
      nri::Format::RGBA16_UNORM, all(scaled(65535.0f)))
      .source.fetch_constant = true;
  {
    Case& surface = add("integers of a fetch constant slot with an exponent of the texture",
                        GetValueFetch(Format::k_16_16_16_16, 0, true, -11),
                        nri::Format::RGBA16_UNORM, all(scaled(4.0f)));
    surface.source.exponent = 2;
    surface.source.holds_numbers = true;
    surface.source.fetch_constant = true;
  }
  add("biased fractions of a fetch constant slot with an exponent of the texture",
      GetValueFetch(Format::k_16_16_16_16, kBiased, false, 2), nri::Format::RGBA16_UNORM,
      all(scaled(0.5f)))
      .source.exponent = -1;
  cases.back().source.fetch_constant = true;
  add("biased fractions of a fetch constant slot",
      GetValueFetch(Format::k_16_16_16_16, kBiased, false, 2), nri::Format::RGBA16_UNORM,
      all(kSame))
      .source.fetch_constant = true;
  add("biased integers of a fetch constant slot",
      GetValueFetch(Format::k_16_16_16_16, kBiased, true, 0), nri::Format::RGBA16_UNORM, all(kSame),
      false)
      .source.fetch_constant = true;
  add("a signed view of unsigned fractions", GetValueFetch(Format::k_8_8_8_8, 0, false, 0),
      nri::Format::RGBA8_UNORM, all(kSame), false)
      .source.view_format |= kSigned << xd3d::kSignShift;

  for (const Case& value_case : cases) {
    CAPTURE(value_case.name);
    const xd3d::TextureValueRows rows = xd3d::GetTextureValueRows(value_case.source);
    bool has_rows = false;
    for (size_t component = 0; component < 4; ++component) {
      CAPTURE(component);
      const Row& row = value_case.rows[component];
      CHECK(rows.scale[component] == row.scale);
      CHECK(rows.offset[component] == row.offset);
      CHECK(rows.limit[component] == row.limit);
      has_rows |= row != kSame;
    }
    CHECK(rows.is_complete == value_case.is_complete);
    const xd3d::TextureValueNeed need = !value_case.is_complete
                                            ? xd3d::TextureValueNeed::kUnsupported
                                        : has_rows ? xd3d::TextureValueNeed::kRows
                                                   : xd3d::TextureValueNeed::kNone;
    CHECK(xd3d::GetTextureValueNeed(value_case.source) == need);
  }
}

using ValueRowSet = std::array<std::array<rex::f32, 4>, 3>;

constexpr rex::f32 kNoValueLimit = -std::numeric_limits<rex::f32>::infinity();

// The scale, the offset and the limit of each component.
constexpr ValueRowSet GetValueRowSet(rex::f32 scale, rex::f32 offset, rex::f32 limit) {
  return {{{scale, scale, scale, scale},
           {offset, offset, offset, offset},
           {limit, limit, limit, limit}}};
}

constexpr ValueRowSet kSameValues = GetValueRowSet(1.0f, -0.0f, kNoValueLimit);

// The bits of the value rows of a slot in the constants of the value row cache.
std::array<rex::u32, 12> ReadValueRowBits(std::span<const std::byte> constants, rex::u32 slot) {
  const auto& layout = GetValueRowCache().GetLayout().constants;
  const auto found =
      std::ranges::find(layout, "g_TextureValues", &rex::xenos::ShaderLayoutConstant::name);
  REQUIRE(found != layout.end());
  return ReadConstant<std::array<rex::u32, 12>>(
      constants, found->offset + slot * static_cast<rex::u32>(sizeof(ValueRowSet)));
}

std::array<rex::u32, 12> GetValueRowBits(const ValueRowSet& rows) {
  return std::bit_cast<std::array<rex::u32, 12>>(rows);
}

// A texture of four components of 16 bits with the signs and the number format of the word.
rex::u32 CreateValueTexture(xd3d::RenderDevice& device, rex::u32 format_fields) {
  constexpr rex::u32 kTextureType = 3;
  constexpr rex::u32 kWordFormat =
      static_cast<rex::u32>(rex::xenos::TextureFormat::k_16_16_16_16) | kColorSwizzle;
  const rex::u32 texture = device.GetTextureManager().CreateTexture(
      kWidth, kHeight, 1, 1, 0, kWordFormat | format_fields, 0, kTextureType);
  REQUIRE(texture != 0);
  return texture;
}

// Sets the exponent bias in the fetch constant of a slot.
void SetValueExponent(xd3d::RenderDevice& device, rex::u32 slot, rex::i32 exponent) {
  auto& words = device.GetConstants()->texture_fetch[slot];
  rex::xenos::TextureFetch fetch{};
  fetch.dword_3 = words[3];
  fetch.exp_adjust = exponent;
  words[3] = fetch.dword_3;
}

// Attaches a title with a cache that has the value rows and keeps the constants of each draw.
struct ValueRowDraws {
  explicit ValueRowDraws(const rex::xenos::ShaderCache& (*cache)() = &GetValueRowCache)
      : renderer(device) {
    library.image.shader_cache = cache;
    renderer.RequireAttach(library);
    PrepareDraws(device);
    device.draw_manager->fill_constants = [this](std::span<std::byte> constants) {
      block.assign(constants.begin(), constants.end());
    };
  }

  std::array<rex::u32, 12> Draw(rex::u32 slot) {
    const bool drawn =
        DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip);
    CHECK(drawn);
    return ReadValueRowBits(block, slot);
  }

  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer;
  DrawTitleImage library;
  std::vector<std::byte> block;
};

constexpr rex::u32 kIntegerFields = 1u << xd3d::kNumFormatShift;
constexpr auto kWordScale11 = static_cast<rex::f32>(65535.0 / 2048.0);

REX_TEST_CASE("an XD3D draw writes the value rows of each bound texture", "[gpu]") {
  ValueRowDraws draws;
  xd3d::StateManager& states = draws.device.GetStateManager();
  states.SetTexture(0, CreateValueTexture(draws.device, kIntegerFields), 0);
  SetValueExponent(draws.device, 0, -11);
  states.SetTexture(1, CreateColorTexture(draws.device), 0);

  const auto integers = draws.Draw(0);
  CHECK(integers == GetValueRowBits(GetValueRowSet(kWordScale11, -0.0f, kNoValueLimit)));
  CHECK(ReadValueRowBits(draws.block, 1) == GetValueRowBits(kSameValues));
  // Slot 2 has no texture, and the renderer writes no slot after the last of the title.
  for (const rex::u32 slot : {2u, 25u, 26u, 31u}) {
    CAPTURE(slot);
    CHECK(ReadValueRowBits(draws.block, slot) == GetValueRowBits(kSameValues));
  }
}

REX_TEST_CASE("the value rows follow a change of the bound texture and of the exponent bias",
              "[gpu]") {
  constexpr rex::u32 kBiasedFields = 0xAAu << xd3d::kSignShift;
  constexpr auto kBiasedScale = static_cast<rex::f32>(65535.0 / 32767.0 * 4.0);
  constexpr auto kBiasedOffset = static_cast<rex::f32>(-32768.0 / 32767.0 * 4.0);
  ValueRowDraws draws;
  xd3d::StateManager& states = draws.device.GetStateManager();
  states.SetTexture(3, CreateValueTexture(draws.device, kIntegerFields), 0);
  SetValueExponent(draws.device, 3, -11);
  auto rows = draws.Draw(3);
  CHECK(rows == GetValueRowBits(GetValueRowSet(kWordScale11, -0.0f, kNoValueLimit)));

  SetValueExponent(draws.device, 3, 0);
  rows = draws.Draw(3);
  CHECK(rows == GetValueRowBits(GetValueRowSet(65535.0f, -0.0f, kNoValueLimit)));

  states.SetTexture(3, CreateValueTexture(draws.device, kBiasedFields), 0);
  SetValueExponent(draws.device, 3, 2);
  rows = draws.Draw(3);
  CHECK(rows == GetValueRowBits(GetValueRowSet(kBiasedScale, kBiasedOffset, -4.0f)));

  states.SetTexture(3, 0, 0);
  states.SetTexture(3, CreateColorTexture(draws.device), 0);
  rows = draws.Draw(3);
  CHECK(rows == GetValueRowBits(kSameValues));
}

// The warnings of a bind of a new texture of four components of 16 bits to a slot.
std::vector<std::string> GetValueBindWarnings(ValueRowDraws& draws, rex::u32 slot,
                                              rex::u32 format_fields) {
  const rex::u32 texture = CreateValueTexture(draws.device, format_fields);
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  const rex::u64 last = sink.GetLatestSequence();
  draws.device.GetStateManager().SetTexture(slot, texture, 0);
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(last, messages);
  std::vector<std::string> warnings;
  for (const rex::log::CapturedMessage& message : messages) {
    if (message.level == rex::log::Level::kWarn) {
      warnings.emplace_back(message.text);
    }
  }
  return warnings;
}

REX_TEST_CASE("XD3D logs a texture whose values the value rows do not give", "[gpu]") {
  constexpr rex::u32 kSignedIntegerFields = (0x55u << xd3d::kSignShift) | kIntegerFields;
  constexpr std::string_view kNotGiven = "which the value rows do not give";
  constexpr std::string_view kNoRows = "rules hold no rows for slot 3";
  constexpr std::string_view kNotApplied = "which a fast texture fetch does not apply";
  const auto has = [](const std::vector<std::string>& warnings, std::string_view text) {
    return std::ranges::any_of(warnings,
                               [&](const std::string& warning) { return warning.contains(text); });
  };

  SECTION("rows of every slot") {
    ValueRowDraws draws;
    auto warnings = GetValueBindWarnings(draws, 3, kSignedIntegerFields);
    CHECK(has(warnings, kNotGiven));
    CHECK_FALSE(has(warnings, kNoRows));
    CHECK_FALSE(has(warnings, kNotApplied));
    warnings = GetValueBindWarnings(draws, 3, kIntegerFields);
    CHECK_FALSE(has(warnings, kNotGiven));
    CHECK_FALSE(has(warnings, kNoRows));
    CHECK_FALSE(has(warnings, kNotApplied));
  }

  SECTION("rows of two slots") {
    ValueRowDraws draws(&GetFewValueRowCache);
    auto warnings = GetValueBindWarnings(draws, 3, kIntegerFields);
    CHECK(has(warnings, kNoRows));
    CHECK_FALSE(has(warnings, kNotGiven));
    CHECK_FALSE(has(warnings, kNotApplied));
    warnings = GetValueBindWarnings(draws, 1, kIntegerFields);
    CHECK_FALSE(has(warnings, kNoRows));
    CHECK(draws.Draw(1) == GetValueRowBits(GetValueRowSet(65535.0f, -0.0f, kNoValueLimit)));
  }
}

REX_TEST_CASE("the value rows of a project texture are the identity", "[gpu]") {
  ValueRowDraws draws;
  xd3d::StateManager& states = draws.device.GetStateManager();
  states.SetTexture(0, CreateValueTexture(draws.device, kIntegerFields), 0);
  SetValueExponent(draws.device, 0, -11);
  auto rows = draws.Draw(0);
  CHECK(rows == GetValueRowBits(GetValueRowSet(kWordScale11, -0.0f, kNoValueLimit)));

  xd3d::HostTexture* project = draws.device.GetTextureManager().CreateHostTexture(
      "project", {.width = kWidth, .height = kHeight, .format = xd3d::HostFormat::kRGBA8});
  REQUIRE(project);
  states.SetHostTexture(0, project);
  rows = draws.Draw(0);
  CHECK(rows == GetValueRowBits(kSameValues));

  states.SetHostTexture(0, nullptr);
  rows = draws.Draw(0);
  CHECK(rows == GetValueRowBits(GetValueRowSet(kWordScale11, -0.0f, kNoValueLimit)));
}

REX_TEST_CASE("the value rows of a fetch constant slot hold the largest integer only", "[gpu]") {
  ValueRowDraws draws(&GetFetchConstantValueRowCache);
  xd3d::StateManager& states = draws.device.GetStateManager();
  states.SetPixelShader(CreateTitleShader(draws.device, GetTitleShaderContainer(false), false));
  for (const rex::u32 slot : {0u, 1u}) {
    states.SetTexture(slot, CreateValueTexture(draws.device, kIntegerFields), 0);
    SetValueExponent(draws.device, slot, -11);
  }

  const auto rows = draws.Draw(0);
  CHECK(rows == GetValueRowBits(GetValueRowSet(65535.0f, -0.0f, kNoValueLimit)));
  // The shaders read slot 1 by the fast method.
  CHECK(ReadValueRowBits(draws.block, 1) ==
        GetValueRowBits(GetValueRowSet(kWordScale11, -0.0f, kNoValueLimit)));
}

REX_TEST_CASE("an XD3D volume of one component of 8 bits has the gamma curve in a 3D fetch only",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kVolumeType = 0x11;
  const auto count_pixels = [&](const xd3d::ShaderBytecode& shader, rex::u8 first, rex::u8 second) {
    const rex::u32 texture = device.GetTextureManager().CreateTexture(
        kWidth, kHeight, 2, 1, 0, kByteFormat | kGammaFormatSigns, 0, kVolumeType);
    REQUIRE(texture != 0);
    kernel_xd3d::LockedBox box{};
    device.GetTextureManager().LockBox(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedBox>::FromHost(&box), {}, 0);
    REQUIRE(box.bits != 0);
    const auto slice_bytes = static_cast<size_t>(rex::i32{box.slice_pitch});
    auto* texels = device.GetMemory().GetView().TranslateVirtual<rex::u8*>(box.bits);
    std::memset(texels, first, slice_bytes);
    std::memset(texels + slice_bytes, second, slice_bytes);
    device.UnlockDeviceResource(texture, 0, 0);
    SetHostPixelShader(device, shader);
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };

  const xd3d::ShaderBytecode second_slice = GetDrawShaders().GetSecondSliceTexelShader();
  CHECK(count_pixels(second_slice, 192, 191) == 0);
  CHECK(count_pixels(second_slice, 191, 192) == kTargetPixels);
  // The 2D fetch reads the first slice, which has no linear copy.
  CHECK(count_pixels(GetDrawShaders().GetBlueTexelShader(), 191, 192) == kTargetPixels);
}

REX_TEST_CASE("an XD3D cube of one component of 8 bits has the gamma curve in each face", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetLastFaceTexelShader());
  constexpr rex::u32 kCubeType = 0x12;
  const auto count_pixels = [&](rex::u8 first_faces, rex::u8 last_face) {
    const rex::u32 texture = device.GetTextureManager().CreateTexture(
        kHeight, kHeight, 1, 1, 0, kByteFormat | kGammaFormatSigns, 0, kCubeType);
    REQUIRE(texture != 0);
    kernel_xd3d::LockedRect rect{};
    device.GetTextureManager().LockRect(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
    REQUIRE(rect.bits != 0);
    // The faces follow each other in the memory of the lock.
    const size_t face_bytes = static_cast<size_t>(rex::i32{rect.pitch}) * kHeight;
    auto* texels = device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits);
    std::memset(texels, first_faces, 5 * face_bytes);
    std::memset(texels + 5 * face_bytes, last_face, face_bytes);
    device.UnlockDeviceResource(texture, 0, 0);
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };

  CHECK(count_pixels(192, 191) == 0);
  CHECK(count_pixels(191, 192) == kTargetPixels);
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits that was created again has the gamma curve",
    "[gpu]") {
  ScalingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  const TitleTexture texture = CreateGammaByteTexture(device, 191);
  CHECK(CountTexturePixels(device, texture) == 0);

  // The texture takes the scale of the surface, and the unlock creates it again without a scale.
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  ClearSurface(device, surface, 0xFFA0A0A0);
  ResolveTarget(device, texture.address);
  states.SetRenderTarget(0, target);
  CHECK(CountTexturePixels(device, texture) == kTargetPixels);
  CHECK(GetInfo(device, texture.address).scale_x == 2.0f);
  device.UnlockDeviceResource(texture.address, 0, 0);
  CHECK(CountTexturePixels(device, texture) == 0);
  CHECK(GetInfo(device, texture.address).scale_x == 1.0f);
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits takes the gamma sign mode that the title sets "
    "later",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const auto check_signs = [&](rex::u32 texture) {
    auto* header =
        device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
    const auto count_pixels = [&] {
      device.GetStateManager().SetTexture(0, texture, 0);
      return CountTargetPixels(device);
    };
    CHECK(count_pixels() == kTargetPixels);
    const rex::u32 signs = header->fetch[0];
    header->fetch[0] = signs | kGammaFetchSigns;
    CHECK(count_pixels() == 0);
    header->fetch[0] = signs;
    CHECK(count_pixels() == kTargetPixels);
  };

  SECTION("a header of the title") {
    check_signs(CreateByteTitleTexture(device, AllocateTitleTexels(device, 191)).address);
  }
  SECTION("a texture that the renderer created") {
    check_signs(CreateFilledTexture(device, kByteFormat, 191));
  }
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits with gamma components shows the texels of each "
    "unlock",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());

  SECTION("a header of the title") {
    const TitleTexture texture = CreateGammaByteTexture(device, 191);
    CHECK(CountTexturePixels(device, texture) == 0);
    std::ranges::fill(texture.texels, rex::u8{192});
    device.UnlockDeviceResource(texture.address, 0, 0);
    CHECK(CountTexturePixels(device, texture) == kTargetPixels);
    std::ranges::fill(texture.texels, rex::u8{191});
    device.UnlockDeviceResource(texture.address, 0, 0);
    CHECK(CountTexturePixels(device, texture) == 0);
  }
  SECTION("a texture that the renderer created") {
    const rex::u32 texture = CreateFilledTexture(device, kByteFormat | kGammaFormatSigns, 191);
    const auto count_pixels = [&] {
      device.GetStateManager().SetTexture(0, texture, 0);
      return CountTargetPixels(device);
    };
    CHECK(count_pixels() == 0);
    FillLockedTexture(device, texture, 192);
    CHECK(count_pixels() == kTargetPixels);
    FillLockedTexture(device, texture, 191);
    CHECK(count_pixels() == 0);
  }
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits with gamma components reads the texels of the "
    "title once at its load",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();

  // The renderer does not see a write of the title before the unlock.
  SECTION("a header of the title") {
    const TitleTexture texture = CreateGammaByteTexture(device, 191);
    REQUIRE(textures.GetHostTexture(texture.address));
    std::ranges::fill(texture.texels, rex::u8{192});
    CHECK(CountTexturePixels(device, texture) == 0);
    device.UnlockDeviceResource(texture.address, 0, 0);
    CHECK(CountTexturePixels(device, texture) == kTargetPixels);
  }
  SECTION("a second header of the same texels") {
    const rex::u32 texels = AllocateTitleTexels(device, 191);
    const TitleTexture stored = CreateByteTitleTexture(device, texels);
    CHECK(CountTexturePixels(device, stored) == kTargetPixels);
    const TitleTexture gamma = CreateByteTitleTexture(device, texels);
    gamma.header->fetch[0] = gamma.header->fetch[0] | kGammaFetchSigns;
    REQUIRE(textures.GetHostTexture(gamma.address));
    std::ranges::fill(gamma.texels, rex::u8{192});
    CHECK(CountTexturePixels(device, gamma) == 0);
    device.UnlockDeviceResource(gamma.address, 0, 0);
    CHECK(CountTexturePixels(device, gamma) == kTargetPixels);
  }
  SECTION("a header that gets the sign mode later reads them again") {
    const TitleTexture texture = CreateByteTitleTexture(device, AllocateTitleTexels(device, 192));
    CHECK(CountTexturePixels(device, texture) == kTargetPixels);
    std::ranges::fill(texture.texels, rex::u8{100});
    const rex::u32 signs = texture.header->fetch[0];
    texture.header->fetch[0] = signs | kGammaFetchSigns;
    CHECK(CountTexturePixels(device, texture) == 0);
    // Both textures have the texels of the second read.
    texture.header->fetch[0] = signs;
    CHECK(CountTexturePixels(device, texture) == 0);
  }
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits with gamma components that the renderer created "
    "reads its texels once at its unlock",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  constexpr rex::u32 kTextureType = 3;
  const rex::u32 texture = textures.CreateTexture(kWidth, kHeight, 1, 1, 0,
                                                  kByteFormat | kGammaFormatSigns, 0, kTextureType);
  REQUIRE(texture != 0);
  kernel_xd3d::LockedRect rect{};
  textures.LockRect(texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect),
                    {}, 0);
  REQUIRE(rect.bits != 0);
  const std::span<rex::u8> texels{
      device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits),
      static_cast<size_t>(rex::i32{rect.pitch}) * kHeight};
  const auto count_pixels = [&] {
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  std::ranges::fill(texels, rex::u8{191});
  device.UnlockDeviceResource(texture, 0, 0);

  // The renderer does not see a write of the title after the unlock.
  std::ranges::fill(texels, rex::u8{192});
  CHECK(count_pixels() == 0);
  textures.ReloadTexture(texture);
  CHECK(count_pixels() == kTargetPixels);
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits with gamma components has linear values in each "
    "level",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetSecondLevelTexelShader());
  constexpr rex::u32 kMipOffset = 0x4000;
  const auto count_pixels = [&](rex::u32 signs, rex::u8 value) {
    const rex::u32 texels = AllocateTitleTexels(device, value);
    const TitleTexture texture = CreateByteTitleTexture(device, texels);
    std::ranges::fill(texture.texels.first(kMipOffset), rex::u8{0});
    texture.header->fetch[0] = texture.header->fetch[0] | signs;
    ChangeHeader(texture, [texels](rex::xenos::TextureFetch& fetch) {
      fetch.mip_filter = rex::xenos::TextureFilter::kPoint;
      fetch.mip_max_level = 1;
      fetch.mip_address = (texels + kMipOffset) >> 12;
    });
    return CountTexturePixels(device, texture);
  };

  CHECK(count_pixels(0, 191) == kTargetPixels);
  CHECK(count_pixels(kGammaFetchSigns, 191) == 0);
  CHECK(count_pixels(kGammaFetchSigns, 192) == kTargetPixels);
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits with gamma components and a level without "
    "readable memory has its stored values",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const auto count_pixels = [&](bool readable) {
    const TitleTexture texture = CreateGammaByteTexture(device, 191);
    const rex::u32 mips = AllocateTitleTexels(device, 191);
    if (!readable) {
      const rex::Result<void> freed = device.GetMemory().Free(mips);
      REQUIRE(freed);
    }
    ChangeHeader(texture, [mips](rex::xenos::TextureFetch& fetch) {
      fetch.mip_filter = rex::xenos::TextureFilter::kPoint;
      fetch.mip_max_level = 1;
      fetch.mip_address = mips >> 12;
    });
    return CountTexturePixels(device, texture);
  };

  CHECK(count_pixels(true) == 0);
  CHECK(count_pixels(false) == kTargetPixels);
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits that the renderer writes has its values until the "
    "next unlock",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  const auto clear = [&](rex::u32 texture) {
    xd3d::HostTexture* cleared = textures.GetHostTexture(texture);
    REQUIRE(cleared);
    textures.ClearTexture(*cleared, {0.75f, 0.75f, 0.75f, 0.75f});
  };

  SECTION("a header of the title") {
    const TitleTexture texture = CreateGammaByteTexture(device, 191);
    CHECK(CountTexturePixels(device, texture) == 0);

    ClearToGray(device);
    ResolveTarget(device, texture.address);
    CHECK(CountTexturePixels(device, texture) == kTargetPixels);
    device.UnlockDeviceResource(texture.address, 0, 0);
    CHECK(CountTexturePixels(device, texture) == 0);

    clear(texture.address);
    CHECK(CountTexturePixels(device, texture) == kTargetPixels);
    device.UnlockDeviceResource(texture.address, 0, 0);
    CHECK(CountTexturePixels(device, texture) == 0);
  }
  SECTION("a texture that the renderer created") {
    const rex::u32 texture = CreateFilledTexture(device, kByteFormat | kGammaFormatSigns, 191);
    const auto count_pixels = [&] {
      device.GetStateManager().SetTexture(0, texture, 0);
      return CountTargetPixels(device);
    };
    CHECK(count_pixels() == 0);
    clear(texture);
    CHECK(count_pixels() == kTargetPixels);
    FillLockedTexture(device, texture, 191);
    CHECK(count_pixels() == 0);
  }
  SECTION("a texture that the renderer created and wrote before the first fetch") {
    const rex::u32 texture = CreateFilledTexture(device, kByteFormat | kGammaFormatSigns, 191);
    const auto count_pixels = [&] {
      device.GetStateManager().SetTexture(0, texture, 0);
      return CountTargetPixels(device);
    };
    clear(texture);
    CHECK(count_pixels() == kTargetPixels);
    FillLockedTexture(device, texture, 191);
    CHECK(count_pixels() == 0);
    FillLockedTexture(device, texture, 192);
    CHECK(count_pixels() == kTargetPixels);
  }
  SECTION("a texture that the renderer created and wrote before the first lock") {
    constexpr rex::u32 kTextureType = 3;
    const rex::u32 texture = textures.CreateTexture(
        kWidth, kHeight, 1, 1, 0, kByteFormat | kGammaFormatSigns, 0, kTextureType);
    REQUIRE(texture != 0);
    clear(texture);
    FillLockedTexture(device, texture, 191);
    device.GetStateManager().SetTexture(0, texture, 0);
    CHECK(CountTargetPixels(device) == 0);
  }
  SECTION("a lock without a write keeps the values that the renderer wrote") {
    const rex::u32 texture = CreateFilledTexture(device, kByteFormat | kGammaFormatSigns, 191);
    clear(texture);
    constexpr rex::u32 kReadOnly = 0x10;
    kernel_xd3d::LockedRect rect{};
    textures.LockRect(texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect),
                      {}, kReadOnly);
    REQUIRE(rect.bits != 0);
    device.UnlockDeviceResource(texture, 0, 0);
    device.GetStateManager().SetTexture(0, texture, 0);
    CHECK(CountTargetPixels(device) == kTargetPixels);
  }
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits that the title holds a lock of keeps its texels",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texture = CreateFilledTexture(device, kByteFormat | kGammaFormatSigns, 191);
  const auto count_pixels = [&] {
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  kernel_xd3d::LockedRect rect{};
  device.GetTextureManager().LockRect(
      texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
  REQUIRE(rect.bits != 0);
  const std::span<rex::u8> texels{
      device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits),
      static_cast<size_t>(rex::i32{rect.pitch}) * kHeight};

  // The first fetch is during the lock, and the texture has the texels of the last unlock.
  std::ranges::fill(texels, rex::u8{192});
  CHECK(count_pixels() == 0);
  device.UnlockDeviceResource(texture, 0, 0);
  CHECK(count_pixels() == kTargetPixels);
  FillLockedTexture(device, texture, 191);
  CHECK(count_pixels() == 0);
}

REX_TEST_CASE(
    "a host write to an XD3D texture of one component of 8 bits with gamma components has the "
    "gamma curve",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  const TitleTexture texture = CreateGammaByteTexture(device, 192);
  CHECK(CountTexturePixels(device, texture) == kTargetPixels);
  xd3d::HostTexture* written = textures.GetHostTexture(texture.address);
  REQUIRE(written);
  const auto write = [&](rex::u8 value) {
    const std::vector<rex::u8> texels(kTargetPixels, value);
    textures.WriteHostTexture(*written, 0, 0, std::as_bytes(std::span(texels)), kWidth);
  };

  write(191);
  CHECK(CountTexturePixels(device, texture) == 0);
  write(192);
  CHECK(CountTexturePixels(device, texture) == kTargetPixels);
}

REX_TEST_CASE("XD3D textures of other formats without an sRGB format keep their stored values",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  using rex::xenos::TextureFormat;
  // The value 160 is 0.63 before the curve and 0.38 after it.
  constexpr rex::u8 kValue = 160;

  SECTION("two components of 8 bits") {
    const rex::u32 texture = CreateFilledTexture(
        device, static_cast<rex::u32>(TextureFormat::k_8_8) | kGammaFormatSigns, kValue);
    device.GetStateManager().SetTexture(0, texture, 0);
    CHECK(CountTargetPixels(device) == kTargetPixels);
  }
  SECTION("a block format of one component") {
    constexpr rex::u32 kTextureType = 3;
    constexpr size_t kBlockBytes = 8;
    const rex::u32 texture = device.GetTextureManager().CreateTexture(
        kWidth, kHeight, 1, 1, 0, static_cast<rex::u32>(TextureFormat::k_DXT5A) | kGammaFormatSigns,
        0, kTextureType);
    REQUIRE(texture != 0);
    kernel_xd3d::LockedRect rect{};
    device.GetTextureManager().LockRect(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
    REQUIRE(rect.bits != 0);
    const std::span<rex::u8> blocks{
        device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits),
        static_cast<size_t>(rex::i32{rect.pitch}) * (kHeight / 4)};
    std::ranges::fill(blocks, rex::u8{0});
    for (size_t block = 0; block < blocks.size(); block += kBlockBytes) {
      blocks[block] = kValue;
      blocks[block + 1] = kValue;
    }
    device.UnlockDeviceResource(texture, 0, 0);
    device.GetStateManager().SetTexture(0, texture, 0);
    CHECK(CountTargetPixels(device) == kTargetPixels);
  }
}

REX_TEST_CASE("an XD3D texture of a packed color format has the components of its texels",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const auto count_pixels = [&](rex::xenos::TextureFormat format, rex::u8 value) {
    device.GetStateManager().SetTexture(
        0, CreateFilledTexture(device, static_cast<rex::u32>(format) | kColorSwizzle, value), 0);
    return CountTargetPixels(device);
  };
  using Format = rex::xenos::TextureFormat;
  for (const Format format : {Format::k_5_6_5, Format::k_1_5_5_5, Format::k_4_4_4_4,
                              Format::k_10_11_11, Format::k_11_11_10}) {
    CAPTURE(static_cast<rex::u32>(format));
    CHECK(count_pixels(format, 0xFF) == kTargetPixels);
    CHECK(count_pixels(format, 0) == 0);
  }
  // The third component has the high bits.
  CHECK(count_pixels(Format::k_5_6_5, 0xF8) == kTargetPixels);
  CHECK(count_pixels(Format::k_5_6_5, 0x1F) == 0);
}

REX_TEST_CASE("a filled XD3D texture has the luminance in L8 and the alpha in A8", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  rex::kernel::FunctionDispatcher& dispatcher =
      rex::kernel::GetFunctionDispatcher(renderer.GetRuntime());
  constexpr rex::u32 kCodeBase = 0x8F000000;
  REQUIRE(dispatcher.InitializeFunctionTable(kCodeBase, 0x10000, kCodeBase, 0x100000,
                                             /*is_entrypoint=*/true));
  const rex::u32 callback = dispatcher.AllocateThunk(&FillWithColor, 0);
  REQUIRE(callback != 0);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  constexpr rex::u32 kL8 = 0x28000002;
  constexpr rex::u32 kA8 = 0x04900002;
  constexpr rex::u32 kTextureType = 3;
  constexpr rex::u32 kBlueSwizzleMask = 7u << (1 + 2 * 3);
  const auto count_pixels = [&](rex::u32 format, const std::array<rex::f32, 4>& color) {
    const rex::u32 texture =
        device.GetTextureManager().CreateTexture(1, 1, 1, 1, 0, format, 0, kTextureType);
    REQUIRE(texture != 0);
    g_fill_color = color;
    CHECK(device.GetTextureManager().FillTexture(texture, callback, 0) == 0);
    // The shader reads blue, which then selects the only component of either format.
    auto* header =
        device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
    header->fetch[3] = header->fetch[3] & ~kBlueSwizzleMask;
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };

  CHECK(count_pixels(kL8, {0.0f, 1.0f, 0.0f, 0.0f}) == kTargetPixels);
  CHECK(count_pixels(kL8, {1.0f, 0.0f, 1.0f, 1.0f}) == 0);
  CHECK(count_pixels(kA8, {0.0f, 0.0f, 0.0f, 1.0f}) == kTargetPixels);
  CHECK(count_pixels(kA8, {1.0f, 1.0f, 1.0f, 0.0f}) == 0);
}

REX_TEST_CASE("an XD3D texture swaps the bytes of whole words at the end of a row", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  constexpr rex::u32 kEndianShift = 6;
  constexpr rex::u32 kTextureType = 3;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  // The first texel of a row of one texel is the byte that the swap moves to address 0.
  const auto count_pixels = [&](rex::xenos::Endian endian, rex::u32 written_byte,
                                bool from_title_header) {
    const rex::u32 texture = device.GetTextureManager().CreateTexture(
        1, 1, 1, 1, 0,
        static_cast<rex::u32>(rex::xenos::TextureFormat::k_8) |
            (static_cast<rex::u32>(endian) << kEndianShift),
        0, kTextureType);
    REQUIRE(texture != 0);
    if (from_title_header) {
      const rex::Result<rex::u32> address =
          device.GetMemory().Allocate(0x2000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
      REQUIRE(address);
      view.TranslateVirtual<rex::u8*>(*address + 0x1000)[written_byte] = 0xFF;
      auto* header = view.TranslateVirtual<kernel_xd3d::TextureHeader*>(*address);
      *header = *view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(texture);
      header->fetch[1] = header->fetch[1] | (*address + 0x1000);
      device.GetStateManager().SetTexture(0, *address, 0);
      return CountTargetPixels(device);
    }
    kernel_xd3d::LockedRect rect{};
    device.GetTextureManager().LockRect(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
    REQUIRE(rect.bits != 0);
    view.TranslateVirtual<rex::u8*>(rect.bits)[written_byte] = 0xFF;
    device.UnlockDeviceResource(texture, 0, 0);
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  using rex::xenos::Endian;
  for (const auto& [endian, byte] :
       {std::pair{Endian::kNone, 0u}, std::pair{Endian::k8in16, 1u}, std::pair{Endian::k8in32, 3u},
        std::pair{Endian::k16in32, 2u}}) {
    CAPTURE(static_cast<rex::u32>(endian));
    for (const bool from_title_header : {false, true}) {
      CAPTURE(from_title_header);
      CHECK(count_pixels(endian, byte, from_title_header) == kTargetPixels);
      CHECK(count_pixels(endian, byte ^ 1, from_title_header) == 0);
    }
  }
}

REX_TEST_CASE("an XD3D unlock of a tiled texture reads its texels from the tiled layout", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetSecondRowTexelShader());
  constexpr rex::u32 kTiled = 1u << 8;
  constexpr rex::u32 kTextureType = 3;
  constexpr rex::u32 kSize = 32;
  const auto count_pixels = [&](bool second_row_of_pitch) {
    const rex::u32 texture = device.GetTextureManager().CreateTexture(
        kSize, kSize, 1, 1, 0, kFormat | kTiled | kColorSwizzle, 0, kTextureType);
    REQUIRE(texture != 0);
    kernel_xd3d::LockedRect rect{};
    device.GetTextureManager().LockRect(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
    REQUIRE(rect.bits != 0);
    CHECK(rex::i32{rect.pitch} == static_cast<rex::i32>(kSize * sizeof(rex::u32)));
    const rex::i32 tiled_offset = rex::xenos::GetTiledOffset2D(0, 1, kSize, 2);
    const rex::i32 offset = second_row_of_pitch ? rex::i32{rect.pitch} : tiled_offset;
    std::memset(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits) + offset, 0xFF,
                sizeof(rex::u32));
    device.UnlockDeviceResource(texture, 0, 0);
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  CHECK(count_pixels(false) == kTargetPixels);
  CHECK(count_pixels(true) == 0);
}

REX_TEST_CASE("an XD3D upload keeps 16 bit floats with the exponent 31 finite", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kTextureType = 3;
  const auto count_pixels = [&](rex::u16 value, const xd3d::ShaderBytecode& shader) {
    SetHostPixelShader(device, shader);
    const rex::u32 texture = device.GetTextureManager().CreateTexture(
        1, 1, 1, 1, 0,
        static_cast<rex::u32>(rex::xenos::TextureFormat::k_16_16_16_16_FLOAT) | kColorSwizzle, 0,
        kTextureType);
    REQUIRE(texture != 0);
    kernel_xd3d::LockedRect rect{};
    device.GetTextureManager().LockRect(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
    REQUIRE(rect.bits != 0);
    std::array<rex::u16, 4> texel{};
    texel.fill(value);
    std::memcpy(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits), texel.data(),
                sizeof(texel));
    device.UnlockDeviceResource(texture, 0, 0);
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  // A comparison with a NaN is false.
  CHECK(count_pixels(0x7E00, GetDrawShaders().GetBlueTexelShader()) == kTargetPixels);
  CHECK(count_pixels(0xFE00, GetDrawShaders().GetNegativeTexelShader()) == kTargetPixels);
}

REX_TEST_CASE("an XD3D texture takes the sign modes and the swizzle that the title sets later",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texture = CreateFilledTexture(device, kFormat | kColorSwizzle, 160);
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
  const auto count_pixels = [&] {
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };
  CHECK(count_pixels() == kTargetPixels);

  constexpr rex::u32 kGammaColors = 0x3Fu << 2;
  const rex::u32 signs = header->fetch[0];
  header->fetch[0] = signs | kGammaColors;
  CHECK(count_pixels() == 0);
  header->fetch[0] = signs;
  CHECK(count_pixels() == kTargetPixels);

  constexpr rex::u32 kZeroBlueSwizzle = 4u << (1 + 2 * 3);
  header->fetch[3] = header->fetch[3] | kZeroBlueSwizzle;
  CHECK(count_pixels() == 0);
}

REX_TEST_CASE("an XD3D depth texture has its depth in every component that the swizzle selects",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  constexpr rex::u32 kTextureType = 3;
  constexpr rex::u32 kZeroBlueSwizzle = 4u << (18 + 2 * 3);
  const auto count_pixels = [&](rex::u32 format) {
    const rex::u32 texture =
        device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, 1, 0, format, 0, kTextureType);
    REQUIRE(texture != 0);
    device.GetStateManager().SetTexture(0, texture, 0);
    return CountTargetPixels(device);
  };

  // The first use of the texture clears its depth to 1.
  CHECK(count_pixels(kDepthFormat) == kTargetPixels);
  CHECK(count_pixels(kDepthFormat | kZeroBlueSwizzle) == 0);
}

REX_TEST_CASE("a read only lock of an XD3D texture keeps the content of a resolve", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFFFFFFFF, 1.0, 0, 0);
  const rex::u32 texture = CreateColorTexture(device);
  ResolveTarget(device, texture);
  device.GetStateManager().SetTexture(0, texture, 0);

  constexpr rex::u32 kReadOnly = 0x10;
  const auto lock = [&](rex::u32 flags) {
    kernel_xd3d::LockedRect rect{};
    device.GetTextureManager().LockRect(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, flags);
    CHECK(rect.bits != 0);
    device.UnlockDeviceResource(texture, 0, 0);
  };
  lock(kReadOnly);
  CHECK(CountTargetPixels(device) == kTargetPixels);
  lock(0);
  CHECK(CountTargetPixels(device) == 0);
}

REX_TEST_CASE("an XD3D texture has the texels written between two nested unlocks", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texture = CreateColorTexture(device);
  const auto lock = [&] {
    kernel_xd3d::LockedRect rect{};
    device.GetTextureManager().LockRect(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
    REQUIRE(rect.bits != 0);
    return rect;
  };
  lock();
  const kernel_xd3d::LockedRect rect = lock();
  device.UnlockDeviceResource(texture, 0, 0);
  std::memset(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits), 0xFF,
              static_cast<size_t>(rex::i32{rect.pitch}) * kHeight);
  device.UnlockDeviceResource(texture, 0, 0);
  device.GetStateManager().SetTexture(0, texture, 0);
  CHECK(CountTargetPixels(device) == kTargetPixels);
}

REX_TEST_CASE("ReloadTexture shows texels written to an XD3D texture after its unlock", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texture = CreateColorTexture(device);
  kernel_xd3d::LockedRect rect{};
  device.GetTextureManager().LockRect(
      texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
  REQUIRE(rect.bits != 0);
  auto* texels = device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits);
  const size_t size = static_cast<size_t>(rex::i32{rect.pitch}) * kHeight;
  std::memset(texels, 0, size);
  device.UnlockDeviceResource(texture, 0, 0);
  device.GetStateManager().SetTexture(0, texture, 0);
  rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == 0);

  std::memset(texels, 0xFF, size);
  device.GetTextureManager().ReloadTexture(texture);
  pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);
}

REX_TEST_CASE("an XD3D lock of a rectangle of a block format counts rows of blocks", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  constexpr rex::u32 kTextureType = 3;
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 texture = textures.CreateTexture(
      kWidth, kHeight, 1, 1, 0, static_cast<rex::u32>(rex::xenos::TextureFormat::k_DXT1), 0,
      kTextureType);
  REQUIRE(texture != 0);
  kernel_xd3d::LockedRect level{};
  textures.LockRect(texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&level),
                    {}, 0);
  REQUIRE(level.bits != 0);
  const kernel_xd3d::Rect area{.left = 8, .top = 2, .right = 16, .bottom = 4};
  kernel_xd3d::LockedRect rect{};
  textures.LockRect(texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect),
                    rex::memory::MappedPtr<const kernel_xd3d::Rect>::FromHost(&area), 0);
  constexpr rex::u32 kTexelsPerByte = 2;
  CHECK(rect.bits - level.bits ==
        2 * static_cast<rex::u32>(rex::i32{level.pitch}) + 8 / kTexelsPerByte);
}

REX_TEST_CASE("an XD3D unlock of a texture with a header of the title ends its lock", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const OriginalsTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  const rex::u32 source = CreateColorTexture(device);
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x10000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* header = view.TranslateVirtual<kernel_xd3d::TextureHeader*>(*address);
  *header = *view.TranslateVirtual<const kernel_xd3d::TextureHeader*>(source);
  header->fetch[1] = header->fetch[1] | (*address + 0x1000);
  REQUIRE(device.GetTextureManager().GetHostTexture(*address));
  const rex::u32 common = header->resource.common;
  kernel_xd3d::LockedRect rect{};

  for (int i = 0; i < 3; ++i) {
    device.GetTextureManager().LockRect(
        *address, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
    CHECK(header->resource.common == common + kLockCountStep);
    device.UnlockDeviceResource(*address, 0, 0);
    CHECK(header->resource.common == common);
  }
}

REX_TEST_CASE("the XD3D renderer adds a reference to the stream source it returns", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  const rex::u32 buffer = device.GetBufferManager().CreateVertexBuffer(64, 0, 0);
  REQUIRE(buffer != 0);
  const auto* header =
      device.GetMemory().GetView().TranslateVirtual<const kernel_xd3d::BufferHeader*>(buffer);
  device.GetStateManager().SetStreamSource(0, buffer, 0, 8, 0);
  const rex::u32 references = header->resource.reference_count;

  CHECK(device.GetStateManager().GetStreamSource(0, {}, {}) == buffer);
  CHECK(header->resource.reference_count == references + 1);
}

REX_TEST_CASE("XD3D UnsetAll keeps only the bound automatic surfaces", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const OriginalsTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x4000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  device.SetDeviceAddress(*address);
  g_title_device = {.device = &device};
  kernel_xd3d::PresentParameters parameters = MakeParameters(kWidth, kHeight);
  parameters.auto_depth_stencil = 1;
  REQUIRE(device.InitializeHardwareDevice(
              rex::memory::MappedPtr<const kernel_xd3d::PresentParameters>::FromHost(
                  &parameters)) == 1);
  xd3d::StateManager& states = device.GetStateManager();
  states.SetRenderTarget(0, CreateSurfaceOf(device, kWidth, kHeight));
  states.SetIndices(*address);

  states.UnsetAll();

  CHECK(states.GetIndices() == 0);
  rex::be_u32 stride = 0u;
  states.GetStreamSource(0, {}, rex::memory::MappedPtr<rex::be_u32>::FromHost(&stride));
  CHECK(stride == 4u);
  CHECK(states.GetHostRenderTarget(0) == nullptr);
  CHECK(states.GetHostDepthTarget() ==
        device.GetTextureManager().GetHostTexture(g_title_device.depth));

  states.SetRenderTarget(0, g_title_device.back_buffer);
  states.SetDepthStencilSurface(0);

  states.UnsetAll();

  CHECK(states.GetHostDepthTarget() == nullptr);
  CHECK_FALSE(GetInfo(device, g_title_device.back_buffer).has_content);
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF00FF00, 1.0, 0, 0);
  CHECK(GetInfo(device, g_title_device.back_buffer).has_content);
}

REX_TEST_CASE("the XD3D renderer saves its pipeline list again at the next start", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  CHECK(CountTargetPixels(device) == kTargetPixels);
  renderer.Detach();
  const std::vector<rex::u8> list = ReadPipelineList();

  renderer.RequireAttach(library);
  std::filesystem::remove(FindPipelineList());
  PrepareDraws(device);
  CHECK(CountTargetPixels(device) == kTargetPixels);
  renderer.Detach();
  CHECK(GetListedKeys(ReadPipelineList()) == GetListedKeys(list));
  CHECK(GetListWord(ReadPipelineList(), kListRunOffset) == GetListWord(list, kListRunOffset) + 1);
  std::filesystem::remove(FindPipelineList());

  renderer.RequireAttach(library);
  REQUIRE(device.GetShaderManager().PreparePipelines(std::as_bytes(std::span(list))));
  PrepareDraws(device);
  CHECK(CountTargetPixels(device) == kTargetPixels);
  SetDiscardingShader(device);
  CHECK(CountTargetPixels(device) == 0);
  renderer.Detach();
  CHECK(ReadPipelineList().size() > list.size());
}

REX_TEST_CASE("the XD3D pipeline list keeps the order in which the pipelines were first used",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  const auto draw_masks = [&device](std::span<const rex::u32> masks) {
    PrepareDraws(device);
    for (const rex::u32 mask : masks) {
      device.GetRegisters()->color_mask = mask;
      CHECK(CountTargetPixels(device) == kTargetPixels);
    }
  };
  std::array<rex::u32, 8> masks{1, 2, 3, 4, 5, 6, 7, 8};
  renderer.RequireAttach(library);
  draw_masks(masks);
  renderer.Detach();
  const std::vector<rex::u8> list = ReadPipelineList();
  std::vector<std::vector<rex::u8>> keys = GetListedKeys(list);
  REQUIRE(keys.size() == masks.size());
  std::filesystem::remove(FindPipelineList());

  std::ranges::reverse(masks);
  std::ranges::reverse(keys);
  renderer.RequireAttach(library);
  draw_masks(masks);
  renderer.Detach();
  CHECK(GetListedKeys(ReadPipelineList()) == keys);

  renderer.RequireAttach(library);
  REQUIRE(device.GetShaderManager().PreparePipelines(std::as_bytes(std::span(list))));
  draw_masks(std::array<rex::u32, 9>{9, 1, 2, 3, 4, 5, 6, 7, 8});
  renderer.Detach();
  std::vector<std::vector<rex::u8>> extended = GetListedKeys(ReadPipelineList());
  REQUIRE(extended.size() == keys.size() + 1);
  extended.pop_back();
  CHECK(extended == keys);
}

REX_TEST_CASE("an XD3D pipeline that no draw uses for 64 runs leaves the pipeline list", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  const auto draw_mask = [&device](rex::u32 mask) {
    device.GetRegisters()->color_mask = mask;
    CHECK(CountTargetPixels(device) == kTargetPixels);
  };
  renderer.RequireAttach(library);
  PrepareDraws(device);
  draw_mask(1);
  draw_mask(2);
  renderer.Detach();
  std::vector<rex::u8> list = ReadPipelineList();
  const std::vector<std::vector<rex::u8>> keys = GetListedKeys(list);
  REQUIRE(keys.size() == 2);
  CHECK(GetListWord(list, kListRunOffset) == 1);
  // The next start is run 101, the last one that keeps a pipeline of run 37.
  SetListWord(list, kListRunOffset, 100);
  SetListWord(list, GetListedRunOffset(list, 0), 37);
  SetListWord(list, GetListedRunOffset(list, 1), 37);
  REQUIRE(rex::platform::WriteHostFile(FindPipelineList(), list));

  renderer.RequireAttach(library);
  PrepareDraws(device);
  draw_mask(1);
  renderer.Detach();
  list = ReadPipelineList();
  CHECK(GetListedKeys(list) == keys);
  CHECK(GetListWord(list, kListRunOffset) == 101);
  CHECK(GetListWord(list, GetListedRunOffset(list, 0)) == 101);
  CHECK(GetListWord(list, GetListedRunOffset(list, 1)) == 37);

  renderer.RequireAttach(library);
  renderer.Detach();
  list = ReadPipelineList();
  CHECK(GetListedKeys(list) == std::vector<std::vector<rex::u8>>{keys[0]});
  CHECK(GetListWord(list, kListRunOffset) == 102);
  CHECK(GetListWord(list, GetListedRunOffset(list, 0)) == 101);
}

REX_TEST_CASE("the XD3D renderer keeps its pipeline list when the shader cache changes", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  CHECK(CountTargetPixels(device) == kTargetPixels);
  renderer.Detach();
  const std::vector<rex::u8> list = ReadPipelineList();

  DrawTitleImage other;
  other.image.shader_cache = &GetOtherShaderCache;
  renderer.RequireAttach(other);
  std::filesystem::remove(FindPipelineList());
  PrepareDraws(device);
  CHECK(CountTargetPixels(device) == kTargetPixels);
  renderer.Detach();
  CHECK(GetListedKeys(ReadPipelineList()) == GetListedKeys(list));

  other.image.shader_cache = &GetOtherLayoutCache;
  renderer.RequireAttach(other);
  CHECK(Contains(device.GetShaderManager().PreparePipelines(std::as_bytes(std::span(list))),
                 "shader layout"));
}

REX_TEST_CASE("an XD3D draw uses the new bytecode of a replaced shader", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  CHECK(CountTargetPixels(device) == kTargetPixels);

  const xd3d::ShaderBytecode pixel = GetDrawShaders().GetPixelShader();
  const rex::u64 hash = rex::HashXXH3(kD3D12 ? pixel.d3d12 : pixel.vulkan);
  device.GetShaderManager().ReplaceShader(hash, GetDrawShaders().GetNegativeTexelShader());
  CHECK(CountTargetPixels(device) == 0);
  device.GetShaderManager().ReplaceShader(hash, pixel);
  CHECK(CountTargetPixels(device) == kTargetPixels);
}

REX_TEST_CASE("the replacement of an XD3D shader after the renderer stopped logs an error",
              "[gpu]") {
  xd3d::RenderDevice device;
  {
    XD3DRendererFixture renderer(device);
    const XD3DTitleImage library;
    renderer.RequireAttach(library);
  }
  rex::log::LogCaptureSink sink;
  auto sink_guard = REX_LOGGER().AddSink(sink);
  const rex::u64 last = sink.GetLatestSequence();
  device.GetShaderManager().ReplaceShader(1, {});
  sink_guard.Reset();
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(last, messages);
  const bool logged = std::ranges::any_of(messages, [](const rex::log::CapturedMessage& message) {
    return message.level == rex::log::Level::kError &&
           message.text.contains("Shader 0000000000000001 was not replaced");
  });
  CHECK(logged);
}

REX_TEST_CASE("XD3D logs a vertex format that is missing from the shader layout", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  library.image.shader_cache = &GetOneFormatCache;
  renderer.RequireAttach(library);
  const auto logs_error = [&device](rex::xenos::VertexFormat format) {
    std::array<kernel_xd3d::VertexElement, 2> elements = GetPositionElements();
    elements[0].type = static_cast<rex::u32>(format);
    rex::log::LogCaptureSink sink;
    auto sink_guard = REX_LOGGER().AddSink(sink);
    const rex::u64 last = sink.GetLatestSequence();
    CHECK(device.GetShaderManager().CreateVertexDeclaration(
              rex::memory::MappedPtr<const kernel_xd3d::VertexElement>::FromHost(
                  elements.data())) != 0);
    sink_guard.Reset();
    std::vector<rex::log::CapturedMessage> messages;
    sink.CopySince(last, messages);
    return std::ranges::any_of(messages, [](const rex::log::CapturedMessage& message) {
      return message.level == rex::log::Level::kError &&
             message.text.contains("(32_32_FLOAT) is missing from vertex_formats");
    });
  };
  CHECK_FALSE(logs_error(rex::xenos::VertexFormat::k_8_8_8_8));
  CHECK(logs_error(rex::xenos::VertexFormat::k_32_32_FLOAT));
}

REX_TEST_CASE("an XD3D draw covers the target after its missing shader is added", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);

  constexpr rex::u32 kVirtualSize = 0x30;
  constexpr rex::u32 kPhysicalSize = 0x10;
  std::array<rex::u8, kVirtualSize + kPhysicalSize> container{};
  const std::array<rex::be_u32, 3> words{0x102A1100, kVirtualSize, kPhysicalSize};
  std::memcpy(container.data(), words.data(), sizeof(words));
  const rex::Result<rex::u64> hash = rex::xenos::GetShaderHash(container);
  REQUIRE(hash);
  const rex::Result<rex::u32> function =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(function);
  std::memcpy(device.GetMemory().GetView().TranslateVirtual(*function), container.data(),
              container.size());
  const rex::u32 pixel = device.GetShaderManager().CreatePixelShader(*function);
  REQUIRE(pixel != 0);
  device.GetStateManager().SetPixelShader(pixel);
  CHECK_FALSE(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));

  device.GetShaderManager().ReplaceShader(*hash, GetDrawShaders().GetPixelShader());
  CHECK(CountTargetPixels(device) == kTargetPixels);
}

REX_TEST_CASE("an XD3D draw uses the pipeline that the project prepared for it", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  const auto draw_both_shaders = [&device] {
    CHECK(CountTargetPixels(device) == kTargetPixels);
    SetDiscardingShader(device);
    CHECK(CountTargetPixels(device) == 0);
  };
  renderer.RequireAttach(library);
  PrepareDraws(device);
  draw_both_shaders();
  renderer.Detach();
  const std::vector<rex::u8> list = ReadPipelineList();
  std::filesystem::remove(FindPipelineList());

  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const xd3d::HostTexture* target = states.GetHostRenderTarget(0);
  REQUIRE(target);
  xd3d::PipelineRequest request;
  request.state = states.GetDrawState();
  request.vertex_declaration = states.GetVertexDeclaration();
  request.strides[0] = 2 * sizeof(rex::be_f32);
  request.render_target_formats[0] = device.GetTextureManager().GetTextureInfo(*target).format;
  request.primitive = rex::xenos::PrimitiveType::kTriangleStrip;
  for (int i = 0; i < 16; ++i) {
    request.primitive_restart = i % 2 != 0;
    device.GetShaderManager().PreparePipeline(request);
  }
  // No draw uses this one.
  request.primitive = rex::xenos::PrimitiveType::kLineStrip;
  device.GetShaderManager().PreparePipeline(request);
  const rex::u32 mode_control = device.GetRegisters()->mode_control;
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.value = mode_control;
  mode.multi_prim_ib_ena = 1;
  device.GetRegisters()->mode_control = mode.value;
  CHECK(CountTargetPixels(device) == kTargetPixels);
  device.GetRegisters()->mode_control = mode_control;
  draw_both_shaders();
  renderer.Detach();
  CHECK(GetListedKeys(ReadPipelineList()).size() == GetListedKeys(list).size() + 1);
}

REX_TEST_CASE("an XD3D draw uses the pipeline of a request with vertex elements", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  // True when a draw of the target needs a pipeline that nothing queued.
  const auto builds_unknown_pipeline = [&device] {
    rex::log::LogCaptureSink sink;
    auto sink_guard = REX_LOGGER().AddSink(sink);
    const rex::u64 last = sink.GetLatestSequence();
    CHECK(CountTargetPixels(device) == kTargetPixels);
    sink_guard.Reset();
    std::vector<rex::log::CapturedMessage> messages;
    sink.CopySince(last, messages);
    return std::ranges::any_of(messages, [](const rex::log::CapturedMessage& message) {
      return message.text.contains("A draw built the unknown pipeline");
    });
  };
  renderer.RequireAttach(library);
  PrepareDraws(device);
  CHECK(builds_unknown_pipeline());
  renderer.Detach();

  const std::array<kernel_xd3d::VertexElement, 2> elements = GetPositionElements();
  // Without and with the end element.
  for (const size_t count : {size_t{1}, size_t{2}}) {
    std::filesystem::remove(FindPipelineList());
    renderer.RequireAttach(library);
    PrepareDraws(device);
    xd3d::StateManager& states = device.GetStateManager();
    const xd3d::HostTexture* target = states.GetHostRenderTarget(0);
    REQUIRE(target);
    xd3d::PipelineRequest request;
    request.state = states.GetDrawState();
    request.elements = std::span(elements).first(count);
    request.strides[0] = 2 * sizeof(rex::be_f32);
    request.render_target_formats[0] = device.GetTextureManager().GetTextureInfo(*target).format;
    request.primitive = rex::xenos::PrimitiveType::kTriangleStrip;
    device.GetShaderManager().PreparePipeline(request);
    CHECK_FALSE(builds_unknown_pipeline());
    renderer.Detach();
  }
}

REX_TEST_CASE("a prepared XD3D pipeline has the user clip planes of its draw state", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  const auto draw_without_planes = [&device] {
    device.GetRegisters()->clip_control = 0;
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  const auto draw_with_plane = [&device] {
    SetOnlyClipPlane(device, 0, {1.0f, 0.0f, 0.0f, 0.0f});
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  };
  PrepareDraws(device);
  draw_with_plane();
  draw_without_planes();
  renderer.Detach();
  const std::vector<std::vector<rex::u8>> keys = GetListedKeys(ReadPipelineList());
  REQUIRE(keys.size() == 2);
  std::filesystem::remove(FindPipelineList());

  // The list has the order in which the pipelines were requested.
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetOnlyClipPlane(device, 0, {1.0f, 0.0f, 0.0f, 0.0f});
  xd3d::StateManager& states = device.GetStateManager();
  const xd3d::HostTexture* target = states.GetHostRenderTarget(0);
  REQUIRE(target);
  xd3d::PipelineRequest request;
  request.state = states.GetDrawState();
  request.vertex_declaration = states.GetVertexDeclaration();
  request.strides[0] = 2 * sizeof(rex::be_f32);
  request.render_target_formats[0] = device.GetTextureManager().GetTextureInfo(*target).format;
  request.primitive = rex::xenos::PrimitiveType::kTriangleStrip;
  device.GetShaderManager().PreparePipeline(request);
  draw_without_planes();
  draw_with_plane();
  renderer.Detach();
  CHECK(GetListedKeys(ReadPipelineList()) == keys);
}

REX_TEST_CASE("the XD3D pipeline progress counts the saved and the prepared pipelines", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  xd3d::ShaderManager& shaders = device.GetShaderManager();
  CHECK(shaders.GetPipelineProgress().total == 0);
  renderer.RequireAttach(library);
  PrepareDraws(device);
  for (const rex::u32 mask : {1u, 2u}) {
    device.GetRegisters()->color_mask = mask;
    CHECK(CountTargetPixels(device) == kTargetPixels);
  }
  renderer.Detach();
  CHECK(shaders.GetPipelineProgress().built == 0);
  CHECK(shaders.GetPipelineProgress().total == 0);

  renderer.RequireAttach(library);
  const xd3d::PipelineProgress saved = WaitForPipelines(shaders);
  CHECK(saved.total == 2);
  CHECK(saved.built == 2);

  PrepareDraws(device);
  const rex::u32 before = WaitForPipelines(shaders).total;
  xd3d::StateManager& states = device.GetStateManager();
  const xd3d::HostTexture* target = states.GetHostRenderTarget(0);
  REQUIRE(target);
  xd3d::PipelineRequest request;
  request.state = states.GetDrawState();
  request.vertex_declaration = states.GetVertexDeclaration();
  request.strides[0] = 2 * sizeof(rex::be_f32);
  request.render_target_formats[0] = device.GetTextureManager().GetTextureInfo(*target).format;
  // No pipeline of the list is for lines.
  request.primitive = rex::xenos::PrimitiveType::kLineStrip;
  shaders.PreparePipeline(request);
  CHECK(shaders.GetPipelineProgress().total == before + 1);
  CHECK(WaitForPipelines(shaders).built == before + 1);
}

REX_TEST_CASE("an XD3D query batch counts the passed and all samples of its slots", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  constexpr rex::u32 kAllColors = 0xF;
  constexpr rex::u32 kSlotCount = 5;
  constexpr rex::u32 kCountsOffset = 0x100;
  const rex::u32 batch = AllocateTitleHeader(device);
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  auto* const header = view.TranslateVirtual<kernel_xd3d::OcclusionQueryBatchHeader*>(batch);
  const auto* const counts =
      view.TranslateVirtual<const kernel_xd3d::OcclusionQueryCounts*>(batch + kCountsOffset);
  header->slot_count = kSlotCount;
  header->tile_count = 1;
  header->slot_size = static_cast<rex::u32>(sizeof(kernel_xd3d::OcclusionQueryCounts));
  header->counts = batch + kCountsOffset;
  header->uncached_counts = batch + 2 * kCountsOffset;
  xd3d::QueryManager& queries = device.GetQueryManager();
  int draws = 0;
  int override_calls = 0;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& call) {
    ++override_calls;
    device.draw_manager->DrawBase(call);
  };
  const auto draw = [&](const auto& positions) {
    ++draws;
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, positions));
  };
  const auto clear_depth = [&device](rex::f64 depth) {
    device.GetDrawManager().Clear(0, {}, kClearDepth, 0, depth, 0, 0);
  };

  for (int frame = 0; frame < 2; ++frame) {
    CAPTURE(frame);
    header->issued_count = 0;
    header->next_slot = header->counts;
    std::memset(view.TranslateVirtual<rex::u8*>(batch + kCountsOffset), 0xED,
                kSlotCount * sizeof(kernel_xd3d::OcclusionQueryCounts));
    device.GetRegisters()->color_mask = 0;
    clear_depth(1.0);
    draw(kTargetStrip);
    CHECK(queries.IssueBatch(batch) == 0);
    draw(kTargetStrip);
    CHECK(queries.IssueBatch(batch) == 1);
    clear_depth(0.0);
    draw(kLeftStrip);
    CHECK(queries.IssueBatch(batch) == 2);
    // The failed samples of a draw that writes to a target are not counted.
    device.GetRegisters()->color_mask = kAllColors;
    draw(kLeftStrip);
    CHECK(queries.IssueBatch(batch) == 3);
    clear_depth(1.0);
    draw(kLeftStrip);
    Swap(device);
    draw(kTargetStrip);
    CHECK(override_calls == draws);
    CHECK(header->issued_count == 4);
    CHECK(header->next_slot == header->counts + 4 * header->slot_size);
    const rex::u32 common = header->resource.common;
    CHECK(queries.LockBatch(batch) == header->uncached_counts);
    CHECK(header->resource.common == common + kLockCountStep);

    constexpr std::array<rex::u64, 4> kPassed{0, kTargetPixels, kTargetPixels, kTargetPixels};
    constexpr std::array<rex::u64, 4> kTotal{0, kTargetPixels, 3 * kTargetPixels / 2,
                                             3 * kTargetPixels / 2};
    for (size_t slot = 0; slot < kPassed.size(); ++slot) {
      CAPTURE(slot);
      CHECK(counts[slot].passed[0] == kPassed[slot]);
      CHECK(counts[slot].total[0] == kTotal[slot]);
      CHECK(counts[slot].passed[1] == 0);
      CHECK(counts[slot].total[1] == 0);
    }
    queries.IssueBatch(batch);
    CHECK(queries.IssueBatch(batch) == kSlotCount);
    CHECK(header->issued_count == kSlotCount + 1);
  }
}

REX_TEST_CASE("an unfinished XD3D occlusion query returns one sample", "[gpu]") {
  constexpr rex::u32 kEnd = 1;
  constexpr rex::u32 kBegin = 2;
  constexpr rex::u32 kOcclusionType = 9;
  constexpr rex::u32 kUnwritten = 0xCDCDCDCD;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const rex::Result<rex::u32> query =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(query);
  const rex::u32 data = *query + 0x100;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  view.TranslateVirtual<rex::be_u32*>(*query)[1] = kOcclusionType;
  auto* counts = view.TranslateVirtual<rex::be_u32*>(data);
  std::fill_n(counts, 5, rex::be_u32(kUnwritten));
  xd3d::QueryManager& queries = device.GetQueryManager();

  queries.Issue(*query, kBegin);
  CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  queries.Issue(*query, kEnd);
  CHECK(queries.GetData(*query, data, 16, 0) == 1);
  CHECK(rex::u32{counts[0]} == 1u);
  CHECK(rex::u32{counts[1]} == 0u);
  CHECK(rex::u32{counts[2]} == 0u);
  CHECK(rex::u32{counts[3]} == 1u);

  const auto deadline = std::chrono::steady_clock::now() + 10s;
  rex::i32 pending = 1;
  while (pending != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
    pending = queries.GetData(*query, data, 16, 0);
  }
  CHECK(pending == 0);
  CHECK(rex::u32{counts[0]} == kTargetPixels);
  CHECK(rex::u32{counts[4]} == kUnwritten);
}

REX_TEST_CASE("an XD3D event query finishes without a swap", "[gpu]") {
  constexpr rex::u32 kEnd = 1;
  constexpr rex::u32 kEventType = 8;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  BindTarget(device);
  const rex::Result<rex::u32> query =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(query);
  const rex::u32 data = *query + 0x100;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  view.TranslateVirtual<rex::be_u32*>(*query)[1] = kEventType;
  const auto* value = view.TranslateVirtual<const rex::be_u32*>(data);
  xd3d::QueryManager& queries = device.GetQueryManager();
  const auto wait = [&] {
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (std::chrono::steady_clock::now() < deadline) {
      if (queries.GetData(*query, data, 4, 0) == 0) {
        return true;
      }
      std::this_thread::sleep_for(1ms);
    }
    return false;
  };

  CHECK(wait());
  CHECK(rex::u32{*value} == 1u);
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF00FF00, 1.0, 0, 0);
  queries.Issue(*query, kEnd);
  CHECK(queries.GetData(*query, data, 4, 0) == 1);
  CHECK(wait());
}

rex::u32 g_query_references = 0;

REX_FUNC(OriginalQueryRelease) {
  ctx.r3.u64 = g_query_references;
}

const rex::ppc::PPCOriginalFunction kQueryOriginals[] = {
    {"D3DQuery_Release", OriginalQueryRelease},
    {nullptr, nullptr},
};

REX_TEST_CASE("the last release of an XD3D query removes its result", "[gpu]") {
  constexpr rex::u32 kEnd = 1;
  constexpr rex::u32 kBegin = 2;
  constexpr rex::u32 kOcclusionType = 9;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  library.image.shim_originals = kQueryOriginals;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const rex::Result<rex::u32> query =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(query);
  const rex::u32 data = *query + 0x100;
  const rex::kernel::MemoryView view = device.GetMemory().GetView();
  view.TranslateVirtual<rex::be_u32*>(*query)[1] = kOcclusionType;
  const auto* count = view.TranslateVirtual<const rex::be_u32*>(data);
  xd3d::QueryManager& queries = device.GetQueryManager();
  const TitleThread title_thread(renderer.GetRuntime(), device.GetMemory());

  queries.Issue(*query, kBegin);
  CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
  queries.Issue(*query, kEnd);
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  rex::i32 pending = 1;
  while (pending != 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
    pending = queries.GetData(*query, data, 4, 0);
  }
  REQUIRE(pending == 0);
  REQUIRE(rex::u32{*count} == kTargetPixels);

  g_query_references = 1;
  CHECK(queries.Release(*query) == 1u);
  CHECK(queries.GetData(*query, data, 4, 0) == 0);
  CHECK(rex::u32{*count} == kTargetPixels);

  g_query_references = 0;
  CHECK(queries.Release(*query) == 0u);
  CHECK(queries.GetData(*query, data, 4, 0) == 0);
  CHECK(rex::u32{*count} == 0u);
}

void DrawWholeTarget(xd3d::RenderDevice& device) {
  CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kTriangleStrip, kTargetStrip));
}

// Counts the pixels of groups of draws in one frame. A swap makes the next draw write all of its
// constants again, and a test of a skipped update cannot swap between its draws.
class FrameCounts {
 public:
  explicit FrameCounts(xd3d::RenderDevice& device) : device_(device) {}

  template <typename Draws>
  void Count(const Draws& draws) {
    std::unique_ptr<xd3d::OcclusionQuery> query = device_.GetQueryManager().CreateOcclusionQuery();
    REQUIRE(query);
    query->Begin();
    draws();
    query->End();
    queries_.push_back(std::move(query));
  }

  void DrawOnce() {
    Count([this] { DrawWholeTarget(device_); });
  }

  void DrawTwice() {
    Count([this] {
      DrawWholeTarget(device_);
      DrawWholeTarget(device_);
    });
  }

  std::vector<rex::u64> Wait() {
    std::vector<rex::u64> pixels;
    pixels.reserve(queries_.size());
    for (const std::unique_ptr<xd3d::OcclusionQuery>& query : queries_) {
      pixels.push_back(WaitForPixels(device_, *query));
    }
    return pixels;
  }

 private:
  xd3d::RenderDevice& device_;
  std::vector<std::unique_ptr<xd3d::OcclusionQuery>> queries_;
};

// Writes a fetch constant in the memory of the title, without a call of the renderer.
template <typename Change>
void ChangeFetchConstant(xd3d::RenderDevice& device, rex::u32 slot, const Change& change) {
  auto& words = device.GetConstants()->texture_fetch[slot];
  std::array<rex::u32, 6> host{};
  std::ranges::copy(words, host.begin());
  auto fetch = std::bit_cast<rex::xenos::TextureFetch>(host);
  change(fetch);
  std::ranges::copy(std::bit_cast<std::array<rex::u32, 6>>(fetch), words);
}

REX_TEST_CASE("an XD3D draw finds a change of each word of each fetch constant in title memory",
              "[gpu]") {
  constexpr rex::u32 kSlots = 16;
  constexpr rex::u32 kWords = 6;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  std::vector<std::byte> constants;
  device.draw_manager->fill_constants = [&constants](std::span<std::byte> filled) {
    constants.assign(filled.begin(), filled.end());
  };
  DrawWholeTarget(device);
  for (rex::u32 slot = 0; slot < kSlots; ++slot) {
    for (rex::u32 word = 0; word < kWords; ++word) {
      CAPTURE(slot, word);
      auto& value = device.GetConstants()->texture_fetch[slot][word];
      const rex::u32 expected = value ^ 0x100u;
      value = expected;
      DrawWholeTarget(device);
      const auto words =
          std::bit_cast<std::array<rex::u32, kWords>>(ReadTextureFetch(constants, slot));
      CHECK(words[word] == expected);
    }
  }
}

REX_TEST_CASE("an XD3D texture that is set again keeps the sampler state in its fetch constant",
              "[gpu]") {
  using rex::xenos::TextureFetch;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  const auto read_words = [&device] {
    std::array<rex::u32, 6> words{};
    std::ranges::copy(device.GetConstants()->texture_fetch[0], words.begin());
    return words;
  };
  const auto change_sampler = [](TextureFetch& fetch) {
    fetch.clamp_x = rex::xenos::ClampMode::kClampToEdge;
    fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
    fetch.lod_bias = -32;
    fetch.border_color = rex::xenos::BorderColor::k_ABGR_White;
  };
  constexpr rex::u32 kZeroColors = 4 | (4 << 3) | (4 << 6) | (4 << 9);
  device.GetStateManager().SetTexture(0, title.address, 0);
  auto expected = std::bit_cast<TextureFetch>(read_words());
  change_sampler(expected);

  ChangeFetchConstant(device, 0, [&change_sampler](TextureFetch& fetch) {
    change_sampler(fetch);
    fetch.pitch = 0;
    fetch.base_address = 0;
    fetch.size_2d.width = 0;
    fetch.swizzle = 0;
    fetch.mip_max_level = 1;
    fetch.mip_address = 1;
  });
  device.GetStateManager().SetTexture(0, title.address, 0);
  CHECK(read_words() == std::bit_cast<std::array<rex::u32, 6>>(expected));

  ChangeHeader(title, [](TextureFetch& fetch) { fetch.swizzle = kZeroColors; });
  expected.swizzle = kZeroColors;
  device.GetStateManager().SetTexture(0, title.address, 0);
  CHECK(read_words() == std::bit_cast<std::array<rex::u32, 6>>(expected));
}

REX_TEST_CASE(
    "an XD3D texture stage samples the texture that an override of GetHostTexture returns",
    "[gpu]") {
  OverrideTextureRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const xd3d::StateManager& states = device.GetStateManager();
  OverrideTextureManager& textures = *device.texture_manager;
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  const auto set_swizzle = [&title](rex::u32 swizzle) {
    ChangeHeader(title, [swizzle](rex::xenos::TextureFetch& fetch) { fetch.swizzle = swizzle; });
  };
  constexpr rex::u32 kColors = kColorSwizzle >> 18;
  constexpr rex::u32 kZeroColors = 4 | (4 << 3) | (4 << 6) | (4 << 9);
  rex::u64 pixels = CountTexturePixels(device, title);
  CHECK(pixels == kTargetPixels);
  textures.replacement = states.GetHostTexture(0);
  REQUIRE(textures.replacement);
  textures.replaced_address = title.address;

  SECTION("the texture of the header without a read of the header") {
    const auto get_index = [&textures] {
      return textures.GetTextureIndex(*textures.replacement, xd3d::TextureDimension::k2D);
    };
    const rex::u32 first_index = get_index();
    set_swizzle(kZeroColors);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == 0);
    rex::u32 index = get_index();
    CHECK(index != first_index);
    set_swizzle(kColors);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == kTargetPixels);
    index = get_index();
    CHECK(index == first_index);
  }
  SECTION("the texture of the header after a change to another base format") {
    using rex::xenos::TextureFormat;
    TextureFormat format{};
    device.draw_manager->fill_constants = [&format](std::span<std::byte> constants) {
      format = ReadTextureFetch(constants, 0).format;
    };
    ChangeHeader(title,
                 [](rex::xenos::TextureFetch& fetch) { fetch.format = TextureFormat::k_5_6_5; });
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == kTargetPixels);
    CHECK(format == TextureFormat::k_8_8_8_8);
  }
  SECTION("a texture of another header") {
    const TitleTexture other = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
    textures.replacement = textures.GetHostTexture(other.address);
    REQUIRE(textures.replacement);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == 0);
    CHECK(states.GetHostTexture(0) == textures.replacement);
  }
  SECTION("a texture of the project, which keeps its component order") {
    textures.replacement = CreateProjectTexture(device, 255);
    set_swizzle(kZeroColors);
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == kTargetPixels);
    CHECK(states.GetHostTexture(0) == textures.replacement);
  }
  SECTION("no texture") {
    textures.replacement = nullptr;
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == 0);
    CHECK_FALSE(states.GetHostTexture(0));
    textures.replaced_address = 0;
    pixels = CountTexturePixels(device, title);
    CHECK(pixels == kTargetPixels);
  }
}

void WriteProjectTextureIndex(std::span<std::byte> constants, rex::u32 index) {
  const rex::u32 offset = GetConstantOffset("g_ProjectTextureIndex");
  REQUIRE(offset + sizeof(index) <= constants.size());
  std::memcpy(constants.data() + offset, &index, sizeof(index));
}

struct SlotConstants {
  rex::xenos::TextureFetch fetch{};
  rex::u32 sampler = 0;
};

SlotConstants ReadSlotConstants(std::span<const std::byte> constants, rex::u32 slot) {
  constexpr rex::u32 kSamplerTable = 3;
  const rex::u32 entry = kSamplerTable * GetDrawShaderCache().GetLayout().texture_slot_count + slot;
  return {.fetch = ReadTextureFetch(constants, slot),
          .sampler = ReadConstant<rex::u32>(constants, entry * rex::u32{sizeof(rex::u32)})};
}

REX_TEST_CASE("XD3D draws of one frame use the fetch constant that the title writes in memory",
              "[gpu]") {
  using rex::xenos::ClampMode;
  using rex::xenos::TextureFilter;
  using rex::xenos::TextureSign;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SlotConstants values;
  device.draw_manager->fill_constants = [&values](std::span<std::byte> constants) {
    values = ReadSlotConstants(constants, 0);
  };
  const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  device.GetStateManager().SetTexture(0, texture.address, 0);

  DrawWholeTarget(device);
  const rex::u32 first = values.sampler;
  ClampMode clamp = values.fetch.clamp_x;
  CHECK(clamp == ClampMode::kRepeat);

  ChangeFetchConstant(
      device, 0, [](rex::xenos::TextureFetch& fetch) { fetch.clamp_x = ClampMode::kClampToEdge; });
  for (int i = 0; i < 2; ++i) {
    DrawWholeTarget(device);
    clamp = values.fetch.clamp_x;
    CHECK(clamp == ClampMode::kClampToEdge);
    CHECK(values.sampler != first);
  }
  const rex::u32 clamped = values.sampler;

  ChangeFetchConstant(device, 0, [](rex::xenos::TextureFetch& fetch) {
    fetch.mag_filter = TextureFilter::kLinear;
  });
  for (int i = 0; i < 2; ++i) {
    DrawWholeTarget(device);
    const TextureFilter filter = values.fetch.mag_filter;
    CHECK(filter == TextureFilter::kLinear);
    CHECK(values.sampler != clamped);
  }

  ChangeFetchConstant(device, 0,
                      [](rex::xenos::TextureFetch& fetch) { fetch.sign_x = TextureSign::kGamma; });
  for (int i = 0; i < 2; ++i) {
    DrawWholeTarget(device);
    const TextureSign sign = values.fetch.sign_x;
    CHECK(sign == TextureSign::kGamma);
  }

  ChangeFetchConstant(device, 0,
                      [](rex::xenos::TextureFetch& fetch) { fetch.clamp_x = ClampMode::kRepeat; });
  for (int i = 0; i < 2; ++i) {
    DrawWholeTarget(device);
    clamp = values.fetch.clamp_x;
    CHECK(clamp == ClampMode::kRepeat);
  }
}

REX_TEST_CASE("an XD3D project texture follows the signs and the swizzle of the fetch constant",
              "[gpu]") {
  using rex::xenos::TextureSign;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  rex::u32 swizzle = 0;
  device.draw_manager->fill_constants = [&swizzle](std::span<std::byte> constants) {
    swizzle = ReadTextureFetch(constants, 0).swizzle;
  };
  // The value 160 is 0.63 before the curve and 0.35 after it.
  device.GetStateManager().SetHostTexture(0, CreateProjectTexture(device, 160));
  constexpr rex::u32 kColorComponents = kColorSwizzle >> 18;
  constexpr rex::u32 kZeroComponents = 4 | (4 << 3) | (4 << 6) | (4 << 9);
  ChangeFetchConstant(device, 0,
                      [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kColorComponents; });
  const auto set_signs = [&device](TextureSign sign) {
    ChangeFetchConstant(device, 0, [sign](rex::xenos::TextureFetch& fetch) {
      fetch.sign_x = sign;
      fetch.sign_y = sign;
      fetch.sign_z = sign;
    });
  };

  FrameCounts counts(device);
  counts.DrawOnce();
  set_signs(TextureSign::kGamma);
  counts.DrawTwice();
  set_signs(TextureSign::kUnsigned);
  counts.DrawTwice();
  CHECK(swizzle == kColorComponents);
  ChangeFetchConstant(device, 0,
                      [](rex::xenos::TextureFetch& fetch) { fetch.swizzle = kZeroComponents; });
  for (int i = 0; i < 2; ++i) {
    DrawWholeTarget(device);
    CHECK(swizzle == kZeroComponents);
  }
  CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, 0, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D draws of one frame use the mip limits that the title sets", "[gpu]") {
  using kernel_xd3d::SamplerStateType;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SlotConstants values;
  device.draw_manager->fill_constants = [&values](std::span<std::byte> constants) {
    values = ReadSlotConstants(constants, 0);
  };
  constexpr rex::u32 kTextureType = 3;
  const rex::u32 texture =
      device.GetTextureManager().CreateTexture(kWidth, kHeight, 1, 3, 0, kFormat, 0, kTextureType);
  REQUIRE(texture != 0);
  xd3d::StateManager& states = device.GetStateManager();
  states.SetTexture(0, texture, 0);
  ChangeFetchConstant(device, 0, [](rex::xenos::TextureFetch& fetch) { fetch.mip_max_level = 2; });
  DrawWholeTarget(device);
  rex::u32 last_sampler = values.sampler;
  const auto check_levels = [&](rex::u32 min_level, rex::u32 max_level) {
    for (int i = 0; i < 2; ++i) {
      DrawWholeTarget(device);
      const rex::u32 first_used = values.fetch.mip_min_level;
      const rex::u32 last_used = values.fetch.mip_max_level;
      CHECK(first_used == min_level);
      CHECK(last_used == max_level);
      CHECK(values.sampler != last_sampler);
    }
    last_sampler = values.sampler;
  };

  // The maximum mip level of the title is the most detailed level that a draw can use.
  states.SetSamplerState(0, SamplerStateType::kMaxMipLevel, 1);
  check_levels(1, 2);
  states.SetSamplerState(0, SamplerStateType::kMinMipLevel, 1);
  check_levels(1, 1);
  states.SetSamplerState(0, SamplerStateType::kMaxMipLevel, 0);
  check_levels(0, 1);
}

REX_TEST_CASE("an XD3D base map reads level 0 below the lowest mip level", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  constexpr rex::u32 kMipOffset = 0x4000;
  const rex::u32 texels = AllocateTitleTexels(device, 160);
  const TitleTexture texture = CreateTitleTexture(device, texels);
  ChangeHeader(texture, [texels](rex::xenos::TextureFetch& fetch) {
    fetch.mip_min_level = 1;
    fetch.mip_max_level = 1;
    fetch.mip_address = (texels + kMipOffset) >> 12;
  });
  rex::f32 min_lod = -1.0f;
  device.draw_manager->override_sampler = [&min_lod](rex::u32, const xd3d::SamplerState& sampler) {
    min_lod = sampler.min_lod;
  };
  device.GetStateManager().SetTexture(0, texture.address, 0);
  ChangeFetchConstant(device, 0, [](rex::xenos::TextureFetch& fetch) {
    fetch.mip_filter = rex::xenos::TextureFilter::kBaseMap;
  });
  const rex::u64 pixels = CountTargetPixels(device);
  CHECK(pixels == kTargetPixels);
  CHECK(min_lod == 0.0f);
}

REX_TEST_CASE("XD3D draws of one frame follow a project texture that is set and removed", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  states.SetTexture(0, title.address, 0);
  xd3d::HostTexture* host = textures.GetHostTexture(title.address);
  REQUIRE(host);
  xd3d::HostTexture* project = CreateProjectTexture(device, 255);

  FrameCounts counts(device);
  counts.DrawOnce();
  states.SetHostTexture(0, project);
  counts.DrawTwice();
  states.SetHostTexture(0, nullptr);
  counts.DrawTwice();
  textures.SetTextureForDimension(*host, xd3d::TextureDimension::k2D, project);
  counts.DrawTwice();
  textures.SetTextureForDimension(*host, xd3d::TextureDimension::k2D, nullptr);
  counts.DrawTwice();
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 0, 2 * kTargetPixels, 0});
}

REX_TEST_CASE("XD3D draws of one frame follow a title texture that the project selects", "[gpu]") {
  using rex::xenos::TextureSign;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SlotConstants values;
  device.draw_manager->fill_constants = [&values](std::span<std::byte> constants) {
    values = ReadSlotConstants(constants, 0);
  };
  xd3d::StateManager& states = device.GetStateManager();
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  states.SetTexture(0, title.address, 0);
  xd3d::HostTexture* host = device.GetTextureManager().GetHostTexture(title.address);
  REQUIRE(host);
  // The title texture takes the signs of the fetch constant, a selected texture keeps its own.
  ChangeFetchConstant(device, 0,
                      [](rex::xenos::TextureFetch& fetch) { fetch.sign_x = TextureSign::kGamma; });
  const auto draw = [&](TextureSign expected) {
    DrawWholeTarget(device);
    const TextureSign sign = values.fetch.sign_x;
    CHECK(sign == expected);
  };

  draw(TextureSign::kGamma);
  states.SetHostTexture(0, host);
  draw(TextureSign::kUnsigned);
  draw(TextureSign::kUnsigned);
  states.SetHostTexture(0, nullptr);
  draw(TextureSign::kGamma);
  draw(TextureSign::kGamma);
}

REX_TEST_CASE("XD3D draws of one frame follow a shader that reads the fetch constant", "[gpu]") {
  using rex::xenos::ClampMode;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  library.image.shader_cache = &GetVertexFetchConstantCache;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  rex::be_u32 host_vertex = 0;
  states.GetVertexShader(rex::memory::MappedPtr<rex::be_u32>::FromHost(&host_vertex));
  // The vertex shaders differ, and the pixel shader stays.
  const rex::u32 title_vertex = CreateTitleShader(device, GetTitleShaderContainer(true), true);
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  states.SetTexture(0, title.address, 0);
  ChangeFetchConstant(device, 0, [](rex::xenos::TextureFetch& fetch) {
    fetch.clamp_x = ClampMode::kClampToHalfway;
  });
  device.draw_manager->override_sampler = [](rex::u32, xd3d::SamplerState& sampler) {
    sampler.clamp_x = ClampMode::kRepeat;
  };
  SlotConstants values;
  device.draw_manager->fill_constants = [&values](std::span<std::byte> constants) {
    values = ReadSlotConstants(constants, 0);
  };
  // Only a slot of the fetch constant method has the clamp mode of the override in its constant.
  const auto draw = [&](ClampMode expected) {
    DrawWholeTarget(device);
    const ClampMode clamp = values.fetch.clamp_x;
    CHECK(clamp == expected);
  };

  draw(ClampMode::kClampToHalfway);
  states.SetVertexShader(title_vertex);
  draw(ClampMode::kRepeat);
  draw(ClampMode::kRepeat);
  states.SetVertexShader(host_vertex);
  draw(ClampMode::kClampToHalfway);
  draw(ClampMode::kClampToHalfway);
}

REX_TEST_CASE("XD3D draws of one frame override the sampler again for another pixel shader",
              "[gpu]") {
  using rex::xenos::ClampMode;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  rex::be_u32 first_shader = 0;
  states.GetPixelShader(rex::memory::MappedPtr<rex::be_u32>::FromHost(&first_shader));
  const rex::u32 second_shader = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kPixel, GetDrawShaders().GetBlueTexelShader());
  REQUIRE(second_shader != 0);
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  states.SetTexture(0, title.address, 0);
  ClampMode selected = ClampMode::kRepeat;
  device.draw_manager->override_sampler = [&selected](rex::u32, xd3d::SamplerState& sampler) {
    sampler.clamp_x = selected;
  };
  SlotConstants values;
  device.draw_manager->fill_constants = [&values](std::span<std::byte> constants) {
    values = ReadSlotConstants(constants, 0);
  };
  const auto draw = [&] {
    DrawWholeTarget(device);
    return values.sampler;
  };

  const rex::u32 repeated = draw();
  selected = ClampMode::kClampToEdge;
  states.SetPixelShader(second_shader);
  const rex::u32 clamped = draw();
  CHECK(clamped != repeated);
  CHECK(draw() == clamped);
  selected = ClampMode::kRepeat;
  states.SetPixelShader(first_shader);
  CHECK(draw() == repeated);
  CHECK(draw() == repeated);
}

REX_TEST_CASE("XD3D draws of one frame follow the linear values that a full screen pass writes",
              "[gpu]") {
  using rex::xenos::TextureSign;
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 target = states.GetRenderTarget(0);
  constexpr rex::u32 kGammaFormat = kFormat | kColorSwizzle | (0x3Fu << 9);
  const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kGammaFormat, 0, 0);
  REQUIRE(surface != 0);
  ClearSurface(device, surface, 0xA0A0A0A0);
  states.SetRenderTarget(0, target);
  xd3d::HostTexture* gamma_surface = textures.GetHostTexture(surface);
  REQUIRE(gamma_surface);
  // The value 160 is 0.63 before the curve and 0.35 after it.
  xd3d::HostTexture* encoded = CreateProjectTexture(device, 160);
  xd3d::HostTexture* sampled =
      textures.CreateHostTexture("sampled", {.width = kWidth,
                                             .height = kHeight,
                                             .format = xd3d::HostFormat::kRGBA8,
                                             .render_target = true});
  REQUIRE(sampled);
  const std::vector<rex::u8> texels(4 * kTargetPixels, 160);
  textures.WriteHostTexture(*sampled, 0, 0, std::as_bytes(std::span(texels)), 4 * kWidth);
  states.SetHostTexture(0, sampled);
  ChangeFetchConstant(device, 0, [](rex::xenos::TextureFetch& fetch) {
    fetch.swizzle = kColorSwizzle >> 18;
    fetch.sign_x = TextureSign::kGamma;
    fetch.sign_y = TextureSign::kGamma;
    fetch.sign_z = TextureSign::kGamma;
  });
  const auto copy = [&](xd3d::HostTexture* source) {
    const std::array<xd3d::HostTexture*, 1> sources{source};
    xd3d::FullscreenPass pass;
    pass.pixel = GetDrawShaders().GetCopyTexelShader();
    pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
    pass.target = sampled;
    pass.textures = sources;
    CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
  };

  FrameCounts counts(device);
  counts.DrawOnce();
  copy(gamma_surface);
  counts.DrawTwice();
  copy(encoded);
  counts.DrawTwice();
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 0});
}

REX_TEST_CASE(
    "XD3D draws of one frame read texels of one component of 8 bits with and without the gamma "
    "curve",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 texels = AllocateTitleTexels(device, 191);
  const TitleTexture stored = CreateByteTitleTexture(device, texels);
  const TitleTexture gamma = CreateByteTitleTexture(device, texels);
  gamma.header->fetch[0] = gamma.header->fetch[0] | kGammaFetchSigns;
  FrameCounts counts(device);
  const auto draw = [&](const TitleTexture& texture) {
    device.GetStateManager().SetTexture(0, texture.address, 0);
    counts.DrawOnce();
  };

  SECTION("the gamma header first") {
    draw(gamma);
    draw(stored);
    draw(gamma);
    CHECK(counts.Wait() == std::vector<rex::u64>{0, kTargetPixels, 0});
  }
  SECTION("the other header first") {
    draw(stored);
    draw(gamma);
    draw(stored);
    CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, 0, kTargetPixels});
  }
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits that stays in its slot has the gamma curve after "
    "an unlock",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  const TitleTexture texture = CreateGammaByteTexture(device, 191);
  ClearToGray(device);
  ResolveTarget(device, texture.address);
  device.UnlockDeviceResource(texture.address, 0, 0);
  CHECK(CountTexturePixels(device, texture) == 0);
  xd3d::HostTexture* cleared = textures.GetHostTexture(texture.address);
  REQUIRE(cleared);

  FrameCounts counts(device);
  counts.DrawOnce();
  textures.ClearTexture(*cleared, {0.75f, 0.75f, 0.75f, 0.75f});
  counts.DrawOnce();
  device.UnlockDeviceResource(texture.address, 0, 0);
  counts.DrawOnce();
  CHECK(counts.Wait() == std::vector<rex::u64>{0, kTargetPixels, 0});
}

REX_TEST_CASE(
    "an XD3D texture of one component of 8 bits that stays in its slot has the gamma curve after "
    "the unlock of a read only lock",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 texture = CreateFilledTexture(device, kByteFormat, 191);
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
  constexpr rex::u32 kReadOnly = 0x10;
  const auto lock = [&](rex::u32 flags = kReadOnly) {
    kernel_xd3d::LockedRect rect{};
    textures.LockRect(texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect),
                      {}, flags);
    REQUIRE(rect.bits != 0);
  };
  FrameCounts counts(device);

  SECTION("one lock") {
    lock();
    header->fetch[0] = header->fetch[0] | kGammaFetchSigns;
    device.GetStateManager().SetTexture(0, texture, 0);
    counts.DrawOnce();
    device.UnlockDeviceResource(texture, 0, 0);
    counts.DrawOnce();
    CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, 0});
  }
  SECTION("two locks") {
    lock();
    lock();
    header->fetch[0] = header->fetch[0] | kGammaFetchSigns;
    device.GetStateManager().SetTexture(0, texture, 0);
    counts.DrawOnce();
    device.UnlockDeviceResource(texture, 0, 0);
    counts.DrawOnce();
    device.UnlockDeviceResource(texture, 0, 0);
    counts.DrawOnce();
    CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, kTargetPixels, 0});
  }
  SECTION("a read only lock and a lock for a write") {
    lock();
    lock(0);
    header->fetch[0] = header->fetch[0] | kGammaFetchSigns;
    device.GetStateManager().SetTexture(0, texture, 0);
    counts.DrawOnce();
    // Each unlock uploads the texels while one of the locks is for a write.
    device.UnlockDeviceResource(texture, 0, 0);
    counts.DrawOnce();
    device.UnlockDeviceResource(texture, 0, 0);
    counts.DrawOnce();
    CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, 0, 0});
  }
}

REX_TEST_CASE(
    "an XD3D shader that reads the fetch constant gets the stored texels of one component of 8 "
    "bits",
    "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  library.image.shader_cache = &GetVertexFetchConstantCache;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  rex::be_u32 host_vertex = 0;
  states.GetVertexShader(rex::memory::MappedPtr<rex::be_u32>::FromHost(&host_vertex));
  const rex::u32 title_vertex = CreateTitleShader(device, GetTitleShaderContainer(true), true);
  // The value 160 is 0.63 before the curve and 0.38 after it.
  states.SetTexture(0, CreateFilledTexture(device, kByteFormat | kGammaFormatSigns, 160), 0);
  rex::u32 index = 0;
  device.draw_manager->fill_constants = [&index](std::span<std::byte> constants) {
    index = ReadConstant<rex::u32>(constants, 0);
  };

  FrameCounts counts(device);
  counts.DrawOnce();
  const rex::u32 linear_index = index;
  states.SetVertexShader(title_vertex);
  counts.DrawOnce();
  const rex::u32 stored_index = index;
  states.SetVertexShader(host_vertex);
  counts.DrawOnce();
  CHECK(stored_index != linear_index);
  CHECK(index == linear_index);
  CHECK(counts.Wait() == std::vector<rex::u64>{0, kTargetPixels, 0});
}

REX_TEST_CASE(
    "a linear filter of an XD3D texture of one component of 8 bits blends the linear values",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetFilteredTexelShader());
  using rex::xenos::TextureFilter;
  constexpr rex::u32 kTextureType = 3;
  const auto count_pixels = [&](rex::u8 left, rex::u8 right) {
    const rex::u32 texture = device.GetTextureManager().CreateTexture(
        2, 1, 1, 1, 0, kByteFormat | kGammaFormatSigns, 0, kTextureType);
    REQUIRE(texture != 0);
    kernel_xd3d::LockedRect rect{};
    device.GetTextureManager().LockRect(
        texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
    REQUIRE(rect.bits != 0);
    auto* texels = device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits);
    texels[0] = left;
    texels[1] = right;
    device.UnlockDeviceResource(texture, 0, 0);
    device.GetStateManager().SetTexture(0, texture, 0);
    ChangeFetchConstant(device, 0, [](rex::xenos::TextureFetch& fetch) {
      fetch.mag_filter = TextureFilter::kLinear;
      fetch.min_filter = TextureFilter::kLinear;
    });
    return CountTargetPixels(device);
  };

  // The codes 0x00 and 0xC0 are 0 and 129 / 255 after the curve, and the shader passes 64.5.
  CHECK(count_pixels(0x00, 0xC0) == kTargetPixels);
  CHECK(count_pixels(0xC0, 0xC0) == 0);
}

REX_TEST_CASE("an XD3D draw samples a texture that was created again in the same frame", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  xd3d::HostTexture* project = CreateProjectTexture(device, 0);
  states.SetHostTexture(0, project);

  FrameCounts counts(device);
  counts.DrawOnce();
  textures.DestroyHostTexture(project);
  states.SetHostTexture(0, CreateProjectTexture(device, 255));
  counts.DrawTwice();

  states.SetTexture(0, title.address, 0);
  counts.DrawTwice();
  std::ranges::fill(title.texels, rex::u8{255});
  textures.EvictTexture(title.address);
  states.SetTexture(0, title.address, 0);
  counts.DrawTwice();
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 0, 2 * kTargetPixels});
}

REX_TEST_CASE("an XD3D draw samples the new content of a bound texture", "[gpu]") {
  ScalingRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  states.SetTexture(0, texture, 0);
  const rex::u32 level = textures.GetSurfaceLevel(texture, 0);
  REQUIRE(level != 0);
  // The texture takes the scale of the surface, and the unlock creates it again without a scale.
  const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  ClearSurface(device, surface, 0xFF000000);
  ResolveTarget(device, texture);
  ClearSurface(device, surface, 0xFF000000);
  states.SetRenderTarget(0, target);
  const auto clear_level = [&](rex::u32 color) {
    ClearSurface(device, level, color);
    states.SetRenderTarget(0, target);
  };

  FrameCounts counts(device);
  counts.DrawOnce();
  CHECK(GetInfo(device, texture).scale_x == 2.0f);
  kernel_xd3d::LockedRect rect{};
  textures.LockRect(texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect),
                    {}, 0);
  REQUIRE(rect.bits != 0);
  std::memset(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits), 0xFF,
              static_cast<size_t>(rex::i32{rect.pitch}) * kHeight);
  device.UnlockDeviceResource(texture, 0, 0);
  CHECK(GetInfo(device, texture).scale_x == 1.0f);
  counts.DrawTwice();
  xd3d::HostTexture* host = textures.GetHostTexture(texture);
  REQUIRE(host);
  textures.ClearTexture(*host, {0.0f, 0.0f, 0.0f, 1.0f});
  counts.DrawTwice();
  clear_level(0xFF0000FF);
  counts.DrawTwice();
  clear_level(0xFF000000);
  counts.DrawTwice();
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 0, 2 * kTargetPixels, 0});
}

REX_TEST_CASE("an XD3D draw samples a resolve to a bound texture before and after its copy",
              "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const int& copies = device.texture_manager->resolve_copies;
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  ClearSurface(device, surface, 0xFF0000FF);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  states.SetRenderTarget(0, target);
  states.SetTexture(0, texture, 0);

  FrameCounts counts(device);
  counts.DrawOnce();
  states.SetRenderTarget(0, surface);
  ResolveTarget(device, texture);
  states.SetRenderTarget(0, target);
  counts.DrawTwice();
  CHECK(copies == 0);
  ClearSurface(device, surface, 0xFF000000);
  states.SetRenderTarget(0, target);
  CHECK(copies == 1);
  counts.DrawTwice();
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 2 * kTargetPixels});
}

REX_TEST_CASE("an XD3D draw compares one texture in two slots with the format of each slot",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetEqualTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 160);
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
  constexpr rex::u32 kSwizzleBits = 0xFFFu << 1;
  constexpr rex::u32 kZeroColors = (4 | (4 << 3) | (4 << 6) | (4 << 9)) << 1;
  const rex::u32 colors = header->fetch[3];
  const rex::u32 zeros = (colors & ~kSwizzleBits) | kZeroColors;
  states.SetTexture(0, texture, 0);
  states.SetTexture(1, texture, 0);
  const auto bind = [&](rex::u32 slot, rex::u32 format_word) {
    header->fetch[3] = format_word;
    states.SetTexture(slot, texture, 0);
  };

  FrameCounts counts(device);
  counts.DrawOnce();
  bind(1, zeros);
  counts.DrawTwice();
  bind(0, zeros);
  counts.DrawTwice();
  bind(0, colors);
  counts.DrawTwice();
  bind(1, colors);
  counts.DrawTwice();
  CHECK(counts.Wait() ==
        std::vector<rex::u64>{kTargetPixels, 0, 2 * kTargetPixels, 0, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D draws find each of more buffer headers than the lookup table starts with",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kHeaders = 5000;
  constexpr rex::u32 kHeaderSize = sizeof(kernel_xd3d::BufferHeader);
  constexpr rex::u32 kStripSize = sizeof(kTargetStrip);
  const rex::Result<rex::u32> headers = device.GetMemory().Allocate(
      kHeaders * kHeaderSize, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(headers);
  const rex::Result<rex::u32> data =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(data);
  REQUIRE(device.GetBufferManager().TrackPhysicalMemory(*data, 0x1000));
  // Every third header has the strip that covers the target, the others have a strip without area.
  const auto is_full = [](rex::u32 index) { return index % 3 == 0; };
  const auto header_address = [&](rex::u32 index) { return *headers + index * kHeaderSize; };
  const auto write_header = [&](rex::u32 index, bool full) {
    WriteTitleVertices(device, header_address(index), full ? *data : *data + kStripSize,
                       full ? MakeTitleStrip(kTargetStrip) : std::array<rex::be_f32, 8>{});
  };
  rex::u64 full_headers = 0;
  for (rex::u32 i = 0; i < kHeaders; ++i) {
    write_header(i, is_full(i));
    full_headers += is_full(i) ? 1 : 0;
  }
  const auto draw = [&](rex::u32 index) {
    device.GetStateManager().SetStreamSource(0, header_address(index), 0, 2 * sizeof(rex::be_f32),
                                             0);
    DrawStrip(device);
  };

  FrameCounts counts(device);
  std::vector<rex::u64> expected;
  for (int round = 0; round < 2; ++round) {
    counts.Count([&] {
      for (rex::u32 i = 0; i < kHeaders; ++i) {
        draw(i);
      }
    });
    expected.push_back(full_headers * kTargetPixels);
  }
  const auto draw_twice = [&](rex::u32 index, bool full) {
    counts.Count([&] {
      draw(index);
      draw(index);
    });
    expected.push_back(full ? 2 * kTargetPixels : 0);
  };
  for (const rex::u32 index : {0u, 1u, 2u, 2047u, 2048u, 2049u, 4095u, 4096u, kHeaders - 1}) {
    draw_twice(index, is_full(index));
  }
  write_header(0, false);
  draw_twice(0, false);
  write_header(kHeaders - 1, true);
  draw_twice(kHeaders - 1, true);
  CHECK(counts.Wait() == expected);
}

REX_TEST_CASE("an XD3D draw reads a memory block again after the title tracked it again", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleVertices vertices = BindTitleVertices(device);
  std::ranges::copy(kTargetStrip, vertices.positions.begin());
  xd3d::BufferManager& buffers = device.GetBufferManager();
  REQUIRE(buffers.TrackPhysicalMemory(vertices.data, 0x1000));
  const auto track_again = [&](const auto& positions) {
    buffers.UntrackPhysicalMemory(vertices.data);
    std::ranges::copy(positions, vertices.positions.begin());
    REQUIRE(buffers.TrackPhysicalMemory(vertices.data, 0x1000));
  };
  FrameCounts counts(device);
  const auto draw_twice = [&] {
    counts.Count([&] {
      DrawStrip(device);
      DrawStrip(device);
    });
  };

  counts.Count([&] { DrawStrip(device); });
  track_again(std::array<rex::f32, 8>{});
  draw_twice();
  track_again(kTargetStrip);
  draw_twice();
  CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, 0, 2 * kTargetPixels});
}

REX_TEST_CASE("an XD3D draw reads the indices at one address in the width of its header", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  const std::array<rex::u32, 2> headers{*address, *address + 0x20};
  const rex::u32 data = *address + 0x100;
  SECTION("in a memory block") {
    REQUIRE(device.GetBufferManager().TrackPhysicalMemory(data, 0x800));
  }
  SECTION("outside a memory block") {}
  // The first three indices of 16 bits are 0, and their triangle has no area.
  for (const rex::u32 header : headers) {
    WriteTitleIndices(device, header, data, kTitleIndex32,
                      std::array<rex::be_u32, 6>{0, 1, 2, 2, 1, 3});
  }
  const auto set_format = [&](rex::u32 header, rex::u32 format) {
    constexpr rex::u32 kIndexBufferType = 2;
    device.GetMemory()
        .GetView()
        .TranslateVirtual<kernel_xd3d::BufferHeader*>(header)
        ->resource.common = kIndexBufferType | (format << 29);
  };
  set_format(headers[1], kTitleIndex16);
  FrameCounts counts(device);
  const auto draw_twice = [&](rex::u32 header) {
    counts.Count([&] {
      DrawIndexedTriangles(device, header, 3);
      DrawIndexedTriangles(device, header, 3);
    });
  };

  counts.Count([&] { DrawIndexedTriangles(device, headers[0], 3); });
  draw_twice(headers[1]);
  draw_twice(headers[0]);
  set_format(headers[0], kTitleIndex16);
  draw_twice(headers[0]);
  set_format(headers[0], kTitleIndex32);
  draw_twice(headers[0]);
  const std::vector<rex::u64> pixels = counts.Wait();
  const rex::u64 triangle = pixels.front();
  CHECK(triangle != 0);
  CHECK(pixels == std::vector<rex::u64>{triangle, 0, 2 * triangle, 0, 2 * triangle});
}

REX_TEST_CASE("XD3D draws read two streams at the vertex index of the title", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kIndexStream = 3;
  const std::array<kernel_xd3d::VertexElement, 3> elements{
      {{.stream = 0,
        .offset = 0,
        .type = static_cast<rex::u32>(rex::xenos::VertexFormat::k_32_32_FLOAT),
        .method = 0,
        .usage = static_cast<rex::u8>(rex::xenos::ShaderUsage::kPosition),
        .usage_index = 0,
        .padding = 0},
       {.stream = kIndexStream,
        .offset = 0,
        .type = static_cast<rex::u32>(rex::xenos::VertexFormat::k_32),
        .method = 0,
        .usage = static_cast<rex::u8>(rex::xenos::ShaderUsage::kTexCoord),
        .usage_index = 0,
        .padding = 0},
       {.stream = 0xFF,
        .offset = 0,
        .type = 0,
        .method = 0,
        .usage = 0,
        .usage_index = 0,
        .padding = 0}}};
  xd3d::ShaderManager& shaders = device.GetShaderManager();
  const rex::u32 declaration = shaders.CreateVertexDeclaration(
      rex::memory::MappedPtr<const kernel_xd3d::VertexElement>::FromHost(elements.data()));
  const rex::u32 vertex_shader = shaders.CreateHostShader(
      rex::xenos::ShaderType::kVertex, GetDrawShaders().GetIndexedVertexShader());
  REQUIRE(declaration != 0);
  REQUIRE(vertex_shader != 0);
  xd3d::StateManager& states = device.GetStateManager();
  states.SetVertexDeclaration(declaration);
  states.SetVertexShader(vertex_shader);

  struct Streams {
    std::array<rex::u32, 2> offsets;
    std::array<rex::u32, 2> strides;
    rex::i32 base_vertex;
    rex::u32 first_index;
  };
  // A base vertex moves the streams by equal or different numbers of whole vertices from the start
  // of their buffer. The last one is below the start for index 0.
  constexpr std::array<Streams, 4> kStreams{
      {{.offsets = {8, 16}, .strides = {12, 24}, .base_vertex = 5, .first_index = 0},
       {.offsets = {8, 40}, .strides = {12, 24}, .base_vertex = 5, .first_index = 0},
       {.offsets = {120, 248}, .strides = {12, 24}, .base_vertex = -5, .first_index = 0},
       {.offsets = {120, 248}, .strides = {12, 24}, .base_vertex = -11, .first_index = 11}}};
  constexpr auto kStripType = static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip);
  FrameCounts counts(device);
  std::vector<rex::u64> expected;
  for (const Streams& streams : kStreams) {
    const rex::i32 first_vertex = static_cast<rex::i32>(streams.first_index) + streams.base_vertex;
    std::array<rex::be_u32, 128> words{};
    std::array<rex::be_u16, 4> indices16{};
    std::array<rex::be_u32, 4> indices32{};
    for (rex::u32 i = 0; i < 4; ++i) {
      const rex::i32 vertex = first_vertex + static_cast<rex::i32>(i);
      const auto find_word = [&streams, vertex](size_t stream) {
        const rex::i64 offset =
            rex::i64{streams.offsets[stream]} + rex::i64{vertex} * streams.strides[stream];
        return static_cast<size_t>(offset) / sizeof(rex::be_u32);
      };
      const size_t corner = size_t{i} * 2;
      words[find_word(0)] = std::bit_cast<rex::u32>(kTargetStrip[corner]);
      words[find_word(0) + 1] = std::bit_cast<rex::u32>(kTargetStrip[corner + 1]);
      words[find_word(1)] = static_cast<rex::u32>(vertex);
      indices16[i] = static_cast<rex::u16>(streams.first_index + i);
      indices32[i] = streams.first_index + i;
    }
    const rex::Result<rex::u32> header =
        device.GetMemory().Allocate(0x2000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
    REQUIRE(header);
    const rex::u32 data = *header + kVertexDataOffset;
    WriteTitleVertices(device, *header, data, words);
    REQUIRE(device.GetBufferManager().TrackPhysicalMemory(data, 0x1000));
    states.SetStreamSource(0, *header, streams.offsets[0], streams.strides[0], 0);
    states.SetStreamSource(kIndexStream, *header, streams.offsets[1], streams.strides[1], 0);

    for (const rex::u32 indices : {CreateIndices(device, kTitleIndex16, indices16),
                                   CreateIndices(device, kTitleIndex32, indices32)}) {
      states.SetIndices(indices);
      counts.Count([&] {
        device.GetDrawManager().DrawIndexedVertices(kStripType, streams.base_vertex, 0, 4);
      });
      expected.push_back(kTargetPixels);
    }
    if (first_vertex >= 0) {
      counts.Count([&] {
        device.GetDrawManager().DrawVertices(kStripType, static_cast<rex::u32>(first_vertex), 4);
      });
      expected.push_back(kTargetPixels);
    }
  }
  CHECK(counts.Wait() == expected);
}

REX_TEST_CASE("XD3D draws follow a shader that reads a vertex buffer", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  library.image.shader_cache = &GetVertexBufferInputCache;
  // The upper half of the last word is the element offset and the lower half the stride, in words.
  const rex::u32 stride_offset = GetConstantOffset("g_VertexElements") + 3 * 4;
  rex::u32 stride = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    stride = ReadConstant<rex::u32>(constants, stride_offset);
  };
  const auto draw = [&] {
    DrawStrip(device);
    return stride;
  };
  xd3d::StateManager& states = device.GetStateManager();

  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  rex::be_u32 host_vertex = 0;
  states.GetVertexShader(rex::memory::MappedPtr<rex::be_u32>::FromHost(&host_vertex));
  const rex::u32 title_vertex = CreateTitleShader(device, GetTitleShaderContainer(true), true);
  CHECK(draw() == 0);
  states.SetVertexShader(title_vertex);
  CHECK(draw() == 2);
  CHECK(draw() == 2);
  states.SetVertexShader(host_vertex);
  CHECK(draw() == 0);
  states.SetVertexShader(title_vertex);
  CHECK(draw() == 2);
  renderer.Detach();

  // The shader of the next title has the same hash and reads no vertex buffer.
  const DrawTitleImage next;
  renderer.RequireAttach(next);
  PrepareDraws(device);
  BindTargetStrip(device);
  states.SetVertexShader(CreateTitleShader(device, GetTitleShaderContainer(true), true));
  CHECK(draw() == 0);
}

REX_TEST_CASE(
    "XD3D draws that differ in one member of their pipeline state have different pipelines",
    "[gpu]") {
  using rex::xenos::BlendFactor;
  using rex::xenos::BlendOp;
  using rex::xenos::CompareFunction;
  using rex::xenos::StencilOp;
  using State = xd3d::DrawCallState;
  using Change = void (*)(State&);
  const std::vector<Change> changes{
      [](State& state) { state.blend[0].enable = false; },
      [](State& state) { state.blend[0].source = BlendFactor::kOne; },
      [](State& state) { state.blend[0].destination = BlendFactor::kOne; },
      [](State& state) { state.blend[0].op = BlendOp::kSubtract; },
      [](State& state) { state.blend[0].source_alpha = BlendFactor::kZero; },
      [](State& state) { state.blend[0].destination_alpha = BlendFactor::kOne; },
      [](State& state) { state.blend[0].op_alpha = BlendOp::kSubtract; },
      [](State& state) { state.blend[0].write_mask = 7; },
      [](State& state) { state.depth_test = false; },
      [](State& state) { state.depth_write = true; },
      [](State& state) { state.depth_function = CompareFunction::kAlways; },
      [](State& state) { state.stencil_test = false; },
      [](State& state) { state.stencil_front.function = CompareFunction::kAlways; },
      [](State& state) { state.stencil_front.fail = StencilOp::kReplace; },
      [](State& state) { state.stencil_front.depth_fail = StencilOp::kReplace; },
      [](State& state) { state.stencil_front.pass = StencilOp::kReplace; },
      [](State& state) { state.stencil_back.function = CompareFunction::kAlways; },
      [](State& state) { state.stencil_back.fail = StencilOp::kReplace; },
      [](State& state) { state.stencil_back.depth_fail = StencilOp::kReplace; },
      [](State& state) { state.stencil_back.pass = StencilOp::kReplace; },
      [](State& state) { state.stencil_read_mask = 0x0F; },
      [](State& state) { state.stencil_write_mask = 0x0F; },
      [](State& state) { state.cull_front = true; },
      [](State& state) { state.cull_back = true; },
      [](State& state) { state.front_clockwise = true; },
      [](State& state) { state.wireframe = true; },
      [](State& state) { state.depth_clamp = true; },
      [](State& state) { state.depth_bias = 0.25f; },
      [](State& state) { state.depth_bias_slope = 1.0f; },
      [](State& state) { state.alpha_test = true; },
      [](State& state) { state.alpha_to_coverage = true; }};
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  Change change = nullptr;
  device.draw_manager->override_state = [&](State& state) {
    state.blend[0] = {.enable = true,
                      .source = BlendFactor::kSrcAlpha,
                      .destination = BlendFactor::kOneMinusSrcAlpha,
                      .op = BlendOp::kAdd,
                      .source_alpha = BlendFactor::kOne,
                      .destination_alpha = BlendFactor::kZero,
                      .op_alpha = BlendOp::kAdd,
                      .write_mask = 0xF};
    state.stencil_test = true;
    state.stencil_front = {.function = CompareFunction::kEqual,
                           .fail = StencilOp::kKeep,
                           .depth_fail = StencilOp::kKeep,
                           .pass = StencilOp::kKeep};
    state.stencil_back = state.stencil_front;
    state.stencil_read_mask = 0xFF;
    state.stencil_write_mask = 0xFF;
    state.front_clockwise = false;
    if (change != nullptr) {
      change(state);
    }
  };

  for (const Change next : changes) {
    change = nullptr;
    Swap(device);
    DrawWholeTarget(device);
    change = next;
    Swap(device);
    DrawWholeTarget(device);
  }
  renderer.Detach();
  CHECK(CountListedPipelines() == changes.size() + 1);
}

REX_TEST_CASE("the XD3D draw state without a target and shaders has no viewport and no hashes",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const xd3d::DrawCallState bound = states.GetDrawState();
  CHECK(bound.vertex_shader_hash != 0);
  CHECK(bound.pixel_shader_hash != 0);
  CHECK(bound.viewport.width > 0.0f);

  states.SetVertexShader(0);
  states.SetPixelShader(0);
  states.SetRenderTarget(0, 0);
  const xd3d::DrawCallState unbound = states.GetDrawState();
  CHECK(unbound.vertex_shader_hash == 0);
  CHECK(unbound.pixel_shader_hash == 0);
  CHECK_FALSE(unbound.alpha_to_coverage);
  CHECK(unbound.viewport.width == 0.0f);
  CHECK(unbound.viewport.height == 0.0f);
  CHECK(unbound.viewport.scissor_right == 0);
  CHECK(unbound.viewport.scissor_bottom == 0);
}

REX_TEST_CASE("XD3D draws of one frame use the clip plane that the title sets", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device, Presenter::kSDK, "on", GeometryShader::kUsed);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  // The last plane is near the end of the shared constants.
  constexpr rex::u32 kLastPlane = kernel_xd3d::kClipPlaneCount - 1;
  FrameCounts counts(device);
  SetOnlyClipPlane(device, kLastPlane, {0.0f, 0.0f, 0.0f, 1.0f});
  counts.DrawOnce();
  SetOnlyClipPlane(device, kLastPlane, {0.0f, 0.0f, 0.0f, -1.0f});
  counts.DrawTwice();
  SetOnlyClipPlane(device, kLastPlane, {0.0f, 0.0f, 0.0f, 1.0f});
  counts.DrawTwice();
  CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, 0, 2 * kTargetPixels});
}

REX_TEST_CASE("the XD3D renderer returns the type of a resource on each thread", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  rex::be_u32 vertex_shader = 0;
  rex::be_u32 pixel_shader = 0;
  states.GetVertexShader(rex::memory::MappedPtr<rex::be_u32>::FromHost(&vertex_shader));
  states.GetPixelShader(rex::memory::MappedPtr<rex::be_u32>::FromHost(&pixel_shader));
  const std::array<rex::u32, 7> resources{
      device.GetBufferManager().CreateVertexBuffer(0x100, 0, 0),
      device.GetBufferManager().CreateIndexBuffer(0x100, 0, kTitleIndex16, 0),
      CreateColorTexture(device),
      states.GetRenderTarget(0),
      states.GetVertexDeclaration(),
      vertex_shader,
      pixel_shader};
  const auto get_types = [&device, &resources] {
    std::array<rex::u32, 7> types{};
    std::ranges::transform(resources, types.begin(), [&device](rex::u32 resource) {
      return device.GetResourceType(resource);
    });
    return types;
  };
  constexpr std::array<rex::u32, 7> kTypes{1, 2, 3, 4, 5, 6, 7};
  const TitleTexture texture = CreateLargeTexture(device, rex::u8{160});
  std::future<xd3d::HostTexture*> load = StartTextureLoad(device, texture.address);
  CHECK(get_types() == kTypes);
  CHECK(std::async(std::launch::async, get_types).get() == kTypes);
  CHECK(load.get() != nullptr);
  CHECK(device.GetResourceType(texture.address) == 3);

  renderer.Detach();
  CHECK(get_types() == std::array<rex::u32, 7>{});
}

REX_TEST_CASE("XD3D draws keep the picture of a pending resolve when its source or texture changes",
              "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const int& copies = device.texture_manager->resolve_copies;
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  ClearSurface(device, surface, 0xFF0000FF);
  ResolveTarget(device, texture);
  states.SetRenderTarget(0, target);
  states.SetTexture(0, texture, 0);

  FrameCounts counts(device);
  counts.DrawTwice();
  CHECK(copies == 0);
  rex::u64 expected = 2 * kTargetPixels;
  SECTION("the source is the target of a draw") {
    states.SetRenderTarget(0, surface);
    DrawWholeTarget(device);
    CHECK(copies == 1);
    states.SetRenderTarget(0, target);
    counts.DrawTwice();
  }
  SECTION("the CPU writes the source") {
    xd3d::HostTexture* source = textures.GetHostTexture(surface);
    REQUIRE(source);
    const xd3d::HostTextureInfo info = textures.GetTextureInfo(*source);
    const std::vector<rex::u8> texels(size_t{4} * info.width * info.height, 0);
    textures.WriteHostTexture(*source, 0, 0, std::as_bytes(std::span(texels)), 4 * info.width);
    CHECK(copies == 1);
    counts.DrawTwice();
  }
  SECTION("the CPU writes the texture") {
    kernel_xd3d::LockedRect rect{};
    textures.LockRect(texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect),
                      {}, 0);
    REQUIRE(rect.bits != 0);
    std::memset(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(rect.bits), 0,
                static_cast<size_t>(rex::i32{rect.pitch}) * kHeight);
    device.UnlockDeviceResource(texture, 0, 0);
    counts.DrawTwice();
    expected = 0;
  }
  SECTION("another surface follows the released source") {
    device.ReleaseResource(surface);
    const rex::u32 next = textures.CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
    REQUIRE(next != 0);
    ClearSurface(device, next, 0xFF000000);
    states.SetRenderTarget(0, target);
    counts.DrawTwice();
  }
  SECTION("the source is released") {
    device.ReleaseResource(surface);
    Swap(device);
    counts.DrawTwice();
    CHECK(copies == 0);
  }
  SECTION("the pool destroys the released source") {
    device.ReleaseResource(surface);
    constexpr int kSwapsOfAnIdleSurface = 901;
    for (int i = 0; i < kSwapsOfAnIdleSurface; ++i) {
      Swap(device);
    }
    CHECK(copies == 1);
    counts.DrawTwice();
  }
  SECTION("the same resolve is queued again") {
    states.SetRenderTarget(0, surface);
    ResolveTarget(device, texture);
    states.SetRenderTarget(0, target);
    counts.DrawTwice();
    CHECK(copies == 0);
  }
  SECTION("a constant fill writes the source") {
    xd3d::HostTexture* source = textures.GetHostTexture(surface);
    REQUIRE(source);
    const xd3d::HostTextureInfo info = textures.GetTextureInfo(*source);
    const std::vector<rex::u8> texels(size_t{4} * info.width * info.height, 0);
    bool written = false;
    device.draw_manager->fill_constants = [&](std::span<std::byte>) {
      if (!std::exchange(written, true)) {
        textures.WriteHostTexture(*source, 0, 0, std::as_bytes(std::span(texels)), 4 * info.width);
      }
    };
    device.draw_manager->MarkSharedConstantsDirty();
    counts.DrawTwice();
    CHECK(copies == 1);
    device.draw_manager->fill_constants = nullptr;
  }
  CHECK(counts.Wait() == std::vector<rex::u64>{2 * kTargetPixels, expected});
}

REX_TEST_CASE("XD3D draws of one frame follow the format of a texture with a pending resolve",
              "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const int& copies = device.texture_manager->resolve_copies;
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  const rex::u32 black = CreateFilledTexture(device, kColorFormat, 0);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
  constexpr rex::u32 kSwizzleBits = 0xFFFu << 1;
  constexpr rex::u32 kZeroColors = (4 | (4 << 3) | (4 << 6) | (4 << 9)) << 1;
  const rex::u32 colors = header->fetch[3];
  ClearSurface(device, surface, 0xFF0000FF);
  ResolveTarget(device, texture);
  states.SetRenderTarget(0, target);
  states.SetTexture(0, black, 0);

  FrameCounts counts(device);
  counts.DrawOnce();
  states.SetTexture(0, texture, 0);
  counts.DrawTwice();
  CHECK(copies == 0);
  header->fetch[3] = (colors & ~kSwizzleBits) | kZeroColors;
  states.SetTexture(0, texture, 0);
  counts.DrawTwice();
  CHECK(copies == 1);
  header->fetch[3] = colors;
  states.SetTexture(0, texture, 0);
  counts.DrawTwice();
  CHECK(copies == 1);
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 0, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D slots of one texture sample the copy that a later slot of the draw makes",
              "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 surface =
      device.GetTextureManager().CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
  constexpr rex::u32 kSwizzleBits = 0xFFFu << 1;
  constexpr rex::u32 kZeroColors = (4 | (4 << 3) | (4 << 6) | (4 << 9)) << 1;
  const rex::u32 colors = header->fetch[3];
  ClearSurface(device, surface, 0xFF0000FF);
  ResolveTarget(device, texture);
  states.SetRenderTarget(0, target);
  // Slot 0 can sample the source of the resolve, and slot 1 needs the copy.
  header->fetch[3] = (colors & ~kSwizzleBits) | kZeroColors;
  states.SetTexture(1, texture, 0);
  header->fetch[3] = colors;
  states.SetTexture(0, texture, 0);
  std::array<rex::u32, 2> indices{};
  device.draw_manager->fill_constants = [&indices](std::span<std::byte> constants) {
    for (rex::u32 slot = 0; slot < indices.size(); ++slot) {
      indices[slot] = ReadConstant<rex::u32>(constants, slot * rex::u32{sizeof(rex::u32)});
    }
  };

  DrawWholeTarget(device);
  CHECK(device.texture_manager->resolve_copies == 1);
  const std::array<rex::u32, 2> first = indices;
  // The draw after a swap writes each slot from the copy.
  Swap(device);
  DrawWholeTarget(device);
  CHECK(indices == first);
}

REX_TEST_CASE("XD3D draws of one frame follow the content of a companion texture", "[gpu]") {
  FrameRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 255);
  states.SetTexture(0, texture, 0);
  xd3d::HostTexture* host = textures.GetHostTexture(texture);
  REQUIRE(host);

  FrameCounts counts(device);
  SECTION("the CPU writes the companion, which is then destroyed") {
    xd3d::HostTexture* companion = CreateProjectTexture(device, 0);
    textures.SetTextureForDimension(*host, xd3d::TextureDimension::k2D, companion);
    const auto write_companion = [&](rex::u8 value) {
      const std::vector<rex::u8> texels(4 * kTargetPixels, value);
      textures.WriteHostTexture(*companion, 0, 0, std::as_bytes(std::span(texels)), 4 * kWidth);
    };
    counts.DrawTwice();
    write_companion(255);
    counts.DrawTwice();
    write_companion(0);
    counts.DrawTwice();
    textures.DestroyHostTexture(companion);
    counts.DrawTwice();
    CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 0, 2 * kTargetPixels});
  }
  SECTION("the companion is the destination of a resolve") {
    const int& copies = device.texture_manager->resolve_copies;
    const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
    REQUIRE(surface != 0);
    ClearSurface(device, surface, 0xFF000000);
    states.SetRenderTarget(0, target);
    const rex::u32 resolved = CreateFilledTexture(device, kColorFormat, 0);
    xd3d::HostTexture* companion = textures.GetHostTexture(resolved);
    REQUIRE(companion);
    textures.SetTextureForDimension(*host, xd3d::TextureDimension::k2D, companion);
    counts.DrawTwice();
    ClearSurface(device, surface, 0xFF0000FF);
    ResolveTarget(device, resolved);
    states.SetRenderTarget(0, target);
    counts.DrawTwice();
    CHECK(copies == 0);
    ClearSurface(device, surface, 0xFF000000);
    states.SetRenderTarget(0, target);
    CHECK(copies == 1);
    counts.DrawTwice();
    CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 2 * kTargetPixels});
  }
}

REX_TEST_CASE("XD3D draws use a project texture that a draw override sets for one draw", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 0));
  states.SetTexture(0, title.address, 0);
  xd3d::HostTexture* host = states.GetHostTexture(0);
  REQUIRE(host);
  xd3d::HostTexture* project = CreateProjectTexture(device, 255);
  bool replaces = false;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    if (replaces) {
      states.SetHostTexture(0, project);
    }
    device.draw_manager->DrawBase(draw);
    if (replaces) {
      states.SetHostTexture(0, nullptr);
    }
  };

  FrameCounts counts(device);
  counts.DrawOnce();
  replaces = true;
  counts.DrawTwice();
  replaces = false;
  counts.DrawTwice();
  replaces = true;
  counts.DrawOnce();
  CHECK(states.GetHostTexture(0) == host);
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 0, kTargetPixels});
}

REX_TEST_CASE("XD3D draws keep the view of a selected texture while the title takes another view",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetEqualTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 160);
  auto* header =
      device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(texture);
  constexpr rex::u32 kSwizzleBits = 0xFFFu << 1;
  constexpr rex::u32 kZeroColors = (4 | (4 << 3) | (4 << 6) | (4 << 9)) << 1;
  const rex::u32 colors = header->fetch[3];
  states.SetTexture(0, texture, 0);
  states.SetTexture(1, texture, 0);
  xd3d::HostTexture* host = states.GetHostTexture(0);
  REQUIRE(host);
  states.SetHostTexture(0, host);

  FrameCounts counts(device);
  counts.DrawOnce();
  header->fetch[3] = (colors & ~kSwizzleBits) | kZeroColors;
  states.SetTexture(1, texture, 0);
  counts.DrawTwice();
  header->fetch[3] = colors;
  states.SetTexture(1, texture, 0);
  counts.DrawTwice();
  CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, 0, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D draws after a new attach sample the textures that the title binds then",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 255));
  device.GetStateManager().SetTexture(0, title.address, 0);
  const auto draw = [&] { DrawWholeTarget(device); };
  CHECK(CountPixels(device, draw) == kTargetPixels);

  renderer.Detach();
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  CHECK(CountPixels(device, draw) == 0);
  device.GetStateManager().SetTexture(0, title.address, 0);
  CHECK(CountPixels(device, draw) == kTargetPixels);
}

REX_TEST_CASE("XD3D draws of one frame have the state of the registers that the title writes last",
              "[gpu]") {
  using Registers = kernel_xd3d::DeviceRegisters;
  using State = xd3d::DrawCallState;
  struct RegisterChange {
    void (*write)(Registers&);
    bool (*is_applied)(const State&);
  };
  constexpr std::array<RegisterChange, 8> kChanges{
      {{.write = [](Registers& registers) { registers.color_mask = 3; },
        .is_applied = [](const State& state) { return state.blend[0].write_mask == 3; }},
       {.write =
            [](Registers& registers) {
              rex::xenos::reg::RB_BLENDCONTROL control{};
              control.color_destblend = rex::xenos::BlendFactor::kOne;
              registers.blend_control0 = control.value;
            },
        .is_applied =
            [](const State& state) {
              return state.blend[0].destination == rex::xenos::BlendFactor::kOne;
            }},
       {.write = [](Registers& registers) { registers.blend_factor[2] = 0.25f; },
        .is_applied = [](const State& state) { return state.blend_factor[2] == 0.25f; }},
       {.write =
            [](Registers& registers) {
              rex::xenos::reg::RB_DEPTHCONTROL control{};
              control.zfunc = rex::xenos::CompareFunction::kGreater;
              registers.depth_control = control.value;
            },
        .is_applied =
            [](const State& state) {
              return state.depth_function == rex::xenos::CompareFunction::kGreater;
            }},
       {.write = [](Registers& registers) { registers.alpha_ref = 0.5f; },
        .is_applied = [](const State& state) { return state.alpha_reference == 0.5f; }},
       {.write =
            [](Registers& registers) {
              rex::xenos::reg::RB_COLORCONTROL control{};
              control.alpha_test_enable = 1;
              registers.color_control = control.value;
            },
        .is_applied = [](const State& state) { return state.alpha_test; }},
       {.write =
            [](Registers& registers) {
              rex::xenos::reg::PA_CL_CLIP_CNTL control{};
              control.clip_disable = 1;
              registers.clip_control = control.value;
            },
        .is_applied = [](const State& state) { return state.depth_clamp; }},
       {.write =
            [](Registers& registers) {
              rex::xenos::reg::PA_SU_SC_MODE_CNTL control{};
              control.cull_back = 1;
              registers.mode_control = control.value;
            },
        .is_applied = [](const State& state) { return state.cull_back; }}}};
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  State drawn{};
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    drawn = draw.state;
    device.draw_manager->DrawBase(draw);
  };

  Registers& title_registers = *device.GetRegisters();
  for (const RegisterChange& change : kChanges) {
    INFO("change " << &change - kChanges.data());
    const Registers original = title_registers;
    DrawWholeTarget(device);
    CHECK_FALSE(change.is_applied(drawn));
    change.write(title_registers);
    DrawWholeTarget(device);
    CHECK(change.is_applied(drawn));
    title_registers = original;
    DrawWholeTarget(device);
    CHECK_FALSE(change.is_applied(drawn));
  }
}

REX_TEST_CASE("XD3D draws of one frame use the viewport and the scissor that the title sets last",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const auto set_scissor_width = [&states](rex::u32 width) {
    kernel_xd3d::Rect rect{};
    rect.right = static_cast<rex::i32>(width);
    rect.bottom = static_cast<rex::i32>(kHeight);
    states.SetScissorRect(rex::memory::MappedPtr<const kernel_xd3d::Rect>::FromHost(&rect));
  };
  constexpr auto kScissorState = kernel_xd3d::RenderStateType::kScissorTestEnable;

  CHECK(CountPixels(device, [&] {
          DrawWholeTarget(device);
          SetTitleViewport(device, 0, 0, kWidth / 2, kHeight);
          DrawWholeTarget(device);
          DrawWholeTarget(device);
          SetTitleViewport(device, 0, 0, kWidth, kHeight);
          DrawWholeTarget(device);
          SetTitleViewport(device, 0, 0, 0, kHeight);
          DrawWholeTarget(device);
          SetTitleViewport(device, 0, 0, kWidth, kHeight);
          DrawWholeTarget(device);
          set_scissor_width(kWidth / 8);
          DrawWholeTarget(device);
          states.SetRenderState(kScissorState, 1);
          DrawWholeTarget(device);
          set_scissor_width(kWidth / 4);
          DrawWholeTarget(device);
          states.SetRenderState(kScissorState, 0);
          DrawWholeTarget(device);
        }) == 6 * kTargetPixels + kTargetPixels / 8 + kTargetPixels / 4);
}

REX_TEST_CASE("an XD3D draw keeps its state when its override draws with another viewport",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kInnerDraws = 2;
  bool nests = true;
  rex::u32 depth = 0;
  std::vector<rex::f32> widths;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    const rex::f32 width = draw.state.viewport.width;
    widths.push_back(width);
    if (nests && depth < kInnerDraws) {
      ++depth;
      // The title keeps the viewport of the innermost draw.
      SetTitleViewport(device, 0, 0, kWidth >> depth, kHeight);
      DrawWholeTarget(device);
      --depth;
      CHECK(draw.state.viewport.width == width);
    }
    device.draw_manager->DrawBase(draw);
  };

  CHECK(CountPixels(device, [&] {
          DrawWholeTarget(device);
          nests = false;
          DrawWholeTarget(device);
        }) == 2 * kTargetPixels);
  constexpr rex::f32 kFullWidth = kWidth;
  CHECK(widths ==
        std::vector<rex::f32>{kFullWidth, kFullWidth / 2, kFullWidth / 4, kFullWidth / 4});
}

REX_TEST_CASE("an XD3D draw state override runs after a change of the state, a frame and a target",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  xd3d::StateManager& states = device.GetStateManager();
  int calls = 0;
  rex::f32 reference = 0.25f;
  device.draw_manager->override_state = [&](xd3d::DrawCallState& state) {
    ++calls;
    state.alpha_reference = reference;
  };
  rex::f32 drawn = 0.0f;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    drawn = draw.state.alpha_reference;
    device.draw_manager->DrawBase(draw);
  };

  DrawStrip(device);
  DrawStrip(device);
  CHECK(calls == 1);
  reference = 0.75f;
  DrawStrip(device);
  CHECK(calls == 1);
  CHECK(drawn == 0.25f);
  Swap(device);
  DrawStrip(device);
  CHECK(calls == 2);
  CHECK(drawn == 0.75f);
  SetTitleViewport(device, 0, 0, kWidth / 2, kHeight);
  DrawStrip(device);
  DrawStrip(device);
  CHECK(calls == 3);
  states.SetRenderTarget(0, CreateSurfaceOf(device, kWidth, kHeight));
  DrawStrip(device);
  CHECK(calls == 4);
}

REX_TEST_CASE("an XD3D draw state override multiplies the value of the title once", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  device.draw_manager->override_state = [](xd3d::DrawCallState& state) {
    state.alpha_reference *= 2.0f;
  };
  rex::f32 drawn = 0.0f;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    drawn = draw.state.alpha_reference;
    device.draw_manager->DrawBase(draw);
  };

  device.GetRegisters()->alpha_ref = 0.25f;
  DrawStrip(device);
  CHECK(drawn == 0.5f);
  SetTitleViewport(device, 0, 0, kWidth / 2, kHeight);
  DrawStrip(device);
  CHECK(drawn == 0.5f);
  rex::xenos::reg::PA_SU_SC_MODE_CNTL mode{};
  mode.cull_front = 1;
  device.GetRegisters()->mode_control = mode.value;
  DrawStrip(device);
  CHECK(drawn == 0.5f);
}

REX_TEST_CASE("an XD3D draw state override follows a change of only one shader", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  xd3d::ShaderManager& shaders = device.GetShaderManager();
  xd3d::StateManager& states = device.GetStateManager();
  const DrawShaders& bytecodes = GetDrawShaders();
  const auto hash_of = [](const xd3d::ShaderBytecode& bytecode) {
    return rex::HashXXH3(kD3D12 ? bytecode.d3d12 : bytecode.vulkan);
  };
  // Host shaders have no literals, and a change of them leaves every register of the title as it
  // is.
  const rex::u32 other_vertex =
      shaders.CreateHostShader(rex::xenos::ShaderType::kVertex, bytecodes.GetFarVertexShader());
  REQUIRE(other_vertex != 0);
  device.draw_manager->override_state =
      [marked_vertex = hash_of(bytecodes.GetFarVertexShader()),
       marked_pixel = hash_of(bytecodes.GetPixelShader())](xd3d::DrawCallState& state) {
        state.alpha_reference = state.pixel_shader_hash == marked_pixel ? 0.5f : 0.0f;
        state.depth_bias = state.vertex_shader_hash == marked_vertex ? 0.5f : 0.0f;
      };
  rex::f32 reference = -1.0f;
  rex::f32 bias = -1.0f;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    reference = draw.state.alpha_reference;
    bias = draw.state.depth_bias;
    device.draw_manager->DrawBase(draw);
  };

  DrawStrip(device);
  CHECK(reference == 0.5f);
  SetHostPixelShader(device, bytecodes.GetNaNConstantShader());
  DrawStrip(device);
  CHECK(reference == 0.0f);
  CHECK(bias == 0.0f);
  states.SetVertexShader(other_vertex);
  DrawStrip(device);
  CHECK(bias == 0.5f);
}

REX_TEST_CASE("XD3D draws of one frame test the depth of the last clear and the bound depth target",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 depth = states.GetDepthStencilSurface();
  const auto clear_depth = [&device](rex::f64 z) {
    device.GetDrawManager().Clear(0, {}, kClearDepth, 0, z, 0, 0);
  };
  clear_depth(1.0);

  CHECK(CountPixels(device, [&] {
          DrawWholeTarget(device);
          clear_depth(0.0);
          DrawWholeTarget(device);
          states.SetDepthStencilSurface(0);
          DrawWholeTarget(device);
          DrawWholeTarget(device);
          states.SetDepthStencilSurface(depth);
          DrawWholeTarget(device);
          clear_depth(1.0);
          DrawWholeTarget(device);
        }) == 4 * kTargetPixels);
}

REX_TEST_CASE("an XD3D target that is set again is the texture that GetHostTexture returns then",
              "[gpu]") {
  OverrideTextureRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  OverrideTextureManager& textures = *device.texture_manager;
  xd3d::StateManager& states = device.GetStateManager();

  SECTION("a color target") {
    PrepareDraws(device);
    rex::xenos::reg::RB_BLENDCONTROL blend{};
    blend.color_srcblend = rex::xenos::BlendFactor::kOne;
    blend.alpha_srcblend = rex::xenos::BlendFactor::kOne;
    device.GetRegisters()->blend_control0 = blend.value;
    const rex::u32 surface = CreateSurfaceOf(device, kWidth, kHeight);
    ClearSurface(device, surface, 0xFF000000);
    xd3d::HostTexture* const original = textures.GetHostTexture(surface);
    REQUIRE(original);
    textures.replacement =
        textures.CreateHostTexture("replaced target", {.width = kWidth,
                                                       .height = kHeight,
                                                       .format = xd3d::HostFormat::kRGBA8,
                                                       .render_target = true,
                                                       .title_width = kWidth,
                                                       .title_height = kHeight});
    REQUIRE(textures.replacement);
    textures.ClearTexture(*textures.replacement, {0.0f, 0.0f, 0.0f, 1.0f});
    const auto draw = [&](bool replaced) {
      textures.replaced_address = replaced ? surface : 0;
      states.SetRenderTarget(0, surface);
      DrawWholeTarget(device);
    };
    xd3d::HostTexture* last_target = nullptr;
    SECTION("the replacement after the surface") {
      draw(false);
      draw(true);
      last_target = textures.replacement;
    }
    SECTION("the surface after the replacement") {
      draw(true);
      draw(false);
      last_target = original;
    }
    REQUIRE(last_target);
    SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
    BindTarget(device);
    states.SetHostTexture(0, last_target);
    const rex::u64 pixels = CountTargetPixels(device);
    CHECK(pixels == kTargetPixels);
  }
  SECTION("a depth target") {
    PrepareDepthDraws(device);
    const rex::u32 far_depth = states.GetDepthStencilSurface();
    const rex::u32 near_depth = textures.CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
    REQUIRE(near_depth != 0);
    const auto clear_depth = [&](rex::u32 surface, rex::f64 z) {
      states.SetDepthStencilSurface(surface);
      device.GetDrawManager().Clear(0, {}, kClearDepth, 0, z, 0, 0);
    };
    clear_depth(near_depth, 0.0);
    clear_depth(far_depth, 1.0);
    textures.replacement = textures.GetHostTexture(near_depth);
    REQUIRE(textures.replacement);
    const auto draw = [&](bool replaced) {
      textures.replaced_address = replaced ? far_depth : 0;
      states.SetDepthStencilSurface(far_depth);
      DrawWholeTarget(device);
    };
    CHECK(CountPixels(device, [&] {
            draw(false);
            draw(true);
            draw(false);
          }) == 2 * kTargetPixels);
  }
}

REX_TEST_CASE("XD3D draws that differ only in the stride of a stream keep the stencil reference",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDepthDraws(device);
  constexpr rex::u32 kClearStencil = 0x20;
  constexpr rex::u32 kReference = 5;
  constexpr rex::u32 kPositionSize = 2 * sizeof(rex::be_f32);
  device.GetDrawManager().Clear(0, {}, kClearDepth | kClearStencil, 0, 1.0, kReference, 0);
  rex::xenos::reg::RB_DEPTHCONTROL control{};
  control.stencil_enable = 1;
  control.stencilfunc = rex::xenos::CompareFunction::kEqual;
  device.GetRegisters()->depth_control = control.value;
  rex::xenos::reg::RB_STENCILREFMASK masks{};
  masks.stencilref = kReference;
  masks.stencilmask = 0xFF;
  device.GetRegisters()->stencil_ref_mask = masks.value;

  // The strip has a stride of 8 at the start and a stride of 16 after it.
  constexpr rex::u32 kWideOffset = 4 * kPositionSize;
  std::array<rex::be_f32, 24> positions{};
  for (size_t i = 0; i < 4; ++i) {
    for (size_t axis = 0; axis < 2; ++axis) {
      positions[2 * i + axis] = kTargetStrip[2 * i + axis];
      positions[8 + 4 * i + axis] = kTargetStrip[2 * i + axis];
    }
  }
  xd3d::BufferManager& buffers = device.GetBufferManager();
  const rex::u32 vertices = buffers.CreateVertexBuffer(sizeof(positions), 0, 0);
  REQUIRE(vertices != 0);
  std::ranges::copy(positions, device.GetMemory().GetView().TranslateVirtual<rex::be_f32*>(
                                   buffers.LockVertexBuffer(vertices, 0, 0, 0)));
  buffers.UnlockVertexBuffer(vertices);
  xd3d::StateManager& states = device.GetStateManager();

  CHECK(CountPixels(device, [&] {
          states.SetStreamSource(0, vertices, 0, kPositionSize, 0);
          DrawStrip(device);
          states.SetStreamSource(0, vertices, kWideOffset, 2 * kPositionSize, 0);
          DrawStrip(device);
          states.SetStreamSource(0, vertices, 0, kPositionSize, 0);
          DrawStrip(device);
        }) == 3 * kTargetPixels);
}

REX_TEST_CASE("XD3D draws of one frame keep their viewport around a full screen pass", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::HostTexture* const pass_target =
      device.GetTextureManager().GetHostTexture(CreateSurfaceOf(device, kWidth, kHeight));
  REQUIRE(pass_target);
  const std::array<rex::f32, 4> constants{0.5f, 0.5f, 0.5f, 0.5f};
  xd3d::FullscreenPass pass;
  pass.pixel = GetDrawShaders().GetPixelShader();
  pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
  pass.target = pass_target;
  pass.constants = std::as_bytes(std::span(constants));
  SetTitleViewport(device, 0, 0, kWidth / 2, kHeight);
  const auto draw_with_pass = [&] {
    DrawWholeTarget(device);
    CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
  };

  // The query can count the pixels of the pass.
  const rex::u64 first_pixels = CountPixels(device, draw_with_pass);
  CHECK(CountPixels(device, [&] {
          draw_with_pass();
          DrawWholeTarget(device);
        }) == first_pixels + kTargetPixels / 2);
}

REX_TEST_CASE("XD3D draws of one frame use the shader that the project replaced last", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const xd3d::ShaderBytecode pixel = GetDrawShaders().GetPixelShader();
  const rex::u64 hash = rex::HashXXH3(kD3D12 ? pixel.d3d12 : pixel.vulkan);

  CHECK(CountPixels(device, [&] {
          DrawWholeTarget(device);
          device.GetShaderManager().ReplaceShader(hash, GetDrawShaders().GetNegativeTexelShader());
          DrawWholeTarget(device);
          device.GetShaderManager().ReplaceShader(hash, pixel);
          DrawWholeTarget(device);
        }) == 2 * kTargetPixels);
}

REX_TEST_CASE("XD3D draws of one frame use the shader that the title registers last at an address",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kHeaderBytes = 40;
  constexpr rex::u32 kVirtualSize = 0x30;
  constexpr rex::u32 kPhysicalSize = 0x10;
  constexpr rex::u32 kPhysical = 0x800;
  const rex::Result<rex::u32> shader =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(shader);
  xd3d::ShaderManager& shaders = device.GetShaderManager();
  const auto register_shader = [&](rex::u8 value) {
    std::array<rex::u8, kVirtualSize + kPhysicalSize> container{};
    const std::array<rex::be_u32, 3> words{0x102A1100, kVirtualSize, kPhysicalSize};
    std::memcpy(container.data(), words.data(), sizeof(words));
    std::ranges::fill(std::span(container).subspan(kVirtualSize), value);
    const rex::kernel::MemoryView view = device.GetMemory().GetView();
    std::memcpy(view.TranslateVirtual(*shader + kHeaderBytes), container.data(), kVirtualSize);
    std::memcpy(view.TranslateVirtual(*shader + kPhysical), container.data() + kVirtualSize,
                kPhysicalSize);
    shaders.RegisterPixelShader(*shader, *shader + kPhysical);
    const rex::Result<rex::u64> hash = rex::xenos::GetShaderHash(container);
    REQUIRE(hash);
    return *hash;
  };
  constexpr rex::u8 kDiscarding = 1;
  constexpr rex::u8 kCovering = 2;
  shaders.ReplaceShader(register_shader(kDiscarding), GetDrawShaders().GetNegativeTexelShader());
  shaders.ReplaceShader(register_shader(kCovering), GetDrawShaders().GetPixelShader());
  device.GetStateManager().SetPixelShader(*shader);

  CHECK(CountPixels(device, [&] {
          DrawWholeTarget(device);
          register_shader(kDiscarding);
          DrawWholeTarget(device);
          register_shader(kCovering);
          DrawWholeTarget(device);
        }) == 2 * kTargetPixels);
}

REX_TEST_CASE("XD3D draws of one frame use the vertex declaration that the title sets last",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kPositionSize = 2 * sizeof(rex::be_f32);
  std::array<rex::be_f32, 16> positions{};
  for (size_t i = 0; i < 4; ++i) {
    for (size_t axis = 0; axis < 2; ++axis) {
      positions[4 * i + axis] = kTargetStrip[2 * i + axis];
      positions[4 * i + 2 + axis] = kLeftStrip[2 * i + axis];
    }
  }
  xd3d::BufferManager& buffers = device.GetBufferManager();
  const rex::u32 vertices = buffers.CreateVertexBuffer(sizeof(positions), 0, 0);
  REQUIRE(vertices != 0);
  std::ranges::copy(positions, device.GetMemory().GetView().TranslateVirtual<rex::be_f32*>(
                                   buffers.LockVertexBuffer(vertices, 0, 0, 0)));
  buffers.UnlockVertexBuffer(vertices);
  xd3d::StateManager& states = device.GetStateManager();
  states.SetStreamSource(0, vertices, 0, 2 * kPositionSize, 0);
  const rex::u32 first = states.GetVertexDeclaration();
  const std::array<kernel_xd3d::VertexElement, 2> elements{
      {{.stream = 0,
        .offset = kPositionSize,
        .type = static_cast<rex::u32>(rex::xenos::VertexFormat::k_32_32_FLOAT),
        .method = 0,
        .usage = 0,
        .usage_index = 0,
        .padding = 0},
       {.stream = 0xFF,
        .offset = 0,
        .type = 0,
        .method = 0,
        .usage = 0,
        .usage_index = 0,
        .padding = 0}}};
  const rex::u32 second = device.GetShaderManager().CreateVertexDeclaration(
      rex::memory::MappedPtr<const kernel_xd3d::VertexElement>::FromHost(elements.data()));
  REQUIRE(second != 0);

  CHECK(CountPixels(device, [&] {
          DrawStrip(device);
          states.SetVertexDeclaration(second);
          DrawStrip(device);
          states.SetVertexDeclaration(first);
          DrawStrip(device);
        }) == 2 * kTargetPixels + kTargetPixels / 2);
}

REX_TEST_CASE("XD3D draws read a vertex declaration that the title built in its own memory",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  constexpr rex::u32 kPositionSize = 2 * sizeof(rex::be_f32);
  std::array<rex::be_f32, 16> positions{};
  for (size_t i = 0; i < 4; ++i) {
    for (size_t axis = 0; axis < 2; ++axis) {
      positions[4 * i + axis] = kTargetStrip[2 * i + axis];
      positions[4 * i + 2 + axis] = kLeftStrip[2 * i + axis];
    }
  }
  xd3d::BufferManager& buffers = device.GetBufferManager();
  const rex::u32 vertices = buffers.CreateVertexBuffer(sizeof(positions), 0, 0);
  REQUIRE(vertices != 0);
  std::ranges::copy(positions, device.GetMemory().GetView().TranslateVirtual<rex::be_f32*>(
                                   buffers.LockVertexBuffer(vertices, 0, 0, 0)));
  buffers.UnlockVertexBuffer(vertices);
  xd3d::StateManager& states = device.GetStateManager();
  states.SetStreamSource(0, vertices, 0, 2 * kPositionSize, 0);

  kernel_xd3d::VertexElement element{
      .stream = 0,
      .offset = kPositionSize,
      .type = static_cast<rex::u32>(rex::xenos::VertexFormat::k_32_32_FLOAT),
      .method = 0,
      .usage = 0,
      .usage_index = 0,
      .padding = 0};
  const rex::u32 declaration = AllocateTitleHeader(device);
  WriteTitleDeclaration(device, declaration, std::span(&element, 1));
  states.SetVertexDeclaration(declaration);
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == kTargetPixels / 2);

  // The title loads another declaration to the same memory.
  element.offset = 0;
  WriteTitleDeclaration(device, declaration, std::span(&element, 1));
  states.SetVertexDeclaration(declaration);
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == kTargetPixels);

  // The element count of the title includes the end element.
  const std::array<kernel_xd3d::VertexElement, 2> ended{element, GetPositionElements()[1]};
  WriteTitleDeclaration(device, declaration, ended);
  states.SetVertexDeclaration(declaration);
  int calls = 0;
  device.draw_manager->fill_constants = [&calls](std::span<std::byte>) { ++calls; };
  DrawStrip(device);
  DrawStrip(device);
  CHECK(calls > 0);
  const int last_calls = calls;
  states.SetVertexDeclaration(declaration);
  DrawStrip(device);
  CHECK(calls == last_calls);
}

REX_TEST_CASE("XD3D draws of one frame fill the shared constants again only after a change",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetProjectTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  states.SetTexture(0, CreateFilledTexture(device, kColorFormat, 0), 0);
  xd3d::HostTexture* black = CreateProjectTexture(device, 0);
  xd3d::HostTexture* white = CreateProjectTexture(device, 255);
  const rex::u32 boolean_offset = GetConstantOffset("g_BooleansArray");
  xd3d::HostTexture* chosen = black;
  rex::u32 boolean = 0;
  int calls = 0;
  bool marks = false;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    ++calls;
    boolean = ReadConstant<rex::u32>(constants, boolean_offset);
    const rex::u32 index = textures.GetTextureIndex(*chosen, xd3d::TextureDimension::k2D);
    WriteProjectTextureIndex(constants, index);
    if (std::exchange(marks, false)) {
      device.draw_manager->MarkSharedConstantsDirty();
    }
  };

  FrameCounts counts(device);
  counts.DrawTwice();
  int last_calls = calls;
  chosen = white;
  counts.DrawTwice();
  CHECK(calls == last_calls);

  device.draw_manager->MarkSharedConstantsDirty();
  counts.DrawTwice();
  CHECK(calls == last_calls + 1);

  last_calls = calls;
  states.SetHostTexture(5, black);
  counts.DrawTwice();
  CHECK(calls == last_calls + 1);

  last_calls = calls;
  device.GetConstants()->vertex_bools[0] = 0x10;
  counts.DrawTwice();
  CHECK(calls == last_calls + 1);
  CHECK(boolean == 0x10u);

  last_calls = calls;
  marks = true;
  device.draw_manager->MarkSharedConstantsDirty();
  counts.DrawTwice();
  CHECK(calls == last_calls + 2);
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 0, 2 * kTargetPixels, 2 * kTargetPixels,
                                               2 * kTargetPixels, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D draws of one frame follow each value that the shared constants hold", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  device.GetStateManager().SetTexture(0, CreateFilledTexture(device, kColorFormat, 0), 0);
  ChangeFetchConstant(device, 0, [](rex::xenos::TextureFetch& fetch) {
    fetch.mag_filter = rex::xenos::TextureFilter::kLinear;
    fetch.min_filter = rex::xenos::TextureFilter::kLinear;
  });
  SetRuntimeSetting("gpu.anisotropy", "2");

  std::vector<std::byte> block;
  int calls = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    ++calls;
    block.assign(constants.begin(), constants.end());
  };
  rex::u32 max_anisotropy = 0;
  device.draw_manager->override_sampler = [&](rex::u32, xd3d::SamplerState& sampler) {
    max_anisotropy = sampler.max_anisotropy;
  };
  rex::u32 start = 0;
  const auto draw_twice = [&] {
    for (int i = 0; i < 2; ++i) {
      device.GetDrawManager().DrawVertices(
          static_cast<rex::u32>(rex::xenos::PrimitiveType::kTriangleStrip), start, 3);
    }
  };

  draw_twice();
  CHECK(max_anisotropy == 2);
  int last_calls = calls;
  draw_twice();
  CHECK(calls == last_calls);

  start = 1;
  draw_twice();
  CHECK(calls == last_calls + 1);
  CHECK(ReadConstant<rex::u32>(block, GetConstantOffset("g_VertexIndexOffset")) == 1);

  last_calls = calls;
  device.GetRegisters()->alpha_ref = 0.75f;
  draw_twice();
  CHECK(calls == last_calls + 1);
  CHECK(ReadConstant<rex::f32>(block, GetConstantOffset("g_AlphaTestReference")) == 0.75f);

  constexpr rex::u32 kBooleanBytes = 4;
  constexpr rex::u32 kLoopBytes = 16;
  last_calls = calls;
  device.GetConstants()->pixel_bools[3] = 0x20;
  draw_twice();
  CHECK(calls == last_calls + 1);
  CHECK(ReadConstant<rex::u32>(block, GetConstantOffset("g_BooleansArray") + 7 * kBooleanBytes) ==
        0x20);

  last_calls = calls;
  device.GetConstants()->pixel_loops[15] = 3;
  draw_twice();
  CHECK(calls == last_calls + 1);
  CHECK(ReadConstant<rex::u32>(block, GetConstantOffset("g_LoopConstants") + 31 * kLoopBytes) == 3);

  SetRuntimeSetting("gpu.anisotropy", "8");
  draw_twice();
  CHECK(max_anisotropy == 8);
}

REX_TEST_CASE("XD3D draws follow a resolve to a texture that only the shared constants sample",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetProjectTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  states.SetTexture(0, CreateFilledTexture(device, kColorFormat, 0), 0);
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  xd3d::HostTexture* resolved = textures.GetHostTexture(texture);
  REQUIRE(resolved);
  const auto render = [&](rex::u32 color) {
    ClearSurface(device, surface, color);
    ResolveTarget(device, texture);
    states.SetRenderTarget(0, target);
  };
  render(0xFF000000);
  int calls = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    ++calls;
    const rex::u32 index = textures.GetTextureIndex(*resolved, xd3d::TextureDimension::k2D);
    WriteProjectTextureIndex(constants, index);
  };

  FrameCounts counts(device);
  counts.DrawTwice();
  const int last_calls = calls;
  render(0xFFFFFFFF);
  counts.DrawTwice();
  CHECK(calls > last_calls);
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D shared constants follow a texture that a slot loses and gets again", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::HostTexture* black = CreateProjectTexture(device, 0);
  xd3d::HostTexture* white = CreateProjectTexture(device, 255);
  constexpr rex::u32 kOtherSlot = 5;
  rex::u32 first = 0;
  rex::u32 other = 0;
  // The first table holds the 2D texture of each slot.
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    first = ReadConstant<rex::u32>(constants, 0);
    other = ReadConstant<rex::u32>(constants, kOtherSlot * rex::u32{sizeof(rex::u32)});
  };

  DrawWholeTarget(device);
  const rex::u32 empty = other;
  states.SetHostTexture(0, black);
  states.SetHostTexture(kOtherSlot, white);
  DrawWholeTarget(device);
  const rex::u32 black_index = first;
  const rex::u32 white_index = other;
  CHECK(white_index != empty);

  states.SetHostTexture(kOtherSlot, nullptr);
  DrawWholeTarget(device);
  CHECK(first == black_index);
  CHECK(other == empty);

  states.SetHostTexture(kOtherSlot, white);
  DrawWholeTarget(device);
  CHECK(first == black_index);
  CHECK(other == white_index);
}

REX_TEST_CASE("XD3D shared constants of the project start from zeros in each call", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetProjectTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* white = CreateProjectTexture(device, 255);
  bool writes = true;
  int calls = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    ++calls;
    CHECK(ReadConstant<rex::u32>(constants, GetConstantOffset("g_ProjectTextureIndex")) == 0);
    if (writes) {
      WriteProjectTextureIndex(constants,
                               textures.GetTextureIndex(*white, xd3d::TextureDimension::k2D));
    }
  };
  FrameCounts counts(device);
  counts.DrawTwice();
  int last_calls = calls;
  counts.DrawTwice();
  CHECK(calls == last_calls);

  // A slot changes, and the values of the project stay.
  states.SetHostTexture(5, white);
  counts.DrawTwice();
  CHECK(calls == last_calls + 1);

  // The function returns before it writes, and the index 0 is that of the null texture.
  writes = false;
  device.draw_manager->MarkSharedConstantsDirty();
  counts.DrawTwice();
  CHECK(counts.Wait() ==
        std::vector<rex::u64>{2 * kTargetPixels, 2 * kTargetPixels, 2 * kTargetPixels, 0});
}

REX_TEST_CASE("XD3D draws take the index of a resolve that FillSharedConstants finishes", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  xd3d::StateManager& states = device.GetStateManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  const rex::u32 target = states.GetRenderTarget(0);
  const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kColorFormat, 0, 0);
  REQUIRE(surface != 0);
  const rex::u32 texture = CreateFilledTexture(device, kColorFormat, 0);
  xd3d::HostTexture* resolved = textures.GetHostTexture(texture);
  REQUIRE(resolved);
  states.SetTexture(0, texture, 0);
  const auto render = [&](rex::u32 color) {
    ClearSurface(device, surface, color);
    ResolveTarget(device, texture);
    states.SetRenderTarget(0, target);
  };
  render(0xFF000000);
  device.draw_manager->fill_constants = [&](std::span<std::byte>) {
    textures.GetTextureIndex(*resolved, xd3d::TextureDimension::k2D);
  };

  FrameCounts counts(device);
  counts.DrawTwice();
  render(0xFFFFFFFF);
  counts.DrawTwice();
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D draws follow a register that is in no draw state", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  rex::u32 reset_index = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte>) {
    reset_index = device.GetRegisters()->primitive_reset_index;
  };
  for (const rex::u32 written : {1u, 2u}) {
    device.GetRegisters()->primitive_reset_index = written;
    DrawWholeTarget(device);
    CHECK(reset_index == written);
  }
}

REX_TEST_CASE("XD3D draws fill the shared constants again after a change of a project texture",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetProjectTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  device.GetStateManager().SetTexture(0, CreateFilledTexture(device, kColorFormat, 0), 0);
  xd3d::HostTexture* black = CreateProjectTexture(device, 0);
  xd3d::HostTexture* white = CreateProjectTexture(device, 255);
  xd3d::HostTexture* target =
      textures.CreateHostTexture("sampled", {.width = kWidth,
                                             .height = kHeight,
                                             .format = xd3d::HostFormat::kRGBA8,
                                             .render_target = true});
  REQUIRE(target);
  const std::vector<rex::u8> texels(4 * kTargetPixels, 0);
  textures.WriteHostTexture(*target, 0, 0, std::as_bytes(std::span(texels)), 4 * kWidth);
  xd3d::HostTexture* sampled = target;
  int calls = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    ++calls;
    const rex::u32 index = textures.GetTextureIndex(*sampled, xd3d::TextureDimension::k2D);
    WriteProjectTextureIndex(constants, index);
  };

  FrameCounts counts(device);
  counts.DrawTwice();
  int last_calls = calls;
  const std::array<xd3d::HostTexture*, 1> sources{white};
  xd3d::FullscreenPass pass;
  pass.pixel = GetDrawShaders().GetCopyTexelShader();
  pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
  pass.target = target;
  pass.textures = sources;
  CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
  counts.DrawTwice();
  CHECK(calls == last_calls + 1);

  sampled = black;
  device.draw_manager->MarkSharedConstantsDirty();
  counts.DrawTwice();
  last_calls = calls;
  textures.SetTextureForDimension(*black, xd3d::TextureDimension::k2D, white);
  counts.DrawTwice();
  CHECK(calls == last_calls + 1);
  CHECK(counts.Wait() == std::vector<rex::u64>{0, 2 * kTargetPixels, 0, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D draws fill the shared constants in each draw that follows a full screen pass",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetProjectTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  device.GetStateManager().SetTexture(0, CreateFilledTexture(device, kColorFormat, 0), 0);
  xd3d::HostTexture* white = CreateProjectTexture(device, 255);
  xd3d::HostTexture* target =
      textures.CreateHostTexture("sampled", {.width = kWidth,
                                             .height = kHeight,
                                             .format = xd3d::HostFormat::kRGBA8,
                                             .render_target = true});
  REQUIRE(target);
  const std::array<xd3d::HostTexture*, 1> sources{white};
  int calls = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    ++calls;
    xd3d::FullscreenPass pass;
    pass.pixel = GetDrawShaders().GetCopyTexelShader();
    pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
    pass.target = target;
    pass.textures = sources;
    CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
    const rex::u32 index = textures.GetTextureIndex(*target, xd3d::TextureDimension::k2D);
    WriteProjectTextureIndex(constants, index);
  };

  FrameCounts counts(device);
  counts.DrawOnce();
  const int last_calls = calls;
  counts.DrawTwice();
  CHECK(calls == last_calls + 2);
  CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D draws fill the shared constants again in another command list", "[gpu]") {
  constexpr rex::u32 kEnd = 1;
  constexpr rex::u32 kEventType = 8;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetProjectTexelShader());
  xd3d::TextureManager& textures = device.GetTextureManager();
  device.GetStateManager().SetTexture(0, CreateFilledTexture(device, kColorFormat, 0), 0);
  xd3d::HostTexture* white = CreateProjectTexture(device, 255);
  int calls = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    ++calls;
    const rex::u32 index = textures.GetTextureIndex(*white, xd3d::TextureDimension::k2D);
    WriteProjectTextureIndex(constants, index);
  };
  const auto draw = [&device] { DrawWholeTarget(device); };

  CHECK(CountPixels(device, draw) == kTargetPixels);
  int last_calls = calls;
  SwapFrame(device);
  CHECK(CountPixels(device, draw) == kTargetPixels);
  CHECK(calls == last_calls + 1);

  const rex::Result<rex::u32> query =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(query);
  device.GetMemory().GetView().TranslateVirtual<rex::be_u32*>(*query)[1] = kEventType;
  xd3d::QueryManager& queries = device.GetQueryManager();
  FrameCounts counts(device);
  counts.DrawTwice();
  last_calls = calls;
  // The poll of an open event query submits the command list.
  queries.Issue(*query, kEnd);
  CHECK(queries.GetData(*query, *query + 0x100, 4, 0) == 1);
  counts.DrawTwice();
  CHECK(calls == last_calls + 1);
  CHECK(counts.Wait() == std::vector<rex::u64>{2 * kTargetPixels, 2 * kTargetPixels});
}

REX_TEST_CASE("XD3D uses the descriptors of buffers again whose title headers are gone", "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  library.image.shader_cache = &GetVertexBufferInputCache;
  const rex::u32 elements_offset = GetConstantOffset("g_VertexElements");
  std::set<rex::u32> descriptors;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    descriptors.insert(ReadConstant<rex::u32>(constants, elements_offset));
  };
  renderer.RequireAttach(library);
  if (device.IsVulkan()) {
    SKIP("The shaders read vertices through an address on Vulkan");
  }
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  PrepareDraws(device);
  device.GetStateManager().SetVertexShader(
      CreateTitleShader(device, GetTitleShaderContainer(true), true));
  constexpr rex::u32 kFrames = 1200;
  constexpr rex::u32 kHeaderBytes = sizeof(kernel_xd3d::BufferHeader);
  const rex::Result<rex::u32> headers =
      device.GetMemory().Allocate(0x10000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(headers);
  static_assert(kFrames * kHeaderBytes < 0xF000);
  for (rex::u32 frame = 0; frame < kFrames; ++frame) {
    const rex::u32 header = *headers + frame * kHeaderBytes;
    WriteTitleVertices(device, header, *headers + 0xF000, MakeTitleStrip(kTargetStrip));
    device.GetStateManager().SetStreamSource(0, header, 0, 2 * sizeof(rex::be_f32), 0);
    DrawStrip(device);
    Swap(device);
    std::memset(device.GetMemory().GetView().TranslateVirtual<rex::u8*>(header), 0, kHeaderBytes);
  }
  CHECK(descriptors.size() > 1);
  CHECK(descriptors.size() < kFrames / 2);
}

REX_TEST_CASE("XD3D draws fill the shared constants again after a change of a vertex stream",
              "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  DrawTitleImage library;
  library.image.shader_cache = &GetVertexBufferInputCache;
  const rex::u32 elements_offset = GetConstantOffset("g_VertexElements");
  std::array<rex::u32, 4> row{};
  int calls = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte> constants) {
    ++calls;
    row = ReadConstant<std::array<rex::u32, 4>>(constants, elements_offset);
  };
  renderer.RequireAttach(library);
  PrepareDraws(device);
  xd3d::StateManager& states = device.GetStateManager();
  states.SetVertexShader(CreateTitleShader(device, GetTitleShaderContainer(true), true));
  xd3d::BufferManager& buffers = device.GetBufferManager();
  // Two strips, to read from either one.
  const rex::u32 vertices = buffers.CreateVertexBuffer(2 * sizeof(kTargetStrip), 0, 0);
  REQUIRE(vertices != 0);
  auto* const positions = device.GetMemory().GetView().TranslateVirtual<rex::be_f32*>(
      buffers.LockVertexBuffer(vertices, 0, 0, 0));
  std::ranges::copy(kTargetStrip, positions);
  std::ranges::copy(kTargetStrip, positions + kTargetStrip.size());
  buffers.UnlockVertexBuffer(vertices);
  const auto bind = [&](rex::u32 offset) {
    states.SetStreamSource(0, vertices, offset, 2 * sizeof(rex::be_f32), 0);
  };

  bind(0);
  DrawStrip(device);
  DrawStrip(device);
  const int last_calls = calls;
  const std::array<rex::u32, 4> first_row = row;
  bind(0);
  DrawStrip(device);
  CHECK(calls == last_calls);
  bind(sizeof(kTargetStrip));
  DrawStrip(device);
  CHECK(calls == last_calls + 1);
  CHECK(row != first_row);
}

REX_TEST_CASE(
    "XD3D draws with equal state have the literals of the shader that the override selects",
    "[gpu]") {
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  xd3d::StateManager& states = device.GetStateManager();
  kernel_xd3d::DeviceConstants* constants = device.GetConstants();
  shader_test::Fixture fixture;
  fixture.vertex = false;
  const auto create = [&](rex::u32 loop, rex::u32 bools) {
    fixture.ints = {{0x2360, {loop}}};
    fixture.bools = {{0x2310, {{0xFFFFFFF0, bools}}}};
    const std::vector<rex::u8> container = shader_test::Build(fixture).bytes;
    const rex::Result<rex::u64> hash = rex::xenos::GetShaderHash(container);
    REQUIRE(hash);
    device.GetShaderManager().ReplaceShader(*hash, GetDrawShaders().GetPixelShader());
    return std::pair(CreateTitleShader(device, container, false), *hash);
  };
  const auto [selected, selected_hash] = create(7, 0x2);
  const auto [other, other_hash] = create(3, 0x1);

  using Values = std::array<rex::u32, 2>;
  Values values{};
  const rex::u32 bool_offset = GetConstantOffset("g_BooleansArray") + 4 * 4;
  const rex::u32 loop_offset = GetConstantOffset("g_LoopConstants") + 16 * 4 * 4;
  device.draw_manager->fill_constants = [&](std::span<std::byte> shared) {
    values = {ReadConstant<rex::u32>(shared, bool_offset),
              ReadConstant<rex::u32>(shared, loop_offset)};
  };
  device.draw_manager->override_state = [hash = selected_hash](xd3d::DrawCallState& state) {
    state.pixel_shader_hash = hash;
  };

  constants->pixel_bools[0] = 0x50;
  states.SetPixelShader(selected);
  DrawStrip(device);
  CHECK(values == Values{0x52, 7});
  states.SetPixelShader(other);
  CHECK(constants->pixel_loops[0] == 3u);
  DrawStrip(device);
  CHECK(values == Values{0x52, 7});
}

REX_TEST_CASE(
    "an XD3D draw with the state of the last draw leaves a resolve of its target as it was",
    "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  // Each draw adds a fifth to the target.
  kernel_xd3d::DeviceRegisters* registers = device.GetRegisters();
  rex::xenos::reg::RB_BLENDCONTROL blend{};
  blend.color_srcblend = rex::xenos::BlendFactor::kConstantColor;
  blend.color_destblend = rex::xenos::BlendFactor::kOne;
  registers->blend_control0 = blend.value;
  for (auto& factor : registers->blend_factor) {
    factor = 0.2f;
  }
  const rex::u32 texture = CreateColorTexture(device);

  DrawStrip(device);
  ResolveTarget(device, texture);
  DrawStrip(device);
  ResolveTarget(device, texture);
  DrawStrip(device);

  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  device.GetStateManager().SetTexture(0, texture, 0);
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == 0);
  ResolveTarget(device, texture);
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == kTargetPixels);
}

REX_TEST_CASE("an XD3D draw with the state of the last draw binds it again after other commands",
              "[gpu]") {
  constexpr rex::u32 kEnd = 1;
  constexpr rex::u32 kEventType = 8;
  OverrideDrawRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);

  // A full screen pass of the project while it fills the constants.
  xd3d::FullscreenPass pass;
  pass.pixel = GetDrawShaders().GetPixelShader();
  pass.vertex = GetDrawShaders().GetFullscreenVertexShader();
  pass.target = device.GetTextureManager().GetHostTexture(CreateSurfaceOf(device, 8, 8));
  REQUIRE(pass.target);
  bool runs_pass = false;
  int fills = 0;
  device.draw_manager->fill_constants = [&](std::span<std::byte>) {
    if (runs_pass) {
      ++fills;
      CHECK(device.GetDrawManager().DrawFullscreenPass(pass));
    }
  };
  CHECK(CountPixels(device, [&] {
          DrawStrip(device);
          runs_pass = true;
          device.draw_manager->MarkSharedConstantsDirty();
          DrawStrip(device);
          runs_pass = false;
        }) == 2 * kTargetPixels);
  CHECK(fills == 1);

  // A draw of the override with another viewport.
  bool draws_nested = false;
  device.draw_manager->override_draw = [&](xd3d::DrawCall& draw) {
    if (std::exchange(draws_nested, false)) {
      SetTitleViewport(device, 0, 0, kWidth / 2, kHeight);
      DrawStrip(device);
      SetTitleViewport(device, 0, 0, kWidth, kHeight);
    }
    device.draw_manager->DrawBase(draw);
  };
  CHECK(CountPixels(device, [&] {
          DrawStrip(device);
          draws_nested = true;
          DrawStrip(device);
        }) == 2 * kTargetPixels + kTargetPixels / 2);

  const rex::Result<rex::u32> query =
      device.GetMemory().Allocate(0x1000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(query);
  device.GetMemory().GetView().TranslateVirtual<rex::be_u32*>(*query)[1] = kEventType;
  xd3d::QueryManager& queries = device.GetQueryManager();
  {
    FrameCounts counts(device);
    const auto draw_once = [&] { counts.Count([&] { DrawStrip(device); }); };
    draw_once();
    // The poll of an open event query submits the command list.
    queries.Issue(*query, kEnd);
    CHECK(queries.GetData(*query, *query + 0x100, 4, 0) == 1);
    draw_once();
    CHECK(counts.Wait() == std::vector<rex::u64>{kTargetPixels, kTargetPixels});
  }

  DrawStrip(device);
  renderer.Detach();
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  CHECK(CountPixels(device, [&] { DrawStrip(device); }) == kTargetPixels);
}

REX_TEST_CASE("XD3D draws with the bound state follow a vertex constant, a texture and a viewport",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  BindTargetStrip(device);
  xd3d::StateManager& states = device.GetStateManager();
  const rex::u32 vertex = device.GetShaderManager().CreateHostShader(
      rex::xenos::ShaderType::kVertex, GetDrawShaders().GetConstantDepthVertexShader());
  REQUIRE(vertex != 0);
  states.SetVertexShader(vertex);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const rex::u32 white = CreateFilledTexture(device, kColorFormat, 255);
  const rex::u32 black = CreateFilledTexture(device, kColorFormat, 0);
  states.SetTexture(0, white, 0);
  kernel_xd3d::DeviceConstants* constants = device.GetConstants();
  rex::be_u64* masks = device.GetDirtyMasks();
  REQUIRE(constants);
  REQUIRE(masks);
  const auto set_depth = [&](bool visible) {
    constants->vertex_floats[0][0] = visible ? 0.0f : 2.0f;
    masks[0] = ~rex::u64{0};
  };
  const auto alternate = [&](const auto& change) {
    return CountPixels(device, [&] {
      for (const bool visible : {false, true, false, true}) {
        change(visible);
        DrawStrip(device);
      }
    });
  };

  set_depth(true);
  CHECK(alternate(set_depth) == 2 * kTargetPixels);
  CHECK(alternate([&](bool visible) { states.SetTexture(0, visible ? white : black, 0); }) ==
        2 * kTargetPixels);
  CHECK(alternate([&](bool whole) {
          SetTitleViewport(device, 0, 0, whole ? kWidth : kWidth / 2, kHeight);
        }) == 3 * kTargetPixels);
}

REX_TEST_CASE("released XD3D resources leave no memory behind after Swap", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  xd3d::BufferManager& buffers = device.GetBufferManager();
  xd3d::TextureManager& textures = device.GetTextureManager();
  // Equal addresses show that the heap has the same free blocks.
  const auto cycle = [&] {
    const rex::u32 vertices = buffers.CreateVertexBuffer(256, 0, 0);
    const rex::u32 indices = buffers.CreateIndexBuffer(256, 0, 1, 0);
    const rex::u32 texture = CreateColorTexture(device);
    const rex::u32 surface = textures.CreateSurface(kWidth, kHeight, kFormat, 0, 0);
    const rex::u32 level = textures.GetSurfaceLevel(texture, 0);
    rex::u32 locked = 0;
    for (int i = 0; i < 2; ++i) {
      REQUIRE(buffers.LockVertexBuffer(vertices, 0, 0, 0) != 0);
      buffers.UnlockVertexBuffer(vertices);
      REQUIRE(buffers.LockIndexBuffer(indices, 0, 0, 0) != 0);
      buffers.UnlockIndexBuffer(indices);
      kernel_xd3d::LockedRect rect{};
      textures.LockRect(texture, 0,
                        rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect), {}, 0);
      locked = rect.bits;
      REQUIRE(locked != 0);
      device.UnlockDeviceResource(texture, 0, 0);
    }
    const std::array addresses{vertices, indices, texture, surface, level, locked};
    for (const rex::u32 resource : {level, surface, texture, indices, vertices}) {
      REQUIRE(resource != 0);
      device.ReleaseResource(resource);
    }
    // The second Swap destroys the texture that the level surface kept.
    Swap(device);
    Swap(device);
    return addresses;
  };
  cycle();
  const auto first = cycle();
  for (int i = 0; i < 16; ++i) {
    CHECK(cycle() == first);
  }
}

REX_TEST_CASE("an XD3D create reuses released memory without a Swap", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  rex::log::LogCaptureSink sink;
  const auto sink_guard = REX_LOGGER().AddSink(sink);
  const rex::u64 start = sink.GetLatestSequence();
  // Both loops release more than the heap of the renderer has.
  constexpr rex::u32 kSize = 1024 * 1024;
  xd3d::BufferManager& buffers = device.GetBufferManager();
  for (int i = 0; i < 96; ++i) {
    CAPTURE(i);
    const rex::u32 vertices = buffers.CreateVertexBuffer(kSize, 0, 0);
    REQUIRE(vertices != 0);
    device.ReleaseResource(vertices);
  }
  constexpr rex::u32 kTextureType = 3;
  xd3d::TextureManager& textures = device.GetTextureManager();
  for (int i = 0; i < 32; ++i) {
    CAPTURE(i);
    const rex::u32 texture = textures.CreateTexture(1024, 1024, 1, 1, 0, kFormat, 0, kTextureType);
    REQUIRE(texture != 0);
    kernel_xd3d::LockedRect rect{};
    textures.LockRect(texture, 0, rex::memory::MappedPtr<kernel_xd3d::LockedRect>::FromHost(&rect),
                      {}, 0);
    REQUIRE(rect.bits != 0);
    device.UnlockDeviceResource(texture, 0, 0);
    device.ReleaseResource(texture);
  }
  std::vector<rex::log::CapturedMessage> messages;
  sink.CopySince(start, messages);
  CHECK(std::ranges::count(messages, rex::log::Level::kError, &rex::log::CapturedMessage::level) ==
        0);
}

REX_TEST_CASE("an XD3D title header that is built again before Swap shows its new texels",
              "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  rex::u64 pixels = CountTexturePixels(device, texture);
  CHECK(pixels == kTargetPixels);

  device.DestroyResource(texture.address);
  std::ranges::fill(texture.texels, rex::u8{0});
  pixels = CountTexturePixels(device, texture);
  CHECK(pixels == 0);
  Swap(device);
  pixels = CountTargetPixels(device);
  CHECK(pixels == 0);
}

REX_TEST_CASE("an idle XD3D texture of a changed title header is destroyed", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  SetHostPixelShader(device, GetDrawShaders().GetBlueTexelShader());
  const TitleTexture texture = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  WriteTexels(device, texture, {0, 0, 0, 0});
  rex::u64 pixels = CountTexturePixels(device, texture);
  CHECK(pixels == 0);
  // The stage keeps its last texture after a null texture.
  const rex::u32 other = CreateColorTexture(device);
  device.GetStateManager().SetTexture(0, other, 0);
  // More submissions than two cleanups of the title textures are apart.
  const auto swap_often = [&device] {
    for (int i = 0; i < 520; ++i) {
      ClearAndSwap(device);
    }
  };
  swap_often();
  pixels = CountTexturePixels(device, texture);
  CHECK(pixels == 0);

  device.GetStateManager().SetTexture(0, other, 0);
  constexpr rex::u32 kEndian = 1u << 6;
  const rex::u32 fetch = texture.header->fetch[1];
  texture.header->fetch[1] = fetch ^ kEndian;
  swap_often();
  texture.header->fetch[1] = fetch;
  // A new texture has the texels of title memory, not those of the write.
  pixels = CountTexturePixels(device, texture);
  CHECK(pixels == kTargetPixels);
}

// More submissions than two cleanups of the title headers are apart.
constexpr int kIdleSwaps = 520;
constexpr rex::u32 kTextureResource = 3;
constexpr rex::u32 kSurfaceResource = 4;

REX_TEST_CASE("an idle XD3D surface of a changed title header is destroyed", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);
  const rex::u32 changed = AllocateTitleHeader(device);
  const rex::u32 kept = AllocateTitleHeader(device);
  WriteTitleSurface(device, changed, 0, kWidth, kHeight);
  WriteTitleSurface(device, kept, 0, kWidth, kHeight);
  REQUIRE(device.GetTextureManager().GetHostTexture(changed));
  REQUIRE(device.GetTextureManager().GetHostTexture(kept));
  WriteTitleSurface(device, changed, 0, kWidth, 2 * kHeight);

  for (int i = 0; i < kIdleSwaps; ++i) {
    ClearAndSwap(device);
  }

  // The type is 0 for a header without a surface of the renderer.
  CHECK(device.GetResourceType(changed) == 0);
  CHECK(device.GetResourceType(kept) == kSurfaceResource);
}

REX_TEST_CASE("an idle XD3D surface of the title stays while a texture stage uses it", "[gpu]") {
  OverrideTextureRenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);
  const rex::u32 surface = AllocateTitleHeader(device);
  WriteTitleSurface(device, surface, 0, kWidth, kHeight);
  OverrideTextureManager& textures = *device.texture_manager;
  textures.replacement = textures.GetHostTexture(surface);
  REQUIRE(textures.replacement);
  const TitleTexture title = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  textures.replaced_address = title.address;
  device.GetStateManager().SetTexture(0, title.address, 0);
  REQUIRE(device.GetStateManager().GetHostTexture(0) == textures.replacement);
  WriteTitleSurface(device, surface, 0, kWidth, 2 * kHeight);

  for (int i = 0; i < kIdleSwaps; ++i) {
    ClearAndSwap(device);
  }

  CHECK(device.GetResourceType(surface) == kSurfaceResource);
  CHECK(device.GetStateManager().GetHostTexture(0) == textures.replacement);
}

REX_TEST_CASE("XD3D keeps a limited number of idle surfaces of the title", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);
  constexpr rex::u32 kLimit = 256;
  constexpr rex::u32 kStride = 0x40;
  const rex::Result<rex::u32> headers =
      device.GetMemory().Allocate(0x5000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(headers);
  for (rex::u32 i = 0; i <= kLimit; ++i) {
    WriteTitleSurface(device, *headers + i * kStride, i, 16, 16);
    REQUIRE(device.GetTextureManager().GetHostTexture(*headers + i * kStride));
  }

  for (int i = 0; i < kIdleSwaps; ++i) {
    ClearAndSwap(device);
  }

  rex::u32 count = 0;
  for (rex::u32 i = 0; i <= kLimit; ++i) {
    count += device.GetResourceType(*headers + i * kStride) == kSurfaceResource ? 1 : 0;
  }
  CHECK(count == kLimit);
}

REX_TEST_CASE("an idle XD3D header of a shared texture is removed", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const TitleTexture first = CreateTitleTexture(device, AllocateTitleTexels(device, 160));
  const rex::u32 second = AllocateTitleHeader(device);
  *device.GetMemory().GetView().TranslateVirtual<kernel_xd3d::TextureHeader*>(second) =
      *first.header;
  xd3d::TextureManager& textures = device.GetTextureManager();
  xd3d::HostTexture* const shared = textures.GetHostTexture(first.address);
  REQUIRE(shared);
  REQUIRE(textures.GetHostTexture(second) == shared);
  const auto swap_often = [&](rex::u32 used) {
    for (int i = 0; i < kIdleSwaps; ++i) {
      if (used != 0) {
        REQUIRE(textures.GetHostTexture(used) == shared);
      }
      ClearAndSwap(device);
    }
  };

  SECTION("the first header stays in use") {
    swap_often(first.address);
    CHECK(device.GetResourceType(first.address) == kTextureResource);
    CHECK(device.GetResourceType(second) == 0);
  }
  SECTION("the second header stays in use") {
    swap_often(second);
    CHECK(device.GetResourceType(first.address) == 0);
    CHECK(device.GetResourceType(second) == kTextureResource);
    CHECK(textures.GetHostTexture(second) == shared);
  }
  SECTION("no header stays in use, and one stays for the texture") {
    swap_often(0);
    CHECK((device.GetResourceType(first.address) == kTextureResource) !=
          (device.GetResourceType(second) == kTextureResource));
  }
}

REX_TEST_CASE("XD3D keeps its automatic surfaces over a second device setup and a Reset", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const OriginalsTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  const rex::Result<rex::u32> address =
      device.GetMemory().Allocate(0x4000, 0x1000, rex::kernel::GuestProtect::kReadWrite);
  REQUIRE(address);
  kernel_xd3d::PresentParameters parameters = MakeParameters(kWidth, kHeight);
  parameters.auto_depth_stencil = 1;
  parameters.auto_depth_stencil_format = kDepthFormat;
  using ParametersPtr = rex::memory::MappedPtr<const kernel_xd3d::PresentParameters>;
  g_title_device = {.device = &device};
  device.SetDeviceAddress(*address);
  REQUIRE(device.InitializeHardwareDevice(ParametersPtr::FromHost(&parameters)) == 1);
  const rex::u32 back_buffer = g_title_device.back_buffer;
  const rex::u32 depth = g_title_device.depth;

  CHECK(device.ReleaseReference() == 0);
  device.SetDeviceAddress(*address);
  REQUIRE(device.InitializeHardwareDevice(ParametersPtr::FromHost(&parameters)) == 1);
  CHECK(g_title_device.back_buffer == back_buffer);
  CHECK(g_title_device.depth == depth);

  parameters.back_buffer_width = 2 * kWidth;
  parameters.back_buffer_height = 2 * kHeight;
  device.Reset(ParametersPtr::FromHost(&parameters));
  xd3d::StateManager& states = device.GetStateManager();
  CHECK(states.GetRenderTarget(0) == back_buffer);
  CHECK(states.GetDepthStencilSurface() == depth);
  for (const rex::u32 surface : {back_buffer, depth}) {
    kernel_xd3d::SurfaceDesc desc{};
    device.GetTextureManager().GetSurfaceDesc(
        surface, rex::memory::MappedPtr<kernel_xd3d::SurfaceDesc>::FromHost(&desc));
    CHECK(desc.width == 2 * kWidth);
    CHECK(desc.height == 2 * kHeight);
    // The device, the getter above and this call.
    CHECK(device.AddResourceReference(surface) == 3);
  }
}

REX_TEST_CASE("an XD3D Reset creates and releases the automatic depth surface", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const OriginalsTitleImage library;
  renderer.RequireAttach(library);
  const TitleThread thread(renderer.GetRuntime(), device.GetMemory());
  AllocateDevice(device);
  g_title_device = {.device = &device};
  kernel_xd3d::PresentParameters parameters = MakeParameters(kWidth, kHeight);
  using ParametersPtr = rex::memory::MappedPtr<const kernel_xd3d::PresentParameters>;
  REQUIRE(device.InitializeHardwareDevice(ParametersPtr::FromHost(&parameters)) == 1);
  xd3d::StateManager& states = device.GetStateManager();
  const auto* first =
      device.GetMemory().GetView().TranslateVirtual<const kernel_xd3d::SurfaceHeader*>(
          g_title_device.depth);

  device.Reset(ParametersPtr::FromHost(&parameters));
  CHECK(first->resource.reference_count == 0);
  CHECK(states.GetDepthStencilSurface() == 0);

  parameters = MakeParameters(2 * kWidth, 2 * kHeight);
  parameters.auto_depth_stencil = 1;
  parameters.auto_depth_stencil_format = kDepthFormat;
  device.Reset(ParametersPtr::FromHost(&parameters));
  const rex::u32 depth = states.GetDepthStencilSurface();
  REQUIRE(depth != 0);
  CHECK(states.GetHostDepthTarget() == device.GetTextureManager().GetHostTexture(depth));
  kernel_xd3d::SurfaceDesc desc{};
  device.GetTextureManager().GetSurfaceDesc(
      depth, rex::memory::MappedPtr<kernel_xd3d::SurfaceDesc>::FromHost(&desc));
  CHECK(desc.width == 2 * kWidth);
  CHECK(desc.height == 2 * kHeight);

  parameters.auto_depth_stencil = 0;
  device.Reset(ParametersPtr::FromHost(&parameters));
  CHECK(states.GetDepthStencilSurface() == 0);
  // The getter above and this call, without the reference of the device.
  CHECK(device.AddResourceReference(depth) == 2);
}
