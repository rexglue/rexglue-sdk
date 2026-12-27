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

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <rex/gpu/xd3d.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/guest.h>
#include <rex/kernel/xd3d.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/kernel/shim.h>
#include <rex/kernel/title_runtime.h>
#include <rex/module.h>
#include <rex/ppc/context.h>
#include <rex/ppc/image.h>
#include <rex/settings_registry.h>
#include <rex/title.h>
#include <rex/xenos/format.h>
#include <rex/xenos/register.h>
#include <rex/xenos/shader_cache.h>
#include <rex/xenos/state.h>

#include "codegen/tool_runtime.h"
#include "gpu/vulkan_test_device.h"
#include "kernel/title_fixture.h"
#include "kernel/title_image.h"
#include "shadergen/shader_binding_layout.h"
#include "shadergen/shadergen_build.h"
#include "shadergen/shadergen_cache.h"
#include "temp_folder.h"
#include "test_memory.h"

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
constexpr std::array<rex::f32, 8> kTargetStrip{-2.0f, 2.0f, 2.0f, 2.0f, -2.0f, -2.0f, 2.0f, -2.0f};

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
                                                .constant_space = 10});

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

class DeviceProvider final : public rex::Module {
 public:
  explicit DeviceProvider(xd3d::RenderDevice& device) : device_(device) {}

  REX_MODULE_NAME(rex::ModuleName("test_xd3d_device"))
  REX_SERVES_FROM(device_, xd3d::RenderDevice)

  rex::Result<void> Connect(rex::IInterfaceFactory& factory) override {
    modules_ = factory.Get<rex::IModuleManager>();
    return {};
  }

  rex::gpu::IGraphicsDriver* GetDriver() const {
    return modules_->GetInterface<rex::gpu::IGraphicsDriver>(rex::modules::kGraphicsXD3D);
  }

 private:
  xd3d::RenderDevice& device_;
  rex::IModuleManager* modules_ = nullptr;
};

class RendererApp final : public rex::test::ObjectApp<rex::codegen::ToolApp> {
 public:
  explicit RendererApp(xd3d::RenderDevice& device)
      : ObjectApp("xd3d_renderer_test"), provider_(device) {
    rex::test::ReleaseTestMemory();
    rex::test::ResetTitlePaths();
  }

  // The provider is a member, and the modules stop before it is destroyed.
  ~RendererApp() override { Shutdown(); }

  rex::Result<rex::codegen::ToolRuntime> OpenTitle() { return Open(folder_.path); }

  rex::gpu::IGraphicsDriver* GetDriver() const { return provider_.GetDriver(); }

 protected:
  void OnRegisterModules(std::vector<rex::IModule*>& providers) override {
    ObjectApp::OnRegisterModules(providers);
    providers.push_back(&provider_);
  }

  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    REX_TRY_VOID(ToolApp::OnConfigure(settings));
    REX_TRY_VOID(root.SetText(rex::SettingLayer::kTitle, folder_.path.string()));
    REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "gpu.xd3d.host_api",
                                  kD3D12 ? "d3d12" : "vulkan"));
    if (kD3D12) {
      REX_TRY_VOID(settings.SetText(rex::SettingLayer::kTitle, "gpu.d3d12.adapter", "-2"));
    }
    return GetGraphics().GetSettings().driver.SetText(rex::SettingLayer::kTitle, "xd3d");
  }

 private:
  rex::test::TempFolder folder_{"rex_xd3d_"};
  DeviceProvider provider_;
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

