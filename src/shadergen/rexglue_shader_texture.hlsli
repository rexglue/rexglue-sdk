#ifndef REXGLUE_SHADER_TEXTURE_HLSLI
#define REXGLUE_SHADER_TEXTURE_HLSLI

// Each function returns 0 when the fetch constant holds another data dimension than the instruction
// reads. A 1D texture is a view of height 1, read at the center of its row. tfetch3D and
// getWeights3D take a stacked and a 3D texture, and a tfetchCube takes the face in z. The sampler
// index is for a project header that defines these functions with host samplers.

float4 tfetch1D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float texCoord, bool isUnnormalized, uint offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 0u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexFetch2D(textureIndex, fetch, float2(texCoord, 0.5), isUnnormalized, uint2(offset, 0u), filters, hasComputedLOD, uint2(gradients.horizontal.x, 0u), uint2(gradients.vertical.x, 0u), hasRegisterLOD, registerLOD, instructionBias);
}

float4 tfetch2D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexFetch2D(textureIndex, fetch, texCoord, isUnnormalized, offset, filters, hasComputedLOD, gradients.horizontal.xy, gradients.vertical.xy, hasRegisterLOD, registerLOD, instructionBias);
}

// The function rexFetchByClass of a shader with texture classes runs these steps for a texture that
// no class matches. The bits of the result are the ones of tfetch2D. With usesQuadGradients, which
// only a pixel shader sets, the gradients are the ones of the coordinate between the pixels of the
// quad, and every pixel of the quad runs the steps.
#define REX_TEXTURE_CLASSES

void rexFetchAnyClass(uint textureIndex, uint word0, uint word1, uint word2, uint word3, uint word4, uint word5, uint texCoordX, uint texCoordY, uint unnormalized, uint offsetX, uint offsetY, uint magFilter, uint minFilter, uint mipFilter, uint anisoFilter, uint computedLOD, uint usesQuadGradients, float pixelX, float pixelY, uint gradientHX, uint gradientHY, uint gradientVX, uint gradientVY, uint usesRegisterLOD, uint registerLOD, uint instructionBias, out uint x, out uint y, out uint z, out uint w)
{
    rexGradients gradients = rexMakeGradients(uint3(gradientHX, gradientHY, 0u), uint3(gradientVX, gradientVY, 0u));
#if __SHADER_TARGET_STAGE == __SHADER_STAGE_PIXEL
    if (usesQuadGradients != 0u)
    {
        gradients = rexGetQuadGradients(uint3(texCoordX, texCoordY, 0u), float2(pixelX, pixelY), false);
    }
#endif
    uint4 result = uint4(0u, 0u, 0u, 0u);
    if (rexGetTextureDimension(rexMakeTextureFetch(word0, word1, word2, word3, word4, word5)) == 1u)
    {
        result = rexGetFetchBits(0u, textureIndex, word0, word1, word2, word3, word4, word5, texCoordX, texCoordY, 0u, unnormalized, offsetX, offsetY, 0u, magFilter, minFilter, mipFilter, anisoFilter, 0u, 0u, computedLOD, gradients.horizontal.x, gradients.horizontal.y, 0u, gradients.vertical.x, gradients.vertical.y, 0u, usesRegisterLOD, registerLOD, instructionBias);
    }
    x = result.x;
    y = result.y;
    z = result.z;
    w = result.w;
}

float4 tfetch3D(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u && rexGetTextureDimension(fetch) != 2u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexFetch3D(textureIndex, fetch, texCoord, isUnnormalized, offset, filters, volumeFilters, hasComputedLOD, gradients.horizontal, gradients.vertical, hasRegisterLOD, registerLOD, instructionBias);
}

float4 tfetchCube(uint textureIndex, uint samplerIndex, rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 3u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexFetch3D(textureIndex, fetch, texCoord, isUnnormalized, offset, filters, uint2(0u, 0u), hasComputedLOD, gradients.horizontal, gradients.vertical, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeights1D(rexTextureFetch fetch, float texCoord, bool isUnnormalized, uint offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 0u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights2D(fetch, float2(texCoord, 0.5), isUnnormalized, uint2(offset, 0u), filters, hasComputedLOD, uint2(gradients.horizontal.x, 0u), uint2(gradients.vertical.x, 0u), hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeights2D(rexTextureFetch fetch, float2 texCoord, bool isUnnormalized, uint2 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights2D(fetch, texCoord, isUnnormalized, offset, filters, hasComputedLOD, gradients.horizontal.xy, gradients.vertical.xy, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeights3D(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, uint2 volumeFilters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 1u && rexGetTextureDimension(fetch) != 2u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeights3D(fetch, texCoord, isUnnormalized, offset, filters, volumeFilters, hasComputedLOD, gradients.horizontal, gradients.vertical, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getWeightsCube(rexTextureFetch fetch, float3 texCoord, bool isUnnormalized, uint3 offset, uint4 filters, bool hasComputedLOD, rexGradients gradients, bool hasRegisterLOD, uint registerLOD, uint instructionBias)
{
    if (rexGetTextureDimension(fetch) != 3u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return rexGetWeightsCube(fetch, texCoord.xy, isUnnormalized, offset.xy, filters, hasComputedLOD, gradients.horizontal.xy, gradients.vertical.xy, hasRegisterLOD, registerLOD, instructionBias);
}

float4 getCompTexLOD1D(rexTextureFetch fetch, rexGradients gradients)
{
    if (rexGetTextureDimension(fetch) != 0u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return float4(rexGetComputedLOD2D(fetch, uint2(gradients.horizontal.x, 0u), uint2(gradients.vertical.x, 0u)), 0.0, 0.0, 0.0);
}

float4 getCompTexLOD2D(rexTextureFetch fetch, rexGradients gradients)
{
    if (rexGetTextureDimension(fetch) != 1u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return float4(rexGetComputedLOD2D(fetch, gradients.horizontal.xy, gradients.vertical.xy), 0.0, 0.0, 0.0);
}

float4 getCompTexLOD3D(rexTextureFetch fetch, rexGradients gradients)
{
    if (rexGetTextureDimension(fetch) == 2u)
    {
        return float4(rexGetComputedLOD3D(fetch, gradients.horizontal, gradients.vertical), 0.0, 0.0, 0.0);
    }
    return getCompTexLOD2D(fetch, gradients);
}

float4 getCompTexLODCube(rexTextureFetch fetch, rexGradients gradients)
{
    if (rexGetTextureDimension(fetch) != 3u)
    {
        return float4(0.0, 0.0, 0.0, 0.0);
    }
    return float4(rexGetComputedLOD2D(fetch, gradients.horizontal.xy, gradients.vertical.xy), 0.0, 0.0, 0.0);
}

float4 getGradients(float2 texCoord, float2 pixel, bool isCube)
{
    rexGradients gradients = rexGetQuadGradients(asuint(float3(texCoord, 0.0)), pixel, isCube);
    return asfloat(uint4(gradients.horizontal.x, gradients.vertical.x, gradients.horizontal.y, gradients.vertical.y));
}

#endif
