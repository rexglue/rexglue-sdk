#ifndef REXGLUE_SHADER_TEXTURE_HLSLI
#define REXGLUE_SHADER_TEXTURE_HLSLI

// The texture functions of the slots that are not exact, which read float views with host samplers,
// and the functions that read no view. A 1D texture is a view of height 1, read at the center of its
// row. The tfetch functions of a fast slot are one host sample of a normalized coordinate. tfetch3D
// and its forms take the fetch constant for a stacked or a 3D texture. The tfetch functions of a
// fetch constant slot, getWeights and getCompTexLOD return 0 when the fetch constant holds another
// data dimension than the instruction reads. A cube fetch takes the face in z.

#ifndef __METAL_VERSION__
Texture2D<float4> g_Texture2DDescriptorHeap[] : register(t0, space0);
Texture3D<float4> g_Texture3DDescriptorHeap[] : register(t0, space1);
TextureCube<float4> g_TextureCubeDescriptorHeap[] : register(t0, space2);
SamplerState g_SamplerDescriptorHeap[] : register(s0, space3);
#ifdef __spirv__
[[vk::binding(1, 1)]]
#endif
Texture2DArray<float4> g_Texture2DArrayDescriptorHeap[] : register(t0, space4);
#endif

// The normalized coordinate of one axis with the offset of the instruction, in halves of a texel.
float rexHostNormalized(float coordinate, float size, bool isUnnormalized, uint offset, uint clampMode)
{
    if (isUnnormalized)
    {
        float texels = rexHostUnnormalizedTexels(coordinate, size, rexHostCountsTexels(clampMode));
        if (offset != 0u)
        {
            texels += (float)(int)offset * 0.5;
        }
        return texels / size;
    }
    if (offset != 0u)
    {
        coordinate += (float)(int)offset * 0.5 / size;
    }
    return coordinate;
}

// The cut of the normalized coordinate of one axis, in 64ths of a texel.
float rexHostCut(float coordinate, float size)
{
    precise float texels = coordinate * size;
    return rexHostCutTexels(texels, size);
}

float rexHostAxis(float coordinate, float size, bool isUnnormalized, uint offset, uint clampMode)
{
    float normalized = rexHostNormalized(coordinate, size, isUnnormalized, offset, clampMode);
    return rexHostFetchCoordinate(rexHostCut(normalized, size), size);
}

float rexHostWeightsAxis(float coordinate, float size, bool isUnnormalized, uint offset, uint clampMode)
{
    float normalized = rexHostNormalized(coordinate, size, isUnnormalized, offset, clampMode);
    return rexHostWeightsCoordinate(rexHostCut(normalized, size), size);
}

// The LOD of the biases of the instruction and of the fetch constant and of the register LOD.
float rexHostLOD(rexTextureFetch fetch, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    uint level = 0u;
    if (hasRegisterLOD)
    {
        level = rexHostRegisterLevel(registerLOD);
    }
    level = rexHostBiasedLevel(level, asuint(rexGetTextureLODBias(fetch)), instructionBias);
    return (float)(int)level / 64.0;
}

// What the gradients of an axis of an unnormalized coordinate are multiplied by.
float rexHostGradientScale(float size, bool isUnnormalized, uint clampMode)
{
    if (isUnnormalized && rexHostCountsTexels(clampMode))
    {
        return 1.0 / size;
    }
    return 1.0;
}

// The size of mip level 0 of a 2D texture, or of the level that an unnormalized coordinate counts
// texels of. A base map with a base address reads level 0.
float2 rexHostSize2D(rexTextureFetch fetch, bool isUnnormalized)
{
    uint2 size = rexGetTextureSize(fetch).xy;
    if (isUnnormalized && (rexGetTextureFilter(fetch, 2u) != 2u || rexGetTextureBasePage(fetch) == 0u))
    {
        uint lowest = rexGetTextureMipLimit(fetch, 0u);
        uint highest = rexGetTextureMipLimit(fetch, 1u);
        size.x = rexHostLockedSize(size.x, lowest, highest);
        size.y = rexHostLockedSize(size.y, lowest, highest);
    }
    return (float2)size;
}

float rexHostComponent(float value, rexTextureFetch fetch, uint component, int exponentBias)
{
    uint source = rexGetTextureSwizzle(fetch, component);
    // A constant of the swizzle has no sign mode and no bias.
    if (source >= 4u)
    {
        return value;
    }
    uint sign = rexGetTextureSign(fetch, source);
    if (sign == 2u)
    {
        value = rexHostBiased(value);
    }
    else if (sign == 3u)
    {
        value = rexHostGamma(value);
    }
    if (exponentBias != 0)
    {
        value = asfloat(rexHostExponentBias(asuint(value), (uint)exponentBias));
    }
    return value;
}

// The sign modes and the exponent bias of a filtered value. A host view gives the signed components.
float4 rexHostResult(float4 value, rexTextureFetch fetch)
{
    int exponentBias = rexGetTextureExponentBias(fetch);
    // The high bit of a sign field is set for the unsigned biased and the gamma mode.
    REX_BRANCH if ((fetch.words[0] & 0x2A8u) != 0u || exponentBias != 0)
    {
        value.x = rexHostComponent(value.x, fetch, 0u, exponentBias);
        value.y = rexHostComponent(value.y, fetch, 1u, exponentBias);
        value.z = rexHostComponent(value.z, fetch, 2u, exponentBias);
        value.w = rexHostComponent(value.w, fetch, 3u, exponentBias);
    }
    return value;
}

