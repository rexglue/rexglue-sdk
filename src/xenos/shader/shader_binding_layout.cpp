/**
 * @file        xenos/shader/shader_binding_layout.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include "xenos/shader/shader_binding_layout.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <format>

namespace rex::xenos {

namespace {

constexpr std::array<std::string_view, 12> kSharedConstantTypes = {
    "float", "float2", "float3", "float4", "uint", "uint2",
    "uint3", "uint4",  "int",    "int2",   "int3", "int4",
};

struct VertexFormatInfo {
  VertexFormat format;
  std::string_view name;
  u32 component_count;
  /** The bits of one component, or 0 for a packed format. */
  u32 component_bits;
  bool is_float;
};

constexpr std::array<VertexFormatInfo, 15> kVertexFormats = {{
    {VertexFormat::k_8_8_8_8, "8_8_8_8", 4, 8, false},
    {VertexFormat::k_2_10_10_10, "2_10_10_10", 4, 0, false},
    {VertexFormat::k_10_11_11, "10_11_11", 3, 0, false},
    {VertexFormat::k_11_11_10, "11_11_10", 3, 0, false},
    {VertexFormat::k_16_16, "16_16", 2, 16, false},
    {VertexFormat::k_16_16_16_16, "16_16_16_16", 4, 16, false},
    {VertexFormat::k_16_16_FLOAT, "16_16_FLOAT", 2, 16, true},
    {VertexFormat::k_16_16_16_16_FLOAT, "16_16_16_16_FLOAT", 4, 16, true},
    {VertexFormat::k_32, "32", 1, 32, false},
    {VertexFormat::k_32_32, "32_32", 2, 32, false},
    {VertexFormat::k_32_32_32_32, "32_32_32_32", 4, 32, false},
    {VertexFormat::k_32_FLOAT, "32_FLOAT", 1, 32, true},
    {VertexFormat::k_32_32_FLOAT, "32_32_FLOAT", 2, 32, true},
    {VertexFormat::k_32_32_32_32_FLOAT, "32_32_32_32_FLOAT", 4, 32, true},
    {VertexFormat::k_32_32_32_FLOAT, "32_32_32_FLOAT", 3, 32, true},
}};

const VertexFormatInfo* FindVertexFormatInfo(VertexFormat format) {
  for (const VertexFormatInfo& info : kVertexFormats) {
    if (info.format == format) {
      return &info;
    }
  }
  return nullptr;
}

struct UsageNames {
  std::string_view semantic;
  std::string_view stem;
};

constexpr std::array<UsageNames, 14> kUsageNames = {{
    {"POSITION", "Position"},
    {"BLENDWEIGHT", "BlendWeight"},
    {"BLENDINDICES", "BlendIndices"},
    {"NORMAL", "Normal"},
    {"PSIZE", "PointSize"},
    {"TEXCOORD", "TexCoord"},
    {"TANGENT", "Tangent"},
    {"BINORMAL", "Binormal"},
    {"TESSFACTOR", "TessFactor"},
    {"POSITIONT", "PositionT"},
    {"COLOR", "Color"},
    {"FOG", "Fog"},
    {"DEPTH", "Depth"},
    {"SAMPLE", "Sample"},
}};

constexpr std::string_view kReferenceShaderHeader = R"HLSL(#ifndef REXGLUE_SHADER_HLSLI
#define REXGLUE_SHADER_HLSLI

#define REX_FLT_MAX asfloat(0x7f7fffff)
#define REX_INFINITY asfloat(0x7f800000)

#ifndef REX_MAX_CUBE_MAP_DIRECTIONS
#define REX_MAX_CUBE_MAP_DIRECTIONS 8
#endif

#ifdef __spirv__

struct PushConstants
{
    uint64_t VertexShaderConstants;
    uint64_t PixelShaderConstants;
    uint64_t SharedConstants;
};

[[vk::push_constant]] ConstantBuffer<PushConstants> g_PushConstants;

#endif

#include "shared_constants.hlsli"

#ifdef __spirv__

