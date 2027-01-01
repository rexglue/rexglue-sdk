/**
 * @file        gpu/xd3d/host_device.cpp
 * @brief       The NRI device, its pipeline layout, descriptor heaps and function tables
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "gpu/xd3d/host_device.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <Extensions/NRIWrapperVK.h>

#include <rex/logging/log_category.h>
#include <rex/platform.h>
#include <rex/platform/dynlib.h>

#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#if REX_PLATFORM_WIN32
#include <d3d12.h>
#include <dxgi1_3.h>
#endif

#include "gpu/xd3d/command_list.h"
#if REX_PLATFORM_MAC
#include "gpu/vulkan_moltenvk.h"
#endif

#ifdef ERROR
#undef ERROR
#endif

namespace rex::gpu::xd3d {

#if REX_XD3D_METAL
namespace shaders::metal {
#include "gpu/xd3d/shaders/metal/xd3d_metallib.h"
}  // namespace shaders::metal

std::span<const u8> GetMetalShaderLibrary() {
  return {shaders::metal::kLibrary, shaders::metal::kLibrary_len};
}
#else
std::span<const u8> GetMetalShaderLibrary() {
  return {};
}
#endif

namespace {

constinit NRIFunctions g_nri{};

constexpr nri::StageBits kDrawStages = nri::StageBits::VERTEX_SHADER |
                                       nri::StageBits::GEOMETRY_SHADER |
                                       nri::StageBits::FRAGMENT_SHADER;
constexpr nri::DescriptorRangeBits kBindlessRange =
    nri::DescriptorRangeBits::PARTIALLY_BOUND | nri::DescriptorRangeBits::ARRAY |
    nri::DescriptorRangeBits::ALLOW_UPDATE_AFTER_SET;
constexpr f32 kMaxSamplerLod = 16.0f;
constexpr u32 kComparisonDescriptorSets = 5;

struct NullTexture {
  nri::TextureType type;
  nri::TextureView view;
  nri::Dim_t layers;
};
constexpr std::array<NullTexture, kNullTextureSlots> kNullTextures{{
    {nri::TextureType::TEXTURE_2D, nri::TextureView::TEXTURE, 1},
    {nri::TextureType::TEXTURE_3D, nri::TextureView::TEXTURE, 1},
    {nri::TextureType::TEXTURE_2D, nri::TextureView::TEXTURE_CUBE, 6},
    {nri::TextureType::TEXTURE_2D, nri::TextureView::TEXTURE_ARRAY, 1},
}};

const char* APIName(HostAPI api) {
  switch (api) {
    case HostAPI::kD3D12:
      return "Direct3D 12";
    case HostAPI::kMetal:
      return "Metal";
    default:
      return "Vulkan";
  }
}

void NRI_CALL OnMessage(nri::Message type, const char* /*file*/, uint32_t /*line*/,
                        const char* message, void* /*user*/) {
  switch (type) {
    case nri::Message::ERROR:
      REXGPU_ERROR("NRI: {}", message);
      break;
    case nri::Message::WARNING:
      REXGPU_WARN("NRI: {}", message);
      break;
    default:
      if (std::string_view(message).find("[DeviceLost]") != std::string_view::npos) {
        REXGPU_WARN("NRI: {}", message);
      } else {
        REXGPU_DEBUG("NRI: {}", message);
      }
      break;
  }
}

// The default of NRI ends the process on any failed call.
void NRI_CALL OnAbort(void* /*user*/) {
  REXGPU_ERROR("NRI reported a failed call");
}

struct AdapterIdentity {
  std::array<u8, 16> uuid{};
  std::array<u8, 8> luid{};
  bool has_luid = false;

  bool Matches(const nri::Uid_t& uid) const {
    if (uid.high == 0) {
      return has_luid && std::memcmp(&uid.low, luid.data(), luid.size()) == 0;
    }
    std::array<u8, 16> other{};
    std::memcpy(other.data(), &uid.low, sizeof(uid.low));
    std::memcpy(other.data() + sizeof(uid.low), &uid.high, sizeof(uid.high));
    return other == uuid;
  }
};

#if REX_PLATFORM_WIN32
std::optional<AdapterIdentity> GetD3D12Identity(u32 index) {
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
    return std::nullopt;
  }
  std::optional<AdapterIdentity> identity;
  IDXGIAdapter1* adapter = nullptr;
  if (factory->EnumAdapters1(index, &adapter) == S_OK) {
    DXGI_ADAPTER_DESC1 desc;
    if (SUCCEEDED(adapter->GetDesc1(&desc))) {
      identity.emplace();
      static_assert(sizeof(desc.AdapterLuid) == sizeof(identity->luid));
      std::memcpy(identity->luid.data(), &desc.AdapterLuid, sizeof(desc.AdapterLuid));
      identity->has_luid = true;
    }
    adapter->Release();
  }
  factory->Release();
  return identity;
}

bool SupportsAnisotropicPointMip(const nri::Device& device) {
  auto* const native = static_cast<ID3D12Device*>(g_nri.GetDeviceNativeObject(&device));
  D3D12_FEATURE_DATA_D3D12_OPTIONS19 options{};
  return native != nullptr &&
         SUCCEEDED(native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19, &options,
                                               sizeof(options))) &&
         options.AnisoFilterWithPointMipSupported != FALSE;
}