// The component of a border color that the swizzle of the fetch constant selects, or its constant.
float rexHostSwizzled(float4 color, rexTextureFetch fetch, uint component)
{
    uint source = rexGetTextureSwizzle(fetch, component);
    if (source == 0u) return color.x;
    if (source == 1u) return color.y;
    if (source == 2u) return color.z;
    if (source == 3u) return color.w;
    return source == 5u ? 1.0 : 0.0;
}

// The size of the level nearest to the level of detail of a fetch within the lowest and the highest
// level in levelLimits. The level of detail is the given one, plus that of the gradients. A texture
// with one level reads level 0.
float2 rexHostLevelSize2D(uint textureIndex, float2 gradientH, float2 gradientV, bool hasGradients, uint2 levelLimits, REX_INOUT(float) level)
{
    uint width;
    uint height;
    uint levelCount;
    g_Texture2DDescriptorHeap[textureIndex].GetDimensions(0u, width, height, levelCount);
    if (levelCount == 1u)
    {
        level = 0.0;
    }
    else
    {
        if (hasGradients)
        {
            float2 texelsH = gradientH * float2(width, height);
            float2 texelsV = gradientV * float2(width, height);
            level += 0.5 * log2(max(max(dot(texelsH, texelsH), dot(texelsV, texelsV)), 1.0e-30));
        }
        float highest = (float)min(levelLimits.y, levelCount - 1u);
        uint nearest = (uint)clamp(floor(level + 0.5), min((float)levelLimits.x, highest), highest);
        g_Texture2DDescriptorHeap[textureIndex].GetDimensions(nearest, width, height, levelCount);
    }
    return float2(width, height);
}

// The center of the texel that a point filter reads, where every filter of a sampler gives that texel.
// isHalfway is true for an axis whose clamp mode ends halfway to the border.
float2 rexHostPointCoordinate2D(uint textureIndex, float2 texCoord, bool2 isHalfway, float2 gradientH, float2 gradientV, bool hasGradients, uint2 levelLimits, REX_INOUT(float) level)
{
    float2 size = rexHostLevelSize2D(textureIndex, gradientH, gradientV, hasGradients, levelLimits, level);
    float2 texel;
    texel.x = floor(rexHostCut(texCoord.x, size.x) / 64.0);
    texel.y = floor(rexHostCut(texCoord.y, size.y) / 64.0);
    texel = select(isHalfway, min(texel, size - 1.0), texel);
    return (texel + 0.5) / size;
}

// The centers of the first and the last of the four texels that a linear filter reads.
float4 rexHostLinearCoordinates2D(uint textureIndex, float2 texCoord, float2 gradientH, float2 gradientV, bool hasGradients, uint2 levelLimits, REX_INOUT(float) level, REX_OUT(float2) weights)
{
    float2 size = rexHostLevelSize2D(textureIndex, gradientH, gradientV, hasGradients, levelLimits, level);
    float2 texels;
    texels.x = rexHostCut(texCoord.x, size.x) / 64.0 - 0.5;
    texels.y = rexHostCut(texCoord.y, size.y) / 64.0 - 0.5;
    float2 first = floor(texels);
    weights = texels - first;
    return float4((first + 0.5) / size, (first + 1.5) / size);
}

float4 rexHostSample2D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float2 coordinate, float2 gradientH, float2 gradientV, uint mipFilter, bool hasComputedLOD, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    float4 value;
    if (mipFilter == 2u)
    {
        value = g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], coordinate, 0.0);
    }
    else if (hasComputedLOD)
    {
        float scale = exp2(rexHostLOD(fetch, hasRegisterLOD, registerLOD, instructionBias));
        value = g_Texture2DDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], coordinate, gradientH * scale, gradientV * scale);
    }
    else
    {
        value = g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], coordinate, rexHostLOD(fetch, hasRegisterLOD, registerLOD, instructionBias));
    }
    return rexHostResult(value, fetch);
}

float4 tfetch1DFetchConstant(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float texCoord, bool isUnnormalized, uint offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 0u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float size = (float)rexGetTextureSize(fetch).x;
    uint clampMode = rexGetTextureClampMode(fetch, 0u);
    float u = rexHostAxis(texCoord, size, isUnnormalized, offset, clampMode);
    REX_BRANCH if ((clampMode & 4u) != 0u)
    {
        u = rexHostHalfwayClamp(u, size, clampMode);
    }
    float scale = rexHostGradientScale(size, isUnnormalized, clampMode);
    float2 gradientH = float2(asfloat(gradients.horizontal.x) * scale, 0.0);
    float2 gradientV = float2(asfloat(gradients.vertical.x) * scale, 0.0);
    return rexHostSample2D(textureIndex, samplerIndex, fetch, float2(u, 0.5), gradientH, gradientV, filters.z, hasComputedLOD, hasRegisterLOD, registerLOD, instructionBias);
}