class DrawShaders {
 public:
  DrawShaders() {
    using rex::xenos::GeometryShaderType;
    using rex::xenos::ShaderContainerType;
    constexpr rex::u64 kVertexHash = 1;
    constexpr rex::u64 kPixelHash = 2;
    const rex::test::TempFolder work{"rex_xd3d_shaders_"};
    rexglue::cli::BuildInput input;
    input.layout = layout_;
    input.targets = {kD3D12 ? rexglue::cli::ShaderTarget::kDXIL
                            : rexglue::cli::ShaderTarget::kSPIRV};
    input.work_directory = work.path;

    std::string vertex_text =
        rex::xenos::RenderGeometryShader(layout_, GeometryShaderType::kClipPlane);
    vertex_text.erase(vertex_text.rfind("#include"));
    vertex_text += R"(
rexGeometryInput main([[vk::location(0)]] uint2 position : POSITION0)
{
    rexGeometryInput output = (rexGeometryInput)0;
    output.position = float4(asfloat(position), 0.0, 1.0);
    output.position.xy += g_HalfPixelOffset * output.position.w;
    return output;
}
)";
    input.shaders = {
        {.hash = kVertexHash,
         .name = "vertex",
         .type = ShaderContainerType::kVertex,
         .text = vertex_text},
        {.hash = kPixelHash,
         .name = "pixel",
         .type = ShaderContainerType::kPixel,
         .text = "float4 main() : SV_Target0 { return float4(1, 1, 1, 1); }\n"},
        {.hash = rex::xenos::kRectangleGeometryShaderHash,
         .name = "rectangle_geometry",
         .text = rex::xenos::RenderGeometryShader(layout_, GeometryShaderType::kRectangle),
         .is_geometry_shader = true},
        {.hash = rex::xenos::kClipPlaneGeometryShaderHash,
         .name = "clip_plane_geometry",
         .text = rex::xenos::RenderGeometryShader(layout_, GeometryShaderType::kClipPlane),
         .is_geometry_shader = true}};

    rexglue::cli::BuildOutput output;
    const rex::Result<void> compiled = rexglue::cli::CompileShaders(input, output);
    INFO((compiled ? std::string() : compiled.error().message));
    REQUIRE(compiled);
    INFO((output.failures.empty() ? std::string() : output.failures.front()));
    REQUIRE(output.failures.empty());

    std::vector<rexglue::cli::CompiledShader> geometry;
    for (rexglue::cli::CompiledShader& shader : output.shaders) {
      if (shader.is_geometry_shader) {
        geometry.push_back(std::move(shader));
      } else {
        (shader.hash == kVertexHash ? vertex_ : pixel_) = std::move(shader);
      }
    }
    auto files = rexglue::cli::RenderShaderCache(geometry, input.targets);
    INFO((files ? std::string() : files.error().message));
    REQUIRE(files);
    files_ = std::move(*files);

    rex::u32 shared_constants_size = 0;
    for (const rex::xenos::SharedConstant& constant : layout_.shared_constants) {
      const rex::u32 size = rex::xenos::GetSharedConstantSize(constant);
      shared_constants_size =
          std::max(shared_constants_size, (constant.offset + size + 15) / 16 * 16);
      constants_.push_back({.name = constant.name, .offset = constant.offset, .size = size});
    }
    for (const rex::xenos::VertexInputBinding& binding : layout_.vertex_inputs) {
      inputs_.push_back({.usage = static_cast<rex::u8>(binding.usage),
                         .usage_index = binding.usage_index,
                         .location = static_cast<rex::u8>(binding.location),
                         .decode_in_shader = true});
    }
    cache_ = std::make_unique<const rex::xenos::ShaderCache>(
        files_.entries, rex::xenos::ShaderBlock{.bytes = files_.dxil, .size = files_.dxil_size},
        rex::xenos::ShaderBlock{.bytes = files_.spirv, .size = files_.spirv_size},
        rex::xenos::ShaderBlock{},
        rex::xenos::ShaderLayout{.constants = constants_,
                                 .inputs = inputs_,
                                 .shared_constants_size = shared_constants_size,
                                 .texture_slots = layout_.descriptor_table_bytes / 4,
                                 .constant_space = 10});
  }

  const rex::xenos::ShaderCache& GetCache() const { return *cache_; }
  xd3d::ShaderBytecode GetVertexShader() const {
    return {.d3d12 = vertex_.dxil, .vulkan = vertex_.spirv};
  }
  xd3d::ShaderBytecode GetPixelShader() const {
    return {.d3d12 = pixel_.dxil, .vulkan = pixel_.spirv};
  }

 private:
  const rex::xenos::ShaderBindingLayout layout_ = rex::xenos::MakeXD3DLayout();
  std::vector<rex::xenos::ShaderLayoutConstant> constants_;
  std::vector<rex::xenos::ShaderVertexInput> inputs_;
  rexglue::cli::ShaderCacheFiles files_;
  std::unique_ptr<const rex::xenos::ShaderCache> cache_;
  rexglue::cli::CompiledShader vertex_;
  rexglue::cli::CompiledShader pixel_;
};

