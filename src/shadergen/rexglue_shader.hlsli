#ifndef REXGLUE_SHADER_HLSLI
#define REXGLUE_SHADER_HLSLI

#define REX_FLT_MAX asfloat(0x7f7fffff)
#define REX_INFINITY asfloat(0x7f800000)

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
#ifdef __spirv__
[[vk::binding(1, 1)]]
#endif
Texture2DArray<float4> g_Texture2DArrayDescriptorHeap[] : register(t0, space4);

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

float3 getTexture2DArrayDimensions(Texture2DArray<float4> texture)
{
    uint3 dimensions;
    texture.GetDimensions(dimensions.x, dimensions.y, dimensions.z);
    return float3(dimensions);
}

float3 getStackedCoordinate(float3 texCoord, float3 offset, float3 dimensions)
{
    return float3(texCoord.xy + offset.xy / dimensions.xy, floor(texCoord.z * dimensions.z + offset.z));
}

float4 tfetch2D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture));
}

float4 tfetch3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset, bool stacked)
{
    if (stacked)
    {
        Texture2DArray<float4> layers = g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex];
        return layers.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)));
    }
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture));
}

float4 tfetch2DLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset, float lod)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture), lod);
}

float4 tfetch3DLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset, bool stacked, float lod)
{
    if (stacked)
    {
        Texture2DArray<float4> layers = g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex];
        return layers.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)), lod);
    }
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture), lod);
}

float4 tfetch2DBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset, float bias)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture), bias);
}

float4 tfetch3DBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset, bool stacked, float bias)
{
    if (stacked)
    {
        Texture2DArray<float4> layers = g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex];
        return layers.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)), bias);
    }
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture), bias);
}

float4 getWeights2D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float2 texCoord, float2 offset)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    float2 weights = frac(texCoord * getTexture2DDimensions(texture) + (offset + (1.5 / 1024.0 - 0.5)));
    return float4(select(isnan(weights), 0.0, weights), 0.0, 0.0);
}

float4 getWeights3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset, bool stacked)
{
    float3 dimensions;
    if (stacked)
    {
        dimensions = getTexture2DArrayDimensions(g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex]);
    }
    else
    {
        dimensions = getTexture3DDimensions(g_Texture3DDescriptorHeap[resourceDescriptorIndex]);
    }
    float3 weights = frac(texCoord * dimensions + (offset + (1.5 / 1024.0 - 0.5)));
    return float4(select(isnan(weights), 0.0, weights), 0.0);
}

float2 getTextureCubeDimensions(TextureCube<float4> texture)
{
    uint2 dimensions;
    texture.GetDimensions(dimensions.x, dimensions.y);
    return float2(dimensions);
}

float4 cube(float4 value)
{
    float x = value.x;
    float y = value.y;
    float z = value.z;
    float t;
    float s;
    float major;
    float face;
    if (abs(z) >= abs(x) && abs(z) >= abs(y))
    {
        t = -y;
        s = z < 0.0 ? -x : x;
        major = z;
        face = z < 0.0 ? 5.0 : 4.0;
    }
    else if (abs(y) >= abs(x))
    {
        t = y < 0.0 ? -z : z;
        s = x;
        major = y;
        face = y < 0.0 ? 3.0 : 2.0;
    }
    else
    {
        t = -y;
        s = x < 0.0 ? z : -z;
        major = x;
        face = x < 0.0 ? 1.0 : 0.0;
    }
    float doubled = max(min(2.0 * major, REX_FLT_MAX), -REX_FLT_MAX);
    doubled = abs(major) <= REX_FLT_MAX ? doubled : major;
    doubled = major == 0.0 ? 0.0 : doubled;
    return float4(t, s, doubled, face);
}

float3 getCubeDirection(float3 texCoord, float3 offset, float2 dimensions)
{
    float2 st = (texCoord.xy + offset.xy / dimensions - 1.0) * 2.0 - 1.0;
    float face = floor(abs(texCoord.z + offset.z));
    face = face < 6.0 ? face : 0.0;
    uint index = (uint)face;
    float side = (index & 1u) != 0u ? -1.0 : 1.0;
    uint axis = index >> 1u;
    if (axis == 0u)
    {
        return float3(side, -st.y, -side * st.x);
    }
    if (axis == 1u)
    {
        return float3(st.x, side, side * st.y);
    }
    return float3(side * st.x, -st.y, side);
}

float4 tfetchCube(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset)
{
    TextureCube<float4> texture = g_TextureCubeDescriptorHeap[resourceDescriptorIndex];
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], getCubeDirection(texCoord, offset, getTextureCubeDimensions(texture)));
}

float4 tfetchCubeLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset, float lod)
{
    TextureCube<float4> texture = g_TextureCubeDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], getCubeDirection(texCoord, offset, getTextureCubeDimensions(texture)), lod);
}

float4 tfetchCubeBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, float3 texCoord, float3 offset, float bias)
{
    TextureCube<float4> texture = g_TextureCubeDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], getCubeDirection(texCoord, offset, getTextureCubeDimensions(texture)), bias);
}

template<typename T> T rexMul(T a, T b)
{
    return select(min(asuint(a) & 0x7F800000u, asuint(b) & 0x7F800000u) == 0u, (T)0.0, a * b);
}

template<typename T> T rexMax(T a, T b)
{
    return select(a >= b, a, b);
}

template<typename T> T rexMin(T a, T b)
{
    return select(a < b, a, b);
}

float rexMaxNum(float a, float b)
{
    return (a >= b || (asuint(b) & 0x7FFFFFFFu) > 0x7F800000u) ? a : b;
}

int rexAddress(float value)
{
    return (int)(value >= -256.0 ? min(value, 256.0) : -256.0);
}

#endif