#define g_Booleans(i) (g_BooleansArray((i) / 4)[(i) % 4])

#else

#define g_Booleans(i) (g_BooleansArray[(i) / 4][(i) % 4])

#endif

#define BOOL_BIT(n) ((g_Booleans((n) / 32u) & (1u << ((n) & 31u))) != 0)

void rexAlphaTestCompare(uint function, float reference, float alpha)
{
    if (function == 7u)
    {
        return;
    }
    bool less = alpha < reference;
    bool equal = alpha == reference;
    bool greater = alpha > reference;
    bool pass = function == 5u ? !equal : (((function & 1u) != 0 && less) || ((function & 2u) != 0 && equal) || ((function & 4u) != 0 && greater));
    if (!pass)
    {
        discard;
    }
}

#define rexAlphaTest(alpha) rexAlphaTestCompare(g_AlphaTestFunction, g_AlphaTestReference, (alpha))

Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);
Texture3D<float4> g_Texture3DDescriptorHeap[] : register(t0, space1);
TextureCube<float4> g_TextureCubeDescriptorHeap[] : register(t0, space2);
SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);

float2 getTexture2DDimensions(Texture2D<float4> texture)
{
    uint2 dimensions;
    texture.GetDimensions(dimensions.x, dimensions.y);
    return float2(dimensions);
}

float3 getTexture3DDimensions(Texture3D<float4> texture)
{
    uint3 dimensions;
    texture.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
    return float3(dimensions);
}

float4 tfetch2D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture));
}

float4 tfetch3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset)
{
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture));
}

float4 tfetch2DLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset, float lod)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture), lod);
}

float4 tfetch3DLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset, float lod)
{
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture), lod);
}

float4 tfetch2DBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset, float bias)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture), bias);
}

float4 tfetch3DBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset, float bias)
{
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture), bias);
}

float4 getWeights2D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    float2 weights = frac(texCoord * getTexture2DDimensions(texture) + offset - 0.5);
    return float4(select(isnan(weights), 0.0, weights), 0.0, 0.0);
}

float4 getWeights3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset)
{
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    float3 weights = frac(texCoord * getTexture3DDimensions(texture) + offset - 0.5);
    return float4(select(isnan(weights), 0.0, weights), 0.0);
}

struct CubeMapData
{
    float3 cubeMapDirections[REX_MAX_CUBE_MAP_DIRECTIONS];
    uint cubeMapIndex;
};

float4 cube(float4 value, inout CubeMapData cubeMapData)
{
    uint index = min(cubeMapData.cubeMapIndex, REX_MAX_CUBE_MAP_DIRECTIONS - 1);
    cubeMapData.cubeMapDirections[index] = value.xyz;
    ++cubeMapData.cubeMapIndex;
    return float4(0.0, 0.0, 0.0, index);
}

float4 tfetchCube(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, inout CubeMapData cubeMapData)
{
    uint index = min(uint(texCoord.z), REX_MAX_CUBE_MAP_DIRECTIONS - 1);
    return g_TextureCubeDescriptorHeap[resourceDescriptorIndex].Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], cubeMapData.cubeMapDirections[index]);
}

float4 tfetchCubeLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, inout CubeMapData cubeMapData, float lod)
{
    uint index = min(uint(texCoord.z), REX_MAX_CUBE_MAP_DIRECTIONS - 1);
    return g_TextureCubeDescriptorHeap[resourceDescriptorIndex].SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], cubeMapData.cubeMapDirections[index], lod);
}

float4 tfetchCubeBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, inout CubeMapData cubeMapData, float bias)
{
    uint index = min(uint(texCoord.z), REX_MAX_CUBE_MAP_DIRECTIONS - 1);
    return g_TextureCubeDescriptorHeap[resourceDescriptorIndex].SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], cubeMapData.cubeMapDirections[index], bias);
}

template<typename T> T rexMul(T a, T b)
{
    return select(min(abs(a), abs(b)) == 0.0, (T)0.0, a * b);
}