// True when Windows has the debug layers of its Graphics Tools feature.
bool HasDXGIDebugLayer() {
  IDXGIFactory2* factory = nullptr;
  if (FAILED(CreateDXGIFactory2(DXGI_CREATE_FACTORY_DEBUG, IID_PPV_ARGS(&factory)))) {
    return false;
  }
  factory->Release();
  return true;
}

// True when a small buffer needs less than the alignment of a heap slot.
bool SupportsTightAlignment(const nri::Device& device) {
  constexpr u64 kSmallSize = 256;
  const nri::BufferDesc desc{.size = kSmallSize,
                             .structureStride = {},
                             .usage = nri::BufferUsageBits::VERTEX,
                             .byteAddress = {},
                             .shared = {}};
  nri::MemoryDesc memory{};
  g_nri.GetBufferMemoryDesc2(device, desc, nri::MemoryLocation::HOST_UPLOAD, memory);
  return memory.alignment < D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
}
#endif

std::optional<AdapterIdentity> GetVulkanIdentity(const std::filesystem::path& loader_path,
                                                 u32 index) {
  platform::DynamicLibrary loader;
  if (!loader.Load(loader_path, platform::SymbolResolution::kImmediate)) {
    REXGPU_ERROR("Loading {} failed, {}", loader_path.string(), loader.GetLastError());
    return std::nullopt;
  }
  const auto get_proc = loader.GetSymbol<PFN_vkGetInstanceProcAddr>("vkGetInstanceProcAddr");
  if (get_proc == nullptr) {
    return std::nullopt;
  }
  const auto create_instance =
      reinterpret_cast<PFN_vkCreateInstance>(get_proc(VK_NULL_HANDLE, "vkCreateInstance"));
  VkApplicationInfo application{};
  application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  application.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo create{};
  create.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  create.pApplicationInfo = &application;
  VkInstance instance = VK_NULL_HANDLE;
  if (create_instance == nullptr || create_instance(&create, nullptr, &instance) != VK_SUCCESS) {
    return std::nullopt;
  }
  const auto destroy_instance =
      reinterpret_cast<PFN_vkDestroyInstance>(get_proc(instance, "vkDestroyInstance"));
  const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
      get_proc(instance, "vkEnumeratePhysicalDevices"));
  const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      get_proc(instance, "vkGetPhysicalDeviceProperties2"));
  std::optional<AdapterIdentity> identity;
  u32 count = 0;
  if (enumerate != nullptr && get_properties != nullptr &&
      enumerate(instance, &count, nullptr) == VK_SUCCESS && index < count) {
    std::vector<VkPhysicalDevice> devices(count);
    if (enumerate(instance, &count, devices.data()) >= VK_SUCCESS && index < count) {
      VkPhysicalDeviceIDProperties ids{};
      ids.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
      VkPhysicalDeviceProperties2 properties{};
      properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
      properties.pNext = &ids;
      get_properties(devices[index], &properties);
      identity.emplace();
      std::memcpy(identity->uuid.data(), ids.deviceUUID, identity->uuid.size());
      std::memcpy(identity->luid.data(), ids.deviceLUID, identity->luid.size());
      identity->has_luid = ids.deviceLUIDValid == VK_TRUE;
    }
  }
  if (destroy_instance != nullptr) {
    destroy_instance(instance, nullptr);
  }
  return identity;
}

template <typename T, typename Create>
NRIPtr<T> CreateObject(HostDevice& device, const char* type_name, std::string_view name,
                       Create&& create) {
  if (device.IsLost()) {
    return nullptr;
  }
  T* object = nullptr;
  const nri::Result result = create(object);
  if (result != nri::Result::SUCCESS) {
    if (!device.CheckDeviceLost(result, type_name)) {
      REXGPU_ERROR("Creating the {} '{}' failed with result {}", type_name, name,
                   static_cast<i32>(result));
    }
    return nullptr;
  }
  if (!name.empty()) {
    GetNRI().SetDebugName(object, std::string(name).c_str());
  }
  return NRIPtr<T>(object);
}

nri::SamplerDesc MakeClampSamplerDesc(nri::Filter filter, nri::Filter mip) {
  nri::SamplerDesc desc{};
  desc.filters = {.min = filter, .mag = filter, .mip = mip, .op = {}};
  desc.addressModes = {nri::AddressMode::CLAMP_TO_EDGE, nri::AddressMode::CLAMP_TO_EDGE,
                       nri::AddressMode::CLAMP_TO_EDGE};
  desc.mipMax = kMaxSamplerLod;
  return desc;
}

}  // namespace

NRIFunctions& GetNRI() {
  return g_nri;
}

Result<void> NRIFunctions::Load(const nri::Device& device) {
  if (nri::nriGetInterface(device, NRI_INTERFACE(nri::CoreInterface),
                           static_cast<nri::CoreInterface*>(this)) != nri::Result::SUCCESS ||
      nri::nriGetInterface(device, NRI_INTERFACE(nri::HelperInterface),
                           static_cast<nri::HelperInterface*>(this)) != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "the device lacks an NRI interface");
  }
  const nri::Result swap_chain = nri::nriGetInterface(
      device, NRI_INTERFACE(nri::SwapChainInterface), static_cast<nri::SwapChainInterface*>(this));
  if (swap_chain != nri::Result::SUCCESS && swap_chain != nri::Result::UNSUPPORTED) {
    return Err(ErrorCategory::kRuntime, "loading the swap chain functions failed");
  }
  return Ok();
}

