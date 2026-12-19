#ifndef REXGLUE_SHADER_HLSLI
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