template<typename T> T rexMax(T a, T b)
{
    return select(a >= b, a, b);
}

template<typename T> T rexMin(T a, T b)
{
    return select(a < b, a, b);
}

float rexLogc(float a)
{
    float result = log2(a);
    return result == -REX_INFINITY ? -REX_FLT_MAX : result;
}

float rexRcpc(float a)
{
    float result = 1.0 / a;
    result = result == -REX_INFINITY ? -REX_FLT_MAX : result;
    return result == REX_INFINITY ? REX_FLT_MAX : result;
}

float rexRcpf(float a)
{
    float result = 1.0 / a;
    result = result == REX_INFINITY ? 0.0 : result;
    return result == -REX_INFINITY ? asfloat(0x80000000) : result;
}

float rexRsqc(float a)
{
    float result = rsqrt(a);
    result = result == -REX_INFINITY ? -REX_FLT_MAX : result;
    return result == REX_INFINITY ? REX_FLT_MAX : result;
}

float rexRsqf(float a)
{
    float result = rsqrt(a);
    result = result == REX_INFINITY ? 0.0 : result;
    return result == -REX_INFINITY ? asfloat(0x80000000) : result;
}

int rexAddress(float value)
{
    return (int)(isnan(value) ? 255.0 : clamp(value, -256.0, 255.0));
}

#endif
)HLSL";

void AddInput(ShaderBindingLayout& layout, ShaderUsage usage, u8 index, u32 location) {
  VertexInputBinding& input = layout.vertex_inputs.emplace_back();
  input.usage = usage;
  input.usage_index = index;
  input.location = location;
}

}  // namespace

void GetUsageNames(ShaderUsage usage, std::string_view& semantic, std::string_view& stem) {
  const size_t index = static_cast<size_t>(usage);
  const UsageNames& names = kUsageNames[index < kUsageNames.size() ? index : 0];
  semantic = names.semantic;
  stem = names.stem;
}

std::string_view GetSharedConstantTypeName(SharedConstantType type) {
  return kSharedConstantTypes[static_cast<size_t>(type)];
}

bool FindSharedConstantType(std::string_view name, SharedConstantType& type) {
  for (size_t i = 0; i < kSharedConstantTypes.size(); ++i) {
    if (kSharedConstantTypes[i] == name) {
      type = static_cast<SharedConstantType>(i);
      return true;
    }
  }
  return false;
}

u32 GetSharedConstantWidth(SharedConstantType type) {
  const std::string_view name = GetSharedConstantTypeName(type);
  const char last = name.back();
  return (last >= '2' && last <= '4') ? static_cast<u32>(last - '0') : 1;
}

u32 GetSharedConstantSize(const SharedConstant& constant) {
  return constant.count ? constant.count * 16 : GetSharedConstantWidth(constant.type) * 4;
}

const SharedConstant* ShaderBindingLayout::FindSharedConstant(std::string_view name) const {
  for (const SharedConstant& constant : shared_constants) {
    if (constant.name == name) {
      return &constant;
    }
  }
  return nullptr;
}