void NRIFunctions::WriteDescriptors(nri::DescriptorSet* set, u32 first,
                                    std::span<const nri::Descriptor* const> views,
                                    u32 range) const {
  const nri::UpdateDescriptorRangeDesc update{.descriptorSet = set,
                                              .rangeIndex = range,
                                              .baseDescriptor = first,
                                              .descriptors = views.data(),
                                              .descriptorNum = static_cast<u32>(views.size())};
  UpdateDescriptorRanges(&update, 1);
}

void NRIDeleter::operator()(nri::Device* object) const {
  nri::nriDestroyDevice(object);
}
void NRIDeleter::operator()(nri::Buffer* object) const {
  GetNRI().DestroyBuffer(object);
}
void NRIDeleter::operator()(nri::CommandAllocator* object) const {
  GetNRI().DestroyCommandAllocator(object);
}
void NRIDeleter::operator()(nri::CommandBuffer* object) const {
  GetNRI().DestroyCommandBuffer(object);
}
void NRIDeleter::operator()(nri::Descriptor* object) const {
  GetNRI().DestroyDescriptor(object);
}
void NRIDeleter::operator()(nri::DescriptorPool* object) const {
  GetNRI().DestroyDescriptorPool(object);
}
void NRIDeleter::operator()(nri::Fence* object) const {
  GetNRI().DestroyFence(object);
}
void NRIDeleter::operator()(nri::Pipeline* object) const {
  GetNRI().DestroyPipeline(object);
}
void NRIDeleter::operator()(nri::PipelineCache* object) const {
  GetNRI().DestroyPipelineCache(object);
}
void NRIDeleter::operator()(nri::PipelineLayout* object) const {
  GetNRI().DestroyPipelineLayout(object);
}
void NRIDeleter::operator()(nri::QueryPool* object) const {
  GetNRI().DestroyQueryPool(object);
}
void NRIDeleter::operator()(nri::SwapChain* object) const {
  GetNRI().DestroySwapChain(object);
}
void NRIDeleter::operator()(nri::Texture* object) const {
  GetNRI().DestroyTexture(object);
}

HostDevice::~HostDevice() {
  Destroy();
}

Result<u32> HostDevice::FindAdapter(HostAPI api, i32 adapter,
                                    std::span<const nri::AdapterDesc> adapters) {
  const auto hardware = [](const nri::AdapterDesc& desc) {
    return desc.architecture != nri::Architecture::SOFTWARE;
  };
  if (adapter < 0) {
    const bool software = adapter == -2;
    for (u32 i = 0; i < adapters.size(); ++i) {
      if (hardware(adapters[i]) != software) {
        return i;
      }
    }
    if (api == HostAPI::kVulkan && !adapters.empty()) {
      return 0;
    }
    return Err<u32>(ErrorCategory::kRuntime,
                    std::format("no {} graphics adapter supports {}",
                                software ? "software" : "hardware", APIName(api)));
  }
  const u32 index = static_cast<u32>(adapter);
  if (api == HostAPI::kMetal && index < adapters.size()) {
    return index;
  }
  std::optional<AdapterIdentity> identity;
#if REX_PLATFORM_WIN32
  if (api == HostAPI::kD3D12) {
    identity = GetD3D12Identity(index);
  }
#endif
  if (api == HostAPI::kVulkan) {
    identity = GetVulkanIdentity(vulkan_loader_path_, index);
  }
  if (identity) {
    for (u32 i = 0; i < adapters.size(); ++i) {
      if (identity->Matches(adapters[i].uid)) {
        return i;
      }
    }
  }
  return Err<u32>(ErrorCategory::kConfig,
                  std::format("gpu.{}.{} {} matches no graphics adapter. Set it to -1 to select "
                              "one automatically",
                              api == HostAPI::kD3D12 ? "d3d12" : "vulkan",
                              api == HostAPI::kD3D12 ? "adapter" : "device", adapter));
}

Result<void> HostDevice::Create(HostAPI api, i32 adapter, bool validation,
                                [[maybe_unused]] const NativeWindow* window) {
  api_ = api;
  lost_.store(false, std::memory_order_release);
#if REX_PLATFORM_MAC
  if (IsVulkan()) {
    REX_TRY_VOID(LoadVulkanLoader());
  }
#endif
  Result<void> result = CreateDevice(adapter, validation);
  if (result) {
    result = CheckVulkanVersion();
  }
  if (result) {
    result = CreateLayout();
  }
  if (result) {
    result = CreateDescriptorPool();
  }
  if (result) {
    result = CreateNullDescriptors();
  }
  if (result) {
    result = TransitionNullTextures();
  }
  if (!result) {
    Destroy();
  }
  return result;
}

#if REX_PLATFORM_MAC
Result<void> HostDevice::LoadVulkanLoader() {
  const vulkan::MacOSVulkanRuntimePaths paths = vulkan::DetectMacOSVulkanRuntimePaths();
  vulkan::ConfigureMacOSVulkanEnvironment(paths);
  vulkan::ConfigureMoltenVKSubmission();
  REX_TRY(vulkan_loader_path_, vulkan::LoadMacOSVulkanLoader(paths, vulkan_loader_));
  REXGPU_INFO("Loaded Vulkan runtime from {}", vulkan_loader_path_.string());
  return Ok();
}
#endif