float4 tfetch2DFetchConstant(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float2 size = rexHostSize2D(fetch, isUnnormalized);
    uint2 clampMode = uint2(rexGetTextureClampMode(fetch, 0u), rexGetTextureClampMode(fetch, 1u));
    // A filter of the instruction, which the sampler of the fetch constant can lack.
    bool isPoint = filters.x == 0u && filters.y == 0u;
    bool isLinear = filters.x == 1u && filters.y == 1u;
    bool hasOwnFilter = isPoint || isLinear;
    float2 uv;
    uv.x = hasOwnFilter ? rexHostNormalized(texCoord.x, size.x, isUnnormalized, offset.x, clampMode.x) : rexHostAxis(texCoord.x, size.x, isUnnormalized, offset.x, clampMode.x);
    uv.y = hasOwnFilter ? rexHostNormalized(texCoord.y, size.y, isUnnormalized, offset.y, clampMode.y) : rexHostAxis(texCoord.y, size.y, isUnnormalized, offset.y, clampMode.y);
    REX_BRANCH if (((clampMode.x | clampMode.y) & 4u) != 0u)
    {
        uv.x = rexHostHalfwayClamp(uv.x, size.x, clampMode.x);
        uv.y = rexHostHalfwayClamp(uv.y, size.y, clampMode.y);
    }
    float2 scale = float2(rexHostGradientScale(size.x, isUnnormalized, clampMode.x), rexHostGradientScale(size.y, isUnnormalized, clampMode.y));
    float2 gradientH = asfloat(gradients.horizontal.xy) * scale;
    float2 gradientV = asfloat(gradients.vertical.xy) * scale;
    if (hasOwnFilter)
    {
        float level = filters.z == 2u ? 0.0 : rexHostLOD(fetch, hasRegisterLOD, registerLOD, instructionBias);
        bool hasGradients = hasComputedLOD && filters.z != 2u;
        uint2 levelLimits = uint2(rexGetTextureMipLimit(fetch, 0u), rexGetTextureMipLimit(fetch, 1u));
        // The sampler of a base map reads the lowest level alone.
        if (rexGetTextureFilter(fetch, 2u) == 2u)
        {
            if (rexGetTextureBasePage(fetch) != 0u)
            {
                levelLimits.x = 0u;
            }
            levelLimits.y = levelLimits.x;
        }
        if (isLinear)
        {
            float2 weights;
            float4 texels = rexHostLinearCoordinates2D(textureIndex, uv, gradientH, gradientV, hasGradients, levelLimits, level, weights);
            float4 upper = lerp(rexHostResult(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.xy, level), fetch), rexHostResult(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.zy, level), fetch), weights.x);
            float4 lower = lerp(rexHostResult(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.xw, level), fetch), rexHostResult(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.zw, level), fetch), weights.x);
            return lerp(upper, lower, weights.y);
        }
        float2 center = rexHostPointCoordinate2D(textureIndex, uv, (clampMode & 6u) == 4u, gradientH, gradientV, hasGradients, levelLimits, level);
        return rexHostResult(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], center, level), fetch);
    }
    return rexHostSample2D(textureIndex, samplerIndex, fetch, uv, gradientH, gradientV, filters.z, hasComputedLOD, hasRegisterLOD, registerLOD, instructionBias);
}

float4 tfetch3DFetchConstant(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    uint dimension = rexGetTextureDimension(fetch);
    if (dimension != 1u && dimension != 2u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float3 size = (float3)rexGetTextureSize(fetch);
    uint3 clampMode = uint3(rexGetTextureClampMode(fetch, 0u), rexGetTextureClampMode(fetch, 1u), rexGetTextureClampMode(fetch, 2u));
    float2 uv;
    uv.x = rexHostAxis(texCoord.x, size.x, isUnnormalized, offset.x, clampMode.x);
    uv.y = rexHostAxis(texCoord.y, size.y, isUnnormalized, offset.y, clampMode.y);
    REX_BRANCH if (((clampMode.x | clampMode.y) & 4u) != 0u)
    {
        uv.x = rexHostHalfwayClamp(uv.x, size.x, clampMode.x);
        uv.y = rexHostHalfwayClamp(uv.y, size.y, clampMode.y);
    }
    float3 scale = float3(rexHostGradientScale(size.x, isUnnormalized, clampMode.x), rexHostGradientScale(size.y, isUnnormalized, clampMode.y), rexHostGradientScale(size.z, isUnnormalized, clampMode.z));
    float3 gradientH = asfloat(gradients.horizontal) * scale;
    float3 gradientV = asfloat(gradients.vertical) * scale;
    float lod = 0.0;
    if (filters.z != 2u)
    {
        lod = rexHostLOD(fetch, hasRegisterLOD, registerLOD, instructionBias);
    }
    float4 value;
    if (dimension == 2u)
    {
        float w = rexHostAxis(texCoord.z, size.z, isUnnormalized, offset.z, clampMode.z);
        REX_BRANCH if ((clampMode.z & 4u) != 0u)
        {
            w = rexHostHalfwayClamp(w, size.z, clampMode.z);
        }
        if (hasComputedLOD && filters.z != 2u)
        {
            float gradientScale = exp2(lod);
            value = g_Texture3DDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], float3(uv, w), gradientH * gradientScale, gradientV * gradientScale);
        }
        else
        {
            value = g_Texture3DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], float3(uv, w), lod);
        }
    }
    else
    {
        // The layer of a point filter across the layers.
        precise float texels = texCoord.z * size.z;
        if (isUnnormalized)
        {
            texels = rexHostUnnormalizedTexels(texCoord.z, size.z, rexHostCountsTexels(clampMode.z));
        }
        if (offset.z != 0u)
        {
            texels += (float)(int)offset.z * 0.5;
        }
        int layer = (int)floor(rexHostCutTexels(texels, size.z) / 64.0);
        // Clamp modes 0 and 1 repeat, and the tap takes a layer within one period.
        if (clampMode.z < 2u)
        {
            layer %= (int)size.z << clampMode.z;
        }
        bool isBorder;
        uint index = rexHostLayerTap((uint)layer, (uint)size.z, clampMode.z, isBorder);
        float3 location = float3(uv, (float)index);
        if (isBorder)
        {
            float4 border = rexHostBorderColor(rexGetTextureBorder(fetch, 0u), rexGetTextureBorder(fetch, 1u));
            value = float4(rexHostSwizzled(border, fetch, 0u), rexHostSwizzled(border, fetch, 1u), rexHostSwizzled(border, fetch, 2u), rexHostSwizzled(border, fetch, 3u));
        }
        else if (hasComputedLOD && filters.z != 2u)
        {
            float gradientScale = exp2(lod);
            value = g_Texture2DArrayDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], location, gradientH.xy * gradientScale, gradientV.xy * gradientScale);
        }
        else
        {
            value = g_Texture2DArrayDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], location, lod);
        }
    }
    return rexHostResult(value, fetch);
}