Result<void> CheckSharedConstants(const ShaderBindingLayout& layout) {
  const auto fail = [](const std::string& message) {
    return Err<void>(ErrorCategory::kConfig, "shared constant " + message);
  };
  const u64 tables_end = u64{layout.descriptor_table_bytes} * 4;
  for (size_t i = 0; i < layout.shared_constants.size(); ++i) {
    const SharedConstant& constant = layout.shared_constants[i];
    const std::string& name = constant.name;
    const bool is_identifier =
        !name.empty() && !std::isdigit(static_cast<unsigned char>(name[0])) &&
        std::all_of(name.begin(), name.end(),
                    [](char c) { return std::isalnum(static_cast<unsigned char>(c)) || c == '_'; });
    if (!is_identifier) {
      return fail(std::format("'{}' is not an HLSL identifier", name));
    }
    for (size_t j = 0; j < i; ++j) {
      if (layout.shared_constants[j].name == name) {
        return fail(std::format("'{}' is declared twice", name));
      }
    }
    if (constant.offset % 4 != 0) {
      return fail(
          std::format("'{}' is at offset {}, which is not a multiple of 4", name, constant.offset));
    }
    if (constant.count && constant.offset % 16 != 0) {
      return fail(std::format("'{}' is an array at offset {}, which is not a multiple of 16", name,
                              constant.offset));
    }
    const u32 size = GetSharedConstantSize(constant);
    if (!constant.count && constant.offset % 16 + size > 16) {
      return fail(std::format("'{}' at offset {} with {} bytes crosses a 16 byte row", name,
                              constant.offset, size));
    }
    if (constant.offset < tables_end) {
      return fail(std::format("'{}' at offset {} overlaps the descriptor tables, which end at {}",
                              name, constant.offset, tables_end));
    }
    for (size_t j = 0; j < i; ++j) {
      const SharedConstant& other = layout.shared_constants[j];
      const u64 other_end = u64{other.offset} + GetSharedConstantSize(other);
      if (constant.offset < other_end && other.offset < u64{constant.offset} + size) {
        return fail(
            std::format("'{}' at offset {} overlaps '{}'", name, constant.offset, other.name));
      }
    }
  }
  return {};
}

bool FindVertexFormat(std::string_view name, VertexFormat& format) {
  for (const VertexFormatInfo& info : kVertexFormats) {
    if (info.name == name) {
      format = info.format;
      return true;
    }
  }
  return false;
}

std::string_view GetVertexFormatName(VertexFormat format) {
  const VertexFormatInfo* info = FindVertexFormatInfo(format);
  return info ? info->name : std::string_view();
}

std::string GetVertexFormatNames() {
  std::string names;
  for (const VertexFormatInfo& info : kVertexFormats) {
    names += (names.empty() ? "" : ", ");
    names += info.name;
  }
  return names;
}

VertexInputClass GetVertexInputClass(const VertexInputBinding& input) {
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  if (!info || info->is_float) {
    return VertexInputClass::kFloat;
  }
  if (input.is_integer) {
    return input.is_signed ? VertexInputClass::kSignedInteger : VertexInputClass::kUnsignedInteger;
  }
  return input.is_signed ? VertexInputClass::kSignedNormalized
                         : VertexInputClass::kUnsignedNormalized;
}

u32 GetVertexInputComponentCount(const VertexInputBinding& input) {
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  return info ? info->component_count : 4;
}

u32 GetVertexInputComponentBits(const VertexInputBinding& input) {
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  return info ? info->component_bits : 0;
}

std::string GetVertexInputType(const VertexInputBinding& input) {
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  const u32 count = info ? info->component_count : 4;
  std::string_view base = "float";
  switch (GetVertexInputClass(input)) {
    case VertexInputClass::kUnsignedInteger:
      base = "uint";
      break;
    case VertexInputClass::kSignedInteger:
    case VertexInputClass::kSignedNormalized:
      base = "int";
      break;
    default:
      break;
  }
  return count == 1 ? std::string(base) : std::format("{}{}", base, count);
}

std::string GetVertexInputSelectors(const VertexInputBinding& input) {
  std::string selectors = input.swizzle;
  if (input.endian == Endian128::k8in16) {
    for (char& selector : selectors) {
      const size_t index = std::string_view("xyzw").find(selector);
      if (index != std::string_view::npos) {
        selector = "xyzw"[index ^ 1];
      }
    }
  }
  return selectors;
}