Result<void> HostDevice::CreateDevice(i32 adapter, bool validation) {
  const nri::GraphicsAPI graphics = IsMetal()    ? nri::GraphicsAPI::METAL
                                    : IsVulkan() ? nri::GraphicsAPI::VK
                                                 : nri::GraphicsAPI::D3D12;
  u32 count = 0;
  if (nri::nriEnumerateAdapters(nullptr, count, graphics) != nri::Result::SUCCESS || count == 0) {
#if REX_PLATFORM_MAC
    if (IsVulkan()) {
      return Err(ErrorCategory::kRuntime,
                 std::format("no graphics adapter supports Vulkan. NRI opens {} by name, so the "
                             "runtime at {} must be in vulkan/lib beside rexgpu-xd3d or on the "
                             "library search path of macOS",
                             kVulkanLoader, vulkan_loader_path_.string()));
    }
#endif
    return Err(ErrorCategory::kRuntime,
               std::format("no graphics adapter supports {}", APIName(api_)));
  }
  std::vector<nri::AdapterDesc> adapters(count);
  if (nri::nriEnumerateAdapters(adapters.data(), count, graphics) != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "listing the graphics adapters failed");
  }
  adapters.resize(count);
  REX_TRY(const u32 index, FindAdapter(api_, adapter, adapters));
  const nri::AdapterDesc& chosen = adapters[index];

  const nri::QueueFamilyDesc queue_family{
      .queuePriorities = {}, .queueNum = 1, .queueType = nri::QueueType::GRAPHICS};
  nri::DeviceCreationDesc desc{};
  desc.graphicsAPI = graphics;
  desc.deviceLostInfoLevel =
      IsVulkan() ? nri::DeviceLostInfoLevel::BASIC : nri::DeviceLostInfoLevel::NONE;
  if (validation) {
    desc.deviceLostInfoLevel = nri::DeviceLostInfoLevel::VERBOSE;
  }
  desc.adapterDesc = &chosen;
  desc.callbackInterface.MessageCallback = OnMessage;
  desc.callbackInterface.AbortExecution = OnAbort;
  desc.queueFamilies = &queue_family;
  desc.queueFamilyNum = 1;
  desc.enableNRIValidation = validation;
  desc.enableGraphicsAPIValidation = validation;
#if REX_PLATFORM_WIN32
  if (validation && !IsVulkan() && !HasDXGIDebugLayer()) {
    REXGPU_WARN(
        "The Direct3D 12 debug layer stays off. Install the Graphics Tools feature of "
        "Windows to use it");
    desc.enableGraphicsAPIValidation = false;
  }
#endif
  desc.disableD3D12BreakOnError = true;

  nri::Device* device = nullptr;
  if (const nri::Result result = nri::nriCreateDevice(desc, device);
      result != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime,
               std::format("creating the {} device on {} failed with result {}",
                           IsVulkan() ? "Vulkan 1.3" : APIName(api_), chosen.name,
                           static_cast<i32>(result)));
  }
  device_.reset(device);
  REX_TRY_VOID(g_nri.Load(*device));
  if (g_nri.GetQueue(*device, nri::QueueType::GRAPHICS, 0, queue_) != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "the device has no graphics queue");
  }

  const nri::DeviceDesc& info = g_nri.GetDeviceDesc(*device);
  geometry_shader_ = info.features.geometryShader;
  max_texture_size_ = info.dimensions.texture2DMaxDim;
  max_anisotropy_ = static_cast<u32>(std::clamp(info.other.samplerAnisotropyMax, 1.0f, 16.0f));
  anisotropic_point_mip_ = !IsD3D12();
  sampler_slot_count_ = kSamplerSlots;
  if (IsMetal()) {
    sampler_slot_count_ = std::min(kSamplerSlots, info.descriptorSet.samplerMaxNum);
  }
#if REX_PLATFORM_WIN32
  if (!IsVulkan()) {
    anisotropic_point_mip_ = SupportsAnisotropicPointMip(*device);
    shared_buffer_size_ =
        SupportsTightAlignment(*device) ? 0 : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  }
#endif
  comparison_sampler_ = IsD3D12() || (IsVulkan() && info.pipelineLayout.descriptorSetMaxNum >=
                                                        kComparisonDescriptorSets);
  supported_sample_counts_ = 0xF;
  for (const nri::Format format :
       {nri::Format::RGBA8_UNORM, nri::Format::RGBA16_SFLOAT, nri::Format::D32_SFLOAT_S8_UINT}) {
    const nri::FormatSupportBits support = g_nri.GetFormatSupport(*device, format);
    u32 mask = 1;
    if (support & nri::FormatSupportBits::MULTISAMPLE_2X) {
      mask |= 2;
    }
    if (support & nri::FormatSupportBits::MULTISAMPLE_4X) {
      mask |= 4;
    }
    if (support & nri::FormatSupportBits::MULTISAMPLE_8X) {
      mask |= 8;
    }
    supported_sample_counts_ &= mask;
  }
  REXGPU_INFO("XD3D renderer uses {} on {}", APIName(api_), chosen.name);
  return Ok();
}

