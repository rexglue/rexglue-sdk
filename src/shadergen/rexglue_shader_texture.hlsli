#ifndef REXGLUE_SHADER_TEXTURE_HLSLI
#define REXGLUE_SHADER_TEXTURE_HLSLI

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

float4 tfetch2D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float2 texCoord, float2 offset)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture));
}

float4 tfetch3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float3 texCoord, float3 offset)
{
    if (rexGetTextureDimension(fetch) != 2u)
    {
        Texture2DArray<float4> layers = g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex];
        return layers.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)));
    }
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture));
}

float4 tfetch2DLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float2 texCoord, float2 offset, float lod)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture), lod);
}

float4 tfetch3DLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float3 texCoord, float3 offset, float lod)
{
    if (rexGetTextureDimension(fetch) != 2u)
    {
        Texture2DArray<float4> layers = g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex];
        return layers.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)), lod);
    }
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture), lod);
}

float4 tfetch2DBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float2 texCoord, float2 offset, float bias)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture2DDimensions(texture), bias);
}

float4 tfetch3DBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float3 texCoord, float3 offset, float bias)
{
    if (rexGetTextureDimension(fetch) != 2u)
    {
        Texture2DArray<float4> layers = g_Texture2DArrayDescriptorHeap[resourceDescriptorIndex];
        return layers.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], getStackedCoordinate(texCoord, offset, getTexture2DArrayDimensions(layers)), bias);
    }
    Texture3D<float4> texture = g_Texture3DDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], texCoord + offset / getTexture3DDimensions(texture), bias);
}

float4 getWeights2D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float2 texCoord, float2 offset)
{
    Texture2D<float4> texture = g_Texture2DDescriptorHeap[resourceDescriptorIndex];
    float2 weights = frac(texCoord * getTexture2DDimensions(texture) + (offset + (1.5 / 1024.0 - 0.5)));
    return float4(select(isnan(weights), 0.0, weights), 0.0, 0.0);
}

float4 getWeights3D(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float3 texCoord, float3 offset)
{
    float3 dimensions;
    if (rexGetTextureDimension(fetch) != 2u)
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

float4 tfetchCube(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float3 texCoord, float3 offset)
{
    TextureCube<float4> texture = g_TextureCubeDescriptorHeap[resourceDescriptorIndex];
    return texture.Sample(g_SamplerDescriptorHeap[samplerDescriptorIndex], getCubeDirection(texCoord, offset, getTextureCubeDimensions(texture)));
}

float4 tfetchCubeLod(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float3 texCoord, float3 offset, float lod)
{
    TextureCube<float4> texture = g_TextureCubeDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleLevel(g_SamplerDescriptorHeap[samplerDescriptorIndex], getCubeDirection(texCoord, offset, getTextureCubeDimensions(texture)), lod);
}

float4 tfetchCubeBias(uint resourceDescriptorIndex, uint samplerDescriptorIndex, rexTextureFetch fetch, float3 texCoord, float3 offset, float bias)
{
    TextureCube<float4> texture = g_TextureCubeDescriptorHeap[resourceDescriptorIndex];
    return texture.SampleBias(g_SamplerDescriptorHeap[samplerDescriptorIndex], getCubeDirection(texCoord, offset, getTextureCubeDimensions(texture)), bias);
}

#endif