// The face coordinates of a cube map, limited to 0 to 1 before the offset adds, without the cut,
// and the face.
float3 rexHostFaceCoordinates(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset)
{
    float2 size = (float2)rexGetTextureSize(fetch).xy;
    precise float s = saturate(rexHostNormalized(texCoord.x, size.x, isUnnormalized, 0u, rexGetTextureClampMode(fetch, 0u)) - 1.0);
    precise float t = saturate(rexHostNormalized(texCoord.y, size.y, isUnnormalized, 0u, rexGetTextureClampMode(fetch, 1u)) - 1.0);
    if (offset.x != 0u)
    {
        s += (float)(int)offset.x * 0.5 / size.x;
    }
    if (offset.y != 0u)
    {
        t += (float)(int)offset.y * 0.5 / size.y;
    }
    return float3(s, t, (float)rexHostCubeFace(asuint(texCoord.z)));
}

float4 tfetchCubeFetchConstant(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 3u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float2 size = (float2)rexGetTextureSize(fetch).xy;
    float3 face = rexHostFaceCoordinates(fetch, texCoord, isUnnormalized, offset);
    float2 uv;
    uv.x = rexHostFetchCoordinate(rexHostCut(face.x, size.x), size.x);
    uv.y = rexHostFetchCoordinate(rexHostCut(face.y, size.y), size.y);
    uint2 clampMode = uint2(rexGetTextureClampMode(fetch, 0u), rexGetTextureClampMode(fetch, 1u));
    // A coordinate on an edge of the face can select the neighboring face.
    float2 margin = float2(rexHostFetchCoordinate(0.0, size.x), rexHostFetchCoordinate(0.0, size.y));
    uv = clamp(uv, margin, 1.0 - margin);
    // The clamp modes apply to what the filter takes past an edge of the face.
    REX_BRANCH if (((clampMode.x | clampMode.y) & 4u) != 0u)
    {
        uv.x = rexHostHalfwayClamp(uv.x, size.x, clampMode.x);
        uv.y = rexHostHalfwayClamp(uv.y, size.y, clampMode.y);
    }
    float3 direction = rexHostCubeDirection(uv.x, uv.y, (uint)face.z);
    float4 value;
    if (filters.z == 2u)
    {
        value = g_TextureCubeDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], direction, 0.0);
    }
    else if (hasComputedLOD)
    {
        float scale = exp2(rexHostLOD(fetch, hasRegisterLOD, registerLOD, instructionBias));
        value = g_TextureCubeDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], direction, asfloat(gradients.horizontal) * scale, asfloat(gradients.vertical) * scale);
    }
    else
    {
        value = g_TextureCubeDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], direction, rexHostLOD(fetch, hasRegisterLOD, registerLOD, instructionBias));
    }
    return rexHostResult(value, fetch);
}

// The gradients that a fetch with a host sampler takes from the quad of a pixel shader.
rexGradients rexGetHostGradients(float3 coordinate)
{
    return rexMakeGradients(asuint(ddx_coarse(coordinate)), asuint(ddy_coarse(coordinate)));
}

// The gradients of a cube map are the ones of the direction that it is read at.
rexGradients rexGetHostCubeGradients(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset)
{
    float3 face = rexHostFaceCoordinates(fetch, texCoord, isUnnormalized, offset);
    return rexGetHostGradients(rexHostCubeDirection(face.x, face.y, (uint)face.z));
}

