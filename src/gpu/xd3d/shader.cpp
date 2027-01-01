/**
 * @file        gpu/xd3d/shader.cpp
 * @brief       Shaders and vertex declarations
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <unordered_set>

#include <rex/hash.h>
#include <rex/kernel/guest_memory.h>
#include <rex/kernel/memory_view.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/string/text.h>
#include <rex/xenos/format.h>

#include "gpu/xd3d/device_state.h"
#include "xenos/shader/shader_container.h"
#include "xenos/shader/vertex_fetch_code.h"

namespace rex::gpu::xd3d {

struct ShaderManagerData {
  // Guards all below. The pipeline workers read them.
  std::shared_mutex mutex;
  const xenos::ShaderCache* cache = nullptr;
  xenos::ShaderObjects objects;
  std::unordered_map<u64, ShaderBytecode> replaced_shaders;
  std::unordered_map<u64, ShaderBytecode> project_shaders;
  std::unordered_map<u64, std::shared_ptr<const VertexDeclarationResource>> declarations;
  std::unordered_set<u64> missing_shaders;
  // The bool and loop literals of each shader that has some. Guarded by the renderer mutex.
  std::unordered_map<u64, std::vector<ShaderResource::Literal>> literals;
};

void DataDeleter::operator()(ShaderManagerData* data) const {
  delete data;
}

DataPtr<ShaderManagerData> CreateShaderManagerData() {
  return DataPtr<ShaderManagerData>(new ShaderManagerData());
}

namespace {

constexpr u32 kResourceTypeMask = 0xF;
constexpr u32 kTypeVertexDeclaration = 5;
constexpr u32 kTypeVertexShader = 6;
constexpr u32 kTypePixelShader = 7;
constexpr u32 kMaxElements = 64;
constexpr u32 kMaxShaderBytes = 16 * 1024 * 1024;
constexpr u8 kAbsentStream = 15;
constexpr u32 kXD3DConstantRegisterSpace = 10;
// The bytes of a shader of the title in front of the virtual part of its container.
constexpr u32 kVertexShaderHeaderBytes = 872;
constexpr u32 kPixelShaderHeaderBytes = 40;
constexpr u32 kFirstLiteralOffset = offsetof(kernel::xd3d::DeviceConstants, vertex_bools);
constexpr u32 kLiteralWords =
    (sizeof(kernel::xd3d::DeviceConstants) - kFirstLiteralOffset) / sizeof(u32);

constexpr std::array<const char*, 14> kSemantics = {
    "POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
    "BINORMAL", "TESSFACTOR",  "POSITIONT",    "COLOR",  "FOG",   "DEPTH",    "SAMPLE"};

nri::Format GetElementFormat(u32 type) {
  const auto format = static_cast<xenos::VertexFormat>(type & 0x3F);
  const u32 words =
      static_cast<u32>(std::popcount(xenos::GetVertexFormatRequiredWords(format, 0b1111)));
  switch (words) {
    case 1:
      return nri::Format::R32_UINT;
    case 2:
      return nri::Format::RG32_UINT;
    case 3:
      return nri::Format::RGB32_UINT;
    case 4:
      return nri::Format::RGBA32_UINT;
    default:
      return nri::Format::UNKNOWN;
  }
}

// Returns the type word with the components in the order of the uploaded words. The upload swaps by
// 32 bits, which exchanges the two halves of a word that is declared as 8 in 16.
u32 GetUploadedElementType(u32 type) {
  constexpr u32 kEndianShift = 6;
  constexpr u32 kFirstSelectorShift = 10;
  constexpr u32 kSelectorBits = 3;
  const auto endian = static_cast<xenos::Endian>((type >> kEndianShift) & 3);
  if (endian == xenos::Endian::k8in32) {
    return type;
  }
  u32 half = 0;  // the components in a half of a word
  switch (static_cast<xenos::VertexFormat>(type & 0x3F)) {
    case xenos::VertexFormat::k_8_8_8_8:
      half = 2;
      break;
    case xenos::VertexFormat::k_16_16:
    case xenos::VertexFormat::k_16_16_16_16:
    case xenos::VertexFormat::k_16_16_FLOAT:
    case xenos::VertexFormat::k_16_16_16_16_FLOAT:
      half = 1;
      break;
    default:
      break;
  }
  if (endian != xenos::Endian::k8in16 || half == 0) {
    REXGPU_WARN_FIRST(8, "The byte order of vertex element type {:08X} is read as 8 in 32", type);
    return type;
  }
  for (u32 i = 0; i < 4; ++i) {
    const u32 shift = kFirstSelectorShift + i * kSelectorBits;
    if (((type >> shift) & 7) < 4) {
      type ^= half << shift;
    }
  }
  return type;
}

void BuildAttributes(const xenos::ShaderLayout& layout, VertexDeclarationResource& declaration) {
  declaration.attributes.clear();
  declaration.stream_mask = 0;
  for (const xenos::ShaderVertexInput& input : layout.inputs) {
    if (input.location >= kVertexInputCount || input.usage >= kSemantics.size()) {
      continue;
    }
    const VertexInputLocation& source = declaration.sources[input.location];
    nri::VertexAttributeDesc attribute{};
    attribute.d3d = {.semanticName = kSemantics[input.usage], .semanticIndex = input.usage_index};
    attribute.vk = {.location = input.location};
    attribute.format = nri::Format::R32_UINT;
    attribute.streamIndex = kAbsentStream;
    if (source.declared) {
      attribute.offset = source.offset;
      attribute.format = GetElementFormat(declaration.types[input.location]);
      attribute.streamIndex = source.stream;
    }
    declaration.attributes.push_back(attribute);
    if (attribute.streamIndex < kernel::xd3d::kStreamCount) {
      declaration.stream_mask |= 1u << attribute.streamIndex;
    }
  }
}

}  // namespace

ShaderManager::Impl::Impl(ShaderManager& owner)
    : owner(owner), shaders(CreateShaderManagerData()), pipelines(CreatePipelineData()) {}

const xenos::ShaderLayout& ShaderManager::Impl::GetLayout() const {
  static constexpr xenos::ShaderLayout kEmpty{};
  return shaders != nullptr && shaders->cache != nullptr ? shaders->cache->GetLayout() : kEmpty;
}

std::span<const u8> ShaderManager::Impl::GetBytecode(u64 hash, bool alpha_test) const {
  if (shaders == nullptr) {
    return {};
  }
  const HostAPI api = owner.GetRenderDevice().GetImpl().host.GetAPI();
  std::shared_lock lock(shaders->mutex);
  if (const auto found = shaders->replaced_shaders.find(hash);
      found != shaders->replaced_shaders.end()) {
    return SelectBytecode(found->second, api);
  }
  if (const auto found = shaders->project_shaders.find(hash);
      found != shaders->project_shaders.end()) {
    return SelectBytecode(found->second, api);
  }
  if (shaders->cache == nullptr) {
    return {};
  }
  const xenos::ShaderCacheEntry* entry = shaders->cache->FindEntry(hash);
  return entry != nullptr ? shaders->objects.Get(*entry, alpha_test) : std::span<const u8>();
}

bool ShaderManager::Impl::IsCachedShader(u64 hash) const {
  if (GetBytecode(hash, true).empty()) {
    return false;
  }
  std::shared_lock lock(shaders->mutex);
  return !shaders->replaced_shaders.contains(hash) && !shaders->project_shaders.contains(hash);
}

std::shared_ptr<const VertexDeclarationResource> ShaderManager::Impl::GetDeclaration(
    u64 hash) const {
  if (shaders == nullptr) {
    return nullptr;
  }
  std::shared_lock lock(shaders->mutex);
  const auto found = shaders->declarations.find(hash);
  return found != shaders->declarations.end() ? found->second : nullptr;
}

void ShaderManager::Impl::AddDeclaration(
    u64 hash, const std::array<u32, kVertexInputCount>& types,
    const std::array<VertexInputLocation, kVertexInputCount>& sources) const {
  if (shaders == nullptr) {
    return;
  }
  auto declaration = std::make_shared<VertexDeclarationResource>();
  declaration->hash = hash;
  declaration->types = types;
  declaration->sources = sources;
  BuildAttributes(GetLayout(), *declaration);
  std::lock_guard lock(shaders->mutex);
  shaders->declarations.try_emplace(hash, std::move(declaration));
}

u64 ShaderManager::Impl::AddElementDeclaration(
    std::span<const kernel::xd3d::VertexElement> elements) const {
  std::vector<kernel::xd3d::VertexElement> read;
  for (const kernel::xd3d::VertexElement& element :
       elements.first(std::min<size_t>(elements.size(), kMaxElements))) {
    if (element.stream == 0xFF || element.type == 0xFFFFFFFFu) {
      break;
    }
    read.push_back(element);
    read.back().padding = 0;
  }
  const u64 hash = HashXXH3(
      std::span<const u8>(reinterpret_cast<const u8*>(read.data()), read.size() * sizeof(read[0])));

  const xenos::ShaderLayout& layout = GetLayout();
  std::array<u32, kVertexInputCount> types{};
  std::array<VertexInputLocation, kVertexInputCount> sources{};
  for (const kernel::xd3d::VertexElement& element : read) {
    const auto input = std::ranges::find_if(layout.inputs, [&element](const auto& candidate) {
      return candidate.usage == element.usage && candidate.usage_index == element.usage_index;
    });
    if (input == layout.inputs.end() || input->location >= kVertexInputCount) {
      REXGPU_WARN_FIRST(8, "vertex element usage {} index {} has no location in the shader layout",
                        static_cast<u32>(element.usage), static_cast<u32>(element.usage_index));
      continue;
    }
    const u32 type = element.type;
    const u32 stream = element.stream;
    if (stream >= kernel::xd3d::kStreamCount || GetElementFormat(type) == nri::Format::UNKNOWN) {
      REXGPU_WARN_FIRST(8, "vertex element type {:08X} on stream {} is not supported", type,
                        stream);
      continue;
    }
    const u32 format = type & 0x3F;
    if (input->decode_in_shader && layout.converted_vertex_format_mask != 0 &&
        ((layout.converted_vertex_format_mask >> format) & 1) == 0) {
      const fetch::VertexFormatInfo* info =
          fetch::FindVertexFormatInfo(static_cast<xenos::VertexFormat>(format));
      REXLOG_CAT_FIRST(::rex::log::gpu, ::rex::log::Level::kError, 16,
                       "vertex format {} ({}) is missing from vertex_formats in the shader layout",
                       format, info != nullptr ? info->name : "unknown");
      continue;
    }
    types[input->location] = GetUploadedElementType(type);
    sources[input->location] = {.declared = true,
                                .stream = static_cast<u8>(stream),
                                .offset = static_cast<u16>(element.offset)};
  }
  AddDeclaration(hash, types, sources);
  return hash;
}

ShaderManager::ShaderManager(RenderDevice& device)
    : kernel::xd3d::ShaderManagerBase(device), impl_(std::make_unique<Impl>(*this)) {}

ShaderManager::~ShaderManager() = default;

void ShaderManager::ReplaceShader(u64 hash, const ShaderBytecode& shader) {
  Impl& impl = GetImpl();
  if (impl.shaders == nullptr) {
    REXGPU_ERROR(
        "Shader {:016X} was not replaced, the XD3D renderer is stopped. Call ReplaceShader while "
        "a title is loaded",
        hash);
    return;
  }
  {
    std::lock_guard lock(impl.shaders->mutex);
    impl.shaders->replaced_shaders.insert_or_assign(hash, shader);
  }
  impl.RebuildPipelines(hash);
}

namespace {

// The bool and loop literals in the order in which the title library writes them.
std::vector<ShaderResource::Literal> ReadLiterals(std::span<const u8> bytes) {
  std::vector<ShaderResource::Literal> literals;
  const Result<xenos::ShaderContainer> container = xenos::ShaderContainer::Parse(bytes);
  if (!container) {
    return literals;
  }
  const auto add = [&literals](u32 offset, u32 mask, u32 value) {
    const u32 word = (offset - kFirstLiteralOffset) / sizeof(u32);
    if (offset < kFirstLiteralOffset || offset % sizeof(u32) != 0 || word >= kLiteralWords) {
      REXGPU_WARN_FIRST(4, "A shader literal at offset {} is no bool or loop constant", offset);
      return;
    }
    literals.push_back({.word = word, .mask = mask, .value = value});
  };
  for (const xenos::ShaderIntLiteral& literal : container->GetIntLiterals()) {
    u32 offset = literal.register_index;
    for (const u32 value : literal.values) {
      add(offset, 0, value);
      offset += sizeof(u32);
    }
  }
  for (const xenos::ShaderBoolLiteral& literal : container->GetBoolLiterals()) {
    u32 offset = literal.register_index;
    for (const xenos::ShaderBoolLiteral::Word& word : literal.words) {
      add(offset, word.mask, word.value);
      offset += sizeof(u32);
    }
  }
  return literals;
}

const std::vector<ShaderResource::Literal>* AddLiterals(ShaderManagerData* data, u64 hash,
                                                        std::span<const u8> bytes) {
  std::vector<ShaderResource::Literal> literals = ReadLiterals(bytes);
  if (data == nullptr || literals.empty()) {
    return nullptr;
  }
  return &data->literals.insert_or_assign(hash, std::move(literals)).first->second;
}

template <typename Device>
void SetShaderResource(Device& device, u32 address, u64 hash,
                       const std::vector<ShaderResource::Literal>* literals) {
  auto resource = std::make_unique<ShaderResource>();
  resource->hash = hash;
  resource->literals = literals;
  device.shaders.insert_or_assign(address, std::move(resource));
  device.texture_generation.fetch_add(1, std::memory_order_relaxed);
}

template <typename Device>
u32 AddShader(Device& device, u32 type, u64 hash,
              const std::vector<ShaderResource::Literal>* literals = nullptr) {
  const u32 address = device.CreateResourceHeader(sizeof(kernel::xd3d::ResourceHeader), type);
  if (address != 0) {
    SetShaderResource(device, address, hash, literals);
  }
  return address;
}

}  // namespace

u32 ShaderManager::CreateHostShader(xenos::ShaderType type, const ShaderBytecode& shader) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsAttached() || impl.shaders == nullptr) {
    return 0;
  }
  const std::span<const u8> bytes = SelectBytecode(shader, device.host.GetAPI());
  if (bytes.empty()) {
    return 0;
  }
  const u64 hash = HashXXH3(bytes);
  bool added = false;
  {
    std::lock_guard shader_lock(impl.shaders->mutex);
    added = impl.shaders->project_shaders.insert_or_assign(hash, shader).second;
  }
  if (added) {
    impl.RebuildPipelines(hash);
  }
  u32 address = 0;
  device.AllocateOrReclaim([&] {
    address = AddShader(
        device, type == xenos::ShaderType::kVertex ? kTypeVertexShader : kTypePixelShader, hash);
  });
  return address;
}

u32 ShaderManager::Impl::CreateShader(xenos::ShaderType type, u32 function) const {
  RenderDevice& render_device = owner.GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsAttached() || function == 0) {
    return 0;
  }
  const bool vertex = type == xenos::ShaderType::kVertex;
  const auto* words = render_device.GetMemory().GetView().TranslateVirtual<const be_u32*>(function);
  const u64 size = u64{u32{words[1]}} + u32{words[2]};
  const auto* bytes = reinterpret_cast<const u8*>(words);
  const std::span container(bytes, size <= kMaxShaderBytes ? size : 0);
  const std::optional<u64> hash = FindHash(type, function, container);
  if (!hash) {
    return 0;
  }
  u32 address = 0;
  device.AllocateOrReclaim([&] {
    address = AddShader(device, vertex ? kTypeVertexShader : kTypePixelShader, *hash,
                        AddLiterals(shaders.get(), *hash, container));
  });
  return address;
}

u64 ShaderManager::GetShaderHash(u32 shader) const {
  RenderDevice::Impl& device = GetRenderDevice().GetImpl();
  std::lock_guard lock(device.mutex);
  const ShaderResource* resource = device.FindShader(shader);
  return resource != nullptr ? resource->hash : 0;
}

void ShaderManager::Impl::ApplyLiterals(u32 shader) const {
  if (shaders == nullptr || shaders->literals.empty()) {
    return;
  }
  RenderDevice& render_device = owner.GetRenderDevice();
  const ShaderResource* resource = render_device.GetImpl().FindShader(shader);
  kernel::xd3d::DeviceConstants* constants = render_device.GetConstants();
  if (resource == nullptr || resource->literals == nullptr || constants == nullptr) {
    return;
  }
  auto* const words =
      reinterpret_cast<be_u32*>(reinterpret_cast<std::byte*>(constants) + kFirstLiteralOffset);
  for (const ShaderResource::Literal& literal : *resource->literals) {
    words[literal.word] = (words[literal.word] & literal.mask) | literal.value;
  }
}

std::span<const ShaderResource::Literal> ShaderManager::Impl::FindLiterals(u64 hash) const {
  if (shaders == nullptr) {
    return {};
  }
  const auto found = shaders->literals.find(hash);
  return found != shaders->literals.end() ? std::span<const ShaderResource::Literal>(found->second)
                                          : std::span<const ShaderResource::Literal>();
}

std::optional<u64> ShaderManager::Impl::FindHash(xenos::ShaderType type, u32 address,
                                                 std::span<const u8> bytes) const {
  const Result<u64> hash = bytes.size() >= 12
                               ? xenos::GetShaderHash(bytes)
                               : Err<u64>(ErrorCategory::kFormat, "the shader size is wrong");
  if (!hash) {
    REXGPU_ERROR("The {} shader at {:08X} cannot be read, {}",
                 type == xenos::ShaderType::kVertex ? "vertex" : "pixel", address,
                 hash.error().message);
    return std::nullopt;
  }
  if (GetBytecode(*hash, true).empty() && shaders != nullptr &&
      shaders->missing_shaders.insert(*hash).second) {
    REXGPU_ERROR("shader {:016X} is not in the shader cache, add it to [shaders] and build again",
                 *hash);
    const XD3DSettings* settings = owner.GetRenderDevice().GetImpl().settings;
    const std::string folder = settings != nullptr ? settings->missing_shader_folder.Get() : "";
    if (!folder.empty()) {
      const std::filesystem::path path =
          rex::string::to_path(folder) / std::format("{:016X}.bin", *hash);
      if (const Result<void> written = platform::WriteHostFile(path, bytes); !written) {
        REXGPU_ERROR("shader {:016X} cannot be written to {}, {}", *hash, folder,
                     written.error().message);
      }
    }
  }
  return *hash;
}

void ShaderManager::Impl::RegisterShader(xenos::ShaderType type, u32 shader,
                                         u32 physical_address) const {
  RenderDevice& render_device = owner.GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  if (!device.IsAttached() || shader == 0) {
    return;
  }
  const u32 header_bytes =
      type == xenos::ShaderType::kVertex ? kVertexShaderHeaderBytes : kPixelShaderHeaderBytes;
  const kernel::GuestMemory& memory = render_device.GetMemory();
  const u32 virtual_address = shader + header_bytes;
  std::vector<u8> bytes;
  if (const auto header = memory.GetReadOnlySpan(virtual_address, 3 * sizeof(be_u32))) {
    const auto* words = reinterpret_cast<const be_u32*>(header->data());
    const u64 virtual_size = u32{words[1]};
    const u64 physical_size = u32{words[2]};
    if (virtual_size + physical_size <= kMaxShaderBytes) {
      const auto virtual_part =
          memory.GetReadOnlySpan(virtual_address, static_cast<u32>(virtual_size));
      const auto physical_part =
          memory.GetReadOnlySpan(physical_address, static_cast<u32>(physical_size));
      if (virtual_part && physical_part) {
        bytes.resize(virtual_size + physical_size);
        std::memcpy(bytes.data(), virtual_part->data(), virtual_part->size());
        std::memcpy(bytes.data() + virtual_part->size(), physical_part->data(),
                    physical_part->size());
      }
    }
  }
  if (const std::optional<u64> hash = FindHash(type, shader, bytes)) {
    SetShaderResource(device, shader, *hash, AddLiterals(shaders.get(), *hash, bytes));
  }
}

u32 ShaderManager::CreateVertexShader(u32 function) {
  return GetImpl().CreateShader(xenos::ShaderType::kVertex, function);
}

u32 ShaderManager::CreatePixelShader(u32 function) {
  return GetImpl().CreateShader(xenos::ShaderType::kPixel, function);
}

void ShaderManager::RegisterVertexShader(u32 shader, u32 physical_address) {
  kernel::xd3d::ShaderManagerBase::RegisterVertexShader(shader, physical_address);
  GetImpl().RegisterShader(xenos::ShaderType::kVertex, shader, physical_address);
}

void ShaderManager::RegisterPixelShader(u32 shader, u32 physical_address) {
  kernel::xd3d::ShaderManagerBase::RegisterPixelShader(shader, physical_address);
  GetImpl().RegisterShader(xenos::ShaderType::kPixel, shader, physical_address);
}

const VertexDeclarationResource* ShaderManager::Impl::ReadTitleDeclaration(u32 address) const {
  // XGSetVertexDeclaration writes the count of the elements and the elements to these offsets.
  constexpr u32 kCountOffset = 0x18;
  constexpr u32 kElementsOffset = 0x34;
  RenderDevice& render_device = owner.GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  if (address == 0 || shaders == nullptr) {
    return nullptr;
  }
  const kernel::GuestMemory& memory = render_device.GetMemory();
  const auto type = memory.Load<be_u32>(address);
  const auto count = memory.Load<be_u32>(address + kCountOffset);
  if (!type || !count || (*type & kResourceTypeMask) != kTypeVertexDeclaration ||
      *count > kMaxElements) {
    return nullptr;
  }
  const auto bytes = memory.GetReadOnlySpan(
      address + kElementsOffset, *count * static_cast<u32>(sizeof(kernel::xd3d::VertexElement)));
  if (!bytes) {
    return nullptr;
  }
  std::array<kernel::xd3d::VertexElement, kMaxElements> elements;
  std::memcpy(elements.data(), bytes->data(), bytes->size());
  // The title can load another declaration to the same memory.
  const u64 elements_hash =
      HashXXH3(std::span<const u8>(reinterpret_cast<const u8*>(bytes->data()), bytes->size()));
  std::unique_ptr<VertexDeclarationResource>& resource = device.title_declarations[address];
  if (resource != nullptr && resource->title_elements_hash == elements_hash) {
    return resource.get();
  }
  resource = std::make_unique<VertexDeclarationResource>(
      *GetDeclaration(AddElementDeclaration({elements.data(), *count})));
  resource->title_elements_hash = elements_hash;
  device.texture_generation.fetch_add(1, std::memory_order_relaxed);
  return resource.get();
}

u32 ShaderManager::CreateVertexDeclaration(MappedPtr<const kernel::xd3d::VertexElement> elements) {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (!device.IsAttached() || !elements || impl.shaders == nullptr) {
    return 0;
  }
  const kernel::xd3d::VertexElement* source = elements;
  // The array of the title ends at its end element.
  const u64 hash = impl.AddElementDeclaration({source, kMaxElements});

  u32 address = 0;
  device.AllocateOrReclaim([&] {
    address =
        device.CreateResourceHeader(sizeof(kernel::xd3d::ResourceHeader), kTypeVertexDeclaration);
  });
  if (address == 0) {
    return 0;
  }
  const std::shared_ptr<const VertexDeclarationResource> shared = impl.GetDeclaration(hash);
  auto resource = std::make_unique<VertexDeclarationResource>(*shared);
  std::unique_lock registry_lock(device.registry_mutex);
  if (!device.declarations.insert_or_assign(address, std::move(resource)).second) {
    device.texture_generation.fetch_add(1, std::memory_order_relaxed);
  }
  return address;
}

void ShaderManager::SetShaderGPRAllocation([[maybe_unused]] u32 flags,
                                           [[maybe_unused]] u32 vertex_count,
                                           [[maybe_unused]] u32 pixel_count) {}

Result<void> ShaderManager::OnAttachTitle() {
  RenderDevice& render_device = GetRenderDevice();
  RenderDevice::Impl& device = render_device.GetImpl();
  std::lock_guard lock(device.mutex);
  Impl& impl = GetImpl();
  if (impl.shaders == nullptr) {
    impl.shaders = CreateShaderManagerData();
  }
  if (impl.pipelines == nullptr) {
    impl.pipelines = CreatePipelineData();
  }
  const xenos::ShaderCache* cache = render_device.GetShaderCache();
  if (cache == nullptr) {
    return Err(ErrorCategory::kRuntime, "the project has no [shaders] section");
  }
  const xenos::ShaderLayout& layout = cache->GetLayout();
  if (layout.constants.empty()) {
    return Err(ErrorCategory::kRuntime, "the shader cache has no layout, build it again");
  }
  if (layout.constant_register_space != kXD3DConstantRegisterSpace) {
    return Err(ErrorCategory::kRuntime,
               "the shader layout does not fit the XD3D renderer. Set base to xd3d in the "
               "layout file");
  }
  const HostAPI api = device.host.GetAPI();
  const bool built = std::ranges::any_of(cache->GetEntries(), [api](const auto& entry) {
    switch (api) {
      case HostAPI::kD3D12:
        return entry.dxil_size != 0;
      case HostAPI::kMetal:
        return entry.metal_size != 0;
      default:
        return entry.spirv_size != 0;
    }
  });
  if (!built) {
    return Err(ErrorCategory::kRuntime, std::format("the shader cache has no {} objects",
                                                    api == HostAPI::kD3D12   ? "DXIL"
                                                    : api == HostAPI::kMetal ? "Metal"
                                                                             : "SPIR-V"));
  }
  REX_TRY(xenos::ShaderObjects objects, api == HostAPI::kD3D12   ? cache->LoadDXIL()
                                        : api == HostAPI::kMetal ? cache->LoadMetal()
                                                                 : cache->LoadSPIRV());
  {
    std::lock_guard shader_lock(impl.shaders->mutex);
    impl.shaders->cache = cache;
    impl.shaders->objects = std::move(objects);
  }
  return impl.StartPipelineThreads();
}

void ShaderManager::OnDetachTitle() {
  if (GetRenderDevice().GetImpl().abandoned) {
    return;
  }
  Impl& impl = GetImpl();
  impl.StopPipelineThreads();
  if (impl.shaders == nullptr) {
    return;
  }
  std::lock_guard lock(impl.shaders->mutex);
  impl.shaders->replaced_shaders.clear();
  impl.shaders->project_shaders.clear();
  impl.shaders->declarations.clear();
  impl.shaders->missing_shaders.clear();
  impl.shaders->literals.clear();
  impl.shaders->objects = {};
  impl.shaders->cache = nullptr;
}

}  // namespace rex::gpu::xd3d