Result<void> HostDevice::CheckVulkanVersion() const {
  if (!IsVulkan()) {
    return Ok();
  }
  nri::WrapperVKInterface wrapper{};
  if (nri::nriGetInterface(*device_, NRI_INTERFACE(nri::WrapperVKInterface), &wrapper) !=
      nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "the Vulkan device has no NRI wrapper interface");
  }
  const auto get_proc =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(wrapper.GetInstanceProcAddrVK(*device_));
  const auto instance = static_cast<VkInstance>(wrapper.GetInstanceVK(*device_));
  const auto physical = static_cast<VkPhysicalDevice>(wrapper.GetPhysicalDeviceVK(*device_));
  const auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
      get_proc(instance, "vkGetPhysicalDeviceProperties"));
  if (get_properties == nullptr) {
    return Err(ErrorCategory::kRuntime, "the Vulkan version of the device cannot be read");
  }
  VkPhysicalDeviceProperties properties{};
  get_properties(physical, &properties);
  if (properties.apiVersion < VK_API_VERSION_1_3) {
    return Err(ErrorCategory::kRuntime,
               std::format("the XD3D renderer requires Vulkan 1.3, the device {} has {}.{}",
                           properties.deviceName, VK_API_VERSION_MAJOR(properties.apiVersion),
                           VK_API_VERSION_MINOR(properties.apiVersion)));
  }
  return Ok();
}

Result<void> HostDevice::CreateLayout() {
  if (IsMetal()) {
    return CreateMetalLayout();
  }
  const bool vulkan = IsVulkan();
  const nri::DescriptorRangeDesc textures{.baseRegisterIndex = 0,
                                          .descriptorNum = kTextureSlots,
                                          .descriptorType = nri::DescriptorType::TEXTURE,
                                          .shaderStages = kDrawStages,
                                          .flags = kBindlessRange};
  std::array<nri::DescriptorRangeDesc, 2> texture_ranges{textures, textures};
  texture_ranges[1].baseRegisterIndex = 1;
  const nri::DescriptorRangeDesc samplers{.baseRegisterIndex = 0,
                                          .descriptorNum = kSamplerSlots,
                                          .descriptorType = nri::DescriptorType::SAMPLER,
                                          .shaderStages = kDrawStages,
                                          .flags = kBindlessRange};
  const nri::DescriptorRangeDesc vertex_buffers{
      .baseRegisterIndex = 0,
      .descriptorNum = kVertexBufferSlots,
      .descriptorType = nri::DescriptorType::STRUCTURED_BUFFER,
      .shaderStages = kDrawStages,
      .flags = kBindlessRange};

  std::vector<nri::DescriptorSetDesc> sets;
  sets.reserve(kTextureSetCount + 3);
  for (u32 i = 0; i < kTextureSetCount; ++i) {
    sets.push_back(
        {.registerSpace = i, .ranges = texture_ranges.data(), .rangeNum = vulkan ? 2u : 1u});
  }
  sets.push_back({.registerSpace = kSamplerSetIndex, .ranges = &samplers, .rangeNum = 1});
  if (!vulkan) {
    sets.push_back(
        {.registerSpace = kArrayTextureSetIndex, .ranges = texture_ranges.data(), .rangeNum = 1});
    sets.push_back({.registerSpace = kVertexBufferSpace, .ranges = &vertex_buffers, .rangeNum = 1});
  }

  const nri::RootConstantDesc constants{
      .registerIndex = vulkan ? 0u : kHostConstantsRegisterD3D12,
      .size = (vulkan ? kHostConstantsOffsetVulkan : 0u) + kHostConstantBytes,
      .shaderStages = kDrawStages};
  std::array<nri::RootDescriptorDesc, kConstantRootCount> descriptors{};
  for (u32 i = 0; i < descriptors.size(); ++i) {
    descriptors[i] = {.registerIndex = i,
                      .descriptorType = nri::DescriptorType::CONSTANT_BUFFER,
                      .shaderStages = kDrawStages};
  }
  nri::RootSamplerDesc comparison{};
  comparison.desc = MakeClampSamplerDesc(nri::Filter::LINEAR, nri::Filter::LINEAR);
  comparison.desc.compareOp = nri::CompareOp::LESS;
  comparison.shaderStages = nri::StageBits::FRAGMENT_SHADER;

  nri::PipelineLayoutDesc desc{};
  desc.rootRegisterSpace = vulkan ? kRootSpaceVulkan : kRootSpaceD3D12;
  desc.rootConstants = &constants;
  desc.rootConstantNum = 1;
  desc.rootDescriptors = descriptors.data();
  desc.rootDescriptorNum = vulkan ? 0u : static_cast<u32>(descriptors.size());
  desc.rootSamplers = &comparison;
  desc.rootSamplerNum = comparison_sampler_ ? 1u : 0u;
  desc.descriptorSets = sets.data();
  desc.descriptorSetNum = static_cast<u32>(sets.size());
  desc.shaderStages = kDrawStages;
  nri::PipelineLayout* layout = nullptr;
  if (const nri::Result result = g_nri.CreatePipelineLayout(*device_, desc, layout);
      result != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime,
               std::format("creating the pipeline layout failed with result {}",
                           static_cast<i32>(result)));
  }
  layout_.reset(layout);
  return Ok();
}