// The gradient registers of a cube fetch are those of the two face coordinates in x and y. The host
// takes the gradients of the direction, which is affine in the coordinates of one face.
rexGradients rexGetHostCubeRegisterGradients(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 gradientH, uint3 gradientV)
{
    float2 size = (float2)rexGetTextureSize(fetch).xy;
    uint face = rexHostCubeFace(asuint(texCoord.z));
    float2 scale = float2(rexHostGradientScale(size.x, isUnnormalized, rexGetTextureClampMode(fetch, 0u)), rexHostGradientScale(size.y, isUnnormalized, rexGetTextureClampMode(fetch, 1u)));
    float2 h = asfloat(gradientH.xy) * scale;
    float2 v = asfloat(gradientV.xy) * scale;
    float3 origin = rexHostCubeDirection(0.0, 0.0, face);
    return rexMakeGradients(asuint(rexHostCubeDirection(h.x, h.y, face) - origin), asuint(rexHostCubeDirection(v.x, v.y, face) - origin));
}

// The normalized coordinate of a fetch of a fast slot with an offset or an unnormalized coordinate.
float rexGetHostCoordinate1D(rexTextureFetch fetch, float texCoord, bool isUnnormalized, uint offset)
{
    float size = (float)rexGetTextureSize(fetch).x;
    return rexHostNormalized(texCoord, size, isUnnormalized, offset, rexGetTextureClampMode(fetch, 0u));
}

float2 rexGetHostCoordinate2D(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 offset)
{
    float2 size = rexHostSize2D(fetch, isUnnormalized);
    float2 result;
    result.x = rexHostNormalized(texCoord.x, size.x, isUnnormalized, offset.x, rexGetTextureClampMode(fetch, 0u));
    result.y = rexHostNormalized(texCoord.y, size.y, isUnnormalized, offset.y, rexGetTextureClampMode(fetch, 1u));
    return result;
}

float3 rexGetHostCoordinate3D(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset)
{
    float3 size = (float3)rexGetTextureSize(fetch);
    float3 result;
    result.x = rexHostNormalized(texCoord.x, size.x, isUnnormalized, offset.x, rexGetTextureClampMode(fetch, 0u));
    result.y = rexHostNormalized(texCoord.y, size.y, isUnnormalized, offset.y, rexGetTextureClampMode(fetch, 1u));
    result.z = rexHostNormalized(texCoord.z, size.z, isUnnormalized, offset.z, rexGetTextureClampMode(fetch, 2u));
    return result;
}

float3 rexGetHostCoordinateCube(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset)
{
    float2 size = (float2)rexGetTextureSize(fetch).xy;
    float3 result;
    result.x = rexHostNormalized(texCoord.x, size.x, isUnnormalized, offset.x, rexGetTextureClampMode(fetch, 0u));
    result.y = rexHostNormalized(texCoord.y, size.y, isUnnormalized, offset.y, rexGetTextureClampMode(fetch, 1u));
    result.z = texCoord.z;
    return result;
}

// The direction of a cube coordinate as the cube instruction leaves it, face coordinates of 1 to 2.
float3 rexGetHostCubeDirection(float3 texCoord)
{
    return rexHostCubeDirection(texCoord.x - 1.0, texCoord.y - 1.0, rexHostCubeFace(asuint(texCoord.z)));
}

// The layer of a stacked texture that holds w. Clamp modes 0 and 1 repeat the layers.
float3 rexGetHostLayerCoordinate(rexTextureFetch fetch, float3 texCoord)
{
    int depth = (int)rexGetTextureSize(fetch).z;
    int layer = (int)floor(texCoord.z * (float)depth);
    if (rexGetTextureClampMode(fetch, 2u) < 2u)
    {
        layer = (layer % depth + depth) % depth;
    }
    return float3(texCoord.xy, (float)clamp(layer, 0, depth - 1));
}

rexGradients rexScaleHostGradients(rexGradients gradients, float bias)
{
    float scale = exp2(bias);
    return rexMakeGradients(asuint(asfloat(gradients.horizontal) * scale), asuint(asfloat(gradients.vertical) * scale));
}

// The gradient registers of a fetch with an unnormalized coordinate, in normalized coordinates.
rexGradients rexGetHostTexelGradients1D(rexTextureFetch fetch, uint3 gradientH, uint3 gradientV)
{
    float size = (float)rexGetTextureSize(fetch).x;
    float3 scale = float3(rexHostGradientScale(size, true, rexGetTextureClampMode(fetch, 0u)), 1.0, 1.0);
    return rexMakeGradients(asuint(asfloat(gradientH) * scale), asuint(asfloat(gradientV) * scale));
}

rexGradients rexGetHostTexelGradients2D(rexTextureFetch fetch, uint3 gradientH, uint3 gradientV)
{
    float2 size = rexHostSize2D(fetch, true);
    float3 scale = float3(rexHostGradientScale(size.x, true, rexGetTextureClampMode(fetch, 0u)), rexHostGradientScale(size.y, true, rexGetTextureClampMode(fetch, 1u)), 1.0);
    return rexMakeGradients(asuint(asfloat(gradientH) * scale), asuint(asfloat(gradientV) * scale));
}