const DrawShaders& GetDrawShaders() {
  static const DrawShaders kShaders;
  return kShaders;
}

const rex::xenos::ShaderCache& GetDrawShaderCache() {
  return GetDrawShaders().GetCache();
}

struct DrawTitleImage : XD3DTitleImage {
  DrawTitleImage() {
    GetDrawShaders();
    image.shader_cache = &GetDrawShaderCache;
  }
};

struct VulkanRequirement : rex::test::VulkanTestDevice {};

class XD3DRendererFixture {
 public:
  explicit XD3DRendererFixture(xd3d::RenderDevice& device) : device_(device), app_(device) {
    if constexpr (!kD3D12) {
      const VulkanRequirement vulkan;
    }
    auto tool = app_.OpenTitle();
    INFO((tool ? std::string() : tool.error().message));
    REQUIRE(tool);
    tool_ = std::make_unique<rex::codegen::ToolRuntime>(std::move(*tool));
  }

  ~XD3DRendererFixture() { Detach(); }

  rex::Result<void> Attach(const XD3DTitleImage& library) { return Attach(device_, library); }

  rex::Result<void> Attach(xd3d::RenderDevice& device, const XD3DTitleImage& library) {
    return device.AttachTitle(
        {tool_->GetRuntime().GetGuestMemory(), &library.image, nullptr, rex::VideoMode{}});
  }

  void RequireAttach(const XD3DTitleImage& library) {
    const rex::Result<void> attached = Attach(library);
    INFO((attached ? std::string() : attached.error().message));
    REQUIRE(attached);
  }

  void Detach() {
    if (rex::gpu::IGraphicsDriver* driver = app_.GetDriver()) {
      driver->DetachTitle();
    }
    device_.DetachTitle();
  }

 private:
  xd3d::RenderDevice& device_;
  RendererApp app_;
  std::unique_ptr<rex::codegen::ToolRuntime> tool_;
};

rex::u32 BindTarget(xd3d::RenderDevice& device) {
  const rex::u32 surface = device.GetTextureManager().CreateSurface(kWidth, kHeight, kFormat, 0, 0);
  REQUIRE(surface != 0);
  device.GetStateManager().SetRenderTarget(0, surface);
  return surface;
}

void ClearAndSwap(xd3d::RenderDevice& device) {
  device.GetDrawManager().Clear(0, {}, kClearTarget, 0xFF00FF00, 1.0, 0, 0);
  device.GetPresentManager().Swap(0, 0);
}

// Releases a blocked swap, to prevent a hang after a failed check.
void UnblockSwap(std::future<void>& swap, kernel_xd3d::PresentManager& present) {
  NoInterrupts interrupts;
  while (swap.wait_for(10ms) != std::future_status::ready) {
    present.RaiseVBlank(interrupts);
  }
}

class FloatTextureManager final : public xd3d::TextureManager {
 public:
  using TextureManager::TextureManager;

 protected:
  void OverrideSurface(xd3d::SurfaceOptions& surface) override {
    surface.host_format = xd3d::HostFormat::kRGBA16F;
  }
};

class FloatRenderDevice final : public xd3d::RenderDevice {
 public:
  FloatRenderDevice() { SetTextureManager(std::make_unique<FloatTextureManager>(*this)); }
};

class DrawStateManager final : public xd3d::StateManager {
 public:
  using StateManager::GetDrawState;
  using StateManager::StateManager;
};