Result<void> CheckVertexInput(const VertexInputBinding& input) {
  const auto fail = [](const std::string& message) {
    return Err<void>(ErrorCategory::kConfig, message);
  };
  const VertexFormatInfo* info = FindVertexFormatInfo(input.format);
  if (!info) {
    return fail(std::format("the vertex format is not one of {}", GetVertexFormatNames()));
  }
  const std::string_view name = info->name;
  if (info->is_float) {
    if (input.is_signed || input.is_integer) {
      return fail(std::format("the float format {} is neither signed nor integer", name));
    }
  } else if (info->format == VertexFormat::k_10_11_11 || info->format == VertexFormat::k_11_11_10) {
    return fail(
        std::format("the format {} has no host format, the host formats with these bits "
                    "are floating point",
                    name));
  } else if (info->format == VertexFormat::k_2_10_10_10 && input.is_signed) {
    return fail("the signed format 2_10_10_10 has no Direct3D 12 host format");
  } else if (info->component_bits == 32 && !input.is_signed && !input.is_integer) {
    return fail(std::format("the unsigned normalized format {} has no host format", name));
  }
  if (input.swizzle.size() != 4 || input.swizzle.find_first_not_of("xyzw01") != std::string::npos) {
    return fail(std::format("the swizzle '{}' must be four characters from x, y, z, w, 0 and 1",
                            input.swizzle));
  }
  if (input.endian != Endian128::k8in32 && input.endian != Endian128::k8in16) {
    return fail("the endian must be 8in32 or 8in16");
  }
  const std::string selectors = GetVertexInputSelectors(input);
  for (const char selector : selectors) {
    const size_t index = std::string_view("xyzw").find(selector);
    if (index != std::string_view::npos && index >= info->component_count) {
      return fail(std::format(
          "the swizzle '{}' selects {} after the byte order, and the format {} has {} components",
          input.swizzle, selector, name, info->component_count));
    }
  }
  return {};
}

const VertexInputBinding* ShaderBindingLayout::FindVertexInput(u64 shader_hash, ShaderUsage usage,
                                                               u8 usage_index) const {
  for (const VertexInputOverride& override_entry : vertex_input_overrides) {
    if (override_entry.shader_hash != shader_hash) {
      continue;
    }
    for (const VertexInputBinding& input : override_entry.inputs) {
      if (input.usage == usage && input.usage_index == usage_index) {
        return &input;
      }
    }
  }
  for (const VertexInputBinding& input : vertex_inputs) {
    if (input.usage == usage && input.usage_index == usage_index) {
      return &input;
    }
  }
  return nullptr;
}

ShaderBindingLayout MakeReferenceLayout() {
  ShaderBindingLayout layout;
  layout.vertex_constants = {"VertexShaderConstants", "VertexShaderConstants", "b0, space4"};
  layout.pixel_constants = {"PixelShaderConstants", "PixelShaderConstants", "b1, space4"};
  layout.shared_constants = {
      {"g_BooleansArray", SharedConstantType::kUint4, 256, 2},
      {"g_HalfPixelOffset", SharedConstantType::kFloat2, 288, 0},
      {"g_AlphaTestReference", SharedConstantType::kFloat, 296, 0},
      {"g_AlphaTestFunction", SharedConstantType::kUint, 300, 0},
  };

  u32 location = 0;
  AddInput(layout, ShaderUsage::kPosition, 0, location++);
  AddInput(layout, ShaderUsage::kPosition, 1, location++);
  AddInput(layout, ShaderUsage::kBlendWeight, 0, location++);
  AddInput(layout, ShaderUsage::kBlendIndices, 0, location++);
  AddInput(layout, ShaderUsage::kNormal, 0, location++);
  AddInput(layout, ShaderUsage::kTangent, 0, location++);
  AddInput(layout, ShaderUsage::kBinormal, 0, location++);
  for (u8 i = 0; i < 4; ++i) {
    AddInput(layout, ShaderUsage::kTexCoord, i, location++);
  }
  AddInput(layout, ShaderUsage::kColor, 0, location++);
  AddInput(layout, ShaderUsage::kColor, 1, location++);

  for (u8 i = 0; i < 16; ++i) {
    layout.interpolators.push_back({ShaderUsage::kTexCoord, i, false});
  }
  layout.interpolators.push_back({ShaderUsage::kColor, 0, true});
  layout.interpolators.push_back({ShaderUsage::kColor, 1, true});
  return layout;
}

std::string_view GetReferenceShaderHeader() {
  return kReferenceShaderHeader;
}

}  // namespace rex::xenos