rexGradients rexGetHostTexelGradients3D(rexTextureFetch fetch, uint3 gradientH, uint3 gradientV)
{
    float3 size = (float3)rexGetTextureSize(fetch);
    float3 scale = float3(rexHostGradientScale(size.x, true, rexGetTextureClampMode(fetch, 0u)), rexHostGradientScale(size.y, true, rexGetTextureClampMode(fetch, 1u)), rexHostGradientScale(size.z, true, rexGetTextureClampMode(fetch, 2u)));
    return rexMakeGradients(asuint(asfloat(gradientH) * scale), asuint(asfloat(gradientV) * scale));
}

float4 tfetch1D(uint textureIndex, uint samplerIndex, float texCoord)
{
    return g_Texture2DDescriptorHeap[textureIndex].Sample(g_SamplerDescriptorHeap[samplerIndex], float2(texCoord, 0.5));
}

float4 tfetch1DBias(uint textureIndex, uint samplerIndex, float texCoord, float bias)
{
    return g_Texture2DDescriptorHeap[textureIndex].SampleBias(g_SamplerDescriptorHeap[samplerIndex], float2(texCoord, 0.5), bias);
}

float4 tfetch1DLevel(uint textureIndex, uint samplerIndex, float texCoord, float level)
{
    return g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], float2(texCoord, 0.5), level);
}

float4 tfetch1DGrad(uint textureIndex, uint samplerIndex, float texCoord, rexGradients gradients)
{
    return g_Texture2DDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], float2(texCoord, 0.5), float2(asfloat(gradients.horizontal.x), 0.0), float2(asfloat(gradients.vertical.x), 0.0));
}

float4 tfetch2D(uint textureIndex, uint samplerIndex, float2 texCoord)
{
    return g_Texture2DDescriptorHeap[textureIndex].Sample(g_SamplerDescriptorHeap[samplerIndex], texCoord);
}

float4 tfetch2DBias(uint textureIndex, uint samplerIndex, float2 texCoord, float bias)
{
    return g_Texture2DDescriptorHeap[textureIndex].SampleBias(g_SamplerDescriptorHeap[samplerIndex], texCoord, bias);
}

float4 tfetch2DLevel(uint textureIndex, uint samplerIndex, float2 texCoord, float level)
{
    return g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texCoord, level);
}

float4 tfetch2DGrad(uint textureIndex, uint samplerIndex, float2 texCoord, rexGradients gradients)
{
    return g_Texture2DDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], texCoord, asfloat(gradients.horizontal.xy), asfloat(gradients.vertical.xy));
}

float4 tfetch2DPointGrad(uint textureIndex, uint samplerIndex, float2 texCoord, rexGradients gradients)
{
    float level = 0.0;
    float2 center = rexHostPointCoordinate2D(textureIndex, texCoord, bool2(false, false), asfloat(gradients.horizontal.xy), asfloat(gradients.vertical.xy), true, uint2(0u, 15u), level);
    return g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], center, level);
}

float4 tfetch2DPoint(uint textureIndex, uint samplerIndex, float2 texCoord)
{
    return tfetch2DPointGrad(textureIndex, samplerIndex, texCoord, rexGetHostGradients(float3(texCoord, 0.0)));
}

float4 tfetch2DPointBias(uint textureIndex, uint samplerIndex, float2 texCoord, float bias)
{
    return tfetch2DPointGrad(textureIndex, samplerIndex, texCoord, rexScaleHostGradients(rexGetHostGradients(float3(texCoord, 0.0)), bias));
}

float4 tfetch2DPointLevel(uint textureIndex, uint samplerIndex, float2 texCoord, float level)
{
    float2 center = rexHostPointCoordinate2D(textureIndex, texCoord, bool2(false, false), float2(0.0, 0.0), float2(0.0, 0.0), false, uint2(0u, 15u), level);
    return g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], center, level);
}

float4 tfetch2DLinearGrad(uint textureIndex, uint samplerIndex, float2 texCoord, rexGradients gradients)
{
    float level = 0.0;
    float2 weights;
    float4 texels = rexHostLinearCoordinates2D(textureIndex, texCoord, asfloat(gradients.horizontal.xy), asfloat(gradients.vertical.xy), true, uint2(0u, 15u), level, weights);
    float4 upper = lerp(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.xy, level), g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.zy, level), weights.x);
    float4 lower = lerp(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.xw, level), g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.zw, level), weights.x);
    return lerp(upper, lower, weights.y);
}

float4 tfetch2DLinear(uint textureIndex, uint samplerIndex, float2 texCoord)
{
    return tfetch2DLinearGrad(textureIndex, samplerIndex, texCoord, rexGetHostGradients(float3(texCoord, 0.0)));
}

float4 tfetch2DLinearBias(uint textureIndex, uint samplerIndex, float2 texCoord, float bias)
{
    return tfetch2DLinearGrad(textureIndex, samplerIndex, texCoord, rexScaleHostGradients(rexGetHostGradients(float3(texCoord, 0.0)), bias));
}