class DrawStateRenderDevice final : public xd3d::RenderDevice {
 public:
  DrawStateRenderDevice() { SetStateManager(std::make_unique<DrawStateManager>(*this)); }
};

// Scales surfaces by a factor that a test can change. A texture keeps the choice of the base.
class ScalingTextureManager final : public xd3d::TextureManager {
 public:
  using TextureManager::TextureManager;

  rex::f32 scale = 2.0f;

 protected:
  void OverrideSurface(xd3d::SurfaceOptions& surface) override {
    if (surface.is_texture) {
      TextureManager::OverrideSurface(surface);
      return;
    }
    surface.scale_x = scale;
    surface.scale_y = scale;
  }
};

class ScalingRenderDevice final : public xd3d::RenderDevice {
 public:
  ScalingRenderDevice() {
    auto manager = std::make_unique<ScalingTextureManager>(*this);
    texture_manager = manager.get();
    SetTextureManager(std::move(manager));
    SetStateManager(std::make_unique<DrawStateManager>(*this));
  }

  ScalingTextureManager* texture_manager = nullptr;
};

class ExtraFramePresentManager final : public xd3d::PresentManager {
 public:
  using xd3d::PresentManager::PresentManager;

  bool swaps_extra_frame = false;

 protected:
  rex::u32 GetVBlanksPerSwap() const override {
    return swaps_extra_frame ? 0 : xd3d::PresentManager::GetVBlanksPerSwap();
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

  const std::array<kernel_xd3d::VertexElement, 2> elements{
      {{.stream = 0,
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

bool DrawPositions(xd3d::RenderDevice& device, rex::xenos::PrimitiveType type,
                   std::span<const rex::f32> positions) {
  const std::vector<rex::be_f32> vertices(positions.begin(), positions.end());
  return device.GetDrawManager().DrawHostVertices(type, std::as_bytes(std::span(vertices)),
                                                  2 * sizeof(rex::be_f32));
}

void SetOnlyClipPlane(xd3d::RenderDevice& device, rex::u32 index,
                      const std::array<rex::be_f32, 4>& plane) {
  device.GetStateManager().SetClipPlane(
      index, rex::memory::MappedPtr<const rex::be_f32>::FromHost(plane.data()));
  rex::xenos::reg::PA_CL_CLIP_CNTL clip{};
  clip.ucp_ena = 1u << index;
  device.GetRegisters()->clip_control = clip.value;
}

template <typename Draws>
rex::u64 CountPixels(xd3d::RenderDevice& device, const Draws& draws) {
  const std::unique_ptr<xd3d::OcclusionQuery> query =
      device.GetQueryManager().CreateOcclusionQuery();
  REQUIRE(query);
  query->Begin();
  draws();
  query->End();
  device.GetPresentManager().Swap(0, 0);
  const auto deadline = std::chrono::steady_clock::now() + 10s;
  std::optional<rex::u64> pixels = query->GetResult();
  while (!pixels && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
    pixels = query->GetResult();
  }
  REQUIRE(pixels);
  return pixels.value_or(0);
}

constexpr auto kDepthFormat = static_cast<rex::u32>(rex::xenos::TextureFormat::k_24_8);
constexpr rex::u32 kClearDepth = 0x10;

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

bool Contains(const rex::Result<void>& result, std::string_view text) {
  return !result && result.error().message.find(text) != std::string::npos;
}

}  // namespace

REX_TEST_CASE("the XD3D renderer starts without a window and stops", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  CHECK(device.IsVulkan() == !kD3D12);
  CHECK(device.GetPresentManager().GetOutputWidth() == 0);
}

REX_TEST_CASE("attaching a title without the XD3D offsets fails with their names", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  CHECK(Contains(renderer.Attach(XD3DTitleImage(false, true)), "constants"));
  CHECK(Contains(renderer.Attach(XD3DTitleImage(true, false)), "D3DDevice_Swap"));

  xd3d::RenderDevice without_driver;
  const XD3DTitleImage library;
  CHECK(Contains(renderer.Attach(without_driver, library), "gpu.driver to xd3d"));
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
  const rex::u32 depth = textures.CreateSurface(kWidth, kHeight, kDepthFormat, 0, 0);
  CHECK(get_format(depth) == xd3d::HostFormat::kD32FS8);
}

REX_TEST_CASE("a draw takes the user clip planes that the title enabled", "[gpu]") {
  DrawStateRenderDevice device;
  auto& states = static_cast<DrawStateManager&>(device.GetStateManager());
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
  device.GetStateManager().SetVertexShader(shader);
  CHECK(device.GetStateManager().GetVertexShader() == shader);
}

REX_TEST_CASE("XD3D swaps without a present thread do not block without an interval", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  xd3d::PresentManager& present = device.GetPresentManager();
  present.SetPresentationInterval(kImmediate);
  BindTarget(device);

  std::future<void> swaps = std::async(std::launch::async, [&device] {
    ClearAndSwap(device);
    ClearAndSwap(device);
  });
  CHECK(swaps.wait_for(5s) == std::future_status::ready);
  UnblockSwap(swaps, present);
  CHECK(present.GetSwapCount() == 2);
}

REX_TEST_CASE("the XD3D renderer measures the GPU time of its frames", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const XD3DTitleImage library;
  renderer.RequireAttach(library);
  device.GetPresentManager().SetPresentationInterval(kImmediate);
  BindTarget(device);

  CHECK(device.GetGPUFrameTime() == 0.0);
  for (int i = 0; i < 6; ++i) {
    ClearAndSwap(device);
  }
  CHECK(device.GetGPUFrameTime() > 0.0);
}

REX_TEST_CASE("each XD3D swap of a drawn frame waits for its own vertical blank", "[gpu]") {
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

  std::future<void> empty = std::async(std::launch::async, [&present] { present.Swap(0, 0); });
  CHECK(empty.wait_for(5s) == std::future_status::ready);
  UnblockSwap(empty, present);

  const rex::u32 blanks = present.GetVBlankCount();
  std::future<void> third = std::async(std::launch::async, [&device] { ClearAndSwap(device); });
  CHECK(third.wait_for(50ms) == std::future_status::timeout);
  present.RaiseVBlank(interrupts);
  CHECK(third.wait_for(5s) == std::future_status::ready);
  UnblockSwap(third, present);
  CHECK(present.GetVBlankCount() == blanks + 1);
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

REX_TEST_CASE("an XD3D draw is clipped by the user clip planes of the title", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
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

REX_TEST_CASE("an XD3D indexed draw adds the base vertex to its indices", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);

  xd3d::BufferManager& buffers = device.GetBufferManager();
  constexpr rex::u32 kIndex16 = 1;
  const rex::u32 vertices = buffers.CreateVertexBuffer(16 * sizeof(rex::be_f32), 0, 0, 0);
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

REX_TEST_CASE("an XD3D rectangle list covers the whole rectangle", "[gpu]") {
  xd3d::RenderDevice device;
  XD3DRendererFixture renderer(device);
  const DrawTitleImage library;
  renderer.RequireAttach(library);
  PrepareDraws(device);
  const std::array<rex::f32, 6> corners{-2.0f, 2.0f, 2.0f, 2.0f, -2.0f, -2.0f};

  const rex::u64 covered = CountPixels(device, [&] {
    CHECK(DrawPositions(device, rex::xenos::PrimitiveType::kRectangleList, corners));
  });
  CHECK(covered == kTargetPixels);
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
  device.GetTextureManager().ApplySurfaceOptions();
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
  device.GetTextureManager().ApplySurfaceOptions();
  CHECK(GetInfo(device, texture).width == 2 * kWidth);

  device.texture_manager->scale = 3.0f;
  device.GetTextureManager().ApplySurfaceOptions();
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
  auto& states = static_cast<DrawStateManager&>(device.GetStateManager());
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