Result<void> HostDevice::CreateMetalLayout() {
  constexpr nri::StageBits kStages =
      nri::StageBits::VERTEX_SHADER | nri::StageBits::FRAGMENT_SHADER;
  const nri::DescriptorRangeDesc textures{.baseRegisterIndex = 0,
                                          .descriptorNum = kTextureSlots,
                                          .descriptorType = nri::DescriptorType::TEXTURE,
                                          .shaderStages = kStages,
                                          .flags = kBindlessRange};
  const nri::DescriptorRangeDesc samplers{.baseRegisterIndex = 0,
                                          .descriptorNum = sampler_slot_count_,
                                          .descriptorType = nri::DescriptorType::SAMPLER,
                                          .shaderStages = kStages,
                                          .flags = kBindlessRange};
  // The tables of the root block in the order of the shaders: 2D, 3D, cube, 2D array, samplers.
  std::array<nri::DescriptorSetDesc, kSamplerSetIndexMetal + 1> sets{};
  for (u32 i = 0; i < kTextureSetCountMetal; ++i) {
    sets[i] = {.registerSpace = i, .ranges = &textures, .rangeNum = 1};
  }
  sets[kSamplerSetIndexMetal] = {
      .registerSpace = kSamplerSetIndexMetal, .ranges = &samplers, .rangeNum = 1};
  const nri::RootConstantDesc constants{.registerIndex = 0,
                                        .size = kHostConstantsOffsetVulkan + kHostConstantBytes,
                                        .shaderStages = kStages};
  nri::PipelineLayoutDesc desc{};
  desc.rootConstants = &constants;
  desc.rootConstantNum = 1;
  desc.descriptorSets = sets.data();
  desc.descriptorSetNum = static_cast<u32>(sets.size());
  desc.shaderStages = kStages;
  nri::PipelineLayout* layout = nullptr;
  if (const nri::Result result = g_nri.CreatePipelineLayout(*device_, desc, layout);
      result != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime,
               std::format("creating the pipeline layout failed with result {}",
                           static_cast<i32>(result)));
  }
  layout_.reset(layout);
  return Ok();
}

Result<void> HostDevice::CreateDescriptorPool() {
  const bool vulkan = IsVulkan();
  nri::DescriptorPoolDesc pool_desc{};
  pool_desc.descriptorSetMaxNum = IsD3D12() ? 3u : 2u;
  pool_desc.samplerMaxNum = sampler_slot_count_;
  pool_desc.textureMaxNum = kTextureSlots * (vulkan ? 2u : 1u);
  pool_desc.structuredBufferMaxNum = IsD3D12() ? kVertexBufferSlots : 0u;
  pool_desc.flags = nri::DescriptorPoolBits::ALLOW_UPDATE_AFTER_SET;
  pool_ = CreateObject<nri::DescriptorPool>(
      *this, "descriptor pool", "bindless", [&](nri::DescriptorPool*& pool) {
        return g_nri.CreateDescriptorPool(*device_, pool_desc, pool);
      });
  if (pool_ == nullptr) {
    return Err(ErrorCategory::kRuntime, "creating the descriptor pool failed");
  }
  const auto allocate = [&](u32 index, nri::DescriptorSet*& set) {
    return g_nri.AllocateDescriptorSets(*pool_, *layout_, index, &set, 1, 0) ==
           nri::Result::SUCCESS;
  };
  if (!allocate(0, texture_set_) ||
      !allocate(IsMetal() ? kSamplerSetIndexMetal : kSamplerSetIndex, sampler_set_) ||
      (IsD3D12() && !allocate(kVertexBufferSetIndex, vertex_buffer_set_))) {
    return Err(ErrorCategory::kRuntime, "allocating the descriptor sets failed");
  }
  texture_slots_.assign(kTextureSlots, false);
  std::fill_n(texture_slots_.begin(), kNullTextureSlots, true);
  sampler_slots_.assign(sampler_slot_count_, false);
  std::fill_n(sampler_slots_.begin(), kFixedSamplerCount, true);
  vertex_buffer_slots_.assign(kVertexBufferSlots, false);
  vertex_buffer_slots_[0] = true;

  constexpr std::array<nri::Filter, kFixedSamplerCount> kFilters{nri::Filter::LINEAR,
                                                                 nri::Filter::NEAREST};
  for (u32 slot = 0; slot < kFixedSamplerCount; ++slot) {
    fixed_samplers_[slot] = CreateSampler(MakeClampSamplerDesc(kFilters[slot], kFilters[slot]));
    if (fixed_samplers_[slot] == nullptr) {
      return Err(ErrorCategory::kRuntime, "creating a sampler failed");
    }
    const nri::Descriptor* const sampler = fixed_samplers_[slot].get();
    g_nri.WriteDescriptors(sampler_set_, slot, {&sampler, 1});
  }
  return Ok();
}

Result<void> HostDevice::CreateNullDescriptors() {
  std::array<const nri::Descriptor*, kNullTextureSlots> views{};
  for (u32 i = 0; i < kNullTextureSlots; ++i) {
    nri::TextureDesc desc{};
    desc.type = kNullTextures[i].type;
    desc.usage = nri::TextureUsageBits::SHADER_RESOURCE;
    desc.format = nri::Format::R8_UNORM;
    desc.width = 1;
    desc.height = 1;
    desc.depth = 1;
    desc.mipNum = 1;
    desc.layerNum = kNullTextures[i].layers;
    desc.sampleNum = 1;
    null_textures_[i] = CreateTexture(desc, "null texture");
    if (null_textures_[i] == nullptr) {
      return Err(ErrorCategory::kRuntime, "creating a null texture failed");
    }
    nri::TextureViewDesc view{};
    view.texture = null_textures_[i].get();
    view.type = kNullTextures[i].view;
    view.format = desc.format;
    view.mipNum = nri::REMAINING;
    view.layerNum = nri::REMAINING;
    view.sliceNum = nri::REMAINING;
    view.components = {nri::ComponentSwizzle::ZERO, nri::ComponentSwizzle::ZERO,
                       nri::ComponentSwizzle::ZERO, nri::ComponentSwizzle::ZERO};
    null_views_[i] = CreateTextureView(view, "null texture");
    if (null_views_[i] == nullptr) {
      return Err(ErrorCategory::kRuntime, "creating a null texture view failed");
    }
    views[i] = null_views_[i].get();
  }
  g_nri.WriteDescriptors(texture_set_, 0, views);
  if (IsVulkan()) {
    g_nri.WriteDescriptors(texture_set_, kNullArraySlot, {&views[kNullArraySlot], 1},
                           kArrayTextureRangeVulkan);
  }
  return Ok();
}