float4 tfetch2DLinearLevel(uint textureIndex, uint samplerIndex, float2 texCoord, float level)
{
    float2 weights;
    float4 texels = rexHostLinearCoordinates2D(textureIndex, texCoord, float2(0.0, 0.0), float2(0.0, 0.0), false, uint2(0u, 15u), level, weights);
    float4 upper = lerp(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.xy, level), g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.zy, level), weights.x);
    float4 lower = lerp(g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.xw, level), g_Texture2DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texels.zw, level), weights.x);
    return lerp(upper, lower, weights.y);
}

float4 tfetchCube(uint textureIndex, uint samplerIndex, float3 texCoord)
{
    return g_TextureCubeDescriptorHeap[textureIndex].Sample(g_SamplerDescriptorHeap[samplerIndex], rexGetHostCubeDirection(texCoord));
}

float4 tfetchCubeBias(uint textureIndex, uint samplerIndex, float3 texCoord, float bias)
{
    return g_TextureCubeDescriptorHeap[textureIndex].SampleBias(g_SamplerDescriptorHeap[samplerIndex], rexGetHostCubeDirection(texCoord), bias);
}

float4 tfetchCubeLevel(uint textureIndex, uint samplerIndex, float3 texCoord, float level)
{
    return g_TextureCubeDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], rexGetHostCubeDirection(texCoord), level);
}

float4 tfetchCubeGrad(uint textureIndex, uint samplerIndex, float3 texCoord, rexGradients gradients)
{
    return g_TextureCubeDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], rexGetHostCubeDirection(texCoord), asfloat(gradients.horizontal), asfloat(gradients.vertical));
}

float4 tfetch3D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord)
{
    REX_BRANCH if (rexGetTextureDimension(fetch) == 1u)
    {
        return g_Texture2DArrayDescriptorHeap[textureIndex].Sample(g_SamplerDescriptorHeap[samplerIndex], rexGetHostLayerCoordinate(fetch, texCoord));
    }
    return g_Texture3DDescriptorHeap[textureIndex].Sample(g_SamplerDescriptorHeap[samplerIndex], texCoord);
}

float4 tfetch3DBias(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, float bias)
{
    REX_BRANCH if (rexGetTextureDimension(fetch) == 1u)
    {
        return g_Texture2DArrayDescriptorHeap[textureIndex].SampleBias(g_SamplerDescriptorHeap[samplerIndex], rexGetHostLayerCoordinate(fetch, texCoord), bias);
    }
    return g_Texture3DDescriptorHeap[textureIndex].SampleBias(g_SamplerDescriptorHeap[samplerIndex], texCoord, bias);
}

float4 tfetch3DLevel(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, float level)
{
    REX_BRANCH if (rexGetTextureDimension(fetch) == 1u)
    {
        return g_Texture2DArrayDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], rexGetHostLayerCoordinate(fetch, texCoord), level);
    }
    return g_Texture3DDescriptorHeap[textureIndex].SampleLevel(g_SamplerDescriptorHeap[samplerIndex], texCoord, level);
}

float4 tfetch3DGrad(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, rexGradients gradients)
{
    REX_BRANCH if (rexGetTextureDimension(fetch) == 1u)
    {
        return g_Texture2DArrayDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], rexGetHostLayerCoordinate(fetch, texCoord), asfloat(gradients.horizontal.xy), asfloat(gradients.vertical.xy));
    }
    return g_Texture3DDescriptorHeap[textureIndex].SampleGrad(g_SamplerDescriptorHeap[samplerIndex], texCoord, asfloat(gradients.horizontal), asfloat(gradients.vertical));
}