Result<void> HostDevice::TransitionNullTextures() {
  nri::CommandAllocator* allocator_object = nullptr;
  if (g_nri.CreateCommandAllocator(*queue_, allocator_object) != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "creating a command allocator failed");
  }
  const NRIPtr<nri::CommandAllocator> allocator(allocator_object);
  nri::CommandBuffer* buffer_object = nullptr;
  if (g_nri.CreateCommandBuffer(*allocator, buffer_object) != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "creating a command buffer failed");
  }
  const NRIPtr<nri::CommandBuffer> buffer(buffer_object);
  if (g_nri.BeginCommandBuffer(*buffer, pool_.get()) != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "beginning a command buffer failed");
  }
  std::array<nri::TextureBarrierDesc, kNullTextureSlots> barriers{};
  for (u32 i = 0; i < kNullTextureSlots; ++i) {
    barriers[i] = MakeTextureBarrier(null_textures_[i].get(), kStateUndefined, kStateShaderRead);
  }
  nri::BarrierDesc barrier{};
  barrier.textures = barriers.data();
  barrier.textureNum = static_cast<u32>(barriers.size());
  g_nri.CmdBarrier(*buffer, barrier);
  if (g_nri.EndCommandBuffer(*buffer) != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "ending a command buffer failed");
  }
  const nri::CommandBuffer* const submitted = buffer.get();
  nri::QueueSubmitDesc submit{};
  submit.commandBuffers = &submitted;
  submit.commandBufferNum = 1;
  if (g_nri.QueueSubmit(*queue_, submit) != nri::Result::SUCCESS ||
      g_nri.QueueWaitIdle(queue_) != nri::Result::SUCCESS) {
    return Err(ErrorCategory::kRuntime, "the first submit of the device failed");
  }
  return Ok();
}

void HostDevice::Destroy() {
  if (device_ == nullptr) {
    return;
  }
  if (IsLost()) {
    // A wait on a lost device can block for ever.
    for (auto& sampler : fixed_samplers_) {
      Abandon(sampler);
    }
    for (auto& view : null_views_) {
      Abandon(view);
    }
    for (auto& texture : null_textures_) {
      Abandon(texture);
    }
    Abandon(pool_);
    Abandon(layout_);
    Abandon(device_);
  } else {
    if (queue_ != nullptr) {
      g_nri.QueueWaitIdle(queue_);
    }
    fixed_samplers_ = {};
    null_views_ = {};
    null_textures_ = {};
    pool_.reset();
    layout_.reset();
    device_.reset();
  }
  queue_ = nullptr;
  texture_set_ = nullptr;
  sampler_set_ = nullptr;
  vertex_buffer_set_ = nullptr;
}

NRIPtr<nri::Buffer> HostDevice::CreateBuffer(const nri::BufferDesc& desc,
                                             nri::MemoryLocation location, const char* name) {
  return CreateObject<nri::Buffer>(*this, "buffer", name, [&](nri::Buffer*& buffer) {
    return g_nri.CreatePlacedBuffer(*device_, nullptr, static_cast<u64>(location), desc, buffer);
  });
}

NRIPtr<nri::Texture> HostDevice::CreateTexture(const nri::TextureDesc& desc,
                                               std::string_view name) {
  nri::TextureDesc cleared = desc;
  const bool depth = (desc.usage & nri::TextureUsageBits::DEPTH_STENCIL_ATTACHMENT) != 0;
  const bool color = (desc.usage & nri::TextureUsageBits::COLOR_ATTACHMENT) != 0;
  if (depth) {
    cleared.optimizedClearValue.depthStencil = {1.0f, 0};
  }
  return CreateObject<nri::Texture>(*this, "texture", name, [&](nri::Texture*& texture) {
    // A suballocated attachment needs a discard or a clear before its first use.
    const bool committed = !IsVulkan() && (depth || color) &&
                           (desc.mipNum > 1 || desc.layerNum > 1) &&
                           !g_nri.GetDeviceDesc(*device_).features.enhancedBarriers;
    if (committed) {
      return g_nri.CreateCommittedTexture(*device_, nri::MemoryLocation::DEVICE, 0.0f, cleared,
                                          texture);
    }
    return g_nri.CreatePlacedTexture(
        *device_, nullptr, static_cast<u64>(nri::MemoryLocation::DEVICE), cleared, texture);
  });
}

NRIPtr<nri::Descriptor> HostDevice::CreateTextureView(const nri::TextureViewDesc& desc,
                                                      const char* name) {
  return CreateObject<nri::Descriptor>(*this, "texture view", name, [&](nri::Descriptor*& view) {
    return g_nri.CreateTextureView(desc, view);
  });
}

NRIPtr<nri::Descriptor> HostDevice::CreateBufferView(const nri::BufferViewDesc& desc,
                                                     const char* name) {
  return CreateObject<nri::Descriptor>(*this, "buffer view", name, [&](nri::Descriptor*& view) {
    return g_nri.CreateBufferView(desc, view);
  });
}

NRIPtr<nri::Descriptor> HostDevice::CreateSampler(const nri::SamplerDesc& desc) {
  return CreateObject<nri::Descriptor>(*this, "sampler", "", [&](nri::Descriptor*& sampler) {
    return g_nri.CreateSampler(*device_, desc, sampler);
  });
}

NRIPtr<nri::Fence> HostDevice::CreateFence(u64 initial, const char* name) {
  return CreateObject<nri::Fence>(*this, "fence", name, [&](nri::Fence*& fence) {
    return g_nri.CreateFence(*device_, {.initialValue = initial, .shared = {}}, fence);
  });
}

NRIPtr<nri::Pipeline> HostDevice::CreatePipeline(const nri::GraphicsPipelineDesc& desc,
                                                 std::string_view name) {
  return CreateObject<nri::Pipeline>(*this, "pipeline", name, [&](nri::Pipeline*& pipeline) {
    return g_nri.CreateGraphicsPipeline(*device_, desc, pipeline);
  });
}

NRIPtr<nri::QueryPool> HostDevice::CreateQueryPool(const nri::QueryPoolDesc& desc,
                                                   const char* name) {
  return CreateObject<nri::QueryPool>(*this, "query pool", name, [&](nri::QueryPool*& pool) {
    return g_nri.CreateQueryPool(*device_, desc, pool);
  });
}

void HostDevice::BindPipelineLayout(CommandList& list) const {
  list.SetPipelineLayout(*layout_);
  if (IsMetal()) {
    for (u32 i = 0; i < kTextureSetCountMetal; ++i) {
      list.SetDescriptorSet(i, texture_set_);
    }
    list.SetDescriptorSet(kSamplerSetIndexMetal, sampler_set_);
    return;
  }
  for (u32 i = 0; i < kTextureSetCount; ++i) {
    list.SetDescriptorSet(i, texture_set_);
  }
  list.SetDescriptorSet(kSamplerSetIndex, sampler_set_);
  if (!IsVulkan()) {
    list.SetDescriptorSet(kArrayTextureSetIndex, texture_set_);
    list.SetDescriptorSet(kVertexBufferSetIndex, vertex_buffer_set_);
  }
}

u32 HostDevice::AllocateTextureSlot(const nri::Descriptor& view, bool array) {
  std::lock_guard lock(slot_mutex_);
  const auto free = std::ranges::find(texture_slots_, false);
  if (free == texture_slots_.end()) {
    return 0;
  }
  *free = true;
  const u32 slot = static_cast<u32>(free - texture_slots_.begin());
  const nri::Descriptor* const descriptor = &view;
  g_nri.WriteDescriptors(texture_set_, slot, {&descriptor, 1},
                         IsVulkan() && array ? kArrayTextureRangeVulkan : 0);
  return slot;
}

void HostDevice::FreeTextureSlot(u32 slot) {
  std::lock_guard lock(slot_mutex_);
  if (slot >= kNullTextureSlots && slot < texture_slots_.size()) {
    texture_slots_[slot] = false;
  }
}

u32 HostDevice::AllocateSamplerSlot(const nri::Descriptor& sampler) {
  std::lock_guard lock(slot_mutex_);
  const auto free = std::ranges::find(sampler_slots_, false);
  if (free == sampler_slots_.end()) {
    return 0;
  }
  *free = true;
  const u32 slot = static_cast<u32>(free - sampler_slots_.begin());
  const nri::Descriptor* const descriptor = &sampler;
  g_nri.WriteDescriptors(sampler_set_, slot, {&descriptor, 1});
  return slot;
}

u32 HostDevice::AllocateVertexBufferSlot(const nri::Descriptor& view) {
  std::lock_guard lock(slot_mutex_);
  const auto free = std::ranges::find(vertex_buffer_slots_, false);
  if (vertex_buffer_set_ == nullptr || free == vertex_buffer_slots_.end()) {
    return 0;
  }
  *free = true;
  const u32 slot = static_cast<u32>(free - vertex_buffer_slots_.begin());
  const nri::Descriptor* const descriptor = &view;
  g_nri.WriteDescriptors(vertex_buffer_set_, slot, {&descriptor, 1});
  return slot;
}

void HostDevice::FreeVertexBufferSlot(u32 slot) {
  std::lock_guard lock(slot_mutex_);
  if (slot != 0 && slot < vertex_buffer_slots_.size()) {
    vertex_buffer_slots_[slot] = false;
  }
}

bool HostDevice::CheckDeviceLost(nri::Result result, const char* context) {
  if (result != nri::Result::DEVICE_LOST) {
    return false;
  }
  if (!lost_.exchange(true, std::memory_order_acq_rel)) {
    REXGPU_ERROR("The graphics device was lost ({}). Rendering stops", context);
    nri::DeviceLostDump dump{};
    const nri::Result report = nri::nriReportDeviceLostInfo(*device_, dump);
    if (report != nri::Result::SUCCESS) {
      REXGPU_WARN("The graphics driver gave no details about the lost device");
    }
  }
  return true;
}

}  // namespace rex::gpu::xd3d