float4 getCompTexLOD1D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float texCoord, bool isUnnormalized)
{
    if (rexGetTextureDimension(fetch) != 0u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float size = (float)rexGetTextureSize(fetch).x;
    float u = rexHostNormalized(texCoord, size, isUnnormalized, 0u, rexGetTextureClampMode(fetch, 0u));
    return float4(g_Texture2DDescriptorHeap[textureIndex].CalculateLevelOfDetailUnclamped(g_SamplerDescriptorHeap[samplerIndex], float2(u, 0.5)), 0.0, 0.0, 0.0);
}

float4 getCompTexLOD2D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float2 texCoord, bool isUnnormalized)
{
    if (rexGetTextureDimension(fetch) != 1u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float2 size = rexHostSize2D(fetch, isUnnormalized);
    float2 uv;
    uv.x = rexHostNormalized(texCoord.x, size.x, isUnnormalized, 0u, rexGetTextureClampMode(fetch, 0u));
    uv.y = rexHostNormalized(texCoord.y, size.y, isUnnormalized, 0u, rexGetTextureClampMode(fetch, 1u));
    return float4(g_Texture2DDescriptorHeap[textureIndex].CalculateLevelOfDetailUnclamped(g_SamplerDescriptorHeap[samplerIndex], uv), 0.0, 0.0, 0.0);
}

float4 getCompTexLOD3D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, bool isUnnormalized)
{
    uint dimension = rexGetTextureDimension(fetch);
    if (dimension != 1u && dimension != 2u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float3 size = (float3)rexGetTextureSize(fetch);
    float3 location;
    location.x = rexHostNormalized(texCoord.x, size.x, isUnnormalized, 0u, rexGetTextureClampMode(fetch, 0u));
    location.y = rexHostNormalized(texCoord.y, size.y, isUnnormalized, 0u, rexGetTextureClampMode(fetch, 1u));
    float lod;
    if (dimension == 2u)
    {
        location.z = rexHostNormalized(texCoord.z, size.z, isUnnormalized, 0u, rexGetTextureClampMode(fetch, 2u));
        lod = g_Texture3DDescriptorHeap[textureIndex].CalculateLevelOfDetailUnclamped(g_SamplerDescriptorHeap[samplerIndex], location);
    }
    else
    {
        lod = g_Texture2DArrayDescriptorHeap[textureIndex].CalculateLevelOfDetailUnclamped(g_SamplerDescriptorHeap[samplerIndex], location.xy);
    }
    return float4(lod, 0.0, 0.0, 0.0);
}

float4 getCompTexLODCube(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, bool isUnnormalized)
{
    if (rexGetTextureDimension(fetch) != 3u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    float3 face = rexHostFaceCoordinates(fetch, texCoord, isUnnormalized, uint3(0u, 0u, 0u));
    float3 direction = rexHostCubeDirection(face.x, face.y, (uint)face.z);
    return float4(g_TextureCubeDescriptorHeap[textureIndex].CalculateLevelOfDetailUnclamped(g_SamplerDescriptorHeap[samplerIndex], direction), 0.0, 0.0, 0.0);
}

// The coordinate of getWeights of a slot that is not exact. getWeights cuts it to the 64ths that the
// fetch of the slot reads, and takes it as normalized and with no offset.
float rexGetHostWeightsCoordinate1D(rexTextureFetch fetch, float texCoord, bool isUnnormalized, uint offset)
{
    float size = (float)rexGetTextureSize(fetch).x;
    return rexHostWeightsAxis(texCoord, size, isUnnormalized, offset, rexGetTextureClampMode(fetch, 0u));
}

float2 rexGetHostWeightsCoordinate2D(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 offset)
{
    float2 size = rexHostSize2D(fetch, isUnnormalized);
    float2 result;
    result.x = rexHostWeightsAxis(texCoord.x, size.x, isUnnormalized, offset.x, rexGetTextureClampMode(fetch, 0u));
    result.y = rexHostWeightsAxis(texCoord.y, size.y, isUnnormalized, offset.y, rexGetTextureClampMode(fetch, 1u));
    return result;
}

float3 rexGetHostWeightsCoordinate3D(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset)
{
    float3 size = (float3)rexGetTextureSize(fetch);
    float3 result;
    result.x = rexHostWeightsAxis(texCoord.x, size.x, isUnnormalized, offset.x, rexGetTextureClampMode(fetch, 0u));
    result.y = rexHostWeightsAxis(texCoord.y, size.y, isUnnormalized, offset.y, rexGetTextureClampMode(fetch, 1u));
    result.z = rexHostWeightsAxis(texCoord.z, size.z, isUnnormalized, offset.z, rexGetTextureClampMode(fetch, 2u));
    return result;
}

float3 rexGetHostWeightsCoordinateCube(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset)
{
    float2 size = (float2)rexGetTextureSize(fetch).xy;
    precise float s = rexHostNormalized(texCoord.x, size.x, isUnnormalized, offset.x, rexGetTextureClampMode(fetch, 0u)) - 1.0;
    precise float t = rexHostNormalized(texCoord.y, size.y, isUnnormalized, offset.y, rexGetTextureClampMode(fetch, 1u)) - 1.0;
    float3 result;
    result.x = 1.0 + rexHostWeightsCoordinate(rexHostCut(s, size.x), size.x);
    result.y = 1.0 + rexHostWeightsCoordinate(rexHostCut(t, size.y), size.y);
    result.z = texCoord.z;
    if (offset.z != 0u)
    {
        result.z += (float)(int)offset.z * 0.5;
    }
    return result;
}

float4 getWeights1D(rexTextureFetch fetch, float texCoord, bool isUnnormalized, uint offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 0u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights2D(fetch, float2(texCoord, 0.5), isUnnormalized, isUnnormalized || gradients.countsTexels, uint2(offset, 0u), filters, hasComputedLOD, uint2(gradients.horizontal.x, 0u), uint2(gradients.vertical.x, 0u), hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeights2D(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights2D(fetch, texCoord, isUnnormalized, isUnnormalized || gradients.countsTexels, offset, filters, hasComputedLOD, gradients.horizontal.xy, gradients.vertical.xy, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeights3D(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u && rexGetTextureDimension(fetch) != 2u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights3D(fetch, texCoord, isUnnormalized, isUnnormalized || gradients.countsTexels, offset, filters, volumeFilters, hasComputedLOD, gradients.horizontal, gradients.vertical, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeightsCube(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 3u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeightsCube(fetch, texCoord.xy, isUnnormalized, isUnnormalized || gradients.countsTexels, offset.xy, filters, hasComputedLOD, gradients.horizontal.xy, gradients.vertical.xy, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getGradients(float2 texCoord, float2 pixel, bool isCube)
{
    rexGradients gradients = rexGetQuadGradients(asuint(float3(texCoord, 0.0)), pixel, isCube);
    return asfloat(uint4(gradients.horizontal.x, gradients.vertical.x, gradients.horizontal.y, gradients.vertical.y));
}

#endif
